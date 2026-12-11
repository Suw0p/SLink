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

namespace SLink::storage
{
namespace
{

StorageStatus UnsupportedStatus()
{
    return StorageStatus::Error(StorageErrc::unsupported,
                                L"Vault support is unavailable because this build was compiled without libsodium");
}

#if defined(SLINK_USE_LIBSODIUM)

constexpr std::array<std::byte, 8> arKVaultMagic{std::byte{'S'},
                                                 std::byte{'W'},
                                                 std::byte{'V'},
                                                 std::byte{'A'},
                                                 std::byte{'U'},
                                                 std::byte{'L'},
                                                 std::byte{'T'},
                                                 std::byte{'1'}};
constexpr std::array<unsigned char, 28> arKVerifier{'s', 's', 'h', '-', 'w', 'o', 'r', 'k', 'b', 'e',
                                                    'n', 'c', 'h', '-', 'v', 'a', 'u', 'l', 't', '-',
                                                    'c', 'h', 'e', 'c', 'k', '-', 'v', '1'};
constexpr std::array<unsigned char, 14> arKVerifierAad{
    'v', 'a', 'u', 'l', 't', '-', 'v', 'e', 'r', 'i', 'f', 'i', 'e', 'r'};
constexpr std::size_t nKMaxVaultBytes = 128ULL * 1024ULL * 1024ULL;
constexpr std::size_t nKMaxSecretBytes = 32ULL * 1024ULL * 1024ULL;
constexpr std::size_t nKMaxKeyBytes = 4096;
constexpr std::size_t nKPortableKeyBytes = crypto_aead_xchacha20poly1305_ietf_KEYBYTES;

struct EncryptedRecord
{
    std::array<unsigned char, crypto_aead_xchacha20poly1305_ietf_NPUBBYTES> m_arNonce{};
    std::vector<unsigned char> m_arCiphertext;
};

// 独占锁必须跟随 Vault 的完整生命周期，而不是只保护一次写入；否则另一个实例
// 仍可持有过期的整库快照，并在下一次保存时覆盖本实例已更新的凭据或历史密钥。
struct TVaultHandle
{
    HANDLE m_hValue{INVALID_HANDLE_VALUE};
    TVaultHandle() = default;
    explicit TVaultHandle(HANDLE hHandle) noexcept : m_hValue(hHandle)
    {
    }
    ~TVaultHandle()
    {
        if (m_hValue != INVALID_HANDLE_VALUE)
        {
            CloseHandle(m_hValue);
        }
    }
    TVaultHandle(TVaultHandle &&tOther) noexcept : m_hValue(std::exchange(tOther.m_hValue, INVALID_HANDLE_VALUE))
    {
    }
    TVaultHandle &operator=(TVaultHandle &&tOther) noexcept
    {
        if (this != &tOther)
        {
            if (m_hValue != INVALID_HANDLE_VALUE)
            {
                CloseHandle(m_hValue);
            }
            m_hValue = std::exchange(tOther.m_hValue, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    TVaultHandle(const TVaultHandle &) = delete;
    TVaultHandle &operator=(const TVaultHandle &) = delete;
};

std::wstring WinError(const wchar_t *pOperation, DWORD nError)
{
    return std::wstring(pOperation) + L" (Windows error " + std::to_wstring(nError) + L")";
}

StorageResult<std::filesystem::path> FinalPath(HANDLE hFile)
{
    std::vector<wchar_t> arBuffer(512);
    for (;;)
    {
        const DWORD length = GetFinalPathNameByHandleW(
            hFile, arBuffer.data(), static_cast<DWORD>(arBuffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (length == 0)
        {
            return StorageResult<std::filesystem::path>::Failure(
                StorageStatus::Error(StorageErrc::io_error, WinError(L"无法规范化凭据库路径", GetLastError())));
        }
        if (length < arBuffer.size())
        {
            return StorageResult<std::filesystem::path>::Success(
                std::filesystem::path(std::wstring_view(arBuffer.data(), length)));
        }
        arBuffer.resize(static_cast<std::size_t>(length) + 1);
    }
}

StorageResult<std::filesystem::path> NormalizeVaultParent(const std::filesystem::path &sPath)
{
    // 先规范化目录并锁定请求路径，重复启动无需触碰正在原子替换的 vault.db。
    TVaultHandle tParent(CreateFileW(sPath.parent_path().c_str(),
                                     FILE_READ_ATTRIBUTES,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     nullptr,
                                     OPEN_EXISTING,
                                     FILE_FLAG_BACKUP_SEMANTICS,
                                     nullptr));
    if (tParent.m_hValue == INVALID_HANDLE_VALUE)
    {
        return StorageResult<std::filesystem::path>::Failure(
            StorageStatus::Error(StorageErrc::io_error, WinError(L"无法打开凭据库目录", GetLastError())));
    }
    auto tResolved = FinalPath(tParent.m_hValue);
    if (!tResolved)
    {
        return tResolved;
    }
    return StorageResult<std::filesystem::path>::Success(tResolved.value() / sPath.filename());
}

StorageResult<std::filesystem::path> NormalizeVaultPath(const std::filesystem::path &sPath)
{
    constexpr DWORD nSharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    TVaultHandle tFile(CreateFileW(
        sPath.c_str(), FILE_READ_ATTRIBUTES, nSharing, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (tFile.m_hValue != INVALID_HANDLE_VALUE)
    {
        BY_HANDLE_FILE_INFORMATION tInformation{};
        if (!GetFileInformationByHandle(tFile.m_hValue, &tInformation))
        {
            return StorageResult<std::filesystem::path>::Failure(
                StorageStatus::Error(StorageErrc::io_error, WinError(L"无法检查凭据库文件", GetLastError())));
        }
        // 硬链接没有唯一规范文件名；两个目录下的链接会产生不同的旁路锁文件。
        // 明确拒绝此特殊存储方式，避免貌似已加锁却仍允许两个快照并行写入。
        if (tInformation.nNumberOfLinks > 1)
        {
            return StorageResult<std::filesystem::path>::Failure(StorageStatus::Error(
                StorageErrc::invalid_argument, L"凭据库不能使用多硬链接文件，请改用独立的普通文件后重试。"));
        }
        return FinalPath(tFile.m_hValue);
    }
    const DWORD nError = GetLastError();
    if (nError != ERROR_FILE_NOT_FOUND)
    {
        return StorageResult<std::filesystem::path>::Failure(
            StorageStatus::Error(StorageErrc::io_error, WinError(L"无法检查凭据库路径", nError)));
    }
    // 尚无数据库时，调用方已经按真实目录取得生命周期锁；不创建数据库/密钥。
    return StorageResult<std::filesystem::path>::Success(sPath);
}

StorageStatus AcquireVaultLock(const std::filesystem::path &sPath, TVaultHandle &tLifetimeLock)
{
    auto tMarker = sPath;
    tMarker += L".lock";
    TVaultHandle tOpened(CreateFileW(tMarker.c_str(),
                                     GENERIC_READ | GENERIC_WRITE,
                                     0,
                                     nullptr,
                                     OPEN_ALWAYS,
                                     FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT,
                                     nullptr));
    if (tOpened.m_hValue == INVALID_HANDLE_VALUE)
    {
        const DWORD nError = GetLastError();
        if (nError == ERROR_SHARING_VIOLATION || nError == ERROR_LOCK_VIOLATION)
        {
            return StorageStatus::Error(StorageErrc::already_exists,
                                        L"凭据库正在被另一个 SLink 实例使用，请关闭该实例后重试。");
        }
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"无法独占打开凭据库锁文件", nError));
    }
    BY_HANDLE_FILE_INFORMATION tInformation{};
    if (!GetFileInformationByHandle(tOpened.m_hValue, &tInformation))
    {
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"无法检查凭据库锁文件", GetLastError()));
    }
    if (tInformation.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"凭据库锁文件不能是符号链接或其它重解析点。");
    }
    // 空 marker 不含秘密，也不依赖“文件存在”判断占用；正常退出或崩溃后由系统
    // 释放独占句柄，遗留的零字节文件不会阻止后续打开。
    tLifetimeLock = std::move(tOpened);
    return StorageStatus::Ok();
}

template <typename UInt> void AppendUnsigned(std::vector<std::byte> &arOutput, UInt tValue)
{
    static_assert(std::is_unsigned_v<UInt>);
    for (std::size_t nI = 0; nI < sizeof(UInt); ++nI)
    {
        arOutput.push_back(static_cast<std::byte>((tValue >> (nI * 8)) & 0xff));
    }
}

template <typename UInt> bool ReadUnsigned(std::span<const std::byte> arInput, std::size_t &nCursor, UInt &tValue)
{
    static_assert(std::is_unsigned_v<UInt>);
    if (nCursor > arInput.size() || arInput.size() - nCursor < sizeof(UInt))
    {
        return false;
    }
    tValue = 0;
    for (std::size_t nI = 0; nI < sizeof(UInt); ++nI)
    {
        tValue |= static_cast<UInt>(std::to_integer<unsigned char>(arInput[nCursor + nI])) << (nI * 8);
    }
    nCursor += sizeof(UInt);
    return true;
}

std::uint64_t Fnv1a(std::span<const std::byte> arBytes)
{
    std::uint64_t nHash = 14695981039346656037ULL;
    for (const auto tByte : arBytes)
    {
        nHash ^= std::to_integer<unsigned char>(tByte);
        nHash *= 1099511628211ULL;
    }
    return nHash;
}

StorageResult<std::vector<std::byte>> ReadVaultFile(const std::filesystem::path &sPath)
{
    TVaultHandle tFile(CreateFileW(
        sPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (tFile.m_hValue == INVALID_HANDLE_VALUE)
    {
        const DWORD nError = GetLastError();
        return StorageResult<std::vector<std::byte>>::Failure(
            StorageStatus::Error(nError == ERROR_FILE_NOT_FOUND ? StorageErrc::not_found : StorageErrc::io_error,
                                 nError == ERROR_FILE_NOT_FOUND ? L"Vault has not been initialized"
                                                                : WinError(L"Cannot open vault", nError)));
    }
    LARGE_INTEGER tSize{};
    if (!GetFileSizeEx(tFile.m_hValue, &tSize) || tSize.QuadPart < 0 ||
        static_cast<unsigned long long>(tSize.QuadPart) > nKMaxVaultBytes)
    {
        const DWORD nError = GetLastError();
        return StorageResult<std::vector<std::byte>>::Failure(StorageStatus::Error(
            StorageErrc::corrupt_data,
            nError == ERROR_SUCCESS ? L"Vault file is too large" : WinError(L"Cannot inspect vault", nError)));
    }
    std::vector<std::byte> arBytes(static_cast<std::size_t>(tSize.QuadPart));
    std::size_t nOffset = 0;
    while (nOffset < arBytes.size())
    {
        const DWORD nChunk =
            static_cast<DWORD>((std::min<std::size_t>)(arBytes.size() - nOffset, std::numeric_limits<DWORD>::max()));
        DWORD nRead = 0;
        if (!::ReadFile(tFile.m_hValue, arBytes.data() + nOffset, nChunk, &nRead, nullptr) || nRead == 0)
        {
            const DWORD nError = GetLastError();
            return StorageResult<std::vector<std::byte>>::Failure(
                StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot read vault", nError)));
        }
        nOffset += nRead;
    }
    return StorageResult<std::vector<std::byte>>::Success(std::move(arBytes));
}

StorageStatus WriteVaultAtomically(const std::filesystem::path &sPath, std::span<const std::byte> arBytes)
{
    auto tPending = sPath;
    tPending += L".pending";
    // OPEN_ALWAYS 不先截断：先以“不跟随重解析点”取得独占句柄，验证文件身份后才
    // 清空。预先放置的 .pending 符号链接/硬链接不能借本程序覆盖树外的其它文件。
    TVaultHandle tFile(CreateFileW(tPending.c_str(),
                                   GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                                   0,
                                   nullptr,
                                   OPEN_ALWAYS,
                                   FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT,
                                   nullptr));
    if (tFile.m_hValue == INVALID_HANDLE_VALUE)
    {
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot create pending vault", GetLastError()));
    }
    BY_HANDLE_FILE_INFORMATION tInformation{};
    if (!GetFileInformationByHandle(tFile.m_hValue, &tInformation))
    {
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot inspect pending vault", GetLastError()));
    }
    if ((tInformation.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || tInformation.nNumberOfLinks > 1)
    {
        return StorageStatus::Error(StorageErrc::invalid_argument,
                                    L"Pending vault file cannot be a reparse point or hard link");
    }
    LARGE_INTEGER tBeginning{};
    if (!SetFilePointerEx(tFile.m_hValue, tBeginning, nullptr, FILE_BEGIN) || !SetEndOfFile(tFile.m_hValue))
    {
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot truncate pending vault", GetLastError()));
    }
    std::size_t nOffset = 0;
    while (nOffset < arBytes.size())
    {
        const DWORD nChunk =
            static_cast<DWORD>((std::min<std::size_t>)(arBytes.size() - nOffset, std::numeric_limits<DWORD>::max()));
        DWORD nWritten = 0;
        if (!WriteFile(tFile.m_hValue, arBytes.data() + nOffset, nChunk, &nWritten, nullptr) || nWritten == 0)
        {
            const DWORD nError = GetLastError();
            tFile = TVaultHandle{};
            DeleteFileW(tPending.c_str());
            return StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot write vault", nError));
        }
        nOffset += nWritten;
    }
    if (!FlushFileBuffers(tFile.m_hValue))
    {
        const DWORD nError = GetLastError();
        tFile = TVaultHandle{};
        DeleteFileW(tPending.c_str());
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot flush vault", nError));
    }
    tFile = TVaultHandle{};
    if (!MoveFileExW(tPending.c_str(), sPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        const DWORD nError = GetLastError();
        DeleteFileW(tPending.c_str());
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot replace vault", nError));
    }
    return StorageStatus::Ok();
}

StorageResult<SecureBuffer> ReadPortableKey(const std::filesystem::path &sPath)
{
    TVaultHandle tFile(CreateFileW(sPath.c_str(),
                                   GENERIC_READ,
                                   FILE_SHARE_READ,
                                   nullptr,
                                   OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                                   nullptr));
    if (tFile.m_hValue == INVALID_HANDLE_VALUE)
    {
        const DWORD nError = GetLastError();
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(nError == ERROR_FILE_NOT_FOUND ? StorageErrc::not_found : StorageErrc::io_error,
                                 nError == ERROR_FILE_NOT_FOUND ? L"Portable vault key does not exist"
                                                                : WinError(L"Cannot open portable vault key", nError)));
    }
    BY_HANDLE_FILE_INFORMATION tInformation{};
    if (!GetFileInformationByHandle(tFile.m_hValue, &tInformation))
    {
        return StorageResult<SecureBuffer>::Failure(StorageStatus::Error(
            StorageErrc::io_error, WinError(L"Cannot inspect portable vault key", GetLastError())));
    }
    if (tInformation.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::invalid_argument, L"Portable vault key cannot be a reparse point"));
    }
    // 只移动锁页缓冲的所有权；std::array 的“移动”仍会留下普通栈内存密钥副本。
    // 分配、读取、返回或解锁任一步失败时，RAII 都会清零缓冲并释放文件句柄。
    SecureBuffer tKey(nKPortableKeyBytes);
    DWORD nRead = 0;
    const BOOL bOk = ReadFile(tFile.m_hValue, tKey.bytes().data(), static_cast<DWORD>(tKey.size()), &nRead, nullptr);
    LARGE_INTEGER tSize{};
    const BOOL bSizeOk = GetFileSizeEx(tFile.m_hValue, &tSize);
    if (!bOk || !bSizeOk || nRead != tKey.size() || tSize.QuadPart != static_cast<LONGLONG>(tKey.size()))
    {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Portable vault key has an invalid size"));
    }
    return StorageResult<SecureBuffer>::Success(std::move(tKey));
}

StorageStatus WritePortableKey(const std::filesystem::path &sPath, std::span<const std::byte> arKey)
{
    HANDLE hFile = CreateFileW(sPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        return StorageStatus::Error(StorageErrc::io_error,
                                    WinError(L"Cannot create portable vault key", GetLastError()));
    }
    DWORD nWritten = 0;
    const BOOL bOk = WriteFile(hFile, arKey.data(), static_cast<DWORD>(arKey.size()), &nWritten, nullptr);
    const BOOL bFlushed = bOk ? FlushFileBuffers(hFile) : FALSE;
    const DWORD nError = GetLastError();
    CloseHandle(hFile);
    if (!bOk || !bFlushed || nWritten != arKey.size())
    {
        DeleteFileW(sPath.c_str());
        return StorageStatus::Error(StorageErrc::io_error, WinError(L"Cannot write portable vault key", nError));
    }
    return StorageStatus::Ok();
}

StorageStatus ValidateVaultKey(const std::string &sKey)
{
    if (sKey.empty() || sKey.size() > nKMaxKeyBytes)
    {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"Vault key is empty or too long");
    }
    return StorageStatus::Ok();
}

#endif

} // namespace

// Vault::Impl 独占数据库句柄和解锁密钥。锁定或析构时先清零主密钥，再关闭后端；
// 每条记录使用独立随机 nonce 和认证加密，读取时任何认证失败都视为损坏数据。
struct Vault::Impl
{
    explicit Impl(std::filesystem::path sVaultPath) : m_sPath(std::move(sVaultPath))
    {
    }
    std::filesystem::path m_sPath;
#if defined(SLINK_USE_LIBSODIUM)
    // 声明早于密钥与密文成员，逆序析构保证清零主密钥之后才释放跨实例锁。
    TVaultHandle m_tLifetimeLock;
#endif
    mutable std::mutex mutex;

#if defined(SLINK_USE_LIBSODIUM)
    bool m_bInitialized{false};
    std::uint64_t m_nOpsLimit{crypto_pwhash_OPSLIMIT_INTERACTIVE};
    std::uint64_t m_nMemoryLimit{crypto_pwhash_MEMLIMIT_INTERACTIVE};
    std::array<unsigned char, crypto_pwhash_SALTBYTES> m_arSalt{};
    EncryptedRecord m_tVerifier;
    std::map<std::string, EncryptedRecord> m_arRecords;
    SecureBuffer m_tMasterKey;
#endif
};

#if defined(SLINK_USE_LIBSODIUM)
namespace
{

template <typename VaultImpl>
StorageResult<SecureBuffer> DeriveKey(std::span<const std::byte> arPassword, const VaultImpl &tImpl)
{
    try
    {
        SecureBuffer tKey(crypto_aead_xchacha20poly1305_ietf_KEYBYTES);
        if (crypto_pwhash(reinterpret_cast<unsigned char *>(tKey.bytes().data()),
                          tKey.size(),
                          reinterpret_cast<const char *>(arPassword.data()),
                          static_cast<unsigned long long>(arPassword.size()),
                          tImpl.m_arSalt.data(),
                          tImpl.m_nOpsLimit,
                          static_cast<std::size_t>(tImpl.m_nMemoryLimit),
                          crypto_pwhash_ALG_ARGON2ID13) != 0)
        {
            return StorageResult<SecureBuffer>::Failure(
                StorageStatus::Error(StorageErrc::backend_error, L"Unable to allocate memory for Argon2id"));
        }
        return StorageResult<SecureBuffer>::Success(std::move(tKey));
    }
    catch (const std::bad_alloc &)
    {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Secure memory allocation failed"));
    }
}

StorageResult<EncryptedRecord> Encrypt(std::span<const std::byte> arPlaintext,
                                       std::span<const unsigned char> arAssociatedData,
                                       std::span<const std::byte> arKey)
{
    EncryptedRecord tRecord;
    randombytes_buf(tRecord.m_arNonce.data(), tRecord.m_arNonce.size());
    tRecord.m_arCiphertext.resize(arPlaintext.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long nCiphertextSize = 0;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(tRecord.m_arCiphertext.data(),
                                                   &nCiphertextSize,
                                                   reinterpret_cast<const unsigned char *>(arPlaintext.data()),
                                                   arPlaintext.size(),
                                                   arAssociatedData.data(),
                                                   arAssociatedData.size(),
                                                   nullptr,
                                                   tRecord.m_arNonce.data(),
                                                   reinterpret_cast<const unsigned char *>(arKey.data())) != 0)
    {
        return StorageResult<EncryptedRecord>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Secret encryption failed"));
    }
    tRecord.m_arCiphertext.resize(static_cast<std::size_t>(nCiphertextSize));
    return StorageResult<EncryptedRecord>::Success(std::move(tRecord));
}

StorageResult<SecureBuffer> Decrypt(const EncryptedRecord &tRecord,
                                    std::span<const unsigned char> arAssociatedData,
                                    std::span<const std::byte> arKey,
                                    StorageErrc tFailureCode)
{
    if (tRecord.m_arCiphertext.size() < crypto_aead_xchacha20poly1305_ietf_ABYTES)
    {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Encrypted record is truncated"));
    }
    try
    {
        SecureBuffer tPlaintext(tRecord.m_arCiphertext.size() - crypto_aead_xchacha20poly1305_ietf_ABYTES);
        unsigned long long nPlaintextSize = 0;
        if (crypto_aead_xchacha20poly1305_ietf_decrypt(reinterpret_cast<unsigned char *>(tPlaintext.bytes().data()),
                                                       &nPlaintextSize,
                                                       nullptr,
                                                       tRecord.m_arCiphertext.data(),
                                                       tRecord.m_arCiphertext.size(),
                                                       arAssociatedData.data(),
                                                       arAssociatedData.size(),
                                                       tRecord.m_arNonce.data(),
                                                       reinterpret_cast<const unsigned char *>(arKey.data())) != 0)
        {
            return StorageResult<SecureBuffer>::Failure(StorageStatus::Error(
                tFailureCode,
                tFailureCode == StorageErrc::authentication_failed ? L"Master password is incorrect"
                                                                   : L"Secret authentication failed"));
        }
        return StorageResult<SecureBuffer>::Success(std::move(tPlaintext));
    }
    catch (const std::bad_alloc &)
    {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Secure memory allocation failed"));
    }
}

template <typename VaultImpl> std::vector<std::byte> SerializeVault(const VaultImpl &tImpl)
{
    std::vector<std::byte> arOutput;
    arOutput.insert(arOutput.end(), arKVaultMagic.begin(), arKVaultMagic.end());
    AppendUnsigned<std::uint32_t>(arOutput, 1);
    AppendUnsigned<std::uint64_t>(arOutput, tImpl.m_nOpsLimit);
    AppendUnsigned<std::uint64_t>(arOutput, tImpl.m_nMemoryLimit);
    arOutput.insert(arOutput.end(),
                    reinterpret_cast<const std::byte *>(tImpl.m_arSalt.data()),
                    reinterpret_cast<const std::byte *>(tImpl.m_arSalt.data() + tImpl.m_arSalt.size()));
    arOutput.insert(
        arOutput.end(),
        reinterpret_cast<const std::byte *>(tImpl.m_tVerifier.m_arNonce.data()),
        reinterpret_cast<const std::byte *>(tImpl.m_tVerifier.m_arNonce.data() + tImpl.m_tVerifier.m_arNonce.size()));
    AppendUnsigned<std::uint32_t>(arOutput, static_cast<std::uint32_t>(tImpl.m_tVerifier.m_arCiphertext.size()));
    arOutput.insert(arOutput.end(),
                    reinterpret_cast<const std::byte *>(tImpl.m_tVerifier.m_arCiphertext.data()),
                    reinterpret_cast<const std::byte *>(tImpl.m_tVerifier.m_arCiphertext.data() +
                                                        tImpl.m_tVerifier.m_arCiphertext.size()));
    AppendUnsigned<std::uint32_t>(arOutput, static_cast<std::uint32_t>(tImpl.m_arRecords.size()));
    for (const auto &[key, record] : tImpl.m_arRecords)
    {
        AppendUnsigned<std::uint32_t>(arOutput, static_cast<std::uint32_t>(key.size()));
        AppendUnsigned<std::uint64_t>(arOutput, static_cast<std::uint64_t>(record.m_arCiphertext.size()));
        arOutput.insert(arOutput.end(),
                        reinterpret_cast<const std::byte *>(key.data()),
                        reinterpret_cast<const std::byte *>(key.data() + key.size()));
        arOutput.insert(arOutput.end(),
                        reinterpret_cast<const std::byte *>(record.m_arNonce.data()),
                        reinterpret_cast<const std::byte *>(record.m_arNonce.data() + record.m_arNonce.size()));
        arOutput.insert(
            arOutput.end(),
            reinterpret_cast<const std::byte *>(record.m_arCiphertext.data()),
            reinterpret_cast<const std::byte *>(record.m_arCiphertext.data() + record.m_arCiphertext.size()));
    }
    AppendUnsigned<std::uint64_t>(arOutput, Fnv1a(arOutput));
    return arOutput;
}

template <typename VaultImpl> StorageStatus DeserializeVault(std::span<const std::byte> arBytes, VaultImpl &tImpl)
{
    constexpr std::size_t nFixedMinimum = arKVaultMagic.size() + 4 + 8 + 8 + crypto_pwhash_SALTBYTES +
                                          crypto_aead_xchacha20poly1305_ietf_NPUBBYTES + 4 + 4 + 8;
    if (arBytes.size() < nFixedMinimum || !std::equal(arKVaultMagic.begin(), arKVaultMagic.end(), arBytes.begin()))
    {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid vault header");
    }
    const auto tPayload = arBytes.first(arBytes.size() - sizeof(std::uint64_t));
    std::size_t nChecksumCursor = tPayload.size();
    std::uint64_t nStoredChecksum = 0;
    if (!ReadUnsigned(arBytes, nChecksumCursor, nStoredChecksum) || nStoredChecksum != Fnv1a(tPayload))
    {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Vault checksum mismatch");
    }

    std::size_t nCursor = arKVaultMagic.size();
    std::uint32_t nVersion = 0;
    if (!ReadUnsigned(tPayload, nCursor, nVersion) || nVersion != 1 ||
        !ReadUnsigned(tPayload, nCursor, tImpl.m_nOpsLimit) || !ReadUnsigned(tPayload, nCursor, tImpl.m_nMemoryLimit) ||
        tImpl.m_nOpsLimit < crypto_pwhash_OPSLIMIT_MIN || tImpl.m_nOpsLimit > crypto_pwhash_OPSLIMIT_SENSITIVE ||
        tImpl.m_nMemoryLimit < crypto_pwhash_MEMLIMIT_MIN || tImpl.m_nMemoryLimit > 1024ULL * 1024ULL * 1024ULL)
    {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Unsupported vault parameters");
    }
    if (tPayload.size() - nCursor < tImpl.m_arSalt.size() + tImpl.m_tVerifier.m_arNonce.size())
    {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Vault header is truncated");
    }
    std::memcpy(tImpl.m_arSalt.data(), tPayload.data() + nCursor, tImpl.m_arSalt.size());
    nCursor += tImpl.m_arSalt.size();
    std::memcpy(tImpl.m_tVerifier.m_arNonce.data(), tPayload.data() + nCursor, tImpl.m_tVerifier.m_arNonce.size());
    nCursor += tImpl.m_tVerifier.m_arNonce.size();
    std::uint32_t nVerifierSize = 0;
    if (!ReadUnsigned(tPayload, nCursor, nVerifierSize) ||
        nVerifierSize != arKVerifier.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES ||
        tPayload.size() - nCursor < nVerifierSize)
    {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid vault verifier");
    }
    tImpl.m_tVerifier.m_arCiphertext.assign(
        reinterpret_cast<const unsigned char *>(tPayload.data() + nCursor),
        reinterpret_cast<const unsigned char *>(tPayload.data() + nCursor + nVerifierSize));
    nCursor += nVerifierSize;

    std::uint32_t nCount = 0;
    if (!ReadUnsigned(tPayload, nCursor, nCount) || nCount > 1'000'000)
    {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid vault record count");
    }
    for (std::uint32_t nIndex = 0; nIndex < nCount; ++nIndex)
    {
        std::uint32_t nKeySize = 0;
        std::uint64_t nCipherSize = 0;
        if (!ReadUnsigned(tPayload, nCursor, nKeySize) || !ReadUnsigned(tPayload, nCursor, nCipherSize) ||
            nKeySize == 0 || nKeySize > nKMaxKeyBytes ||
            nCipherSize > nKMaxSecretBytes + crypto_aead_xchacha20poly1305_ietf_ABYTES ||
            tPayload.size() - nCursor < nKeySize + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES + nCipherSize)
        {
            return StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid vault record");
        }
        std::string sKey(reinterpret_cast<const char *>(tPayload.data() + nCursor), nKeySize);
        nCursor += nKeySize;
        EncryptedRecord tRecord;
        std::memcpy(tRecord.m_arNonce.data(), tPayload.data() + nCursor, tRecord.m_arNonce.size());
        nCursor += tRecord.m_arNonce.size();
        tRecord.m_arCiphertext.assign(reinterpret_cast<const unsigned char *>(tPayload.data() + nCursor),
                                      reinterpret_cast<const unsigned char *>(tPayload.data() + nCursor + nCipherSize));
        nCursor += static_cast<std::size_t>(nCipherSize);
        if (!tImpl.m_arRecords.emplace(std::move(sKey), std::move(tRecord)).second)
        {
            return StorageStatus::Error(StorageErrc::corrupt_data, L"Duplicate vault record");
        }
    }
    if (nCursor != tPayload.size())
    {
        return StorageStatus::Error(StorageErrc::corrupt_data, L"Trailing vault data");
    }
    tImpl.m_bInitialized = true;
    return StorageStatus::Ok();
}

template <typename VaultImpl> StorageStatus SaveVault(const VaultImpl &tImpl)
{
    const auto tBytes = SerializeVault(tImpl);
    if (tBytes.size() > nKMaxVaultBytes)
    {
        return StorageStatus::Error(StorageErrc::io_error, L"Vault exceeds its size limit");
    }
    return WriteVaultAtomically(tImpl.m_sPath, tBytes);
}

// 保存会分配序列化缓冲，也可能在打开临时文件前抛异常。旧节点必须一直保留到提交
// 成功；node_type 的恢复不分配内存，因此 OOM 回滚本身不会再次依赖分配器。
template <typename Records> struct TRecordRollback
{
    Records &m_tRecords;
    const std::string &m_sKey;
    typename Records::node_type m_tPrevious;
    bool m_bCommitted{};
    ~TRecordRollback()
    {
        if (m_bCommitted)
        {
            return;
        }
        m_tRecords.erase(m_sKey);
        if (!m_tPrevious.empty())
        {
            m_tRecords.insert(std::move(m_tPrevious));
        }
    }
};

} // namespace
#endif

Vault::Vault(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
Vault::~Vault()
{
    Lock();
}
Vault::Vault(Vault &&) noexcept = default;
Vault &Vault::operator=(Vault &&) noexcept = default;

bool Vault::IsSupported() noexcept
{
#if defined(SLINK_USE_LIBSODIUM)
    return true;
#else
    return false;
#endif
}

StorageResult<std::unique_ptr<Vault>> Vault::Open(const std::filesystem::path &sVaultPath)
{
#if !defined(SLINK_USE_LIBSODIUM)
    (void)vault_path;
    return StorageResult<std::unique_ptr<Vault>>::Failure(UnsupportedStatus());
#else
    // 先初始化 libsodium 并验证绝对路径，再只读取/反序列化密文结构；Open 不自动解锁，
    // 主密钥在 Unlock/UnlockPortable 成功前始终为空。
    if (sodium_init() < 0)
    {
        return StorageResult<std::unique_ptr<Vault>>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"libsodium initialization failed"));
    }
    if (sVaultPath.empty() || !sVaultPath.is_absolute() || sVaultPath.filename().empty())
    {
        return StorageResult<std::unique_ptr<Vault>>::Failure(
            StorageStatus::Error(StorageErrc::invalid_argument, L"Vault path must be absolute"));
    }
    std::error_code tError;
    if (!std::filesystem::is_directory(sVaultPath.parent_path(), tError) || tError)
    {
        return StorageResult<std::unique_ptr<Vault>>::Failure(
            StorageStatus::Error(StorageErrc::io_error, L"Vault parent directory does not exist"));
    }
    auto tRequested = NormalizeVaultParent(sVaultPath.lexically_normal());
    if (!tRequested)
    {
        return StorageResult<std::unique_ptr<Vault>>::Failure(tRequested.status());
    }
    auto tImpl = std::make_unique<Impl>(std::move(tRequested).value());
    if (auto tStatus = AcquireVaultLock(tImpl->m_sPath, tImpl->m_tLifetimeLock); !tStatus)
    {
        return StorageResult<std::unique_ptr<Vault>>::Failure(std::move(tStatus));
    }
    auto tNormalized = NormalizeVaultPath(tImpl->m_sPath);
    if (!tNormalized)
    {
        return StorageResult<std::unique_ptr<Vault>>::Failure(tNormalized.status());
    }
    const auto tSamePath =
        CompareStringOrdinal(tImpl->m_sPath.c_str(), -1, tNormalized.value().c_str(), -1, TRUE) == CSTR_EQUAL;
    if (!tSamePath)
    {
        // 文件符号链接或短文件名还可能指向另一个目标名。先拿目标锁再释放过渡锁，
        // 全程非阻塞，既不留未保护窗口，也不会因两个别名的竞争形成等待死锁。
        TVaultHandle tTargetLock;
        if (auto tStatus = AcquireVaultLock(tNormalized.value(), tTargetLock); !tStatus)
        {
            return StorageResult<std::unique_ptr<Vault>>::Failure(std::move(tStatus));
        }
        tImpl->m_tLifetimeLock = std::move(tTargetLock);
    }
    tImpl->m_sPath = std::move(tNormalized).value();
    auto tBytes = ReadVaultFile(tImpl->m_sPath);
    if (tBytes)
    {
        if (auto tStatus = DeserializeVault(tBytes.value(), *tImpl); !tStatus)
        {
            return StorageResult<std::unique_ptr<Vault>>::Failure(std::move(tStatus));
        }
    }
    else if (tBytes.status().code != StorageErrc::not_found)
    {
        return StorageResult<std::unique_ptr<Vault>>::Failure(tBytes.status());
    }
    return StorageResult<std::unique_ptr<Vault>>::Success(std::unique_ptr<Vault>(new Vault(std::move(tImpl))));
#endif
}

StorageStatus Vault::Initialize(std::span<const std::byte> arMasterPassword)
{
#if !defined(SLINK_USE_LIBSODIUM)
    (void)master_password;
    return UnsupportedStatus();
#else
    if (arMasterPassword.empty())
    {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"Master password must not be empty");
    }
    std::scoped_lock tLock(m_pImpl->mutex);
    if (m_pImpl->m_bInitialized || std::filesystem::exists(m_pImpl->m_sPath))
    {
        return StorageStatus::Error(StorageErrc::already_exists, L"Vault already exists");
    }
    randombytes_buf(m_pImpl->m_arSalt.data(), m_pImpl->m_arSalt.size());
    auto tKey = DeriveKey(arMasterPassword, *m_pImpl);
    if (!tKey)
    {
        return tKey.status();
    }
    const auto tVerifierPlaintext =
        std::span<const std::byte>(reinterpret_cast<const std::byte *>(arKVerifier.data()), arKVerifier.size());
    auto tVerifier = Encrypt(tVerifierPlaintext, arKVerifierAad, tKey.value().bytes());
    if (!tVerifier)
    {
        return tVerifier.status();
    }
    m_pImpl->m_tVerifier = std::move(tVerifier).value();
    m_pImpl->m_tMasterKey = std::move(tKey).value();
    m_pImpl->m_bInitialized = true;
    struct TInitializeRollback
    {
        Impl &m_tImpl;
        bool m_bCommitted{};
        ~TInitializeRollback()
        {
            if (!m_bCommitted)
            {
                m_tImpl.m_tMasterKey = {};
                m_tImpl.m_tVerifier = {};
                m_tImpl.m_bInitialized = false;
            }
        }
    } tRollback{*m_pImpl};
    auto tStatus = SaveVault(*m_pImpl);
    tRollback.m_bCommitted = tStatus.ok();
    return tStatus;
#endif
}

StorageStatus Vault::Unlock(std::span<const std::byte> arMasterPassword)
{
#if !defined(SLINK_USE_LIBSODIUM)
    (void)master_password;
    return UnsupportedStatus();
#else
    std::scoped_lock tLock(m_pImpl->mutex);
    if (!m_pImpl->m_bInitialized)
    {
        return StorageStatus::Error(StorageErrc::not_found, L"Vault is not initialized");
    }
    auto tKey = DeriveKey(arMasterPassword, *m_pImpl);
    if (!tKey)
    {
        return tKey.status();
    }
    auto tVerifier =
        Decrypt(m_pImpl->m_tVerifier, arKVerifierAad, tKey.value().bytes(), StorageErrc::authentication_failed);
    if (!tVerifier || tVerifier.value().size() != arKVerifier.size() ||
        sodium_memcmp(tVerifier.value().bytes().data(), arKVerifier.data(), arKVerifier.size()) != 0)
    {
        return StorageStatus::Error(StorageErrc::authentication_failed, L"Master password is incorrect");
    }
    m_pImpl->m_tMasterKey = std::move(tKey).value();
    return StorageStatus::Ok();
#endif
}

StorageStatus Vault::UnlockPortable()
{
#if !defined(SLINK_USE_LIBSODIUM)
    return UnsupportedStatus();
#else
    // 步骤 1：读取同目录 vault.key；首次运行生成 256 位随机密钥并原子写入。该模式
    // 实现便携自动解锁，不依赖 Windows 凭据管理器或用户配置目录。
    if (is_unlocked())
    {
        return StorageStatus::Ok();
    }

    const std::filesystem::path sKeyPath = m_pImpl->m_sPath.parent_path() / L"vault.key";
    auto tPortableKey = ReadPortableKey(sKeyPath);
    if (!tPortableKey && tPortableKey.status().code != StorageErrc::not_found)
    {
        return tPortableKey.status();
    }

    if (!tPortableKey)
    {
        SecureBuffer tGenerated(nKPortableKeyBytes);
        randombytes_buf(tGenerated.bytes().data(), tGenerated.size());
        if (auto tStatus = WritePortableKey(sKeyPath, tGenerated.bytes()); !tStatus)
        {
            return tStatus;
        }
        tPortableKey = StorageResult<SecureBuffer>::Success(std::move(tGenerated));
    }

    // 步骤 2：已有 vault.db 用密钥校验 verifier，新库则用同一密钥初始化。无论结果
    // 如何，portable_key 都由 RAII 在正常返回和异常展开时清零，只保留锁页 master_key。
    bool bInitialized = false;
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        bInitialized = m_pImpl->m_bInitialized;
    }
    const auto tBytes = tPortableKey.value().bytes();
    return bInitialized ? Unlock(tBytes) : Initialize(tBytes);
#endif
}

void Vault::Lock() noexcept
{
#if defined(SLINK_USE_LIBSODIUM)
    if (m_pImpl)
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        m_pImpl->m_tMasterKey = {};
    }
#endif
}

