#include "terminal/command_history.hpp"
#include "terminal/completion_ranking.hpp"

#include "storage/crash_reporter.h"
#include "storage/secure_buffer.h"

#include <Windows.h>
#include <sodium.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <list>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace SLink::terminal
{
#ifdef SLINK_HISTORY_TEST_EPILOGUE
namespace test_hooks
{
void HistoryWorkerEpilogue();
void HistorySuggestionScanned();
void HistorySuggestionCacheHit();
} // namespace test_hooks
#endif
namespace
{
using storage::SecureBuffer;
using storage::SensitiveOperationScope;
using storage::StorageErrc;
using storage::StorageResult;
using storage::StorageStatus;
using Clock = std::chrono::steady_clock;
constexpr std::size_t kKeyBytes = crypto_aead_xchacha20poly1305_ietf_KEYBYTES;
constexpr std::size_t nKNonceBytes = crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr std::size_t nKMaximumPayload = 48 * 1024;

StorageStatus Error(StorageErrc tCode, const wchar_t *pText)
{
    return StorageStatus::Error(tCode, pText);
}
template <class T> StorageResult<T> CancelledQuery()
{
    return StorageResult<T>::Failure(Error(StorageErrc::locked, L"终端历史状态已变化，请重新查询。"));
}
bool IsCancelled(const CommandHistoryService::SuggestionCancellation &tCancellation) noexcept
{
    return tCancellation && tCancellation->load(std::memory_order_relaxed);
}
void Wipe(std::string &sValue) noexcept
{
    if (!sValue.empty())
    {
        sodium_memzero(sValue.data(), sValue.size());
    }
    sValue.clear();
}
void Wipe(CommandHistoryItem &tItem) noexcept
{
    Wipe(tItem.command);
    Wipe(tItem.cwd);
}
struct TItemWiper
{
    CommandHistoryItem &m_tItem;
    ~TItemWiper()
    {
        Wipe(m_tItem);
    }
};
struct TextWiper
{
    std::string &text;
    ~TextWiper()
    {
        Wipe(text);
    }
};
struct TQueryText
{
    // Enqueue may reject or replace a query without invoking its lambda. Keep
    // both dump suppression and erasure attached to the queued data itself.
    storage::SensitiveDataLease m_tSensitive;
    std::string m_sCwd;
    std::string text;
    void Clear() noexcept
    {
        Wipe(m_sCwd);
        Wipe(text);
    }
    ~TQueryText()
    {
        Clear();
    }
};
struct TItemsWiper
{
    std::vector<CommandHistoryItem> &m_arItems;
    bool m_bActive{true};
    ~TItemsWiper()
    {
        if (m_bActive)
        {
            for (auto &tItem : m_arItems)
            {
                Wipe(tItem);
            }
        }
    }
};
bool ValidUtf8(std::string_view sText) noexcept
{
    return sText.empty() ||
           (sText.size() <= static_cast<std::size_t>(INT_MAX) &&
            MultiByteToWideChar(
                CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0) > 0);
}
// 历史界面以“一条记录一行”展示原文。拒绝换行、控制符和双向书写控制标记，
// 不因文字本身为 RTL、组合字符或 emoji 而误判。先验证 UTF-8 再顺序读取码点。
bool ValidHistoryText(std::string_view sText, bool bRejectLeadingSpace = false) noexcept
{
    if (!ValidUtf8(sText))
    {
        return false;
    }
    for (std::size_t nI = 0; nI < sText.size();)
    {
        const bool bFirst = nI == 0;
        auto tCp = static_cast<unsigned char>(sText[nI++]);
        unsigned nScalar = tCp;
        if (tCp >= 0x80)
        {
            const unsigned nTails = tCp < 0xe0 ? 1 : tCp < 0xf0 ? 2 : 3;
            nScalar = tCp & (0x7fU >> (nTails + 1));
            for (unsigned nJ = 0; nJ < nTails; ++nJ)
            {
                nScalar = (nScalar << 6) | (static_cast<unsigned char>(sText[nI++]) & 0x3f);
            }
        }
        if (nScalar < 0x20 || (nScalar >= 0x7f && nScalar <= 0x9f) || nScalar == 0x2028 || nScalar == 0x2029 ||
            nScalar == 0x061c || nScalar == 0x200e || nScalar == 0x200f || (nScalar >= 0x202a && nScalar <= 0x202e) ||
            (nScalar >= 0x2066 && nScalar <= 0x2069))
        {
            return false;
        }
        if (bFirst && bRejectLeadingSpace &&
            (nScalar == 0x20 || nScalar == 0xa0 || nScalar == 0x1680 || (nScalar >= 0x2000 && nScalar <= 0x200a) ||
             nScalar == 0x202f || nScalar == 0x205f || nScalar == 0x3000))
        {
            return false;
        }
    }
    return true;
}

bool ValidContext(const HistoryContext &tContext) noexcept
{
    return !tContext.server_id.empty() && tContext.server_id.size() <= 256 && !tContext.target_identity.empty() &&
           tContext.target_identity.size() <= 2048 && tContext.username.size() <= 256 && !tContext.shell.empty() &&
           tContext.shell.size() <= 64 && ValidHistoryText(tContext.server_id) &&
           ValidHistoryText(tContext.target_identity) && ValidHistoryText(tContext.username) &&
           ValidHistoryText(tContext.shell);
}

// 只把单条、可按字面理解的基础命令当作低价值历史。这里不执行 Shell 展开，
// 也不从复合命令里摘出 ls/cd：例如 `cd /work && ./run` 仍是完整业务历史。
// 分类不分配命令参数字符串，只暂存最多 16 字节的当前词并在析构时擦除。
bool IsRoutineShellCommand(std::string_view sCommand) noexcept
{
    struct TWord
    {
        std::array<char, 16> bytes{};
        std::size_t size{};
        bool m_bOverflow{};
        ~TWord()
        {
            sodium_memzero(bytes.data(), bytes.size());
        }
        [[nodiscard]] bool Equals(std::string_view sText) const noexcept
        {
            return !m_bOverflow && size == sText.size() && std::string_view(bytes.data(), size) == sText;
        }
        void append(char chValue) noexcept
        {
            if (size < bytes.size())
            {
                bytes[size++] = chValue;
            }
            else
            {
                m_bOverflow = true;
            }
        }
    };
    std::size_t nOffset{};
    bool bValid = true;
    const auto tNext = [&]() -> std::optional<TWord>
    {
        while (nOffset < sCommand.size() && sCommand[nOffset] == ' ')
        {
            ++nOffset;
        }
        if (nOffset == sCommand.size())
        {
            return {};
        }
        TWord tWord;
        char chQuote{};
        while (nOffset < sCommand.size())
        {
            const char chValue = sCommand[nOffset++];
            if (!chQuote && chValue == ' ')
            {
                break;
            }
            if (chQuote == '\'')
            {
                if (chValue == '\'')
                {
                    chQuote = 0;
                }
                else
                {
                    tWord.append(chValue);
                }
            }
            else if (chValue == '\\')
            {
                if (nOffset == sCommand.size())
                {
                    bValid = false;
                    return {};
                }
                const auto tEscaped = sCommand[nOffset++];
                if (chQuote == '"' && tEscaped != '\\' && tEscaped != '"' && tEscaped != '$' && tEscaped != '`')
                {
                    tWord.append('\\');
                }
                tWord.append(tEscaped);
            }
            else if (chValue == '"')
            {
                chQuote = chQuote == '"' ? 0 : '"';
            }
            else if (!chQuote && chValue == '\'')
            {
                chQuote = '\'';
            }
            else if (chValue == '$' || chValue == '`' || chValue == '!' ||
                     (!chQuote && std::string_view(";&|<>(){}*?[]#").find(chValue) != std::string_view::npos))
            {
                bValid = false;
                return {};
            }
            else
            {
                tWord.append(chValue);
            }
        }
        if (chQuote)
        {
            bValid = false;
        }
        return tWord;
    };
    const auto first = tNext();
    if (!bValid || !first)
    {
        return false;
    }
    const bool bDirectory = first->Equals("cd");
    if (!bDirectory && !first->Equals("ls") && !first->Equals("pwd") && !first->Equals("clear"))
    {
        return false;
    }
    bool options_ended{}, have_directory{};
    while (const auto tWord = tNext())
    {
        if (!bValid)
        {
            return false;
        }
        if (!bDirectory)
        {
            continue;
        }
        if (have_directory)
        {
            return false;
        }
        if (!options_ended && tWord->Equals("--"))
        {
            options_ended = true;
        }
        else if (!options_ended && (tWord->Equals("-L") || tWord->Equals("-P")))
        {
        }
        else
        {
            // 只支持普通 cd 导航；未知选项不猜，不误伤可能有特定含义的命令。
            if (!options_ended && tWord->size > 1 && tWord->bytes[0] == '-')
            {
                return false;
            }
            have_directory = true;
        }
    }
    return bValid;
}

std::vector<HistoryContext> ScopeContexts(HistorySuggestionScope tScope)
{
    std::vector<HistoryContext> arContexts;
    arContexts.push_back(std::move(tScope.primary));
    if (arContexts.front().shell == "client-posix")
    {
        auto tLegacy = arContexts.front();
        tLegacy.shell = "bash";
        arContexts.push_back(std::move(tLegacy));
    }
    return arContexts;
}
std::int64_t Now()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
std::string Hex(std::span<const unsigned char> arBytes)
{
    std::string sResult(arBytes.size() * 2, '0');
    constexpr char chDigits[] = "0123456789abcdef";
    for (std::size_t nI = 0; nI < arBytes.size(); ++nI)
    {
        sResult[nI * 2] = chDigits[arBytes[nI] >> 4];
        sResult[nI * 2 + 1] = chDigits[arBytes[nI] & 15];
    }
    return sResult;
}
// 长度前缀避免 [ab,c] 与 [a,bc] 发生拼接歧义；带密钥散列不泄露常见命令字典。
std::string
Digest(std::span<const std::byte> arKey, std::string_view sDomain, std::initializer_list<std::string_view> sFields)
{
    crypto_generichash_state tState;
    crypto_generichash_init(&tState, reinterpret_cast<const unsigned char *>(arKey.data()), arKey.size(), 32);
    crypto_generichash_update(&tState, reinterpret_cast<const unsigned char *>(sDomain.data()), sDomain.size());
    for (auto tField : sFields)
    {
        std::array<unsigned char, 8> arLength{};
        for (unsigned nI = 0; nI < 8; ++nI)
        {
            arLength[nI] = static_cast<unsigned char>(tField.size() >> (nI * 8));
        }
        crypto_generichash_update(&tState, arLength.data(), arLength.size());
        crypto_generichash_update(&tState, reinterpret_cast<const unsigned char *>(tField.data()), tField.size());
    }
    std::array<unsigned char, 32> arDigest{};
    crypto_generichash_final(&tState, arDigest.data(), arDigest.size());
    sodium_memzero(&tState, sizeof(tState));
    return Hex(arDigest);
}
std::string Namespace(std::span<const std::byte> arKey, const HistoryContext &tContext)
{
    return Digest(
        arKey, "namespace-v1", {tContext.server_id, tContext.target_identity, tContext.username, tContext.shell});
}
std::string Dedup(std::span<const std::byte> arKey, const CommandHistoryItem &tItem)
{
    return Digest(arKey,
                  "command-v1",
                  {tItem.context.server_id,
                   tItem.context.target_identity,
                   tItem.context.username,
                   tItem.context.shell,
                   tItem.cwd,
                   tItem.command});
}
SecureBuffer Serialize(const CommandHistoryItem &tItem)
{
    const std::array<std::string_view, 6> arFields{tItem.context.server_id,
                                                   tItem.context.target_identity,
                                                   tItem.context.username,
                                                   tItem.context.shell,
                                                   tItem.cwd,
                                                   tItem.command};
    std::size_t nSize = 1;
    for (auto tField : arFields)
    {
        nSize += 4 + tField.size();
    }
    if (nSize > nKMaximumPayload)
    {
        throw std::length_error("history payload");
    }
    SecureBuffer tResult(nSize);
    auto *pCursor = tResult.bytes().data();
    *pCursor++ = std::byte{1};
    for (auto tField : arFields)
    {
        const auto tLength = static_cast<std::uint32_t>(tField.size());
        for (unsigned nI = 0; nI < 4; ++nI)
        {
            *pCursor++ = static_cast<std::byte>((tLength >> (8 * nI)) & 255);
        }
        std::memcpy(pCursor, tField.data(), tField.size());
        pCursor += tField.size();
    }
    return tResult;
}
bool Deserialize(std::span<const std::byte> arBytes, CommandHistoryItem &tItem)
{
    if (arBytes.empty() || arBytes.front() != std::byte{1})
    {
        return false;
    }
    arBytes = arBytes.subspan(1);
    const std::array<std::string *, 6> arFields{&tItem.context.server_id,
                                                &tItem.context.target_identity,
                                                &tItem.context.username,
                                                &tItem.context.shell,
                                                &tItem.cwd,
                                                &tItem.command};
    for (auto *pField : arFields)
    {
        if (arBytes.size() < 4)
        {
            return false;
        }
        std::size_t length = 0;
        for (unsigned nI = 0; nI < 4; ++nI)
        {
            length |= static_cast<std::size_t>(std::to_integer<unsigned char>(arBytes[nI])) << (nI * 8);
        }
        arBytes = arBytes.subspan(4);
        if (length > arBytes.size())
        {
            return false;
        }
        pField->assign(reinterpret_cast<const char *>(arBytes.data()), length);
        arBytes = arBytes.subspan(length);
    }
    return arBytes.empty() && ValidContext(tItem.context) && tItem.cwd.size() <= 32768 && ValidHistoryText(tItem.cwd) &&
           tItem.command.size() <= CommandHistoryService::kMaximumCommandBytes && ValidHistoryText(tItem.command);
}
struct TCipher
{
    std::array<unsigned char, nKNonceBytes> m_arNonce{};
    std::vector<unsigned char> bytes;
};
TCipher Encrypt(std::span<const std::byte> arKey, std::span<const std::byte> arPlain, std::string_view sAad)
{
    TCipher tResult;
    randombytes_buf(tResult.m_arNonce.data(), tResult.m_arNonce.size());
    tResult.bytes.resize(arPlain.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long length = 0;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(tResult.bytes.data(),
                                                   &length,
                                                   reinterpret_cast<const unsigned char *>(arPlain.data()),
                                                   arPlain.size(),
                                                   reinterpret_cast<const unsigned char *>(sAad.data()),
                                                   sAad.size(),
                                                   nullptr,
                                                   tResult.m_arNonce.data(),
                                                   reinterpret_cast<const unsigned char *>(arKey.data())) != 0)
    {
        throw std::runtime_error("history encrypt");
    }
    tResult.bytes.resize(static_cast<std::size_t>(length));
    return tResult;
}
std::optional<SecureBuffer> Decrypt(std::span<const std::byte> arKey, const TCipher &tCipher, std::string_view sAad)
{
    if (tCipher.bytes.size() < crypto_aead_xchacha20poly1305_ietf_ABYTES ||
        tCipher.bytes.size() > nKMaximumPayload + crypto_aead_xchacha20poly1305_ietf_ABYTES)
    {
        return {};
    }
    SecureBuffer tResult(tCipher.bytes.size());
    unsigned long long length = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(reinterpret_cast<unsigned char *>(tResult.bytes().data()),
                                                   &length,
                                                   nullptr,
                                                   tCipher.bytes.data(),
                                                   tCipher.bytes.size(),
                                                   reinterpret_cast<const unsigned char *>(sAad.data()),
                                                   sAad.size(),
                                                   tCipher.m_arNonce.data(),
                                                   reinterpret_cast<const unsigned char *>(arKey.data())) != 0)
    {
        return {};
    }
    // SecureBuffer 分配大小不变，调用者只读取已验证的实际明文部分。
    const auto tPlainSize = tCipher.bytes.size() - crypto_aead_xchacha20poly1305_ietf_ABYTES;
    if (length != tPlainSize)
    {
        return {};
    }
    return tResult;
}
// 一次扫描复用一块有界锁页空间；每条记录离开Decode前都会清零，不跨查询缓存明文。
std::optional<std::span<const std::byte>>
DecryptScratch(std::span<const std::byte> arKey, const TCipher &tCipher, std::string_view sAad, SecureBuffer &tScratch)
{
    if (tCipher.bytes.size() < crypto_aead_xchacha20poly1305_ietf_ABYTES ||
        tCipher.bytes.size() > nKMaximumPayload + crypto_aead_xchacha20poly1305_ietf_ABYTES)
    {
        return {};
    }
    if (tScratch.size() < tCipher.bytes.size())
    {
        std::size_t nCapacity = 4096;
        while (nCapacity < tCipher.bytes.size())
        {
            nCapacity *= 2;
        }
        nCapacity = std::min(nCapacity, nKMaximumPayload + crypto_aead_xchacha20poly1305_ietf_ABYTES);
        tScratch = SecureBuffer(nCapacity);
    }
    unsigned long long length{};
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(reinterpret_cast<unsigned char *>(tScratch.bytes().data()),
                                                   &length,
                                                   nullptr,
                                                   tCipher.bytes.data(),
                                                   tCipher.bytes.size(),
                                                   reinterpret_cast<const unsigned char *>(sAad.data()),
                                                   sAad.size(),
                                                   tCipher.m_arNonce.data(),
                                                   reinterpret_cast<const unsigned char *>(arKey.data())) != 0)
    {
        return {};
    }
    const auto tSize = tCipher.bytes.size() - crypto_aead_xchacha20poly1305_ietf_ABYTES;
    if (length != tSize)
    {
        return {};
    }
    return tScratch.bytes().first(tSize);
}
struct Row
{
    std::string m_sId, m_tNs, m_tServer;
    std::int64_t m_nLastUsed{};
    std::uint64_t m_nCount{1};
    TCipher m_tCipher;
    bool m_bPersistent{true};
    std::string Aad() const
    {
        return m_sId + m_tNs + m_tServer + ":" + std::to_string(m_nLastUsed) + ":" + std::to_string(m_nCount);
    }
};
struct TStatement
{
    sqlite3_stmt *m_pValue{};
    TStatement(sqlite3 *pDb, const char *pSql)
    {
        if (sqlite3_prepare_v2(pDb, pSql, -1, &m_pValue, nullptr) != SQLITE_OK)
        {
            throw std::runtime_error("history SQL prepare");
        }
    }
    ~TStatement()
    {
        sqlite3_finalize(m_pValue);
    }
    TStatement(const TStatement &) = delete;
    void Text(int nIndex, std::string_view sValueText)
    {
        if (sqlite3_bind_text(
                m_pValue, nIndex, sValueText.data(), static_cast<int>(sValueText.size()), SQLITE_TRANSIENT) !=
            SQLITE_OK)
        {
            throw std::runtime_error("history bind");
        }
    }
    void Blob(int nIndex, const void *pData, std::size_t nSize)
    {
        if (sqlite3_bind_blob(m_pValue, nIndex, pData, static_cast<int>(nSize), SQLITE_TRANSIENT) != SQLITE_OK)
        {
            throw std::runtime_error("history bind");
        }
    }
    void Integer(int nIndex, std::int64_t nNumber)
    {
        sqlite3_bind_int64(m_pValue, nIndex, nNumber);
    }
    bool Next()
    {
        const auto tRc = sqlite3_step(m_pValue);
        if (tRc != SQLITE_ROW && tRc != SQLITE_DONE)
        {
            throw std::runtime_error("history SQL step");
        }
        return tRc == SQLITE_ROW;
    }
    std::string Text(int nIndex) const
    {
        const auto *pData = sqlite3_column_text(m_pValue, nIndex);
        const auto tSize = sqlite3_column_bytes(m_pValue, nIndex);
        return pData && tSize > 0 ? std::string(reinterpret_cast<const char *>(pData), tSize) : std::string{};
    }
};
void Sql(sqlite3 *pDb, const char *pText)
{
    if (sqlite3_exec(pDb, pText, nullptr, nullptr, nullptr) != SQLITE_OK)
    {
        throw std::runtime_error("history SQL execution");
    }
}
Row ReadRow(const TStatement &tStatement)
{
    Row tRow;
    // 三个索引值均为 256-bit 十六进制散列；损坏库不能先分配任意长度字符串。
    for (int nColumn = 0; nColumn < 3; ++nColumn)
    {
        if (sqlite3_column_bytes(tStatement.m_pValue, nColumn) != 64)
        {
            return tRow;
        }
    }
    tRow.m_sId = tStatement.Text(0);
    tRow.m_tNs = tStatement.Text(1);
    tRow.m_tServer = tStatement.Text(2);
    tRow.m_nLastUsed = sqlite3_column_int64(tStatement.m_pValue, 3);
    tRow.m_nCount =
        static_cast<std::uint64_t>(std::max<sqlite3_int64>(1, sqlite3_column_int64(tStatement.m_pValue, 4)));
    const auto tNonceSize = sqlite3_column_bytes(tStatement.m_pValue, 5);
    const auto tCipherSize = sqlite3_column_bytes(tStatement.m_pValue, 6);
    if (tNonceSize == nKNonceBytes && tCipherSize >= 16 && tCipherSize <= nKMaximumPayload + 16)
    {
        std::memcpy(tRow.m_tCipher.m_arNonce.data(), sqlite3_column_blob(tStatement.m_pValue, 5), nKNonceBytes);
        const auto *pBegin = static_cast<const unsigned char *>(sqlite3_column_blob(tStatement.m_pValue, 6));
        tRow.m_tCipher.bytes.assign(pBegin, pBegin + tCipherSize);
    }
    return tRow;
}
constexpr const char *pKSelect = "SELECT id,ns,server,last_used,use_count,nonce,payload FROM history";
void WipeUndelivered(StorageStatus &) noexcept
{
}
void WipeUndelivered(StorageResult<std::vector<CommandHistoryItem>> &arResult) noexcept
{
    if (arResult)
    {
        for (auto &tItem : arResult.value())
        {
            Wipe(tItem);
        }
    }
}
void WipeUndelivered(StorageResult<CommandHistoryPage> &tResult) noexcept
{
    if (tResult)
    {
        for (auto &tItem : tResult.value().items)
        {
            Wipe(tItem);
        }
    }
}
template <class Callback, class Value> void Deliver(Callback &tCallback, Value tValue) noexcept
{
    if (tCallback)
    {
        try
        {
            tCallback(std::move(tValue));
        }
        catch (...)
        { /* UI 回调不能终止历史线程。 */
        }
    }
    // A missing callback must not leave the service's plaintext result buffer
    // to an ordinary free. A consumer owns any result moved into its callback.
    WipeUndelivered(tValue);
}
} // namespace

