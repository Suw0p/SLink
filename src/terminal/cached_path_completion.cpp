#include "terminal/cached_path_completion.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

namespace SLink::terminal
{
namespace
{
constexpr std::size_t nKMaximumPathBytes = 4096;

void WipeText(std::string &sText) noexcept
{
    volatile char *pData = sText.empty() ? nullptr : sText.data();
    for (std::size_t nI = 0; nI < sText.size(); ++nI)
    {
        pData[nI] = 0;
    }
    sText.clear();
}

struct TTextWiper
{
    std::string &text;
    ~TTextWiper()
    {
        WipeText(text);
    }
};

struct TSuggestionsWiper
{
    std::vector<std::string> &m_arCommands;
    bool m_bReleased{};
    ~TSuggestionsWiper()
    {
        if (!m_bReleased)
        {
            for (auto &tCommand : m_arCommands)
            {
                WipeText(tCommand);
            }
        }
    }
};

bool ValidText(std::string_view sText) noexcept
{
    for (std::size_t nI = 0; nI < sText.size();)
    {
        const auto first = static_cast<unsigned char>(sText[nI++]);
        std::uint32_t nScalar = first;
        std::size_t nTails{};
        if (first >= 0xc2 && first <= 0xdf)
        {
            nScalar &= 0x1f;
            nTails = 1;
        }
        else if (first >= 0xe0 && first <= 0xef)
        {
            nScalar &= 0x0f;
            nTails = 2;
        }
        else if (first >= 0xf0 && first <= 0xf4)
        {
            nScalar &= 0x07;
            nTails = 3;
        }
        else if (first >= 0x80)
        {
            return false;
        }
        if (nTails > sText.size() - nI)
        {
            return false;
        }
        const auto tCount = nTails;
        while (nTails--)
        {
            const auto tTail = static_cast<unsigned char>(sText[nI++]);
            if ((tTail & 0xc0) != 0x80)
            {
                return false;
            }
            nScalar = (nScalar << 6) | (tTail & 0x3f);
        }
        if ((tCount == 1 && nScalar < 0x80) || (tCount == 2 && nScalar < 0x800) || (tCount == 3 && nScalar < 0x10000) ||
            nScalar > 0x10ffff || (nScalar >= 0xd800 && nScalar <= 0xdfff) || nScalar < 0x20 ||
            (nScalar >= 0x7f && nScalar <= 0x9f) || nScalar == 0x2028 || nScalar == 0x2029 || nScalar == 0x061c ||
            nScalar == 0x200e || nScalar == 0x200f || (nScalar >= 0x202a && nScalar <= 0x202e) ||
            (nScalar >= 0x2066 && nScalar <= 0x2069))
        {
            return false;
        }
    }
    return true;
}

bool ValidIdentity(const HistoryContext &tValue) noexcept
{
    return !tValue.server_id.empty() && tValue.server_id.size() <= 256 && !tValue.target_identity.empty() &&
           tValue.target_identity.size() <= 2048 && !tValue.username.empty() && tValue.username.size() <= 256 &&
           ValidText(tValue.server_id) && ValidText(tValue.target_identity) && ValidText(tValue.username);
}

std::string IdentityKey(const HistoryContext &tValue)
{
    std::string sResult = tValue.server_id;
    sResult += '\0';
    sResult += tValue.target_identity;
    sResult += '\0';
    sResult += tValue.username;
    return sResult;
}

// 不做词法消除 '..'：符号链接后的 '..' 可能与简单字符串归一化指向不同目录。
// 只接受已经规范的 POSIX 绝对路径，也不把 Windows 的 /C:/ 路径当作 POSIX home。
std::optional<std::string> DirectoryPath(std::string_view sPath)
{
    if (sPath.empty() || sPath.front() != '/' || sPath.starts_with("//") || sPath.size() > nKMaximumPathBytes ||
        !ValidText(sPath) || sPath.find_first_of("\\:") != sPath.npos)
    {
        return std::nullopt;
    }
    while (sPath.size() > 1 && sPath.back() == '/')
    {
        sPath.remove_suffix(1);
    }
    std::size_t nBegin = 1;
    while (nBegin < sPath.size())
    {
        const auto tEnd = sPath.find('/', nBegin);
        const auto tPart = sPath.substr(nBegin, tEnd == sPath.npos ? sPath.npos : tEnd - nBegin);
        if (tPart.empty() || tPart == "." || tPart == "..")
        {
            return std::nullopt;
        }
        if (tEnd == sPath.npos)
        {
            break;
        }
        nBegin = tEnd + 1;
    }
    return std::string(sPath);
}

bool SafeName(std::string_view sName) noexcept
{
    return !sName.empty() && sName != "." && sName != ".." && sName.size() <= nKMaximumPathBytes &&
           sName.find('/') == sName.npos && ValidText(sName);
}

std::string EscapeName(std::string_view sName)
{
    std::string sResult;
    sResult.reserve(sName.size());
    for (const unsigned char nCh : sName)
    {
        // 在未引用 token 中，ASCII 非单词字符必须转义，绝不让文件名注入 Shell 语法。
        if (nCh < 0x80 && !((nCh >= 'a' && nCh <= 'z') || (nCh >= 'A' && nCh <= 'Z') || (nCh >= '0' && nCh <= '9') ||
                            nCh == '_' || nCh == '-' || nCh == '.'))
        {
            sResult += '\\';
        }
        sResult += static_cast<char>(nCh);
    }
    return sResult;
}

struct TLiteralWord
{
    std::string text;
    char m_chOpenQuote{};
    bool m_bExpandHome{};

