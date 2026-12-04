// 便携凭据库实现：管理 vault.key、逐记录随机 nonce 加密、认证解密及敏感内存清理。
// 密文格式包含版本和完整性验证，损坏或篡改记录不会返回部分明文。
#include "storage/vault.h"

#ifndef _WIN32
#error Vault is a Windows-only implementation
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(SLINK_USE_LIBSODIUM)
#include <sodium.h>
#endif

namespace SLink::storage {
namespace {

StorageStatus UnsupportedStatus() {
    return StorageStatus::Error(
        StorageErrc::unsupported,
        L"Vault support is unavailable because this build was compiled without libsodium");
}

#if defined(SLINK_USE_LIBSODIUM)

constexpr std::array<std::byte, 8> kVaultMagic{std::byte{'S'},
                                               std::byte{'W'},
                                               std::byte{'V'},
                                               std::byte{'A'},
                                               std::byte{'U'},
                                               std::byte{'L'},
                                               std::byte{'T'},
                                               std::byte{'1'}};
constexpr std::array<unsigned char, 28> kVerifier{'s', 's', 'h', '-', 'w', 'o', 'r', 'k', 'b', 'e',
                                                  'n', 'c', 'h', '-', 'v', 'a', 'u', 'l', 't', '-',
                                                  'c', 'h', 'e', 'c', 'k', '-', 'v', '1'};
constexpr std::array<unsigned char, 14> kVerifierAad{
    'v', 'a', 'u', 'l', 't', '-', 'v', 'e', 'r', 'i', 'f', 'i', 'e', 'r'};
constexpr std::size_t kMaxVaultBytes = 128ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxSecretBytes = 32ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxKeyBytes = 4096;
constexpr std::size_t kPortableKeyBytes = crypto_aead_xchacha20poly1305_ietf_KEYBYTES;

struct EncryptedRecord {
    std::array<unsigned char, crypto_aead_xchacha20poly1305_ietf_NPUBBYTES> nonce{};
    std::vector<unsigned char> ciphertext;
};

// 独占锁必须跟随 Vault 的完整生命周期，而不是只保护一次写入；否则另一个实例
// 仍可持有过期的整库快照，并在下一次保存时覆盖本实例已更新的凭据或历史密钥。
struct VaultHandle {
    HANDLE value{INVALID_HANDLE_VALUE};
    VaultHandle() = default;
    explicit VaultHandle(HANDLE handle) noexcept : value(handle) {}
    ~VaultHandle() {
        if (value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }
    VaultHandle(VaultHandle&& other) noexcept
        : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    VaultHandle& operator=(VaultHandle&& other) noexcept {
        if (this != &other) {
            if (value != INVALID_HANDLE_VALUE)
                CloseHandle(value);
            value = std::exchange(other.value, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    VaultHandle(const VaultHandle&) = delete;
    VaultHandle& operator=(const VaultHandle&) = delete;
};

std::wstring WinError(const wchar_t* operation, DWORD error) {
    return std::wstring(operation) + L" (Windows error " + std::to_wstring(error) + L")";
}

StorageResult<std::filesystem::path> FinalPath(HANDLE file) {
    std::vector<wchar_t> buffer(512);
    for (;;) {
        const DWORD length = GetFinalPathNameByHandleW(file,
                                                       buffer.data(),
                                                       static_cast<DWORD>(buffer.size()),
                                                       FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (length == 0) {
            return StorageResult<std::filesystem::path>::Failure(StorageStatus::Error(
                StorageErrc::io_error, WinError(L"无法规范化凭据库路径", GetLastError())));
        }
        if (length < buffer.size())
            return StorageResult<std::filesystem::path>::Success(
                std::filesystem::path(std::wstring_view(buffer.data(), length)));
        buffer.resize(static_cast<std::size_t>(length) + 1);
    }
}

StorageResult<std::filesystem::path> NormalizeVaultParent(const std::filesystem::path& path) {
    // 先规范化目录并锁定请求路径，重复启动无需触碰正在原子替换的 vault.db。
    VaultHandle parent(CreateFileW(path.parent_path().c_str(),
                                   FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr,
                                   OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS,
                                   nullptr));
    if (parent.value == INVALID_HANDLE_VALUE) {
        return StorageResult<std::filesystem::path>::Failure(StorageStatus::Error(
            StorageErrc::io_error, WinError(L"无法打开凭据库目录", GetLastError())));
    }
    auto resolved = FinalPath(parent.value);
    if (!resolved)
        return resolved;
    return StorageResult<std::filesystem::path>::Success(resolved.value() / path.filename());
}

StorageResult<std::filesystem::path> NormalizeVaultPath(const std::filesystem::path& path) {
    constexpr DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    VaultHandle file(CreateFileW(path.c_str(),
                                 FILE_READ_ATTRIBUTES,
                                 sharing,
                                 nullptr,
                                 OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL,
                                 nullptr));
    if (file.value != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION information{};
        if (!GetFileInformationByHandle(file.value, &information)) {
            return StorageResult<std::filesystem::path>::Failure(StorageStatus::Error(
                StorageErrc::io_error, WinError(L"无法检查凭据库文件", GetLastError())));
        }
        // 硬链接没有唯一规范文件名；两个目录下的链接会产生不同的旁路锁文件。
        // 明确拒绝此特殊存储方式，避免貌似已加锁却仍允许两个快照并行写入。
        if (information.nNumberOfLinks > 1) {
            return StorageResult<std::filesystem::path>::Failure(
                StorageStatus::Error(StorageErrc::invalid_argument,
                                     L"凭据库不能使用多硬链接文件，请改用独立的普通文件后重试。"));
        }
        return FinalPath(file.value);
    }
    const DWORD error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND) {
        return StorageResult<std::filesystem::path>::Failure(
            StorageStatus::Error(StorageErrc::io_error, WinError(L"无法检查凭据库路径", error)));
    }
    // 尚无数据库时，调用方已经按真实目录取得生命周期锁；不创建数据库/密钥。
    return StorageResult<std::filesystem::path>::Success(path);
}

StorageStatus AcquireVaultLock(const std::filesystem::path& path, VaultHandle& lifetime_lock) {
    auto marker = path;
    marker += L".lock";
    VaultHandle opened(CreateFileW(marker.c_str(),
                                   GENERIC_READ | GENERIC_WRITE,
                                   0,
                                   nullptr,
                                   OPEN_ALWAYS,
                                   FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT,
                                   nullptr));
    if (opened.value == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION) {
            return StorageStatus::Error(StorageErrc::already_exists,
                                        L"凭据库正在被另一个 SLink 实例使用，请关闭该实例后重试。");
        }
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"无法独占打开凭据库锁文件", error));
    }
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(opened.value, &information)) {
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"无法检查凭据库锁文件", GetLastError()));
    }
    if (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        return StorageStatus::Error(StorageErrc::invalid_argument,
                                    L"凭据库锁文件不能是符号链接或其它重解析点。");
    }
    // 空 marker 不含秘密，也不依赖“文件存在”判断占用；正常退出或崩溃后由系统
    // 释放独占句柄，遗留的零字节文件不会阻止后续打开。
    lifetime_lock = std::move(opened);
    return StorageStatus::Ok();
}