struct CommandHistoryService::Impl
{
    sqlite3 *m_pDb{};
    SecureBuffer m_tKey, m_tQueueKey;
    KeyPersistence m_tPersistKey;
    mutable std::mutex mutex;
    std::mutex m_tShutdownMutex;
    std::condition_variable changed;
    std::deque<std::function<void()>> m_arJobs;
    struct TWorkerRecord
    {
        std::jthread m_tThread;
        HANDLE m_hHandle{};
        bool m_bJoinClaimed{};
    };
    // 平凡TLS没有析构动作，Run结束后仍供该线程的其他TLS析构识别所属服务。
    // 新线程从nullptr初始化，不会把OS复用的线程ID/HANDLE误判为历史worker。
    static inline thread_local Impl *pWorkerOwner{};
    // Run返回后仍可能执行线程本地析构。记录保留至真正退出，不能只依据running判断可join。
    std::list<TWorkerRecord> m_arWorkers;
    bool m_bWorkerRunning{}; // mutex 保护；idle退场不销毁密钥、运行期密文和数据库。
    bool m_bStopping{};
    bool m_bStoragePaused{}; // 仅历史线程读写；提交结果不确定时禁止继续写入错误密钥。
    CommandHistoryPreferences m_tPrefs;
    StorageStatus m_tDiagnostic;
    std::uint64_t m_nEpoch{1};
    std::uint64_t m_nPolicyEpoch{1};
    std::uint64_t m_tSequence{};
    std::unordered_map<std::string, std::uint64_t> m_arContextEpochs;
    std::unordered_set<std::string> m_arRemovedServers;
    std::unordered_set<std::string> m_arRemovedPersistentServers;
    std::unordered_set<std::string> m_arPendingCleanupServers;
    std::optional<std::unordered_set<std::string>> m_arPendingPruneAllowed;
    std::unordered_map<std::string, std::uint64_t> m_arTombstones;
    std::size_t m_nQueuedBytes{};
    std::unordered_map<std::string, Row> m_arPending, m_tRuntime;
    std::size_t m_nRuntimeBytes{};
    Clock::time_point m_tDeadline{Clock::time_point::max()};
    Clock::time_point m_tRetryNotBefore{Clock::time_point::min()};
    Clock::time_point m_tCleanupDeadline{Clock::time_point::max()};
    // 查询缓存仅由历史线程访问；保留原始密文行和加密前缀，不常驻命令明文。
    struct TSuggestionCache
    {
        std::string m_sScope, m_tQuery;
        TCipher m_tPrefix;
        std::vector<Row> m_arRows;
        std::size_t m_nLimit{};
        std::size_t m_tBytes{};
        bool m_bComplete{};
        std::uint64_t m_nEpoch{};
        std::uint64_t m_tSequence{};
        sqlite3_int64 m_tSqlChanges{};
        Clock::time_point m_tCreated;
    };
    std::vector<TSuggestionCache> m_arSuggestionCache;
    static constexpr std::size_t nKSuggestionCacheBytes = 256 * 1024;
    void ClearSuggestionCache() noexcept
    {
        std::vector<TSuggestionCache>{}.swap(m_arSuggestionCache);
    }

