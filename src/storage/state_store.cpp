// SQLite state.db 键值后端实现，使用 namespace + key 作为稳定主键，并提供显式 Flush。
#include "storage/state_store.h"

#ifndef _WIN32
#error StateStore is a Windows-only implementation
#endif

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <type_traits>
#include <utility>

#if defined(SLINK_USE_SQLITE)
#include <sqlite3.h>
#endif

namespace SLink::storage
{
namespace
{

constexpr std::size_t nKMaxDatabaseBytes = 256ULL * 1024ULL * 1024ULL;
constexpr std::size_t nKMaxNameBytes = 4096;
constexpr std::size_t nKMaxValueBytes = 64ULL * 1024ULL * 1024ULL;

StorageStatus ValidateEntry(const std::string &sNameSpace, const std::string &sKey, std::size_t nValueSize = 0)
{
    if (sNameSpace.empty() || sKey.empty())
    {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"State namespace and key must not be empty");
    }
    if (sNameSpace.size() > nKMaxNameBytes || sKey.size() > nKMaxNameBytes || nValueSize > nKMaxValueBytes)
    {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"State namespace, key, or value exceeds its limit");
    }
    return StorageStatus::Ok();
}

std::wstring LastErrorMessage(const wchar_t *pOperation, DWORD nError)
{
    return std::wstring(pOperation) + L" (Windows error " + std::to_wstring(nError) + L")";
}

StorageResult<std::vector<std::byte>> ReadFile(const std::filesystem::path &sPath)
{
    HANDLE hFile = CreateFileW(
        sPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        const DWORD nError = GetLastError();
        if (nError == ERROR_FILE_NOT_FOUND || nError == ERROR_PATH_NOT_FOUND)
        {
            return StorageResult<std::vector<std::byte>>::Failure(
                StorageStatus::Error(StorageErrc::not_found, L"State file does not exist"));
        }
        return StorageResult<std::vector<std::byte>>::Failure(
            StorageStatus::Error(StorageErrc::io_error, LastErrorMessage(L"Cannot open state file", nError)));
    }

    LARGE_INTEGER tSize{};
    if (!GetFileSizeEx(hFile, &tSize) || tSize.QuadPart < 0 ||
        static_cast<unsigned long long>(tSize.QuadPart) > nKMaxDatabaseBytes)
    {
        const DWORD nError = GetLastError();
        CloseHandle(hFile);
        return StorageResult<std::vector<std::byte>>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data,
                                 nError == ERROR_SUCCESS ? L"State file is too large"
                                                         : LastErrorMessage(L"Cannot inspect state file", nError)));
    }

    std::vector<std::byte> arBytes(static_cast<std::size_t>(tSize.QuadPart));
    std::size_t nOffset = 0;
    while (nOffset < arBytes.size())
    {
        const DWORD nChunk =
            static_cast<DWORD>((std::min<std::size_t>)(arBytes.size() - nOffset, std::numeric_limits<DWORD>::max()));
        DWORD nRead = 0;
        if (!::ReadFile(hFile, arBytes.data() + nOffset, nChunk, &nRead, nullptr) || nRead == 0)
        {
            const DWORD nError = GetLastError();
            CloseHandle(hFile);
            return StorageResult<std::vector<std::byte>>::Failure(
                StorageStatus::Error(StorageErrc::io_error, LastErrorMessage(L"Cannot read state file", nError)));
        }
        nOffset += nRead;
    }
    CloseHandle(hFile);
    return StorageResult<std::vector<std::byte>>::Success(std::move(arBytes));
}