template <typename UInt> void AppendUnsigned(std::vector<std::byte>& output, UInt value) {
    static_assert(std::is_unsigned_v<UInt>);
    for (std::size_t i = 0; i < sizeof(UInt); ++i) {
        output.push_back(static_cast<std::byte>((value >> (i * 8)) & 0xff));
    }
}

template <typename UInt>
bool ReadUnsigned(std::span<const std::byte> input, std::size_t& cursor, UInt& value) {
    static_assert(std::is_unsigned_v<UInt>);
    if (cursor > input.size() || input.size() - cursor < sizeof(UInt)) {
        return false;
    }
    value = 0;
    for (std::size_t i = 0; i < sizeof(UInt); ++i) {
        value |= static_cast<UInt>(std::to_integer<unsigned char>(input[cursor + i])) << (i * 8);
    }
    cursor += sizeof(UInt);
    return true;
}

std::uint64_t Fnv1a(std::span<const std::byte> bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto byte : bytes) {
        hash ^= std::to_integer<unsigned char>(byte);
        hash *= 1099511628211ULL;
    }
    return hash;
}

StorageResult<std::vector<std::byte>> ReadVaultFile(const std::filesystem::path& path) {
    VaultHandle file(CreateFileW(path.c_str(),
                                 GENERIC_READ,
                                 FILE_SHARE_READ,
                                 nullptr,
                                 OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL,
                                 nullptr));
    if (file.value == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return StorageResult<std::vector<std::byte>>::Failure(StorageStatus::Error(
            error == ERROR_FILE_NOT_FOUND ? StorageErrc::not_found : StorageErrc::io_error,
            error == ERROR_FILE_NOT_FOUND ? L"Vault has not been initialized"
                                          : WinError(L"Cannot open vault", error)));
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.value, &size) || size.QuadPart < 0 ||
        static_cast<unsigned long long>(size.QuadPart) > kMaxVaultBytes) {
        const DWORD error = GetLastError();
        return StorageResult<std::vector<std::byte>>::Failure(StorageStatus::Error(
            StorageErrc::corrupt_data,
            error == ERROR_SUCCESS ? L"Vault file is too large"
                                   : WinError(L"Cannot inspect vault", error)));
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(
            (std::min<std::size_t>)(bytes.size() - offset, std::numeric_limits<DWORD>::max()));
        DWORD read = 0;
        if (!::ReadFile(file.value, bytes.data() + offset, chunk, &read, nullptr) || read == 0) {
            const DWORD error = GetLastError();
            return StorageResult<std::vector<std::byte>>::Failure(
                StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot read vault", error)));
        }
        offset += read;
    }
    return StorageResult<std::vector<std::byte>>::Success(std::move(bytes));
}