    TLiteralWord() = default;
    TLiteralWord(const TLiteralWord &) = delete;
    TLiteralWord &operator=(const TLiteralWord &) = delete;
    TLiteralWord(TLiteralWord &&tOther) noexcept
    {
        *this = std::move(tOther);
    }
    TLiteralWord &operator=(TLiteralWord &&tOther) noexcept
    {
        if (this == &tOther)
        {
            return *this;
        }
        WipeText(text);
        const auto tOriginalSize = tOther.text.size();
        text = std::move(tOther.text);
        // SSO move 可使源 size==0，却仍留有命令片段。容量足够时重开原逻辑范围，
        // resize 只填零且不分配；长串转移了堆所有权，目标析构负责擦除其缓冲区。
        if (tOther.text.size() < tOriginalSize && tOther.text.capacity() >= tOriginalSize)
        {
            tOther.text.resize(tOriginalSize, '\0');
        }
        WipeText(tOther.text);
        m_chOpenQuote = std::exchange(tOther.m_chOpenQuote, '\0');
        m_bExpandHome = std::exchange(tOther.m_bExpandHome, false);
        return *this;
    }
    ~TLiteralWord()
    {
        WipeText(text);
    }
};

// 这里只理解字面单词，不执行 Shell 展开。保留未闭合引号，方便逐字符输入时补后缀；
// 未引用操作符、变量、通配符和命令替换均拒绝，不从复杂命令中提取“看起来像”的路径。
std::optional<std::vector<TLiteralWord>> LiteralWords(std::string_view sInput)
{
    std::vector<TLiteralWord> arWords;
    arWords.reserve(2); // 本调用只需命令首词与末参数，绝不保留中间密码等参数副本。
    TLiteralWord tWord;
    bool bStarted{};
    bool bEscaped{};
    for (const char chCh : sInput)
    {
        if (!bStarted && tWord.text.capacity() < sInput.size())
        {
            tWord.text.reserve(sInput.size()); // 一次预留，避免明文逐字符扩容遗留副本。
        }
        if (bEscaped)
        {
            if (tWord.m_chOpenQuote == '"' && chCh != '$' && chCh != '`' && chCh != '"' && chCh != '\\')
            {
                tWord.text += '\\';
            }
            tWord.text += chCh;
            bEscaped = false;
            continue;
        }
        if (tWord.m_chOpenQuote == '\'')
        {
            if (chCh == '\'')
            {
                tWord.m_chOpenQuote = 0;
            }
            else
            {
                tWord.text += chCh;
            }
            continue;
        }
        if (chCh == '\\')
        {
            if (tWord.text.find('/') == tWord.text.npos)
            {
                tWord.m_bExpandHome = false;
            }
            bStarted = true;
            bEscaped = true;
            continue;
        }
        if (tWord.m_chOpenQuote == '"')
        {
            if (chCh == '"')
            {
                tWord.m_chOpenQuote = 0;
            }
            else if (chCh == '$' || chCh == '`' || chCh == '!')
            {
                return std::nullopt;
            }
            else
            {
                tWord.text += chCh;
            }
            continue;
        }
        if (chCh == '\'' || chCh == '"')
        {
            if (tWord.text.find('/') == tWord.text.npos)
            {
                tWord.m_bExpandHome = false;
            }
            bStarted = true;
            tWord.m_chOpenQuote = chCh;
        }
        else if (chCh == ' ')
        {
            if (bStarted)
            {
                if (arWords.size() < 2)
                {
                    arWords.push_back(std::move(tWord));
                }
                else
                {
                    arWords.back() = std::move(tWord);
                }
                tWord = {};
                bStarted = false;
            }
        }
        else
        {
            if (std::string_view("`$;&|<>(){}[]*?!#").find(chCh) != std::string_view::npos)
            {
                return std::nullopt;
            }
            if (!bStarted && chCh == '~')
            {
                tWord.m_bExpandHome = true;
            }
            bStarted = true;
            tWord.text += chCh;
        }
    }
    if (bEscaped)
    {
        return std::nullopt;
    }
    if (bStarted || (!sInput.empty() && sInput.back() == ' '))
    {
        if (arWords.size() < 2)
        {
            arWords.push_back(std::move(tWord));
        }
        else
        {
            arWords.back() = std::move(tWord);
        }
    }
    if (arWords.empty() || arWords.front().text.empty())
    {
        return std::nullopt;
    }
    return arWords;
}

std::string EscapeLiteralSuffix(std::string_view sSuffix, char chQuote)
{
    std::string sResult;
    for (const unsigned char nCh : sSuffix)
    {
        if (chQuote == '\'')
        {
            if (nCh == '\'')
            {
                sResult += "'\\''";
            }
            else
            {
                sResult += static_cast<char>(nCh);
            }
        }
        else if (chQuote == '"')
        {
            if (nCh == '!')
            {
                sResult += "\"\\!\""; // 历史展开在双引号中也可能启用，转到未引用段转义。
            }
            else
            {
                if (nCh == '$' || nCh == '`' || nCh == '"' || nCh == '\\')
                {
                    sResult += '\\';
                }
                sResult += static_cast<char>(nCh);
            }
        }
        else
        {
            if (nCh < 0x80 && !((nCh >= 'a' && nCh <= 'z') || (nCh >= 'A' && nCh <= 'Z') ||
                                (nCh >= '0' && nCh <= '9') || nCh == '_' || nCh == '-' || nCh == '.' || nCh == '/'))
            {
                sResult += '\\';
            }
            sResult += static_cast<char>(nCh);
        }
    }
    if (chQuote)
    {
        sResult += chQuote;
    }
    return sResult;
}

// 仅用于挑选缓存候选。真正的 '..' 必须交给远端 realpath/stat，不能在此宣称等价。
std::optional<std::string> LookupDirectory(std::string_view sBase, std::string_view sRelative)
{
    auto tNormalizedBase = DirectoryPath(sBase);
    if (!tNormalizedBase)
    {
        return std::nullopt;
    }
    std::string sLookup = std::move(*tNormalizedBase);
    if (sLookup.back() != '/')
    {
        sLookup += '/';
    }
    sLookup += sRelative;
    if (sLookup.size() > nKMaximumPathBytes || !ValidText(sLookup) || sLookup.find_first_of("\\:") != sLookup.npos)
    {
        return std::nullopt;
    }
    std::vector<std::string_view> arComponents;
    for (std::size_t nBegin = 1; nBegin < sLookup.size();)
    {
        const auto tSlash = sLookup.find('/', nBegin);
        const auto tPart =
            std::string_view(sLookup).substr(nBegin, tSlash == sLookup.npos ? sLookup.npos : tSlash - nBegin);
        if (tPart == "..")
        {
            if (!arComponents.empty())
            {
                arComponents.pop_back();
            }
        }
        else if (!tPart.empty() && tPart != ".")
        {
            arComponents.push_back(tPart);
        }
        if (tSlash == sLookup.npos)
        {
            break;
        }
        nBegin = tSlash + 1;
    }
    std::string sResult = "/";
    for (const auto tComponent : arComponents)
    {
        if (sResult.size() > 1)
        {
            sResult += '/';
        }
        sResult += tComponent;
    }
    return sResult;
}
// 连续有界 top-k：最大堆根部为当前最差名称，开放寻址表仅保存堆下标。
// 不为每个枚举项分配树/哈希节点，临时空间最多8192视图和16384个32位索引。
class CBoundedNameSelection final
{
public:
    struct Name
    {
        std::string_view text;
        std::uint32_t m_nBucket{};
        bool m_bDirectory{};
    };
    explicit CBoundedNameSelection(std::size_t nInputCount)
        : m_nLimit((std::min)(nInputCount, CachedPathCompletion::kMaximumEntries)),
          m_arTable(std::bit_ceil((std::max)(std::size_t{2}, m_nLimit * 2)), empty)
    {
        names_.reserve(m_nLimit);
    }
    void Add(std::string_view sText, bool bDirectory)
    {
        if (!m_nLimit)
        {
            return;
        }
        const bool bFull = names_.size() == m_nLimit;
        Name tCandidate{sText, 0, bDirectory};
        if (bFull && !Less(tCandidate, names_.front()))
        {
            return; // 已不可能进入前 k；同名目录升级也一定优于文件，因而不会被误跳过。
        }
        if (m_nDeleted >= (std::max)(std::size_t{1}, m_nLimit / 2))
        {
            Reindex();
        }
        const auto tBucket = Find(sText);
        if (m_arTable[tBucket] != empty && m_arTable[tBucket] != deleted)
        {
            const auto tIndex = m_arTable[tBucket];
            if (bDirectory && !names_[tIndex].m_bDirectory)
            {
                names_[tIndex].m_bDirectory = true;
                Down(tIndex);
            }
            return;
        }
        tCandidate.m_nBucket = static_cast<std::uint32_t>(tBucket);
        if (bFull)
        {
            m_arTable[names_.front().m_nBucket] = deleted;
            ++m_nDeleted;
            names_.front() = tCandidate;
            if (m_arTable[tBucket] == deleted)
            {
                --m_nDeleted;
            }
            m_arTable[tBucket] = 0;
            Down(0);
        }
        else
        {
            const auto tIndex = names_.size();
            names_.push_back(tCandidate);
            if (m_arTable[tBucket] == deleted)
            {
                --m_nDeleted;
            }
            m_arTable[tBucket] = static_cast<std::uint32_t>(tIndex);
            Up(tIndex);
        }
    }
    const std::vector<Name> &Finish()
    {
        std::sort(names_.begin(), names_.end(), Less);
        return names_; // 选择结束后不再访问下标索引。
    }

private:
    enum : std::uint32_t
    {
        empty = UINT32_MAX,
        deleted = UINT32_MAX - 1
    };
    static bool Less(const Name &tA, const Name &tB) noexcept
    {
        return tA.m_bDirectory != tB.m_bDirectory ? tA.m_bDirectory > tB.m_bDirectory : tA.text < tB.text;
    }
    std::size_t Find(std::string_view sText) const noexcept
    {
        const auto tMask = m_arTable.size() - 1;
        auto tBucket = std::hash<std::string_view>{}(sText)&tMask;
        auto tReusable = m_arTable.size();
        for (;;)
        {
            const auto tIndex = m_arTable[tBucket];
            if (tIndex == empty)
            {
                return tReusable == m_arTable.size() ? tBucket : tReusable;
            }
            if (tIndex == deleted)
            {
                if (tReusable == m_arTable.size())
                {
                    tReusable = tBucket;
                }
            }
            else if (names_[tIndex].text == sText)
            {
                return tBucket;
            }
            tBucket = (tBucket + 1) & tMask;
        }
    }
    void Reindex()
    {
        std::fill(m_arTable.begin(), m_arTable.end(), empty);
        m_nDeleted = 0;
        for (std::size_t nIndex = 0; nIndex < names_.size(); ++nIndex)
        {
            const auto tBucket = Find(names_[nIndex].text);
            names_[nIndex].m_nBucket = static_cast<std::uint32_t>(tBucket);
            m_arTable[tBucket] = static_cast<std::uint32_t>(nIndex);
        }
    }
    void Swap(std::size_t nA, std::size_t nB) noexcept
    {
        std::swap(names_[nA], names_[nB]);
        m_arTable[names_[nA].m_nBucket] = static_cast<std::uint32_t>(nA);
        m_arTable[names_[nB].m_nBucket] = static_cast<std::uint32_t>(nB);
    }
    void Up(std::size_t nIndex) noexcept
    {
        while (nIndex)
        {
            const auto tParent = (nIndex - 1) / 2;
            if (!Less(names_[tParent], names_[nIndex]))
            {
                return;
            }
            Swap(tParent, nIndex);
            nIndex = tParent;
        }
    }
    void Down(std::size_t nIndex) noexcept
    {
        for (;;)
        {
            auto tChild = nIndex * 2 + 1;
            if (tChild >= names_.size())
            {
                return;
            }
            if (tChild + 1 < names_.size() && Less(names_[tChild], names_[tChild + 1]))
            {
                ++tChild;
            }
            if (!Less(names_[nIndex], names_[tChild]))
            {
                return;
            }
            Swap(nIndex, tChild);
            nIndex = tChild;
        }
    }
    std::size_t m_nLimit;
    std::size_t m_nDeleted{};
    std::vector<Name> names_;
    std::vector<std::uint32_t> m_arTable;
};
} // namespace

struct CachedPathCompletion::Impl
{
    struct TName
    {
        std::string text;
        bool m_bDirectory{};
    };
    struct TSnapshot
    {
        std::vector<TName> names;
        std::size_t m_nDirectoryCount{};
        TimePoint m_tUpdated;
        std::size_t m_nBytes{};