StorageStatus WriteFileAtomically(const std::filesystem::path &sPath, std::span<const std::byte> arBytes)
{
    auto tPending = sPath;
    tPending += L".pending";
    HANDLE hFile =
        CreateFileW(tPending.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        return StorageStatus::Error(StorageErrc::io_error,
                                    LastErrorMessage(L"Cannot create pending state file", GetLastError()));
    }

    std::size_t nOffset = 0;
    while (nOffset < arBytes.size())
    {
        const DWORD nChunk =
            static_cast<DWORD>((std::min<std::size_t>)(arBytes.size() - nOffset, std::numeric_limits<DWORD>::max()));
        DWORD nWritten = 0;
        if (!WriteFile(hFile, arBytes.data() + nOffset, nChunk, &nWritten, nullptr) || nWritten == 0)
        {
            const DWORD nError = GetLastError();
            CloseHandle(hFile);
            DeleteFileW(tPending.c_str());
            return StorageStatus::Error(StorageErrc::io_error, LastErrorMessage(L"Cannot write state file", nError));
        }
        nOffset += nWritten;
    }
    if (!FlushFileBuffers(hFile))
    {
        const DWORD nError = GetLastError();
        CloseHandle(hFile);
        DeleteFileW(tPending.c_str());
        return StorageStatus::Error(StorageErrc::io_error, LastErrorMessage(L"Cannot flush state file", nError));
    }
    CloseHandle(hFile);

    if (!MoveFileExW(tPending.c_str(), sPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        const DWORD nError = GetLastError();
        DeleteFileW(tPending.c_str());
        return StorageStatus::Error(StorageErrc::io_error, LastErrorMessage(L"Cannot replace state file", nError));
    }
    return StorageStatus::Ok();
}

#if !defined(SLINK_USE_SQLITE)

using StateKey = std::pair<std::string, std::string>;
using StateMap = std::map<StateKey, std::vector<std::byte>>;
constexpr std::array<std::byte, 8> kStateMagic{std::byte{'S'},
                                               std::byte{'W'},
                                               std::byte{'S'},
                                               std::byte{'T'},
                                               std::byte{'A'},
                                               std::byte{'T'},
                                               std::byte{'E'},
                                               std::byte{'1'}};

template <typename UInt> void AppendUnsigned(std::vector<std::byte> &output, UInt value)
{
    static_assert(std::is_unsigned_v<UInt>);
    for (std::size_t i = 0; i < sizeof(UInt); ++i)
    {
        output.push_back(static_cast<std::byte>((value >> (i * 8)) & 0xff));
    }
}

template <typename UInt> bool ReadUnsigned(std::span<const std::byte> input, std::size_t &cursor, UInt &value)
{
    static_assert(std::is_unsigned_v<UInt>);
    if (input.size() - (std::min)(input.size(), cursor) < sizeof(UInt))
    {
        return false;
    }
    value = 0;
    for (std::size_t i = 0; i < sizeof(UInt); ++i)
    {
        value |= static_cast<UInt>(std::to_integer<unsigned char>(input[cursor + i])) << (i * 8);
    }
    cursor += sizeof(UInt);
    return true;
}

std::uint64_t Fnv1a(std::span<const std::byte> bytes)
{
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto byte : bytes)
    {
        hash ^= std::to_integer<unsigned char>(byte);
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::vector<std::byte> Serialize(const StateMap &entries)
{
    std::vector<std::byte> output;
    output.insert(output.end(), kStateMagic.begin(), kStateMagic.end());
    AppendUnsigned<std::uint32_t>(output, 1);
    AppendUnsigned<std::uint32_t>(output, static_cast<std::uint32_t>(entries.size()));
    for (const auto &[compound_key, value] : entries)
    {
        const auto &[name_space, key] = compound_key;
        AppendUnsigned<std::uint32_t>(output, static_cast<std::uint32_t>(name_space.size()));
        AppendUnsigned<std::uint32_t>(output, static_cast<std::uint32_t>(key.size()));
        AppendUnsigned<std::uint64_t>(output, static_cast<std::uint64_t>(value.size()));
        output.insert(output.end(),
                      reinterpret_cast<const std::byte *>(name_space.data()),
                      reinterpret_cast<const std::byte *>(name_space.data() + name_space.size()));
        output.insert(output.end(),
                      reinterpret_cast<const std::byte *>(key.data()),
                      reinterpret_cast<const std::byte *>(key.data() + key.size()));
        output.insert(output.end(), value.begin(), value.end());
    }
    AppendUnsigned<std::uint64_t>(output, Fnv1a(output));
    return output;
}

StorageResult<StateMap> Deserialize(std::span<const std::byte> bytes)
{
    if (bytes.size() < kStateMagic.size() + 4 + 4 + 8 ||
        !std::equal(kStateMagic.begin(), kStateMagic.end(), bytes.begin()))
    {
        return StorageResult<StateMap>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid state file header"));
    }

    const std::span payload = bytes.first(bytes.size() - sizeof(std::uint64_t));
    std::size_t checksum_cursor = payload.size();
    std::uint64_t stored_checksum = 0;
    if (!ReadUnsigned(bytes, checksum_cursor, stored_checksum) || stored_checksum != Fnv1a(payload))
    {
        return StorageResult<StateMap>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"State file checksum mismatch"));
    }

    std::size_t cursor = kStateMagic.size();
    std::uint32_t version = 0;
    std::uint32_t count = 0;
    if (!ReadUnsigned(payload, cursor, version) || version != 1 || !ReadUnsigned(payload, cursor, count) ||
        count > 1'000'000)
    {
        return StorageResult<StateMap>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Unsupported state file format"));
    }

    StateMap entries;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        std::uint32_t namespace_size = 0;
        std::uint32_t key_size = 0;
        std::uint64_t value_size = 0;
        if (!ReadUnsigned(payload, cursor, namespace_size) || !ReadUnsigned(payload, cursor, key_size) ||
            !ReadUnsigned(payload, cursor, value_size) || namespace_size == 0 || key_size == 0 ||
            namespace_size > kMaxNameBytes || key_size > kMaxNameBytes || value_size > kMaxValueBytes ||
            value_size + namespace_size + key_size > payload.size() - cursor)
        {
            return StorageResult<StateMap>::Failure(
                StorageStatus::Error(StorageErrc::corrupt_data, L"Invalid entry in state file"));
        }
        const auto *namespace_data = reinterpret_cast<const char *>(payload.data() + cursor);
        std::string name_space(namespace_data, namespace_size);
        cursor += namespace_size;
        const auto *key_data = reinterpret_cast<const char *>(payload.data() + cursor);
        std::string key(key_data, key_size);
        cursor += key_size;
        std::vector<std::byte> value(payload.begin() + static_cast<std::ptrdiff_t>(cursor),
                                     payload.begin() + static_cast<std::ptrdiff_t>(cursor + value_size));
        cursor += static_cast<std::size_t>(value_size);
        if (!entries.emplace(StateKey{std::move(name_space), std::move(key)}, std::move(value)).second)
        {
            return StorageResult<StateMap>::Failure(
                StorageStatus::Error(StorageErrc::corrupt_data, L"Duplicate entry in state file"));
        }
    }
    if (cursor != payload.size())
    {
        return StorageResult<StateMap>::Failure(
            StorageStatus::Error(StorageErrc::corrupt_data, L"Trailing data in state file"));
    }
    return StorageResult<StateMap>::Success(std::move(entries));
}

