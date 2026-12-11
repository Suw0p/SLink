// libvterm 回调到 SLink TerminalLine/Cell 模型的适配实现，负责宽字符、属性、光标和
// 回滚行同步，同时把 OSC 52 等安全事件交回 TerminalBuffer。
#include "terminal/libvterm_adapter.hpp"

#ifdef SLINK_USE_LIBVTERM

#include <algorithm>
#include <limits>
#include <utility>
#include <vterm.h>

namespace SLink::terminal
{
namespace
{

TerminalColor ConvertColor(const VTermColor &tSource)
{
    if (VTERM_COLOR_IS_DEFAULT_FG(&tSource) || VTERM_COLOR_IS_DEFAULT_BG(&tSource))
    {
        return {};
    }
    if (VTERM_COLOR_IS_INDEXED(&tSource))
    {
        return TerminalColor::Indexed(tSource.indexed.idx);
    }
    if (VTERM_COLOR_IS_RGB(&tSource))
    {
        return TerminalColor::Rgb(tSource.rgb.red, tSource.rgb.green, tSource.rgb.blue);
    }
    return {};
}

bool IsWideCodepoint(const char32_t chCodepoint) noexcept
{
    return (chCodepoint >= 0x1100 && chCodepoint <= 0x115F) || (chCodepoint >= 0x2329 && chCodepoint <= 0x232A) ||
           (chCodepoint >= 0x2E80 && chCodepoint <= 0xA4CF) || (chCodepoint >= 0xAC00 && chCodepoint <= 0xD7A3) ||
           (chCodepoint >= 0xF900 && chCodepoint <= 0xFAFF) || (chCodepoint >= 0xFE10 && chCodepoint <= 0xFE19) ||
           (chCodepoint >= 0xFE30 && chCodepoint <= 0xFE6F) || (chCodepoint >= 0xFF00 && chCodepoint <= 0xFF60) ||
           (chCodepoint >= 0xFFE0 && chCodepoint <= 0xFFE6) || (chCodepoint >= 0x1F300 && chCodepoint <= 0x1FAFF) ||
           (chCodepoint >= 0x20000 && chCodepoint <= 0x3FFFD);
}

TerminalCell ConvertCell(const VTermScreenCell &tSource)
{
    TerminalCell tTarget;
    const char32_t chCodepoint = tSource.chars[0];
    tTarget.codepoint =
        chCodepoint <= 0x10FFFF && !(chCodepoint >= 0xD800 && chCodepoint <= 0xDFFF) ? chCodepoint : U' ';
    if (tTarget.codepoint == 0)
    {
        // libvterm uses width == 0 only for the continuation cell of a
        // double-width glyph. An ordinary cleared/blank cell still has width
        // 1 and must remain drawable so its attributes and background are
        // preserved.
        tTarget.width = static_cast<std::uint8_t>(std::clamp<int>(tSource.width, 0, 1));
    }
    else if (tTarget.codepoint <= 0x7F)
    {
        // A printable ASCII cell is always one terminal column. Some
        // libvterm overwrite paths temporarily retain the width of the wide
        // glyph that previously occupied this cell; trusting that stale width
        // makes readline edits appear to paint over the following text until
        // the shell redraws the entire command line.
        tTarget.width = 1;
    }
    else
    {
        const int nReportedWidth = std::clamp<int>(tSource.width, 1, 2);
        const int nUnicodeWidth = IsWideCodepoint(tTarget.codepoint) ? 2 : 1;
        tTarget.width = static_cast<std::uint8_t>(std::max(nReportedWidth, nUnicodeWidth));
    }
    tTarget.attributes.foreground = ConvertColor(tSource.fg);
    tTarget.attributes.background = ConvertColor(tSource.bg);
    tTarget.attributes.bold = tSource.attrs.bold != 0;
    tTarget.attributes.italic = tSource.attrs.italic != 0;
    tTarget.attributes.underline = tSource.attrs.underline != 0;
    tTarget.attributes.inverse = tSource.attrs.reverse != 0;
    tTarget.attributes.strike = tSource.attrs.strike != 0;
    return tTarget;
}

} // namespace

struct LibVTermAdapter::Impl
{
    VTerm *m_pTerminal{};
    VTermScreen *m_pVtermScreen{};
    TerminalBuffer m_tFallback;
    std::vector<TerminalLine> m_arVisible;
    CursorPosition m_tCursor;
    std::size_t m_nRows;
    std::size_t m_nColumns;
    std::string m_sPendingVtermInput;
    std::string m_sPendingUtf8Input;
    std::vector<unsigned char> m_arDirtyRows;
    std::vector<unsigned char> m_arPendingRefreshRows;
    bool m_bFullDamage{true};
    VTermScreenCallbacks m_tScreenCallbacks{};
#ifdef SLINK_TERMINAL_MODEL_TESTS
    std::size_t m_nRefreshedCellCount{};
#endif