        std::array<std::span<const TName>, 2>
        PrefixRanges(std::string_view sPrefix, bool bDirectories = true, bool bFiles = true) const
        {
            std::array<std::span<const TName>, 2> arResult{};
            const auto tFill = [&](std::size_t nSlot, auto first, auto tLast)
            {
                first = std::lower_bound(first,
                                         tLast,
                                         sPrefix,
                                         [](const TName &tName, auto tValue)
                                         {
                                             return tName.text < tValue;
                                         });
                tLast = std::partition_point(first,
                                             tLast,
                                             [&](const TName &tName)
                                             {
                                                 return tName.text.starts_with(sPrefix);
                                             });
                arResult[nSlot] = {first, tLast};
            };
            const auto tMiddle = names.begin() + static_cast<std::ptrdiff_t>(m_nDirectoryCount);
            if (bDirectories)
            {
                tFill(0, names.begin(), tMiddle);
            }
            if (bFiles)
            {
                tFill(1, tMiddle, names.end());
            }
            return arResult;
        }
    };
    struct TSession
    {
        std::string m_sServerId, m_tHome;
        std::uint64_t m_nGeneration{};
        TimePoint m_tBegan;
        std::unordered_map<std::string, std::shared_ptr<const TSnapshot>> m_arDirectories;
    };
    mutable std::mutex mutex;
    mutable std::unordered_map<std::string, TSession> m_arSessions;
    Clock m_tClock;
    std::uint64_t m_nNextGeneration{};
    mutable std::uint64_t m_nRevision{1};
    std::shared_ptr<ExpiryCallback> m_pExpiryCallback;
    std::shared_ptr<const int> m_pLifetime = std::make_shared<const int>(0);