bool Vault::is_unlocked() const noexcept
{
#if defined(SLINK_USE_LIBSODIUM)
    if (!m_pImpl)
    {
        return false;
    }
    std::scoped_lock tLock(m_pImpl->mutex);
    return !m_pImpl->m_tMasterKey.empty();
#else
    return false;
#endif
}

StorageStatus Vault::Put(std::string sKey, std::span<const std::byte> arSecret)
{
#if !defined(SLINK_USE_LIBSODIUM)
    (void)key;
    (void)secret;
    return UnsupportedStatus();
#else
    if (auto tStatus = ValidateVaultKey(sKey); !tStatus)
    {
        return tStatus;
    }
    if (arSecret.size() > nKMaxSecretBytes)
    {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"Secret is too large");
    }
    std::scoped_lock tLock(m_pImpl->mutex);
    if (m_pImpl->m_tMasterKey.empty())
    {
        return StorageStatus::Error(StorageErrc::locked, L"Vault is locked");
    }
    const auto tAad = std::span<const unsigned char>(reinterpret_cast<const unsigned char *>(sKey.data()), sKey.size());
    auto tEncrypted = Encrypt(arSecret, tAad, m_pImpl->m_tMasterKey.bytes());
    if (!tEncrypted)
    {
        return tEncrypted.status();
    }
    TRecordRollback tRollback{m_pImpl->m_arRecords, sKey, m_pImpl->m_arRecords.extract(sKey)};
    m_pImpl->m_arRecords.emplace(sKey, std::move(tEncrypted).value());
    auto tStatus = SaveVault(*m_pImpl);
    tRollback.m_bCommitted = tStatus.ok();
    return tStatus;