#endif

} // namespace

struct StateStore::Impl
{
    explicit Impl(std::filesystem::path sStorePath) : m_sPath(std::move(sStorePath))
    {
    }
    std::filesystem::path m_sPath;
    mutable std::mutex mutex;

#if defined(SLINK_USE_SQLITE)
    sqlite3 *m_pDatabase{nullptr};
#else
    StateMap entries;
    bool dirty{false};
#endif
};

StateStore::StateStore(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}

StateStore::~StateStore()
{
    if (!m_pImpl)
    {
        return;
    }
#if defined(SLINK_USE_SQLITE)
    if (m_pImpl->m_pDatabase != nullptr)
    {
        sqlite3_close_v2(m_pImpl->m_pDatabase);
        m_pImpl->m_pDatabase = nullptr;
    }
#else
    Flush();
#endif
}

StateStore::StateStore(StateStore &&) noexcept = default;
StateStore &StateStore::operator=(StateStore &&tOther) noexcept
{
    if (this != &tOther)
    {
#if defined(SLINK_USE_SQLITE)
        if (m_pImpl && m_pImpl->m_pDatabase != nullptr)
        {
            sqlite3_close_v2(m_pImpl->m_pDatabase);
            m_pImpl->m_pDatabase = nullptr;
        }
#else
        if (impl_)
        {
            Flush();
        }
#endif
        m_pImpl = std::move(tOther.m_pImpl);
    }
    return *this;
}