    explicit Impl(Clock tValue) : m_tClock(std::move(tValue))
    {
        if (!m_tClock)
        {
            m_tClock = []
            {
                return std::chrono::steady_clock::now();
            };
        }
    }

    CachedPathCompletionStats Stats() const noexcept
    {
        CachedPathCompletionStats tResult;
        tResult.sessions = m_arSessions.size();
        for (const auto &[key, session] : m_arSessions)
        {
            (void)key;
            for (const auto &[path, snapshot] : session.m_arDirectories)
            {
                (void)path;
                ++tResult.directories;
                tResult.entries += snapshot->names.size();
                tResult.payload_bytes += snapshot->m_nBytes;
            }
        }
        return tResult;
    }

    // 目录快照是短期提示依据，不是文件存在性承诺；过期后递增修订号使旧候选失效。
    void Prune(TimePoint tNow) const
    {
        for (auto &[key, session] : m_arSessions)
        {
            (void)key;
            if (std::erase_if(session.m_arDirectories,
                              [tNow](const auto &tItem)
                              {
                                  return tNow - tItem.second->m_tUpdated >= kLifetime;
                              }))
            {
                ++m_nRevision;
            }
        }
    }

    std::optional<TimePoint> NextExpiry() const noexcept
    {
        std::optional<TimePoint> tResult;
        for (const auto &[key, session] : m_arSessions)
        {
            (void)key;
            for (const auto &[path, snapshot] : session.m_arDirectories)
            {
                (void)path;
                const auto tExpiry = snapshot->m_tUpdated + kLifetime;
                if (!tResult || tExpiry < *tResult)
                {
                    tResult = tExpiry;
                }
            }
        }
        return tResult;
    }

