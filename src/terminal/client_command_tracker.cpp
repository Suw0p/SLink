#include "terminal/client_command_tracker.hpp"

#include <algorithm>
#include <deque>
#include <utility>

namespace SLink::terminal
{
namespace
{

template <class Character> void Wipe(std::basic_string<Character> &sValue) noexcept
{
    volatile Character *pData = sValue.empty() ? nullptr : sValue.data();
    for (std::size_t nI = 0; nI < sValue.size(); ++nI)
    {
        pData[nI] = 0;
    }
    sValue.clear();
}

struct TU32WipeGuard
{
    std::u32string &m_tText;
    ~TU32WipeGuard()
    {
        Wipe(m_tText);
    }
};

std::size_t CharacterWidth(char32_t chCh) noexcept
{
    if (chCh >= 0x20 && chCh <= 0x7e)
    {
        return 1;
    }
    if ((chCh >= 0x2e80 && chCh <= 0x303e) || (chCh >= 0x3040 && chCh <= 0x30ff) ||
        (chCh >= 0x3400 && chCh <= 0x4dbf) || (chCh >= 0x4e00 && chCh <= 0x9fff) ||
        (chCh >= 0xac00 && chCh <= 0xd7a3) || (chCh >= 0xf900 && chCh <= 0xfaff) ||
        (chCh >= 0xff01 && chCh <= 0xff60) || (chCh >= 0xffe0 && chCh <= 0xffe6) ||
        (chCh >= 0x20000 && chCh <= 0x3fffd))
    {
        return 2;
    }
    return 0; // Combining marks, controls, emoji and ambiguous widths pause.
}

std::size_t Columns(std::u32string_view tText) noexcept
{
    std::size_t nColumns = 0;
    for (auto tCh : tText)
    {
        nColumns += CharacterWidth(tCh);
    }
    return nColumns;
}

std::optional<std::u32string> DecodeInput(std::wstring_view sText)
{
    std::u32string tResult;
    tResult.reserve(sText.size()); // The caller has already enforced the 8KiB upper bound.
    for (std::size_t nI = 0; nI < sText.size(); ++nI)
    {
        auto tCh = static_cast<char32_t>(sText[nI]);
        if (tCh >= 0xd800 && tCh <= 0xdbff)
        {
            if (++nI == sText.size())
            {
                Wipe(tResult);
                return {};
            }
            const auto tLow = static_cast<char32_t>(sText[nI]);
            if (tLow < 0xdc00 || tLow > 0xdfff)
            {
                Wipe(tResult);
                return {};
            }
            tCh = 0x10000 + ((tCh - 0xd800) << 10) + tLow - 0xdc00;
        }
        else if (tCh >= 0xdc00 && tCh <= 0xdfff)
        {
            Wipe(tResult);
            return {};
        }
        if (!CharacterWidth(tCh))
        {
            Wipe(tResult);
            return {};
        }
        tResult.push_back(tCh);
    }
    return tResult;
}

std::wstring ToWide(std::u32string_view tText)
{
    std::wstring sResult;
    auto tUnits = tText.size();
    if constexpr (sizeof(wchar_t) == 2)
    {
        for (auto tCh : tText)
        {
            if (tCh > 0xffff)
            {
                ++tUnits;
            }
        }
    }
    sResult.reserve(tUnits);
    for (auto tCh : tText)
    {
        if constexpr (sizeof(wchar_t) == 2)
        {
            if (tCh > 0xffff)
            {
                tCh -= 0x10000;
                sResult.push_back(static_cast<wchar_t>(0xd800 + (tCh >> 10)));
                sResult.push_back(static_cast<wchar_t>(0xdc00 + (tCh & 0x3ff)));
                continue;
            }
        }
        sResult.push_back(static_cast<wchar_t>(tCh));
    }
    return sResult;
}

std::size_t Utf8Bytes(std::u32string_view tText) noexcept;

std::string ToUtf8(std::u32string_view tText)
{
    std::string sResult;
    sResult.reserve(Utf8Bytes(tText)); // Avoid plaintext growth buffers; preserve the SSO case.
    for (auto tCh : tText)
    {
        if (tCh <= 0x7f)
        {
            sResult.push_back(static_cast<char>(tCh));
        }
        else if (tCh <= 0x7ff)
        {
            sResult.push_back(static_cast<char>(0xc0 | (tCh >> 6)));
            sResult.push_back(static_cast<char>(0x80 | (tCh & 0x3f)));
        }
        else if (tCh <= 0xffff)
        {
            sResult.push_back(static_cast<char>(0xe0 | (tCh >> 12)));
            sResult.push_back(static_cast<char>(0x80 | ((tCh >> 6) & 0x3f)));
            sResult.push_back(static_cast<char>(0x80 | (tCh & 0x3f)));
        }
        else
        {
            sResult.push_back(static_cast<char>(0xf0 | (tCh >> 18)));
            sResult.push_back(static_cast<char>(0x80 | ((tCh >> 12) & 0x3f)));
            sResult.push_back(static_cast<char>(0x80 | ((tCh >> 6) & 0x3f)));
            sResult.push_back(static_cast<char>(0x80 | (tCh & 0x3f)));
        }
    }
    return sResult;
}

std::size_t Utf8Bytes(std::u32string_view tText) noexcept
{
    std::size_t nBytes = 0;
    for (auto tCh : tText)
    {
        // 按编码范围累计长度；显式分支与实际 UTF-8 编码路径保持相同边界。
        if (tCh <= 0x7f)
        {
            ++nBytes;
            continue;
        }
        if (tCh <= 0x7ff)
        {
            nBytes += 2;
            continue;
        }
        if (tCh <= 0xffff)
        {
            nBytes += 3;
            continue;
        }
        nBytes += 4;
    }
    return nBytes;
}

bool Blank(const TerminalCell &tCell) noexcept
{
    return tCell.width == 1 && (tCell.codepoint == U' ' || tCell.codepoint == 0);
}

bool Matches(const TerminalLine &tLine, std::u32string_view tText) noexcept
{
    if (tLine.wrapped || tLine.continuation)
    {
        return false;
    }
    std::size_t nColumn = 0;
    for (auto tCh : tText)
    {
        const auto tWidth = CharacterWidth(tCh);
        if (!tWidth || nColumn + tWidth > tLine.cells.size() || tLine.cells[nColumn].codepoint != tCh ||
            tLine.cells[nColumn].width != tWidth)
        {
            return false;
        }
        if (tWidth == 2 && tLine.cells[nColumn + 1].width != 0)
        {
            return false;
        }
        nColumn += tWidth;
    }
    return std::all_of(tLine.cells.begin() + nColumn, tLine.cells.end(), Blank);
}

std::uint64_t LineFingerprint(const TerminalLine &tLine) noexcept
{
    std::uint64_t nValue = 1469598103934665603ULL;
    for (const auto &tCell : tLine.cells)
    {
        nValue = (nValue ^ static_cast<std::uint64_t>(tCell.codepoint)) * 1099511628211ULL;
        nValue = (nValue ^ tCell.width) * 1099511628211ULL;
    }
    return nValue;
}

std::optional<std::u32string> ReadLine(const TerminalLine &tLine)
{
    if (tLine.wrapped || tLine.continuation)
    {
        return {};
    }
    std::u32string tText;
    tText.reserve(tLine.cells.size());
    for (std::size_t nColumn = 0; nColumn < tLine.cells.size();)
    {
        const auto &tCell = tLine.cells[nColumn];
        const auto tCh = tCell.codepoint == 0 && tCell.width == 1 ? U' ' : tCell.codepoint;
        const auto tWidth = CharacterWidth(tCh);
        if (!tWidth || tCell.width != tWidth || nColumn + tWidth > tLine.cells.size() ||
            (tWidth == 2 && tLine.cells[nColumn + 1].width != 0))
        {
            Wipe(tText);
            return {};
        }
        tText.push_back(tCh);
        nColumn += tWidth;
    }
    return tText;
}

bool Identity(std::u32string_view tValue) noexcept
{
    const auto tAt = tValue.find(U'@');
    if (tAt == 0 || tAt == tValue.npos || tAt + 1 == tValue.size() || tValue.find(U'@', tAt + 1) != tValue.npos)
    {
        return false;
    }
    for (std::size_t nI = 0; nI < tValue.size(); ++nI)
    {
        const auto tCh = tValue[nI];
        if (nI != tAt && !((tCh >= U'a' && tCh <= U'z') || (tCh >= U'A' && tCh <= U'Z') ||
                           (tCh >= U'0' && tCh <= U'9') || tCh == U'_' || tCh == U'-' || tCh == U'.'))
        {
            return false;
        }
    }
    return true;
}

bool ValidReportHost(std::string_view sHost) noexcept
{
    return !sHost.empty() && sHost.size() <= 253 &&
           std::all_of(sHost.begin(),
                       sHost.end(),
                       [](unsigned char nCh)
                       {
                           return (nCh >= 'a' && nCh <= 'z') || (nCh >= 'A' && nCh <= 'Z') ||
                                  (nCh >= '0' && nCh <= '9') || nCh == '.' || nCh == '-' || nCh == '_';
                       });
}

bool MatchesReportHost(std::u32string_view tIdentity, std::string_view sHost) noexcept
{
    const auto tAt = tIdentity.find(U'@');
    if (tAt == tIdentity.npos)
    {
        return false;
    }
    auto tExpected = tIdentity.substr(tAt + 1);
    if (tExpected.ends_with(U'.'))
    {
        tExpected.remove_suffix(1);
    }
    if (sHost.ends_with('.'))
    {
        sHost.remove_suffix(1);
    }
    if (tExpected.empty())
    {
        return false;
    }
    if (sHost.size() != tExpected.size())
    {
        // 常见 PS1 的 \h 只显示短名，OSC7 的 HOSTNAME 却是 FQDN。仅允许短名对应
        // 完整首label；这仍是输出启发式，不做DNS，也不改写认证身份。
        if (tExpected.find(U'.') != tExpected.npos || sHost.size() <= tExpected.size() + 1 ||
            sHost[tExpected.size()] != '.')
        {
            return false;
        }
        const auto tSuffix = sHost.substr(tExpected.size() + 1);
        if (tSuffix.empty() || tSuffix.back() == '.')
        {
            return false;
        }
        for (std::size_t nBegin = 0; nBegin < tSuffix.size();)
        {
            const auto tDot = tSuffix.find('.', nBegin);
            const auto tLabel = tSuffix.substr(nBegin, tDot == tSuffix.npos ? tSuffix.npos : tDot - nBegin);
            if (tLabel.empty() || tLabel.front() == '-' || tLabel.back() == '-' ||
                !std::all_of(tLabel.begin(),
                             tLabel.end(),
                             [](unsigned char nCh)
                             {
                                 return (nCh >= 'a' && nCh <= 'z') || (nCh >= 'A' && nCh <= 'Z') ||
                                        (nCh >= '0' && nCh <= '9') || nCh == '-';
                             }))
            {
                return false;
            }
            if (tDot == tSuffix.npos)
            {
                break;
            }
            nBegin = tDot + 1;
        }
    }
    for (std::size_t nI = 0; nI < tExpected.size(); ++nI)
    {
        auto tLeft = tExpected[nI];
        auto tRight = static_cast<unsigned char>(sHost[nI]);
        if (tLeft >= U'A' && tLeft <= U'Z')
        {
            tLeft += U'a' - U'A';
        }
        if (tRight >= 'A' && tRight <= 'Z')
        {
            tRight += 'a' - 'A';
        }
        if (tLeft != tRight)
        {
            return false;
        }
    }
    return true;
}

struct TPrompt
{
    std::u32string m_tIdentity;
    std::u32string m_tText;
    std::u32string m_tDirectory;
};

std::optional<TPrompt> ParsePrompt(const TerminalLine &tLine)
{
    auto tDecoded = ReadLine(tLine);
    if (!tDecoded || tDecoded->empty())
    {
        return {};
    }
    TU32WipeGuard tWipe{*tDecoded};
    const std::u32string_view tText = *tDecoded;
    std::size_t nIdentityBegin = 0;
    std::size_t nIdentityEnd{};
    std::size_t nPathBegin{};
    std::size_t nEnd = tText.npos;
    if (tText.front() == U'[')
    {
        nIdentityBegin = 1;
        nIdentityEnd = tText.find(U' ', nIdentityBegin);
        if (nIdentityEnd == tText.npos)
        {
            return {};
        }
        nPathBegin = nIdentityEnd + 1;
        const auto tClose = tText.find(U']', nPathBegin);
        if (tClose == tText.npos || tClose == nPathBegin || tClose + 2 >= tText.size() ||
            (tText[tClose + 1] != U'$' && tText[tClose + 1] != U'#') || tText[tClose + 2] != U' ')
        {
            return {};
        }
        nEnd = tClose + 3;
    }
    else
    {
        nIdentityEnd = tText.find_first_of(U": ");
        if (nIdentityEnd == tText.npos)
        {
            return {};
        }
        nPathBegin = nIdentityEnd + 1;
        const bool bColon = tText[nIdentityEnd] == U':';
        for (std::size_t nI = nPathBegin + 1; nI + 1 < tText.size(); ++nI)
        {
            if ((bColon ? tText[nI] == U'$' || tText[nI] == U'#' : tText[nI] == U'%') && tText[nI + 1] == U' ')
            {
                nEnd = nI + 2;
                break;
            }
        }
    }
    if (nEnd == tText.npos || !Identity(tText.substr(nIdentityBegin, nIdentityEnd - nIdentityBegin)))
    {
        return {};
    }
    // Nested delimiters and prompt-shaped prefixes are intentionally unsupported.
    for (std::size_t nI = nPathBegin; nI < nEnd - (tText.front() == U'[' ? 3 : 2); ++nI)
    {
        if (tText[nI] == U'[' || tText[nI] == U']' || tText[nI] == U'@' || tText[nI] == U'\t')
        {
            return {};
        }
    }
    const auto tPathEnd = nEnd - (tText.front() == U'[' ? 3 : 2);
    return TPrompt{std::u32string(tText.substr(nIdentityBegin, nIdentityEnd - nIdentityBegin)),
                   std::u32string(tText.substr(0, nEnd)),
                   std::u32string(tText.substr(nPathBegin, tPathEnd - nPathBegin))};
}

bool IsSensitivePrompt(const TerminalLine &tLine)
{
    // Called only when the row is NOT an ordinary recognized command prompt.
    // Inspect visible codepoints even when their display width is unsupported
    // for completion (for example a key filename in a passphrase prompt).
    std::u32string tText;
    TU32WipeGuard tWipe{tText};
    tText.reserve(tLine.cells.size());
    for (const auto &tCell : tLine.cells)
    {
        if (tCell.width == 0)
        {
            continue;
        }
        auto tCh = tCell.codepoint == 0 ? U' ' : tCell.codepoint;
        if (tCh >= U'A' && tCh <= U'Z')
        {
            tCh += U'a' - U'A';
        }
        tText.push_back(tCh);
    }
    std::u32string_view tTrimmed = tText;
    while (!tTrimmed.empty() && (tTrimmed.back() == U' ' || tTrimmed.back() == U'\u3000'))
    {
        tTrimmed.remove_suffix(1);
    }
    if (tTrimmed.empty() || (tTrimmed.back() != U':' && tTrimmed.back() != U'：'))
    {
        return false;
    }
    for (const auto tKeyword :
         {U"password", U"passphrase", U"verification code", U"one-time", U"otp", U"密码", U"口令", U"验证码"})
    {
        if (tTrimmed.find(tKeyword) != tTrimmed.npos)
        {
            return true;
        }
    }
    const auto tWord = [](char32_t chCh)
    {
        return (chCh >= U'a' && chCh <= U'z') || (chCh >= U'0' && chCh <= U'9') || chCh == U'_';
    };
    for (auto tAt = tTrimmed.find(U"pin"); tAt != tTrimmed.npos; tAt = tTrimmed.find(U"pin", tAt + 1))
    {
        if ((tAt == 0 || !tWord(tTrimmed[tAt - 1])) && (tAt + 3 == tTrimmed.size() || !tWord(tTrimmed[tAt + 3])))
        {
            return true;
        }
    }
    return false;
}

} // namespace

struct ClientCommandTracker::Impl
{
    enum class State
    {
        Unknown,
        Editing,
        Submitted,
        Suspended
    };
    State m_tState{State::Unknown};
    ClientCompletionReason m_tSuspendedReason{ClientCompletionReason::UnknownPrompt};
    std::uint64_t m_nRevision{};
    std::u32string m_tIdentity;
    std::u32string m_tPrompt;
    std::u32string m_tText;
    std::size_t m_nRow{};
    std::size_t m_nCursor{}; // Unicode scalar index, never a UTF-16 code-unit offset.
    bool m_bConfirmed{};
    bool m_bIdentityChanged{};
    bool m_bWaitForBlankTransition{};
    bool m_bBoundarySeen{};
    bool m_bSubmittedEcho{};
    std::uint64_t m_nPrecedingLine{};
    std::deque<SubmittedClientCommand> m_arRecords;
    WorkingDirectoryTracker m_tDirectory;
    WorkingDirectorySnapshot m_tSubmittedDirectory;
    std::string m_sPendingReportHost, m_tPendingReportDirectory;