#endif
}

StorageResult<SecureBuffer> Vault::Get(const std::string &sKey) const
{
#if !defined(SLINK_USE_LIBSODIUM)
    (void)key;
    return StorageResult<SecureBuffer>::Failure(UnsupportedStatus());
#else
    if (auto tStatus = ValidateVaultKey(sKey); !tStatus)
    {
        return StorageResult<SecureBuffer>::Failure(std::move(tStatus));
    }
    std::scoped_lock tLock(m_pImpl->mutex);
    if (m_pImpl->m_tMasterKey.empty())
    {
        return StorageResult<SecureBuffer>::Failure(StorageStatus::Error(StorageErrc::locked, L"Vault is locked"));
    }
    const auto tFound = m_pImpl->m_arRecords.find(sKey);
    if (tFound == m_pImpl->m_arRecords.end())
    {
        return StorageResult<SecureBuffer>::Failure(
            StorageStatus::Error(StorageErrc::not_found, L"Secret does not exist"));
    }
    const auto tAad = std::span<const unsigned char>(reinterpret_cast<const unsigned char *>(sKey.data()), sKey.size());
    return Decrypt(tFound->second, tAad, m_pImpl->m_tMasterKey.bytes(), StorageErrc::corrupt_data);
#endif
}

StorageStatus Vault::Remove(const std::string &sKey)
{
#if !defined(SLINK_USE_LIBSODIUM)
    (void)key;
    return UnsupportedStatus();
#else
    if (auto tStatus = ValidateVaultKey(sKey); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(m_pImpl->mutex);
    if (m_pImpl->m_tMasterKey.empty())
    {
        return StorageStatus::Error(StorageErrc::locked, L"Vault is locked");
    }
    auto tOld = m_pImpl->m_arRecords.extract(sKey);
    if (tOld.empty())
    {
        return StorageStatus::Error(StorageErrc::not_found, L"Secret does not exist");
    }
    TRecordRollback tRollback{m_pImpl->m_arRecords, sKey, std::move(tOld)};
    auto tStatus = SaveVault(*m_pImpl);
    tRollback.m_bCommitted = tStatus.ok();
    return tStatus;
#endif
}

} // namespace SLink::storage