    bool EvictOldestDirectory() const
    {
        TSession *pOldestSession{};
        std::string_view sOldestPath;
        TimePoint tOldest = TimePoint::max();
        for (auto &[key, session] : m_arSessions)
        {
            (void)key;
            for (const auto &[path, snapshot] : session.m_arDirectories)
            {
                if (!pOldestSession || snapshot->m_tUpdated < tOldest)
                {
                    pOldestSession = &session;
                    sOldestPath = path;
                    tOldest = snapshot->m_tUpdated;
                }
            }
        }
        if (!pOldestSession)
        {
            return false;
        }
        pOldestSession->m_arDirectories.erase(std::string(sOldestPath));
        ++m_nRevision;
        return true;
    }
};

struct CachedPathCompletion::PreparedDirectory
{
    std::weak_ptr<const int> m_pOwner;
    std::string m_sKey, m_tPath;
    std::uint64_t m_nGeneration{};
    std::shared_ptr<const Impl::TSnapshot> m_pSnapshot;
};

CachedPathCompletion::CachedPathCompletion(Clock tClock) : m_pImpl(std::make_unique<Impl>(std::move(tClock)))
{
}
CachedPathCompletion::~CachedPathCompletion() = default;

std::uint64_t CachedPathCompletion::BeginSession(HistoryContext tIdentity, std::string sVerifiedHome) noexcept
{
    try
    {
        if (!ValidIdentity(tIdentity))
        {
            return 0;
        }
        auto tHome = DirectoryPath(sVerifiedHome);
        if (!tHome)
        {
            InvalidateServer(tIdentity.server_id);
            return 0;
        }
        auto tKey = IdentityKey(tIdentity);
        Impl::TSession tSession;
        tSession.m_sServerId = tIdentity.server_id;
        tSession.m_tHome = std::move(*tHome);
        tSession.m_tBegan = m_pImpl->m_tClock();
        std::scoped_lock tLock(m_pImpl->mutex);
        ++m_pImpl->m_nRevision;
        std::erase_if(m_pImpl->m_arSessions,
                      [&](const auto &tItem)
                      {
                          return tItem.second.m_sServerId == tIdentity.server_id;
                      });
        while (m_pImpl->m_arSessions.size() >= kMaximumSessions)
        {
            const auto tOldest = std::min_element(m_pImpl->m_arSessions.begin(),
                                                  m_pImpl->m_arSessions.end(),
                                                  [](const auto &tA, const auto &tB)
                                                  {
                                                      return tA.second.m_tBegan < tB.second.m_tBegan;
                                                  });
            m_pImpl->m_arSessions.erase(tOldest);
        }
        if (m_pImpl->m_nNextGeneration == (std::numeric_limits<std::uint64_t>::max)())
        {
            m_pImpl->m_arSessions.clear();
            m_pImpl->m_nNextGeneration = 0;
        }
        tSession.m_nGeneration = ++m_pImpl->m_nNextGeneration;
        const auto tGeneration = tSession.m_nGeneration;
        m_pImpl->m_arSessions.emplace(std::move(tKey), std::move(tSession));
        return tGeneration;
    }
    catch (...)
    {
        InvalidateServer(tIdentity.server_id);
        return 0;
    }
}

void CachedPathCompletion::EndSession(const HistoryContext &tIdentity, std::uint64_t nGeneration) noexcept
{
    try
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (std::erase_if(m_pImpl->m_arSessions,
                          [&](const auto &tItem)
                          {
                              return tItem.second.m_nGeneration == nGeneration &&
                                     tItem.second.m_sServerId == tIdentity.server_id;
                          }))
        {
            ++m_pImpl->m_nRevision;
        }
    }
    catch (...)
    {
    }
}

void CachedPathCompletion::InvalidateServer(std::string_view sServerId) noexcept
{
    try
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (std::erase_if(m_pImpl->m_arSessions,
                          [&](const auto &tItem)
                          {
                              return tItem.second.m_sServerId == sServerId;
                          }))
        {
            ++m_pImpl->m_nRevision;
        }
    }
    catch (...)
    {
    }
}

void CachedPathCompletion::Clear() noexcept
{
    try
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        ++m_pImpl->m_nRevision;
        m_pImpl->m_arSessions.clear();
    }
    catch (...)
    {
    }
}

void CachedPathCompletion::SetExpiryCallback(ExpiryCallback tCallback)
{
    auto tReplacement = tCallback ? std::make_shared<ExpiryCallback>(std::move(tCallback)) : nullptr;
    std::shared_ptr<ExpiryCallback> pPrevious;
    std::optional<TimePoint> tExpiry;
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        pPrevious = std::exchange(m_pImpl->m_pExpiryCallback, tReplacement);
        tExpiry = m_pImpl->NextExpiry();
    }
    // 回调及其捕获的析构都在锁外，允许宿主重入 Clear/next_expiry。
    if (tReplacement && tExpiry)
    {
        try
        {
            (*tReplacement)(*tExpiry);
        }
        catch (...)
        {
        }
    }
}