    ~Impl()
    {
        Clear();
    }

    void SetConfirmed(bool bValue) noexcept
    {
        if (m_bConfirmed != bValue)
        {
            m_bConfirmed = bValue;
            ++m_nRevision;
        }
    }

    void Clear() noexcept
    {
        Wipe(m_tIdentity);
        Wipe(m_tPrompt);
        Wipe(m_tText);
        ClearRecords();
        m_tDirectory.Reset();
        Wipe(m_tSubmittedDirectory.path);
        Wipe(m_sPendingReportHost);
        Wipe(m_tPendingReportDirectory);
    }

    void ClearRecords() noexcept
    {
        for (auto &tRecord : m_arRecords)
        {
            Wipe(tRecord.command);
        }
        m_arRecords.clear();
    }

    void Suspend(ClientCompletionReason tReason = ClientCompletionReason::Suspended) noexcept
    {
        if (m_tState != State::Suspended)
        {
            m_bWaitForBlankTransition = !m_tPrompt.empty();
            m_bBoundarySeen = false;
        }
        m_tState = State::Suspended;
        m_tSuspendedReason = tReason;
        SetConfirmed(false);
        Wipe(m_tText);
        ClearRecords();
        m_nCursor = 0;
        m_bSubmittedEcho = false;
        Wipe(m_tSubmittedDirectory.path);
        if (tReason == ClientCompletionReason::IdentityChanged ||
            tReason == ClientCompletionReason::UnsupportedEditing || tReason == ClientCompletionReason::ResourceFailure)
        {
            m_tDirectory.Invalidate();
            Wipe(m_sPendingReportHost);
            Wipe(m_tPendingReportDirectory);
        }
        ++m_nRevision;
    }