StorageStatus WriteVaultAtomically(const std::filesystem::path& path,
                                   std::span<const std::byte> bytes) {
    auto pending = path;
    pending += L".pending";
    // OPEN_ALWAYS 不先截断：先以“不跟随重解析点”取得独占句柄，验证文件身份后才
    // 清空。预先放置的 .pending 符号链接/硬链接不能借本程序覆盖树外的其它文件。
    VaultHandle file(CreateFileW(pending.c_str(),
                                 GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                                 0,
                                 nullptr,
                                 OPEN_ALWAYS,
                                 FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT,
                                 nullptr));
    if (file.value == INVALID_HANDLE_VALUE) {
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"Cannot create pending vault", GetLastError()));
    }
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(file.value, &information))
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"Cannot inspect pending vault", GetLastError()));
    if ((information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        information.nNumberOfLinks > 1)
        return StorageStatus::Error(StorageErrc::invalid_argument,
                                    L"Pending vault file cannot be a reparse point or hard link");
    LARGE_INTEGER beginning{};
    if (!SetFilePointerEx(file.value, beginning, nullptr, FILE_BEGIN) || !SetEndOfFile(file.value))
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"Cannot truncate pending vault", GetLastError()));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(
            (std::min<std::size_t>)(bytes.size() - offset, std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (!WriteFile(file.value, bytes.data() + offset, chunk, &written, nullptr) ||
            written == 0) {
            const DWORD error = GetLastError();
            file = VaultHandle{};
            DeleteFileW(pending.c_str());
            return StorageStatus::Error(StorageErrc::io_error,
                                        WinError(L"Cannot write vault", error));
        }
        offset += written;
    }
    if (!FlushFileBuffers(file.value)) {
        const DWORD error = GetLastError();
        file = VaultHandle{};
        DeleteFileW(pending.c_str());
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot flush vault", error));
    }
    file = VaultHandle{};
    if (!MoveFileExW(
            pending.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(pending.c_str());
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"Cannot replace vault", error));
    }
    return StorageStatus::Ok();
}

StorageResult<SecureBuffer> ReadPortableKey(const std::filesystem::path& path) {
    VaultHandle file(CreateFileW(path.c_str(),
                                 GENERIC_READ,
                                 FILE_SHARE_READ,
                                 nullptr,
                                 OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                                 nullptr));
    if (file.value == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return StorageResult<SecureBuffer>::Failure(StorageStatus::Error(
            error == ERROR_FILE_NOT_FOUND ? StorageErrc::not_found : StorageErrc::io_error,
            error == ERROR_FILE_NOT_FOUND ? L"Portable vault key does not exist"
                                          : WinError(L"Cannot open portable vault key", error)));
    }
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(file.value, &information))
        return StorageResult<SecureBuffer>::Failure(StorageStatus::Error(
            StorageErrc::io_error, WinError(L"Cannot inspect portable vault key", GetLastError())));
    if (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return StorageResult<SecureBuffer>::Failure(StorageStatus::Error(
            StorageErrc::invalid_argument, L"Portable vault key cannot be a reparse point"));
    // 只移动锁页缓冲的所有权；std::array 的“移动”仍会留下普通栈内存密钥副本。
    // 分配、读取、返回或解锁任一步失败时，RAII 都会清零缓冲并释放文件句柄。
    SecureBuffer key(kPortableKeyBytes);
    DWORD read = 0;
    const BOOL ok =
        ReadFile(file.value, key.bytes().data(), static_cast<DWORD>(key.size()), &read, nullptr);
    LARGE_INTEGER size{};
    const BOOL size_ok = GetFileSizeEx(file.value, &size);
    if (!ok || !size_ok || read != key.size() ||
        size.QuadPart != static_cast<LONGLONG>(key.size())) {
        return StorageResult<SecureBuffer>::Failure(StorageStatus::Error(
            StorageErrc::corrupt_data, L"Portable vault key has an invalid size"));
    }
    return StorageResult<SecureBuffer>::Success(std::move(key));
}