void CachedPathCompletion::CollectExpired() noexcept
{
    try
    {
        const auto tNow = m_pImpl->m_tClock();
        std::scoped_lock tLock(m_pImpl->mutex);
        m_pImpl->Prune(tNow);
    }
    catch (...)
    {
    }
}

std::optional<CachedPathCompletion::TimePoint> CachedPathCompletion::next_expiry() const noexcept
{
    try
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        return m_pImpl->NextExpiry();
    }
    catch (...)
    {
        return {};
    }
}

CachedPathCompletion::PreparedDirectoryPtr
CachedPathCompletion::PrepareDirectory(const HistoryContext &tIdentity,
                                       std::uint64_t nGeneration,
                                       const transfer::FileUri &tDirectory,
                                       std::span<const transfer::DirectoryEntry> arEntries,
                                       const Cancellation &tCancelled) const noexcept
{
    try
    {
        auto tPath = DirectoryPath(tDirectory.path());
        if (!nGeneration || !ValidIdentity(tIdentity) || !tDirectory.is_sftp() ||
            tDirectory.authority() != tIdentity.server_id || !tPath)
        {
            return {};
        }
        if (tCancelled && tCancelled())
        {
            return {};
        }
        const auto tKey = IdentityKey(tIdentity);
        {
            std::scoped_lock tLock(m_pImpl->mutex);
            const auto tFound = m_pImpl->m_arSessions.find(tKey);
            if (tFound == m_pImpl->m_arSessions.end() || tFound->second.m_nGeneration != nGeneration)
            {
                return {};
            }
        }
        auto tSnapshot = std::make_shared<Impl::TSnapshot>();
        tSnapshot->m_tUpdated = m_pImpl->m_tClock();
        tSnapshot->m_nBytes = tPath->size();
        CBoundedNameSelection tSelection(arEntries.size());
        auto tChildPrefix = *tPath;
        if (tChildPrefix.back() != '/')
        {
            tChildPrefix += '/';
        }
        std::size_t nInspected{};
        for (const auto &tEntry : arEntries)
        {
            if ((nInspected++ % 256) == 0 && tCancelled && tCancelled())
            {
                return {};
            }
            if (!SafeName(tEntry.name) ||
                (tEntry.stat.kind != transfer::FileKind::Directory &&
                 tEntry.stat.kind != transfer::FileKind::Regular) ||
                !tEntry.uri.is_sftp() || tEntry.uri.authority() != tIdentity.server_id)
            {
                continue;
            }
            const std::string_view sEntryPath = tEntry.uri.path();
            if (sEntryPath.size() != tChildPrefix.size() + tEntry.name.size() ||
                !sEntryPath.starts_with(tChildPrefix) || sEntryPath.substr(tChildPrefix.size()) != tEntry.name)
            {
                continue;
            }
            const bool bIsDirectory = tEntry.stat.kind == transfer::FileKind::Directory;
            tSelection.Add(tEntry.name, bIsDirectory);
        }
        const auto &tSelected = tSelection.Finish();
        tSnapshot->names.reserve(tSelected.size());
        for (const auto &tName : tSelected)
        {
            if (tName.text.size() > kMaximumPayloadBytes - tSnapshot->m_nBytes)
            {
                continue;
            }
            tSnapshot->m_nBytes += tName.text.size();
            tSnapshot->names.push_back({std::string(tName.text), tName.m_bDirectory});
            if (tName.m_bDirectory)
            {
                ++tSnapshot->m_nDirectoryCount;
            }
        }
        if (tCancelled && tCancelled())
        {
            return {};
        }
        auto tPrepared = std::make_shared<PreparedDirectory>();
        tPrepared->m_pOwner = m_pImpl->m_pLifetime;
        tPrepared->m_sKey = tKey;
        tPrepared->m_tPath = std::move(*tPath);
        tPrepared->m_nGeneration = nGeneration;
        tPrepared->m_pSnapshot = std::move(tSnapshot);
        return tPrepared;
    }
    catch (...)
    {
        return {};
    }
}

void CachedPathCompletion::PublishDirectory(PreparedDirectoryPtr tPrepared) noexcept
{
    if (!tPrepared || tPrepared->m_pOwner.lock() != m_pImpl->m_pLifetime)
    {
        return;
    }
    try
    {
        std::shared_ptr<ExpiryCallback> pNotify;
        std::optional<TimePoint> tExpiry;
        {
            std::scoped_lock tLock(m_pImpl->mutex);
            const auto tNow = m_pImpl->m_tClock();
            m_pImpl->Prune(tNow);
            if (tNow - tPrepared->m_pSnapshot->m_tUpdated >= kLifetime)
            {
                return;
            }
            auto tFound = m_pImpl->m_arSessions.find(tPrepared->m_sKey);
            if (tFound == m_pImpl->m_arSessions.end() || tFound->second.m_nGeneration != tPrepared->m_nGeneration)
            {
                return;
            }
            ++m_pImpl->m_nRevision;
            tFound->second.m_arDirectories.erase(tPrepared->m_tPath);
            auto tTotal = m_pImpl->Stats();
            while (tTotal.directories >= kMaximumDirectories ||
                   tTotal.entries + tPrepared->m_pSnapshot->names.size() > kMaximumEntries ||
                   tTotal.payload_bytes + tPrepared->m_pSnapshot->m_nBytes > kMaximumPayloadBytes)
            {
                if (!m_pImpl->EvictOldestDirectory())
                {
                    return;
                }
                tTotal = m_pImpl->Stats();
            }
            tFound->second.m_arDirectories.emplace(tPrepared->m_tPath, tPrepared->m_pSnapshot);
            pNotify = m_pImpl->m_pExpiryCallback;
            tExpiry = m_pImpl->NextExpiry();
        }
        if (pNotify && tExpiry)
        {
            try
            {
                (*pNotify)(*tExpiry);
            }
            catch (...)
            {
            }
        }
    }
    catch (...)
    {
    }
}