    void EraseText(std::size_t nFirst, std::size_t nCount) noexcept
    {
        if (!nCount)
        {
            return;
        }
        const auto tPreviousSize = m_tText.size();
        std::move(m_tText.begin() + nFirst + nCount, m_tText.end(), m_tText.begin() + nFirst);
        // 缩短 string 不会擦除尾部容量，先覆盖已删除/移动后遗留的命令片段。
        volatile char32_t *pTail = m_tText.data() + tPreviousSize - nCount;
        for (std::size_t nI = 0; nI < nCount; ++nI)
        {
            pTail[nI] = 0;
        }
        m_tText.resize(tPreviousSize - nCount);
    }

    void Begin(TPrompt tCandidate,
               std::size_t nNewRow,
               std::span<const TerminalLine> arScreen,
               std::optional<std::string_view> sSubmittedCommand = {})
    {
        if (m_tIdentity.empty())
        {
            m_tIdentity = std::move(tCandidate.m_tIdentity);
        }
        if (!m_tPendingReportDirectory.empty())
        {
            if (m_sPendingReportHost.empty() || MatchesReportHost(m_tIdentity, m_sPendingReportHost))
            {
                (void)m_tDirectory.ObserveReportedDirectory(m_tPendingReportDirectory);
            }
            Wipe(m_sPendingReportHost);
            Wipe(m_tPendingReportDirectory);
        }
        auto tPath = ToUtf8(tCandidate.m_tDirectory);
        m_tDirectory.ObservePrompt(tPath, sSubmittedCommand);
        Wipe(tPath);
        Wipe(tCandidate.m_tDirectory);
        Wipe(m_tPrompt);
        m_tPrompt = std::move(tCandidate.m_tText);
        Wipe(m_tText);
        m_nRow = nNewRow;
        m_nPrecedingLine = m_nRow ? LineFingerprint(arScreen[m_nRow - 1]) : 0;
        m_nCursor = 0;
        m_tState = State::Editing;
        m_bConfirmed = true;
        m_bWaitForBlankTransition = false;
        m_bBoundarySeen = false;
        m_bSubmittedEcho = false;
        ++m_nRevision;
    }