    Impl(std::size_t nRowCount, std::size_t nColumnCount)
        : m_tFallback(nRowCount, nColumnCount), m_nRows(std::max<std::size_t>(1, nRowCount)),
          m_nColumns(std::max<std::size_t>(1, nColumnCount))
    {
        m_arVisible = MakeScreen(m_nRows, m_nColumns);
        m_arDirtyRows.resize(m_nRows);
        m_arPendingRefreshRows.resize(m_nRows);
        m_pTerminal = vterm_new(SafeInt(m_nRows), SafeInt(m_nColumns));
        if (!m_pTerminal)
        {
            return;
        }
        vterm_set_utf8(m_pTerminal, 1);
        m_pVtermScreen = vterm_obtain_screen(m_pTerminal);

        m_tScreenCallbacks.damage = &OnDamage;
        m_tScreenCallbacks.moverect = &OnMoveRect;
        m_tScreenCallbacks.movecursor = &OnMoveCursor;
        m_tScreenCallbacks.settermprop = &OnSetTermProp;
        m_tScreenCallbacks.bell = &OnBell;
        m_tScreenCallbacks.resize = &OnResize;
        m_tScreenCallbacks.sb_pushline_info = &OnScrollbackPush;
        m_tScreenCallbacks.sb_popline_info = &OnScrollbackPop;
        m_tScreenCallbacks.reflow_primary = &OnReflowPrimary;
        vterm_screen_set_callbacks(m_pVtermScreen, &m_tScreenCallbacks, this);
        // Keep each cached row coherent. Interactive line editors frequently
        // overwrite or insert at a wide-character boundary; cell-sized damage
        // can otherwise leave the continuation half of the old glyph cached.
        vterm_screen_set_damage_merge(m_pVtermScreen, VTERM_DAMAGE_ROW);
        vterm_screen_enable_altscreen(m_pVtermScreen, 1);
        // 首行continuation的边界已在库内保护；旧内容必须重排，否则缩窄直接丢列。
        vterm_screen_enable_reflow(m_pVtermScreen, true);
        vterm_screen_reset(m_pVtermScreen, 1);
        FlushRefresh();
        m_tFallback.enable_state_tracking_only();
        UpdateLineInfo();
    }

    ~Impl()
    {
        if (m_pTerminal)
        {
            vterm_free(m_pTerminal);
        }
    }

    static int SafeInt(std::size_t nValue) noexcept
    {
        return static_cast<int>(std::min<std::size_t>(nValue, std::numeric_limits<int>::max()));
    }

    static std::vector<TerminalLine> MakeScreen(std::size_t nRows, std::size_t nColumns)
    {
        std::vector<TerminalLine> arResult(nRows);
        for (auto &tLine : arResult)
        {
            tLine.cells.resize(nColumns);
        }
        return arResult;
    }

    static bool IsCharsetDesignationIntroducer(const unsigned char nByte) noexcept
    {
        switch (nByte)
        {
        case '(':
        case ')':
        case '*':
        case '+':
        case '-':
        case '.':
        case '/':
        case '%':
            return true;
        default:
            return false;
        }
    }

    std::string_view CompleteUtf8Input(std::string_view sBytes, std::string &sStorage)
    {
        if (!m_sPendingUtf8Input.empty())
        {
            sStorage.swap(m_sPendingUtf8Input);
            sStorage.append(sBytes);
            sBytes = sStorage;
        }
        std::string sCorrected;
        std::size_t offset{}, copied{};
        bool bChanged{};
        const auto tReplaceInvalid = [&](std::size_t nConsumed)
        {
            sCorrected.append(sBytes.substr(copied, offset - copied));
            sCorrected.append("\xEF\xBF\xBD");
            offset += nConsumed;
            copied = offset;
            bChanged = true;
        };
        while (offset < sBytes.size())
        {
            const auto first = static_cast<unsigned char>(sBytes[offset]);
            if (first < 0x80)
            {
                ++offset;
                continue;
            }
            const std::size_t length = first >= 0xC2 && first <= 0xDF   ? 2
                                       : first >= 0xE0 && first <= 0xEF ? 3
                                       : first >= 0xF0 && first <= 0xF4 ? 4
                                                                        : 0;
            if (!length)
            {
                tReplaceInvalid(1);
                continue;
            }
            std::size_t nPart = 1;
            for (; nPart < length && offset + nPart < sBytes.size(); ++nPart)
            {
                const auto tNext = static_cast<unsigned char>(sBytes[offset + nPart]);
                if (tNext < 0x80 || tNext > 0xBF ||
                    (nPart == 1 && ((first == 0xE0 && tNext < 0xA0) || (first == 0xED && tNext >= 0xA0) ||
                                    (first == 0xF0 && tNext < 0x90) || (first == 0xF4 && tNext >= 0x90))))
                {
                    break;
                }
            }
            if (offset + nPart == sBytes.size() && nPart < length)
            {
                // native on_text 为 ASCII/高位首字节使用不同的 UTF-8 decoder。
                // 不完整尾部若先交给其中一个，下包续字节可能进入另一个。最多保留
                // 三字节，完整码点才进入原生解析器；不改ANSI/OSC字节与事件顺序。
                m_sPendingUtf8Input.assign(sBytes.substr(offset));
                break;
            }
            if (nPart < length)
            {
                // CAN/ESC等控制字节必须原样保留，并终止先前的非法半个字符。
                // 不能把旧尾部悬挂在原生decoder里污染取消之后的新输出。
                tReplaceInvalid(nPart);
                continue;
            }
            offset += length;
        }
        if (bChanged)
        {
            sCorrected.append(sBytes.substr(copied, offset - copied));
            sStorage.swap(sCorrected);
            return sStorage;
        }
        return sBytes.substr(0, offset);
    }