void CachedPathCompletion::StoreDirectory(const HistoryContext &tIdentity,
                                          std::uint64_t nGeneration,
                                          const transfer::FileUri &tDirectory,
                                          std::span<const transfer::DirectoryEntry> arEntries,
                                          const Cancellation &tCancelled) noexcept
{
    auto tPrepared = PrepareDirectory(tIdentity, nGeneration, tDirectory, arEntries, tCancelled);
    try
    {
        if (tCancelled && tCancelled())
        {
            return;
        }
    }
    catch (...)
    {
        return;
    }
    PublishDirectory(std::move(tPrepared));
}

std::vector<std::string> CachedPathCompletion::Suggest(const HistoryContext &tIdentity,
                                                       std::string_view sPrefix,
                                                       std::size_t nLimit) const noexcept
{
    try
    {
        if (!nLimit || !ValidIdentity(tIdentity) || sPrefix.empty() ||
            sPrefix.size() > CommandHistoryService::kMaximumCommandBytes || !ValidText(sPrefix) ||
            sPrefix.find_first_of("\\\"'`$;&|<>(){}[]*?!#\t\r\n") != sPrefix.npos)
        {
            return {};
        }
        const auto tTokenBegin = sPrefix.rfind(' ');
        const auto tBegin = tTokenBegin == sPrefix.npos ? 0 : tTokenBegin + 1;
        const auto tToken = sPrefix.substr(tBegin);
        if (!tToken.starts_with('/') && !tToken.starts_with("~/"))
        {
            return {};
        }
        const auto tSlash = tToken.rfind('/');
        const auto tDirectoryPrefix = tToken.substr(0, tSlash + 1);
        const auto tNamePrefix = tToken.substr(tSlash + 1);
        const auto tFirstSpace = sPrefix.find(' ');
        const auto tCommandName = sPrefix.substr(0, tFirstSpace);
        const bool bDirectoriesOnly = tCommandName == "cd" || tCommandName == "pushd" || tCommandName == "rmdir";
        std::shared_ptr<const Impl::TSnapshot> pSnapshot;
        {
            const auto tKey = IdentityKey(tIdentity);
            const auto tNow = m_pImpl->m_tClock();
            std::scoped_lock tLock(m_pImpl->mutex);
            m_pImpl->Prune(tNow);
            const auto tSession = m_pImpl->m_arSessions.find(tKey);
            if (tSession == m_pImpl->m_arSessions.end())
            {
                return {};
            }
            std::string sLookup(tDirectoryPrefix);
            if (sLookup.starts_with("~/"))
            {
                sLookup.replace(0, 1, tSession->second.m_tHome == "/" ? "" : tSession->second.m_tHome);
            }
            auto tDirectory = DirectoryPath(sLookup);
            if (!tDirectory)
            {
                return {};
            }
            const auto tFound = tSession->second.m_arDirectories.find(*tDirectory);
            if (tFound == tSession->second.m_arDirectories.end())
            {
                return {};
            }
            pSnapshot = tFound->second;
        }
        std::vector<std::string> arResult;
        TSuggestionsWiper tWipeResults{arResult};
        nLimit = (std::min)(nLimit, kMaximumSuggestionCandidates);
        arResult.reserve(nLimit);
        for (const auto tRange : pSnapshot->PrefixRanges(tNamePrefix, true, !bDirectoriesOnly))
        {
            for (const auto &tName : tRange)
            {
                if ((bDirectoriesOnly && !tName.m_bDirectory) ||
                    (tName.text.starts_with('.') && !tNamePrefix.starts_with('.')))
                {
                    continue;
                }
                auto tEscapedName = EscapeName(tName.text);
                TTextWiper tWipeName{tEscapedName};
                const auto tCommandSize =
                    tBegin + tDirectoryPrefix.size() + tEscapedName.size() + (tName.m_bDirectory ? 1 : 0);
                if (tCommandSize > CommandHistoryService::kMaximumCommandBytes)
                {
                    continue;
                }
                std::string sCommand;
                TTextWiper tWipeCommand{sCommand};
                sCommand.reserve(tCommandSize);
                sCommand.append(sPrefix.substr(0, tBegin));
                sCommand += tDirectoryPrefix;
                sCommand += tEscapedName;
                if (tName.m_bDirectory)
                {
                    sCommand += '/';
                }
                if (sCommand.size() > sPrefix.size() && sCommand.starts_with(sPrefix) &&
                    sCommand.size() <= CommandHistoryService::kMaximumCommandBytes)
                {
                    arResult.push_back(sCommand);
                }
                if (arResult.size() == nLimit)
                {
                    break;
                }
            }
            if (arResult.size() == nLimit)
            {
                break;
            }
        }
        tWipeResults.m_bReleased = true;
        return arResult;
    }
    catch (...)
    {
        return {};
    }
}