StorageResult<std::unique_ptr<StateStore>> StateStore::Open(const std::filesystem::path &sDatabasePath)
{
    if (sDatabasePath.empty() || !sDatabasePath.is_absolute())
    {
        return StorageResult<std::unique_ptr<StateStore>>::Failure(
            StorageStatus::Error(StorageErrc::invalid_argument, L"State database path must be absolute"));
    }
    std::error_code tError;
    if (!std::filesystem::is_directory(sDatabasePath.parent_path(), tError) || tError)
    {
        return StorageResult<std::unique_ptr<StateStore>>::Failure(
            StorageStatus::Error(StorageErrc::io_error, L"State database parent directory does not exist"));
    }

    auto tImpl = std::make_unique<Impl>(sDatabasePath.lexically_normal());
#if defined(SLINK_USE_SQLITE)
    const int nOpenResult = sqlite3_open16(tImpl->m_sPath.c_str(), &tImpl->m_pDatabase);
    if (nOpenResult != SQLITE_OK)
    {
        const char *pDetail = tImpl->m_pDatabase ? sqlite3_errmsg(tImpl->m_pDatabase) : "unknown error";
        std::wstring sMessage(L"Cannot open SQLite state database: ");
        while (*pDetail != '\0')
        {
            sMessage.push_back(static_cast<unsigned char>(*pDetail++));
        }
        if (tImpl->m_pDatabase)
        {
            sqlite3_close_v2(tImpl->m_pDatabase);
            tImpl->m_pDatabase = nullptr;
        }
        return StorageResult<std::unique_ptr<StateStore>>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, std::move(sMessage)));
    }
    constexpr char chSchema[] = "PRAGMA journal_mode=WAL;"
                                "PRAGMA synchronous=NORMAL;"
                                // SQLite must not spill temporary query structures to the process or
                                // user TEMP directory; every internal artifact stays beside the EXE.
                                "PRAGMA temp_store=MEMORY;"
                                "CREATE TABLE IF NOT EXISTS app_state("
                                "namespace TEXT NOT NULL,key TEXT NOT NULL,value BLOB NOT NULL,"
                                "PRIMARY KEY(namespace,key)) WITHOUT ROWID;";
    char *pSqliteError = nullptr;
    if (sqlite3_exec(tImpl->m_pDatabase, chSchema, nullptr, nullptr, &pSqliteError) != SQLITE_OK)
    {
        std::wstring sMessage(L"Cannot initialize SQLite state database");
        if (pSqliteError)
        {
            sMessage.append(L": ");
            const char *pCursor = pSqliteError;
            while (*pCursor != '\0')
            {
                sMessage.push_back(static_cast<unsigned char>(*pCursor++));
            }
        }
        sqlite3_free(pSqliteError);
        sqlite3_close_v2(tImpl->m_pDatabase);
        tImpl->m_pDatabase = nullptr;
        return StorageResult<std::unique_ptr<StateStore>>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, std::move(sMessage)));
    }
#else
    auto bytes = ReadFile(impl->path);
    if (bytes)
    {
        auto parsed = Deserialize(bytes.value());
        if (!parsed)
        {
            return StorageResult<std::unique_ptr<StateStore>>::Failure(parsed.status());
        }
        impl->entries = std::move(parsed).value();
    }
    else if (bytes.status().code != StorageErrc::not_found)
    {
        return StorageResult<std::unique_ptr<StateStore>>::Failure(bytes.status());
    }
#endif
    return StorageResult<std::unique_ptr<StateStore>>::Success(
        std::unique_ptr<StateStore>(new StateStore(std::move(tImpl))));
}