    void WriteInput(std::string_view sBytes)
    {
        if (!m_pTerminal || sBytes.empty())
        {
            return;
        }
        std::string sCompleteUtf8;
        sBytes = CompleteUtf8Input(sBytes, sCompleteUtf8);
        if (sBytes.empty())
        {
            return;
        }
        if (m_sPendingVtermInput.empty() && sBytes.find('\x1B') == std::string_view::npos)
        {
            vterm_input_write(m_pTerminal, sBytes.data(), sBytes.size());
            vterm_screen_flush_damage(m_pVtermScreen);
            UpdateLineInfo();
            return;
        }
        m_sPendingVtermInput.append(sBytes);
        std::string sFiltered;
        sFiltered.reserve(m_sPendingVtermInput.size());
        std::size_t nOffset = 0;
        while (nOffset < m_sPendingVtermInput.size())
        {
            const auto tByte = static_cast<unsigned char>(m_sPendingVtermInput[nOffset]);
            if (tByte != 0x1B)
            {
                sFiltered.push_back(m_sPendingVtermInput[nOffset++]);
                continue;
            }
            if (nOffset + 1 >= m_sPendingVtermInput.size())
            {
                break;
            }
            const auto tIntroducer = static_cast<unsigned char>(m_sPendingVtermInput[nOffset + 1]);
            if (!IsCharsetDesignationIntroducer(tIntroducer))
            {
                sFiltered.push_back(m_sPendingVtermInput[nOffset++]);
                continue;
            }
            std::size_t nFinal = nOffset + 2;
            while (nFinal < m_sPendingVtermInput.size())
            {
                const auto tCandidate = static_cast<unsigned char>(m_sPendingVtermInput[nFinal]);
                if (tCandidate < 0x20 || tCandidate > 0x2F)
                {
                    break;
                }
                ++nFinal;
            }
            if (nFinal >= m_sPendingVtermInput.size())
            {
                // Preserve a short incomplete sequence across SSH reads.
                if (m_sPendingVtermInput.size() - nOffset <= 8)
                {
                    break;
                }
                sFiltered.push_back(m_sPendingVtermInput[nOffset++]);
                continue;
            }
            const auto tFinalByte = static_cast<unsigned char>(m_sPendingVtermInput[nFinal]);
            if (tFinalByte >= 0x30 && tFinalByte <= 0x7E)
            {
                // libvterm is already forced to UTF-8. Discarding a legacy
                // designation is semantically neutral and avoids a bundled
                // libvterm fault that otherwise exposes its final 'B'.
                nOffset = nFinal + 1;
                continue;
            }
            sFiltered.push_back(m_sPendingVtermInput[nOffset++]);
        }
        m_sPendingVtermInput.erase(0, nOffset);
        if (!sFiltered.empty())
        {
            vterm_input_write(m_pTerminal, sFiltered.data(), sFiltered.size());
            vterm_screen_flush_damage(m_pVtermScreen);
            UpdateLineInfo();
        }
    }

    void UpdateLineInfo()
    {
        if (!m_pTerminal)
        {
            return;
        }
        // resize 回调执行期间 state->lineinfo 仍可能指向待替换的旧数组。
        // 只在输入或尺寸更新完整返回后读取，不能在 damage/moverect 回调中读取。
        for (std::size_t nRow = 0; nRow < m_arVisible.size(); ++nRow)
        {
            const auto *pInfo = vterm_state_get_lineinfo(vterm_obtain_state(m_pTerminal), SafeInt(nRow));
            m_arVisible[nRow].continuation = pInfo && pInfo->continuation;
        }
    }

    void Refresh(const VTermRect &tRect)
    {
        if (!m_pVtermScreen)
        {
            return;
        }
        const int nStartRow = std::clamp(tRect.start_row, 0, SafeInt(m_nRows));
        const int nEndRow = std::clamp(tRect.end_row, nStartRow, SafeInt(m_nRows));
        const int nStartCol = std::clamp(tRect.start_col, 0, SafeInt(m_nColumns));
        const int nEndCol = std::clamp(tRect.end_col, nStartCol, SafeInt(m_nColumns));
        for (int nRow = nStartRow; nRow < nEndRow; ++nRow)
        {
            bool bContinuation =
                nStartCol > 0 &&
                m_arVisible[static_cast<std::size_t>(nRow)].cells[static_cast<std::size_t>(nStartCol - 1)].width > 1;
            for (int nColumn = nStartCol; nColumn < nEndCol; ++nColumn)
            {
                VTermScreenCell tSource{};
                const VTermPos tPosition{nRow, nColumn};
                if (vterm_screen_get_cell(m_pVtermScreen, tPosition, &tSource))
                {
#ifdef SLINK_TERMINAL_MODEL_TESTS
                    ++m_nRefreshedCellCount;
#endif
                    TerminalCell tConverted = ConvertCell(tSource);
                    if (bContinuation)
                    {
                        tConverted.codepoint = 0;
                        tConverted.width = 0;
                        bContinuation = false;
                    }
                    else if (tConverted.width == 0)
                    {
                        // The preceding wide glyph may have just been
                        // overwritten by a narrow one. libvterm can retain a
                        // zero-width continuation marker in the following
                        // cell until a later full repaint; normalize that
                        // orphan to a drawable blank immediately.
                        tConverted.codepoint = U' ';
                        tConverted.width = 1;
                    }
                    else
                    {
                        bContinuation = tConverted.width > 1;
                    }
                    m_arVisible[static_cast<std::size_t>(nRow)].cells[static_cast<std::size_t>(nColumn)] = tConverted;
                }
            }
        }
    }