std::vector<std::string> CachedPathCompletion::Suggest(const HistoryContext &tIdentity,
                                                       std::string_view sPrefix,
                                                       std::string_view sAbsoluteCwd,
                                                       std::size_t nLimit) const noexcept
{
    try
    {
        if (!nLimit || !ValidIdentity(tIdentity) || sPrefix.empty() || sPrefix.front() == ' ' ||
            sPrefix.size() > CommandHistoryService::kMaximumCommandBytes || !ValidText(sPrefix))
        {
            return {};
        }
        const auto tWords = LiteralWords(sPrefix);
        if (!tWords)
        {
            return {};
        }
        const auto &tWord = tWords->back();
        const auto &tToken = tWord.text;
        const bool bProgram = tWords->size() == 1;
        const bool bDirectoriesOnly =
            tWords->front().text == "cd" || tWords->front().text == "pushd" || tWords->front().text == "rmdir";
        const bool bHomePath = tToken.starts_with("~/") && tWord.m_bExpandHome;
        const bool bAbsolute = tToken.starts_with('/');
        if (bProgram && !bAbsolute && !bHomePath && !tToken.starts_with("./") && !tToken.starts_with("../"))
        {
            return {};
        }
        if (tToken.starts_with('~') && !bHomePath)
        {
            return {};
        }
        const auto tSlash = tToken.rfind('/');
        const auto tDirectoryPrefix =
            tSlash == tToken.npos ? std::string_view{} : std::string_view(tToken).substr(0, tSlash + 1);
        const auto tNamePrefix = std::string_view(tToken).substr(tSlash == tToken.npos ? 0 : tSlash + 1);
        std::shared_ptr<const Impl::TSnapshot> pSnapshot;
        {
            const auto tKey = IdentityKey(tIdentity);
            const auto tNow = m_pImpl->m_tClock();
            std::scoped_lock tLock(m_pImpl->mutex);
            m_pImpl->Prune(tNow);
            const auto tSession = m_pImpl->m_arSessions.find(tKey);
            if (tSession == m_pImpl->m_arSessions.end())
            {
                return {};
            }
            std::optional<std::string> sDirectory;
            if (bAbsolute)
            {
                sDirectory = DirectoryPath(tDirectoryPrefix);
            }
            else if (bHomePath)
            {
                sDirectory = LookupDirectory(tSession->second.m_tHome, tDirectoryPrefix.substr(2));
            }
            else
            {
                sDirectory = LookupDirectory(sAbsoluteCwd, tDirectoryPrefix);
            }
            if (!sDirectory)
            {
                return {};
            }
            const auto tFound = tSession->second.m_arDirectories.find(*sDirectory);
            if (tFound == tSession->second.m_arDirectories.end())
            {
                return {};
            }
            pSnapshot = tFound->second;
        }
        std::vector<std::string> arResult;
        TSuggestionsWiper tWipeResults{arResult};
        nLimit = (std::min)(nLimit, kMaximumSuggestionCandidates);
        arResult.reserve(nLimit);
        for (const auto tRange : pSnapshot->PrefixRanges(tNamePrefix, !bProgram, !bDirectoriesOnly))
        {
            for (const auto &tName : tRange)
            {
                if ((bDirectoriesOnly && !tName.m_bDirectory) || (bProgram && tName.m_bDirectory) ||
                    (!bProgram &&
                     (tToken.starts_with('-') || (tDirectoryPrefix.empty() && tName.text.starts_with('-')))) ||
                    !tName.text.starts_with(tNamePrefix) ||
                    (tName.text.starts_with('.') && !tNamePrefix.starts_with('.')))
                {
                    continue;
                }
                std::string sSuffix = tName.text.substr(tNamePrefix.size());
                TTextWiper tWipeSuffix{sSuffix};
                if (tName.m_bDirectory)
                {
                    sSuffix += '/';
                }
                auto tEscapedSuffix = EscapeLiteralSuffix(sSuffix, tWord.m_chOpenQuote);
                TTextWiper tWipeEscaped{tEscapedSuffix};
                if (sPrefix.size() + tEscapedSuffix.size() > CommandHistoryService::kMaximumCommandBytes)
                {
                    continue;
                }
                std::string sCommand;
                TTextWiper tWipeCommand{sCommand};
                sCommand.reserve(sPrefix.size() + tEscapedSuffix.size());
                sCommand.append(sPrefix);
                sCommand += tEscapedSuffix;
                if (sCommand.size() > sPrefix.size() && sCommand.size() <= CommandHistoryService::kMaximumCommandBytes)
                {
                    arResult.push_back(sCommand);
                }
                if (arResult.size() == nLimit)
                {
                    break;
                }
            }
            if (arResult.size() == nLimit)
            {
                break;
            }
        }
        tWipeResults.m_bReleased = true;
        return arResult;
    }
    catch (...)
    {
        return {};
    }
}

CachedPathCompletionStats CachedPathCompletion::stats() const noexcept
{
    try
    {
        const auto tNow = m_pImpl->m_tClock();
        std::scoped_lock tLock(m_pImpl->mutex);
        m_pImpl->Prune(tNow);
        return m_pImpl->Stats();
    }
    catch (...)
    {
        return {};
    }
}

std::uint64_t CachedPathCompletion::revision() const noexcept
{
    try
    {
        const auto tNow = m_pImpl->m_tClock();
        std::scoped_lock tLock(m_pImpl->mutex);
        m_pImpl->Prune(tNow);
        return m_pImpl->m_nRevision;
    }
    catch (...)
    {
        return 0;
    }
}

} // namespace SLink::terminal