    ~Impl()
    {
        // 工厂后续分配失败时，也先停止线程，再销毁数据库与密钥。
        JoinAllWorkers();
        if (m_pDb)
        {
            sqlite3_close_v2(m_pDb);
        }
    }
    void Diagnostic(StorageStatus tValue)
    {
        std::lock_guard tLock(mutex);
        m_tDiagnostic = std::move(tValue);
    }
    std::string ServerKey(std::string_view sServer) const
    {
        return Digest(m_tQueueKey.bytes(), "server-memory-v1", {sServer});
    }
    std::string ContextKey(const HistoryContext &tContext) const
    {
        return Namespace(m_tQueueKey.bytes(), tContext);
    }
    // 调用方持有mutex。这里从不join：旧线程的TLS析构可重新进入公共API。
    bool EnsureWorkerLocked()
    {
        if (m_bWorkerRunning)
        {
            return true;
        }
        if (m_bStopping)
        {
            return false;
        }
        try
        {
            auto &tWorker = m_arWorkers.emplace_back();
            try
            {
                tWorker.m_tThread = std::jthread(
                    [this]
                    {
                        pWorkerOwner = this;
                        Run();
#ifdef SLINK_HISTORY_TEST_EPILOGUE
                        // 测试在Run后、OS loader-lock TLS析构前验证退出期重入。
                        test_hooks::HistoryWorkerEpilogue();
#endif
                    });
            }
            catch (...)
            {
                m_arWorkers.pop_back();
                throw;
            }
            tWorker.m_hHandle = tWorker.m_tThread.native_handle();
            m_bWorkerRunning = true;
            return true;
        }
        catch (...)
        {
            m_bWorkerRunning = false;
            return false;
        }
    }
    bool IsWorkerThreadLocked() const noexcept
    {
        return pWorkerOwner == this;
    }
    void ReapFinishedWorkers()
    {
        std::list<TWorkerRecord> arCompleted;
        {
            std::lock_guard tLock(mutex);
            for (auto tIt = m_arWorkers.begin(); tIt != m_arWorkers.end();)
            {
                auto tCurrent = tIt++;
                if (!tCurrent->m_bJoinClaimed && WaitForSingleObject(tCurrent->m_hHandle, 0) == WAIT_OBJECT_0)
                {
                    arCompleted.splice(arCompleted.end(), m_arWorkers, tCurrent);
                }
            }
        }
        for (auto &tWorker : arCompleted)
        {
            tWorker.m_tThread.join(); // 已确认包括TLS析构都完成；仍在锁外回收线程句柄。
        }
    }
    struct TWorkerReaper
    {
        Impl &m_tOwner;
        ~TWorkerReaper()
        {
            m_tOwner.ReapFinishedWorkers();
        }
    };
    void JoinAllWorkers()
    {
        {
            std::lock_guard tLock(mutex);
            m_bStopping = true;
            for (auto &tWorker : m_arWorkers)
            {
                tWorker.m_bJoinClaimed = true;
            }
        }
        changed.notify_one();
        // 停止后没有新节点；其他回收只处理未claim的节点。保持登记表可见，
        // 被join线程的TLS中若重入Shutdown仍能识别自己，仅请求停止而不反向等待。
        for (auto &tWorker : m_arWorkers)
        {
            if (tWorker.m_tThread.joinable())
            {
                tWorker.m_tThread.join();
            }
        }
        std::lock_guard tLock(mutex);
        m_arWorkers.clear();
    }
    void Finalize()
    {
        ClearSuggestionCache();
        if (!m_pDb)
        {
            return;
        }
        SensitiveOperationScope tSensitive;
        try
        {
            FlushRows();
        }
        catch (...)
        {
            Diagnostic(Error(StorageErrc::io_error, L"终端历史未能全部保存。"));
        }
        // 不等待退避时间，退出时只补偿一次；未完成清理由下次启动 prune 兜底。
        if (!m_arPendingCleanupServers.empty() || m_arPendingPruneAllowed)
        {
            auto tCleaned = CleanupOnce();
            if (!tCleaned)
            {
                Diagnostic(std::move(tCleaned));
            }
        }
        m_arPending.clear();
        m_tRuntime.clear();
        m_nRuntimeBytes = 0;
        sqlite3_wal_checkpoint_v2(m_pDb, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
        sqlite3_close_v2(m_pDb);
        m_pDb = nullptr;
        m_tKey = {};
        m_tQueueKey = {};
    }
    void Run()
    {
        constexpr auto tIdleTimeout = std::chrono::seconds(5);
        auto tIdleDeadline = Clock::now() + tIdleTimeout;
        for (;;)
        {
            std::function<void()> tJob;
            {
                std::unique_lock tLock(mutex);
                // 新批次的 500 ms deadline 可能早于先前故障的退避截止时间；
                // 等待较晚者，不能在 deadline 已过而尚不可重试时空转。
                const auto tWorkDeadline = std::min(std::max(m_tDeadline, m_tRetryNotBefore), m_tCleanupDeadline);
                const bool bCanRetire = m_arPending.empty() && m_tCleanupDeadline == Clock::time_point::max();
                const auto tWake = bCanRetire ? std::min(tWorkDeadline, tIdleDeadline) : tWorkDeadline;
                changed.wait_until(tLock,
                                   tWake,
                                   [this]
                                   {
                                       return m_bStopping || !m_arJobs.empty();
                                   });
                if (!m_arJobs.empty())
                {
                    tJob = std::move(m_arJobs.front());
                    m_arJobs.pop_front();
                }
                else if (m_bStopping)
                {
                    break;
                }
                else if (bCanRetire && Clock::now() >= tIdleDeadline)
                {
                    // 只在SQLite唯一所有者线程回收pager；释放之后重新检查队列，
                    // 与同时到来的请求形成屏障，绝不遗失已接受的工作。
                    tLock.unlock();
                    ClearSuggestionCache();
                    sqlite3_exec(m_pDb, "PRAGMA shrink_memory", nullptr, nullptr, nullptr);
                    sqlite3_db_release_memory(m_pDb);
                    tLock.lock();
                    if (!m_arJobs.empty() || m_bStopping)
                    {
                        continue;
                    }
                    m_bWorkerRunning = false;
                    return;
                }
            }
            SensitiveOperationScope tSensitive;
            try
            {
                if (tJob)
                {
                    tJob();
                }
                const auto tNow = Clock::now();
                if (tNow >= m_tRetryNotBefore && (m_arPending.size() >= 20 || tNow >= m_tDeadline))
                {
                    FlushRows();
                }
                if (tNow >= m_tCleanupDeadline)
                {
                    auto tCleaned = CleanupOnce();
                    if (!tCleaned)
                    {
                        Diagnostic(std::move(tCleaned));
                    }
                }
            }
            catch (...)
            {
                Diagnostic(Error(StorageErrc::backend_error, L"终端历史操作失败，终端连接不受影响。"));
                // 磁盘异常后延迟重试，避免过期 deadline 令后台线程空转。
                m_tRetryNotBefore = Clock::now() + std::chrono::seconds(5);
                m_tDeadline = m_tRetryNotBefore;
            }
            tIdleDeadline = Clock::now() + tIdleTimeout;
        }
        Finalize();
        std::lock_guard tLock(mutex);
        m_bWorkerRunning = false;
    }
    bool Enqueue(std::function<void()> tJob, std::function<void()> tCrowded = {})
    {
        TWorkerReaper tReap{*this};
        {
            std::lock_guard tLock(mutex);
            // 读取任务捕获少量查询文本；限制数量，避免大量迟到查询占满明文内存。
            if (m_bStopping || m_arJobs.size() >= 4096 || !EnsureWorkerLocked())
            {
                return false;
            }
            if (tCrowded && m_arJobs.size() >= 64)
            {
                m_arJobs.push_back(std::move(tCrowded));
            }
            else
            {
                m_arJobs.push_back(std::move(tJob));
            }
        }
        changed.notify_one();
        return true;
    }
    void Write(const Row &tRow)
    {
        TStatement tStatement(m_pDb,
                              "INSERT INTO history(id,ns,server,last_used,use_count,nonce,payload) "
                              "VALUES(?,?,?,?,?,?,?) "
                              "ON CONFLICT(id) DO UPDATE SET "
                              "last_used=excluded.last_used,use_count=excluded.use_count,"
                              "nonce=excluded.nonce,payload=excluded.payload");
        tStatement.Text(1, tRow.m_sId);
        tStatement.Text(2, tRow.m_tNs);
        tStatement.Text(3, tRow.m_tServer);
        tStatement.Integer(4, tRow.m_nLastUsed);
        tStatement.Integer(5, static_cast<std::int64_t>(tRow.m_nCount));
        tStatement.Blob(6, tRow.m_tCipher.m_arNonce.data(), tRow.m_tCipher.m_arNonce.size());
        tStatement.Blob(7, tRow.m_tCipher.bytes.data(), tRow.m_tCipher.bytes.size());
        tStatement.Next();
    }
    bool Removed(const Row &tRow) const
    {
        return m_arRemovedPersistentServers.contains(tRow.m_tServer) ||
               (m_arPendingPruneAllowed && !m_arPendingPruneAllowed->contains(tRow.m_tServer));
    }
    void PurgeRemovedCaches()
    {
        std::erase_if(m_arPending,
                      [this](const auto &tPair)
                      {
                          return Removed(tPair.second);
                      });
        std::erase_if(m_tRuntime,
                      [this](const auto &tPair)
                      {
                          if (!Removed(tPair.second))
                          {
                              return false;
                          }
                          m_nRuntimeBytes -= tPair.second.m_tCipher.bytes.size();
                          return true;
                      });
    }
    StorageStatus CleanupOnce()
    {
        if (m_arPendingCleanupServers.empty() && !m_arPendingPruneAllowed)
        {
            m_tCleanupDeadline = Clock::time_point::max();
            return StorageStatus::Ok();
        }
        try
        {
            if (m_arPendingPruneAllowed)
            {
                // 只读取加密服务器索引，不为清理而解密命令/目录。允许集合只留到扫描完成，
                // 后续新建配置仍可正常记录；已发现孤儿的散列则在本运行内保持墓碑。
                TStatement tServers(m_pDb, "SELECT DISTINCT server FROM history");
                while (tServers.Next())
                {
                    if (sqlite3_column_bytes(tServers.m_pValue, 0) != 64)
                    {
                        continue;
                    }
                    auto tHash = tServers.Text(0);
                    if (!m_arPendingPruneAllowed->contains(tHash))
                    {
                        m_arRemovedPersistentServers.insert(tHash);
                        m_arPendingCleanupServers.insert(std::move(tHash));
                    }
                }
                for (const auto *pCache : {&m_arPending, &m_tRuntime})
                {
                    for (const auto &[id, row] : *pCache)
                    {
                        if (!m_arPendingPruneAllowed->contains(row.m_tServer))
                        {
                            m_arRemovedPersistentServers.insert(row.m_tServer);
                            m_arPendingCleanupServers.insert(row.m_tServer);
                        }
                    }
                }
                PurgeRemovedCaches();
                m_arPendingPruneAllowed.reset();
            }
            if (!m_arPendingCleanupServers.empty())
            {
                Sql(m_pDb, "BEGIN IMMEDIATE");
                try
                {
                    for (const auto &tHash : m_arPendingCleanupServers)
                    {
                        TStatement tRemove(m_pDb, "DELETE FROM history WHERE server=?");
                        tRemove.Text(1, tHash);
                        tRemove.Next();
                    }
                    Sql(m_pDb, "COMMIT");
                }
                catch (...)
                {
                    sqlite3_exec(m_pDb, "ROLLBACK", nullptr, nullptr, nullptr);
                    throw;
                }
                m_arPendingCleanupServers.clear();
            }
            m_tCleanupDeadline = Clock::time_point::max();
            return StorageStatus::Ok();
        }
        catch (...)
        {
            m_tCleanupDeadline = Clock::now() + std::chrono::seconds(5);
            return Error(StorageErrc::io_error, L"清理服务器终端历史失败，后台将重试。");
        }
    }
    void FlushRows()
    {
        PurgeRemovedCaches();
        if (m_arPending.empty())
        {
            m_tDeadline = Clock::time_point::max();
            return;
        }
        if (m_bStoragePaused)
        {
            throw std::runtime_error("history storage paused");
        }
        Sql(m_pDb, "BEGIN IMMEDIATE");
        try
        {
            std::unordered_set<std::string> arNamespaces;
            for (const auto &[id, row] : m_arPending)
            {
                Write(row);
                arNamespaces.insert(row.m_tNs);
            }
            for (const auto &tNs : arNamespaces)
            {
                TStatement tPrune(m_pDb,
                                  "DELETE FROM history WHERE id IN (SELECT id FROM history "
                                  "WHERE ns=? ORDER BY last_used DESC,id DESC LIMIT -1 OFFSET 2000)");
                tPrune.Text(1, tNs);
                tPrune.Next();
            }
            // 单独 COUNT(*) 可直接计数 B-tree；未超配额时不遍历前 20,000 条。
            // 超限时按覆盖索引从最旧端取少量待删 id，同毫秒仍保留较大的 id。
            {
                TStatement tCount(m_pDb, "SELECT COUNT(*) FROM history");
                if (!tCount.Next())
                {
                    throw std::runtime_error("history count failed");
                }
                const auto tExcess =
                    sqlite3_column_int64(tCount.m_pValue, 0) - static_cast<std::int64_t>(kMaximumItems);
                if (tExcess > 0)
                {
                    TStatement tPrune(m_pDb,
                                      "DELETE FROM history WHERE id IN (SELECT id FROM history "
                                      "ORDER BY last_used,id LIMIT ?)");
                    tPrune.Integer(1, tExcess);
                    tPrune.Next();
                }
            }
            Sql(m_pDb, "COMMIT");
            m_arPending.clear();
            m_tDeadline = Clock::time_point::max();
            m_tRetryNotBefore = Clock::time_point::min();
            if (!m_tRuntime.empty())
            {
                BoundRuntime();
            }
        }
        catch (...)
        {
            sqlite3_exec(m_pDb, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    std::optional<Row> Get(std::string_view sId)
    {
        if (auto tFound = m_arPending.find(std::string(sId)); tFound != m_arPending.end())
        {
            return tFound->second;
        }
        TStatement tStatement(m_pDb, "SELECT id,ns,server,last_used,use_count,nonce,payload FROM history WHERE id=?");
        tStatement.Text(1, sId);
        if (tStatement.Next())
        {
            return ReadRow(tStatement);
        }
        return {};
    }
    std::optional<CommandHistoryItem> Decode(const Row &tRow, SecureBuffer &tScratch)
    {
        struct TClearScratch
        {
            SecureBuffer &m_tValue;
            std::size_t m_nWritten{};
            ~TClearScratch()
            {
                storage::SecureZero(m_tValue.bytes().first(std::min(m_nWritten, m_tValue.size())));
            }
        } tClear{tScratch, tRow.m_tCipher.bytes.size()};
        auto tDecoded = DecryptScratch(m_tKey.bytes(), tRow.m_tCipher, tRow.Aad(), tScratch);
        if (!tDecoded)
        {
            Diagnostic(Error(StorageErrc::corrupt_data, L"部分终端历史无法验证，已忽略。"));
            return {};
        }
        CommandHistoryItem tItem;
        TItemWiper tItemWiper{tItem};
        const auto tPlainSize = tRow.m_tCipher.bytes.size() - crypto_aead_xchacha20poly1305_ietf_ABYTES;
        if (!Deserialize(tDecoded->first(tPlainSize), tItem) || Dedup(m_tKey.bytes(), tItem) != tRow.m_sId ||
            Namespace(m_tKey.bytes(), tItem.context) != tRow.m_tNs ||
            Digest(m_tKey.bytes(), "server-v1", {tItem.context.server_id}) != tRow.m_tServer)
        {
            Wipe(tItem);
            Diagnostic(Error(StorageErrc::corrupt_data, L"部分终端历史无法验证，已忽略。"));
            return {};
        }
        tItem.id = tRow.m_sId;
        tItem.last_used = tRow.m_nLastUsed;
        tItem.use_count = tRow.m_nCount;
        tItem.persistent = tRow.m_bPersistent;
        return tItem;
    }
    void BoundRuntime()
    {
        // 运行期历史也只保存密文；超过字节/条数/分区限额按最旧记录回收。
        std::unordered_map<std::string, std::size_t> arCounts;
        for (const auto &[id, row] : m_tRuntime)
        {
            ++arCounts[row.m_tNs];
        }
        for (;;)
        {
            auto tVictim = m_tRuntime.end();
            for (auto tIt = m_tRuntime.begin(); tIt != m_tRuntime.end(); ++tIt)
            {
                const bool bOverflow = arCounts[tIt->second.m_tNs] > kMaximumContextItems;
                if (!bOverflow && m_tRuntime.size() <= kMaximumItems && m_nRuntimeBytes <= kMaximumCacheBytes)
                {
                    continue;
                }
                if (tVictim == m_tRuntime.end() || tIt->second.m_nLastUsed < tVictim->second.m_nLastUsed)
                {
                    tVictim = tIt;
                }
            }
            if (tVictim == m_tRuntime.end())
            {
                break;
            }
            m_nRuntimeBytes -= tVictim->second.m_tCipher.bytes.size();
            --arCounts[tVictim->second.m_tNs];
            m_tRuntime.erase(tVictim);
        }
        // 两种保存模式共享配额，不能因为运行期间切换开关而让分区限额翻倍。
        bool bOverflow = false;
        {
            TStatement tCount(m_pDb, "SELECT COUNT(*) FROM history");
            bOverflow = tCount.Next() && static_cast<std::size_t>(sqlite3_column_int64(tCount.m_pValue, 0)) +
                                                 m_tRuntime.size() + m_arPending.size() >
                                             kMaximumItems;
        }
        for (const auto &[ns, count] : arCounts)
        {
            TStatement tStored(m_pDb, "SELECT COUNT(*) FROM history WHERE ns=?");
            tStored.Text(1, ns);
            if (tStored.Next() &&
                static_cast<std::size_t>(sqlite3_column_int64(tStored.m_pValue, 0)) + count + m_arPending.size() >
                    kMaximumContextItems)
            {
                bOverflow = true;
            }
        }
        if (!bOverflow)
        {
            return;
        }
        struct Metadata
        {
            std::string m_sId, m_tNs;
            std::int64_t m_nTime{};
        };
        std::unordered_map<std::string, Metadata> arCombined;
        {
            TStatement tStored(m_pDb, "SELECT id,ns,last_used FROM history");
            while (tStored.Next())
            {
                auto tId = tStored.Text(0);
                arCombined.insert_or_assign(tId,
                                            Metadata{tId, tStored.Text(1), sqlite3_column_int64(tStored.m_pValue, 2)});
            }
        }
        for (const auto *pCache : {&m_arPending, &m_tRuntime})
        {
            for (const auto &[id, row] : *pCache)
            {
                arCombined.insert_or_assign(id, Metadata{id, row.m_tNs, row.m_nLastUsed});
            }
        }
        std::vector<Metadata> arOrdered;
        arOrdered.reserve(arCombined.size());
        for (auto &[id, metadata] : arCombined)
        {
            arOrdered.push_back(std::move(metadata));
        }
        std::sort(arOrdered.begin(),
                  arOrdered.end(),
                  [](const auto &tA, const auto &tB)
                  {
                      return tA.m_nTime != tB.m_nTime ? tA.m_nTime > tB.m_nTime : tA.m_sId > tB.m_sId;
                  });
        arCounts.clear();
        std::size_t nKept = 0;
        std::vector<std::string> arEvicted;
        for (const auto &tMetadata : arOrdered)
        {
            if (nKept < kMaximumItems && arCounts[tMetadata.m_tNs] < kMaximumContextItems)
            {
                ++nKept;
                ++arCounts[tMetadata.m_tNs];
            }
            else
            {
                arEvicted.push_back(tMetadata.m_sId);
            }
        }
        if (arEvicted.empty())
        {
            return;
        }
        Sql(m_pDb, "BEGIN IMMEDIATE");
        try
        {
            for (const auto &tId : arEvicted)
            {
                TStatement tRemove(m_pDb, "DELETE FROM history WHERE id=?");
                tRemove.Text(1, tId);
                tRemove.Next();
            }
            Sql(m_pDb, "COMMIT");
        }
        catch (...)
        {
            sqlite3_exec(m_pDb, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
        for (const auto &tId : arEvicted)
        {
            m_arPending.erase(tId);
            if (auto tFound = m_tRuntime.find(tId); tFound != m_tRuntime.end())
            {
                m_nRuntimeBytes -= tFound->second.m_tCipher.bytes.size();
                m_tRuntime.erase(tFound);
            }
        }
    }
    void Accept(CommandHistoryItem tItem, bool bPersistent)
    {
        ClearSuggestionCache(); // 入队sequence可先于FIFO中的本次写入变化；写入边界仍须撤销。
        TItemWiper tItemWiper{tItem};
        if (m_bStoragePaused)
        {
            throw std::runtime_error("history storage paused");
        }
        const auto tId = Dedup(m_tKey.bytes(), tItem);
        Row tRow;
        tRow.m_sId = tId;
        tRow.m_tNs = Namespace(m_tKey.bytes(), tItem.context);
        tRow.m_tServer = Digest(m_tKey.bytes(), "server-v1", {tItem.context.server_id});
        if (Removed(tRow))
        {
            return;
        }
        tRow.m_nLastUsed = tItem.last_used;
        tRow.m_bPersistent = bPersistent;
        if (auto tPrior = Get(tId))
        {
            tRow.m_nCount = std::min<std::uint64_t>(tPrior->m_nCount + 1, INT64_MAX);
        }
        if (auto tFound = m_tRuntime.find(tId); tFound != m_tRuntime.end())
        {
            tRow.m_nCount = std::min<std::uint64_t>(tFound->second.m_nCount + 1, INT64_MAX);
        }
        auto tPlain = Serialize(tItem);
        tRow.m_tCipher = Encrypt(m_tKey.bytes(), tPlain.bytes(), tRow.Aad());
        Wipe(tItem);
        if (bPersistent)
        {
            // 磁盘不可写时仍保持内存有界；不会为历史功能无限缓存新命令。
            if (m_arPending.size() >= 128 && !m_arPending.contains(tId))
            {
                throw std::runtime_error("history pending limit");
            }
            m_arPending.insert_or_assign(tId, std::move(tRow));
            if (auto tFound = m_tRuntime.find(tId); tFound != m_tRuntime.end())
            {
                m_nRuntimeBytes -= tFound->second.m_tCipher.bytes.size();
                m_tRuntime.erase(tFound);
            }
            if (m_tDeadline == Clock::time_point::max())
            {
                m_tDeadline = Clock::now() + std::chrono::milliseconds(500);
            }
        }
        else
        {
            if (auto tFound = m_tRuntime.find(tId); tFound != m_tRuntime.end())
            {
                m_nRuntimeBytes -= tFound->second.m_tCipher.bytes.size();
            }
            m_nRuntimeBytes += tRow.m_tCipher.bytes.size();
            m_tRuntime.insert_or_assign(tId, std::move(tRow));
            BoundRuntime();
        }
    }
    template <class Visit>
    bool Each(Visit tVisit, std::string_view sNs = {}, const SuggestionCancellation &tCancellation = {})
    {
        if (IsCancelled(tCancellation))
        {
            return false;
        }
        if (m_bStoragePaused)
        {
            throw std::runtime_error("history storage paused");
        }
        // 逐行验证/解密，仅保留一条临时明文，绝不在启动时缓存整个历史库。
        TStatement tStatement(
            m_pDb,
            sNs.empty() ? pKSelect : "SELECT id,ns,server,last_used,use_count,nonce,payload FROM history WHERE ns=?");
        if (!sNs.empty())
        {
            tStatement.Text(1, sNs);
        }
        while (!IsCancelled(tCancellation) && tStatement.Next())
        {
            // SQLite 单次 step 和单条解密有界；取消后不再读取/解密下一条记录。
            if (IsCancelled(tCancellation))
            {
                return false;
            }
            auto tRow = ReadRow(tStatement);
            if (Removed(tRow) || m_arPending.contains(tRow.m_sId) || m_tRuntime.contains(tRow.m_sId))
            {
                continue;
            }
            tVisit(tRow);
        }
        for (const auto &[id, row] : m_arPending)
        {
            if (IsCancelled(tCancellation))
            {
                return false;
            }
            if (!Removed(row) && !m_tRuntime.contains(id))
            {
                tVisit(row);
            }
        }
        for (const auto &[id, row] : m_tRuntime)
        {
            if (IsCancelled(tCancellation))
            {
                return false;
            }
            if (!Removed(row))
            {
                tVisit(row);
            }
        }
        return !IsCancelled(tCancellation);
    }
    bool Current(std::uint64_t nValue) const
    {
        std::lock_guard tLock(mutex);
        return nValue == m_nEpoch && !m_bStopping;
    }
    std::vector<CommandHistoryItem> Suggestions(const std::vector<HistoryContext> &arContexts,
                                                const std::string &sCwd,
                                                const std::string &sPrefix,
                                                std::size_t nLimit,
                                                const SuggestionCancellation &tCancellation)
    {
        if (m_bStoragePaused)
        {
            throw std::runtime_error("history storage paused");
        }
        std::vector<CommandHistoryItem> arResults;
        TItemsWiper tResultWiper{arResults};
        SecureBuffer tScratch;
        std::vector<std::string> arNamespaces;
        std::string sScope;
        for (const auto &tContext : arContexts)
        {
            arNamespaces.push_back(Namespace(m_tKey.bytes(), tContext));
            sScope += arNamespaces.back(); // 每项固定64字符，分区顺序也属于查询身份。
        }
        sScope = Digest(m_tQueueKey.bytes(), "suggestion-scope-v1", {sScope, sCwd});
        const auto tQuery = Digest(m_tQueueKey.bytes(), "suggestion-query-v1", {sScope, sPrefix});
        std::uint64_t current_epoch{}, current_sequence{};
        {
            std::lock_guard tLock(mutex);
            current_epoch = m_nEpoch;
            current_sequence = m_tSequence;
        }
        std::erase_if(m_arSuggestionCache,
                      [&](const auto &tCached)
                      {
                          return tCached.m_nEpoch != current_epoch || tCached.m_tSequence != current_sequence ||
                                 tCached.m_tSqlChanges != sqlite3_total_changes64(m_pDb) ||
                                 Clock::now() - tCached.m_tCreated >= std::chrono::seconds(5);
                      });
        for (const auto &tCached : m_arSuggestionCache)
        {
            if (tCached.m_sScope != sScope || tCached.m_nLimit < nLimit)
            {
                continue;
            }
            bool bReusable = tCached.m_tQuery == tQuery;
            if (!bReusable && tCached.m_bComplete)
            {
                auto tPrior = Decrypt(m_tQueueKey.bytes(), tCached.m_tPrefix, "suggestion-prefix-v1");
                bReusable = tPrior &&
                            sPrefix.starts_with(std::string_view(reinterpret_cast<const char *>(tPrior->bytes().data()),
                                                                 tCached.m_tPrefix.bytes.size() - 16));
            }
            if (!bReusable)
            {
                continue;
            }
            for (const auto &tRow : tCached.m_arRows)
            {
                if (IsCancelled(tCancellation))
                {
                    return {};
                }
                auto tItem = Decode(tRow, tScratch);
                if (!tItem)
                {
                    continue;
                }
                TItemWiper tWipe{*tItem};
                if (tItem->command.starts_with(sPrefix) && tItem->command != sPrefix && arResults.size() < nLimit)
                {
                    arResults.push_back(std::move(*tItem));
                }
            }
#ifdef SLINK_HISTORY_TEST_EPILOGUE
            test_hooks::HistorySuggestionCacheHit();
#endif
            tResultWiper.m_bActive = false;
            return arResults;
        }
#ifdef SLINK_HISTORY_TEST_EPILOGUE
        test_hooks::HistorySuggestionScanned();
#endif
        bool bTruncated{};
        const auto tBetter = [&sCwd](const CommandHistoryItem &tA, const CommandHistoryItem &tB)
        {
            if (!sCwd.empty() && (tA.cwd == sCwd) != (tB.cwd == sCwd))
            {
                return tA.cwd == sCwd;
            }
            const auto tAFrequency = CompletionFrequencyWeight(tA.use_count);
            const auto tBFrequency = CompletionFrequencyWeight(tB.use_count);
            if (tAFrequency != tBFrequency)
            {
                return tAFrequency > tBFrequency;
            }
            if (tA.last_used != tB.last_used)
            {
                return tA.last_used > tB.last_used;
            }
            if (tA.use_count != tB.use_count)
            {
                return tA.use_count > tB.use_count;
            }
            return tA.id < tB.id;
        };
        for (const auto &tContext : arContexts)
        {
            if (IsCancelled(tCancellation))
            {
                return {};
            }
            const auto tNs = Namespace(m_tKey.bytes(), tContext);
            const bool bCompleted = Each(
                [&](const Row &tRow)
                {
                    if (tRow.m_tNs != tNs || IsCancelled(tCancellation))
                    {
                        return;
                    }
                    auto tItem = Decode(tRow, tScratch);
                    if (!tItem)
                    {
                        return;
                    }
                    TItemWiper tItemWiper{*tItem};
                    if (IsCancelled(tCancellation))
                    {
                        return;
                    }
                    if (!tItem->command.starts_with(sPrefix) || tItem->command == sPrefix ||
                        IsRoutineShellCommand(tItem->command))
                    {
                        Wipe(*tItem);
                        return;
                    }
                    const auto tDuplicate = arContexts.size() > 1
                                                ? std::find_if(arResults.begin(),
                                                               arResults.end(),
                                                               [&](const auto &tExisting)
                                                               {
                                                                   return tExisting.command == tItem->command;
                                                               })
                                                : arResults.end();
                    const bool bReplaced = tDuplicate != arResults.end();
                    if (bReplaced)
                    {
                        if (!tBetter(*tItem, *tDuplicate))
                        {
                            return;
                        }
                        Wipe(*tDuplicate);
                        *tDuplicate = std::move(*tItem);
                    }
                    else
                    {
                        arResults.push_back(std::move(*tItem));
                    }
                    // 固定小候选集按插入顺序调整，不为每条命中重新全排序。
                    for (std::size_t nI = arResults.size(); nI > 1 && tBetter(arResults[nI - 1], arResults[nI - 2]);
                         --nI)
                    {
                        std::swap(arResults[nI - 1], arResults[nI - 2]);
                    }
                    // 替换跨分区重复项可能改变中间位置；只有这条路径需要完整排序。
                    if (bReplaced)
                    {
                        std::sort(arResults.begin(), arResults.end(), tBetter);
                    }
                    if (arResults.size() > nLimit)
                    {
                        bTruncated = true;
                        Wipe(arResults.back());
                        arResults.pop_back();
                    }
                },
                tNs,
                tCancellation);
            if (!bCompleted)
            {
                return {}; // result_wiper 擦除取消前已收集的有界候选。
            }
        }
        // 缓存失败只降级本轮复用，不能丢弃已经找到的建议。
        try
        {
            TSuggestionCache tCached;
            tCached.m_sScope = sScope;
            tCached.m_tQuery = tQuery;
            tCached.m_nLimit = nLimit;
            tCached.m_bComplete = !bTruncated;
            tCached.m_nEpoch = current_epoch;
            tCached.m_tSequence = current_sequence;
            tCached.m_tSqlChanges = sqlite3_total_changes64(m_pDb);
            tCached.m_tCreated = Clock::now();
            tCached.m_tPrefix = Encrypt(
                m_tQueueKey.bytes(), std::as_bytes(std::span(sPrefix.data(), sPrefix.size())), "suggestion-prefix-v1");
            tCached.m_arRows.reserve(arResults.size());
            tCached.m_tBytes = sizeof(TSuggestionCache) + tCached.m_sScope.capacity() + tCached.m_tQuery.capacity() +
                               tCached.m_tPrefix.bytes.capacity() + tCached.m_arRows.capacity() * sizeof(Row);
            for (const auto &tItem : arResults)
            {
                auto tRow = m_tRuntime.find(tItem.id);
                auto tSaved = tRow != m_tRuntime.end() ? std::optional<Row>(tRow->second) : Get(tItem.id);
                if (!tSaved)
                {
                    throw std::runtime_error("history cache row unavailable");
                }
                tCached.m_tBytes += tSaved->m_tCipher.bytes.capacity() + tSaved->m_sId.capacity() +
                                    tSaved->m_tNs.capacity() + tSaved->m_tServer.capacity() + 3;
                if (tCached.m_tBytes > nKSuggestionCacheBytes)
                {
                    throw std::length_error("history query cache budget");
                }
                tCached.m_arRows.push_back(std::move(*tSaved));
            }
            std::size_t nBytes = tCached.m_tBytes;
            for (const auto &tOld : m_arSuggestionCache)
            {
                nBytes += tOld.m_tBytes;
            }
            while (!m_arSuggestionCache.empty() && (m_arSuggestionCache.size() >= 4 || nBytes > nKSuggestionCacheBytes))
            {
                nBytes -= m_arSuggestionCache.front().m_tBytes;
                m_arSuggestionCache.erase(m_arSuggestionCache.begin());
            }
            m_arSuggestionCache.push_back(std::move(tCached));
        }
        catch (...)
        {
        }
        tResultWiper.m_bActive = false;
        return arResults;
    }
    CommandHistoryPage Page(const CommandHistoryFilter &tFilter,
                            const std::vector<HistoryContext> &arContexts,
                            const std::string &sSearch,
                            std::size_t nOffset,
                            std::size_t nLimit)
    {
        // 管理查询是低频操作；先提交有界批次，使分页总数严格遵守持久化配额。
        FlushRows();
        struct Match
        {
            std::string m_sId;
            std::int64_t m_nTime;
            std::uint64_t m_nCount;
        };
        std::vector<Match> arMatches;
        SecureBuffer tScratch;
        Each(
            [&](const Row &tRow)
            {
                auto tItem = Decode(tRow, tScratch);
                if (!tItem)
                {
                    return;
                }
                TItemWiper tItemWiper{*tItem};
                const bool bMatch =
                    (arContexts.empty() ||
                     std::find(arContexts.begin(), arContexts.end(), tItem->context) != arContexts.end()) &&
                    (tFilter.server_id.empty() || tItem->context.server_id == tFilter.server_id) &&
                    (tFilter.username.empty() || tItem->context.username == tFilter.username) &&
                    (tFilter.shell.empty() || tItem->context.shell == tFilter.shell) &&
                    (sSearch.empty() || tItem->command.find(sSearch) != std::string::npos);
                if (bMatch)
                {
                    arMatches.push_back({tRow.m_sId, tRow.m_nLastUsed, tRow.m_nCount});
                }
                Wipe(*tItem);
            });
        std::sort(arMatches.begin(),
                  arMatches.end(),
                  [](const Match &tA, const Match &tB)
                  {
                      if (tA.m_nTime != tB.m_nTime)
                      {
                          return tA.m_nTime > tB.m_nTime;
                      }
                      if (tA.m_nCount != tB.m_nCount)
                      {
                          return tA.m_nCount > tB.m_nCount;
                      }
                      return tA.m_sId < tB.m_sId;
                  });
        CommandHistoryPage tResult;
        TItemsWiper tResultWiper{tResult.items};
        tResult.total = arMatches.size();
        const auto tStart = std::min(nOffset, arMatches.size());
        const auto tEnd = tStart + std::min(arMatches.size() - tStart, std::min<std::size_t>(nLimit, 100));
        for (auto tI = tStart; tI < tEnd; ++tI)
        {
            std::optional<Row> tRow;
            if (auto tFound = m_tRuntime.find(arMatches[tI].m_sId); tFound != m_tRuntime.end())
            {
                tRow = tFound->second;
            }
            else
            {
                tRow = Get(arMatches[tI].m_sId);
            }
            if (tRow)
            {
                if (auto tItem = Decode(*tRow, tScratch))
                {
                    tResult.items.push_back(std::move(*tItem));
                }
            }
        }
        tResultWiper.m_bActive = false;
        return tResult;
    }
    StorageStatus Rotate()
    {
        if (m_bStoragePaused)
        {
            return Error(StorageErrc::io_error, L"历史存储提交结果不确定，请重启后重试。");
        }
        if (!m_tPersistKey)
        {
            return Error(StorageErrc::unsupported, L"未配置历史密钥保存接口，无法安全清空全部历史。");
        }
        SecureBuffer next(kKeyBytes), ring(kKeyBytes * 2);
        randombytes_buf(next.bytes().data(), next.size());
        std::memcpy(ring.bytes().data(), m_tKey.bytes().data(), kKeyBytes);
        std::memcpy(ring.bytes().data() + kKeyBytes, next.bytes().data(), kKeyBytes);
        // 两槽临时密钥环与库内 active_key_id 配合，使任意崩溃点均可选择正确密钥。
        auto tSaved = m_tPersistKey(std::string(kVaultKeyName), ring.bytes());
        if (!tSaved)
        {
            return tSaved;
        }
        bool bCommitting = false;
        try
        {
            Sql(m_pDb, "BEGIN IMMEDIATE");
            Sql(m_pDb, "DELETE FROM history");
            TStatement tActive(m_pDb, "INSERT OR REPLACE INTO meta(key,value) VALUES('active_key_id',?)");
            tActive.Text(1, Digest(next.bytes(), "key-id-v1", {}));
            tActive.Next();
            bCommitting = true;
            Sql(m_pDb, "COMMIT");
        }
        catch (...)
        {
            sqlite3_exec(m_pDb, "ROLLBACK", nullptr, nullptr, nullptr);
            // I/O 错误可能使 COMMIT 结果不确定，不能擅自删掉新槽。重开时由库内
            // active_key_id 选择 old/new；当前实例宁可停用历史，也不带错密钥继续写。
            m_bStoragePaused = bCommitting;
            throw;
        }
        m_arPending.clear();
        m_tRuntime.clear();
        m_nRuntimeBytes = 0;
        m_arPendingCleanupServers.clear();
        m_arPendingPruneAllowed.reset();
        m_arRemovedPersistentServers.clear();
        m_tCleanupDeadline = Clock::time_point::max();
        m_tDeadline = Clock::time_point::max();
        m_tRetryNotBefore = Clock::time_point::min();
        m_tKey = std::move(next);
        tSaved = m_tPersistKey(std::string(kVaultKeyName), m_tKey.bytes());
        if (!tSaved)
        {
            return tSaved; // 已逻辑清空，但旧槽未能移除；明确报错，不假称已完成密钥销毁。
        }
        sqlite3_wal_checkpoint_v2(m_pDb, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
        return StorageStatus::Ok();
    }
};

CommandHistoryService::CommandHistoryService(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
CommandHistoryService::~CommandHistoryService()
{
    Shutdown();
}

StorageResult<std::shared_ptr<CommandHistoryService>>
CommandHistoryService::Open(const std::filesystem::path &sPath, storage::Vault &tVault, KeyPersistence tPersistKey)
{
    using Result = StorageResult<std::shared_ptr<CommandHistoryService>>;
    SensitiveOperationScope tSensitive;
    try
    {
        if (sodium_init() < 0)
        {
            return Result::Failure(Error(StorageErrc::backend_error, L"历史加密初始化失败。"));
        }
        if (sPath.empty())
        {
            return Result::Failure(Error(StorageErrc::invalid_argument, L"历史数据库路径为空。"));
        }
        if (!sPath.parent_path().empty())
        {
            std::filesystem::create_directories(sPath.parent_path());
        }
        auto tImpl = std::make_unique<Impl>();
        if (sqlite3_open16(sPath.c_str(), &tImpl->m_pDb) != SQLITE_OK)
        {
            return Result::Failure(Error(StorageErrc::io_error, L"无法打开终端历史数据库。"));
        }
        // 正常加密行不超过 48 KiB；损坏数据库的超长记录应返回错误而不是占尽内存。
        sqlite3_limit(tImpl->m_pDb, SQLITE_LIMIT_LENGTH, 128 * 1024);
        sqlite3_limit(tImpl->m_pDb, SQLITE_LIMIT_SQL_LENGTH, 16 * 1024);
        sqlite3_busy_timeout(tImpl->m_pDb, 500);
        Sql(tImpl->m_pDb,
            "PRAGMA trusted_schema=OFF;PRAGMA secure_delete=ON;PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=FULL;PRAGMA cache_size=-256;PRAGMA mmap_size=0;"
            "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY,value "
            "BLOB);"
            "CREATE TABLE IF NOT EXISTS history(id TEXT PRIMARY KEY,ns TEXT NOT NULL,"
            "server TEXT NOT NULL,last_used INTEGER NOT NULL,use_count INTEGER NOT NULL,"
            "nonce BLOB NOT NULL,payload BLOB NOT NULL);"
            "CREATE INDEX IF NOT EXISTS history_ns ON history(ns,last_used);"
            "CREATE INDEX IF NOT EXISTS history_recency ON history(last_used,id);"
            "CREATE INDEX IF NOT EXISTS history_server ON history(server)");
        std::string sActiveId;
        {
            TStatement tActive(tImpl->m_pDb, "SELECT value FROM meta WHERE key='active_key_id'");
            if (tActive.Next())
            {
                sActiveId = tActive.Text(0);
            }
        }
        bool bHasRows = false;
        {
            TStatement tRows(tImpl->m_pDb, "SELECT 1 FROM history LIMIT 1");
            bHasRows = tRows.Next();
        }
        if (bHasRows && sActiveId.empty())
        {
            return Result::Failure(Error(StorageErrc::corrupt_data, L"终端历史缺少密钥标识。"));
        }
        auto tStored = tVault.Get(std::string(kVaultKeyName));
        if (!tStored)
        {
            if (tStored.status().code != StorageErrc::not_found || bHasRows || !sActiveId.empty())
            {
                return Result::Failure(Error(StorageErrc::locked, L"终端历史密钥缺失或保险库未解锁。"));
            }
            SecureBuffer tCreated(kKeyBytes);
            randombytes_buf(tCreated.bytes().data(), tCreated.size());
            auto tSaved = tPersistKey ? tPersistKey(std::string(kVaultKeyName), tCreated.bytes())
                                      : tVault.Put(std::string(kVaultKeyName), tCreated.bytes());
            if (!tSaved)
            {
                return Result::Failure(std::move(tSaved));
            }
            tImpl->m_tKey = std::move(tCreated);
        }
        else
        {
            auto tSecret = std::move(tStored).value();
            if (tSecret.size() != kKeyBytes && tSecret.size() != kKeyBytes * 2)
            {
                return Result::Failure(Error(StorageErrc::corrupt_data, L"终端历史密钥格式无效。"));
            }
            std::optional<std::size_t> nChosen;
            for (std::size_t nOffset = 0; nOffset < tSecret.size(); nOffset += kKeyBytes)
            {
                if (sActiveId.empty() ||
                    Digest(tSecret.bytes().subspan(nOffset, kKeyBytes), "key-id-v1", {}) == sActiveId)
                {
                    nChosen = nOffset;
                }
            }
            if (!nChosen)
            {
                return Result::Failure(Error(StorageErrc::authentication_failed, L"终端历史密钥与数据库不匹配。"));
            }
            tImpl->m_tKey = SecureBuffer(kKeyBytes);
            std::memcpy(tImpl->m_tKey.bytes().data(), tSecret.bytes().data() + *nChosen, kKeyBytes);
            if (tSecret.size() == kKeyBytes * 2 && tPersistKey)
            {
                auto tSaved = tPersistKey(std::string(kVaultKeyName), tImpl->m_tKey.bytes());
                if (!tSaved)
                {
                    tImpl->m_tDiagnostic = tSaved;
                }
            }
        }
        if (sActiveId.empty())
        {
            if (bHasRows)
            {
                return Result::Failure(Error(StorageErrc::corrupt_data, L"终端历史缺少密钥标识。"));
            }
            TStatement tActive(tImpl->m_pDb, "INSERT INTO meta(key,value) VALUES('active_key_id',?)");
            tActive.Text(1, Digest(tImpl->m_tKey.bytes(), "key-id-v1", {}));
            tActive.Next();
        }
        tImpl->m_tPersistKey = std::move(tPersistKey);
        tImpl->m_tQueueKey = SecureBuffer(kKeyBytes);
        randombytes_buf(tImpl->m_tQueueKey.bytes().data(), tImpl->m_tQueueKey.size());
        auto tService = std::shared_ptr<CommandHistoryService>(new CommandHistoryService(std::move(tImpl)));
        // 打开/校验密钥本身不占用常驻线程；第一次真正入队才创建历史worker。
        sqlite3_db_release_memory(tService->m_pImpl->m_pDb);
        return Result::Success(std::move(tService));
    }
    catch (...)
    {
        return Result::Failure(Error(StorageErrc::io_error, L"终端历史不可用，终端连接不受影响。"));
    }
}

void CommandHistoryService::SetPreferences(CommandHistoryPreferences tPreferences)
{
    {
        std::lock_guard tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping ||
            (m_pImpl->m_tPrefs.enabled == tPreferences.enabled && m_pImpl->m_tPrefs.persist == tPreferences.persist))
        {
            return;
        }
        m_pImpl->m_tPrefs = tPreferences;
        ++m_pImpl->m_nEpoch;
        // 已退场说明没有待落盘批次；关闭功能不应反而创建一个空闲工作线程。
        if (m_pImpl->m_bWorkerRunning && m_pImpl->m_arJobs.size() < 4096)
        {
            m_pImpl->m_arJobs.emplace_back(
                [tImpl = m_pImpl.get()]
                {
                    // 设置只影响之后接收的命令。此前已经确认的命令按原 persist 快照落盘，
                    // 运行期历史也保留；只有显式删除/清空才销毁已有历史。
                    tImpl->FlushRows();
                });
        }
    }
    m_pImpl->changed.notify_one();
}
CommandHistoryPreferences CommandHistoryService::preferences() const
{
    std::lock_guard tLock(m_pImpl->mutex);
    return m_pImpl->m_tPrefs;
}
StorageStatus CommandHistoryService::status() const
{
    std::lock_guard tLock(m_pImpl->mutex);
    return m_pImpl->m_tDiagnostic;
}
std::uint64_t CommandHistoryService::revision() const
{
    std::lock_guard tLock(m_pImpl->mutex);
    return m_pImpl->m_nEpoch;
}

bool CommandHistoryService::IsRecordable(std::string_view sCommand) noexcept
{
    // 内容按用户原文保留；前导空白是显式“不收集”手势，不猜测参数是否敏感。
    return !sCommand.empty() && sCommand.size() <= kMaximumCommandBytes && ValidHistoryText(sCommand, true) &&
           !IsRoutineShellCommand(sCommand);
}

bool CommandHistoryService::Record(HistoryContext tContext, std::string cwd, std::string command, StatusCallback tDone)
{
    Impl::TWorkerReaper tReap{*m_pImpl};
    SensitiveOperationScope tSensitive;
    TextWiper cwd_wiper{cwd}, command_wiper{command};
    if (!ValidContext(tContext) || cwd.size() > 32768 || !ValidHistoryText(cwd) || !IsRecordable(command))
    {
        Wipe(command);
        Wipe(cwd);
        if (!tDone)
        {
            std::lock_guard tLock(m_pImpl->mutex);
            return !m_pImpl->m_bStopping; // 被过滤的导航命令没有回调，也没有理由唤醒历史worker。
        }
        return m_pImpl->Enqueue(
            [tDone = std::move(tDone)]() mutable
            {
                Deliver(tDone, StorageStatus::Ok());
            });
    }
    try
    {
        struct TPacket
        {
            TCipher m_tCipher;
            std::string m_sContext, m_tServer;
            std::uint64_t m_nPolicy{};
            std::uint64_t m_tGeneration{};
            std::uint64_t m_tSequence{};
            std::int64_t m_nTime{};
            bool m_bPersistent{};
        };
        auto tPacket = std::make_shared<TPacket>();
        CommandHistoryItem tItem;
        TItemWiper tItemWiper{tItem};
        tItem.context = std::move(tContext);
        // Copy before wiping the parameter, including its SSO bytes; a move
        // leaves the source size zero without proving its inline bytes erased.
        tItem.cwd = cwd;
        tItem.command = command;
        Wipe(cwd);
        Wipe(command);
        auto tPlain = Serialize(tItem);
        std::lock_guard tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping || !m_pImpl->m_tPrefs.enabled ||
            m_pImpl->m_arRemovedServers.contains(m_pImpl->ServerKey(tItem.context.server_id)))
        {
            Wipe(tItem);
            if (m_pImpl->m_bStopping || (tDone && m_pImpl->m_arJobs.size() >= 4096))
            {
                return false;
            }
            if (tDone)
            {
                if (!m_pImpl->EnsureWorkerLocked())
                {
                    return false;
                }
                m_pImpl->m_arJobs.emplace_back(
                    [tDone = std::move(tDone)]() mutable
                    {
                        Deliver(tDone, StorageStatus::Ok());
                    });
                m_pImpl->changed.notify_one();
            }
            return true;
        }
        tPacket->m_sContext = m_pImpl->ContextKey(tItem.context);
        tPacket->m_tServer = m_pImpl->ServerKey(tItem.context.server_id);
        tPacket->m_nPolicy = m_pImpl->m_nPolicyEpoch;
        tPacket->m_tGeneration = m_pImpl->m_arContextEpochs[tPacket->m_sContext];
        tPacket->m_tSequence = ++m_pImpl->m_tSequence;
        tPacket->m_nTime = Now();
        tPacket->m_bPersistent = m_pImpl->m_tPrefs.persist;
        tPacket->m_tCipher = Encrypt(m_pImpl->m_tQueueKey.bytes(), tPlain.bytes(), "queued-history-v1");
        Wipe(tItem);
        const auto tBytes = tPacket->m_tCipher.bytes.size();
        if (m_pImpl->m_arJobs.size() >= 4096 || m_pImpl->m_nQueuedBytes + tBytes > kMaximumCacheBytes ||
            !m_pImpl->EnsureWorkerLocked())
        {
            m_pImpl->m_tDiagnostic = Error(StorageErrc::backend_error, L"终端历史队列已满，已跳过本条记录。");
            return false;
        }
        m_pImpl->m_arJobs.emplace_back(
            [tImpl = m_pImpl.get(), tPacket, tDone = std::move(tDone), tBytes]() mutable
            {
                StorageStatus tResult;
                try
                {
                    std::unique_lock tGuard(tImpl->mutex);
                    tImpl->m_nQueuedBytes -= tBytes;
                    const bool bCurrent = tPacket->m_nPolicy == tImpl->m_nPolicyEpoch &&
                                          tPacket->m_tGeneration == tImpl->m_arContextEpochs[tPacket->m_sContext] &&
                                          !tImpl->m_arRemovedServers.contains(tPacket->m_tServer);
                    if (!bCurrent)
                    {
                        tGuard.unlock();
                        Deliver(tDone, StorageStatus::Ok());
                        return;
                    }
                    auto tDecoded = Decrypt(tImpl->m_tQueueKey.bytes(), tPacket->m_tCipher, "queued-history-v1");
                    CommandHistoryItem tDecodedItem;
                    TItemWiper tDecodedWiper{tDecodedItem};
                    if (!tDecoded ||
                        !Deserialize(tDecoded->bytes().first(tPacket->m_tCipher.bytes.size() - 16), tDecodedItem))
                    {
                        throw std::runtime_error("history queue decode");
                    }
                    tDecodedItem.last_used = tPacket->m_nTime;
                    const auto tId = Dedup(tImpl->m_tKey.bytes(), tDecodedItem);
                    const auto tTombstone = tImpl->m_arTombstones.find(tId);
                    const bool bDeleted =
                        tTombstone != tImpl->m_arTombstones.end() && tPacket->m_tSequence <= tTombstone->second;
                    tGuard.unlock();
                    if (!bDeleted)
                    {
                        tImpl->Accept(std::move(tDecodedItem), tPacket->m_bPersistent);
                    }
                    else
                    {
                        Wipe(tDecodedItem);
                    }
                }
                catch (...)
                {
                    tResult = Error(StorageErrc::io_error, L"未能保存终端历史，本次终端操作不受影响。");
                    tImpl->Diagnostic(tResult);
                }
                Deliver(tDone, std::move(tResult));
            });
        m_pImpl->m_nQueuedBytes += tBytes;
        m_pImpl->changed.notify_one();
        return true;
    }
    catch (...)
    {
        Wipe(command);
        Wipe(cwd);
        m_pImpl->Diagnostic(Error(StorageErrc::backend_error, L"终端历史采集失败。"));
        return false;
    }
}

bool CommandHistoryService::Suggest(HistoryContext tContext,
                                    std::string cwd,
                                    std::string prefix,
                                    ItemsCallback tDone,
                                    std::size_t nLimit,
                                    SuggestionCancellation tCancellation)
{
    TextWiper cwd_wiper{cwd}, prefix_wiper{prefix};
    return SuggestContexts({std::move(tContext)}, cwd, prefix, std::move(tDone), nLimit, std::move(tCancellation));
}
bool CommandHistoryService::Suggest(HistorySuggestionScope tScope,
                                    std::string cwd,
                                    std::string prefix,
                                    ItemsCallback tDone,
                                    std::size_t nLimit,
                                    SuggestionCancellation tCancellation)
{
    TextWiper cwd_wiper{cwd}, prefix_wiper{prefix};
    return SuggestContexts(
        ScopeContexts(std::move(tScope)), cwd, prefix, std::move(tDone), nLimit, std::move(tCancellation));
}
bool CommandHistoryService::SuggestContexts(std::vector<HistoryContext> arContexts,
                                            const std::string &sCwd,
                                            const std::string &sPrefix,
                                            ItemsCallback tDone,
                                            std::size_t nLimit,
                                            SuggestionCancellation tCancellation)
{
    if (IsCancelled(tCancellation) || arContexts.empty() ||
        !std::all_of(arContexts.begin(), arContexts.end(), ValidContext) || sCwd.size() > 32768 ||
        sPrefix.size() > kMaximumCommandBytes)
    {
        return m_pImpl->Enqueue(
            [tDone = std::move(tDone), tCancellation = std::move(tCancellation)]() mutable
            {
                if (IsCancelled(tCancellation))
                {
                    Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
                }
                else
                {
                    Deliver(tDone, StorageResult<std::vector<CommandHistoryItem>>::Success({}));
                }
            });
    }
    std::uint64_t nEpoch;
    {
        std::lock_guard tLock(m_pImpl->mutex);
        nEpoch = m_pImpl->m_nEpoch;
    }
    auto tCrowded = [tImpl = m_pImpl.get(), tDone, nEpoch, tCancellation]() mutable
    {
        if (!IsCancelled(tCancellation) && tImpl->Current(nEpoch))
        {
            Deliver(tDone, StorageResult<std::vector<CommandHistoryItem>>::Success({}));
        }
        else
        {
            Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
        }
    };
    auto tQuery = std::make_shared<TQueryText>();
    tQuery->m_sCwd = sCwd;
    tQuery->text = sPrefix;
    return m_pImpl->Enqueue(
        [tImpl = m_pImpl.get(),
         tContexts = std::move(arContexts),
         tQuery = std::move(tQuery),
         tDone = std::move(tDone),
         tCancellation = std::move(tCancellation),
         nEpoch,
         nLimit]() mutable
        {
            using Result = StorageResult<std::vector<CommandHistoryItem>>;
            try
            {
                if (IsCancelled(tCancellation) || !tImpl->Current(nEpoch))
                {
                    tQuery->Clear();
                    Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
                    return;
                }
                bool bAllowed;
                {
                    std::lock_guard tLock(tImpl->mutex);
                    bAllowed = tImpl->m_tPrefs.enabled &&
                               !tImpl->m_arRemovedServers.contains(tImpl->ServerKey(tContexts.front().server_id));
                }
                std::vector<CommandHistoryItem> arItems;
                TItemsWiper tItemsWiper{arItems};
                if (bAllowed && !tQuery->text.empty() && tQuery->text.size() <= kMaximumCommandBytes)
                {
                    arItems = tImpl->Suggestions(tContexts,
                                                 tQuery->m_sCwd,
                                                 tQuery->text,
                                                 std::clamp<std::size_t>(nLimit, 1, kMaximumSuggestionCandidates),
                                                 tCancellation);
                }
                tQuery->Clear();
                if (IsCancelled(tCancellation) || !tImpl->Current(nEpoch))
                {
                    for (auto &tItem : arItems)
                    {
                        Wipe(tItem);
                    }
                    Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
                    return;
                }
                Deliver(tDone, Result::Success(std::move(arItems)));
            }
            catch (...)
            {
                tQuery->Clear();
                if (!IsCancelled(tCancellation) && tImpl->Current(nEpoch))
                {
                    Deliver(tDone, Result::Failure(Error(StorageErrc::backend_error, L"终端历史建议不可用。")));
                }
                else
                {
                    Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
                }
            }
        },
        std::move(tCrowded));
}
bool CommandHistoryService::List(std::optional<HistoryContext> tContext,
                                 std::string sSearch,
                                 ItemsCallback tDone,
                                 std::size_t nLimit)
{
    TextWiper tSearchWiper{sSearch};
    std::vector<HistoryContext> arContexts;
    if (tContext)
    {
        arContexts.push_back(std::move(*tContext));
    }
    return ListContexts(std::move(arContexts), sSearch, std::move(tDone), nLimit);
}
bool CommandHistoryService::List(HistorySuggestionScope tScope,
                                 std::string sSearch,
                                 ItemsCallback tDone,
                                 std::size_t nLimit)
{
    TextWiper tSearchWiper{sSearch};
    return ListContexts(ScopeContexts(std::move(tScope)), sSearch, std::move(tDone), nLimit);
}
bool CommandHistoryService::ListContexts(std::vector<HistoryContext> arContexts,
                                         const std::string &sSearch,
                                         ItemsCallback tDone,
                                         std::size_t nLimit)
{
    if (sSearch.size() > kMaximumCommandBytes || !std::all_of(arContexts.begin(), arContexts.end(), ValidContext))
    {
        return m_pImpl->Enqueue(
            [tDone = std::move(tDone)]() mutable
            {
                Deliver(tDone,
                        StorageResult<std::vector<CommandHistoryItem>>::Failure(
                            Error(StorageErrc::invalid_argument, L"终端历史筛选条件无效。")));
            });
    }
    const auto tEpoch = revision();
    auto tCrowded = [tImpl = m_pImpl.get(), tDone, tEpoch]() mutable
    {
        if (tImpl->Current(tEpoch))
        {
            Deliver(tDone,
                    StorageResult<std::vector<CommandHistoryItem>>::Failure(
                        Error(StorageErrc::backend_error, L"终端历史正在处理记录，请稍后重试。")));
        }
        else
        {
            Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
        }
    };
    auto tQuery = std::make_shared<TQueryText>();
    tQuery->text = sSearch;
    return m_pImpl->Enqueue(
        [tImpl = m_pImpl.get(),
         tContexts = std::move(arContexts),
         tQuery = std::move(tQuery),
         tDone = std::move(tDone),
         nLimit,
         tEpoch]() mutable
        {
            using Result = StorageResult<std::vector<CommandHistoryItem>>;
            try
            {
                if (!tImpl->Current(tEpoch))
                {
                    tQuery->Clear();
                    Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
                    return;
                }
                auto tPage = tImpl->Page({}, tContexts, tQuery->text, 0, std::min<std::size_t>(nLimit, 100));
                TItemsWiper tItemsWiper{tPage.items};
                tQuery->Clear();
                if (!tImpl->Current(tEpoch))
                {
                    for (auto &tItem : tPage.items)
                    {
                        Wipe(tItem);
                    }
                    Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
                    return;
                }
                Deliver(tDone, Result::Success(std::move(tPage.items)));
            }
            catch (...)
            {
                tQuery->Clear();
                if (tImpl->Current(tEpoch))
                {
                    Deliver(tDone, Result::Failure(Error(StorageErrc::backend_error, L"无法读取终端历史。")));
                }
                else
                {
                    Deliver(tDone, CancelledQuery<std::vector<CommandHistoryItem>>());
                }
            }
        },
        std::move(tCrowded));
}
bool CommandHistoryService::ListPage(
    CommandHistoryFilter tFilter, std::string sSearch, std::size_t nOffset, std::size_t nLimit, PageCallback tDone)
{
    TextWiper tSearchWiper{sSearch};
    if (sSearch.size() > kMaximumCommandBytes || tFilter.server_id.size() > 256 || tFilter.username.size() > 256 ||
        tFilter.shell.size() > 64)
    {
        Wipe(sSearch);
        return m_pImpl->Enqueue(
            [tDone = std::move(tDone)]() mutable
            {
                Deliver(tDone,
                        StorageResult<CommandHistoryPage>::Failure(
                            Error(StorageErrc::invalid_argument, L"终端历史筛选条件无效。")));
            });
    }
    const auto tEpoch = revision();
    auto tCrowded = [tImpl = m_pImpl.get(), tDone, tEpoch]() mutable
    {
        if (tImpl->Current(tEpoch))
        {
            Deliver(tDone,
                    StorageResult<CommandHistoryPage>::Failure(
                        Error(StorageErrc::backend_error, L"终端历史正在处理记录，请稍后重试。")));
        }
        else
        {
            Deliver(tDone, CancelledQuery<CommandHistoryPage>());
        }
    };
    auto tQuery = std::make_shared<TQueryText>();
    tQuery->text = sSearch;
    return m_pImpl->Enqueue(
        [tImpl = m_pImpl.get(),
         tFilter = std::move(tFilter),
         tQuery = std::move(tQuery),
         nOffset,
         nLimit,
         tDone = std::move(tDone),
         tEpoch]() mutable
        {
            using Result = StorageResult<CommandHistoryPage>;
            try
            {
                if (!tImpl->Current(tEpoch))
                {
                    tQuery->Clear();
                    Deliver(tDone, CancelledQuery<CommandHistoryPage>());
                    return;
                }
                auto tPage = tImpl->Page(tFilter, {}, tQuery->text, nOffset, std::clamp<std::size_t>(nLimit, 1, 100));
                TItemsWiper tItemsWiper{tPage.items};
                tQuery->Clear();
                if (!tImpl->Current(tEpoch))
                {
                    for (auto &tItem : tPage.items)
                    {
                        Wipe(tItem);
                    }
                    Deliver(tDone, CancelledQuery<CommandHistoryPage>());
                    return;
                }
                Deliver(tDone, Result::Success(std::move(tPage)));
            }
            catch (...)
            {
                tQuery->Clear();
                if (tImpl->Current(tEpoch))
                {
                    Deliver(tDone, Result::Failure(Error(StorageErrc::backend_error, L"无法读取终端历史。")));
                }
                else
                {
                    Deliver(tDone, CancelledQuery<CommandHistoryPage>());
                }
            }
        },
        std::move(tCrowded));
}

bool CommandHistoryService::Delete(std::vector<std::string> arIds, StatusCallback tDone)
{
    Impl::TWorkerReaper tReap{*m_pImpl};
    {
        std::lock_guard tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping || m_pImpl->m_arJobs.size() >= 4096 || !m_pImpl->EnsureWorkerLocked())
        {
            return false;
        }
        ++m_pImpl->m_nEpoch;
        for (const auto &tId : arIds)
        {
            m_pImpl->m_arTombstones[tId] = m_pImpl->m_tSequence;
        }
        m_pImpl->m_arJobs.emplace_back(
            [tImpl = m_pImpl.get(), tIds = std::move(arIds), tDone = std::move(tDone)]() mutable
            {
                tImpl->ClearSuggestionCache();
                StorageStatus tStatus;
                try
                {
                    Sql(tImpl->m_pDb, "BEGIN IMMEDIATE");
                    for (const auto &tId : tIds)
                    {
                        TStatement tRemove(tImpl->m_pDb, "DELETE FROM history WHERE id=?");
                        tRemove.Text(1, tId);
                        tRemove.Next();
                    }
                    Sql(tImpl->m_pDb, "COMMIT");
                    for (const auto &tId : tIds)
                    {
                        tImpl->m_arPending.erase(tId);
                        if (auto tFound = tImpl->m_tRuntime.find(tId); tFound != tImpl->m_tRuntime.end())
                        {
                            tImpl->m_nRuntimeBytes -= tFound->second.m_tCipher.bytes.size();
                            tImpl->m_tRuntime.erase(tFound);
                        }
                    }
                    // FIFO 屏障之前的采集此时已全部处理；无需永久积累逐记录墓碑。
                    {
                        std::lock_guard tLock(tImpl->mutex);
                        for (const auto &tId : tIds)
                        {
                            tImpl->m_arTombstones.erase(tId);
                        }
                    }
                }
                catch (...)
                {
                    sqlite3_exec(tImpl->m_pDb, "ROLLBACK", nullptr, nullptr, nullptr);
                    tStatus = Error(StorageErrc::io_error, L"删除终端历史失败。");
                    tImpl->Diagnostic(tStatus);
                }
                Deliver(tDone, std::move(tStatus));
            });
    }
    m_pImpl->changed.notify_one();
    return true;
}
bool CommandHistoryService::Clear(std::optional<HistoryContext> tContext, StatusCallback tDone)
{
    std::optional<std::vector<HistoryContext>> arContexts;
    if (tContext)
    {
        arContexts = std::vector<HistoryContext>{std::move(*tContext)};
    }
    return ClearContexts(std::move(arContexts), std::move(tDone));
}
bool CommandHistoryService::Clear(HistorySuggestionScope tScope, StatusCallback tDone)
{
    return ClearContexts(ScopeContexts(std::move(tScope)), std::move(tDone));
}
bool CommandHistoryService::ClearContexts(std::optional<std::vector<HistoryContext>> arContexts, StatusCallback tDone)
{
    Impl::TWorkerReaper tReap{*m_pImpl};
    {
        std::lock_guard tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping || m_pImpl->m_arJobs.size() >= 4096 || !m_pImpl->EnsureWorkerLocked())
        {
            return false;
        }
        ++m_pImpl->m_nEpoch;
        if (arContexts)
        {
            for (const auto &tContext : *arContexts)
            {
                ++m_pImpl->m_arContextEpochs[m_pImpl->ContextKey(tContext)];
            }
        }
        else
        {
            ++m_pImpl->m_nPolicyEpoch;
        }
        m_pImpl->m_arJobs.emplace_back(
            [tImpl = m_pImpl.get(), tContexts = std::move(arContexts), tDone = std::move(tDone)]() mutable
            {
                tImpl->ClearSuggestionCache();
                StorageStatus tStatus;
                try
                {
                    if (!tContexts)
                    {
                        tStatus = tImpl->Rotate();
                    }
                    else
                    {
                        std::vector<std::string> arNamespaces;
                        for (const auto &tContext : *tContexts)
                        {
                            arNamespaces.push_back(Namespace(tImpl->m_tKey.bytes(), tContext));
                        }
                        Sql(tImpl->m_pDb, "BEGIN IMMEDIATE");
                        try
                        {
                            for (const auto &tNs : arNamespaces)
                            {
                                TStatement tRemove(tImpl->m_pDb, "DELETE FROM history WHERE ns=?");
                                tRemove.Text(1, tNs);
                                tRemove.Next();
                            }
                            Sql(tImpl->m_pDb, "COMMIT");
                        }
                        catch (...)
                        {
                            try
                            {
                                Sql(tImpl->m_pDb, "ROLLBACK");
                            }
                            catch (...)
                            {
                            }
                            throw;
                        }
                        const auto tIncludes = [&](const auto &tPair)
                        {
                            return std::find(arNamespaces.begin(), arNamespaces.end(), tPair.second.m_tNs) !=
                                   arNamespaces.end();
                        };
                        std::erase_if(tImpl->m_arPending, tIncludes);
                        std::erase_if(tImpl->m_tRuntime,
                                      [&](const auto &tPair)
                                      {
                                          if (!tIncludes(tPair))
                                          {
                                              return false;
                                          }
                                          tImpl->m_nRuntimeBytes -= tPair.second.m_tCipher.bytes.size();
                                          return true;
                                      });
                    }
                }
                catch (...)
                {
                    tStatus = Error(StorageErrc::io_error, L"清空终端历史失败。");
                }
                if (!tStatus)
                {
                    tImpl->Diagnostic(tStatus);
                }
                Deliver(tDone, std::move(tStatus));
            });
    }
    m_pImpl->changed.notify_one();
    return true;
}
bool CommandHistoryService::RemoveServer(std::string sServerId, StatusCallback tDone)
{
    Impl::TWorkerReaper tReap{*m_pImpl};
    {
        std::lock_guard tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping)
        {
            return false;
        }
        // 即使队列拒绝清理请求，已删除配置的旧终端也不能继续产生历史；调用方可重试
        // 被拒绝的清理，下一次启动 PruneServers 仍会按配置集合补偿。
        m_pImpl->m_arRemovedServers.insert(m_pImpl->ServerKey(sServerId));
        ++m_pImpl->m_nEpoch;
        if (m_pImpl->m_arJobs.size() >= 4096 || !m_pImpl->EnsureWorkerLocked())
        {
            return false;
        }
        m_pImpl->m_arJobs.emplace_back(
            [tImpl = m_pImpl.get(), tServerId = std::move(sServerId), tDone = std::move(tDone)]() mutable
            {
                StorageStatus tStatus;
                try
                {
                    const auto tServer = Digest(tImpl->m_tKey.bytes(), "server-v1", {tServerId});
                    tImpl->m_arRemovedPersistentServers.insert(tServer);
                    tImpl->m_arPendingCleanupServers.insert(tServer);
                    tImpl->PurgeRemovedCaches();
                    tStatus = tImpl->CleanupOnce();
                }
                catch (...)
                {
                    tImpl->m_tCleanupDeadline = Clock::now() + std::chrono::seconds(5);
                    tStatus = Error(StorageErrc::io_error, L"清理服务器终端历史失败，后台将重试。");
                }
                if (!tStatus)
                {
                    tImpl->Diagnostic(tStatus);
                }
                Deliver(tDone, std::move(tStatus));
            });
    }
    m_pImpl->changed.notify_one();
    return true;
}
bool CommandHistoryService::PruneServers(std::vector<std::string> arValidServerIds, StatusCallback tDone)
{
    Impl::TWorkerReaper tReap{*m_pImpl};
    for (const auto &tId : arValidServerIds)
    {
        if (tId.empty() || tId.size() > 256 || !ValidUtf8(tId))
        {
            return m_pImpl->Enqueue(
                [tDone = std::move(tDone)]() mutable
                {
                    Deliver(tDone, Error(StorageErrc::invalid_argument, L"服务器历史清理集合无效。"));
                });
        }
    }
    {
        std::lock_guard tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping || m_pImpl->m_arJobs.size() >= 4096 || !m_pImpl->EnsureWorkerLocked())
        {
            return false;
        }
        ++m_pImpl->m_nEpoch;
        m_pImpl->m_arJobs.emplace_back(
            [tImpl = m_pImpl.get(), tIds = std::move(arValidServerIds), tDone = std::move(tDone)]() mutable
            {
                StorageStatus tStatus;
                try
                {
                    std::unordered_set<std::string> arAllowed;
                    arAllowed.reserve(tIds.size());
                    for (const auto &tId : tIds)
                    {
                        arAllowed.insert(Digest(tImpl->m_tKey.bytes(), "server-v1", {tId}));
                    }
                    tImpl->m_arPendingPruneAllowed = std::move(arAllowed);
                    tStatus = tImpl->CleanupOnce();
                }
                catch (...)
                {
                    tImpl->m_tCleanupDeadline = Clock::now() + std::chrono::seconds(5);
                    tStatus = Error(StorageErrc::io_error, L"清理服务器终端历史失败，后台将重试。");
                }
                if (!tStatus)
                {
                    tImpl->Diagnostic(tStatus);
                }
                Deliver(tDone, std::move(tStatus));
            });
    }
    m_pImpl->changed.notify_one();
    return true;
}
bool CommandHistoryService::Flush(StatusCallback tDone)
{
    return m_pImpl->Enqueue(
        [tImpl = m_pImpl.get(), tDone = std::move(tDone)]() mutable
        {
            StorageStatus tStatus;
            try
            {
                tImpl->FlushRows();
                tStatus = tImpl->CleanupOnce();
                if (!tStatus)
                {
                    tImpl->Diagnostic(tStatus);
                }
            }
            catch (...)
            {
                tStatus = Error(StorageErrc::io_error, L"保存终端历史失败。");
                tImpl->Diagnostic(tStatus);
            }
            Deliver(tDone, std::move(tStatus));
        });
}
void CommandHistoryService::Shutdown()
{
    if (!m_pImpl)
    {
        return;
    }
    {
        std::lock_guard tLock(m_pImpl->mutex);
        if (m_pImpl->IsWorkerThreadLocked())
        {
            m_pImpl->m_bStopping = true;
            ++m_pImpl->m_nEpoch;
            m_pImpl->changed.notify_one();
            return; // worker/TLS只请求停止，不能等待正在join自己的所有者线程。
        }
    }
    std::lock_guard tShutdownLock(m_pImpl->m_tShutdownMutex);
    {
        std::lock_guard tLock(m_pImpl->mutex);
        m_pImpl->m_bStopping = true;
        ++m_pImpl->m_nEpoch;
    }
    m_pImpl->JoinAllWorkers();
    // 从未创建worker，或worker已因空闲退场时，也必须完成数据库/密钥的最终销毁。
    m_pImpl->Finalize();
}
} // namespace SLink::terminal