    void MarkRows(int nBegin, int nEnd)
    {
        nBegin = std::clamp(nBegin, 0, SafeInt(m_nRows));
        nEnd = std::clamp(nEnd, nBegin, SafeInt(m_nRows));
        for (int nRow = nBegin; nRow < nEnd; ++nRow)
        {
            m_arDirtyRows[static_cast<std::size_t>(nRow)] = 1;
        }
    }

    void QueueRefresh(int nBegin, int nEnd)
    {
        nBegin = std::clamp(nBegin, 0, SafeInt(m_nRows));
        nEnd = std::clamp(nEnd, nBegin, SafeInt(m_nRows));
        for (int nRow = nBegin; nRow < nEnd; ++nRow)
        {
            m_arPendingRefreshRows[static_cast<std::size_t>(nRow)] = 1;
        }
    }

    void FlushRefresh()
    {
        // scrollrect 在 ROW damage 模式下会逐次回调 moverect；若立即读取原生格，
        // cat 大文件每滚一行就会转换整屏。只记录最终需要同步的行，在 feed 返回前
        // 统一读取，每行最多一次；外部 screen()/光标观察仍能看到完整一致的最终屏幕。
        for (std::size_t nRow = 0; nRow < m_arPendingRefreshRows.size(); ++nRow)
        {
            if (std::exchange(m_arPendingRefreshRows[nRow], static_cast<unsigned char>(0)))
            {
                Refresh(VTermRect{SafeInt(nRow), SafeInt(nRow + 1), 0, SafeInt(m_nColumns)});
            }
        }
    }

    static int OnDamage(VTermRect tRect, void *pUser)
    {
        auto *pSelf = static_cast<Impl *>(pUser);
        pSelf->QueueRefresh(tRect.start_row, tRect.end_row);
        pSelf->MarkRows(tRect.start_row, tRect.end_row);
        return 1;
    }

    static int OnMoveRect(VTermRect tDestination, VTermRect tSource, void *pUser)
    {
        auto *pSelf = static_cast<Impl *>(pUser);
        pSelf->QueueRefresh(std::min(tSource.start_row, tDestination.start_row),
                            std::max(tSource.end_row, tDestination.end_row));
        pSelf->MarkRows(std::min(tSource.start_row, tDestination.start_row),
                        std::max(tSource.end_row, tDestination.end_row));
        return 1;
    }

    static int OnMoveCursor(VTermPos tPosition, VTermPos, int nVisible, void *pUser)
    {
        auto *pSelf = static_cast<Impl *>(pUser);
        pSelf->MarkRows(SafeInt(pSelf->m_tCursor.row), SafeInt(pSelf->m_tCursor.row) + 1);
        pSelf->m_tCursor.row = static_cast<std::size_t>(std::clamp(tPosition.row, 0, SafeInt(pSelf->m_nRows) - 1));
        pSelf->m_tCursor.column =
            static_cast<std::size_t>(std::clamp(tPosition.col, 0, SafeInt(pSelf->m_nColumns) - 1));
        pSelf->m_tCursor.visible = nVisible != 0;
        pSelf->MarkRows(SafeInt(pSelf->m_tCursor.row), SafeInt(pSelf->m_tCursor.row) + 1);
        return 1;
    }

    static int OnSetTermProp(const VTermProp tProperty, VTermValue *pValue, void *pUser)
    {
        auto *pSelf = static_cast<Impl *>(pUser);
        if (pSelf && pValue && tProperty == VTERM_PROP_CURSORVISIBLE)
        {
            pSelf->MarkRows(SafeInt(pSelf->m_tCursor.row), SafeInt(pSelf->m_tCursor.row) + 1);
            // Windows OpenSSH cmd.exe commonly hides the cursor while it
            // repaints an input line and restores it without moving it.
            // movecursor is therefore not guaranteed to run for the final
            // ESC[?25h; keep the cached visibility in sync with the terminal
            // property callback as well.
            pSelf->m_tCursor.visible = pValue->boolean != 0;
        }
        // Security-sensitive modes, OSC 52 and passive OSC 7 reports are taken from
        // TerminalBuffer's bounded parser, not applied by this callback.
        return 1;
    }

    static int OnBell(void *)
    {
        return 1;
    }