StorageStatus WritePortableKey(const std::filesystem::path& path, std::span<const std::byte> key) {
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"Cannot create portable vault key", GetLastError()));
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(file, key.data(), static_cast<DWORD>(key.size()), &written, nullptr);
    const BOOL flushed = ok ? FlushFileBuffers(file) : FALSE;
    const DWORD error = GetLastError();
    CloseHandle(file);
    if (!ok || !flushed || written != key.size()) {
        DeleteFileW(path.c_str());
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"Cannot write portable vault key", error));
    }
    return StorageStatus::Ok();
}

StorageStatus ValidateVaultKey(const std::string& key) {
    if (key.empty() || key.size() > kMaxKeyBytes) {
        return StorageStatus::Error(StorageErrc::invalid_argument,
                                    L"Vault key is empty or too long");
    }
    return StorageStatus::Ok();
}

#endif

} // namespace

// Vault::Impl 独占数据库句柄和解锁密钥。锁定或析构时先清零主密钥，再关闭后端；
// 每条记录使用独立随机 nonce 和认证加密，读取时任何认证失败都视为损坏数据。
struct Vault::Impl {
    explicit Impl(std::filesystem::path vault_path) : path(std::move(vault_path)) {}
    std::filesystem::path path;
#if defined(SLINK_USE_LIBSODIUM)
    // 声明早于密钥与密文成员，逆序析构保证清零主密钥之后才释放跨实例锁。
    VaultHandle lifetime_lock;
#endif
    mutable std::mutex mutex;

#if defined(SLINK_USE_LIBSODIUM)
    bool initialized{false};
    std::uint64_t ops_limit{crypto_pwhash_OPSLIMIT_INTERACTIVE};
    std::uint64_t memory_limit{crypto_pwhash_MEMLIMIT_INTERACTIVE};
    std::array<unsigned char, crypto_pwhash_SALTBYTES> salt{};
    EncryptedRecord verifier;
    std::map<std::string, EncryptedRecord> records;
    SecureBuffer master_key;
#endif
};