StorageStatus StateStore::Set(std::string sNameSpace, std::string sKey, std::span<const std::byte> arValue)
{
    if (auto tStatus = ValidateEntry(sNameSpace, sKey, arValue.size()); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(m_pImpl->mutex);
#if defined(SLINK_USE_SQLITE)
    sqlite3_stmt *pStatement = nullptr;
    constexpr char chSql[] = "INSERT INTO app_state(namespace,key,value) VALUES(?1,?2,?3)"
                             " ON CONFLICT(namespace,key) DO UPDATE SET value=excluded.value";
    if (sqlite3_prepare_v2(m_pImpl->m_pDatabase, chSql, -1, &pStatement, nullptr) != SQLITE_OK)
    {
        return StorageStatus::Error(StorageErrc::backend_error, L"Cannot prepare state update");
    }
    sqlite3_bind_text(pStatement, 1, sNameSpace.data(), static_cast<int>(sNameSpace.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(pStatement, 2, sKey.data(), static_cast<int>(sKey.size()), SQLITE_TRANSIENT);
    if (arValue.empty())
    {
        sqlite3_bind_zeroblob(pStatement, 3, 0);
    }
    else
    {
        sqlite3_bind_blob64(pStatement, 3, arValue.data(), arValue.size(), SQLITE_TRANSIENT);
    }
    const int nResult = sqlite3_step(pStatement);
    sqlite3_finalize(pStatement);
    return nResult == SQLITE_DONE ? StorageStatus::Ok()
                                  : StorageStatus::Error(StorageErrc::backend_error, L"Cannot update state");
#else
    impl_->entries[{std::move(name_space), std::move(key)}] = std::vector<std::byte>(value.begin(), value.end());
    impl_->dirty = true;
    return StorageStatus::Ok();
#endif
}

StorageResult<std::vector<std::byte>> StateStore::Get(const std::string &sNameSpace, const std::string &sKey) const
{
    if (auto tStatus = ValidateEntry(sNameSpace, sKey); !tStatus)
    {
        return StorageResult<std::vector<std::byte>>::Failure(std::move(tStatus));
    }
    std::scoped_lock tLock(m_pImpl->mutex);
#if defined(SLINK_USE_SQLITE)
    sqlite3_stmt *pStatement = nullptr;
    constexpr char chSql[] = "SELECT value FROM app_state WHERE namespace=?1 AND key=?2";
    if (sqlite3_prepare_v2(m_pImpl->m_pDatabase, chSql, -1, &pStatement, nullptr) != SQLITE_OK)
    {
        return StorageResult<std::vector<std::byte>>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Cannot prepare state query"));
    }
    sqlite3_bind_text(pStatement, 1, sNameSpace.data(), static_cast<int>(sNameSpace.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(pStatement, 2, sKey.data(), static_cast<int>(sKey.size()), SQLITE_TRANSIENT);
    const int nResult = sqlite3_step(pStatement);
    if (nResult == SQLITE_ROW)
    {
        const auto tSize = sqlite3_column_bytes(pStatement, 0);
        const auto *pData = static_cast<const std::byte *>(sqlite3_column_blob(pStatement, 0));
        std::vector<std::byte> arValue;
        if (tSize > 0)
        {
            arValue.assign(pData, pData + tSize);
        }
        sqlite3_finalize(pStatement);
        return StorageResult<std::vector<std::byte>>::Success(std::move(arValue));
    }
    sqlite3_finalize(pStatement);
    return StorageResult<std::vector<std::byte>>::Failure(
        StorageStatus::Error(nResult == SQLITE_DONE ? StorageErrc::not_found : StorageErrc::backend_error,
                             nResult == SQLITE_DONE ? L"State entry does not exist" : L"Cannot query state"));
#else
    const auto found = impl_->entries.find({name_space, key});
    if (found == impl_->entries.end())
    {
        return StorageResult<std::vector<std::byte>>::Failure(
            StorageStatus::Error(StorageErrc::not_found, L"State entry does not exist"));
    }
    return StorageResult<std::vector<std::byte>>::Success(found->second);
#endif
}

StorageResult<std::vector<StateEntry>> StateStore::List(const std::string &sNameSpace) const
{
    if (sNameSpace.empty() || sNameSpace.size() > nKMaxNameBytes)
    {
        return StorageResult<std::vector<StateEntry>>::Failure(
            StorageStatus::Error(StorageErrc::invalid_argument, L"State namespace is empty or too long"));
    }
    std::scoped_lock tLock(m_pImpl->mutex);
#if defined(SLINK_USE_SQLITE)
    sqlite3_stmt *pStatement = nullptr;
    constexpr char chSql[] = "SELECT key,value FROM app_state WHERE namespace=?1 ORDER BY key";
    if (sqlite3_prepare_v2(m_pImpl->m_pDatabase, chSql, -1, &pStatement, nullptr) != SQLITE_OK)
    {
        return StorageResult<std::vector<StateEntry>>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Cannot prepare state list query"));
    }
    sqlite3_bind_text(pStatement, 1, sNameSpace.data(), static_cast<int>(sNameSpace.size()), SQLITE_TRANSIENT);
    std::vector<StateEntry> arEntries;
    int nResult = SQLITE_ROW;
    while ((nResult = sqlite3_step(pStatement)) == SQLITE_ROW)
    {
        const auto *pKeyData = reinterpret_cast<const char *>(sqlite3_column_text(pStatement, 0));
        const auto tKeySize = sqlite3_column_bytes(pStatement, 0);
        const auto *pValueData = static_cast<const std::byte *>(sqlite3_column_blob(pStatement, 1));
        const auto tValueSize = sqlite3_column_bytes(pStatement, 1);
        StateEntry tEntry;
        tEntry.key.assign(pKeyData, pKeyData + tKeySize);
        if (tValueSize > 0)
        {
            tEntry.value.assign(pValueData, pValueData + tValueSize);
        }
        arEntries.push_back(std::move(tEntry));
    }
    sqlite3_finalize(pStatement);
    if (nResult != SQLITE_DONE)
    {
        return StorageResult<std::vector<StateEntry>>::Failure(
            StorageStatus::Error(StorageErrc::backend_error, L"Cannot enumerate state"));
    }
    return StorageResult<std::vector<StateEntry>>::Success(std::move(arEntries));
#else
    std::vector<StateEntry> entries;
    const auto begin = impl_->entries.lower_bound({name_space, {}});
    for (auto iterator = begin; iterator != impl_->entries.end() && iterator->first.first == name_space; ++iterator)
    {
        entries.push_back({iterator->first.second, iterator->second});
    }
    return StorageResult<std::vector<StateEntry>>::Success(std::move(entries));
#endif
}

StorageStatus StateStore::Remove(const std::string &sNameSpace, const std::string &sKey)
{
    if (auto tStatus = ValidateEntry(sNameSpace, sKey); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(m_pImpl->mutex);
#if defined(SLINK_USE_SQLITE)
    sqlite3_stmt *pStatement = nullptr;
    constexpr char chSql[] = "DELETE FROM app_state WHERE namespace=?1 AND key=?2";
    if (sqlite3_prepare_v2(m_pImpl->m_pDatabase, chSql, -1, &pStatement, nullptr) != SQLITE_OK)
    {
        return StorageStatus::Error(StorageErrc::backend_error, L"Cannot prepare state removal");
    }
    sqlite3_bind_text(pStatement, 1, sNameSpace.data(), static_cast<int>(sNameSpace.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(pStatement, 2, sKey.data(), static_cast<int>(sKey.size()), SQLITE_TRANSIENT);
    const int nResult = sqlite3_step(pStatement);
    sqlite3_finalize(pStatement);
    return nResult == SQLITE_DONE ? StorageStatus::Ok()
                                  : StorageStatus::Error(StorageErrc::backend_error, L"Cannot remove state");
#else
    impl_->dirty = impl_->entries.erase({name_space, key}) != 0 || impl_->dirty;
    return StorageStatus::Ok();
#endif
}

StorageStatus StateStore::ApplyBatch(std::span<const StateMutation> arMutations)
{
    // 在开始写事务前验证所有输入，避免无效批次占用写锁或产生部分提交。
    for (const auto &tMutation : arMutations)
    {
        if (tMutation.kind != StateMutation::Kind::Set && tMutation.kind != StateMutation::Kind::Remove)
        {
            return StorageStatus::Error(StorageErrc::invalid_argument, L"Invalid state batch operation");
        }
        const auto tStatus = ValidateEntry(tMutation.name_space,
                                           tMutation.key,
                                           tMutation.kind == StateMutation::Kind::Set ? tMutation.value.size() : 0);
        if (!tStatus)
        {
            return tStatus;
        }
    }
    if (arMutations.empty())
    {
        return StorageStatus::Ok();
    }
    std::scoped_lock tLock(m_pImpl->mutex);
#if defined(SLINK_USE_SQLITE)
    // 同一连接上的整批修改持有同一互斥锁；任意语句或提交失败均回滚。
    if (sqlite3_exec(m_pImpl->m_pDatabase, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK)
    {
        return StorageStatus::Error(StorageErrc::backend_error, L"Cannot begin state batch");
    }
    bool bSucceeded = true;
    for (const auto &tMutation : arMutations)
    {
        sqlite3_stmt *pStatement = nullptr;
        constexpr char chSetSql[] = "INSERT INTO app_state(namespace,key,value) VALUES(?1,?2,?3)"
                                    " ON CONFLICT(namespace,key) DO UPDATE SET value=excluded.value";
        constexpr char chRemoveSql[] = "DELETE FROM app_state WHERE namespace=?1 AND key=?2";
        const bool bIsSet = tMutation.kind == StateMutation::Kind::Set;
        if (sqlite3_prepare_v2(m_pImpl->m_pDatabase, bIsSet ? chSetSql : chRemoveSql, -1, &pStatement, nullptr) !=
            SQLITE_OK)
        {
            bSucceeded = false;
            break;
        }
        sqlite3_bind_text(pStatement,
                          1,
                          tMutation.name_space.c_str(),
                          static_cast<int>(tMutation.name_space.size()),
                          SQLITE_TRANSIENT);
        sqlite3_bind_text(
            pStatement, 2, tMutation.key.c_str(), static_cast<int>(tMutation.key.size()), SQLITE_TRANSIENT);
        if (bIsSet)
        {
            if (tMutation.value.empty())
            {
                sqlite3_bind_zeroblob(pStatement, 3, 0);
            }
            else
            {
                sqlite3_bind_blob64(pStatement, 3, tMutation.value.data(), tMutation.value.size(), SQLITE_TRANSIENT);
            }
        }
        bSucceeded = sqlite3_step(pStatement) == SQLITE_DONE;
        sqlite3_finalize(pStatement);
        if (!bSucceeded)
        {
            break;
        }
    }
    if (!bSucceeded)
    {
        (void)sqlite3_exec(m_pImpl->m_pDatabase, "ROLLBACK", nullptr, nullptr, nullptr);
        return StorageStatus::Error(StorageErrc::backend_error, L"Cannot apply state batch");
    }
    if (sqlite3_exec(m_pImpl->m_pDatabase, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK)
    {
        (void)sqlite3_exec(m_pImpl->m_pDatabase, "ROLLBACK", nullptr, nullptr, nullptr);
        return StorageStatus::Error(StorageErrc::backend_error, L"Cannot commit state batch");
    }
    return StorageStatus::Ok();
#else
    StateMap next = impl_->entries;
    for (const auto &mutation : mutations)
    {
        StateKey key{mutation.name_space, mutation.key};
        if (mutation.kind == StateMutation::Kind::Set)
        {
            next[std::move(key)] = mutation.value;
        }
        else
        {
            next.erase(key);
        }
    }
    const auto bytes = Serialize(next);
    auto status = WriteFileAtomically(impl_->path, bytes);
    if (status)
    {
        impl_->entries.swap(next);
        impl_->dirty = false;
    }
    return status;
#endif
}

StorageStatus StateStore::Flush()
{
    std::scoped_lock tLock(m_pImpl->mutex);
#if defined(SLINK_USE_SQLITE)
    const int nResult =
        sqlite3_wal_checkpoint_v2(m_pImpl->m_pDatabase, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
    return nResult == SQLITE_OK ? StorageStatus::Ok()
                                : StorageStatus::Error(StorageErrc::backend_error, L"Cannot checkpoint state");
#else
    if (!impl_->dirty)
    {
        return StorageStatus::Ok();
    }
    auto bytes = Serialize(impl_->entries);
    auto status = WriteFileAtomically(impl_->path, bytes);
    if (status)
    {
        impl_->dirty = false;
    }
    return status;
#endif
}

bool StateStore::uses_sqlite() const noexcept
{
#if defined(SLINK_USE_SQLITE)
    return true;
#else
    return false;
#endif
}

} // namespace SLink::storage