    static int OnResize(int nRows, int nColumns, void *pUser)
    {
        auto *pSelf = static_cast<Impl *>(pUser);
        pSelf->m_nRows = std::max(1, nRows);
        pSelf->m_nColumns = std::max(1, nColumns);
        pSelf->m_arVisible = MakeScreen(pSelf->m_nRows, pSelf->m_nColumns);
        pSelf->m_arDirtyRows.assign(pSelf->m_nRows, static_cast<unsigned char>(0));
        pSelf->m_arPendingRefreshRows.assign(pSelf->m_nRows, static_cast<unsigned char>(1));
        pSelf->m_bFullDamage = true;
        return 1;
    }

    static int
    OnScrollbackPush(int nColumns, const VTermScreenCell *pCells, int nContinuationLine, int nWrapped, void *pUser)
    {
        auto *pSelf = static_cast<Impl *>(pUser);
        if (!pSelf || nColumns <= 0 || !pCells)
        {
            return 1;
        }
        int nUsedColumns = nColumns;
        // 原生chars[0]==0且属性为空才是未使用列。真实输出的ASCII空格不可裁掉，
        // 否则缩放后的命令/复制文本会缺失尾部空格；颜色空白同样属于有效内容。
        while (!nWrapped && nUsedColumns > 0 && EmptyNativeCell(pCells[nUsedColumns - 1]))
        {
            --nUsedColumns;
        }
        TerminalLine tLine;
        tLine.continuation = nContinuationLine != 0;
        tLine.wrapped = nWrapped != 0;
        tLine.cells.reserve(static_cast<std::size_t>(nUsedColumns));
        bool bContinuation = false;
        for (int nColumn = 0; nColumn < nUsedColumns; ++nColumn)
        {
            auto tConverted = ConvertCell(pCells[nColumn]);
            // 回滚行与可见屏幕使用相同的宽字符尾格模型，避免中文历史夹入伪空格。
            if (bContinuation)
            {
                tConverted.codepoint = 0;
                tConverted.width = 0;
                bContinuation = false;
            }
            else if (tConverted.width == 0)
            {
                tConverted.codepoint = U' ';
                tConverted.width = 1;
            }
            else
            {
                bContinuation = tConverted.width > 1;
            }
            tLine.cells.push_back(tConverted);
        }
        pSelf->m_tFallback.push_scrollback_line(std::move(tLine));
        pSelf->m_bFullDamage = true;
        return 1;
    }

    static int OnScrollbackPop(int nColumns, VTermScreenCell *pCells, int *pContinuation, void *pUser) noexcept
    {
        auto *pSelf = static_cast<Impl *>(pUser);
        TerminalLine tLine;
        if (!pSelf || nColumns <= 0 || !pCells ||
            !pSelf->m_tFallback.pop_scrollback_line(static_cast<std::size_t>(nColumns), tLine))
        {
            return 0;
        }
        *pContinuation = tLine.continuation;
        // 已从历史移除后不能再为可写访问展开整行；只读解码不分配，也不会抛穿C回调。
        const auto &tReadCells = std::as_const(tLine.cells);
        // 每个返回格必须有正步长，包括空格；库内按width递增，不能留下零宽死循环。
        for (int nCol = 0; nCol < nColumns; ++nCol)
        {
            pCells[nCol] =
                static_cast<std::size_t>(nCol) < tReadCells.size() ? NativeCell(tReadCells[nCol]) : BlankNativeCell();
        }
        pSelf->m_bFullDamage = true;
        return 1;
    }

    static VTermScreenCell BlankNativeCell()
    {
        VTermScreenCell tCell{};
        tCell.width = 1;
        tCell.fg.type = VTERM_COLOR_DEFAULT_FG;
        tCell.bg.type = VTERM_COLOR_DEFAULT_BG;
        return tCell;
    }

    static VTermScreenCell NativeCell(const TerminalCell &tSource)
    {
        auto tCell = BlankNativeCell();
        tCell.chars[0] = tSource.codepoint;
        tCell.width = static_cast<char>(std::max<int>(1, tSource.width));
        tCell.attrs.bold = tSource.attributes.bold;
        tCell.attrs.italic = tSource.attributes.italic;
        tCell.attrs.underline = tSource.attributes.underline;
        tCell.attrs.reverse = tSource.attributes.inverse;
        tCell.attrs.strike = tSource.attributes.strike;
        const auto tColor = [](const TerminalColor &tSource, VTermColor &tTarget)
        {
            if (tSource.kind == TerminalColor::Kind::Indexed)
            {
                vterm_color_indexed(&tTarget, tSource.index);
            }
            else if (tSource.kind == TerminalColor::Kind::Rgb)
            {
                vterm_color_rgb(&tTarget, tSource.red, tSource.green, tSource.blue);
            }
        };
        tColor(tSource.attributes.foreground, tCell.fg);
        tColor(tSource.attributes.background, tCell.bg);
        return tCell;
    }