#if defined(SLINK_USE_LIBSODIUM)
namespace {

template <typename VaultImpl>
StorageResult<SecureBuffer> DeriveKey(std::span<const std::byte> password, const VaultImpl& impl) {
    try {
        SecureBuffer key(crypto_aead_xchacha20poly1305_ietf_KEYBYTES);
        if (crypto_pwhash(reinterpret_cast<unsigned char*>(key.bytes().data()),
                          key.size(),
                          reinterpret_cast<const char*>(password.data()),
                          static_cast<unsigned long long>(password.size()),
                          impl.salt.data(),
                          impl.ops_limit,
                          static_cast<std::size_t>(impl.memory_limit),
                          crypto_pwhash_ALG_ARGON2ID13) != 0) {
            return StorageResult<SecureBuffer>::Failure(StorageStatus::Error(
                StorageErrc::backend_error, L"Unable to allocate memory for Argon2id"));
        }
        return StorageResult<SecureBuffer>::Success(std::move(key));
    } catch (const std::bad_alloc&) {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Secure memory allocation failed"));
    }
}

StorageResult<EncryptedRecord> Encrypt(std::span<const std::byte> plaintext,
                                       std::span<const unsigned char> associated_data,
                                       std::span<const std::byte> key) {
    EncryptedRecord record;
    randombytes_buf(record.nonce.data(), record.nonce.size());
    record.ciphertext.resize(plaintext.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long ciphertext_size = 0;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(
            record.ciphertext.data(),
            &ciphertext_size,
            reinterpret_cast<const unsigned char*>(plaintext.data()),
            plaintext.size(),
            associated_data.data(),
            associated_data.size(),
            nullptr,
            record.nonce.data(),
            reinterpret_cast<const unsigned char*>(key.data())) != 0) {
        return StorageResult<EncryptedRecord>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Secret encryption failed"));
    }
    record.ciphertext.resize(static_cast<std::size_t>(ciphertext_size));
    return StorageResult<EncryptedRecord>::Success(std::move(record));
}

StorageResult<SecureBuffer> Decrypt(const EncryptedRecord& record,
                                    std::span<const unsigned char> associated_data,
                                    std::span<const std::byte> key,
                                    StorageErrc failure_code) {
    if (record.ciphertext.size() < crypto_aead_xchacha20poly1305_ietf_ABYTES) {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Encrypted record is truncated"));
    }
    try {
        SecureBuffer plaintext(record.ciphertext.size() -
                               crypto_aead_xchacha20poly1305_ietf_ABYTES);
        unsigned long long plaintext_size = 0;
        if (crypto_aead_xchacha20poly1305_ietf_decrypt(
                reinterpret_cast<unsigned char*>(plaintext.bytes().data()),
                &plaintext_size,
                nullptr,
                record.ciphertext.data(),
                record.ciphertext.size(),
                associated_data.data(),
                associated_data.size(),
                record.nonce.data(),
                reinterpret_cast<const unsigned char*>(key.data())) != 0) {
            return StorageResult<SecureBuffer>::Failure(
                StorageStatus::Error(failure_code,
                                     failure_code == StorageErrc::authentication_failed
                                         ? L"Master password is incorrect"
                                         : L"Secret authentication failed"));
        }
        return StorageResult<SecureBuffer>::Success(std::move(plaintext));
    } catch (const std::bad_alloc&) {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Secure memory allocation failed"));
    }
}

template <typename VaultImpl> std::vector<std::byte> SerializeVault(const VaultImpl& impl) {
    std::vector<std::byte> output;
    output.insert(output.end(), kVaultMagic.begin(), kVaultMagic.end());
    AppendUnsigned<std::uint32_t>(output, 1);
    AppendUnsigned<std::uint64_t>(output, impl.ops_limit);
    AppendUnsigned<std::uint64_t>(output, impl.memory_limit);
    output.insert(output.end(),
                  reinterpret_cast<const std::byte*>(impl.salt.data()),
                  reinterpret_cast<const std::byte*>(impl.salt.data() + impl.salt.size()));
    output.insert(output.end(),
                  reinterpret_cast<const std::byte*>(impl.verifier.nonce.data()),
                  reinterpret_cast<const std::byte*>(impl.verifier.nonce.data() +
                                                     impl.verifier.nonce.size()));
    AppendUnsigned<std::uint32_t>(output,
                                  static_cast<std::uint32_t>(impl.verifier.ciphertext.size()));
    output.insert(output.end(),
                  reinterpret_cast<const std::byte*>(impl.verifier.ciphertext.data()),
                  reinterpret_cast<const std::byte*>(impl.verifier.ciphertext.data() +
                                                     impl.verifier.ciphertext.size()));
    AppendUnsigned<std::uint32_t>(output, static_cast<std::uint32_t>(impl.records.size()));
    for (const auto& [key, record] : impl.records) {
        AppendUnsigned<std::uint32_t>(output, static_cast<std::uint32_t>(key.size()));
        AppendUnsigned<std::uint64_t>(output, static_cast<std::uint64_t>(record.ciphertext.size()));
        output.insert(output.end(),
                      reinterpret_cast<const std::byte*>(key.data()),
                      reinterpret_cast<const std::byte*>(key.data() + key.size()));
        output.insert(
            output.end(),
            reinterpret_cast<const std::byte*>(record.nonce.data()),
            reinterpret_cast<const std::byte*>(record.nonce.data() + record.nonce.size()));
        output.insert(output.end(),
                      reinterpret_cast<const std::byte*>(record.ciphertext.data()),
                      reinterpret_cast<const std::byte*>(record.ciphertext.data() +
                                                         record.ciphertext.size()));
    }
    AppendUnsigned<std::uint64_t>(output, Fnv1a(output));
    return output;
}

template <typename VaultImpl>
StorageStatus DeserializeVault(std::span<const std::byte> bytes, VaultImpl& impl) {
    constexpr std::size_t fixed_minimum = kVaultMagic.size() + 4 + 8 + 8 + crypto_pwhash_SALTBYTES +
                                          crypto_aead_xchacha20poly1305_ietf_NPUBBYTES + 4 + 4 + 8;
    if (bytes.size() < fixed_minimum ||
        !std::equal(kVaultMagic.begin(), kVaultMagic.end(), bytes.begin())) {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid vault header");
    }
    const auto payload = bytes.first(bytes.size() - sizeof(std::uint64_t));
    std::size_t checksum_cursor = payload.size();
    std::uint64_t stored_checksum = 0;
    if (!ReadUnsigned(bytes, checksum_cursor, stored_checksum) ||
        stored_checksum != Fnv1a(payload)) {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Vault checksum mismatch");
    }

    std::size_t cursor = kVaultMagic.size();
    std::uint32_t version = 0;
    if (!ReadUnsigned(payload, cursor, version) || version != 1 ||
        !ReadUnsigned(payload, cursor, impl.ops_limit) ||
        !ReadUnsigned(payload, cursor, impl.memory_limit) ||
        impl.ops_limit < crypto_pwhash_OPSLIMIT_MIN ||
        impl.ops_limit > crypto_pwhash_OPSLIMIT_SENSITIVE ||
        impl.memory_limit < crypto_pwhash_MEMLIMIT_MIN ||
        impl.memory_limit > 1024ULL * 1024ULL * 1024ULL) {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Unsupported vault parameters");
    }
    if (payload.size() - cursor < impl.salt.size() + impl.verifier.nonce.size()) {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Vault header is truncated");
    }
    std::memcpy(impl.salt.data(), payload.data() + cursor, impl.salt.size());
    cursor += impl.salt.size();
    std::memcpy(impl.verifier.nonce.data(), payload.data() + cursor, impl.verifier.nonce.size());
    cursor += impl.verifier.nonce.size();
    std::uint32_t verifier_size = 0;
    if (!ReadUnsigned(payload, cursor, verifier_size) ||
        verifier_size != kVerifier.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES ||
        payload.size() - cursor < verifier_size) {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid vault verifier");
    }
    impl.verifier.ciphertext.assign(
        reinterpret_cast<const unsigned char*>(payload.data() + cursor),
        reinterpret_cast<const unsigned char*>(payload.data() + cursor + verifier_size));
    cursor += verifier_size;

    std::uint32_t count = 0;
    if (!ReadUnsigned(payload, cursor, count) || count > 1'000'000) {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid vault record count");
    }
    for (std::uint32_t index = 0; index < count; ++index) {
        std::uint32_t key_size = 0;
        std::uint64_t cipher_size = 0;
        if (!ReadUnsigned(payload, cursor, key_size) ||
            !ReadUnsigned(payload, cursor, cipher_size) || key_size == 0 ||
            key_size > kMaxKeyBytes ||
            cipher_size > kMaxSecretBytes + crypto_aead_xchacha20poly1305_ietf_ABYTES ||
            payload.size() - cursor <
                key_size + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES + cipher_size) {
            return StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid vault record");
        }
        std::string key(reinterpret_cast<const char*>(payload.data() + cursor), key_size);
        cursor += key_size;
        EncryptedRecord record;
        std::memcpy(record.nonce.data(), payload.data() + cursor, record.nonce.size());
        cursor += record.nonce.size();
        record.ciphertext.assign(
            reinterpret_cast<const unsigned char*>(payload.data() + cursor),
            reinterpret_cast<const unsigned char*>(payload.data() + cursor + cipher_size));
        cursor += static_cast<std::size_t>(cipher_size);
        if (!impl.records.emplace(std::move(key), std::move(record)).second) {
            return StorageStatus::Error(StorageErrc::corrupt_data, L"Duplicate vault record");
        }
    }
    if (cursor != payload.size()) {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Trailing vault data");
    }
    impl.initialized = true;
    return StorageStatus::Ok();
}

template <typename VaultImpl> StorageStatus SaveVault(const VaultImpl& impl) {
    const auto bytes = SerializeVault(impl);
    if (bytes.size() > kMaxVaultBytes) {
        return StorageStatus::Error(StorageErrc::io_error, L"Vault exceeds its size limit");
    }
    return WriteVaultAtomically(impl.path, bytes);
}

// 保存会分配序列化缓冲，也可能在打开临时文件前抛异常。旧节点必须一直保留到提交
// 成功；node_type 的恢复不分配内存，因此 OOM 回滚本身不会再次依赖分配器。
template <typename Records> struct RecordRollback {
    Records& records;
    const std::string& key;
    typename Records::node_type previous;
    bool committed{};
    ~RecordRollback() {
        if (committed)
            return;
        records.erase(key);
        if (!previous.empty())
            records.insert(std::move(previous));
    }
};

} // namespace
#endif