    std::u32string FullText() const
    {
        std::u32string tFull;
        tFull.reserve(m_tPrompt.size() + m_tText.size());
        tFull += m_tPrompt;
        tFull += m_tText;
        return tFull;
    }
};

ClientCommandTracker::ClientCommandTracker() : m_pImpl(std::make_unique<Impl>())
{
}
ClientCommandTracker::~ClientCommandTracker() = default;
ClientCommandTracker::ClientCommandTracker(ClientCommandTracker &&) noexcept = default;
ClientCommandTracker &ClientCommandTracker::operator=(ClientCommandTracker &&) noexcept = default;

void ClientCommandTracker::OnInput(ClientCommandInputKind tKind, std::wstring_view sInput)
{
    auto &tCurrent = *m_pImpl;
    if (tKind == ClientCommandInputKind::Unsupported)
    {
        tCurrent.Suspend(ClientCompletionReason::UnsupportedEditing);
        return;
    }
    ++tCurrent.m_nRevision;
    // This deliberately does not buffer keystrokes sent to running programs,
    // password/OTP prompts, continuation prompts, or an unknown shell state.
    if (tCurrent.m_tState != Impl::State::Editing || tCurrent.m_bIdentityChanged)
    {
        return;
    }
    if (tKind == ClientCommandInputKind::Submit)
    {
        try
        {
            tCurrent.m_tSubmittedDirectory = tCurrent.m_tDirectory.snapshot();
        }
        catch (...)
        {
            // 回车已经成功入队，目录快照分配失败不能让旧输入重新变得可补全。
            tCurrent.Suspend(ClientCompletionReason::ResourceFailure);
            throw;
        }
        tCurrent.m_tDirectory.NotifySubmission();
        tCurrent.m_bSubmittedEcho = tCurrent.m_bConfirmed;
        tCurrent.m_tState = Impl::State::Submitted;
        tCurrent.m_bBoundarySeen = false;
        tCurrent.SetConfirmed(false);
        return;
    }
    tCurrent.SetConfirmed(false);
    switch (tKind)
    {
    case ClientCommandInputKind::Text:
    {
        if (sInput.size() > kMaximumCommandBytes)
        {
            tCurrent.Suspend(ClientCompletionReason::InputTooLarge);
            return;
        }
        try
        {
            auto tDecoded = DecodeInput(sInput);
            if (!tDecoded)
            {
                tCurrent.Suspend(ClientCompletionReason::InvalidText);
                return;
            }
            TU32WipeGuard tWipe{*tDecoded};
            if (Utf8Bytes(*tDecoded) + Utf8Bytes(tCurrent.m_tText) > kMaximumCommandBytes)
            {
                tCurrent.Suspend(ClientCompletionReason::InputTooLarge);
                return;
            }
            const auto tRequired = tCurrent.m_tText.size() + tDecoded->size();
            if (tRequired > tCurrent.m_tText.capacity())
            {
                // std::string's implicit reallocation would free the old plaintext
                // prediction without wiping it. Build first, then erase and swap.
                std::u32string tReplacement;
                TU32WipeGuard tReplacementWipe{tReplacement};
                tReplacement.reserve(
                    (std::min)(kMaximumCommandBytes, (std::max)(tRequired, tCurrent.m_tText.capacity() * 2)));
                tReplacement.append(tCurrent.m_tText, 0, tCurrent.m_nCursor);
                tReplacement += *tDecoded;
                tReplacement.append(tCurrent.m_tText, tCurrent.m_nCursor, std::u32string::npos);
                Wipe(tCurrent.m_tText);
                tCurrent.m_tText.swap(tReplacement);
            }
            else
            {
                tCurrent.m_tText.insert(tCurrent.m_nCursor, *tDecoded);
            }
            tCurrent.m_nCursor += tDecoded->size();
        }
        catch (...)
        {
            // OnInput describes bytes already accepted by the transport FIFO.
            // A failed prediction must never re-confirm the old, shorter line.
            tCurrent.Suspend(ClientCompletionReason::ResourceFailure);
            throw;
        }
        break;
    }
    case ClientCommandInputKind::Backspace:
        if (tCurrent.m_nCursor)
        {
            tCurrent.EraseText(--tCurrent.m_nCursor, 1);
        }
        break;
    case ClientCommandInputKind::Delete:
        if (tCurrent.m_nCursor < tCurrent.m_tText.size())
        {
            tCurrent.EraseText(tCurrent.m_nCursor, 1);
        }
        break;
    case ClientCommandInputKind::Left:
        if (tCurrent.m_nCursor)
        {
            --tCurrent.m_nCursor;
        }
        break;
    case ClientCommandInputKind::Right:
        if (tCurrent.m_nCursor < tCurrent.m_tText.size())
        {
            ++tCurrent.m_nCursor;
        }
        break;
    case ClientCommandInputKind::Home:
        tCurrent.m_nCursor = 0;
        break;
    case ClientCommandInputKind::End:
        tCurrent.m_nCursor = tCurrent.m_tText.size();
        break;
    case ClientCommandInputKind::KillToStart:
        tCurrent.EraseText(0, tCurrent.m_nCursor);
        tCurrent.m_nCursor = 0;
        break;
    case ClientCommandInputKind::BackwardKillWord:
    {
        const auto tEnd = tCurrent.m_nCursor;
        // Readline 的 unix-word-rubout 按空白分词，不解析引号、斜杠或 Shell 参数。
        // 本观察器只预测普通空格分隔；不同 locale/keymap 的行为仍须通过实际回显核对。
        while (tCurrent.m_nCursor && tCurrent.m_tText[tCurrent.m_nCursor - 1] == U' ')
        {
            --tCurrent.m_nCursor;
        }
        while (tCurrent.m_nCursor && tCurrent.m_tText[tCurrent.m_nCursor - 1] != U' ')
        {
            --tCurrent.m_nCursor;
        }
        tCurrent.EraseText(tCurrent.m_nCursor, tEnd - tCurrent.m_nCursor);
        break;
    }
    default:
        tCurrent.Suspend(ClientCompletionReason::UnsupportedEditing);
        break;
    }
}

void ClientCommandTracker::Observe(std::span<const TerminalLine> arScreen,
                                   CursorPosition tCursor,
                                   bool bAlternateScreen,
                                   bool bMouseTracking)
try
{
    auto &tCurrent = *m_pImpl;
    if (bAlternateScreen || bMouseTracking || tCursor.row >= arScreen.size() ||
        tCursor.column >= arScreen[tCursor.row].cells.size())
    {
        tCurrent.Suspend(bAlternateScreen ? ClientCompletionReason::AlternateScreen
                         : bMouseTracking ? ClientCompletionReason::MouseTracking
                                          : ClientCompletionReason::OutputChanged);
        tCurrent.m_bBoundarySeen = true;
        return;
    }
    const auto &tLine = arScreen[tCursor.row];
    if (tLine.wrapped || tLine.continuation)
    {
        tCurrent.Suspend(ClientCompletionReason::WrappedLine);
        tCurrent.m_bBoundarySeen = true;
        return;
    }
    auto tPrompt = ParsePrompt(tLine);
    if (!tPrompt && IsSensitivePrompt(tLine))
    {
        tCurrent.Suspend(ClientCompletionReason::SensitivePrompt);
        tCurrent.m_bBoundarySeen = true;
        return;
    }
    if (tPrompt && !tCurrent.m_tIdentity.empty() && tPrompt->m_tIdentity != tCurrent.m_tIdentity)
    {
        tCurrent.Suspend(ClientCompletionReason::IdentityChanged);
        tCurrent.m_bIdentityChanged = true;
        return;
    }
    const bool bBlankPrompt =
        tPrompt && tCursor.visible && tCursor.column == Columns(tPrompt->m_tText) && Matches(tLine, tPrompt->m_tText);

    if (tCurrent.m_bIdentityChanged)
    {
        // 只在原用户/主机的空提示符重新出现时恢复；设置/编码变化不能接纳新身份。
        if (bBlankPrompt && tPrompt->m_tIdentity == tCurrent.m_tIdentity)
        {
            tCurrent.m_bIdentityChanged = false;
            tCurrent.Begin(std::move(*tPrompt), tCursor.row, arScreen);
        }
        return;
    }

    if (tCurrent.m_tState == Impl::State::Submitted)
    {
        if (auto tVisible = ReadLine(tLine))
        {
            const bool bContinuation = tVisible->starts_with(U"> ") || tVisible->starts_with(U"quote> ") ||
                                       tVisible->starts_with(U"dquote> ") || tVisible->starts_with(U"heredoc> ");
            Wipe(*tVisible);
            if (bContinuation)
            {
                tCurrent.Suspend(ClientCompletionReason::UnsupportedEditing);
                tCurrent.m_bBoundarySeen = true;
                return;
            }
        }
        auto tFull = tCurrent.FullText();
        // A bottom-row LF shifts the submitted physical line up by one. Do not
        // search arbitrary scrollback for an older identical command as evidence.
        if ((tCurrent.m_nRow < arScreen.size() && Matches(arScreen[tCurrent.m_nRow], tFull)) ||
            (tCurrent.m_nRow && tCurrent.m_nRow + 1 == arScreen.size() &&
             LineFingerprint(arScreen[tCurrent.m_nRow - 1]) != tCurrent.m_nPrecedingLine &&
             Matches(arScreen[tCurrent.m_nRow - 1], tFull)))
        {
            tCurrent.m_bSubmittedEcho = true;
        }
        Wipe(tFull);
        if (!bBlankPrompt || tCursor.row != tCurrent.m_nRow || tPrompt->m_tText != tCurrent.m_tPrompt ||
            (tCurrent.m_bSubmittedEcho && !tCurrent.m_tText.empty()))
        {
            tCurrent.m_bBoundarySeen = true;
        }
        if (bBlankPrompt && tCurrent.m_bBoundarySeen)
        {
            if (tCurrent.m_bSubmittedEcho && !tCurrent.m_tText.empty())
            {
                constexpr std::size_t nKMaximumPendingRecords = 8;
                if (tCurrent.m_arRecords.size() == nKMaximumPendingRecords)
                {
                    Wipe(tCurrent.m_arRecords.front().command);
                    tCurrent.m_arRecords.pop_front();
                }
                tCurrent.m_arRecords.push_back(
                    SubmittedClientCommand{ToUtf8(tCurrent.m_tText), tCurrent.m_tSubmittedDirectory});
                tCurrent.Begin(std::move(*tPrompt), tCursor.row, arScreen, tCurrent.m_arRecords.back().command);
            }
            else
            {
                if (!tCurrent.m_tText.empty())
                {
                    tCurrent.m_tDirectory.Invalidate();
                }
                tCurrent.Begin(std::move(*tPrompt), tCursor.row, arScreen);
            }
            Wipe(tCurrent.m_tSubmittedDirectory.path);
        }
        return;
    }
    if (tCurrent.m_tState == Impl::State::Unknown || tCurrent.m_tState == Impl::State::Suspended)
    {
        if (!bBlankPrompt)
        {
            tCurrent.m_bBoundarySeen = true;
            return;
        }
        // A fragmented CR/erase/redraw of the SAME input row is not a new shell
        // prompt. At the bottom, a real LF can keep the cursor row unchanged;
        // require its changed predecessor instead of accepting a mere repaint.
        if (tCurrent.m_bWaitForBlankTransition && tCurrent.m_nRow == tCursor.row &&
            tCurrent.m_tPrompt == tPrompt->m_tText &&
            (tCurrent.m_nRow == 0 || LineFingerprint(arScreen[tCurrent.m_nRow - 1]) == tCurrent.m_nPrecedingLine))
        {
            return;
        }
        tCurrent.Begin(std::move(*tPrompt), tCursor.row, arScreen);
        return;
    }
    if (tCursor.row != tCurrent.m_nRow)
    {
        tCurrent.Suspend(ClientCompletionReason::OutputChanged);
        tCurrent.m_bBoundarySeen = true;
        if (bBlankPrompt)
        {
            tCurrent.Begin(std::move(*tPrompt), tCursor.row, arScreen);
        }
        return;
    }
    auto tFull = tCurrent.FullText();
    tCurrent.m_nPrecedingLine = tCurrent.m_nRow ? LineFingerprint(arScreen[tCurrent.m_nRow - 1]) : 0;
    const auto tExpectedColumn =
        Columns(tCurrent.m_tPrompt) + Columns(std::u32string_view(tCurrent.m_tText).substr(0, tCurrent.m_nCursor));
    tCurrent.SetConfirmed(tCursor.visible && tCursor.column == tExpectedColumn && Matches(tLine, tFull));
    Wipe(tFull);
}
catch (...)
{
    // An unvalidated new screen must not leave an old prediction queryable.
    m_pImpl->Suspend(ClientCompletionReason::ResourceFailure);
    throw;
}

bool ClientCommandTracker::queryable() const noexcept
{
    const auto &tCurrent = *m_pImpl;
    return tCurrent.m_tState == Impl::State::Editing && tCurrent.m_bConfirmed && !tCurrent.m_bIdentityChanged &&
           !tCurrent.m_tText.empty() && tCurrent.m_nCursor == tCurrent.m_tText.size();
}

std::optional<std::wstring> ClientCommandTracker::QueryPrefix() const
{
    if (!queryable())
    {
        return {};
    }
    return ToWide(m_pImpl->m_tText);
}

std::uint64_t ClientCommandTracker::revision() const noexcept
{
    return m_pImpl->m_nRevision;
}

ClientCompletionReason ClientCommandTracker::reason() const noexcept
{
    const auto &tCurrent = *m_pImpl;
    if (tCurrent.m_bIdentityChanged)
    {
        return ClientCompletionReason::IdentityChanged;
    }
    switch (tCurrent.m_tState)
    {
    case Impl::State::Unknown:
        return ClientCompletionReason::UnknownPrompt;
    case Impl::State::Submitted:
        return ClientCompletionReason::Submitted;
    case Impl::State::Suspended:
        return tCurrent.m_tSuspendedReason;
    case Impl::State::Editing:
        if (!tCurrent.m_bConfirmed)
        {
            return ClientCompletionReason::WaitingForEcho;
        }
        if (tCurrent.m_tText.empty())
        {
            return ClientCompletionReason::EmptyLine;
        }
        if (tCurrent.m_nCursor != tCurrent.m_tText.size())
        {
            return ClientCompletionReason::CursorNotAtEnd;
        }
        return ClientCompletionReason::Ready;
    }
    return ClientCompletionReason::Suspended;
}

std::string_view ClientCompletionReasonName(ClientCompletionReason tReason) noexcept
{
    switch (tReason)
    {
    case ClientCompletionReason::Ready:
        return "ready";
    case ClientCompletionReason::EmptyLine:
        return "empty-line";
    case ClientCompletionReason::WaitingForEcho:
        return "waiting-for-echo";
    case ClientCompletionReason::CursorNotAtEnd:
        return "cursor-not-at-end";
    case ClientCompletionReason::UnknownPrompt:
        return "unknown-prompt";
    case ClientCompletionReason::AlternateScreen:
        return "alternate-screen";
    case ClientCompletionReason::MouseTracking:
        return "mouse-tracking";
    case ClientCompletionReason::WrappedLine:
        return "wrapped-line";
    case ClientCompletionReason::SensitivePrompt:
        return "sensitive-prompt";
    case ClientCompletionReason::UnsupportedEditing:
        return "unsupported-editing";
    case ClientCompletionReason::IdentityChanged:
        return "identity-changed";
    case ClientCompletionReason::InputTooLarge:
        return "input-too-large";
    case ClientCompletionReason::InvalidText:
        return "invalid-text";
    case ClientCompletionReason::Submitted:
        return "submitted";
    case ClientCompletionReason::OutputChanged:
        return "output-changed";
    case ClientCompletionReason::ResourceFailure:
        return "resource-failure";
    case ClientCompletionReason::Suspended:
        return "suspended";
    case ClientCompletionReason::InputRejected:
        return "input-rejected";
    case ClientCompletionReason::InternalOutput:
        return "internal-output";
    case ClientCompletionReason::IncompleteOutput:
        return "incomplete-output";
    }
    return "unknown";
}

std::optional<std::string> ClientCommandTracker::TakeSubmittedLine()
{
    auto tSubmitted = TakeSubmittedCommand();
    if (!tSubmitted)
    {
        return {};
    }
    return tSubmitted->command;
}

std::optional<SubmittedClientCommand> ClientCommandTracker::TakeSubmittedCommand()
{
    if (m_pImpl->m_arRecords.empty())
    {
        return {};
    }
    // Moving an SSO string leaves plaintext in its zero-length deque slot.
    // Copy first (with the strong exception guarantee), then wipe the source.
    auto tResult = m_pImpl->m_arRecords.front();
    Wipe(m_pImpl->m_arRecords.front().command);
    Wipe(m_pImpl->m_arRecords.front().directory.path);
    m_pImpl->m_arRecords.pop_front();
    return tResult;
}

const WorkingDirectorySnapshot &ClientCommandTracker::working_directory() const noexcept
{
    return m_pImpl->m_tDirectory.snapshot();
}

void ClientCommandTracker::SetVerifiedHomeDirectory(std::string_view sHome)
{
    if (!m_pImpl->m_bIdentityChanged)
    {
        m_pImpl->m_tDirectory.SetVerifiedHomeDirectory(sHome);
    }
}

bool ClientCommandTracker::ObserveWorkingDirectoryReport(std::string_view host, std::string_view path)
{
    auto &tCurrent = *m_pImpl;
    if (tCurrent.m_bIdentityChanged || (!host.empty() && !ValidReportHost(host)) ||
        !IsValidReportedWorkingDirectory(path))
    {
        return false;
    }
    // 无hostname的OSC633/1337只能依附已确认身份；输出中途收到时等下一次空prompt，
    // 不能利用报告建立新身份、恢复sudo后的home资格或解除身份切换锁。
    if (host.empty())
    {
        if (tCurrent.m_tIdentity.empty())
        {
            return false;
        }
        if (tCurrent.m_tState == Impl::State::Editing && (!tCurrent.m_bConfirmed || !tCurrent.m_tText.empty()))
        {
            // 输入期的上报描述提交前的目录，不得在命令结束后重放，否则迟到的
            // “/work”会覆盖随后cd sub推演出的“/work/sub”。矛盾时只撤销旧目录，
            // 保留普通输入/回显跟踪；等待执行后的报告或新prompt重新建立目录。
            auto tNormalized = path;
            while (tNormalized.size() > 1 && tNormalized.back() == '/')
            {
                tNormalized.remove_suffix(1);
            }
            if (tCurrent.m_tDirectory.snapshot().path != tNormalized)
            {
                tCurrent.m_tDirectory.Invalidate();
            }
            Wipe(tCurrent.m_sPendingReportHost);
            Wipe(tCurrent.m_tPendingReportDirectory);
            ++tCurrent.m_nRevision;
            return true;
        }
        if (tCurrent.m_tState != Impl::State::Editing || !tCurrent.m_bConfirmed || !tCurrent.m_tText.empty())
        {
            std::string sNext(path);
            Wipe(tCurrent.m_sPendingReportHost);
            Wipe(tCurrent.m_tPendingReportDirectory);
            tCurrent.m_tPendingReportDirectory.swap(sNext);
            ++tCurrent.m_nRevision;
            return true;
        }
    }
    if (tCurrent.m_tIdentity.empty())
    {
        std::string new_host(host), new_directory(path);
        Wipe(tCurrent.m_sPendingReportHost);
        Wipe(tCurrent.m_tPendingReportDirectory);
        tCurrent.m_sPendingReportHost.swap(new_host);
        tCurrent.m_tPendingReportDirectory.swap(new_directory);
        ++tCurrent.m_nRevision;
        return true;
    }
    if ((!host.empty() && !MatchesReportHost(tCurrent.m_tIdentity, host)) ||
        !tCurrent.m_tDirectory.ObserveReportedDirectory(path))
    {
        return false;
    }
    // 新的即时报告已经生效，不能让更早暂存的报告在下一prompt反向覆盖它。
    Wipe(tCurrent.m_sPendingReportHost);
    Wipe(tCurrent.m_tPendingReportDirectory);
    ++tCurrent.m_nRevision;
    return true;
}

void ClientCommandTracker::InvalidateWorkingDirectory() noexcept
{
    m_pImpl->m_tDirectory.ClearDirectoryContext();
    Wipe(m_pImpl->m_tSubmittedDirectory.path);
    Wipe(m_pImpl->m_sPendingReportHost);
    Wipe(m_pImpl->m_tPendingReportDirectory);
}

void ClientCommandTracker::Suspend(ClientCompletionReason tReason) noexcept
{
    m_pImpl->Suspend(tReason);
}

void ClientCommandTracker::Reset() noexcept
{
    m_pImpl->Clear();
    m_pImpl->m_tState = Impl::State::Unknown;
    m_pImpl->m_tSuspendedReason = ClientCompletionReason::UnknownPrompt;
    m_pImpl->m_nCursor = 0;
    m_pImpl->m_nRow = 0;
    m_pImpl->m_bConfirmed = false;
    m_pImpl->m_bIdentityChanged = false;
    m_pImpl->m_bWaitForBlankTransition = false;
    m_pImpl->m_bBoundarySeen = false;
    m_pImpl->m_bSubmittedEcho = false;
    ++m_pImpl->m_nRevision;
}

} // namespace SLink::terminal