    static bool EmptyNativeCell(const VTermScreenCell &tCell)
    {
        return !tCell.chars[0] && VTERM_COLOR_IS_DEFAULT_FG(&tCell.fg) && VTERM_COLOR_IS_DEFAULT_BG(&tCell.bg) &&
               !tCell.attrs.bold && !tCell.attrs.underline && !tCell.attrs.italic && !tCell.attrs.reverse &&
               !tCell.attrs.strike && !tCell.attrs.blink;
    }

    // 主屏和应用历史一起重排，避免先把长行整组挤入历史、随后又因没有空余行而无法回填。
    // 流式输出只缓存一屏原生格；更早的行立即压缩为有界历史，不复制整份历史为原生格。
    static int OnReflowPrimary(VTermScreenReflow *pRequest, void *pUser) noexcept
    {
        auto &tSelf = *static_cast<Impl *>(pUser);
        try
        {
            auto &tR = *pRequest;
            struct TRow
            {
                std::vector<VTermScreenCell> m_arCells;
                int m_nUsed{};
                bool m_bContinuation{};
                bool m_bPadding{};
            };
            const auto tBlank = BlankNativeCell();
            std::deque<TRow> arVisible;
            std::deque<TerminalLine> arHistory;
            std::size_t history_bytes = 0, history_records = 0, emitted_rows = 0;
            const auto tBudget = tSelf.m_tFallback.scrollback_byte_limit();
            TRow tRow{std::vector<VTermScreenCell>(tR.cols, tBlank)};
            bool started = false, cursor_found = false;
            std::size_t nCursorRow = 0;
            int cursor_col = 0, cursor_phantom = 0;
            const auto tMarkCursor = [&]
            {
                cursor_found = true;
                nCursorRow = emitted_rows;
                cursor_col = std::min(tRow.m_nUsed, tR.cols - 1);
                cursor_phantom = tRow.m_nUsed == tR.cols;
            };
            const auto tFinish = [&](bool bWrapped)
            {
                arVisible.push_back(std::move(tRow));
                ++emitted_rows;
                if (arVisible.size() > static_cast<std::size_t>(tR.rows))
                {
                    const auto &tOldest = arVisible.front();
                    if (tBudget)
                    {
                        TerminalLine tLine;
                        tLine.continuation = tOldest.m_bContinuation;
                        // 下一行的continuation才是软折行边界，中文补位不进入历史文本。
                        tLine.wrapped = arVisible[1].m_bContinuation;
                        tLine.cells.reserve(tOldest.m_nUsed);
                        bool bTail = false;
                        for (int nCol = 0; nCol < tOldest.m_nUsed; ++nCol)
                        {
                            auto tConverted = ConvertCell(tOldest.m_arCells[nCol]);
                            if (bTail)
                            {
                                tConverted.codepoint = 0;
                                tConverted.width = 0;
                                bTail = false;
                            }
                            else
                            {
                                bTail = tConverted.width == 2;
                            }
                            tLine.cells.push_back(tConverted);
                        }
                        // 重排输出逐行压缩，不能为整个旧回滚区再常驻一份展开单元格。
                        tLine.cells.CompactForHistory();
                        history_bytes += sizeof(TerminalLine) + tLine.cells.storage_bytes();
                        if (arHistory.empty() || !tLine.continuation)
                        {
                            ++history_records;
                        }
                        arHistory.push_back(std::move(tLine));
                        while (!arHistory.empty() &&
                               (history_records > TerminalBuffer::kMaximumScrollbackLines || history_bytes > tBudget))
                        {
                            history_bytes -= sizeof(TerminalLine) + arHistory.front().cells.storage_bytes();
                            if (arHistory.size() == 1 || !arHistory[1].continuation)
                            {
                                --history_records;
                            }
                            arHistory.pop_front();
                        }
                    }
                    arVisible.pop_front();
                }
                tRow = TRow{std::vector<VTermScreenCell>(tR.cols, tBlank), 0, bWrapped};
            };
            // 每个源行都保留显式空格，只有未使用的格和宽字符折行补位不计入逻辑长度。
            const auto tSourceRow = [&](int nUsed, bool bContinuation, auto tGetCell, int nAnchor)
            {
                if (started && !bContinuation)
                {
                    tFinish(false);
                }
                if (!started)
                {
                    started = true;
                    tRow.m_bContinuation = bContinuation;
                }
                int nCol = 0;
                while (nCol < nUsed)
                {
                    auto tCell = tGetCell(nCol);
                    if (tCell.chars[0] == UINT32_MAX)
                    {
                        ++nCol;
                        continue;
                    }
                    const int nWidth = std::clamp<int>(tCell.width, 1, std::min(2, tR.cols));
                    if (tRow.m_nUsed + nWidth > tR.cols)
                    {
                        tRow.m_bPadding = tRow.m_nUsed < tR.cols;
                        tFinish(true);
                    }
                    if (nAnchor >= nCol && nAnchor < nCol + nWidth)
                    {
                        tMarkCursor();
                        cursor_col += nAnchor - nCol;
                    }
                    tCell.width = static_cast<char>(nWidth);
                    tRow.m_arCells[tRow.m_nUsed++] = tCell;
                    if (nWidth == 2)
                    {
                        auto tTail = tCell;
                        tTail.chars[0] = UINT32_MAX;
                        tTail.chars[1] = 0;
                        tTail.width = 1;
                        tRow.m_arCells[tRow.m_nUsed++] = tTail;
                    }
                    nCol += std::max<int>(1, tCell.width);
                }
                if (nAnchor >= nUsed)
                {
                    // 光标可由Tab/CSI移入未写入的空白列，空白偏移也必须跨行重排。
                    while (nAnchor > nUsed)
                    {
                        if (tRow.m_nUsed == tR.cols)
                        {
                            tFinish(true);
                        }
                        ++tRow.m_nUsed;
                        --nAnchor;
                    }
                    tMarkCursor();
                }
            };
            for (const auto &tLine : tSelf.m_tFallback.scrollback())
            {
                int nUsed = SafeInt(tLine.cells.size());
                while (nUsed > 0 && !tLine.wrapped && tLine.cells[nUsed - 1].codepoint == 0 &&
                       tLine.cells[nUsed - 1].attributes == CellAttributes{})
                {
                    --nUsed;
                }
                tSourceRow(
                    nUsed,
                    tLine.continuation,
                    [&](int nCol)
                    {
                        return NativeCell(tLine.cells[nCol]);
                    },
                    -1);
            }
            int nLast = std::clamp(tR.cursor.row, 0, tR.old_rows - 1);
            for (int nLine = nLast + 1; nLine < tR.old_rows; ++nLine)
            {
                for (int nCol = 0; nCol < tR.old_cols; ++nCol)
                {
                    if (!EmptyNativeCell(tR.old_cells[nLine * tR.old_cols + nCol]))
                    {
                        nLast = nLine;
                        break;
                    }
                }
            }
            for (int nLine = 0; nLine <= nLast; ++nLine)
            {
                const auto *pCells = tR.old_cells + nLine * tR.old_cols;
                const bool bContinuation = tR.old_lineinfo && tR.old_lineinfo[nLine].continuation;
                const bool bWrapped =
                    nLine + 1 < tR.old_rows && tR.old_lineinfo && tR.old_lineinfo[nLine + 1].continuation;
                const bool bPadding = tR.old_lineinfo && tR.old_lineinfo[nLine].reflow_padding &&
                                      EmptyNativeCell(pCells[tR.old_cols - 1]);
                int nUsed = tR.old_cols - (bPadding ? 1 : 0);
                if (!bWrapped)
                {
                    while (nUsed && EmptyNativeCell(pCells[nUsed - 1]))
                    {
                        --nUsed;
                    }
                }
                const int nAnchor = nLine == tR.cursor.row ? tR.cursor.col + tR.cursor_phantom : -1;
                tSourceRow(
                    nUsed,
                    bContinuation,
                    [&](int nCol)
                    {
                        return pCells[nCol];
                    },
                    nAnchor);
            }
            tFinish(false);
            std::fill(tR.cells, tR.cells + tR.rows * tR.cols, tBlank);
            std::fill(tR.lineinfo, tR.lineinfo + tR.rows, VTermLineInfo{});
            int nLine = 0;
            for (const auto &tOutput : arVisible)
            {
                std::copy(tOutput.m_arCells.begin(), tOutput.m_arCells.end(), tR.cells + nLine * tR.cols);
                tR.lineinfo[nLine].continuation = tOutput.m_bContinuation;
                tR.lineinfo[nLine].reflow_padding = tOutput.m_bPadding;
                ++nLine;
            }
            const auto tScreenStart = emitted_rows - arVisible.size();
            tR.cursor.row =
                cursor_found && nCursorRow >= tScreenStart ? static_cast<int>(nCursorRow - tScreenStart) : 0;
            tR.cursor.row = std::clamp(tR.cursor.row, 0, tR.rows - 1);
            tR.cursor.col = std::clamp(cursor_col, 0, tR.cols - 1);
            tR.cursor_phantom = cursor_phantom;
            tSelf.m_tFallback.replace_scrollback(std::move(arHistory));
            return 1;
        }
        catch (...)
        {
            // 分配失败不提交历史；原有VT路径仍可保留旧屏幕，异常不能穿过C回调。
            return 0;
        }
    }
};

LibVTermAdapter::LibVTermAdapter(std::size_t nRows, std::size_t nColumns)
    : m_pImpl(std::make_unique<Impl>(nRows, nColumns))
{
}
LibVTermAdapter::~LibVTermAdapter() = default;
LibVTermAdapter::LibVTermAdapter(LibVTermAdapter &&) noexcept = default;
LibVTermAdapter &LibVTermAdapter::operator=(LibVTermAdapter &&) noexcept = default;

void LibVTermAdapter::feed(std::string_view sBytes)
{
    // The fallback pass retains bounded scrollback and rejects dangerous
    // controls. libvterm remains authoritative for the visible screen.
    m_pImpl->m_tFallback.feed(sBytes);
    if (m_pImpl->m_pTerminal)
    {
        m_pImpl->WriteInput(sBytes);
        m_pImpl->FlushRefresh();
    }
    else
    {
        m_pImpl->m_bFullDamage = true;
    }
}

void LibVTermAdapter::discard_incomplete_text() noexcept
{
    // WriteInput只向native提交完整UTF-8码点，因此无需重置libvterm，也不能用CAN
    // 吞掉合法的未完ANSI串。旧字符仅可能在这两个有界解码尾部中。
    m_pImpl->m_sPendingUtf8Input.clear();
    m_pImpl->m_tFallback.discard_incomplete_text();
}

std::string LibVTermAdapter::take_output()
{
    if (!m_pImpl->m_pTerminal)
    {
        return {};
    }
    constexpr std::size_t nKMaximumResponseBytes = 64U * 1024U;
    std::string sOutput;
    sOutput.reserve((std::min)(vterm_output_get_buffer_current(m_pImpl->m_pTerminal), nKMaximumResponseBytes));
    char chBuffer[4096]{};
    while (sOutput.size() < nKMaximumResponseBytes)
    {
        const std::size_t nAvailable = nKMaximumResponseBytes - sOutput.size();
        const std::size_t nCount =
            vterm_output_read(m_pImpl->m_pTerminal, chBuffer, (std::min)(nAvailable, sizeof(chBuffer)));
        if (nCount == 0)
        {
            break;
        }
        sOutput.append(chBuffer, nCount);
    }
    return sOutput;
}

void LibVTermAdapter::resize(std::size_t nRows, std::size_t nColumns)
{
    nRows = std::max<std::size_t>(1, nRows);
    nColumns = std::max<std::size_t>(1, nColumns);
    if (m_pImpl->m_pTerminal)
    {
        m_pImpl->m_bFullDamage = true;
        vterm_set_size(m_pImpl->m_pTerminal, Impl::SafeInt(nRows), Impl::SafeInt(nColumns));
        vterm_screen_flush_damage(m_pImpl->m_pVtermScreen);
        m_pImpl->QueueRefresh(0, Impl::SafeInt(nRows));
        m_pImpl->FlushRefresh();
        m_pImpl->UpdateLineInfo();
    }
    else
    {
        m_pImpl->m_tFallback.resize(nRows, nColumns);
        m_pImpl->m_bFullDamage = true;
    }
}

void LibVTermAdapter::synchronize_cursor_row()
{
    if (!m_pImpl->m_pVtermScreen || m_pImpl->m_nRows == 0 || m_pImpl->m_nColumns == 0)
    {
        return;
    }
    const int nRow = static_cast<int>(std::min(m_pImpl->m_tCursor.row, m_pImpl->m_nRows - 1));
    m_pImpl->Refresh(VTermRect{nRow, nRow + 1, 0, Impl::SafeInt(m_pImpl->m_nColumns)});
    m_pImpl->MarkRows(nRow, nRow + 1);
}

TerminalDamage LibVTermAdapter::take_damage()
{
    TerminalDamage tResult;
    tResult.full = std::exchange(m_pImpl->m_bFullDamage, false);
    if (!tResult.full)
    {
        for (std::size_t nRow = 0; nRow < m_pImpl->m_arDirtyRows.size(); ++nRow)
        {
            if (m_pImpl->m_arDirtyRows[nRow])
            {
                tResult.rows.push_back(nRow);
            }
        }
    }
    std::fill(m_pImpl->m_arDirtyRows.begin(), m_pImpl->m_arDirtyRows.end(), static_cast<unsigned char>(0));
    return tResult;
}

void LibVTermAdapter::set_event_callback(TerminalEventCallback tCallback)
{
    m_pImpl->m_tFallback.set_event_callback(std::move(tCallback));
}
void LibVTermAdapter::set_scrollback_byte_limit(const std::size_t nBytes)
{
    m_pImpl->m_tFallback.set_scrollback_byte_limit(nBytes);
}

std::size_t LibVTermAdapter::rows() const noexcept
{
    return m_pImpl->m_nRows;
}

std::size_t LibVTermAdapter::columns() const noexcept
{
    return m_pImpl->m_nColumns;
}

const std::vector<TerminalLine> &LibVTermAdapter::screen() const noexcept
{
    return m_pImpl->m_pTerminal ? m_pImpl->m_arVisible : m_pImpl->m_tFallback.screen();
}

CursorPosition LibVTermAdapter::cursor() const noexcept
{
    return m_pImpl->m_pTerminal ? m_pImpl->m_tCursor : m_pImpl->m_tFallback.cursor();
}

const TerminalBuffer &LibVTermAdapter::fallback_state() const noexcept
{
    return m_pImpl->m_tFallback;
}

#ifdef SLINK_TERMINAL_MODEL_TESTS
bool LibVTermAdapter::pop_native_history_for_tests(std::size_t nColumns, void *pCells, int &nContinuation) noexcept
{
    return Impl::OnScrollbackPop(
               Impl::SafeInt(nColumns), static_cast<VTermScreenCell *>(pCells), &nContinuation, m_pImpl.get()) != 0;
}

std::size_t LibVTermAdapter::take_refreshed_cell_count_for_tests() noexcept
{
    return std::exchange(m_pImpl->m_nRefreshedCellCount, std::size_t{});
}
#endif

} // namespace SLink::terminal

#endif