Vault::Vault(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Vault::~Vault() {
    Lock();
}
Vault::Vault(Vault&&) noexcept = default;
Vault& Vault::operator=(Vault&&) noexcept = default;

bool Vault::IsSupported() noexcept {
#if defined(SLINK_USE_LIBSODIUM)
    return true;
#else
    return false;
#endif
}

StorageResult<std::unique_ptr<Vault>> Vault::Open(const std::filesystem::path& vault_path) {
#if !defined(SLINK_USE_LIBSODIUM)
    (void)vault_path;
    return StorageResult<std::unique_ptr<Vault>>::Failure(UnsupportedStatus());
#else
    // 先初始化 libsodium 并验证绝对路径，再只读取/反序列化密文结构；Open 不自动解锁，
    // 主密钥在 Unlock/UnlockPortable 成功前始终为空。
    if (sodium_init() < 0) {
        return StorageResult<std::unique_ptr<Vault>>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"libsodium initialization failed"));
    }
    if (vault_path.empty() || !vault_path.is_absolute() || vault_path.filename().empty()) {
        return StorageResult<std::unique_ptr<Vault>>::Failure(
            StorageStatus::Error(StorageErrc::invalid_argument, L"Vault path must be absolute"));
    }
    std::error_code error;
    if (!std::filesystem::is_directory(vault_path.parent_path(), error) || error) {
        return StorageResult<std::unique_ptr<Vault>>::Failure(
            StorageStatus::Error(StorageErrc::io_error, L"Vault parent directory does not exist"));
    }
    auto requested = NormalizeVaultParent(vault_path.lexically_normal());
    if (!requested)
        return StorageResult<std::unique_ptr<Vault>>::Failure(requested.status());
    auto impl = std::make_unique<Impl>(std::move(requested).value());
    if (auto status = AcquireVaultLock(impl->path, impl->lifetime_lock); !status)
        return StorageResult<std::unique_ptr<Vault>>::Failure(std::move(status));
    auto normalized = NormalizeVaultPath(impl->path);
    if (!normalized)
        return StorageResult<std::unique_ptr<Vault>>::Failure(normalized.status());
    const auto same_path =
        CompareStringOrdinal(impl->path.c_str(), -1, normalized.value().c_str(), -1, TRUE) ==
        CSTR_EQUAL;
    if (!same_path) {
        // 文件符号链接或短文件名还可能指向另一个目标名。先拿目标锁再释放过渡锁，
        // 全程非阻塞，既不留未保护窗口，也不会因两个别名的竞争形成等待死锁。
        VaultHandle target_lock;
        if (auto status = AcquireVaultLock(normalized.value(), target_lock); !status)
            return StorageResult<std::unique_ptr<Vault>>::Failure(std::move(status));
        impl->lifetime_lock = std::move(target_lock);
    }
    impl->path = std::move(normalized).value();
    auto bytes = ReadVaultFile(impl->path);
    if (bytes) {
        if (auto status = DeserializeVault(bytes.value(), *impl); !status) {
            return StorageResult<std::unique_ptr<Vault>>::Failure(std::move(status));
        }
    } else if (bytes.status().code != StorageErrc::not_found) {
        return StorageResult<std::unique_ptr<Vault>>::Failure(bytes.status());
    }
    return StorageResult<std::unique_ptr<Vault>>::Success(
        std::unique_ptr<Vault>(new Vault(std::move(impl))));
