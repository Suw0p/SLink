// 有界终端状态模型及备用 ANSI/CSI/OSC 解析器实现，包含备用屏幕、鼠标模式、
// Bracketed Paste、宽字符和双重回滚上限管理。
#include "terminal/terminal_buffer.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <utility>

namespace SLink::terminal
{

struct TerminalCells::Packed
{
    struct TStyleRun
    {
        std::uint32_t m_nEnd{};
        CellAttributes m_tAttributes;
    };
    std::vector<char32_t> m_arText;
    // 空数组表示全部为单列；否则每格两位，保留中文续格的width=0。
    std::vector<std::uint8_t> m_arWidths;
    // 空数组表示全部为默认属性；段的end是互斥结束下标。
    std::vector<TStyleRun> m_arStyles;

    std::size_t Bytes() const noexcept
    {
        return sizeof(Packed) + m_arText.capacity() * sizeof(char32_t) + m_arWidths.capacity() +
               m_arStyles.capacity() * sizeof(TStyleRun);
    }
};

TerminalCells::TerminalCells() = default;
TerminalCells::~TerminalCells() = default;
TerminalCells::TerminalCells(TerminalCells &&) noexcept = default;
TerminalCells &TerminalCells::operator=(TerminalCells &&) noexcept = default;
TerminalCells::TerminalCells(const TerminalCells &tOther)
    : m_arDense(tOther.m_arDense), m_pPacked(tOther.m_pPacked ? std::make_unique<Packed>(*tOther.m_pPacked) : nullptr)
{
}
TerminalCells &TerminalCells::operator=(const TerminalCells &tOther)
{
    if (this != &tOther)
    {
        TerminalCells tCopy(tOther);
        *this = std::move(tCopy);
    }
    return *this;
}

std::size_t TerminalCells::size() const noexcept
{
    return m_pPacked ? m_pPacked->m_arText.size() : m_arDense.size();
}
std::size_t TerminalCells::capacity() const noexcept
{
    return m_pPacked ? m_pPacked->m_arText.capacity() : m_arDense.capacity();
}
std::size_t TerminalCells::storage_bytes() const noexcept
{
    return m_pPacked ? m_pPacked->Bytes() : m_arDense.capacity() * sizeof(TerminalCell);
}
TerminalCell TerminalCells::operator[](const std::size_t nIndex) const noexcept
{
    if (!m_pPacked)
    {
        return m_arDense[nIndex];
    }
    TerminalCell tCell;
    tCell.codepoint = m_pPacked->m_arText[nIndex];
    if (!m_pPacked->m_arWidths.empty())
    {
        tCell.width = (m_pPacked->m_arWidths[nIndex / 4] >> ((nIndex % 4) * 2)) & 3;
    }
    if (!m_pPacked->m_arStyles.empty())
    {
        const auto tFound = std::upper_bound(m_pPacked->m_arStyles.begin(),
                                             m_pPacked->m_arStyles.end(),
                                             nIndex,
                                             [](std::size_t nColumn, const Packed::TStyleRun &tRun)
                                             {
                                                 return nColumn < tRun.m_nEnd;
                                             });
        tCell.attributes = tFound->m_tAttributes;
    }
    return tCell;
}
void TerminalCells::EnsureDense()
{
    if (!m_pPacked)
    {
        return;
    }
    std::vector<TerminalCell> arExpanded;
    arExpanded.reserve(size());
    const auto &tSelf = std::as_const(*this);
    for (std::size_t nIndex = 0; nIndex < size(); ++nIndex)
    {
        arExpanded.push_back(tSelf[nIndex]);
    }
    m_arDense.swap(arExpanded);
    m_pPacked.reset();
}
TerminalCell &TerminalCells::operator[](const std::size_t nIndex)
{
    EnsureDense();
    return m_arDense[nIndex];
}
void TerminalCells::reserve(const std::size_t nSize)
{
    EnsureDense();
    m_arDense.reserve(nSize);
}
void TerminalCells::resize(const std::size_t nSize)
{
    EnsureDense();
    m_arDense.resize(nSize);
}
void TerminalCells::push_back(TerminalCell tValue)
{
    EnsureDense();
    m_arDense.push_back(tValue);
}
void TerminalCells::pop_back()
{
    EnsureDense();
    m_arDense.pop_back();
}
void TerminalCells::clear() noexcept
{
    m_pPacked.reset();
    m_arDense.clear();
}
void TerminalCells::swap(std::vector<TerminalCell> &arOther)
{
    EnsureDense();
    m_arDense.swap(arOther);
}
std::vector<TerminalCell>::iterator TerminalCells::begin()
{
    EnsureDense();
    return m_arDense.begin();
}
std::vector<TerminalCell>::iterator TerminalCells::end()
{
    EnsureDense();
    return m_arDense.end();
}
bool operator==(const TerminalCells &tLeft, const TerminalCells &tRight) noexcept
{
    return tLeft.size() == tRight.size() && std::equal(tLeft.begin(), tLeft.end(), tRight.begin());
}

void TerminalCells::CompactForHistory() noexcept
{
    if (m_pPacked)
    {
        return;
    }
    if (m_arDense.empty())
    {
        std::vector<TerminalCell>{}.swap(m_arDense);
        return;
    }
    if (m_arDense.size() > UINT32_MAX)
    {
        return;
    }
    try
    {
        std::size_t nRuns = 1;
        bool widths = false, styled = false;
        for (std::size_t nIndex = 0; nIndex < m_arDense.size(); ++nIndex)
        {
            const auto &tCell = m_arDense[nIndex];
            if (tCell.width > 3)
            {
                return; // 对扩展/未知宽度不作有损编码。
            }
            widths |= tCell.width != 1;
            styled |= tCell.attributes != CellAttributes{};
            if (nIndex && tCell.attributes != m_arDense[nIndex - 1].attributes)
            {
                ++nRuns;
            }
        }
        const auto tExpected = sizeof(Packed) + m_arDense.size() * sizeof(char32_t) +
                               (widths ? (m_arDense.size() + 3) / 4 : 0) +
                               (styled ? nRuns * sizeof(Packed::TStyleRun) : 0);
        const auto tDenseBytes = m_arDense.size() * sizeof(TerminalCell);
        if (tExpected < tDenseBytes)
        {
            auto tPacked = std::make_unique<Packed>();
            tPacked->m_arText.reserve(m_arDense.size());
            if (widths)
            {
                tPacked->m_arWidths.resize((m_arDense.size() + 3) / 4);
            }
            if (styled)
            {
                tPacked->m_arStyles.reserve(nRuns);
            }
            for (std::size_t nIndex = 0; nIndex < m_arDense.size(); ++nIndex)
            {
                const auto &tCell = m_arDense[nIndex];
                tPacked->m_arText.push_back(tCell.codepoint);
                if (widths)
                {
                    tPacked->m_arWidths[nIndex / 4] |= tCell.width << ((nIndex % 4) * 2);
                }
                if (styled && (nIndex + 1 == m_arDense.size() || tCell.attributes != m_arDense[nIndex + 1].attributes))
                {
                    tPacked->m_arStyles.push_back({static_cast<std::uint32_t>(nIndex + 1), tCell.attributes});
                }
            }
            // 按实际capacity复查，不假设标准库一定精确分配reserve请求。
            if (tPacked->Bytes() < tDenseBytes)
            {
                m_pPacked = std::move(tPacked);
                std::vector<TerminalCell>{}.swap(m_arDense);
                return;
            }
        }
        if (m_arDense.size() < m_arDense.capacity())
        {
            std::vector<TerminalCell> arCompact(m_arDense.begin(), m_arDense.end());
            m_arDense.swap(arCompact);
        }
    }
    catch (...)
    {
        // 只失去本次压缩机会，不能因内存优化失败丢掉已有历史/让C回调异常退出。
    }
}

namespace
{

constexpr std::size_t nKMaximumControlSequenceBytes = 64 * 1024;

bool SafeCwdUtf8(std::string_view sText) noexcept
{
    for (std::size_t nI = 0; nI < sText.size();)
    {
        const auto first = static_cast<unsigned char>(sText[nI++]);
        std::uint32_t nScalar = first;
        std::size_t nTails = 0;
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
        const auto tCount = nTails;
        if (nTails > sText.size() - nI)
        {
            return false;
        }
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

bool ParseWorkingDirectoryReport(std::string_view sUrl, TerminalEvent &tEvent)
{
    // iTerm2 OSC 7 使用 file://hostname/path；仅接收声明，从不打开本地 URL。
    // UTF-8 百分号编码依据 RFC 8089 §4；拒绝 userinfo、port、query、fragment
    // 以及没有可与现有 prompt 身份核对的 hostname 的变体。
    constexpr std::string_view sScheme = "file://";
    if (sUrl.size() <= sScheme.size())
    {
        return false;
    }
    for (std::size_t nI = 0; nI < sScheme.size(); ++nI)
    {
        auto tCh = sUrl[nI];
        if (tCh >= 'A' && tCh <= 'Z')
        {
            tCh += 'a' - 'A';
        }
        if (tCh != sScheme[nI])
        {
            return false;
        }
    }
    sUrl.remove_prefix(sScheme.size());
    const auto tSlash = sUrl.find('/');
    if (!tSlash || tSlash == sUrl.npos || tSlash > 253)
    {
        return false;
    }
    const auto tHost = sUrl.substr(0, tSlash);
    if (!std::all_of(tHost.begin(),
                     tHost.end(),
                     [](unsigned char nCh)
                     {
                         return (nCh >= 'a' && nCh <= 'z') || (nCh >= 'A' && nCh <= 'Z') ||
                                (nCh >= '0' && nCh <= '9') || nCh == '.' || nCh == '-' || nCh == '_';
                     }))
    {
        return false;
    }
    const auto tEncoded = sUrl.substr(tSlash);
    if (tEncoded.find_first_of("?#\\ \t\r\n") != tEncoded.npos)
    {
        return false;
    }
    std::string sPath;
    sPath.reserve((std::min)(tEncoded.size(), std::size_t{32768}));
    const auto tHex = [](unsigned char nCh)
    {
        return nCh >= '0' && nCh <= '9'   ? nCh - '0'
               : nCh >= 'a' && nCh <= 'f' ? nCh - 'a' + 10
               : nCh >= 'A' && nCh <= 'F' ? nCh - 'A' + 10
                                          : -1;
    };
    for (std::size_t nI = 0; nI < tEncoded.size(); ++nI)
    {
        auto tCh = static_cast<unsigned char>(tEncoded[nI]);
        if (tCh == '%')
        {
            if (nI + 2 >= tEncoded.size())
            {
                return false;
            }
            const auto tHigh = tHex(static_cast<unsigned char>(tEncoded[nI + 1]));
            const auto tLow = tHex(static_cast<unsigned char>(tEncoded[nI + 2]));
            if (tHigh < 0 || tLow < 0)
            {
                return false;
            }
            tCh = static_cast<unsigned char>((tHigh << 4) | tLow);
            nI += 2;
            if (tCh == '/')
            {
                return false; // 不猜被编码的路径分隔符。
            }
        }
        if (sPath.size() == 32768)
        {
            return false;
        }
        sPath.push_back(static_cast<char>(tCh));
    }
    if (sPath.empty() || sPath.front() != '/' || sPath.starts_with("//") || !SafeCwdUtf8(sPath))
    {
        return false;
    }
    tEvent.type = TerminalEventType::WorkingDirectoryReport;
    tEvent.reported_host.assign(tHost);
    tEvent.reported_directory = std::move(sPath);
    return true;
}

// 兼容远端已启用的VS Code/iTerm2目录声明，不发送或安装shell integration脚本。
// https://code.visualstudio.com/docs/terminal/shell-integration
bool ParsePropertyDirectoryReport(std::string_view sValue, TerminalEvent &tEvent)
{
    constexpr std::string_view sVscode = "633;P;Cwd=";
    constexpr std::string_view sIterm = "1337;CurrentDir=";
    const bool bEscaped = sValue.starts_with(sVscode);
    if (!bEscaped && !sValue.starts_with(sIterm))
    {
        return false;
    }
    sValue.remove_prefix(bEscaped ? sVscode.size() : sIterm.size());
    if (bEscaped)
    {
        sValue = sValue.substr(0, sValue.find(';')); // 可选nonce不是本客户端签发的，不能当认证。
    }
    if (sValue.empty() || sValue.size() > 32768)
    {
        return false;
    }
    std::string sPath;
    const auto tHex = [](char chC)
    {
        return chC >= '0' && chC <= '9'   ? chC - '0'
               : chC >= 'a' && chC <= 'f' ? chC - 'a' + 10
               : chC >= 'A' && chC <= 'F' ? chC - 'A' + 10
                                          : -1;
    };
    for (std::size_t nI = 0; nI < sValue.size(); ++nI)
    {
        char chC = sValue[nI];
        if (bEscaped && chC == '\\')
        {
            if (++nI == sValue.size())
            {
                return false;
            }
            if (sValue[nI] == '\\')
            {
                chC = '\\';
            }
            else if (sValue[nI] == 'x' && nI + 2 < sValue.size() && tHex(sValue[nI + 1]) >= 0 &&
                     tHex(sValue[nI + 2]) >= 0)
            {
                chC = static_cast<char>(tHex(sValue[nI + 1]) * 16 + tHex(sValue[nI + 2]));
                nI += 2;
            }
            else
            {
                return false;
            }
        }
        sPath.push_back(chC);
    }
    if (sPath.empty() || sPath.front() != '/' || sPath.starts_with("//") || !SafeCwdUtf8(sPath))
    {
        return false;
    }
    tEvent.type = TerminalEventType::WorkingDirectoryReport;
    tEvent.reported_directory = std::move(sPath);
    return true;
}

std::size_t CodepointWidth(char32_t chCodepoint) noexcept
{
    if (chCodepoint == 0)
    {
        return 0;
    }
    // Compact wcwidth approximation covering the common East Asian and emoji
    // ranges. Rendering can refine grapheme shaping without changing the model.
    if ((chCodepoint >= 0x1100 && chCodepoint <= 0x115F) || (chCodepoint >= 0x2329 && chCodepoint <= 0x232A) ||
        (chCodepoint >= 0x2E80 && chCodepoint <= 0xA4CF) || (chCodepoint >= 0xAC00 && chCodepoint <= 0xD7A3) ||
        (chCodepoint >= 0xF900 && chCodepoint <= 0xFAFF) || (chCodepoint >= 0xFE10 && chCodepoint <= 0xFE6F) ||
        (chCodepoint >= 0xFF00 && chCodepoint <= 0xFF60) || (chCodepoint >= 0x1F300 && chCodepoint <= 0x1FAFF) ||
        (chCodepoint >= 0x20000 && chCodepoint <= 0x3FFFD))
    {
        return 2;
    }
    return 1;
}

std::vector<int> ParseParameters(std::string_view sInput)
{
    std::vector<int> arValues;
    std::size_t nBegin = 0;
    for (;;)
    {
        const std::size_t nEnd = sInput.find(';', nBegin);
        const std::string_view sToken =
            sInput.substr(nBegin, nEnd == std::string_view::npos ? sInput.size() - nBegin : nEnd - nBegin);
        int nValue = 0;
        if (!sToken.empty())
        {
            const auto tResult = std::from_chars(sToken.data(), sToken.data() + sToken.size(), nValue);
            if (tResult.ec != std::errc{} || tResult.ptr != sToken.data() + sToken.size())
            {
                nValue = 0;
            }
        }
        arValues.push_back(nValue);
        if (nEnd == std::string_view::npos)
        {
            break;
        }
        nBegin = nEnd + 1;
    }
    return arValues;
}

} // namespace

TerminalColor TerminalColor::Indexed(std::uint8_t nValue) noexcept
{
    TerminalColor tColor;
    tColor.kind = Kind::Indexed;
    tColor.index = nValue;
    return tColor;
}

TerminalColor TerminalColor::Rgb(std::uint8_t nRedValue, std::uint8_t nGreenValue, std::uint8_t nBlueValue) noexcept
{
    TerminalColor tColor;
    tColor.kind = Kind::Rgb;
    tColor.red = nRedValue;
    tColor.green = nGreenValue;
    tColor.blue = nBlueValue;
    return tColor;
}

struct TerminalBuffer::Impl
{
    enum class ParseState
    {
        Ground,
        Escape,
        EscapeIntermediate,
        Csi,
        Osc,
        OscEscape,
        String,
        StringEscape,
        DiscardCsi,
        DiscardOsc,
        DiscardOscEscape,
    };

    std::size_t m_nRowCount;
    std::size_t m_nColumnCount;
    std::vector<TerminalLine> m_arMainScreen;
    std::vector<TerminalLine> m_arAlternateScreen;
    CursorPosition m_tMainCursor;
    CursorPosition m_tAlternateCursor;
    CursorPosition m_tSavedCursor;
    std::deque<TerminalLine> m_arHistory;
    std::size_t m_nHistoryBytes{};
    std::size_t m_nHistoryRecords{};
    std::size_t m_nHistoryByteLimit{TerminalBuffer::kMaximumScrollbackBytes};
    std::uint64_t m_nHistoryHeadRevision{};
    CellAttributes m_tAttributes;
    ParseState m_tParseState{ParseState::Ground};
    std::string m_sControl;
    std::uint32_t m_nUtf8Value{};
    std::uint32_t m_nUtf8Minimum{};
    std::uint8_t m_nUtf8Remaining{};
    bool m_bAlternate{};
    bool m_bBracketedPaste{};
    bool m_bApplicationCursorKeys{};
    MouseMode m_tMouse{MouseMode::None};
    bool m_bSgrMouse{};
    bool m_bWrapPending{};
    bool m_bStateTrackingOnly{};
    TerminalEventCallback m_tEventCallback;

    explicit Impl(std::size_t nRows, std::size_t nColumns)
        : m_nRowCount(std::max<std::size_t>(1, nRows)), m_nColumnCount(std::max<std::size_t>(1, nColumns)),
          m_arMainScreen(MakeScreen(m_nRowCount, m_nColumnCount)),
          m_arAlternateScreen(MakeScreen(m_nRowCount, m_nColumnCount))
    {
    }

    static TerminalLine BlankLine(std::size_t nColumns)
    {
        TerminalLine tLine;
        tLine.cells.resize(nColumns);
        return tLine;
    }

    static std::vector<TerminalLine> MakeScreen(std::size_t nRows, std::size_t nColumns)
    {
        std::vector<TerminalLine> arResult;
        arResult.reserve(nRows);
        for (std::size_t nRow = 0; nRow < nRows; ++nRow)
        {
            arResult.push_back(BlankLine(nColumns));
        }
        return arResult;
    }

    std::vector<TerminalLine> &ActiveScreen() noexcept
    {
        return m_bAlternate ? m_arAlternateScreen : m_arMainScreen;
    }

    const std::vector<TerminalLine> &ActiveScreen() const noexcept
    {
        return m_bAlternate ? m_arAlternateScreen : m_arMainScreen;
    }

    CursorPosition &ActiveCursor() noexcept
    {
        return m_bAlternate ? m_tAlternateCursor : m_tMainCursor;
    }

    const CursorPosition &ActiveCursor() const noexcept
    {
        return m_bAlternate ? m_tAlternateCursor : m_tMainCursor;
    }

    static std::size_t LineBytes(const TerminalLine &tLine) noexcept
    {
        return sizeof(TerminalLine) + tLine.cells.storage_bytes();
    }

    void TrimHistory()
    {
        while (!m_arHistory.empty() &&
               (m_nHistoryRecords > TerminalBuffer::kMaximumScrollbackLines || m_nHistoryBytes > m_nHistoryByteLimit))
        {
            m_nHistoryBytes -= LineBytes(m_arHistory.front());
            if (m_arHistory.size() == 1 || !m_arHistory[1].continuation)
            {
                --m_nHistoryRecords;
            }
            m_arHistory.pop_front();
            ++m_nHistoryHeadRevision;
        }
    }

    void AccountHistoryPopBack()
    {
        m_nHistoryBytes -= LineBytes(m_arHistory.back());
        if (m_arHistory.size() == 1 || !m_arHistory.back().continuation)
        {
            --m_nHistoryRecords;
        }
    }

    void PushHistory(TerminalLine tLine)
    {
        if (m_bAlternate)
        {
            return;
        }
        const TerminalCell tBlank{};
        while (!tLine.cells.empty() && tLine.cells.back() == tBlank)
        {
            tLine.cells.pop_back();
        }
        tLine.cells.CompactForHistory();
        const bool bNewRecord = m_arHistory.empty() || !tLine.continuation;
        const auto tBytes = LineBytes(tLine);
        m_arHistory.push_back(std::move(tLine));
        m_nHistoryBytes += tBytes;
        m_nHistoryRecords += bNewRecord;
        TrimHistory();
    }

    void LineFeed()
    {
        m_bWrapPending = false;
        CursorPosition &tCursor = ActiveCursor();
        auto &tScreen = ActiveScreen();
        if (tCursor.row + 1 < m_nRowCount)
        {
            ++tCursor.row;
            return;
        }
        TerminalLine tTop = std::move(tScreen.front());
        tScreen.erase(tScreen.begin());
        PushHistory(std::move(tTop));
        tScreen.push_back(BlankLine(m_nColumnCount));
        tCursor.row = m_nRowCount - 1;
    }

    void PutCodepoint(char32_t chCodepoint)
    {
        if (m_bStateTrackingOnly)
        {
            return;
        }
        if (chCodepoint < 0x20 || chCodepoint == 0x7F)
        {
            return;
        }
        CursorPosition &tCursor = ActiveCursor();
        auto &tScreen = ActiveScreen();
        if (m_bWrapPending)
        {
            tScreen[tCursor.row].wrapped = true;
            tCursor.column = 0;
            LineFeed();
            tScreen[tCursor.row].continuation = true;
        }
        const std::size_t nWidth = std::min(CodepointWidth(chCodepoint), m_nColumnCount);
        if (nWidth == 2 && tCursor.column + 1 >= m_nColumnCount)
        {
            tScreen[tCursor.row].wrapped = true;
            tCursor.column = 0;
            LineFeed();
            tScreen[tCursor.row].continuation = true;
        }
        TerminalCell &first = tScreen[tCursor.row].cells[tCursor.column];
        first.codepoint = chCodepoint;
        first.attributes = m_tAttributes;
        first.width = static_cast<std::uint8_t>(nWidth);
        if (nWidth == 2)
        {
            TerminalCell &tContinuation = tScreen[tCursor.row].cells[tCursor.column + 1];
            tContinuation.codepoint = 0;
            tContinuation.attributes = m_tAttributes;
            tContinuation.width = 0;
        }
        tCursor.column += std::max<std::size_t>(1, nWidth);
        if (tCursor.column >= m_nColumnCount)
        {
            tCursor.column = m_nColumnCount - 1;
            m_bWrapPending = true;
        }
    }

    void ProcessUtf8Byte(unsigned char nByte)
    {
        if (m_nUtf8Remaining != 0)
        {
            if ((nByte & 0xC0) == 0x80)
            {
                m_nUtf8Value = (m_nUtf8Value << 6) | (nByte & 0x3F);
                if (--m_nUtf8Remaining == 0)
                {
                    const char32_t chValue = static_cast<char32_t>(m_nUtf8Value);
                    const bool bValid = m_nUtf8Value >= m_nUtf8Minimum && m_nUtf8Value <= 0x10FFFF &&
                                        !(m_nUtf8Value >= 0xD800 && m_nUtf8Value <= 0xDFFF);
                    PutCodepoint(bValid ? chValue : U'\uFFFD');
                    m_nUtf8Value = 0;
                    m_nUtf8Minimum = 0;
                }
                return;
            }
            m_nUtf8Remaining = 0;
            m_nUtf8Value = 0;
            m_nUtf8Minimum = 0;
            PutCodepoint(U'\uFFFD');
            // A new lead byte starts the next character, rather than becoming
            // a Latin-1 codepoint. Recursion is bounded to one retry (remaining=0).
            ProcessUtf8Byte(nByte);
            return;
        }
        if (nByte < 0x80)
        {
            ProcessGroundByte(nByte);
        }
        else if (nByte >= 0xC2 && nByte <= 0xDF)
        {
            m_nUtf8Value = nByte & 0x1F;
            m_nUtf8Minimum = 0x80;
            m_nUtf8Remaining = 1;
        }
        else if (nByte >= 0xE0 && nByte <= 0xEF)
        {
            m_nUtf8Value = nByte & 0x0F;
            m_nUtf8Minimum = 0x800;
            m_nUtf8Remaining = 2;
        }
        else if (nByte >= 0xF0 && nByte <= 0xF4)
        {
            m_nUtf8Value = nByte & 0x07;
            m_nUtf8Minimum = 0x10000;
            m_nUtf8Remaining = 3;
        }
        else
        {
            PutCodepoint(U'\uFFFD');
        }
    }

    void ProcessGroundByte(unsigned char nByte)
    {
        if (m_bStateTrackingOnly && nByte != 0x1B)
        {
            return;
        }
        switch (nByte)
        {
        case 0x1B:
            m_tParseState = ParseState::Escape;
            m_sControl.clear();
            break;
        case '\r':
            ActiveCursor().column = 0;
            m_bWrapPending = false;
            break;
        case '\n':
            LineFeed();
            break;
        case '\b':
            if (ActiveCursor().column > 0)
            {
                --ActiveCursor().column;
            }
            m_bWrapPending = false;
            break;
        case '\t':
        {
            const std::size_t nNext = std::min(m_nColumnCount - 1, (ActiveCursor().column / 8 + 1) * 8);
            ActiveCursor().column = nNext;
            m_bWrapPending = false;
            break;
        }
        default:
            PutCodepoint(static_cast<char32_t>(nByte));
            break;
        }
    }

    void ProcessEscapeByte(unsigned char nByte)
    {
        m_tParseState = ParseState::Ground;
        switch (nByte)
        {
        case '[':
            m_sControl.clear();
            m_tParseState = ParseState::Csi;
            break;
        case ']':
            m_sControl.clear();
            m_tParseState = ParseState::Osc;
            break;
        case 'P': // DCS
        case 'X': // SOS
        case '^': // PM
        case '_': // APC
            // Unsupported string controls stay pending until ST or cancellation.
            // Their body is never buffered, interpreted as nested controls or drawn.
            m_sControl.clear();
            m_tParseState = ParseState::String;
            break;
        case 0x1B:
            m_tParseState = ParseState::Escape;
            break;
        case '7':
            m_tSavedCursor = ActiveCursor();
            break;
        case '8':
            ActiveCursor() = m_tSavedCursor;
            ClampCursor();
            break;
        case 'c':
            Reset();
            break;
        default:
            // Every ECMA-48 intermediate (not just G0-G3 designation) keeps
            // ESC pending until its final byte. Never draw that final as text.
            if (nByte >= 0x20 && nByte <= 0x2F)
            {
                m_tParseState = ParseState::EscapeIntermediate;
            }
            break;
        }
    }

    void ProcessEscapeIntermediateByte(unsigned char nByte)
    {
        if (nByte == 0x1B)
        {
            m_tParseState = ParseState::Escape;
            return;
        }
        if (nByte >= 0x20 && nByte <= 0x2F)
        {
            return;
        }
        // ECMA-48 escape sequences end with a byte in 0x30-0x7e. Invalid
        // bytes are also discarded so they can never leak into the screen.
        m_tParseState = ParseState::Ground;
    }

    void ProcessCsiByte(unsigned char nByte)
    {
        if (nByte == 0x1B)
        {
            // ESC restarts parsing even when the previous CSI reached its cap.
            m_sControl.clear();
            m_tParseState = ParseState::Escape;
            return;
        }
        if (nByte >= 0x40 && nByte <= 0x7E)
        {
            HandleCsi(static_cast<char>(nByte), m_sControl);
            m_sControl.clear();
            m_tParseState = ParseState::Ground;
            return;
        }
        if (m_sControl.size() >= nKMaximumControlSequenceBytes)
        {
            m_sControl.clear();
            m_tParseState = ParseState::DiscardCsi;
            return;
        }
        if (nByte >= 0x20 && nByte <= 0x3F)
        {
            m_sControl.push_back(static_cast<char>(nByte));
        }
    }

    void ProcessDiscardCsiByte(unsigned char nByte)
    {
        if (nByte >= 0x40 && nByte <= 0x7E)
        {
            m_tParseState = ParseState::Ground;
        }
        else if (nByte == 0x1B)
        {
            m_tParseState = ParseState::Escape;
        }
    }

    void ProcessOscByte(unsigned char nByte)
    {
        if (nByte == 0x07)
        {
            HandleOsc(m_sControl);
            m_sControl.clear();
            m_tParseState = ParseState::Ground;
        }
        else if (nByte == 0x1B)
        {
            m_tParseState = ParseState::OscEscape;
        }
        else if (m_sControl.size() >= nKMaximumControlSequenceBytes)
        {
            m_sControl.clear();
            m_tParseState = ParseState::DiscardOsc;
        }
        else
        {
            m_sControl.push_back(static_cast<char>(nByte));
        }
    }

    void ProcessOscEscapeByte(unsigned char nByte)
    {
        if (nByte == '\\')
        {
            HandleOsc(m_sControl);
            m_sControl.clear();
            m_tParseState = ParseState::Ground;
        }
        else if (nByte == 0x1B)
        {
            // Keep the newest ESC pending so ESC ESC \\ still ends at the final ST.
            if (m_sControl.size() >= nKMaximumControlSequenceBytes)
            {
                m_sControl.clear();
                m_tParseState = ParseState::DiscardOscEscape;
            }
            else
            {
                m_sControl.push_back('\x1B');
            }
        }
        else
        {
            if (m_sControl.size() + 2 >= nKMaximumControlSequenceBytes)
            {
                m_sControl.clear();
                m_tParseState = ParseState::DiscardOsc;
                return;
            }
            m_sControl.push_back('\x1B');
            m_sControl.push_back(static_cast<char>(nByte));
            m_tParseState = ParseState::Osc;
        }
    }

    void ProcessDiscardOscByte(unsigned char nByte)
    {
        if (nByte == 0x07)
        {
            m_tParseState = ParseState::Ground;
        }
        else if (nByte == 0x1B)
        {
            m_tParseState = ParseState::DiscardOscEscape;
        }
    }

    void ProcessDiscardOscEscapeByte(unsigned char nByte)
    {
        if (nByte == '\\' || nByte == 0x07)
        {
            m_tParseState = ParseState::Ground;
        }
        else if (nByte != 0x1B)
        {
            m_tParseState = ParseState::DiscardOsc;
        }
    }

    void ProcessStringByte(unsigned char nByte)
    {
        if (nByte == 0x1B)
        {
            m_tParseState = ParseState::StringEscape;
        }
    }

    void ProcessStringEscapeByte(unsigned char nByte)
    {
        if (nByte == '\\')
        {
            m_tParseState = ParseState::Ground;
        }
        else if (nByte != 0x1B)
        {
            m_tParseState = ParseState::String;
        }
    }

    void Feed(std::string_view sBytes)
    {
        for (const unsigned char nByte : sBytes)
        {
            if (m_tParseState != ParseState::Ground && (nByte == 0x18 || nByte == 0x1A))
            {
                // CAN/SUB cancels even oversized or split string controls without events.
                m_sControl.clear();
                m_tParseState = ParseState::Ground;
                continue;
            }
            if (m_tParseState != ParseState::Ground)
            {
                // Like libvterm, NUL/DEL never terminate a pending sequence,
                // including an ESC waiting for the second byte of ST.
                if (nByte == 0 || nByte == 0x7F)
                {
                    continue;
                }
                if ((m_tParseState == ParseState::Escape || m_tParseState == ParseState::EscapeIntermediate) &&
                    nByte < 0x20 && nByte != 0x1B)
                {
                    // Execute ordinary C0 actions without consuming the ESC final.
                    ProcessGroundByte(nByte);
                    continue;
                }
            }
            if (m_tParseState == ParseState::Ground)
            {
                // Reuse the existing incremental UTF-8 decoder in state-only mode;
                // PutCodepoint/ProcessGroundByte do not update its dummy screen.
                ProcessUtf8Byte(nByte);
                continue;
            }
            // An incomplete UTF-8 character cannot legally span into an ANSI
            // control sequence. Flush it before processing the control.
            if (m_nUtf8Remaining != 0)
            {
                m_nUtf8Remaining = 0;
                m_nUtf8Value = 0;
                m_nUtf8Minimum = 0;
                PutCodepoint(U'\uFFFD');
            }
            switch (m_tParseState)
            {
            case ParseState::Escape:
                ProcessEscapeByte(nByte);
                break;
            case ParseState::EscapeIntermediate:
                ProcessEscapeIntermediateByte(nByte);
                break;
            case ParseState::Csi:
                ProcessCsiByte(nByte);
                break;
            case ParseState::Osc:
                ProcessOscByte(nByte);
                break;
            case ParseState::OscEscape:
                ProcessOscEscapeByte(nByte);
                break;
            case ParseState::String:
                ProcessStringByte(nByte);
                break;
            case ParseState::StringEscape:
                ProcessStringEscapeByte(nByte);
                break;
            case ParseState::DiscardCsi:
                ProcessDiscardCsiByte(nByte);
                break;
            case ParseState::DiscardOsc:
                ProcessDiscardOscByte(nByte);
                break;
            case ParseState::DiscardOscEscape:
                ProcessDiscardOscEscapeByte(nByte);
                break;
            case ParseState::Ground:
                break;
            }
        }
    }

    void ClampCursor()
    {
        CursorPosition &tCursor = ActiveCursor();
        tCursor.row = std::min(tCursor.row, m_nRowCount - 1);
        tCursor.column = std::min(tCursor.column, m_nColumnCount - 1);
    }

    void MoveCursorRelative(int nRowDelta, int nColumnDelta)
    {
        CursorPosition &tCursor = ActiveCursor();
        const auto tRow = static_cast<long long>(tCursor.row) + static_cast<long long>(nRowDelta);
        const auto tColumn = static_cast<long long>(tCursor.column) + static_cast<long long>(nColumnDelta);
        tCursor.row = static_cast<std::size_t>(std::clamp<long long>(tRow, 0, m_nRowCount - 1));
        tCursor.column = static_cast<std::size_t>(std::clamp<long long>(tColumn, 0, m_nColumnCount - 1));
        m_bWrapPending = false;
    }

    void EraseLine(int nMode)
    {
        auto &tCells = ActiveScreen()[ActiveCursor().row].cells;
        const std::size_t nColumn = ActiveCursor().column;
        const std::size_t nBegin = nMode == 0 ? nColumn : 0;
        const std::size_t nEnd = nMode == 1 ? nColumn + 1 : tCells.size();
        std::fill(tCells.begin() + nBegin, tCells.begin() + nEnd, TerminalCell{});
    }

    void EraseDisplay(int nMode)
    {
        auto &tScreen = ActiveScreen();
        if (nMode == 2 || nMode == 3)
        {
            for (auto &tLine : tScreen)
            {
                std::fill(tLine.cells.begin(), tLine.cells.end(), TerminalCell{});
                tLine.wrapped = false;
            }
            if (nMode == 3)
            {
                m_arHistory.clear();
                ++m_nHistoryHeadRevision;
                m_nHistoryBytes = 0;
                m_nHistoryRecords = 0;
            }
            return;
        }
        if (nMode == 0)
        {
            EraseLine(0);
            for (std::size_t nRow = ActiveCursor().row + 1; nRow < m_nRowCount; ++nRow)
            {
                std::fill(tScreen[nRow].cells.begin(), tScreen[nRow].cells.end(), TerminalCell{});
            }
        }
        else if (nMode == 1)
        {
            EraseLine(1);
            for (std::size_t nRow = 0; nRow < ActiveCursor().row; ++nRow)
            {
                std::fill(tScreen[nRow].cells.begin(), tScreen[nRow].cells.end(), TerminalCell{});
            }
        }
    }

    void ApplySgr(const std::vector<int> &arParameters)
    {
        const std::vector<int> arResetIfEmpty = arParameters.empty() ? std::vector<int>{0} : arParameters;
        for (std::size_t nIndex = 0; nIndex < arResetIfEmpty.size(); ++nIndex)
        {
            const int nValue = arResetIfEmpty[nIndex];
            if (nValue == 0)
            {
                m_tAttributes = {};
            }
            else if (nValue == 1)
            {
                m_tAttributes.bold = true;
            }
            else if (nValue == 3)
            {
                m_tAttributes.italic = true;
            }
            else if (nValue == 4)
            {
                m_tAttributes.underline = true;
            }
            else if (nValue == 7)
            {
                m_tAttributes.inverse = true;
            }
            else if (nValue == 9)
            {
                m_tAttributes.strike = true;
            }
            else if (nValue == 22)
            {
                m_tAttributes.bold = false;
            }
            else if (nValue == 23)
            {
                m_tAttributes.italic = false;
            }
            else if (nValue == 24)
            {
                m_tAttributes.underline = false;
            }
            else if (nValue == 27)
            {
                m_tAttributes.inverse = false;
            }
            else if (nValue == 29)
            {
                m_tAttributes.strike = false;
            }
            else if (nValue >= 30 && nValue <= 37)
            {
                m_tAttributes.foreground = TerminalColor::Indexed(static_cast<std::uint8_t>(nValue - 30));
            }
            else if (nValue == 39)
            {
                m_tAttributes.foreground = {};
            }
            else if (nValue >= 40 && nValue <= 47)
            {
                m_tAttributes.background = TerminalColor::Indexed(static_cast<std::uint8_t>(nValue - 40));
            }
            else if (nValue == 49)
            {
                m_tAttributes.background = {};
            }
            else if (nValue >= 90 && nValue <= 97)
            {
                m_tAttributes.foreground = TerminalColor::Indexed(static_cast<std::uint8_t>(nValue - 82));
            }
            else if (nValue >= 100 && nValue <= 107)
            {
                m_tAttributes.background = TerminalColor::Indexed(static_cast<std::uint8_t>(nValue - 92));
            }
            else if ((nValue == 38 || nValue == 48) && nIndex + 2 < arResetIfEmpty.size() &&
                     arResetIfEmpty[nIndex + 1] == 5)
            {
                const auto tColor =
                    TerminalColor::Indexed(static_cast<std::uint8_t>(std::clamp(arResetIfEmpty[nIndex + 2], 0, 255)));
                (nValue == 38 ? m_tAttributes.foreground : m_tAttributes.background) = tColor;
                nIndex += 2;
            }
            else if ((nValue == 38 || nValue == 48) && nIndex + 4 < arResetIfEmpty.size() &&
                     arResetIfEmpty[nIndex + 1] == 2)
            {
                const auto tColor =
                    TerminalColor::Rgb(static_cast<std::uint8_t>(std::clamp(arResetIfEmpty[nIndex + 2], 0, 255)),
                                       static_cast<std::uint8_t>(std::clamp(arResetIfEmpty[nIndex + 3], 0, 255)),
                                       static_cast<std::uint8_t>(std::clamp(arResetIfEmpty[nIndex + 4], 0, 255)));
                (nValue == 38 ? m_tAttributes.foreground : m_tAttributes.background) = tColor;
                nIndex += 4;
            }
        }
    }

    void SetPrivateMode(int nMode, bool bEnabled)
    {
        if (nMode == 1)
        {
            m_bApplicationCursorKeys = bEnabled;
        }
        else if (nMode == 25)
        {
            ActiveCursor().visible = bEnabled;
        }
        else if (nMode == 1000)
        {
            m_tMouse = bEnabled ? MouseMode::Normal : MouseMode::None;
        }
        else if (nMode == 1002)
        {
            m_tMouse = bEnabled ? MouseMode::ButtonEvent : MouseMode::None;
        }
        else if (nMode == 1003)
        {
            m_tMouse = bEnabled ? MouseMode::AnyEvent : MouseMode::None;
        }
        else if (nMode == 1006)
        {
            m_bSgrMouse = bEnabled;
        }
        else if (nMode == 47 || nMode == 1047 || nMode == 1049)
        {
            SetAlternateScreen(bEnabled);
        }
        else if (nMode == 2004)
        {
            m_bBracketedPaste = bEnabled;
        }
    }

    void SetAlternateScreen(bool bEnabled)
    {
        if (bEnabled == m_bAlternate)
        {
            return;
        }
        m_bWrapPending = false;
        if (bEnabled)
        {
            m_tSavedCursor = m_tMainCursor;
            m_arAlternateScreen = MakeScreen(m_nRowCount, m_nColumnCount);
            m_tAlternateCursor = {};
            m_bAlternate = true;
        }
        else
        {
            m_bAlternate = false;
            m_tMainCursor = m_tSavedCursor;
            ClampCursor();
        }
    }

    void HandleCsi(char chFinalByte, std::string_view sRaw)
    {
        bool bPrivateMode = !sRaw.empty() && sRaw.front() == '?';
        if (bPrivateMode)
        {
            sRaw.remove_prefix(1);
        }
        const std::vector<int> arParameters = ParseParameters(sRaw);
        const int nFirst = arParameters.empty() || arParameters[0] == 0 ? 1 : arParameters[0];
        switch (chFinalByte)
        {
        case 'A':
            MoveCursorRelative(-nFirst, 0);
            break;
        case 'B':
            MoveCursorRelative(nFirst, 0);
            break;
        case 'C':
            MoveCursorRelative(0, nFirst);
            break;
        case 'D':
            MoveCursorRelative(0, -nFirst);
            break;
        case 'G':
            ActiveCursor().column =
                static_cast<std::size_t>(std::clamp(nFirst - 1, 0, static_cast<int>(m_nColumnCount - 1)));
            m_bWrapPending = false;
            break;
        case 'H':
        case 'f':
        {
            const int nRow = arParameters.empty() || arParameters[0] == 0 ? 1 : arParameters[0];
            const int nColumn = arParameters.size() < 2 || arParameters[1] == 0 ? 1 : arParameters[1];
            ActiveCursor().row = static_cast<std::size_t>(std::clamp(nRow - 1, 0, static_cast<int>(m_nRowCount - 1)));
            ActiveCursor().column =
                static_cast<std::size_t>(std::clamp(nColumn - 1, 0, static_cast<int>(m_nColumnCount - 1)));
            m_bWrapPending = false;
            break;
        }
        case 'J':
            EraseDisplay(arParameters.empty() ? 0 : arParameters[0]);
            break;
        case 'K':
            EraseLine(arParameters.empty() ? 0 : arParameters[0]);
            break;
        case 'm':
            ApplySgr(arParameters);
            break;
        case 'h':
        case 'l':
            if (bPrivateMode)
            {
                for (const int nParameter : arParameters)
                {
                    SetPrivateMode(nParameter, chFinalByte == 'h');
                }
            }
            break;
        default:
            break;
        }
    }

    void HandleOsc(std::string_view sValue)
    {
        if (sValue.starts_with("633;P;Cwd=") || sValue.starts_with("1337;CurrentDir="))
        {
            try
            {
                TerminalEvent tEvent;
                if (m_tEventCallback && ParsePropertyDirectoryReport(sValue, tEvent))
                {
                    m_tEventCallback(tEvent);
                }
            }
            catch (...)
            {
            } // 非必需元数据不能中断正常字符/控制序列的处理。
            return;
        }
        if (sValue.starts_with("7;"))
        {
            try
            {
                if (m_tEventCallback)
                {
                    TerminalEvent tEvent;
                    if (ParseWorkingDirectoryReport(sValue.substr(2), tEvent))
                    {
                        m_tEventCallback(tEvent);
                    }
                }
            }
            catch (...)
            {
            } // 可选元数据失败不得阻止OSC收尾或穿出后续libvterm回调边界。
            return;
        }
        if (!sValue.starts_with("52;"))
        {
            return;
        }
        sValue.remove_prefix(3);
        const std::size_t nSeparator = sValue.find(';');
        if (nSeparator == std::string_view::npos)
        {
            return;
        }
        if (m_tEventCallback)
        {
            TerminalEvent tEvent;
            tEvent.selection.assign(sValue.substr(0, nSeparator));
            tEvent.encoded_data.assign(sValue.substr(nSeparator + 1));
            m_tEventCallback(tEvent);
        }
    }

    void Resize(std::size_t nRows, std::size_t nColumns)
    {
        nRows = std::max<std::size_t>(1, nRows);
        nColumns = std::max<std::size_t>(1, nColumns);
        // 只暂存两套当前屏幕及将要恢复的一屏历史，不复制整个回滚区。
        // 紧凑行展开/补列、vector插入全部成功之前，原屏幕、历史和尺寸保持不变。
        auto tNextMain = m_arMainScreen;
        auto tNextAlternate = m_arAlternateScreen;
        auto tNextMainCursor = m_tMainCursor;
        auto tNextAlternateCursor = m_tAlternateCursor;
        std::vector<TerminalLine> arPushed;
        if (!m_bAlternate && tNextMain.size() > nRows)
        {
            arPushed.reserve(tNextMain.size() - nRows);
        }
        std::size_t nRestored{};
        const auto tPrepare = [&](std::vector<TerminalLine> &arScreen, CursorPosition &tCursor, bool bPreserveHistory)
        {
            arScreen.reserve(std::max(nRows, arScreen.size()));
            for (auto &tLine : arScreen)
            {
                if (tLine.cells.size() < nColumns)
                {
                    tLine.cells.resize(nColumns);
                }
            }
            while (arScreen.size() > nRows)
            {
                auto tRemoved = std::move(arScreen.front());
                arScreen.erase(arScreen.begin());
                if (bPreserveHistory)
                {
                    const TerminalCell tBlank{};
                    while (!tRemoved.cells.empty() && tRemoved.cells.back() == tBlank)
                    {
                        tRemoved.cells.pop_back();
                    }
                    tRemoved.cells.CompactForHistory();
                    arPushed.push_back(std::move(tRemoved));
                }
                if (tCursor.row > 0)
                {
                    --tCursor.row;
                }
            }
            while (arScreen.size() < nRows)
            {
                if (bPreserveHistory && nRestored < m_arHistory.size())
                {
                    auto tRecovered = m_arHistory[m_arHistory.size() - 1 - nRestored];
                    tRecovered.cells.resize(std::max(nColumns, tRecovered.cells.size()));
                    arScreen.insert(arScreen.begin(), std::move(tRecovered));
                    ++nRestored;
                    ++tCursor.row;
                }
                else
                {
                    arScreen.push_back(BlankLine(nColumns));
                }
            }
            tCursor.row = std::min(tCursor.row, nRows - 1);
            tCursor.column = std::min(tCursor.column, nColumns - 1);
        };
        tPrepare(tNextMain, tNextMainCursor, !m_bAlternate);
        tPrepare(tNextAlternate, tNextAlternateCursor, false);

        std::size_t nAppended{};
        auto tNextBytes = m_nHistoryBytes;
        auto tNextRecords = m_nHistoryRecords;
        try
        {
            for (auto &tLine : arPushed)
            {
                const bool bNewRecord = m_arHistory.empty() || !tLine.continuation;
                const auto tBytes = LineBytes(tLine);
                m_arHistory.push_back(std::move(tLine));
                ++nAppended;
                tNextBytes += tBytes;
                tNextRecords += bNewRecord;
            }
        }
        catch (...)
        {
            while (nAppended != 0)
            {
                --nAppended;
                m_arHistory.pop_back();
            }
            throw;
        }
        // 收缩和恢复不会在同一次主屏重排中同时发生。之后只有无分配提交操作。
        m_nHistoryBytes = tNextBytes;
        m_nHistoryRecords = tNextRecords;
        while (nRestored != 0)
        {
            --nRestored;
            AccountHistoryPopBack();
            m_arHistory.pop_back();
        }
        m_arMainScreen.swap(tNextMain);
        m_arAlternateScreen.swap(tNextAlternate);
        m_tMainCursor = tNextMainCursor;
        m_tAlternateCursor = tNextAlternateCursor;
        m_nRowCount = nRows;
        m_nColumnCount = nColumns;
        m_bWrapPending = false;
        TrimHistory();
    }

    void Reset()
    {
        m_arMainScreen = MakeScreen(m_nRowCount, m_nColumnCount);
        m_arAlternateScreen = MakeScreen(m_nRowCount, m_nColumnCount);
        m_tMainCursor = {};
        m_tAlternateCursor = {};
        m_tSavedCursor = {};
        m_arHistory.clear();
        m_nHistoryBytes = 0;
        m_nHistoryRecords = 0;
        m_tAttributes = {};
        ++m_nHistoryHeadRevision;
        m_tParseState = ParseState::Ground;
        m_sControl.clear();
        m_nUtf8Value = 0;
        m_nUtf8Minimum = 0;
        m_nUtf8Remaining = 0;
        m_bAlternate = false;
        m_bBracketedPaste = false;
        m_bApplicationCursorKeys = false;
        m_tMouse = MouseMode::None;
        m_bSgrMouse = false;
        m_bWrapPending = false;
    }

    void EnableStateTrackingOnly()
    {
        m_bStateTrackingOnly = true;
        m_nRowCount = 1;
        m_nColumnCount = 1;
        m_arMainScreen = MakeScreen(1, 1);
        m_arAlternateScreen = MakeScreen(1, 1);
        m_tMainCursor = {};
        m_tAlternateCursor = {};
        m_tSavedCursor = {};
        m_arHistory.clear();
        m_nHistoryBytes = 0;
        m_nHistoryRecords = 0;
        m_tAttributes = {};
        ++m_nHistoryHeadRevision;
        m_tParseState = ParseState::Ground;
        m_sControl.clear();
        m_nUtf8Value = 0;
        m_nUtf8Minimum = 0;
        m_nUtf8Remaining = 0;
        m_bAlternate = false;
        m_bBracketedPaste = false;
        m_bApplicationCursorKeys = false;
        m_tMouse = MouseMode::None;
        m_bSgrMouse = false;
        m_bWrapPending = false;
    }

    void PushExternalHistory(TerminalLine tLine)
    {
        // 外部原生屏幕已经提供实际使用列；这里不能再把真实ASCII空格当填充删除。
        tLine.cells.CompactForHistory();
        const bool bNewRecord = m_arHistory.empty() || !tLine.continuation;
        const auto tBytes = LineBytes(tLine);
        m_arHistory.push_back(std::move(tLine));
        m_nHistoryBytes += tBytes;
        m_nHistoryRecords += bNewRecord;
        TrimHistory();
    }
};

TerminalBuffer::TerminalBuffer(std::size_t nRows, std::size_t nColumns) : m_pImpl(new Impl(nRows, nColumns))
{
}
TerminalBuffer::~TerminalBuffer()
{
    delete m_pImpl;
}

TerminalBuffer::TerminalBuffer(TerminalBuffer &&tOther) noexcept : m_pImpl(std::exchange(tOther.m_pImpl, nullptr))
{
}

TerminalBuffer &TerminalBuffer::operator=(TerminalBuffer &&tOther) noexcept
{
    if (this != &tOther)
    {
        delete m_pImpl;
        m_pImpl = std::exchange(tOther.m_pImpl, nullptr);
    }
    return *this;
}

void TerminalBuffer::feed(std::string_view sBytes)
{
    m_pImpl->Feed(sBytes);
}
void TerminalBuffer::discard_incomplete_text() noexcept
{
    m_pImpl->m_nUtf8Value = 0;
    m_pImpl->m_nUtf8Minimum = 0;
    m_pImpl->m_nUtf8Remaining = 0;
}
std::string TerminalBuffer::take_output()
{
    return {};
}
void TerminalBuffer::resize(std::size_t nRows, std::size_t nColumns)
{
    m_pImpl->Resize(nRows, nColumns);
}
void TerminalBuffer::reset()
{
    m_pImpl->Reset();
}
void TerminalBuffer::set_event_callback(TerminalEventCallback tCallback)
{
    m_pImpl->m_tEventCallback = std::move(tCallback);
}
void TerminalBuffer::enable_state_tracking_only()
{
    m_pImpl->EnableStateTrackingOnly();
}
void TerminalBuffer::push_scrollback_line(TerminalLine tLine)
{
    m_pImpl->PushExternalHistory(std::move(tLine));
}
bool TerminalBuffer::pop_scrollback_line(std::size_t nMaximumColumns, TerminalLine &tLine)
{
    if (m_pImpl->m_arHistory.empty() || m_pImpl->m_arHistory.back().cells.size() > nMaximumColumns)
    {
        return false;
    }
    m_pImpl->AccountHistoryPopBack();
    tLine = std::move(m_pImpl->m_arHistory.back());
    m_pImpl->m_arHistory.pop_back();
    return true;
}
void TerminalBuffer::replace_scrollback(std::deque<TerminalLine> arLines)
{
    m_pImpl->m_arHistory.swap(arLines);
    ++m_pImpl->m_nHistoryHeadRevision;
    m_pImpl->m_nHistoryBytes = 0;
    m_pImpl->m_nHistoryRecords = 0;
    for (auto &tLine : m_pImpl->m_arHistory)
    {
        tLine.cells.CompactForHistory();
        m_pImpl->m_nHistoryBytes += Impl::LineBytes(tLine);
        if (m_pImpl->m_nHistoryRecords == 0 || !tLine.continuation)
        {
            ++m_pImpl->m_nHistoryRecords;
        }
    }
    m_pImpl->TrimHistory();
}
void TerminalBuffer::set_scrollback_byte_limit(const std::size_t nBytes)
{
    m_pImpl->m_nHistoryByteLimit = std::min(nBytes, kMaximumScrollbackBytes);
    m_pImpl->TrimHistory();
}
std::size_t TerminalBuffer::scrollback_byte_limit() const noexcept
{
    return m_pImpl->m_nHistoryByteLimit;
}
std::uint64_t TerminalBuffer::scrollback_head_revision() const noexcept
{
    return m_pImpl->m_nHistoryHeadRevision;
}
std::size_t TerminalBuffer::rows() const noexcept
{
    return m_pImpl->m_nRowCount;
}
std::size_t TerminalBuffer::columns() const noexcept
{
    return m_pImpl->m_nColumnCount;
}
CursorPosition TerminalBuffer::cursor() const noexcept
{
    return m_pImpl->ActiveCursor();
}
const TerminalCell &TerminalBuffer::cell(std::size_t nRow, std::size_t nColumn) const
{
    if (nRow >= rows() || nColumn >= columns())
    {
        throw std::out_of_range("terminal cell is outside the visible screen");
    }
    // 活动屏幕必须返回真实可写单元格的稳定引用，而不是const历史索引的按值解码结果。
    TerminalCell &tLiveCell = m_pImpl->ActiveScreen()[nRow].cells[nColumn];
    return tLiveCell;
}
const std::vector<TerminalLine> &TerminalBuffer::screen() const noexcept
{
    return m_pImpl->ActiveScreen();
}
const std::deque<TerminalLine> &TerminalBuffer::scrollback() const noexcept
{
    return m_pImpl->m_arHistory;
}
std::size_t TerminalBuffer::scrollback_line_count() const noexcept
{
    return m_pImpl->m_arHistory.size();
}
std::size_t TerminalBuffer::scrollback_bytes() const noexcept
{
    return m_pImpl->m_nHistoryBytes;
}
bool TerminalBuffer::alternate_screen_active() const noexcept
{
    return m_pImpl->m_bAlternate;
}
bool TerminalBuffer::bracketed_paste_enabled() const noexcept
{
    return m_pImpl->m_bBracketedPaste;
}
bool TerminalBuffer::application_cursor_keys_enabled() const noexcept
{
    return m_pImpl->m_bApplicationCursorKeys;
}
MouseMode TerminalBuffer::mouse_mode() const noexcept
{
    return m_pImpl->m_tMouse;
}
bool TerminalBuffer::sgr_mouse_encoding_enabled() const noexcept
{
    return m_pImpl->m_bSgrMouse;
}
bool TerminalBuffer::control_sequence_incomplete() const noexcept
{
    return m_pImpl->m_tParseState != Impl::ParseState::Ground || m_pImpl->m_nUtf8Remaining != 0;
}

} // namespace SLink::terminal