#endif
}

StorageStatus Vault::Initialize(std::span<const std::byte> master_password) {
#if !defined(SLINK_USE_LIBSODIUM)
    (void)master_password;
    return UnsupportedStatus();
#else
    if (master_password.empty()) {
        return StorageStatus::Error(StorageErrc::invalid_argument,
                                    L"Master password must not be empty");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->initialized || std::filesystem::exists(impl_->path)) {
        return StorageStatus::Error(StorageErrc::already_exists, L"Vault already exists");
    }
    randombytes_buf(impl_->salt.data(), impl_->salt.size());
    auto key = DeriveKey(master_password, *impl_);
    if (!key) {
        return key.status();
    }
    const auto verifier_plaintext = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(kVerifier.data()), kVerifier.size());
    auto verifier = Encrypt(verifier_plaintext, kVerifierAad, key.value().bytes());
    if (!verifier) {
        return verifier.status();
    }
    impl_->verifier = std::move(verifier).value();
    impl_->master_key = std::move(key).value();
    impl_->initialized = true;
    struct InitializeRollback {
        Impl& impl;
        bool committed{};
        ~InitializeRollback() {
            if (!committed) {
                impl.master_key = {};
                impl.verifier = {};
                impl.initialized = false;
            }
        }
    } rollback{*impl_};
    auto status = SaveVault(*impl_);
    rollback.committed = status.ok();
    return status;
#endif
}

StorageStatus Vault::Unlock(std::span<const std::byte> master_password) {
#if !defined(SLINK_USE_LIBSODIUM)
    (void)master_password;
    return UnsupportedStatus();
#else
    std::scoped_lock lock(impl_->mutex);
    if (!impl_->initialized) {
        return StorageStatus::Error(StorageErrc::not_found, L"Vault is not initialized");
    }
    auto key = DeriveKey(master_password, *impl_);
    if (!key) {
        return key.status();
    }
    auto verifier = Decrypt(
        impl_->verifier, kVerifierAad, key.value().bytes(), StorageErrc::authentication_failed);
    if (!verifier || verifier.value().size() != kVerifier.size() ||
        sodium_memcmp(verifier.value().bytes().data(), kVerifier.data(), kVerifier.size()) != 0) {
        return StorageStatus::Error(StorageErrc::authentication_failed,
                                    L"Master password is incorrect");
    }
    impl_->master_key = std::move(key).value();
    return StorageStatus::Ok();
#endif
}

StorageStatus Vault::UnlockPortable() {
#if !defined(SLINK_USE_LIBSODIUM)
    return UnsupportedStatus();
#else
    // 步骤 1：读取同目录 vault.key；首次运行生成 256 位随机密钥并原子写入。该模式
    // 实现便携自动解锁，不依赖 Windows 凭据管理器或用户配置目录。
    if (is_unlocked()) {
        return StorageStatus::Ok();
    }

    const std::filesystem::path key_path = impl_->path.parent_path() / L"vault.key";
    auto portable_key = ReadPortableKey(key_path);
    if (!portable_key && portable_key.status().code != StorageErrc::not_found) {
        return portable_key.status();
    }

    if (!portable_key) {
        SecureBuffer generated(kPortableKeyBytes);
        randombytes_buf(generated.bytes().data(), generated.size());
        if (auto status = WritePortableKey(key_path, generated.bytes()); !status) {
            return status;
        }
        portable_key = StorageResult<SecureBuffer>::Success(std::move(generated));
    }

    // 步骤 2：已有 vault.db 用密钥校验 verifier，新库则用同一密钥初始化。无论结果
    // 如何，portable_key 都由 RAII 在正常返回和异常展开时清零，只保留锁页 master_key。
    bool initialized = false;
    {
        std::scoped_lock lock(impl_->mutex);
        initialized = impl_->initialized;
    }
    const auto bytes = portable_key.value().bytes();
    return initialized ? Unlock(bytes) : Initialize(bytes);
#endif
}

void Vault::Lock() noexcept {
#if defined(SLINK_USE_LIBSODIUM)
    if (impl_) {
        std::scoped_lock lock(impl_->mutex);
        impl_->master_key = {};
    }
#endif
}

bool Vault::is_unlocked() const noexcept {
#if defined(SLINK_USE_LIBSODIUM)
    if (!impl_) {
        return false;
    }
    std::scoped_lock lock(impl_->mutex);
    return !impl_->master_key.empty();
#else
    return false;
#endif
}

StorageStatus Vault::Put(std::string key, std::span<const std::byte> secret) {
#if !defined(SLINK_USE_LIBSODIUM)
    (void)key;
    (void)secret;
    return UnsupportedStatus();
#else
    if (auto status = ValidateVaultKey(key); !status) {
        return status;
    }
    if (secret.size() > kMaxSecretBytes) {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"Secret is too large");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->master_key.empty()) {
        return StorageStatus::Error(StorageErrc::locked, L"Vault is locked");
    }
    const auto aad = std::span<const unsigned char>(
        reinterpret_cast<const unsigned char*>(key.data()), key.size());
    auto encrypted = Encrypt(secret, aad, impl_->master_key.bytes());
    if (!encrypted) {
        return encrypted.status();
    }
    RecordRollback rollback{impl_->records, key, impl_->records.extract(key)};
    impl_->records.emplace(key, std::move(encrypted).value());
    auto status = SaveVault(*impl_);
    rollback.committed = status.ok();
    return status;
#endif
}

StorageResult<SecureBuffer> Vault::Get(const std::string& key) const {
#if !defined(SLINK_USE_LIBSODIUM)
    (void)key;
    return StorageResult<SecureBuffer>::Failure(UnsupportedStatus());
#else
    if (auto status = ValidateVaultKey(key); !status) {
        return StorageResult<SecureBuffer>::Failure(std::move(status));
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->master_key.empty()) {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::locked, L"Vault is locked"));
    }
    const auto found = impl_->records.find(key);
    if (found == impl_->records.end()) {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::not_found, L"Secret does not exist"));
    }
    const auto aad = std::span<const unsigned char>(
        reinterpret_cast<const unsigned char*>(key.data()), key.size());
    return Decrypt(found->second, aad, impl_->master_key.bytes(), StorageErrc::corrupt_data);
#endif
}

StorageStatus Vault::Remove(const std::string& key) {
#if !defined(SLINK_USE_LIBSODIUM)
    (void)key;
    return UnsupportedStatus();
#else
    if (auto status = ValidateVaultKey(key); !status) {
        return status;
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->master_key.empty()) {
        return StorageStatus::Error(StorageErrc::locked, L"Vault is locked");
    }
    auto old = impl_->records.extract(key);
    if (old.empty()) {
        return StorageStatus::Error(StorageErrc::not_found, L"Secret does not exist");
    }
    RecordRollback rollback{impl_->records, key, std::move(old)};
    auto status = SaveVault(*impl_);
    rollback.committed = status.ok();
    return status;
#endif
}

} // namespace SLink::storage
