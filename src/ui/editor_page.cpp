#include "core/logging.hpp"
// 远程编辑页面实现：文件卡片列表、文档标签、Scintilla 宿主、状态栏和
// 分隔条均只维护 UI 状态，远程 I/O 通过 EditorController 回调执行。
#include "editor/gb2312_codec.hpp"
#include "find_bar.hpp"
#include "ui/editor_page.hpp"

#include "ui/file_icon_provider.hpp"
#include "ui/local_shortcut.hpp"
#include "ui/retained_ui.hpp"
#include "ui/selector_control.hpp"
#include "ui/table_control.hpp"
#include "ui/terminal_tab_viewport.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <commctrl.h>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <numeric>
#include <string_view>
#include <utility>
#include <windowsx.h>

namespace SLink::ui
{
namespace
{

#ifndef WM_DPICHANGED_AFTERPARENT
#define WM_DPICHANGED_AFTERPARENT 0x02E3
#endif

constexpr wchar_t chKEditorPageClass[] = L"SLink.EditorPage";
constexpr wchar_t chKChangesViewClass[] = L"SLink.EditorChanges";

struct ChangesViewContext
{
    HWND m_hEditor{};
    HWND m_hHorizontal{}, m_tVertical{};
    HMODULE m_hModule{};
    bool m_bWindowOwned{};
    std::string m_sReport;
    struct TScrollMetrics
    {
        int m_nMaximum{};
        int m_tPosition{};
        int m_tLength{};
        int m_nThumbStart{};
        int m_nThumbLength{};
    };
    int m_nDragOffset{};
    HWND m_hDragging{};
    std::size_t m_nMaximumColumns{};
    LRESULT m_nMeasuredCellWidth{};
    LRESULT m_nMeasuredTabWidth{};
    UINT m_nMeasuredDpi{};
    bool m_bUpdatingScrollbars{};
    void RefreshScrollWidth()
    {
        if (!m_hEditor || !m_hHorizontal)
        {
            return;
        }
        const auto tCell =
            std::max<LRESULT>(1, SendMessageA(m_hEditor, 2276 /* TEXTWIDTH */, 32, reinterpret_cast<LPARAM>("M")));
        const auto tDpi = detail::WindowDpi(m_hEditor);
        const auto tTab = SendMessageW(m_hEditor, 2121 /* GETTABWIDTH */, 0, 0);
        const bool bFontChanged =
            tCell != m_nMeasuredCellWidth || tDpi != m_nMeasuredDpi || tTab != m_nMeasuredTabWidth;
        const auto tLimit = static_cast<LRESULT>((std::numeric_limits<int>::max)());
        auto tWidth = bFontChanged
                          ? std::min<LRESULT>(
                                tLimit, static_cast<LRESULT>(m_nMaximumColumns) * tCell + detail::ScaleForDpi(24, tDpi))
                          : SendMessageW(m_hEditor, 2275 /* GETSCROLLWIDTH */, 0, 0);
        // 仅测量已可见行的真实排版位置，修正字体回退等宽度差异；不在 UI 线程遍历
        // 十万行重新排版。预估宽度覆盖未显示行，滚动到新行时再扩大真实范围。
        const auto first = SendMessageW(m_hEditor, 2152 /* GETFIRSTVISIBLELINE */, 0, 0);
        const auto tLast = std::min<LRESULT>(
            SendMessageW(m_hEditor, 2154 /* GETLINECOUNT */, 0, 0),
            first + std::max<LRESULT>(1, SendMessageW(m_hEditor, 2370 /* LINESONSCREEN */, 0, 0)) + 1);
        const auto tOffset = SendMessageW(m_hEditor, 2398 /* GETXOFFSET */, 0, 0);
        for (auto tLine = first; tLine < tLast; ++tLine)
        {
            const auto tEnd = SendMessageW(m_hEditor, 2136 /* GETLINEENDPOSITION */, tLine, 0);
            tWidth = std::max(tWidth,
                              std::min<LRESULT>(tLimit,
                                                SendMessageW(m_hEditor, 2164 /* POINTXFROMPOSITION */, 0, tEnd) +
                                                    tOffset + detail::ScaleForDpi(12, tDpi)));
        }
        m_nMeasuredCellWidth = tCell;
        m_nMeasuredTabWidth = tTab;
        m_nMeasuredDpi = tDpi;
        if (tWidth != SendMessageW(m_hEditor, 2275, 0, 0))
        {
            SendMessageW(m_hEditor, 2274 /* SETSCROLLWIDTH */, tWidth, 0);
        }
    }
    TScrollMetrics Metrics(HWND hBar) const
    {
        const bool bAcross = hBar == m_hHorizontal;
        RECT tRc{};
        GetClientRect(hBar, &tRc);
        RECT tBody{};
        GetClientRect(m_hEditor, &tBody);
        TScrollMetrics tM;
        tM.m_tLength = std::max(1L, bAcross ? tRc.right : tRc.bottom);
        const int nPage = bAcross
                              ? std::max(1L, tBody.right - detail::ScaleForDpi(24, detail::WindowDpi(m_hEditor)))
                              : std::max(1, static_cast<int>(SendMessageW(m_hEditor, 2370 /* LINESONSCREEN */, 0, 0)));
        const int nTotal =
            std::max(nPage,
                     static_cast<int>(
                         SendMessageW(m_hEditor, bAcross ? 2275 /* GETSCROLLWIDTH */ : 2154 /* GETLINECOUNT */, 0, 0)));
        tM.m_nMaximum = nTotal - nPage;
        tM.m_tPosition =
            std::clamp(static_cast<int>(SendMessageW(
                           m_hEditor, bAcross ? 2398 /* GETXOFFSET */ : 2152 /* GETFIRSTVISIBLELINE */, 0, 0)),
                       0,
                       tM.m_nMaximum);
        tM.m_nThumbLength = std::clamp(MulDiv(tM.m_tLength, nPage, nTotal),
                                       std::min(tM.m_tLength, detail::ScaleForDpi(20, detail::WindowDpi(m_hEditor))),
                                       tM.m_tLength);
        tM.m_nThumbStart =
            tM.m_nMaximum > 0 ? MulDiv(tM.m_tLength - tM.m_nThumbLength, tM.m_tPosition, tM.m_nMaximum) : 0;
        return tM;
    }
    void UpdateScrollbars()
    {
        if (m_bUpdatingScrollbars)
        {
            return;
        }
        m_bUpdatingScrollbars = true;
        RefreshScrollWidth();
        for (auto tBar : {m_hHorizontal, m_tVertical})
        {
            if (!tBar)
            {
                continue;
            }
            ShowWindow(tBar, Metrics(tBar).m_nMaximum > 0 ? SW_SHOWNOACTIVATE : SW_HIDE);
            InvalidateRect(tBar, nullptr, FALSE);
        }
        m_bUpdatingScrollbars = false;
    }
    void ScrollTo(HWND hBar, int nCoordinate)
    {
        const auto tM = Metrics(hBar);
        const auto tValue =
            MulDiv(std::clamp(nCoordinate - m_nDragOffset, 0, std::max(0, tM.m_tLength - tM.m_nThumbLength)),
                   tM.m_nMaximum,
                   std::max(1, tM.m_tLength - tM.m_nThumbLength));
        SendMessageW(
            m_hEditor, hBar == m_hHorizontal ? 2397 /* SETXOFFSET */ : 2613 /* SETFIRSTVISIBLELINE */, tValue, 0);
        UpdateScrollbars();
    }
    void Layout(HWND hView)
    {
        RECT tRc{};
        GetClientRect(hView, &tRc);
        const auto tDpi = detail::WindowDpi(hView);
        const int nSize = detail::ScaleForDpi(8, tDpi);
        const int nPad =
            std::min<int>(detail::ScaleForDpi(12, tDpi), std::max<LONG>(0, std::min(tRc.right, tRc.bottom) / 4));
        const int nWidth = std::max(0L, tRc.right - nPad * 2 - nSize);
        const int nHeight = std::max(0L, tRc.bottom - nPad * 2 - nSize);
        MoveWindow(m_hEditor, nPad, nPad, nWidth, nHeight, TRUE);
        detail::SetRoundedControlRegion(m_hEditor, nWidth, nHeight, detail::ScaleForDpi(8, tDpi));
        MoveWindow(m_hHorizontal, nPad, nPad + nHeight, nWidth, nSize, TRUE);
        MoveWindow(m_tVertical, nPad + nWidth, nPad, nSize, nHeight, TRUE);
        SendMessageW(m_hEditor, 2155 /* SETMARGINLEFT */, 0, detail::ScaleForDpi(12, tDpi));
        UpdateScrollbars();
        InvalidateRect(hView, nullptr, FALSE);
    }
    static LRESULT CALLBACK
    ScrollProc(HWND hWindow, UINT nMessage, WPARAM nWp, LPARAM nLp, UINT_PTR tId, DWORD_PTR tValue)
    {
        auto *pSelf = reinterpret_cast<ChangesViewContext *>(tValue);
        const bool bAcross = hWindow == pSelf->m_hHorizontal;
        if (nMessage == WM_PAINT || nMessage == WM_PRINTCLIENT)
        {
            PAINTSTRUCT tPaint{};
            const auto tDc = nMessage == WM_PAINT ? BeginPaint(hWindow, &tPaint) : reinterpret_cast<HDC>(nWp);
            RECT tRc{};
            GetClientRect(hWindow, &tRc);
            const auto tBackground = CreateSolidBrush(theme::TerminalBackgroundColor());
            FillRect(tDc, &tRc, tBackground);
            DeleteObject(tBackground);
            const auto tM = pSelf->Metrics(hWindow);
            RECT tThumb = bAcross
                              ? RECT{tM.m_nThumbStart + 1, 1, tM.m_nThumbStart + tM.m_nThumbLength - 1, tRc.bottom - 1}
                              : RECT{1, tM.m_nThumbStart + 1, tRc.right - 1, tM.m_nThumbStart + tM.m_nThumbLength - 1};
            const auto tFill = CreateSolidBrush(theme::IsDark() ? RGB(80, 83, 89) : RGB(164, 169, 178));
            const auto tPreviousBrush = SelectObject(tDc, tFill);
            const auto tPreviousPen = SelectObject(tDc, GetStockObject(NULL_PEN));
            RoundRect(tDc, tThumb.left, tThumb.top, tThumb.right, tThumb.bottom, 6, 6);
            SelectObject(tDc, tPreviousPen);
            SelectObject(tDc, tPreviousBrush);
            DeleteObject(tFill);
            if (nMessage == WM_PAINT)
            {
                EndPaint(hWindow, &tPaint);
            }
            return 0;
        }
        if (nMessage == WM_ERASEBKGND)
        {
            return 1;
        }
        if (nMessage == WM_LBUTTONDOWN)
        {
            const auto tM = pSelf->Metrics(hWindow);
            const int nCoordinate = bAcross ? GET_X_LPARAM(nLp) : GET_Y_LPARAM(nLp);
            pSelf->m_nDragOffset = nCoordinate >= tM.m_nThumbStart && nCoordinate < tM.m_nThumbStart + tM.m_nThumbLength
                                       ? nCoordinate - tM.m_nThumbStart
                                       : tM.m_nThumbLength / 2;
            pSelf->m_hDragging = hWindow;
            SetCapture(hWindow);
            pSelf->ScrollTo(hWindow, nCoordinate);
            return 0;
        }
        if (nMessage == WM_MOUSEMOVE && GetCapture() == hWindow && pSelf->m_hDragging == hWindow)
        {
            pSelf->ScrollTo(hWindow, bAcross ? GET_X_LPARAM(nLp) : GET_Y_LPARAM(nLp));
            return 0;
        }
        if (nMessage == WM_LBUTTONUP && GetCapture() == hWindow)
        {
            ReleaseCapture();
            return 0;
        }
        if (nMessage == WM_CAPTURECHANGED)
        {
            pSelf->m_hDragging = nullptr;
        }
        if (nMessage == WM_MOUSEWHEEL)
        {
            SendMessageW(pSelf->m_hEditor, nMessage, nWp, nLp);
            return 0;
        }
        if (nMessage == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hWindow, ScrollProc, tId);
        }
        return DefSubclassProc(hWindow, nMessage, nWp, nLp);
    }
    static LRESULT CALLBACK
    EditorProc(HWND hEditor, UINT nMessage, WPARAM nWp, LPARAM nLp, UINT_PTR tId, DWORD_PTR tValue)
    {
        auto *pSelf = reinterpret_cast<ChangesViewContext *>(tValue);
        if (nMessage == WM_MOUSEHWHEEL)
        {
            const auto tM = pSelf->Metrics(pSelf->m_hHorizontal);
            SendMessageW(hEditor,
                         2397,
                         std::clamp(tM.m_tPosition + MulDiv(GET_WHEEL_DELTA_WPARAM(nWp),
                                                            detail::ScaleForDpi(48, detail::WindowDpi(hEditor)),
                                                            WHEEL_DELTA),
                                    0,
                                    tM.m_nMaximum),
                         0);
            pSelf->UpdateScrollbars();
            return 0;
        }
        if (nMessage == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hEditor, EditorProc, tId);
        }
        return DefSubclassProc(hEditor, nMessage, nWp, nLp);
    }
    ~ChangesViewContext()
    {
        if (m_hModule)
        {
            FreeLibrary(m_hModule);
        }
    }
};

LRESULT CALLBACK ChangesViewProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    auto *pState = reinterpret_cast<ChangesViewContext *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
    if (nMessage == WM_NCCREATE)
    {
        pState = static_cast<ChangesViewContext *>(reinterpret_cast<CREATESTRUCTW *>(nLparam)->lpCreateParams);
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
    }
    if (!pState)
    {
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
    if (nMessage == WM_CREATE)
    {
        pState->m_hEditor = CreateWindowExW(0,
                                            L"Scintilla",
                                            L"",
                                            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                            0,
                                            0,
                                            0,
                                            0,
                                            hWindow,
                                            reinterpret_cast<HMENU>(1),
                                            GetModuleHandleW(nullptr),
                                            nullptr);
        if (!pState->m_hEditor)
        {
            return -1;
        }
        SetWindowSubclass(pState->m_hEditor, ChangesViewContext::EditorProc, 1, reinterpret_cast<DWORD_PTR>(pState));
        const auto tControl = pState->m_hEditor;
        SendMessageW(tControl, 2037 /* SETCODEPAGE */, 65001, 0);
        SendMessageA(tControl, 2056 /* STYLESETFONT */, 32, reinterpret_cast<LPARAM>("Consolas"));
        SendMessageW(tControl, 2055 /* STYLESETSIZE */, 32, 11);
        SendMessageW(tControl, 2051 /* STYLESETFORE */, 32, theme::kTextColor);
        SendMessageW(tControl, 2052 /* STYLESETBACK */, 32, theme::TerminalBackgroundColor());
        SendMessageW(tControl, 2050 /* STYLECLEARALL */, 0, 0);
        SendMessageW(tControl, 2051, 1, theme::IsDark() ? RGB(239, 142, 142) : RGB(166, 40, 40));
        SendMessageW(tControl, 2051, 2, theme::IsDark() ? RGB(147, 207, 155) : RGB(31, 115, 48));
        for (int nMargin = 0; nMargin < 5; ++nMargin)
        {
            SendMessageW(tControl, 2242 /* SETMARGINWIDTHN */, nMargin, 0);
        }
        SendMessageW(tControl, 2155 /* SETMARGINLEFT */, 0, detail::ScaleForDpi(12, detail::WindowDpi(hWindow)));
        SendMessageA(tControl, 2181 /* SETTEXT */, 0, reinterpret_cast<LPARAM>(pState->m_sReport.c_str()));
        std::size_t nStart = 0;
        const auto tTabWidth = std::max<LRESULT>(1, SendMessageW(tControl, 2121 /* GETTABWIDTH */, 0, 0));
        while (nStart < pState->m_sReport.size())
        {
            const auto tNewline = pState->m_sReport.find('\n', nStart);
            const auto tEnd = tNewline == std::string::npos ? pState->m_sReport.size() : tNewline + 1;
            const int nStyle = pState->m_sReport[nStart] == '-' ? 1 : pState->m_sReport[nStart] == '+' ? 2 : 0;
            SendMessageW(tControl, 2032 /* STARTSTYLING */, nStart, 0);
            SendMessageW(tControl, 2033 /* SETSTYLING */, tEnd - nStart, nStyle);
            std::size_t nColumns = 0;
            for (auto tAt = nStart; tAt < tEnd; ++tAt)
            {
                const auto tByte = static_cast<unsigned char>(pState->m_sReport[tAt]);
                if (tByte == '\t')
                {
                    nColumns += static_cast<std::size_t>(tTabWidth) - nColumns % static_cast<std::size_t>(tTabWidth);
                }
                else if (tByte != '\r' && tByte != '\n' && (tByte & 0xc0U) != 0x80U)
                {
                    nColumns += tByte < 0x80U ? 1 : 2;
                }
            }
            pState->m_nMaximumColumns = std::max(pState->m_nMaximumColumns, nColumns);
            nStart = tEnd;
        }
        SendMessageW(tControl, 2075 /* EMPTYUNDOBUFFER */, 0, 0);
        SendMessageW(tControl, 2171 /* SETREADONLY */, TRUE, 0);
        // 改动快照与主编辑区一样禁用系统滚动条，避免底部/右侧留下白色非客户区。
        SendMessageW(tControl, 2130 /* SETHSCROLLBAR */, FALSE, 0);
        SendMessageW(tControl, 2280 /* SETVSCROLLBAR */, FALSE, 0);
        // 隐藏原生横条后控件不会总是自动跟踪宽度，预估最宽行以保留横向浏览能力。
        const auto tCellWidth =
            std::max<LRESULT>(1, SendMessageA(tControl, 2276 /* TEXTWIDTH */, 32, reinterpret_cast<LPARAM>("M")));
        SendMessageW(tControl,
                     2274 /* SETSCROLLWIDTH */,
                     std::max<std::size_t>(1,
                                           pState->m_nMaximumColumns * static_cast<std::size_t>(tCellWidth) +
                                               detail::ScaleForDpi(24, detail::WindowDpi(hWindow))),
                     0);
        SendMessageW(tControl, 2516 /* SETSCROLLWIDTHTRACKING */, TRUE, 0);
        for (int nId : {2, 3})
        {
            const auto tBar = CreateWindowExW(0,
                                              L"STATIC",
                                              L"",
                                              WS_CHILD | WS_CLIPSIBLINGS,
                                              0,
                                              0,
                                              0,
                                              0,
                                              hWindow,
                                              reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                                              GetModuleHandleW(nullptr),
                                              nullptr);
            if (!tBar)
            {
                return -1;
            }
            (nId == 2 ? pState->m_hHorizontal : pState->m_tVertical) = tBar;
            SetWindowSubclass(tBar, ChangesViewContext::ScrollProc, nId, reinterpret_cast<DWORD_PTR>(pState));
        }
        std::string{}.swap(pState->m_sReport);
        detail::ApplyPopupWindowTheme(hWindow);
        return 0;
    }
    if (nMessage == WM_SIZE)
    {
        pState->Layout(hWindow);
        return 0;
    }
    if (nMessage == WM_DPICHANGED)
    {
        const auto *pBounds = reinterpret_cast<RECT *>(nLparam);
        SetWindowPos(hWindow,
                     nullptr,
                     pBounds->left,
                     pBounds->top,
                     pBounds->right - pBounds->left,
                     pBounds->bottom - pBounds->top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        pState->m_nMeasuredDpi = 0;
        pState->Layout(hWindow);
        return 0;
    }
    if (nMessage == WM_NOTIFY && reinterpret_cast<NMHDR *>(nLparam)->hwndFrom == pState->m_hEditor)
    {
        pState->UpdateScrollbars();
        return 0;
    }
    if (nMessage == WM_MOUSEHWHEEL)
    {
        SendMessageW(pState->m_hEditor,
                     2397,
                     std::max<LRESULT>(0,
                                       SendMessageW(pState->m_hEditor, 2398, 0, 0) +
                                           MulDiv(GET_WHEEL_DELTA_WPARAM(nWparam),
                                                  detail::ScaleForDpi(48, detail::WindowDpi(hWindow)),
                                                  WHEEL_DELTA)),
                     0);
        pState->UpdateScrollbars();
        return 0;
    }
    if (nMessage == WM_ERASEBKGND)
    {
        return 1;
    }
    if (nMessage == WM_PAINT || nMessage == WM_PRINTCLIENT)
    {
        PAINTSTRUCT tPaint{};
        const auto tDc = nMessage == WM_PAINT ? BeginPaint(hWindow, &tPaint) : reinterpret_cast<HDC>(nWparam);
        RECT tBounds{};
        GetClientRect(hWindow, &tBounds);
        const auto tFill = CreateSolidBrush(theme::kPanelColor);
        FillRect(tDc, &tBounds, tFill);
        DeleteObject(tFill);
        if (nMessage == WM_PAINT)
        {
            EndPaint(hWindow, &tPaint);
        }
        return 0;
    }
    if (nMessage == WM_GETMINMAXINFO)
    {
        auto *pLimits = reinterpret_cast<MINMAXINFO *>(nLparam);
        const auto tDpi = detail::WindowDpi(hWindow);
        pLimits->ptMinTrackSize = {detail::ScaleForDpi(420, tDpi), detail::ScaleForDpi(260, tDpi)};
        return 0;
    }
    if (nMessage == WM_SETFOCUS)
    {
        SetFocus(pState->m_hEditor);
        return 0;
    }
    if (nMessage == WM_THEMECHANGED)
    {
        for (int nStyle : {0, 1, 2, 32})
        {
            SendMessageW(pState->m_hEditor, 2052 /* STYLESETBACK */, nStyle, theme::TerminalBackgroundColor());
        }
        for (int nStyle : {0, 32})
        {
            SendMessageW(pState->m_hEditor, 2051 /* STYLESETFORE */, nStyle, theme::kTextColor);
        }
        SendMessageW(pState->m_hEditor, 2051, 1, theme::IsDark() ? RGB(239, 142, 142) : RGB(166, 40, 40));
        SendMessageW(pState->m_hEditor, 2051, 2, theme::IsDark() ? RGB(147, 207, 155) : RGB(31, 115, 48));
        pState->UpdateScrollbars();
        RedrawWindow(hWindow, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
        return 0;
    }
    if (nMessage == WM_NCDESTROY)
    {
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
        if (pState->m_bWindowOwned)
        {
            delete pState;
        }
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}
constexpr wchar_t chKEditorPathFrameClass[] = L"SLink.EditorPathFrame";
constexpr wchar_t chKEditorResizeGuideClass[] = L"SLink.EditorResizeGuide";
constexpr COLORREF tKResizeGuideTransparentColor = RGB(1, 2, 3);

constexpr int nKFileListId = 4102;
constexpr int nKSaveId = 4105;
constexpr int nKDiffId = 4106;
constexpr int nKOverwriteId = 4111;
constexpr int nKSaveAsId = 4112;
constexpr int nKDismissConflictId = 4114;
constexpr int nKPathEditId = 4119;
constexpr int nKPathRefreshId = 4120;
constexpr int nKEncodingSelectorId = 4121;
constexpr int nKTabPreviousId = 4122;
constexpr int nKTabNextId = 4123;
constexpr int nKStatusDetailsId = 4124;
constexpr int nKChangesId = 4125;
constexpr int nKDocumentTabFirstId = 4500;
constexpr int nKDocumentCloseFirstId = 5500;
constexpr UINT nKUpdateHorizontalScrollbarMessage = WM_APP + 0x231;
constexpr UINT_PTR tKTabMotionTimerId = 1;
constexpr UINT_PTR tKHeaderReleaseTimerId = 2;
constexpr UINT nKHeaderReuseMs = 2000;
constexpr ULONGLONG tKTabMotionDurationMs = 120;

bool ClientAnimationsEnabled() noexcept
{
    BOOL bEnabled = TRUE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &bEnabled, 0) == FALSE || bEnabled != FALSE;
}

constexpr UINT nKSciSetCodePage = 2037;
constexpr UINT nKSciSetWrapMode = 2268;
constexpr UINT nKSciWrapCount = 2235;
constexpr UINT nKSciSetReadOnly = 2171;
constexpr UINT nKSciSetText = 2181;
constexpr UINT nKSciGetText = 2182;
constexpr UINT nKSciGetTextLength = 2183;
constexpr UINT nKSciStyleClearAll = 2050;
constexpr UINT nKSciStyleSetFore = 2051;
constexpr UINT nKSciStyleSetBack = 2052;
constexpr UINT nKSciStyleSetBold = 2053;
constexpr UINT nKSciStyleSetFont = 2056;
constexpr UINT nKSciStyleSetSize = 2055;
constexpr UINT nKSciSetCaretFore = 2069;
constexpr UINT nKSciSetElementColour = 2753;
constexpr UINT nKSciSetSelectionLayer = 2763;
constexpr UINT nKSciSetCaretLineVisible = 2096;
constexpr UINT nKSciSetCaretLineBack = 2098;
constexpr UINT nKSciSetCaretLineLayer = 2765;
constexpr UINT nKSciSetMarginLeft = 2155;
constexpr UINT nKSciSetMarginRight = 2157;
constexpr UINT nKSciSetExtraAscent = 2526;
constexpr UINT nKSciSetExtraDescent = 2528;
constexpr UINT nKSciSetMarginWidthN = 2242;
constexpr UINT nKSciGetMarginWidthN = 2243;
constexpr UINT nKSciGetMargins = 2253;
constexpr UINT nKSciGetMarginLeft = 2156;
constexpr UINT nKSciGetMarginRight = 2158;
constexpr UINT nKSciGetLineCount = 2154;
constexpr UINT nKSciTextWidth = 2276;
constexpr UINT nKSciSetHScrollBar = 2130;
constexpr UINT nKSciSetVScrollBar = 2280;
constexpr UINT nKSciSetScrollWidth = 2274;
constexpr UINT nKSciGetScrollWidth = 2275;
constexpr UINT nKSciSetScrollWidthTracking = 2516;
constexpr UINT nKSciGetFirstVisibleLine = 2152;
constexpr UINT nKSciSetFirstVisibleLine = 2613;
constexpr UINT nKSciVisibleFromDocLine = 2220;
constexpr UINT nKSciEnsureVisible = 2232;
constexpr UINT nKSciPointYFromPosition = 2165;
constexpr UINT nKSciPointXFromPosition = 2164;
constexpr UINT nKSciPositionFromPointClose = 2023;
constexpr UINT nKSciTextHeight = 2279;
constexpr UINT nKSciScrollRange = 2569;
constexpr UINT nKSciLinesOnScreen = 2370;
constexpr UINT nKSciLineScroll = 2168;
constexpr UINT nKSciGetXOffset = 2398;
constexpr UINT nKSciSetXOffset = 2397;
constexpr UINT nKSciSetEolMode = 2031;
constexpr UINT nKSciSetSavePoint = 2014;
constexpr UINT nKSciSetChangeHistory = 2780;
constexpr UINT nKSciMarkerDefine = 2040;
constexpr UINT nKSciMarkerSetBack = 2042;
constexpr UINT nKSciMarkerAdd = 2043;
constexpr UINT nKSciMarkerDeleteAll = 2045;
constexpr UINT nKSciMarkerNext = 2047;
// 25–31 留给 Scintilla 折叠标记，不能放恢复后的改动锚点，否则整栏会使用折叠底色。
constexpr int nKRestoredChangeMarker = 20;
constexpr unsigned nKChangeMarkerMask = (1U << 23U) | (1U << 24U) | (1U << nKRestoredChangeMarker);
constexpr UINT nKSciGetCurrentPos = 2008;
constexpr UINT nKSciLineFromPosition = 2166;
constexpr UINT nKSciGetColumn = 2129;
constexpr UINT nKSciLineLength = 2350;
constexpr UINT nKSciGetLine = 2153;
constexpr UINT nKSciSetILexer = 4033;
constexpr UINT nKSciColourise = 4003;
constexpr UINT nKSciGetSelectionStart = 2143;
constexpr UINT nKSciGetSelectionEnd = 2145;
constexpr UINT nKSciSetSel = 2160;
constexpr UINT nKSciSetTargetStart = 2190;
constexpr UINT nKSciGetTargetStart = 2191;
constexpr UINT nKSciSetTargetEnd = 2192;
constexpr UINT nKSciGetTargetEnd = 2193;
constexpr UINT nKSciReplaceTarget = 2194;
constexpr UINT nKSciReplaceTargetRe = 2195;
constexpr UINT nKSciSearchInTarget = 2197;
constexpr UINT nKSciSetSearchFlags = 2198;
constexpr UINT nKSciBeginUndoAction = 2078;
constexpr UINT nKSciEndUndoAction = 2079;
constexpr UINT nKSciPositionAfter = 2418;
constexpr UINT nKSciPositionBefore = 2417;
constexpr UINT nKSciSetStatus = 2382;
constexpr UINT nKSciGetStatus = 2383;

constexpr UINT nKScCpUtf8 = 65001;
constexpr UINT_PTR tKStyleDefault = 32;
constexpr UINT_PTR tKStyleLineNumber = 33;
constexpr int nKScEolCrLf = 0;
constexpr int nKScEolCr = 1;
constexpr int nKScEolLf = 2;
constexpr int nKScnSavePointReached = 2002;
constexpr int nKScnSavePointLeft = 2003;
constexpr int nKScnUpdateUi = 2007;
constexpr int nKScnModified = 2008;
constexpr int nKScModInsertText = 0x1;
constexpr int nKScModDeleteText = 0x2;

constexpr std::size_t nKHexPreviewLimit = 256U * 1024U;

ATOM RegisterPageClass(HINSTANCE instance, WNDPROC tProc)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.style = CS_HREDRAW | CS_VREDRAW;
    tWc.lpfnWndProc = tProc;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWc.lpszClassName = chKEditorPageClass;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom ? tAtom : static_cast<ATOM>(GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
}

std::wstring Utf8ToWide(std::string_view sText)
{
    if (sText.empty())
    {
        return {};
    }
    const int nSourceSize = static_cast<int>(
        (std::min<std::size_t>)(sText.size(), static_cast<std::size_t>((std::numeric_limits<int>::max)())));
    int nCount = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), nSourceSize, nullptr, 0);
    UINT nCodePage = CP_UTF8;
    DWORD nFlags = MB_ERR_INVALID_CHARS;
    if (nCount <= 0)
    {
        nCodePage = CP_ACP;
        nFlags = 0;
        nCount = MultiByteToWideChar(nCodePage, nFlags, sText.data(), nSourceSize, nullptr, 0);
    }
    if (nCount <= 0)
    {
        return L"无法显示此文本编码。";
    }
    std::wstring sResult(static_cast<std::size_t>(nCount), L'\0');
    MultiByteToWideChar(nCodePage, nFlags, sText.data(), nSourceSize, sResult.data(), nCount);
    return sResult;
}

std::string WideToUtf8(std::wstring_view sText)
{
    if (sText.empty())
    {
        return {};
    }
    const int nSourceSize = static_cast<int>(
        (std::min<std::size_t>)(sText.size(), static_cast<std::size_t>((std::numeric_limits<int>::max)())));
    const int nCount = WideCharToMultiByte(CP_UTF8, 0, sText.data(), nSourceSize, nullptr, 0, nullptr, nullptr);
    if (nCount <= 0)
    {
        return {};
    }
    std::string sResult(static_cast<std::size_t>(nCount), '\0');
    WideCharToMultiByte(CP_UTF8, 0, sText.data(), nSourceSize, sResult.data(), nCount, nullptr, nullptr);
    return sResult;
}

std::wstring WindowText(HWND hWindow)
{
    const int length = GetWindowTextLengthW(hWindow);
    if (length <= 0)
    {
        return {};
    }
    std::wstring sResult(static_cast<std::size_t>(length + 1), L'\0');
    const int nCopied = GetWindowTextW(hWindow, sResult.data(), length + 1);
    sResult.resize(static_cast<std::size_t>((std::max)(0, nCopied)));
    return sResult;
}

std::wstring EncodingLabel(EditorTextEncoding tEncoding)
{
    switch (tEncoding)
    {
    case EditorTextEncoding::Utf8:
        return L"UTF-8";
    case EditorTextEncoding::Utf8Bom:
        return L"UTF-8 BOM";
    case EditorTextEncoding::Legacy8Bit:
        return L"8 位原始编码";
    case EditorTextEncoding::Gb2312:
        return L"GB2312";
    }
    return L"未知编码";
}

std::wstring EolLabel(EditorEolStyle tEol)
{
    switch (tEol)
    {
    case EditorEolStyle::None:
        return L"无换行";
    case EditorEolStyle::Lf:
        return L"LF";
    case EditorEolStyle::CrLf:
        return L"CRLF";
    case EditorEolStyle::Cr:
        return L"CR";
    case EditorEolStyle::Mixed:
        return L"混合换行";
    }
    return L"未知换行";
}

int ScintillaEol(EditorEolStyle tEol)
{
    switch (tEol)
    {
    case EditorEolStyle::Cr:
        return nKScEolCr;
    case EditorEolStyle::CrLf:
        return nKScEolCrLf;
    case EditorEolStyle::None:
    case EditorEolStyle::Lf:
    case EditorEolStyle::Mixed:
        return nKScEolLf;
    }
    return nKScEolLf;
}

std::wstring BuildHexPreview(std::span<const std::byte> arBytes, bool &bTruncated)
{
    constexpr wchar_t chDigits[] = L"0123456789ABCDEF";
    const std::size_t nCount = (std::min)(arBytes.size(), nKHexPreviewLimit);
    bTruncated = arBytes.size() > nCount;
    std::wstring sResult;
    sResult.reserve((nCount / 16U + 1U) * 78U);
    for (std::size_t nOffset = 0; nOffset < nCount; nOffset += 16U)
    {
        for (int nShift = 28; nShift >= 0; nShift -= 4)
        {
            sResult.push_back(chDigits[(static_cast<std::uint32_t>(nOffset) >> nShift) & 0x0fU]);
        }
        sResult.append(L"  ");
        for (std::size_t nColumn = 0; nColumn < 16U; ++nColumn)
        {
            if (nOffset + nColumn < nCount)
            {
                const auto tValue = std::to_integer<unsigned char>(arBytes[nOffset + nColumn]);
                sResult.push_back(chDigits[tValue >> 4U]);
                sResult.push_back(chDigits[tValue & 0x0fU]);
            }
            else
            {
                sResult.append(L"  ");
            }
            sResult.push_back(nColumn == 7U ? L'-' : L' ');
        }
        sResult.push_back(L' ');
        for (std::size_t nColumn = 0; nColumn < 16U && nOffset + nColumn < nCount; ++nColumn)
        {
            const auto tValue = std::to_integer<unsigned char>(arBytes[nOffset + nColumn]);
            sResult.push_back(tValue >= 0x20U && tValue <= 0x7eU ? static_cast<wchar_t>(tValue) : L'.');
        }
        sResult.append(L"\r\n");
    }
    if (bTruncated)
    {
        sResult.append(L"\r\n……预览已截断，仅显示前 256 KB。");
    }
    return sResult;
}

const char *LexerNameFor(std::wstring_view sTitle)
{
    const auto tDot = sTitle.find_last_of(L'.');
    if (tDot == std::wstring_view::npos)
    {
        return nullptr;
    }
    std::wstring sExtension(sTitle.substr(tDot + 1));
    std::transform(sExtension.begin(),
                   sExtension.end(),
                   sExtension.begin(),
                   [](wchar_t chValue)
                   {
                       return static_cast<wchar_t>(towlower(chValue));
                   });
    if (sExtension == L"c" || sExtension == L"h" || sExtension == L"cc" || sExtension == L"cpp" ||
        sExtension == L"cxx" || sExtension == L"hpp")
    {
        return "cpp";
    }
    if (sExtension == L"py")
    {
        return "python";
    }
    if (sExtension == L"sh" || sExtension == L"bash")
    {
        return "bash";
    }
    if (sExtension == L"js" || sExtension == L"mjs" || sExtension == L"ts")
    {
        return "cpp";
    }
    if (sExtension == L"json")
    {
        return "json";
    }
    if (sExtension == L"xml" || sExtension == L"html" || sExtension == L"htm")
    {
        return "hypertext";
    }
    if (sExtension == L"sql")
    {
        return "sql";
    }
    if (sExtension == L"ini" || sExtension == L"conf" || sExtension == L"properties")
    {
        return "props";
    }
    if (sExtension == L"lua")
    {
        return "lua";
    }
    if (sExtension == L"rs")
    {
        return "rust";
    }
    if (sExtension == L"yaml" || sExtension == L"yml")
    {
        return "yaml";
    }
    return nullptr;
}

template <typename Callback, typename... Args> void InvokeSafely(const Callback &tCallback, Args &&...tArgs) noexcept
{
    if (!tCallback)
    {
        return;
    }
    try
    {
        tCallback(std::forward<Args>(tArgs)...);
    }
    catch (...)
    {
        // Never unwind through a Win32 window procedure.
    }
}

LRESULT CALLBACK PathFrameWindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    switch (nMessage)
    {
    case WM_COMMAND:
        if (HIWORD(nWparam) == EN_SETFOCUS || HIWORD(nWparam) == EN_KILLFOCUS)
        {
            InvalidateRect(hWindow, nullptr, FALSE);
        }
        [[fallthrough]];
    case WM_NOTIFY:
        return SendMessageW(GetParent(hWindow), nMessage, nWparam, nLparam);
    case WM_CTLCOLOREDIT:
    {
        const HDC hDc = reinterpret_cast<HDC>(nWparam);
        SetTextColor(hDc, detail::kTextColor);
        SetBkColor(hDc, detail::kPanelAltColor);
        return reinterpret_cast<LRESULT>(detail::PanelAltThemeBrush());
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT tPaint{};
        const HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tRect{};
        GetClientRect(hWindow, &tRect);
        const UINT nDpi = detail::WindowDpi(hWindow);
        const int nDiameter = detail::ScaleForDpi(7, nDpi);
        const HBRUSH hFill = CreateSolidBrush(detail::kPanelAltColor);
        const HPEN hBorder =
            CreatePen(PS_SOLID,
                      std::max(1, detail::ScaleForDpi(1, nDpi)),
                      GetFocus() == GetWindow(hWindow, GW_CHILD) ? detail::kAccentColor : detail::kPanelAltColor);
        const HGDIOBJ hOldBrush = SelectObject(hDc, hFill);
        const HGDIOBJ hOldPen = SelectObject(hDc, hBorder);
        RoundRect(hDc, tRect.left, tRect.top, tRect.right, tRect.bottom, nDiameter, nDiameter);
        SelectObject(hDc, hOldPen);
        SelectObject(hDc, hOldBrush);
        DeleteObject(hBorder);
        DeleteObject(hFill);
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    default:
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
}

bool RegisterPathFrameClass(HINSTANCE instance)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.style = CS_HREDRAW | CS_VREDRAW;
    tWc.lpfnWndProc = &PathFrameWindowProc;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
    tWc.hbrBackground = nullptr;
    tWc.lpszClassName = chKEditorPathFrameClass;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

LRESULT CALLBACK ResizeGuideWindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    if (nMessage == WM_ERASEBKGND)
    {
        return 1;
    }
    if (nMessage == WM_PAINT)
    {
        PAINTSTRUCT tPaint{};
        const HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tRect{};
        GetClientRect(hWindow, &tRect);
        const HBRUSH hTransparent = CreateSolidBrush(tKResizeGuideTransparentColor);
        FillRect(hDc, &tRect, hTransparent);
        DeleteObject(hTransparent);
        const HBRUSH hDash = CreateSolidBrush(detail::kMutedTextColor);
        const bool bVertical = (tRect.right - tRect.left) <= (tRect.bottom - tRect.top);
        const int nDashSize = std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
        const int nStep = nDashSize + std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
        if (bVertical)
        {
            for (int nY = tRect.top; nY < tRect.bottom; nY += nStep)
            {
                RECT tMark{tRect.left, nY, tRect.right, std::min<LONG>(nY + nDashSize, tRect.bottom)};
                FillRect(hDc, &tMark, hDash);
            }
        }
        else
        {
            for (int nX = tRect.left; nX < tRect.right; nX += nStep)
            {
                RECT tMark{nX, tRect.top, std::min<LONG>(nX + nDashSize, tRect.right), tRect.bottom};
                FillRect(hDc, &tMark, hDash);
            }
        }
        DeleteObject(hDash);
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

bool RegisterResizeGuideClass(HINSTANCE instance)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.lpfnWndProc = &ResizeGuideWindowProc;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_SIZEWE);
    tWc.lpszClassName = chKEditorResizeGuideClass;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

} // namespace

// 编辑页所有 HWND、文档标签和滚动条镜像状态均属于 UI 线程。Scintilla 负责文本编辑
// 内核，页面自绘标签和滚动条；DocumentState 只是显示快照，网络文档仍由
// EditorController 独占，避免控件回调直接访问远端。
struct EditorPage::Impl
{
    enum class ResizeMode
    {
        none,
        file_sidebar,
        conflict,
    };

    enum class EditorScrollDrag
    {
        none,
        horizontal,
        vertical,
    };

    struct TScintillaNotificationPrefix
    {
        NMHDR m_tHeader;
        std::intptr_t m_tPosition;
        int m_nCharacter;
        int m_nModifiers;
        int m_nModificationType;
        const char *m_pText;
        std::intptr_t m_tLength;
        std::intptr_t m_tLinesAdded;
    };

    struct TDocumentState
    {
        EditorDocumentId m_tId{};
        std::wstring m_sTitle;
        std::string m_sServerId;
        std::wstring m_sServerName;
        std::wstring m_sRemotePath;
        std::string m_sContent;
        std::shared_ptr<const std::string> m_pSharedContent;
        std::function<std::shared_ptr<const std::string>()> m_pReloadContent;
        std::function<bool()> m_bReleaseCleanContent;
        std::uint64_t m_nLastUse{};
        bool m_bTextUnloaded{};
        std::wstring m_sPreview;
        EditorTextEncoding m_tEncoding{EditorTextEncoding::Utf8};
        EditorEolStyle m_tEol{EditorEolStyle::None};
        EditorDocumentKind m_tKind{EditorDocumentKind::Text};
        bool m_bReadOnly{};
        bool m_bDirty{};
        bool m_bTrustedSavepoint{};
        EditorTextEncoding m_tSavedEncoding{EditorTextEncoding::Utf8};
        std::vector<int> m_arChangedLines;
        std::size_t m_nTouchedMarkCount{};
        bool m_bSaving{};
        bool m_bClosing{};
        bool m_bPreviewTruncated{};
        std::wstring m_sConflict;
    };

    struct TEditorScrollMetrics
    {
        // 镜像 Scintilla 内部滚动范围，用项目统一样式绘制滚动条；同步期间通过标记
        // 防止自绘滚动消息和 Scintilla 通知互相递归。
        RECT m_tHorizontalTrack{};
        RECT m_tHorizontalThumb{};
        RECT m_tVerticalTrack{};
        RECT m_tVerticalThumb{};
        int m_nHorizontalMax{};
        int m_nVerticalMax{};
        int m_nHorizontalPosition{};
        int m_nVerticalPosition{};
        int m_nHorizontalPage{};
        int m_nVerticalPage{};
        bool m_bHorizontalVisible{};
        bool m_bVerticalVisible{};
    };

    struct TEditorScrollbarWindowState
    {
        RECT m_tBounds{};
        RECT m_tThumb{};
        bool m_bVisible{};
        bool m_bInitialized{};
    };

    HINSTANCE m_hInstance{};
    std::uint64_t m_nTextUseClock{};
    // 回收/恢复回调可能重入编辑页；UI生命周期与文档代次必须独立于vector元素。
    std::shared_ptr<unsigned char> m_pMemoryLifetime{std::make_shared<unsigned char>()};
    std::uint64_t m_nMemoryEpoch{};
    bool m_bMemoryCallbackActive{};
    std::wstring m_sDocumentLoadError;
    HWND m_hHwnd{};
    detail::UiSurface m_tSurface;
    HWND m_hPathFrame{};
    HWND m_hPathEdit{};
    HWND m_hEncodingSelector{};
    HWND m_hFileList{};
    HWND m_hEditor{};
    bool m_bEditorInitializationAttempted{};
    detail::CFindBar m_tFindBar;
    bool m_bBatchReplacing{};
    bool m_bWordWrap{};
    struct WrapViewportAnchor
    {
        EditorDocumentId m_tDocument{};
        LRESULT position{};
        int m_nY{};
        UINT m_nDpi{96};
    };
    std::optional<WrapViewportAnchor> m_tPendingWrapViewport;
    bool m_bRestoringWrapViewport{};
    std::optional<int> m_nFindBarTop;
    bool m_bSuppressSearchEscape{};
    WPARAM m_nSuppressSearchCharacter{};
    std::optional<EditorDocumentId> m_tLastSearchDocument;
    std::wstring m_sLastSearchQuery;
    LRESULT m_nLastSearchPosition{-1};
    bool m_bLastSearchCase{};
    bool m_bLastSearchRegex{};
    HWND m_hEditorHorizontalScrollbar{};
    HWND m_hEditorVerticalScrollbar{};
    HWND m_hPreview{};
    HWND m_hStatusBar{};
    HWND m_hStatusDetails{};
    HWND m_hTooltip{};
    std::wstring m_sTooltipText;
    std::size_t m_nFirstTab{};
    std::size_t m_nVisibleTabs{};
    std::size_t m_nPreviousTabCount{};
    int m_nPreviousTabRoom{};
    std::optional<EditorDocumentId> m_tPreviousTabActive;
    HWND m_hResizeGuide{};
    HMODULE m_hScintillaModule{};
    HMODULE m_hLexillaModule{};
    HFONT m_hFont{};
    HFONT m_hTitleFont{};
    HFONT m_hMonoFont{};
    HFONT m_hCaptionFont{};
    bool m_bConflictVisible{};
    bool m_bScintillaAvailable{};
    bool m_bLoadingDocument{};
    bool m_bHorizontalScrollUpdatePending{};
    mutable TEditorScrollbarWindowState m_tHorizontalScrollbarState;
    mutable TEditorScrollbarWindowState m_tVerticalScrollbarState;
    EditorScrollDrag m_tEditorScrollDrag{EditorScrollDrag::none};
    int m_nEditorScrollDragOffset{};
    ResizeMode m_tResizeMode{ResizeMode::none};
    POINT m_tResizeOrigin{};
    int m_nResizeStart{};
    int m_nLeftWidthOverride{};
    int m_nConflictHeightOverride{};
    int m_nResizePreviewValue{};
    int m_nResizePreviewPosition{-1};
    int m_nLeftSplitterX{};
    int m_nConflictSplitterY{};
    SIZE m_tPathFrameRegion{};
    SIZE m_tPathRegion{};
    int m_nFolderIcon{};
    int m_nFileIcon{};
    std::string m_sSelectedServerId;
    EditorDocumentId m_tNextDocumentId{1};
    std::optional<EditorDocumentId> m_tActiveId;
    std::optional<EditorDocumentId> m_tAnimatedTabId;
    bool m_bTabMotionEnabled{ClientAnimationsEnabled()};
    bool m_bTabMotionActive{};
    ULONGLONG m_tTabMotionStart{};
    float m_fTabMotionProgress{1.0F};
    std::vector<TDocumentState> m_arDocuments;
    // 普通行只保留一个文件名和标记。快捷方式、占位提示和调用方显式提供的
    // 扩展字段按需随行移动，双击时仍交付完整的 EditorFileEntry。
    struct TFileRow
    {
        std::wstring name;
        bool directory{};
        bool local_shortcut{};
        bool placeholder{};
        std::unique_ptr<EditorFileEntry> m_pDetails;

        explicit TFileRow(EditorFileEntry &&tEntry)
            : name(std::move(tEntry.name)), directory(tEntry.directory), local_shortcut(tEntry.local_shortcut),
              placeholder(tEntry.placeholder)
        {
            if (!tEntry.icon_path.empty() || !tEntry.status.empty() || !tEntry.size.empty() ||
                !tEntry.modified.empty() || !tEntry.permissions.empty() || !tEntry.owner.empty())
            {
                m_pDetails = std::make_unique<EditorFileEntry>(std::move(tEntry));
            }
        }

        EditorFileEntry Entry() const
        {
            EditorFileEntry tEntry = m_pDetails ? *m_pDetails : EditorFileEntry{};
            tEntry.name = name;
            tEntry.directory = directory;
            tEntry.local_shortcut = local_shortcut;
            tEntry.placeholder = placeholder;
            return tEntry;
        }
    };
    std::vector<TFileRow> m_arFileEntries;
    ViewState m_tDirectoryState{ViewPhase::Idle, L"双击侧栏服务器以打开文件", ViewRecoveryAction::None};
    ViewActionCallback m_tViewAction;
    int m_nFileColumnWidth{-1};

    SaveRequestCallback m_tSaveRequested;
    SaveRequestCallback m_tEncodingChanged;
    SaveRequestCallback m_tOverwriteRequested;
    SaveRequestCallback m_tSaveAsRequested;
    DocumentActionCallback m_tDiffRequested;
    CloseRequestCallback m_tCloseRequested;
    DocumentChangedCallback m_tDocumentChanged;
    ActiveDocumentChangedCallback m_tActiveDocumentChanged;
    DocumentActionCallback m_tChangesRequested;
    FileActivationCallback m_tFileActivation;
    ServerChangedCallback m_tServerChanged;
    PathChangedCallback m_tPathChanged;
    HistoryNavigationCallback m_tHistoryNavigation;
    DWORD m_nLastHistoryInputTick{};
    bool m_bLastHistoryInputForward{};
    bool m_bLastHistoryInputWasAppCommand{};
    std::vector<EditorServerOption> m_arServerOptions;

    static LRESULT CALLBACK WindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        auto *pSelf = reinterpret_cast<Impl *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            const auto *pCreate = reinterpret_cast<CREATESTRUCTW *>(nLparam);
            pSelf = static_cast<Impl *>(pCreate->lpCreateParams);
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
            pSelf->m_hHwnd = hWindow;
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }
        switch (nMessage)
        {
        case WM_TIMER:
            if (nWparam == tKHeaderReleaseTimerId)
            {
                KillTimer(hWindow, tKHeaderReleaseTimerId);
                if (!(GetWindowLongPtrW(hWindow, GWL_STYLE) & WS_VISIBLE))
                {
                    pSelf->m_tSurface.ReleaseCachedHeader();
                }
                return 0;
            }
            if (nWparam == tKTabMotionTimerId)
            {
                pSelf->TickTabMotion();
                return 0;
            }
            break;
        case WM_SETTINGCHANGE:
            pSelf->m_bTabMotionEnabled = ClientAnimationsEnabled();
            if (!pSelf->m_bTabMotionEnabled)
            {
                pSelf->m_bTabMotionActive = false;
                pSelf->m_fTabMotionProgress = 1.0F;
                KillTimer(hWindow, tKTabMotionTimerId);
                pSelf->UpdateTabAccent();
                pSelf->InvalidateTabStrip();
            }
            break;
        case WM_DESTROY:
            KillTimer(hWindow, tKHeaderReleaseTimerId);
            pSelf->m_tSurface.ReleaseCachedHeader();
            KillTimer(hWindow, tKTabMotionTimerId);
            break;
        case WM_SIZE:
            pSelf->m_tSurface.Resize(LOWORD(nLparam), HIWORD(nLparam));
            pSelf->Layout(LOWORD(nLparam), HIWORD(nLparam));
            return 0;
        case WM_DPICHANGED_AFTERPARENT:
        {
            pSelf->m_tSurface.DpiChanged();
            RECT tRect{};
            GetClientRect(hWindow, &tRect);
            pSelf->Layout(tRect.right, tRect.bottom);
            return 0;
        }
        case nKUpdateHorizontalScrollbarMessage:
            pSelf->m_bHorizontalScrollUpdatePending = false;
            // Scintilla updates its tracked scroll width while painting.
            // Force the pending text/layout paint before reading it.
            RedrawWindow(pSelf->m_hEditor, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
            pSelf->RestoreWrapViewport();
            pSelf->UpdateHorizontalScrollbar();
            return 0;
        case WM_MOUSEMOVE:
            if (pSelf->m_tResizeMode != ResizeMode::none)
            {
                pSelf->UpdateResize({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
                return 0;
            }
            pSelf->m_tSurface.PointerMove({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            return 0;
        case WM_MOUSELEAVE:
            pSelf->m_tSurface.PointerLeave();
            return 0;
        case WM_LBUTTONDOWN:
            if (pSelf->BeginResize({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                return 0;
            }
            if (pSelf->m_tSurface.PointerDown({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                return 0;
            }
            break;
        case WM_LBUTTONUP:
            if (pSelf->m_tResizeMode != ResizeMode::none)
            {
                pSelf->EndResize();
                return 0;
            }
            if (const auto tClicked = pSelf->m_tSurface.PointerUp({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                pSelf->HandleSurfaceClick(*tClicked);
                return 0;
            }
            break;
        case WM_CAPTURECHANGED:
            ShowWindow(pSelf->m_hResizeGuide, SW_HIDE);
            pSelf->m_nResizePreviewValue = 0;
            pSelf->m_nResizePreviewPosition = -1;
            pSelf->m_tResizeMode = ResizeMode::none;
            pSelf->m_tSurface.CancelPointer();
            return 0;
        case WM_SETCURSOR:
            if (pSelf->SetResizeCursor())
            {
                return TRUE;
            }
            if (pSelf->m_tSurface.hovered_id() != 0)
            {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_COMMAND:
            if (reinterpret_cast<HWND>(nLparam) == pSelf->m_hEncodingSelector && HIWORD(nWparam) == CBN_SELCHANGE)
            {
                pSelf->ChangeEncoding();
                return 0;
            }
            if (pSelf->HandleCommand(LOWORD(nWparam), HIWORD(nWparam)))
            {
                return 0;
            }
            break;
        case WM_NOTIFY:
            if (pSelf->m_hTooltip && reinterpret_cast<NMHDR *>(nLparam)->hwndFrom == pSelf->m_hTooltip &&
                reinterpret_cast<NMHDR *>(nLparam)->code == TTN_GETDISPINFOW)
            {
                auto *pInfo = reinterpret_cast<NMTTDISPINFOW *>(nLparam);
                pSelf->m_sTooltipText.clear();
                const auto *pDocument = pSelf->ActiveDocument();
                if (pDocument)
                {
                    pSelf->m_sTooltipText = pDocument->m_sServerName;
                    if (!pDocument->m_sRemotePath.empty())
                    {
                        pSelf->m_sTooltipText += L"\n" + pDocument->m_sRemotePath;
                    }
                }
                POINT tPoint{};
                GetCursorPos(&tPoint);
                ScreenToClient(hWindow, &tPoint);
                if (pInfo->hdr.idFrom == reinterpret_cast<UINT_PTR>(hWindow))
                {
                    pSelf->m_sTooltipText.clear();
                    for (const auto &tElement : pSelf->m_tSurface.elements())
                    {
                        if (tElement.role == detail::UiRole::file_tab && tPoint.x >= tElement.bounds.left &&
                            tPoint.x < tElement.bounds.right && tPoint.y >= tElement.bounds.top &&
                            tPoint.y < tElement.bounds.bottom)
                        {
                            const auto tIndex = static_cast<std::size_t>(tElement.id - nKDocumentTabFirstId);
                            if (tIndex < pSelf->m_arDocuments.size())
                            {
                                const auto &tItem = pSelf->m_arDocuments[tIndex];
                                pSelf->m_sTooltipText =
                                    tItem.m_sServerName + L"\n" +
                                    (tItem.m_sRemotePath.empty() ? tItem.m_sTitle : tItem.m_sRemotePath);
                            }
                        }
                        if (tElement.id == nKSaveId && tPoint.x >= tElement.bounds.left &&
                            tPoint.x < tElement.bounds.right && tPoint.y >= tElement.bounds.top &&
                            tPoint.y < tElement.bounds.bottom)
                        {
                            pSelf->m_sTooltipText = L"保存 · Ctrl+S";
                        }
                    }
                }
                if (pInfo->hdr.idFrom == reinterpret_cast<UINT_PTR>(pSelf->m_hPathEdit))
                {
                    pSelf->m_sTooltipText = WindowText(pSelf->m_hPathEdit);
                }
                pInfo->lpszText = pSelf->m_sTooltipText.data();
                return 0;
            }
            if (const auto *pHeader = reinterpret_cast<const NMHDR *>(nLparam);
                pHeader && pSelf->HandleNotify(*pHeader))
            {
                return 0;
            }
            break;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            if (reinterpret_cast<HWND>(nLparam) == pSelf->m_hStatusBar ||
                reinterpret_cast<HWND>(nLparam) == pSelf->m_hStatusDetails)
            {
                SetTextColor(hDc, detail::kMutedTextColor);
                SetBkColor(hDc, theme::TerminalBackgroundColor());
                return reinterpret_cast<LRESULT>(theme::IsDark() ? detail::WindowThemeBrush()
                                                                 : detail::PanelThemeBrush());
            }
            SetTextColor(hDc, detail::kTextColor);
            SetBkColor(hDc, detail::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        }
        case WM_NCDESTROY:
            pSelf->m_pMemoryLifetime.reset();
            pSelf->m_hHwnd = nullptr;
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
        {
            RECT tRect{};
            GetClientRect(hWindow, &tRect);
            pSelf->BuildSurface(tRect.right, tRect.bottom);
            const bool bLarge = static_cast<std::int64_t>(tRect.right) * tRect.bottom >= 1500000 &&
                                IsWindowVisible(hWindow) && pSelf->ActiveDocument();
            pSelf->m_tSurface.Paint(detail::UiColor(detail::kWindowColor), bLarge && !pSelf->m_bConflictVisible);
            return 0;
        }
        case WM_PRINTCLIENT:
        {
            RECT tBounds{};
            GetClientRect(hWindow, &tBounds);
            pSelf->BuildSurface(tBounds.right, tBounds.bottom);
            pSelf->m_tSurface.PaintTo(reinterpret_cast<HDC>(nWparam), tBounds, detail::UiColor(detail::kWindowColor));
            return 0;
        }
        default:
            break;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    static LRESULT CALLBACK EditorScrollbarSubclassProc(
        HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam, UINT_PTR tSubclassId, DWORD_PTR tReference)
    {
        auto *pSelf = reinterpret_cast<Impl *>(tReference);
        const bool bHorizontal = tSubclassId == 2;
        if (!pSelf)
        {
            return DefSubclassProc(hWindow, nMessage, nWparam, nLparam);
        }
        switch (nMessage)
        {
        case WM_PAINT:
            pSelf->PaintEditorScrollbar(hWindow, bHorizontal);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_LBUTTONDOWN:
        {
            POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
            MapWindowPoints(hWindow, pSelf->m_hEditor, &tPoint, 1);
            if (pSelf->BeginEditorScroll(tPoint))
            {
                return 0;
            }
            break;
        }
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        case WM_NCDESTROY:
            RemoveWindowSubclass(hWindow, &EditorScrollbarSubclassProc, tSubclassId);
            return DefSubclassProc(hWindow, nMessage, nWparam, nLparam);
        default:
            break;
        }
        return DefSubclassProc(hWindow, nMessage, nWparam, nLparam);
    }

    static LRESULT CALLBACK ChildSubclassProc(
        HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam, UINT_PTR /*subclass_id*/, DWORD_PTR tReference)
    {
        auto *pSelf = reinterpret_cast<Impl *>(tReference);
        if (pSelf && nMessage == WM_XBUTTONDOWN && (hWindow == pSelf->m_hFileList || hWindow == pSelf->m_hPathEdit))
        {
            const WORD nButton = GET_XBUTTON_WPARAM(nWparam);
            if (nButton == XBUTTON1 || nButton == XBUTTON2)
            {
                const bool bForward = nButton == XBUTTON2;
                if (pSelf->AcceptHistoryInput(bForward, false))
                {
                    InvokeSafely(pSelf->m_tHistoryNavigation, bForward);
                }
                return TRUE;
            }
        }
        if (pSelf && nMessage == WM_APPCOMMAND && (hWindow == pSelf->m_hFileList || hWindow == pSelf->m_hPathEdit))
        {
            const int nCommand = GET_APPCOMMAND_LPARAM(nLparam);
            if (nCommand == APPCOMMAND_BROWSER_BACKWARD || nCommand == APPCOMMAND_BROWSER_FORWARD)
            {
                const bool bForward = nCommand == APPCOMMAND_BROWSER_FORWARD;
                if (pSelf->AcceptHistoryInput(bForward, true))
                {
                    InvokeSafely(pSelf->m_tHistoryNavigation, bForward);
                }
                return TRUE;
            }
        }
        if (pSelf && hWindow == pSelf->m_hEditor)
        {
            switch (nMessage)
            {
            case WM_LBUTTONDOWN:
                if (pSelf->BeginEditorScroll({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
                {
                    return 0;
                }
                break;
            case WM_MOUSEMOVE:
                if (pSelf->m_tEditorScrollDrag != EditorScrollDrag::none)
                {
                    pSelf->UpdateEditorScroll({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
                    return 0;
                }
                break;
            case WM_LBUTTONUP:
                if (pSelf->m_tEditorScrollDrag != EditorScrollDrag::none)
                {
                    pSelf->EndEditorScroll();
                    return 0;
                }
                break;
            case WM_CAPTURECHANGED:
                pSelf->m_tEditorScrollDrag = EditorScrollDrag::none;
                break;
            case WM_MOUSEWHEEL:
                if ((GET_KEYSTATE_WPARAM(nWparam) & MK_SHIFT) != 0)
                {
                    pSelf->ScrollEditorHorizontally(-GET_WHEEL_DELTA_WPARAM(nWparam));
                    return 0;
                }
                [[fallthrough]];
            case WM_SIZE:
            {
                const LRESULT nResult = DefSubclassProc(hWindow, nMessage, nWparam, nLparam);
                pSelf->UpdateEditorScrollbarWindows();
                if (pSelf->m_bWordWrap)
                {
                    pSelf->ScheduleHorizontalScrollbarUpdate();
                }
                return nResult;
            }
            case WM_MOUSEHWHEEL:
                pSelf->ScrollEditorHorizontally(GET_WHEEL_DELTA_WPARAM(nWparam));
                return 0;
            default:
                break;
            }
        }
        if (nMessage == WM_KEYDOWN && pSelf)
        {
            pSelf->m_nSuppressSearchCharacter = 0;
            const bool bControl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (bControl && nWparam == 'F')
            {
                pSelf->m_nSuppressSearchCharacter = 6;
                pSelf->ShowFindBar(false);
                return 0;
            }
            if (bControl && nWparam == 'H')
            {
                // 替换只从查找条左侧箭头展开；不再执行旧快捷键。
                pSelf->m_nSuppressSearchCharacter = 8;
                return 0;
            }
            if (nWparam == VK_F3)
            {
                if (pSelf->m_tFindBar.query().empty())
                {
                    pSelf->ShowFindBar(false);
                }
                else
                {
                    pSelf->FindText(pSelf->m_tFindBar.query(),
                                    (GetKeyState(VK_SHIFT) & 0x8000) != 0,
                                    pSelf->m_tFindBar.MatchCase(),
                                    pSelf->m_tFindBar.Regex());
                }
                return 0;
            }
            if (nWparam == VK_ESCAPE && pSelf->m_tFindBar.Visible())
            {
                pSelf->m_bSuppressSearchEscape = true;
                pSelf->m_tFindBar.Hide();
                return 0;
            }
            if (bControl)
            {
                switch (nWparam)
                {
                case 'S':
                    pSelf->RequestSave();
                    return 0;
                case 'W':
                    pSelf->RequestCloseActive();
                    return 0;
                default:
                    break;
                }
            }
            if (nWparam == VK_RETURN && hWindow == pSelf->m_hPathEdit)
            {
                pSelf->NavigateFromPath();
                return 0;
            }
            if (nWparam == VK_F4 && hWindow == pSelf->m_hFileList)
            {
                pSelf->ActivateSelectedFile();
                return 0;
            }
        }
        if (nMessage == WM_CHAR && pSelf && pSelf->m_nSuppressSearchCharacter == nWparam &&
            std::exchange(pSelf->m_nSuppressSearchCharacter, 0) != 0)
        {
            return 0;
        }
        if (nMessage == WM_CHAR && pSelf && nWparam == VK_ESCAPE &&
            std::exchange(pSelf->m_bSuppressSearchEscape, false))
        {
            return 0;
        }
        if (nMessage == WM_CHAR && pSelf && (GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
            (nWparam == 19 || nWparam == 23 || nWparam == 6 || nWparam == 8))
        {
            return 0;
        }
        return DefSubclassProc(hWindow, nMessage, nWparam, nLparam);
    }

    bool AcceptHistoryInput(const bool bForward, const bool bAppCommand) noexcept
    {
        constexpr DWORD nKDuplicateMessageWindowMs = 250;
        const DWORD nNow = GetTickCount();
        const bool bDuplicate = m_nLastHistoryInputTick != 0 && bForward == m_bLastHistoryInputForward &&
                                bAppCommand != m_bLastHistoryInputWasAppCommand &&
                                nNow - m_nLastHistoryInputTick <= nKDuplicateMessageWindowMs;
        if (bDuplicate)
        {
            return false;
        }
        m_nLastHistoryInputTick = nNow;
        m_bLastHistoryInputForward = bForward;
        m_bLastHistoryInputWasAppCommand = bAppCommand;
        return true;
    }

    void Subclass(HWND hControl)
    {
        if (hControl)
        {
            SetWindowSubclass(hControl, &ChildSubclassProc, 1, reinterpret_cast<DWORD_PTR>(this));
        }
    }

    void PlaceFindBar()
    {
        RECT tRc{};
        GetClientRect(m_hHwnd, &tRc);
        const auto tM = Measure(tRc.right, tRc.bottom);
        const int nGap = detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd));
        const int nWidth =
            std::max(0, std::min(tM.right_width - nGap * 2, detail::ScaleForDpi(240, detail::WindowDpi(m_hHwnd))));
        const int nTop =
            std::clamp(m_nFindBarTop.value_or(nGap), 0, std::max(0, tM.m_nEditorHeight - m_tFindBar.Height() - nGap));
        m_tFindBar.Place(tM.right_x + tM.right_width - nGap - nWidth, tM.m_nEditorY + nTop, nWidth);
    }

    void ShowFindBar(bool bReplace)
    {
        if (!ActiveDocument() || !m_bScintillaAvailable || !IsWindowVisible(m_hEditor))
        {
            return;
        }
        if (!m_tFindBar.Visible())
        {
            m_nFindBarTop.reset();
        }
        m_tFindBar.Show(bReplace, m_hEditor);
        PlaceFindBar();
    }

    std::optional<std::string> SearchBytes(std::wstring_view sText)
    {
        auto tBytes = WideToUtf8(sText);
        const auto *pDocument = ActiveDocument();
        if (pDocument && pDocument->m_tEncoding == EditorTextEncoding::Legacy8Bit)
        {
            auto tEncoded = editor::EncodeGb2312(tBytes);
            if (!tEncoded)
            {
                m_tFindBar.Status(L"当前文件编码无法表示这些字符", true);
                return std::nullopt;
            }
            return tEncoded;
        }
        return tBytes;
    }

    LRESULT
    SearchRange(std::string_view sQuery, LRESULT nStart, LRESULT end, bool bMatchCase, bool bRegex)
    {
        SendMessageW(m_hEditor, nKSciSetStatus, 0, 0);
        SendMessageW(m_hEditor, nKSciSetSearchFlags, (bMatchCase ? 4 : 0) | (bRegex ? 0x00200000 | 0x00800000 : 0), 0);
        const auto tSearch = [&](LRESULT nFirst, LRESULT nLast)
        {
            SendMessageW(m_hEditor, nKSciSetTargetStart, nFirst, 0);
            SendMessageW(m_hEditor, nKSciSetTargetEnd, nLast, 0);
            return SendMessageA(m_hEditor, nKSciSearchInTarget, sQuery.size(), reinterpret_cast<LPARAM>(sQuery.data()));
        };
        const bool bNeedsRightContext =
            bRegex && (sQuery.find("(?=") != std::string_view::npos || sQuery.find("(?!") != std::string_view::npos ||
                       sQuery.find("\\b") != std::string_view::npos || sQuery.find("\\B") != std::string_view::npos ||
                       sQuery.find('$') != std::string_view::npos);
        if (!bNeedsRightContext || nStart <= end)
        {
            return tSearch(nStart, end);
        }
        // C++ 正则的反向目标范围会截断右侧上下文。仅对依赖该上下文的表达式
        // 向前枚举候选，取光标前最近的一处，普通搜索仍走控件的直接反向查找。
        // 保留重叠和零长度匹配，避免前瞻/单词边界因此跳到错误结果。
        const auto tLength = SendMessageW(m_hEditor, nKSciGetTextLength, 0, 0);
        LRESULT cursor = end, previous = -1;
        for (;;)
        {
            const auto tFound = tSearch(cursor, tLength);
            if (SendMessageW(m_hEditor, nKSciGetStatus, 0, 0) != 0)
            {
                return -1;
            }
            if (tFound < 0 || tFound > nStart)
            {
                break;
            }
            if (SendMessageW(m_hEditor, nKSciGetTargetEnd, 0, 0) <= nStart)
            {
                previous = tFound;
            }
            const auto tNext = SendMessageW(m_hEditor, nKSciPositionAfter, tFound, 0);
            if (tNext <= tFound || tNext > nStart)
            {
                break;
            }
            cursor = tNext;
        }
        // 重新绑定最终目标及捕获组，供调用方读取边界或执行单次正则替换。
        return previous < 0 ? -1 : tSearch(previous, tLength);
    }

    bool SearchEncodingSupported(bool bRegex)
    {
        const auto *pDocument = ActiveDocument();
        if (bRegex && pDocument && pDocument->m_tEncoding == EditorTextEncoding::Legacy8Bit)
        {
            // 未确认的八位内容仍按原始字节保存。不能把正则的单字符匹配应用到半个
            // 双字节汉字；用户先选择 UTF-8/GB2312 完成无损解码后才开放正则。
            m_tFindBar.Status(L"请先选择文件编码，再使用正则表达式", true);
            return false;
        }
        return true;
    }

    LRESULT TextLeftInset() const
    {
        auto tLeft = SendMessageW(m_hEditor, nKSciGetMarginLeft, 0, 0);
        const auto tCount = std::clamp<LRESULT>(SendMessageW(m_hEditor, nKSciGetMargins, 0, 0), 1, 32);
        for (LRESULT nMargin = 0; nMargin < tCount; ++nMargin)
        {
            tLeft += std::max<LRESULT>(0, SendMessageW(m_hEditor, nKSciGetMarginWidthN, nMargin, 0));
        }
        return tLeft;
    }

    void CaptureWrapViewport()
    {
        if (!m_hEditor || !m_bScintillaAvailable || !m_tActiveId)
        {
            m_tPendingWrapViewport.reset();
            return;
        }
        // 设置页内连续切换时，始终保留第一次切换前的锚点，不使用中间的过期几何。
        if (m_tPendingWrapViewport && m_tPendingWrapViewport->m_tDocument == *m_tActiveId)
        {
            return;
        }
        RECT tClient{};
        GetClientRect(m_hEditor, &tClient);
        auto tPosition = SendMessageW(m_hEditor, nKSciGetCurrentPos, 0, 0);
        const auto tX = SendMessageW(m_hEditor, nKSciPointXFromPosition, 0, tPosition);
        auto tY = SendMessageW(m_hEditor, nKSciPointYFromPosition, 0, tPosition);
        const auto tHeight = std::max<LRESULT>(1, SendMessageW(m_hEditor, nKSciTextHeight, 0, 0));
        const auto tLeft = TextLeftInset();
        if (tX < tLeft || tX >= tClient.right || tY < 0 || tY + tHeight > tClient.bottom)
        {
            // 光标已在屏幕外时，用户正在阅读别处，保留视口首个字符而非跳回光标。
            tPosition = SendMessageW(m_hEditor,
                                     nKSciPositionFromPointClose,
                                     std::clamp<LRESULT>(tLeft + 1, 0, std::max(0L, tClient.right - 1)),
                                     tHeight / 2);
            tY = 0;
        }
        m_tPendingWrapViewport = WrapViewportAnchor{
            *m_tActiveId, std::max<LRESULT>(0, tPosition), static_cast<int>(tY), detail::WindowDpi(m_hEditor)};
    }

    void AvoidFindBarForMatch(LRESULT nStart, LRESULT nEnd)
    {
        if (!m_tFindBar.Visible())
        {
            return;
        }
        RECT client{}, bar{};
        GetClientRect(m_hEditor, &client);
        GetClientRect(m_tFindBar.Hwnd(), &bar);
        const int nGap = detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd));
        const auto tHeight = static_cast<LONG>(std::max<LRESULT>(1, SendMessageW(m_hEditor, nKSciTextHeight, 0, 0)));
        const auto tX = static_cast<LONG>(SendMessageW(m_hEditor, nKSciPointXFromPosition, 0, nStart));
        const auto tY = static_cast<LONG>(SendMessageW(m_hEditor, nKSciPointYFromPosition, 0, nStart));
        const auto tEndX = static_cast<LONG>(SendMessageW(m_hEditor, nKSciPointXFromPosition, 0, nEnd));
        const auto tEndY = static_cast<LONG>(SendMessageW(m_hEditor, nKSciPointYFromPosition, 0, nEnd));
        RECT tMatch{tEndY == tY ? tX : 0,
                    std::max(0L, tY),
                    tEndY == tY ? std::max(tX + 2, tEndX) : client.right,
                    std::min(client.bottom, std::max(tY, tEndY) + tHeight)};
        const int nMaxTop = std::max(0L, client.bottom - bar.bottom - nGap);
        const int nNormalTop = std::min(nGap, nMaxTop);
        const auto tAt = [&](int nTop) -> RECT
        {
            return {std::max(0L, client.right - nGap - bar.right), nTop, client.right - nGap, nTop + bar.bottom};
        };
        RECT tIntersection{};
        int nTop = nNormalTop;
        auto tNormal = tAt(nTop);
        if (IntersectRect(&tIntersection, &tNormal, &tMatch))
        {
            const auto tChoose = [&](RECT tAvoid)
            {
                if (tAvoid.bottom + nGap <= nMaxTop)
                {
                    nTop = tAvoid.bottom + nGap;
                    return true;
                }
                if (tAvoid.top - nGap - bar.bottom >= 0)
                {
                    nTop = tAvoid.top - nGap - bar.bottom;
                    return true;
                }
                return false;
            };
            if (!tChoose(tMatch))
            {
                // 匹配跨越整个视口时优先露出开头；极矮视口保持零横向偏移。
                RECT first{tX, std::max(0L, tY), client.right, std::min(client.bottom, tY + tHeight)};
                (void)tChoose(first);
            }
        }
        m_nFindBarTop = nTop == nNormalTop ? std::nullopt : std::optional<int>(nTop);
        PlaceFindBar();
    }

    void RestoreWrapViewport()
    {
        if (!m_tPendingWrapViewport || m_bRestoringWrapViewport)
        {
            return;
        }
        if (m_tActiveId != m_tPendingWrapViewport->m_tDocument)
        {
            m_tPendingWrapViewport.reset();
            return;
        }
        RECT tClient{};
        GetClientRect(m_hEditor, &tClient);
        if (!IsWindowVisible(m_hEditor) || IsIconic(GetAncestor(m_hHwnd, GA_ROOT)) || tClient.right <= 0 ||
            tClient.bottom <= 0)
        {
            return;
        }
        m_bRestoringWrapViewport = true;
        struct TGuard
        {
            bool &m_bFlag;
            ~TGuard()
            {
                m_bFlag = false;
            }
        } tGuard{m_bRestoringWrapViewport};
        const auto tAnchor = *std::exchange(m_tPendingWrapViewport, std::nullopt);
        const auto tPosition =
            std::clamp<LRESULT>(tAnchor.position, 0, SendMessageW(m_hEditor, nKSciGetTextLength, 0, 0));
        RedrawWindow(m_hEditor, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        SendMessageW(m_hEditor, nKSciScrollRange, tPosition, tPosition);
        if (m_bWordWrap)
        {
            SendMessageW(m_hEditor, nKSciSetXOffset, 0, 0);
        }
        // 先完成目标段落折行，再按字节位置映射回新的显示行，不能复用旧显示行号。
        RedrawWindow(m_hEditor, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        const auto tHeight = std::max<LRESULT>(1, SendMessageW(m_hEditor, nKSciTextHeight, 0, 0));
        const auto tDisplayLine = SendMessageW(m_hEditor, nKSciGetFirstVisibleLine, 0, 0) +
                                  SendMessageW(m_hEditor, nKSciPointYFromPosition, 0, tPosition) / tHeight;
        const auto tTargetY = std::clamp<LRESULT>(MulDiv(tAnchor.m_nY, detail::WindowDpi(m_hEditor), tAnchor.m_nDpi),
                                                  0,
                                                  std::max<LRESULT>(0, tClient.bottom - tHeight));
        SendMessageW(m_hEditor, nKSciSetFirstVisibleLine, std::max<LRESULT>(0, tDisplayLine - tTargetY / tHeight), 0);
        AvoidFindBarForMatch(tPosition, tPosition);
        UpdateEditorScrollbarWindows();
    }

    void RevealSearchMatch(LRESULT nStart, LRESULT nEnd)
    {
        const auto tLine = SendMessageW(m_hEditor, nKSciLineFromPosition, nStart, 0);
        SendMessageW(m_hEditor, nKSciEnsureVisible, tLine, 0);
        if (nEnd > nStart)
        {
            SendMessageW(m_hEditor, nKSciEnsureVisible, SendMessageW(m_hEditor, nKSciLineFromPosition, nEnd - 1, 0), 0);
        }
        // 优先显示匹配的开头，而不是只滚动到选区末端；长行也不会把开头滚走。
        UpdateScrollWidthForCurrentLine();
        if (m_bWordWrap)
        {
            SendMessageW(m_hEditor, nKSciSetXOffset, 0, 0);
        }
        SendMessageW(m_hEditor, nKSciScrollRange, nEnd, nStart);
        RECT tClient{};
        GetClientRect(m_hEditor, &tClient);
        const int nLineHeight =
            static_cast<int>(std::max<LRESULT>(1, SendMessageW(m_hEditor, nKSciTextHeight, tLine, 0)));
        const auto tY = SendMessageW(m_hEditor, nKSciPointYFromPosition, 0, nStart);
        if (tY < nLineHeight || tY + nLineHeight > tClient.bottom - nLineHeight)
        {
            // 自动换行时同一文档行有多个显示行，定位到命中所在的那一段而非行首。
            const auto tDisplayLine =
                SendMessageW(m_hEditor, nKSciGetFirstVisibleLine, 0, 0) + std::max<LRESULT>(0, tY) / nLineHeight;
            const int nPreferredY = static_cast<int>(tClient.bottom) / 2;
            const int nUsableY = std::max(0, static_cast<int>(tClient.bottom) - nLineHeight * 2);
            SendMessageW(m_hEditor,
                         nKSciSetFirstVisibleLine,
                         std::max<LRESULT>(0, tDisplayLine - std::min(nPreferredY, nUsableY) / nLineHeight),
                         0);
        }
        // 只移动浮层避让匹配，尤其换行模式绝不能引入无法通过滚动条复位的 XOffset。
        if (m_bWordWrap)
        {
            SendMessageW(m_hEditor, nKSciSetXOffset, 0, 0);
        }
        AvoidFindBarForMatch(nStart, nEnd);
        UpdateEditorScrollbarWindows();
        InvalidateRect(m_hEditor, nullptr, FALSE);
    }

    bool FindText(std::wstring_view sQuery, bool bBackwards, bool bMatchCase, bool bRegex)
    {
        if (!ActiveDocument() || !m_bScintillaAvailable)
        {
            return false;
        }
        if (!SearchEncodingSupported(bRegex))
        {
            return false;
        }
        if (sQuery.empty())
        {
            m_tFindBar.Status(L"请输入查找内容");
            return false;
        }
        auto tBytes = SearchBytes(sQuery);
        if (!tBytes)
        {
            return false;
        }
        const LRESULT length = SendMessageW(m_hEditor, nKSciGetTextLength, 0, 0);
        LRESULT nStart = SendMessageW(m_hEditor, bBackwards ? nKSciGetSelectionStart : nKSciGetSelectionEnd, 0, 0);
        bool bWrap = false;
        if (bRegex && m_tLastSearchDocument == m_tActiveId && m_sLastSearchQuery == sQuery &&
            m_bLastSearchCase == bMatchCase && m_bLastSearchRegex && m_nLastSearchPosition == nStart &&
            SendMessageW(m_hEditor, nKSciGetSelectionStart, 0, 0) ==
                SendMessageW(m_hEditor, nKSciGetSelectionEnd, 0, 0))
        {
            const auto tNext =
                SendMessageW(m_hEditor, bBackwards ? nKSciPositionBefore : nKSciPositionAfter, nStart, 0);
            bWrap = tNext == nStart;
            nStart = tNext;
        }
        LRESULT nFound = bWrap ? -1 : SearchRange(*tBytes, nStart, bBackwards ? 0 : length, bMatchCase, bRegex);
        if (SendMessageW(m_hEditor, nKSciGetStatus, 0, 0) != 0)
        {
            m_tFindBar.Status(L"正则表达式无效", true);
            return false;
        }
        if (nFound < 0)
        {
            // 回绕必须搜索完整文档，不能在原光标处截断匹配正文。
            nFound = SearchRange(*tBytes, bBackwards ? length : 0, bBackwards ? 0 : length, bMatchCase, bRegex);
        }
        if (nFound < 0)
        {
            m_tFindBar.Status(L"未找到", true);
            return false;
        }
        const auto tEnd = SendMessageW(m_hEditor, nKSciGetTargetEnd, 0, 0);
        m_tLastSearchDocument = m_tActiveId;
        m_sLastSearchQuery = sQuery;
        m_bLastSearchCase = bMatchCase;
        m_bLastSearchRegex = bRegex;
        m_nLastSearchPosition = nFound == tEnd ? nFound : -1;
        SendMessageW(m_hEditor, nKSciSetSel, nFound, tEnd);
        RevealSearchMatch(nFound, tEnd);
        m_tFindBar.Status(L"已定位");
        return true;
    }

    std::size_t
    ReplaceText(std::wstring_view sQuery, std::wstring_view sReplacement, bool bAll, bool bMatchCase, bool bRegex)
    {
        auto *pDocument = ActiveDocument();
        if (!pDocument || !m_bScintillaAvailable || pDocument->m_tKind != EditorDocumentKind::Text ||
            pDocument->m_bReadOnly || pDocument->m_bSaving || pDocument->m_bClosing)
        {
            m_tFindBar.Status(L"当前文件不可修改", true);
            return 0;
        }
        if (sQuery.empty())
        {
            m_tFindBar.Status(L"请输入查找内容");
            return 0;
        }
        if (!SearchEncodingSupported(bRegex))
        {
            return 0;
        }
        auto tNeedle = SearchBytes(sQuery);
        auto tText = SearchBytes(sReplacement);
        if (!tNeedle || !tText)
        {
            return 0;
        }
        LRESULT length = SendMessageW(m_hEditor, nKSciGetTextLength, 0, 0);
        LRESULT nStart = 0;
        if (!bAll)
        {
            nStart = SendMessageW(m_hEditor, nKSciGetSelectionStart, 0, 0);
            const auto tEnd = SendMessageW(m_hEditor, nKSciGetSelectionEnd, 0, 0);
            // 前瞻等正则需要选区右侧的上下文；先在完整后文中匹配，再验证边界。
            const auto tSelected = SearchRange(*tNeedle, nStart, length, bMatchCase, bRegex);
            if (tSelected != nStart || SendMessageW(m_hEditor, nKSciGetTargetEnd, 0, 0) != tEnd)
            {
                if (!FindText(sQuery, false, bMatchCase, bRegex))
                {
                    return 0;
                }
                nStart = SendMessageW(m_hEditor, nKSciGetSelectionStart, 0, 0);
            }
        }
        // 批量修改只通知一次控制器，避免每个匹配都复制整篇正文并调度恢复缓存。
        const bool bWasDirty = pDocument->m_bDirty;
        m_bBatchReplacing = true;
        SendMessageW(m_hEditor, nKSciBeginUndoAction, 0, 0);
        std::size_t nCount{};
        bool invalid = false, too_large = false;
        for (;;)
        {
            const auto tFound = SearchRange(*tNeedle, nStart, length, bMatchCase, bRegex);
            if (SendMessageW(m_hEditor, nKSciGetStatus, 0, 0) != 0)
            {
                invalid = true;
                break;
            }
            if (tFound < 0)
            {
                break;
            }
            const auto tMatchEnd = SendMessageW(m_hEditor, nKSciGetTargetEnd, 0, 0);
            constexpr LRESULT nMaximum = 40 * 1024 * 1024;
            if (length - (tMatchEnd - tFound) + static_cast<LRESULT>(tText->size()) > nMaximum)
            {
                too_large = true;
                break;
            }
            const auto tWritten = SendMessageA(m_hEditor,
                                               bRegex ? nKSciReplaceTargetRe : nKSciReplaceTarget,
                                               tText->size(),
                                               reinterpret_cast<LPARAM>(tText->data()));
            if (tWritten < 0)
            {
                break;
            }
            ++nCount;
            length = SendMessageW(m_hEditor, nKSciGetTextLength, 0, 0);
            nStart = SendMessageW(m_hEditor, nKSciGetTargetEnd, 0, 0);
            if (length > nMaximum)
            {
                too_large = true;
                break;
            }
            if (!bAll)
            {
                SendMessageW(m_hEditor, nKSciSetSel, nStart, nStart);
                if (tMatchEnd == tFound)
                {
                    m_tLastSearchDocument = m_tActiveId;
                    m_sLastSearchQuery = sQuery;
                    m_bLastSearchCase = bMatchCase;
                    m_bLastSearchRegex = bRegex;
                    m_nLastSearchPosition = nStart;
                }
                break;
            }
            // 零长度正则必须跨过原文的一个完整字符，不搜索刚插入的内容。
            if (tMatchEnd == tFound)
            {
                const auto tAfter = SendMessageW(m_hEditor, nKSciPositionAfter, nStart, 0);
                if (tAfter <= nStart || nStart >= length)
                {
                    break;
                }
                nStart = tAfter;
            }
        }
        SendMessageW(m_hEditor, nKSciEndUndoAction, 0, 0);
        if (too_large && nCount != 0)
        {
            SendMessageW(m_hEditor, 2176 /* SCI_UNDO */, 0, 0);
            nCount = 0;
            pDocument->m_bDirty = bWasDirty;
        }
        m_bBatchReplacing = false;
        if (nCount != 0)
        {
            pDocument->m_bDirty = true;
            MarkTouchedLine(
                *pDocument,
                SendMessageW(m_hEditor, nKSciLineFromPosition, SendMessageW(m_hEditor, nKSciGetTargetEnd, 0, 0), 0));
            UpdateLineNumberMargin();
            ScheduleHorizontalScrollbarUpdate();
            UpdateStatus();
            InvokeSafely(m_tDocumentChanged, pDocument->m_tId);
            if (!bAll)
            {
                FindText(sQuery, false, bMatchCase, bRegex);
            }
        }
        m_tFindBar.Status(invalid     ? L"正则表达式无效"
                          : too_large ? L"替换后超出编辑大小限制，操作已取消"
                          : nCount    ? L"已替换 " + std::to_wstring(nCount) + L" 处"
                                      : L"未找到",
                          invalid || too_large || nCount == 0);
        return nCount;
    }

    void NavigateFromPath()
    {
        if (m_sSelectedServerId.empty())
        {
            return;
        }
        InvokeSafely(m_tPathChanged, m_sSelectedServerId, WindowText(m_hPathEdit));
    }

    void ChangeEncoding()
    {
        auto *pDocument = ActiveDocument();
        if (!pDocument || pDocument->m_tKind != EditorDocumentKind::Text || pDocument->m_bReadOnly ||
            pDocument->m_bSaving || pDocument->m_bClosing)
        {
            return;
        }
        const auto tTarget = SendMessageW(m_hEncodingSelector, CB_GETCURSEL, 0, 0) == 1 ? EditorTextEncoding::Gb2312
                                                                                        : EditorTextEncoding::Utf8;
        if (pDocument->m_tEncoding == tTarget)
        {
            return;
        }
        const auto tDocumentId = pDocument->m_tId;
        const std::weak_ptr<unsigned char> pWeak = m_pMemoryLifetime;
        // 模态提示会分发异步打开/关闭消息，回调也可切换或销毁页面。只携带稳定ID
        // 越过这些边界，返回后重新查找，不能沿用vector内的DocumentState指针。
        const auto tRestoreSelection = [this, tDocumentId, pWeak]
        {
            if (pWeak.expired() || m_tActiveId != tDocumentId)
            {
                return;
            }
            const auto *pCurrent = FindDocument(tDocumentId);
            if (!pCurrent)
            {
                return;
            }
            SendMessageW(m_hEncodingSelector,
                         CB_SETCURSEL,
                         pCurrent->m_tEncoding == EditorTextEncoding::Gb2312
                             ? 1
                             : (pCurrent->m_tEncoding == EditorTextEncoding::Legacy8Bit ? static_cast<WPARAM>(-1) : 0),
                         0);
        };
        SyncActiveContent();
        std::string sText = Text(*pDocument);
        if (pDocument->m_tEncoding == EditorTextEncoding::Legacy8Bit)
        {
            if (tTarget == EditorTextEncoding::Gb2312)
            {
                auto tDecoded = editor::DecodeGb2312(sText);
                if (!tDecoded)
                {
                    ::SLink::ui::ShowMessageDialog(
                        m_hHwnd, L"文件中含有无效的 GB2312 字节，无法切换编码。", L"SLink", MB_OK | MB_ICONERROR);
                    tRestoreSelection();
                    return;
                }
                sText = std::move(*tDecoded);
            }
            else if (!sText.empty() &&
                     MultiByteToWideChar(
                         CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0) <= 0)
            {
                ::SLink::ui::ShowMessageDialog(
                    m_hHwnd, L"文件内容不是有效的 UTF-8，请选择 GB2312 或保持原编码。", L"SLink", MB_OK | MB_ICONERROR);
                tRestoreSelection();
                return;
            }
        }
        if (tTarget == EditorTextEncoding::Gb2312 && !editor::EncodeGb2312(sText))
        {
            ::SLink::ui::ShowMessageDialog(
                m_hHwnd, L"文本含有 GB2312 无法表示的字符，切换后无法无损保存。", L"SLink", MB_OK | MB_ICONERROR);
            tRestoreSelection();
            return;
        }
        const bool bReload = pDocument->m_tEncoding == EditorTextEncoding::Legacy8Bit;
        pDocument->m_sContent = std::move(sText);
        pDocument->m_pSharedContent.reset();
        pDocument->m_bTextUnloaded = false;
        pDocument->m_tEncoding = tTarget;
        pDocument->m_bDirty = true;
        EditorSaveRequest tRequest{pDocument->m_tId, pDocument->m_sContent, pDocument->m_tEncoding, pDocument->m_tEol};
        const auto tCallback = m_tEncodingChanged;
        const auto tEpoch = m_nMemoryEpoch;
        if (bReload)
        {
            LoadActiveDocument();
        }
        if (pWeak.expired() || m_nMemoryEpoch != tEpoch || m_tActiveId != tDocumentId)
        {
            return;
        }
        InvokeSafely(tCallback, std::move(tRequest));
        if (pWeak.expired() || m_nMemoryEpoch != tEpoch || m_tActiveId != tDocumentId)
        {
            return;
        }
        pDocument = FindDocument(tDocumentId);
        if (!pDocument)
        {
            return;
        }
        if (m_bScintillaAvailable && !pDocument->m_sContent.empty())
        {
            std::string{}.swap(pDocument->m_sContent);
        }
        UpdateStatus();
        InvalidateRect(m_hHwnd, nullptr, FALSE);
        if (m_hEditor && IsWindowVisible(m_hEditor))
        {
            SetFocus(m_hEditor);
        }
    }

    TDocumentState *FindDocument(EditorDocumentId tId)
    {
        const auto tItem = std::find_if(m_arDocuments.begin(),
                                        m_arDocuments.end(),
                                        [tId](const TDocumentState &tDocument)
                                        {
                                            return tDocument.m_tId == tId;
                                        });
        return tItem == m_arDocuments.end() ? nullptr : &*tItem;
    }

    const TDocumentState *FindDocument(EditorDocumentId tId) const
    {
        const auto tItem = std::find_if(m_arDocuments.begin(),
                                        m_arDocuments.end(),
                                        [tId](const TDocumentState &tDocument)
                                        {
                                            return tDocument.m_tId == tId;
                                        });
        return tItem == m_arDocuments.end() ? nullptr : &*tItem;
    }

    std::wstring ResolveServerName(std::string_view sServerId) const
    {
        if (sServerId.empty())
        {
            return {};
        }
        const auto tServer = std::ranges::find(m_arServerOptions, sServerId, &EditorServerOption::id);
        if (tServer != m_arServerOptions.end())
        {
            return tServer->label;
        }
        return sServerId == "local://host" ? L"本地主机" : Utf8ToWide(sServerId);
    }

    void BindDocumentServer(TDocumentState &tDocument, std::string sServerId)
    {
        // 显示名在文档首次打开时做快照；切换侧栏选择或刷新服务器列表不会串到其他文件。
        if (sServerId.empty() && !tDocument.m_sServerId.empty())
        {
            return;
        }
        if (tDocument.m_sServerId == sServerId && !tDocument.m_sServerName.empty())
        {
            return;
        }
        tDocument.m_sServerId = std::move(sServerId);
        tDocument.m_sServerName = ResolveServerName(tDocument.m_sServerId);
    }

    TDocumentState *ActiveDocument()
    {
        return m_tActiveId ? FindDocument(*m_tActiveId) : nullptr;
    }

    const TDocumentState *ActiveDocument() const
    {
        return m_tActiveId ? FindDocument(*m_tActiveId) : nullptr;
    }

    int DocumentIndex(EditorDocumentId tId) const
    {
        for (std::size_t nIndex = 0; nIndex < m_arDocuments.size(); ++nIndex)
        {
            if (m_arDocuments[nIndex].m_tId == tId)
            {
                return static_cast<int>(nIndex);
            }
        }
        return -1;
    }

    void LoadEditorModules()
    {
        const std::filesystem::path sDirectory = detail::ExecutableDirectory();
        const std::filesystem::path sScintilla = sDirectory / L"Scintilla.dll";
        const std::filesystem::path sLexilla = sDirectory / L"Lexilla.dll";
        m_hScintillaModule = LoadLibraryW(sScintilla.c_str());
        if (std::filesystem::exists(sLexilla))
        {
            m_hLexillaModule = LoadLibraryW(sLexilla.c_str());
        }
    }

    bool EnsureEditorControl()
    {
        if (m_bEditorInitializationAttempted)
        {
            return m_bScintillaAvailable;
        }
        m_bEditorInitializationAttempted = true;
        struct TInitializationGuard
        {
            bool &m_bFlag;
            bool m_bPrevious;
            ~TInitializationGuard()
            {
                m_bFlag = m_bPrevious;
            }
        } tGuard{m_bLoadingDocument, std::exchange(m_bLoadingDocument, true)};
        // 原生编辑内核与语法库直到真正进入编辑页/打开文档才加载。
        // 其他页面的空闲运行不创建 Scintilla HWND、字体缓存或 Lexilla 静态对象。
        LoadEditorModules();
        if (!m_hScintillaModule)
        {
            return false;
        }
        m_hEditor = CreateWindowExW(0,
                                    L"Scintilla",
                                    L"",
                                    WS_CHILD | WS_TABSTOP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                    0,
                                    0,
                                    0,
                                    0,
                                    m_hHwnd,
                                    nullptr,
                                    m_hInstance,
                                    nullptr);
        if (!m_hEditor)
        {
            return false;
        }
        ConfigureScintilla();
        m_hEditorHorizontalScrollbar =
            CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 0, 0, m_hEditor, nullptr, m_hInstance, nullptr);
        m_hEditorVerticalScrollbar =
            CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 0, 0, m_hEditor, nullptr, m_hInstance, nullptr);
        if (!m_hEditorHorizontalScrollbar || !m_hEditorVerticalScrollbar)
        {
            DestroyWindow(m_hEditor);
            m_hEditor = m_hEditorHorizontalScrollbar = m_hEditorVerticalScrollbar = nullptr;
            return false;
        }
        SetWindowSubclass(
            m_hEditorHorizontalScrollbar, &Impl::EditorScrollbarSubclassProc, 2, reinterpret_cast<DWORD_PTR>(this));
        SetWindowSubclass(
            m_hEditorVerticalScrollbar, &Impl::EditorScrollbarSubclassProc, 3, reinterpret_cast<DWORD_PTR>(this));
        detail::ApplySelfDrawnTheme(m_hEditor);
        detail::SetControlFont(m_hEditor, m_hFont);
        Subclass(m_hEditor);
        m_bScintillaAvailable = true;
        return true;
    }

    TEditorScrollMetrics EditorScrollLayout() const
    {
        TEditorScrollMetrics tMetrics;
        if (!m_hEditor || !IsWindow(m_hEditor) || !m_tActiveId)
        {
            return tMetrics;
        }
        RECT tClient{};
        GetClientRect(m_hEditor, &tClient);
        const int nThickness = detail::ScaleForDpi(8, detail::WindowDpi(m_hEditor));
        const int nMinimumThumb = detail::ScaleForDpi(18, detail::WindowDpi(m_hEditor));
        const int nMarginCount = std::clamp(static_cast<int>(SendMessageW(m_hEditor, nKSciGetMargins, 0, 0)), 1, 32);
        int nLeftInset = std::max(0, static_cast<int>(SendMessageW(m_hEditor, nKSciGetMarginLeft, 0, 0)));
        for (int nMargin = 0; nMargin < nMarginCount; ++nMargin)
        {
            nLeftInset += std::max(0, static_cast<int>(SendMessageW(m_hEditor, nKSciGetMarginWidthN, nMargin, 0)));
        }
        const int nRightInset = std::max(0, static_cast<int>(SendMessageW(m_hEditor, nKSciGetMarginRight, 0, 0)));
        const int nEdgePadding = detail::ScaleForDpi(2, detail::WindowDpi(m_hEditor));
        tMetrics.m_nHorizontalPage =
            std::max(1, static_cast<int>(tClient.right - tClient.left) - nLeftInset - nRightInset - nEdgePadding * 2);
        const int nContentWidth = std::max(1, static_cast<int>(SendMessageW(m_hEditor, nKSciGetScrollWidth, 0, 0)));
        tMetrics.m_nHorizontalMax = m_bWordWrap ? 0 : std::max(0, nContentWidth - tMetrics.m_nHorizontalPage);
        tMetrics.m_nHorizontalPosition =
            std::clamp(static_cast<int>(SendMessageW(m_hEditor, nKSciGetXOffset, 0, 0)), 0, tMetrics.m_nHorizontalMax);
        tMetrics.m_bHorizontalVisible = tMetrics.m_nHorizontalMax > 0;

        const int nDocumentLines = std::max(1, static_cast<int>(SendMessageW(m_hEditor, nKSciGetLineCount, 0, 0)));
        // 自绘滚动条使用显示行总数，视觉折行不能被误当成只有一行而隐藏竖向滚动条。
        const int nLineCount =
            m_bWordWrap
                ? std::max(1,
                           static_cast<int>(SendMessageW(m_hEditor, nKSciVisibleFromDocLine, nDocumentLines - 1, 0) +
                                            SendMessageW(m_hEditor, nKSciWrapCount, nDocumentLines - 1, 0)))
                : nDocumentLines;
        tMetrics.m_nVerticalPage = std::max(1, static_cast<int>(SendMessageW(m_hEditor, nKSciLinesOnScreen, 0, 0)));
        tMetrics.m_nVerticalMax = std::max(0, nLineCount - tMetrics.m_nVerticalPage);
        tMetrics.m_nVerticalPosition = std::clamp(
            static_cast<int>(SendMessageW(m_hEditor, nKSciGetFirstVisibleLine, 0, 0)), 0, tMetrics.m_nVerticalMax);
        tMetrics.m_bVerticalVisible = tMetrics.m_nVerticalMax > 0;

        if (tMetrics.m_bHorizontalVisible)
        {
            tMetrics.m_tHorizontalTrack = {std::min<int>(tClient.right, tClient.left + nLeftInset + nEdgePadding),
                                           std::max<int>(tClient.top, tClient.bottom - nThickness),
                                           std::max<int>(tClient.left,
                                                         tClient.right - nRightInset -
                                                             (tMetrics.m_bVerticalVisible ? nThickness : 0) -
                                                             nEdgePadding),
                                           tClient.bottom};
            const int length =
                std::max(1, static_cast<int>(tMetrics.m_tHorizontalTrack.right - tMetrics.m_tHorizontalTrack.left));
            const int nThumbLength = std::clamp(
                length * tMetrics.m_nHorizontalPage / nContentWidth, std::min(nMinimumThumb, length), length);
            const int nTravel = std::max(0, length - nThumbLength);
            const int nOffset = tMetrics.m_nHorizontalMax > 0
                                    ? nTravel * tMetrics.m_nHorizontalPosition / tMetrics.m_nHorizontalMax
                                    : 0;
            tMetrics.m_tHorizontalThumb = {tMetrics.m_tHorizontalTrack.left + nOffset + 1,
                                           tMetrics.m_tHorizontalTrack.top + 1,
                                           tMetrics.m_tHorizontalTrack.left + nOffset + nThumbLength - 1,
                                           tMetrics.m_tHorizontalTrack.bottom - 1};
        }
        if (tMetrics.m_bVerticalVisible)
        {
            tMetrics.m_tVerticalTrack = {
                std::max<int>(tClient.left, tClient.right - nThickness),
                tClient.top,
                tClient.right,
                std::max<int>(tClient.top, tClient.bottom - (tMetrics.m_bHorizontalVisible ? nThickness : 0))};
            const int length =
                std::max(1, static_cast<int>(tMetrics.m_tVerticalTrack.bottom - tMetrics.m_tVerticalTrack.top));
            const int nThumbLength =
                std::clamp(length * tMetrics.m_nVerticalPage / nLineCount, std::min(nMinimumThumb, length), length);
            const int nTravel = std::max(0, length - nThumbLength);
            const int nOffset =
                tMetrics.m_nVerticalMax > 0 ? nTravel * tMetrics.m_nVerticalPosition / tMetrics.m_nVerticalMax : 0;
            tMetrics.m_tVerticalThumb = {tMetrics.m_tVerticalTrack.left + 1,
                                         tMetrics.m_tVerticalTrack.top + nOffset + 1,
                                         tMetrics.m_tVerticalTrack.right - 1,
                                         tMetrics.m_tVerticalTrack.top + nOffset + nThumbLength - 1};
        }
        return tMetrics;
    }

    int EstimatedTextWidth(std::string_view sText) const
    {
        std::size_t nMaximumColumns = 0;
        std::size_t nColumns = 0;
        for (std::size_t nIndex = 0; nIndex < sText.size();)
        {
            const unsigned char nLead = static_cast<unsigned char>(sText[nIndex]);
            if (nLead == '\r')
            {
                ++nIndex;
                continue;
            }
            if (nLead == '\n')
            {
                nMaximumColumns = std::max(nMaximumColumns, nColumns);
                nColumns = 0;
                ++nIndex;
                continue;
            }
            if (nLead == '\t')
            {
                nColumns += 4 - nColumns % 4;
                ++nIndex;
                continue;
            }
            std::uint32_t nCodepoint = nLead;
            std::size_t length = 1;
            if ((nLead & 0xE0U) == 0xC0U && nIndex + 1 < sText.size())
            {
                nCodepoint = ((nLead & 0x1FU) << 6U) | (static_cast<unsigned char>(sText[nIndex + 1]) & 0x3FU);
                length = 2;
            }
            else if ((nLead & 0xF0U) == 0xE0U && nIndex + 2 < sText.size())
            {
                nCodepoint = ((nLead & 0x0FU) << 12U) |
                             ((static_cast<unsigned char>(sText[nIndex + 1]) & 0x3FU) << 6U) |
                             (static_cast<unsigned char>(sText[nIndex + 2]) & 0x3FU);
                length = 3;
            }
            else if ((nLead & 0xF8U) == 0xF0U && nIndex + 3 < sText.size())
            {
                nCodepoint = ((nLead & 0x07U) << 18U) |
                             ((static_cast<unsigned char>(sText[nIndex + 1]) & 0x3FU) << 12U) |
                             ((static_cast<unsigned char>(sText[nIndex + 2]) & 0x3FU) << 6U) |
                             (static_cast<unsigned char>(sText[nIndex + 3]) & 0x3FU);
                length = 4;
            }
            const bool bWide =
                nCodepoint >= 0x1100U &&
                (nCodepoint <= 0x115FU || nCodepoint == 0x2329U || nCodepoint == 0x232AU ||
                 (nCodepoint >= 0x2E80U && nCodepoint <= 0xA4CFU) || (nCodepoint >= 0xAC00U && nCodepoint <= 0xD7A3U) ||
                 (nCodepoint >= 0xF900U && nCodepoint <= 0xFAFFU) || (nCodepoint >= 0xFE10U && nCodepoint <= 0xFE6FU) ||
                 (nCodepoint >= 0xFF00U && nCodepoint <= 0xFF60U) ||
                 (nCodepoint >= 0x1F300U && nCodepoint <= 0x1FAFFU));
            nColumns += bWide ? 2U : 1U;
            nIndex += length;
        }
        nMaximumColumns = std::max(nMaximumColumns, nColumns);
        const int nCellWidth = std::max(
            1,
            static_cast<int>(SendMessageA(m_hEditor, nKSciTextWidth, tKStyleDefault, reinterpret_cast<LPARAM>("0"))));
        const std::size_t nMaximumPixels = static_cast<std::size_t>((std::numeric_limits<int>::max)() - 32);
        const std::size_t nPixels = std::min(nMaximumPixels, nMaximumColumns * static_cast<std::size_t>(nCellWidth));
        return std::max(1, static_cast<int>(nPixels) + 16);
    }

    void UpdateScrollWidthForCurrentLine() const
    {
        if (!m_hEditor || !IsWindow(m_hEditor))
        {
            return;
        }
        const LRESULT nPosition = SendMessageW(m_hEditor, nKSciGetCurrentPos, 0, 0);
        const LRESULT nLine = SendMessageW(m_hEditor, nKSciLineFromPosition, nPosition, 0);
        const LRESULT length = SendMessageW(m_hEditor, nKSciLineLength, nLine, 0);
        if (length <= 0 || length > (std::numeric_limits<int>::max)() - 1)
        {
            return;
        }
        std::string sText(static_cast<std::size_t>(length) + 1, '\0');
        const LRESULT nCopied = SendMessageA(m_hEditor, nKSciGetLine, nLine, reinterpret_cast<LPARAM>(sText.data()));
        if (nCopied <= 0)
        {
            return;
        }
        sText.resize(static_cast<std::size_t>(nCopied));
        const int nRequired = EstimatedTextWidth(sText);
        const int nCurrent = static_cast<int>(SendMessageW(m_hEditor, nKSciGetScrollWidth, 0, 0));
        if (nRequired > nCurrent)
        {
            SendMessageW(m_hEditor, nKSciSetScrollWidth, nRequired, 0);
        }
    }

    void PaintEditorScrollbar(HWND hScrollbar, bool bHorizontal) const
    {
        const TEditorScrollMetrics tMetrics = EditorScrollLayout();
        PAINTSTRUCT tPaint{};
        const HDC hDc = BeginPaint(hScrollbar, &tPaint);
        RECT tClient{};
        GetClientRect(hScrollbar, &tClient);
        const HBRUSH hTrack = CreateSolidBrush(theme::kPanelAltColor);
        FillRect(hDc, &tClient, hTrack);
        const HBRUSH hThumbBrush = CreateSolidBrush(theme::kPanelHoverColor);
        const HGDIOBJ hOldBrush = SelectObject(hDc, hThumbBrush);
        const HGDIOBJ hOldPen = SelectObject(hDc, GetStockObject(NULL_PEN));
        const int nRadius = detail::ScaleForDpi(5, detail::WindowDpi(m_hEditor));
        RECT tThumbRect = bHorizontal ? tMetrics.m_tHorizontalThumb : tMetrics.m_tVerticalThumb;
        const RECT tOrigin = bHorizontal ? tMetrics.m_tHorizontalTrack : tMetrics.m_tVerticalTrack;
        OffsetRect(&tThumbRect, -tOrigin.left, -tOrigin.top);
        if ((bHorizontal && tMetrics.m_bHorizontalVisible) || (!bHorizontal && tMetrics.m_bVerticalVisible))
        {
            RoundRect(hDc, tThumbRect.left, tThumbRect.top, tThumbRect.right, tThumbRect.bottom, nRadius, nRadius);
        }
        SelectObject(hDc, hOldPen);
        SelectObject(hDc, hOldBrush);
        DeleteObject(hThumbBrush);
        DeleteObject(hTrack);
        EndPaint(hScrollbar, &tPaint);
    }

    void UpdateEditorScrollbarWindows() const
    {
        if (!m_hEditorHorizontalScrollbar || !m_hEditorVerticalScrollbar)
        {
            return;
        }
        const TEditorScrollMetrics tMetrics = EditorScrollLayout();
        const auto tUpdate = [](HWND hWindow,
                                const RECT &tBounds,
                                const RECT &tThumb,
                                bool bVisible,
                                TEditorScrollbarWindowState &tState)
        {
            if (!bVisible)
            {
                if (!tState.m_bInitialized || tState.m_bVisible)
                {
                    ShowWindow(hWindow, SW_HIDE);
                }
                tState = {tBounds, tThumb, false, true};
                return;
            }
            const bool bBoundsChanged = !tState.m_bInitialized || !EqualRect(&tState.m_tBounds, &tBounds);
            const bool bThumbChanged = !tState.m_bInitialized || !EqualRect(&tState.m_tThumb, &tThumb);
            const bool bVisibilityChanged = !tState.m_bInitialized || !tState.m_bVisible;
            if (bBoundsChanged)
            {
                SetWindowPos(hWindow,
                             HWND_TOP,
                             tBounds.left,
                             tBounds.top,
                             std::max<LONG>(1, tBounds.right - tBounds.left),
                             std::max<LONG>(1, tBounds.bottom - tBounds.top),
                             SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
            if (bVisibilityChanged)
            {
                ShowWindow(hWindow, SW_SHOWNOACTIVATE);
            }
            if (bBoundsChanged || bThumbChanged || bVisibilityChanged)
            {
                InvalidateRect(hWindow, nullptr, FALSE);
            }
            tState = {tBounds, tThumb, true, true};
        };
        tUpdate(m_hEditorHorizontalScrollbar,
                tMetrics.m_tHorizontalTrack,
                tMetrics.m_tHorizontalThumb,
                tMetrics.m_bHorizontalVisible,
                m_tHorizontalScrollbarState);
        tUpdate(m_hEditorVerticalScrollbar,
                tMetrics.m_tVerticalTrack,
                tMetrics.m_tVerticalThumb,
                tMetrics.m_bVerticalVisible,
                m_tVerticalScrollbarState);
    }

    bool BeginEditorScroll(POINT tPoint)
    {
        const TEditorScrollMetrics tMetrics = EditorScrollLayout();
        if (tMetrics.m_bHorizontalVisible && PtInRect(&tMetrics.m_tHorizontalTrack, tPoint))
        {
            if (PtInRect(&tMetrics.m_tHorizontalThumb, tPoint))
            {
                m_tEditorScrollDrag = EditorScrollDrag::horizontal;
                m_nEditorScrollDragOffset = tPoint.x - tMetrics.m_tHorizontalThumb.left;
                SetCapture(m_hEditor);
            }
            else
            {
                const int nDirection = tPoint.x < tMetrics.m_tHorizontalThumb.left ? -1 : 1;
                SendMessageW(m_hEditor,
                             nKSciSetXOffset,
                             std::clamp(tMetrics.m_nHorizontalPosition + nDirection * tMetrics.m_nHorizontalPage,
                                        0,
                                        tMetrics.m_nHorizontalMax),
                             0);
            }
            UpdateEditorScrollbarWindows();
            return true;
        }
        if (tMetrics.m_bVerticalVisible && PtInRect(&tMetrics.m_tVerticalTrack, tPoint))
        {
            if (PtInRect(&tMetrics.m_tVerticalThumb, tPoint))
            {
                m_tEditorScrollDrag = EditorScrollDrag::vertical;
                m_nEditorScrollDragOffset = tPoint.y - tMetrics.m_tVerticalThumb.top;
                SetCapture(m_hEditor);
            }
            else
            {
                const int nDirection = tPoint.y < tMetrics.m_tVerticalThumb.top ? -1 : 1;
                SendMessageW(m_hEditor, nKSciLineScroll, 0, nDirection * tMetrics.m_nVerticalPage);
            }
            UpdateEditorScrollbarWindows();
            return true;
        }
        return false;
    }

    void UpdateEditorScroll(POINT tPoint)
    {
        const TEditorScrollMetrics tMetrics = EditorScrollLayout();
        if (m_tEditorScrollDrag == EditorScrollDrag::horizontal && tMetrics.m_bHorizontalVisible)
        {
            const int nThumbLength =
                static_cast<int>(tMetrics.m_tHorizontalThumb.right - tMetrics.m_tHorizontalThumb.left);
            const int nTravel = std::max(
                1,
                static_cast<int>(tMetrics.m_tHorizontalTrack.right - tMetrics.m_tHorizontalTrack.left) - nThumbLength);
            const int nOffset = std::clamp(
                static_cast<int>(tPoint.x - tMetrics.m_tHorizontalTrack.left) - m_nEditorScrollDragOffset, 0, nTravel);
            SendMessageW(m_hEditor, nKSciSetXOffset, nOffset * tMetrics.m_nHorizontalMax / nTravel, 0);
        }
        else if (m_tEditorScrollDrag == EditorScrollDrag::vertical && tMetrics.m_bVerticalVisible)
        {
            const int nThumbLength = static_cast<int>(tMetrics.m_tVerticalThumb.bottom - tMetrics.m_tVerticalThumb.top);
            const int nTravel = std::max(
                1, static_cast<int>(tMetrics.m_tVerticalTrack.bottom - tMetrics.m_tVerticalTrack.top) - nThumbLength);
            const int nOffset = std::clamp(
                static_cast<int>(tPoint.y - tMetrics.m_tVerticalTrack.top) - m_nEditorScrollDragOffset, 0, nTravel);
            const int nTarget = nOffset * tMetrics.m_nVerticalMax / nTravel;
            SendMessageW(m_hEditor, nKSciLineScroll, 0, nTarget - tMetrics.m_nVerticalPosition);
        }
        UpdateEditorScrollbarWindows();
    }

    void EndEditorScroll()
    {
        m_tEditorScrollDrag = EditorScrollDrag::none;
        if (GetCapture() == m_hEditor)
        {
            ReleaseCapture();
        }
        UpdateEditorScrollbarWindows();
    }

    void ScrollEditorHorizontally(int nWheelDelta) const
    {
        const TEditorScrollMetrics tMetrics = EditorScrollLayout();
        if (!tMetrics.m_bHorizontalVisible || nWheelDelta == 0)
        {
            return;
        }
        const int nStep = detail::ScaleForDpi(48, detail::WindowDpi(m_hEditor));
        int nPixels = MulDiv(nWheelDelta, nStep, WHEEL_DELTA);
        if (nPixels == 0)
        {
            nPixels = nWheelDelta > 0 ? 1 : -1;
        }
        SendMessageW(m_hEditor,
                     nKSciSetXOffset,
                     std::clamp(tMetrics.m_nHorizontalPosition + nPixels, 0, tMetrics.m_nHorizontalMax),
                     0);
        UpdateEditorScrollbarWindows();
    }

    void ConfigureScintilla() const
    {
        const bool bDark = theme::IsDark();
        const COLORREF tEditorBackground = theme::TerminalBackgroundColor();
        const COLORREF tMarginBackground = tEditorBackground;
        const COLORREF tMarginForeground = bDark ? RGB(105, 108, 115) : RGB(135, 139, 146);
        const auto *pDocument = ActiveDocument();
        SendMessageW(m_hEditor, nKSciSetWrapMode, m_bWordWrap ? 1 /* SC_WRAP_WORD */ : 0, 0);
        SendMessageW(m_hEditor,
                     nKSciSetCodePage,
                     pDocument && pDocument->m_tEncoding == EditorTextEncoding::Legacy8Bit ? 0 : nKScCpUtf8,
                     0);
        SendMessageW(m_hEditor, nKSciStyleSetFore, tKStyleDefault, theme::kTextColor);
        SendMessageW(m_hEditor, nKSciStyleSetBack, tKStyleDefault, tEditorBackground);
        SendMessageA(m_hEditor, nKSciStyleSetFont, tKStyleDefault, reinterpret_cast<LPARAM>("Consolas"));
        SendMessageW(m_hEditor, nKSciStyleSetSize, tKStyleDefault, 11);
        SendMessageW(m_hEditor, nKSciStyleSetBold, tKStyleDefault, FALSE);
        SendMessageW(m_hEditor, nKSciStyleClearAll, 0, 0);
        SendMessageW(m_hEditor, nKSciStyleSetFore, tKStyleLineNumber, tMarginForeground);
        SendMessageW(m_hEditor, nKSciStyleSetBack, tKStyleLineNumber, tMarginBackground);
        SendMessageA(m_hEditor, nKSciStyleSetFont, tKStyleLineNumber, reinterpret_cast<LPARAM>("Consolas"));
        SendMessageW(m_hEditor, nKSciStyleSetSize, tKStyleLineNumber, 9);
        // 跟随 STYLE_DEFAULT 背景，深色主题下不再出现系统默认的白边。
        SendMessageW(m_hEditor, 2240 /* SCI_SETMARGINTYPEN */, 1, 2 /* SC_MARGIN_BACK */);
        SendMessageW(m_hEditor, 2244 /* SCI_SETMARGINMASKN */, 1, nKChangeMarkerMask);
        SendMessageW(m_hEditor, nKSciSetMarginWidthN, 1, detail::ScaleForDpi(4, detail::WindowDpi(m_hHwnd)));
        for (int nMarker : {23, 24, nKRestoredChangeMarker})
        {
            SendMessageW(m_hEditor, nKSciMarkerDefine, nMarker, 27 /* SC_MARK_LEFTRECT */);
            SendMessageW(m_hEditor, nKSciMarkerSetBack, nMarker, bDark ? RGB(112, 162, 226) : RGB(53, 108, 183));
        }
        SendMessageW(m_hEditor, nKSciSetCaretFore, theme::kTextColor, 0);
        // 搜索时键盘焦点在查找框，仍需保留清晰的正文选区。用不透明底层配色，
        // 不再把高亮半透明地盖在字形上，也不让系统失焦灰色吞掉选区。
        SendMessageW(m_hEditor, nKSciSetSelectionLayer, 0 /* SC_LAYER_BASE */, 0);
        const auto tSelectionText = bDark ? RGB(255, 255, 255) : RGB(20, 35, 54);
        const auto tSelectionBack = bDark ? RGB(48, 88, 143) : RGB(185, 213, 249);
        const auto tInactiveBack = bDark ? RGB(48, 76, 112) : RGB(202, 220, 244);
        for (const int nElement : {10, 12, 16, 18})
        {
            SendMessageW(m_hEditor, nKSciSetElementColour, nElement, tSelectionText | 0xff000000U);
        }
        for (const int nElement : {11, 13})
        {
            SendMessageW(m_hEditor, nKSciSetElementColour, nElement, tSelectionBack | 0xff000000U);
        }
        for (const int nElement : {17, 19})
        {
            SendMessageW(m_hEditor, nKSciSetElementColour, nElement, tInactiveBack | 0xff000000U);
        }
        SendMessageW(m_hEditor, nKSciSetCaretLineVisible, TRUE, 0);
        SendMessageW(m_hEditor, nKSciSetCaretLineBack, bDark ? RGB(43, 45, 49) : RGB(237, 240, 244), 0);
        // 当前行底色也放到文字下层，不能再用半透明覆盖层压暗选区及选中文字。
        SendMessageW(m_hEditor, nKSciSetCaretLineLayer, 0 /* SC_LAYER_BASE */, 0);
        SendMessageW(m_hEditor, nKSciSetMarginLeft, 0, detail::ScaleForDpi(4, detail::WindowDpi(m_hHwnd)));
        SendMessageW(m_hEditor, nKSciSetMarginRight, 0, detail::ScaleForDpi(8, detail::WindowDpi(m_hHwnd)));
        SendMessageW(m_hEditor, nKSciSetExtraAscent, detail::ScaleForDpi(1, detail::WindowDpi(m_hHwnd)), 0);
        SendMessageW(m_hEditor, nKSciSetExtraDescent, detail::ScaleForDpi(1, detail::WindowDpi(m_hHwnd)), 0);
        if (!m_tActiveId)
        {
            SendMessageW(m_hEditor, nKSciSetScrollWidth, 1, 0);
        }
        SendMessageW(m_hEditor, nKSciSetScrollWidthTracking, TRUE, 0);
        SendMessageW(m_hEditor, nKSciSetHScrollBar, FALSE, 0);
        SendMessageW(m_hEditor, nKSciSetVScrollBar, FALSE, 0);
        UpdateLineNumberMargin();
        UpdateHorizontalScrollbar();
    }

    void UpdateLineNumberMargin() const
    {
        if (!m_hEditor)
        {
            return;
        }
        const auto tLineCount = std::max<LRESULT>(1, SendMessageW(m_hEditor, nKSciGetLineCount, 0, 0));
        const std::size_t nDigits = std::max<std::size_t>(2, std::to_string(tLineCount).size());
        const std::string sSample(nDigits, '9');
        const int nTextWidth = static_cast<int>(
            SendMessageA(m_hEditor, nKSciTextWidth, tKStyleLineNumber, reinterpret_cast<LPARAM>(sSample.c_str())));
        SendMessageW(m_hEditor, nKSciSetMarginWidthN, 0, std::max(24, nTextWidth + 8));
    }

    void UpdateHorizontalScrollbar() const
    {
        if (!m_hEditor || !IsWindow(m_hEditor))
        {
            return;
        }
        RECT tClient{};
        GetClientRect(m_hEditor, &tClient);
        const int nMarginWidth = static_cast<int>(SendMessageW(m_hEditor, nKSciGetMarginWidthN, 0, 0));
        const int nViewportWidth = std::max(1, static_cast<int>(tClient.right - tClient.left) - nMarginWidth);
        const int nContentWidth = static_cast<int>(SendMessageW(m_hEditor, nKSciGetScrollWidth, 0, 0));
        (void)nContentWidth;
        (void)nViewportWidth;
        UpdateEditorScrollbarWindows();
    }

    void ScheduleHorizontalScrollbarUpdate()
    {
        if (!m_hHwnd || m_bHorizontalScrollUpdatePending)
        {
            return;
        }
        m_bHorizontalScrollUpdatePending = PostMessageW(m_hHwnd, nKUpdateHorizontalScrollbarMessage, 0, 0) != FALSE;
    }

    void ConfigureLexer(const TDocumentState &tDocument) const
    {
        if (!m_hLexillaModule || tDocument.m_tKind != EditorDocumentKind::Text)
        {
            SendMessageW(m_hEditor, nKSciSetILexer, 0, 0);
            return;
        }
        const char *pLexerName = LexerNameFor(tDocument.m_sTitle);
        if (!pLexerName)
        {
            SendMessageW(m_hEditor, nKSciSetILexer, 0, 0);
            return;
        }
        using CreateLexerFn = void *(__cdecl *)(const char *);
        const auto tCreateLexer = reinterpret_cast<CreateLexerFn>(GetProcAddress(m_hLexillaModule, "CreateLexer"));
        if (!tCreateLexer)
        {
            return;
        }
        void *pLexer = tCreateLexer(pLexerName);
        SendMessageW(m_hEditor, nKSciSetILexer, 0, reinterpret_cast<LPARAM>(pLexer));
        SendMessageW(m_hEditor, nKSciColourise, 0, -1);
    }

    std::string EditorText() const
    {
        if (!m_bScintillaAvailable || !m_hEditor)
        {
            return {};
        }
        const LRESULT nRawLength = SendMessageW(m_hEditor, nKSciGetTextLength, 0, 0);
        if (nRawLength <= 0)
        {
            return {};
        }
        const auto tLength = static_cast<std::size_t>(nRawLength);
        if (tLength >= static_cast<std::size_t>((std::numeric_limits<int>::max)()))
        {
            return {};
        }
        std::string sResult(tLength + 1U, '\0');
        const LRESULT nCopied =
            SendMessageA(m_hEditor, nKSciGetText, tLength + 1U, reinterpret_cast<LPARAM>(sResult.data()));
        if (nCopied <= 0)
        {
            return {};
        }
        // SCI_GETTEXTLENGTH is authoritative and excludes the terminator.
        sResult.resize(tLength);
        return sResult;
    }

    static const std::string &Text(const TDocumentState &tDocument)
    {
        return tDocument.m_pSharedContent ? *tDocument.m_pSharedContent : tDocument.m_sContent;
    }

    bool EnsureDocumentText(EditorDocumentId tId)
    {
        auto *pDocument = FindDocument(tId);
        if (!pDocument)
        {
            return false;
        }
        if (!pDocument->m_bTextUnloaded)
        {
            return true;
        }
        if (m_bMemoryCallbackActive)
        {
            return false;
        }
        const std::weak_ptr<unsigned char> pWeak = m_pMemoryLifetime;
        const auto tEpoch = m_nMemoryEpoch;
        try
        {
            const auto tReload = pDocument->m_pReloadContent;
            m_bMemoryCallbackActive = true;
            auto tLoaded = tReload ? tReload() : nullptr;
            if (pWeak.expired())
            {
                return false;
            }
            m_bMemoryCallbackActive = false;
            if (m_nMemoryEpoch != tEpoch)
            {
                return false;
            }
            pDocument = FindDocument(tId);
            if (!pDocument || !pDocument->m_bTextUnloaded)
            {
                return false;
            }
            if (!tLoaded)
            {
                throw std::runtime_error("Local editor snapshot is unavailable");
            }
            pDocument->m_pSharedContent = std::move(tLoaded);
            pDocument->m_bTextUnloaded = false;
            ++m_nMemoryEpoch;
            return true;
        }
        catch (const std::exception &tError)
        {
            if (pWeak.expired())
            {
                return false;
            }
            m_bMemoryCallbackActive = false;
            if (m_nMemoryEpoch != tEpoch)
            {
                return false;
            }
            m_sDocumentLoadError = L"本地缓存读取失败，当前内容保持不变 · " + Utf8ToWide(tError.what());
            UpdateStatus();
            return false;
        }
        catch (...)
        {
            if (!pWeak.expired())
            {
                m_bMemoryCallbackActive = false;
            }
            return false;
        }
    }

    void ReclaimInactiveCleanDocuments(std::size_t nBudgetBytes) noexcept
    try
    {
        if (m_bMemoryCallbackActive)
        {
            return;
        }
        struct TCandidate
        {
            EditorDocumentId m_tId{};
            std::uint64_t m_nLastUse{};
        };
        std::vector<TCandidate> arCandidates;
        std::size_t nRetained{};
        for (const auto &tDocument : m_arDocuments)
        {
            if (m_tActiveId == tDocument.m_tId || tDocument.m_bDirty || tDocument.m_bSaving || tDocument.m_bClosing ||
                tDocument.m_tKind != EditorDocumentKind::Text || !tDocument.m_pReloadContent ||
                !tDocument.m_bReleaseCleanContent || tDocument.m_bTextUnloaded)
            {
                continue;
            }
            nRetained += Text(tDocument).capacity();
            arCandidates.push_back({tDocument.m_tId, tDocument.m_nLastUse});
        }
        std::ranges::sort(arCandidates, {}, &TCandidate::m_nLastUse);
        const std::weak_ptr<unsigned char> pWeak = m_pMemoryLifetime;
        for (const auto &tCandidate : arCandidates)
        {
            if (pWeak.expired())
            {
                return;
            }
            if (nRetained <= nBudgetBytes)
            {
                break;
            }
            auto *pDocument = FindDocument(tCandidate.m_tId);
            if (!pDocument || m_tActiveId == pDocument->m_tId || pDocument->m_bDirty || pDocument->m_bSaving ||
                pDocument->m_bClosing || pDocument->m_bTextUnloaded)
            {
                continue;
            }
            const auto tRelease = pDocument->m_bReleaseCleanContent;
            const auto tEpoch = m_nMemoryEpoch;
            m_bMemoryCallbackActive = true;
            bool bReleased{};
            try
            {
                bReleased = tRelease();
            }
            catch (...)
            {
                if (pWeak.expired())
                {
                    return;
                }
                m_bMemoryCallbackActive = false;
                throw;
            }
            if (pWeak.expired())
            {
                return;
            }
            m_bMemoryCallbackActive = false;
            if (m_nMemoryEpoch != tEpoch)
            {
                return; // 回调已重开/关闭/编辑文档，旧结果无权卸载新版本。
            }
            pDocument = FindDocument(tCandidate.m_tId);
            if (!bReleased || !pDocument || m_tActiveId == pDocument->m_tId || pDocument->m_bDirty ||
                pDocument->m_bSaving || pDocument->m_bClosing || pDocument->m_bTextUnloaded)
            {
                continue;
            }
            nRetained -= Text(*pDocument).capacity();
            std::string{}.swap(pDocument->m_sContent);
            pDocument->m_pSharedContent.reset();
            pDocument->m_bTextUnloaded = true;
            ++m_nMemoryEpoch;
        }
    }
    catch (...)
    {
        // 回收只是优化，OOM或外部租约拒绝时继续保留文档，不阻断标签切换。
        core::LogWarn(L"SLink: inactive editor cache reclamation deferred.\n");
    }

    void SyncActiveContent()
    {
        auto *pDocument = ActiveDocument();
        if (!pDocument || pDocument->m_tKind != EditorDocumentKind::Text || !m_bScintillaAvailable)
        {
            return;
        }
        if (pDocument->m_bDirty || !pDocument->m_pSharedContent)
        {
            ++m_nMemoryEpoch;
            pDocument->m_sContent = EditorText();
            pDocument->m_pSharedContent.reset();
        }
        pDocument->m_arChangedLines.clear();
        for (LRESULT nLine = SendMessageW(m_hEditor, nKSciMarkerNext, 0, nKChangeMarkerMask); nLine >= 0;
             nLine = SendMessageW(m_hEditor, nKSciMarkerNext, nLine + 1, nKChangeMarkerMask))
        {
            pDocument->m_arChangedLines.push_back(static_cast<int>(nLine));
        }
    }

    void MarkTouchedLine(TDocumentState &tDocument, LRESULT nLine)
    {
        // 防止同一行每次输入都分配一个 marker handle；大量修改的完整标记由原生
        // change-history 绘制，跨标签锚点另设预算，避免额外内存随编辑次数无界增长。
        if (tDocument.m_nTouchedMarkCount < 16384 &&
            (SendMessageW(m_hEditor, 2046 /* SCI_MARKERGET */, nLine, 0) & (1U << nKRestoredChangeMarker)) == 0)
        {
            if (SendMessageW(m_hEditor, nKSciMarkerAdd, nLine, nKRestoredChangeMarker) >= 0)
            {
                ++tDocument.m_nTouchedMarkCount;
            }
        }
    }

    void UpdateStatus() const
    {
        const auto *pDocument = ActiveDocument();
        if (!pDocument)
        {
            SetWindowTextW(m_hStatusBar, L"未打开文件");
            SetWindowTextW(m_hStatusDetails, m_sDocumentLoadError.c_str());
            return;
        }
        std::wstring sStatus;
        if (pDocument->m_tKind == EditorDocumentKind::Binary)
        {
            sStatus = L"二进制 • 十六进制只读预览";
            if (pDocument->m_bPreviewTruncated)
            {
                sStatus.append(L" • 前 256 KB");
            }
        }
        else if (pDocument->m_tKind == EditorDocumentKind::ReadOnlyLarge)
        {
            sStatus = EncodingLabel(pDocument->m_tEncoding);
            sStatus.append(L" • ");
            sStatus.append(EolLabel(pDocument->m_tEol));
            sStatus.append(L" • 大文件只读（超过 20 MB）");
        }
        else
        {
            if (m_bScintillaAvailable && m_hEditor && IsWindowVisible(m_hEditor))
            {
                const LRESULT nPosition = SendMessageW(m_hEditor, nKSciGetCurrentPos, 0, 0);
                const LRESULT nLine = SendMessageW(m_hEditor, nKSciLineFromPosition, nPosition, 0);
                const LRESULT nColumn = SendMessageW(m_hEditor, nKSciGetColumn, nPosition, 0);
                sStatus.append(L"行 ");
                sStatus.append(std::to_wstring(nLine + 1));
                sStatus.append(L"，列 ");
                sStatus.append(std::to_wstring(nColumn + 1));
            }
            if (!sStatus.empty())
            {
                sStatus += L" · ";
            }
            sStatus += EolLabel(pDocument->m_tEol);
            if (pDocument->m_bReadOnly)
            {
                sStatus += L" · 只读";
            }
            else if (pDocument->m_bDirty)
            {
                sStatus += L" · 已修改";
            }
            if (pDocument->m_bReadOnly || pDocument->m_tEncoding == EditorTextEncoding::Utf8Bom ||
                pDocument->m_tEncoding == EditorTextEncoding::Legacy8Bit)
            {
                sStatus += L" · " + EncodingLabel(pDocument->m_tEncoding);
            }
        }
        if (pDocument->m_bClosing)
        {
            sStatus.append(L" • 正在保留恢复缓存…");
        }
        else if (pDocument->m_bSaving)
        {
            sStatus.append(L" • 正在保存…");
        }
        const std::wstring sLocation = pDocument->m_sServerName.empty()
                                           ? pDocument->m_sTitle
                                           : pDocument->m_sServerName + L" · " + pDocument->m_sTitle;
        SetWindowTextW(m_hStatusBar, sLocation.c_str());
        SetWindowTextW(m_hStatusDetails, m_sDocumentLoadError.empty() ? sStatus.c_str() : m_sDocumentLoadError.c_str());
    }

    void UpdateConflictBar()
    {
        const auto *pDocument = ActiveDocument();
        m_bConflictVisible = pDocument && !pDocument->m_sConflict.empty();
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        Layout(tRect.right, tRect.bottom);
        InvalidateRect(m_hHwnd, nullptr, FALSE);
    }

    // 仅用于更换整份文档（含关闭最后一页），不是页面显隐。原先 SETTEXT 会将旧文本
    // 保存到撤销栈，然后又立即清空；载入期间暂停记录，避免同时保留两份大文件。
    void LoadEditorSnapshot(const char *pText) const
    {
        const auto bUndo = SendMessageW(m_hEditor, 2019 /* SCI_GETUNDOCOLLECTION */, 0, 0);
        SendMessageW(m_hEditor, nKSciSetChangeHistory, 0, 0);
        SendMessageW(m_hEditor, 2012 /* SCI_SETUNDOCOLLECTION */, FALSE, 0);
        SendMessageW(m_hEditor, 2075 /* SCI_EMPTYUNDOBUFFER */, 0, 0);
        SendMessageA(m_hEditor, nKSciSetText, 0, reinterpret_cast<LPARAM>(pText));
        SendMessageW(m_hEditor, 2012 /* SCI_SETUNDOCOLLECTION */, bUndo, 0);
    }

    void LoadActiveDocument()
    {
        if (m_tActiveId && !m_bEditorInitializationAttempted &&
            (GetWindowLongPtrW(m_hHwnd, GWL_STYLE) & WS_VISIBLE) != 0)
        {
            (void)EnsureEditorControl();
        }
        m_tPendingWrapViewport.reset();
        m_nFindBarTop.reset();
        m_tLastSearchDocument.reset();
        m_tFindBar.Status(L"");
        if (!ActiveDocument() && m_tFindBar.Visible())
        {
            m_tFindBar.Hide(false);
        }
        auto *pDocument = ActiveDocument();
        m_tFindBar.EnableRegex(pDocument && pDocument->m_tEncoding != EditorTextEncoding::Legacy8Bit);
        if (m_hEncodingSelector)
        {
            const bool bEditable =
                pDocument && pDocument->m_tKind == EditorDocumentKind::Text && !pDocument->m_bReadOnly;
            ShowWindow(m_hEncodingSelector, bEditable ? SW_SHOWNOACTIVATE : SW_HIDE);
            EnableWindow(m_hEncodingSelector, bEditable && !pDocument->m_bSaving && !pDocument->m_bClosing);
            if (bEditable)
            {
                SendMessageW(
                    m_hEncodingSelector,
                    CB_SETCURSEL,
                    pDocument->m_tEncoding == EditorTextEncoding::Gb2312
                        ? 1
                        : (pDocument->m_tEncoding == EditorTextEncoding::Legacy8Bit ? static_cast<WPARAM>(-1) : 0),
                    0);
            }
        }
        m_bLoadingDocument = true;
        if (!pDocument)
        {
            if (m_bScintillaAvailable)
            {
                ShowWindow(m_hPreview, SW_HIDE);
                ShowWindow(m_hEditor, SW_SHOW);
                SendMessageW(m_hEditor, nKSciSetReadOnly, FALSE, 0);
                LoadEditorSnapshot("");
                SendMessageW(m_hEditor, nKSciSetScrollWidth, 1, 0);
                SendMessageW(m_hEditor, nKSciSetReadOnly, TRUE, 0);
                SendMessageW(m_hEditor, nKSciSetHScrollBar, FALSE, 0);
                SendMessageW(m_hEditor, nKSciSetVScrollBar, FALSE, 0);
                ShowWindow(m_hEditor, SW_HIDE);
            }
            else
            {
                ShowWindow(m_hEditor, SW_HIDE);
                ShowWindow(m_hPreview, SW_SHOW);
                SetWindowTextW(m_hPreview, L"");
                ShowWindow(m_hPreview, SW_HIDE);
            }
        }
        else
        {
            if (m_bScintillaAvailable)
            {
                ShowWindow(m_hPreview, SW_HIDE);
                ShowWindow(m_hEditor, SW_SHOW);
                SendMessageW(m_hEditor, nKSciSetReadOnly, FALSE, 0);
                if (pDocument->m_tKind == EditorDocumentKind::Text)
                {
                    SendMessageW(m_hEditor,
                                 nKSciSetCodePage,
                                 pDocument->m_tEncoding == EditorTextEncoding::Legacy8Bit ? 0 : nKScCpUtf8,
                                 0);
                    SendMessageW(m_hEditor, nKSciSetEolMode, ScintillaEol(pDocument->m_tEol), 0);
                    LoadEditorSnapshot(Text(*pDocument).c_str());
                    SendMessageW(m_hEditor, nKSciSetScrollWidth, EstimatedTextWidth(Text(*pDocument)), 0);
                }
                else
                {
                    std::wstring sPreviewText = pDocument->m_sPreview;
                    if (pDocument->m_tKind == EditorDocumentKind::ReadOnlyLarge && sPreviewText.empty())
                    {
                        sPreviewText = L"此文件超过 20 MB，已按只读模式打开。\r\n"
                                       L"为控制内存占用，不会把完整内容载入编辑器。";
                    }
                    else if (pDocument->m_tKind == EditorDocumentKind::Binary && sPreviewText.empty())
                    {
                        sPreviewText = L"检测到二进制内容，当前没有可显示的探测数据。";
                    }
                    const std::string sPreviewUtf8 = WideToUtf8(sPreviewText);
                    SendMessageW(m_hEditor, nKSciSetCodePage, nKScCpUtf8, 0);
                    LoadEditorSnapshot(sPreviewUtf8.c_str());
                    SendMessageW(m_hEditor, nKSciSetScrollWidth, EstimatedTextWidth(sPreviewUtf8), 0);
                }
                UpdateLineNumberMargin();
                ScheduleHorizontalScrollbarUpdate();
                ConfigureLexer(*pDocument);
                SendMessageW(m_hEditor, nKSciSetSavePoint, 0, 0);
                pDocument->m_bTrustedSavepoint = !pDocument->m_bDirty;
                if (!pDocument->m_bDirty)
                {
                    pDocument->m_tSavedEncoding = pDocument->m_tEncoding;
                }
                SendMessageW(m_hEditor,
                             nKSciSetChangeHistory,
                             pDocument->m_tKind == EditorDocumentKind::Text && !pDocument->m_bReadOnly ? 3 : 0,
                             0);
                SendMessageW(m_hEditor, nKSciMarkerDeleteAll, nKRestoredChangeMarker, 0);
                pDocument->m_nTouchedMarkCount = pDocument->m_arChangedLines.size();
                for (const int nLine : pDocument->m_arChangedLines)
                {
                    SendMessageW(m_hEditor, nKSciMarkerAdd, nLine, nKRestoredChangeMarker);
                }
                SendMessageW(m_hEditor,
                             nKSciSetReadOnly,
                             pDocument->m_tKind == EditorDocumentKind::Text && !pDocument->m_bReadOnly &&
                                     !pDocument->m_bClosing
                                 ? FALSE
                                 : TRUE,
                             0);
                // Scintilla owns the active text buffer. Keeping the same
                // bytes in DocumentState can double memory for files near the
                // 20 MB editable limit; rebuild the string only when saving,
                // switching tabs, or explicitly requesting the text.
                if (pDocument->m_tKind == EditorDocumentKind::Text)
                {
                    std::string{}.swap(pDocument->m_sContent);
                }
            }
            else
            {
                ShowWindow(m_hEditor, SW_HIDE);
                ShowWindow(m_hPreview, SW_SHOW);
                std::wstring sText = pDocument->m_sPreview;
                if (pDocument->m_tKind == EditorDocumentKind::ReadOnlyLarge && sText.empty())
                {
                    sText = L"此文件超过 20 MB，已按只读模式打开。\r\n"
                            L"为控制内存占用，不会把完整内容载入编辑器。";
                }
                else if (pDocument->m_tKind == EditorDocumentKind::Binary && sText.empty())
                {
                    sText = L"检测到二进制内容，文件未载入 Scintilla。\r\n"
                            L"当前没有可显示的探测数据。";
                }
                SetWindowTextW(m_hPreview, sText.c_str());
            }
        }
        m_bLoadingDocument = false;
        UpdateStatus();
        UpdateConflictBar();
    }

    EditorSaveRequest BuildSaveRequest(TDocumentState &tDocument)
    {
        const bool bActive = m_tActiveId && *m_tActiveId == tDocument.m_tId;
        const bool bNativeOwnsText =
            bActive && m_bScintillaAvailable && m_hEditor && tDocument.m_tKind == EditorDocumentKind::Text;
        if (bActive)
        {
            SyncActiveContent();
        }
        return {tDocument.m_tId,
                bNativeOwnsText && !tDocument.m_pSharedContent ? std::move(tDocument.m_sContent) : Text(tDocument),
                tDocument.m_tEncoding,
                tDocument.m_tEol};
    }

    void RequestSave()
    {
        auto *pDocument = ActiveDocument();
        if (!pDocument || pDocument->m_tKind != EditorDocumentKind::Text || pDocument->m_bReadOnly ||
            pDocument->m_bSaving || pDocument->m_bClosing)
        {
            return;
        }
        InvokeSafely(m_tSaveRequested, BuildSaveRequest(*pDocument));
    }

    void RequestCloseActive()
    {
        auto *pDocument = ActiveDocument();
        if (!pDocument)
        {
            return;
        }
        RequestCloseDocument(pDocument->m_tId);
    }

    void RequestCloseDocument(EditorDocumentId tId)
    {
        auto *pDocument = FindDocument(tId);
        if (!pDocument || pDocument->m_bClosing)
        {
            return;
        }
        if (m_tCloseRequested)
        {
            if (m_tActiveId && *m_tActiveId == tId)
            {
                SyncActiveContent();
            }
            InvokeSafely(m_tCloseRequested, pDocument->m_tId, pDocument->m_bDirty);
        }
        else
        {
            CloseDocument(pDocument->m_tId);
        }
    }

    bool CloseDocument(EditorDocumentId tId)
    {
        const int nIndex = DocumentIndex(tId);
        if (nIndex < 0)
        {
            return false;
        }
        ++m_nMemoryEpoch;
        const std::weak_ptr<unsigned char> pWeak = m_pMemoryLifetime;
        const bool bClosingActive = m_tActiveId && *m_tActiveId == tId;
        if (bClosingActive)
        {
            SyncActiveContent();
        }
        m_arDocuments.erase(m_arDocuments.begin() + nIndex);
        if (m_arDocuments.empty())
        {
            m_tActiveId.reset();
            LoadActiveDocument();
            return true;
        }
        if (!bClosingActive && m_tActiveId && FindDocument(*m_tActiveId))
        {
            UpdateConflictBar();
            return true;
        }
        const auto tNextIndex = (std::min)(static_cast<std::size_t>(nIndex), m_arDocuments.size() - 1);
        const auto tNextId = m_arDocuments[tNextIndex].m_tId;
        const auto tEpoch = m_nMemoryEpoch;
        if (!EnsureDocumentText(tNextId))
        {
            if (pWeak.expired())
            {
                return true;
            }
            // 回调已自行改变文档/活动标签时保留其结果；IO失败则保留余下标签供重试。
            if (m_nMemoryEpoch == tEpoch)
            {
                m_tActiveId.reset();
                LoadActiveDocument();
            }
            return true;
        }
        if (pWeak.expired() || !FindDocument(tNextId))
        {
            return true;
        }
        m_tActiveId = tNextId;
        ++m_nMemoryEpoch;
        FindDocument(tNextId)->m_nLastUse = ++m_nTextUseClock;
        LoadActiveDocument();
        const auto tCallback = m_tActiveDocumentChanged;
        InvokeSafely(tCallback, tNextId);
        return true;
    }

    bool ActivateDocument(EditorDocumentId tId)
    {
        if (!FindDocument(tId))
        {
            return false;
        }
        if (m_tActiveId && *m_tActiveId == tId)
        {
            return true;
        }
        const std::weak_ptr<unsigned char> pWeak = m_pMemoryLifetime;
        if (!EnsureDocumentText(tId) || pWeak.expired())
        {
            return false;
        }
        auto *pNext = FindDocument(tId);
        if (!pNext)
        {
            return false;
        }
        SyncActiveContent();
        m_tActiveId = tId;
        ++m_nMemoryEpoch;
        pNext->m_nLastUse = ++m_nTextUseClock;
        m_sDocumentLoadError.clear();
        LoadActiveDocument();
        ReclaimInactiveCleanDocuments(16U * 1024U * 1024U);
        // 回收回调可能已经关闭该标签或改选另一文档，不能再通知外部旧的活动 ID。
        if (pWeak.expired() || m_tActiveId != tId)
        {
            return false;
        }
        const auto tCallback = m_tActiveDocumentChanged;
        InvokeSafely(tCallback, tId);
        return true;
    }

    bool HandleCommand(int nId, int nNotification)
    {
        if (nNotification != BN_CLICKED)
        {
            return false;
        }
        switch (nId)
        {
        case nKChangesId:
            if (const auto *pDocument = ActiveDocument();
                pDocument && pDocument->m_bDirty && pDocument->m_tKind == EditorDocumentKind::Text &&
                !pDocument->m_bReadOnly && !pDocument->m_bClosing && !pDocument->m_bSaving)
            {
                InvokeSafely(m_tChangesRequested, pDocument->m_tId);
            }
            return true;
        case nKPathRefreshId:
            NavigateFromPath();
            return true;
        case nKSaveId:
            RequestSave();
            return true;
        case nKDiffId:
            if (const auto *pDocument = ActiveDocument(); pDocument && !pDocument->m_bSaving && !pDocument->m_bClosing)
            {
                InvokeSafely(m_tDiffRequested, pDocument->m_tId);
            }
            return true;
        case nKOverwriteId:
            if (auto *pDocument = ActiveDocument(); pDocument && !pDocument->m_bSaving && !pDocument->m_bClosing)
            {
                InvokeSafely(m_tOverwriteRequested, BuildSaveRequest(*pDocument));
            }
            return true;
        case nKSaveAsId:
            if (auto *pDocument = ActiveDocument(); pDocument && !pDocument->m_bSaving && !pDocument->m_bClosing)
            {
                InvokeSafely(m_tSaveAsRequested, BuildSaveRequest(*pDocument));
            }
            return true;
        case nKDismissConflictId:
            if (auto *pDocument = ActiveDocument())
            {
                pDocument->m_sConflict.clear();
                UpdateConflictBar();
            }
            return true;
        default:
            return false;
        }
    }

    bool HandleNotify(const NMHDR &tHeader)
    {
        if (tHeader.hwndFrom == m_hFileList)
        {
            if (tHeader.code == NM_DBLCLK)
            {
                ActivateSelectedFile();
                return true;
            }
        }
        if (tHeader.hwndFrom == m_hEditor && tHeader.code == nKScnUpdateUi)
        {
            if (m_bBatchReplacing)
            {
                return false;
            }
            UpdateEditorScrollbarWindows();
            if (!m_bLoadingDocument)
            {
                UpdateStatus();
            }
            return false;
        }
        if (tHeader.hwndFrom == m_hEditor && m_tActiveId)
        {
            auto *pDocument = ActiveDocument();
            if (!pDocument || m_bLoadingDocument)
            {
                return false;
            }
            if (tHeader.code == nKScnModified)
            {
                ++m_nMemoryEpoch;
                m_tLastSearchDocument.reset();
                const auto &tNotification = reinterpret_cast<const TScintillaNotificationPrefix &>(tHeader);
                if ((tNotification.m_nModificationType & (nKScModInsertText | nKScModDeleteText)) == 0)
                {
                    return false;
                }
                pDocument->m_bDirty = true;
                if (m_bBatchReplacing)
                {
                    return false;
                }
                // 原生 change-history 标记按绘制实时生成，不属于 MARKERNEXT 的集合。
                // 另存少量真实“触及行”锚点供标签切换恢复；精确改动仍以原版本对比为准。
                const auto first = SendMessageW(m_hEditor, nKSciLineFromPosition, tNotification.m_tPosition, 0);
                const auto tAdded = std::clamp<std::intptr_t>(tNotification.m_tLinesAdded, 0, 1024);
                for (std::intptr_t tOffset = 0; tOffset <= tAdded; ++tOffset)
                {
                    MarkTouchedLine(*pDocument, first + tOffset);
                }
                UpdateLineNumberMargin();
                UpdateScrollWidthForCurrentLine();
                // SCI_SETSCROLLWIDTHTRACKING updates the measured width after
                // SCN_MODIFIED returns. Query it on the next message turn so a
                // newly lengthened line can reveal the horizontal scrollbar.
                ScheduleHorizontalScrollbarUpdate();
                InvalidateRect(m_hHwnd, nullptr, FALSE);
                UpdateStatus();
                InvokeSafely(m_tDocumentChanged, pDocument->m_tId);
                return false;
            }
            if (tHeader.code == nKScnSavePointLeft)
            {
                ++m_nMemoryEpoch;
                if (m_bBatchReplacing)
                {
                    return false;
                }
                pDocument->m_bDirty = true;
                UpdateStatus();
                return false;
            }
            if (tHeader.code == nKScnSavePointReached && !pDocument->m_bSaving)
            {
                ++m_nMemoryEpoch;
                if (m_bBatchReplacing)
                {
                    return false;
                }
                if (pDocument->m_bTrustedSavepoint && pDocument->m_tEncoding == pDocument->m_tSavedEncoding)
                {
                    pDocument->m_bDirty = false;
                    pDocument->m_arChangedLines.clear();
                    pDocument->m_nTouchedMarkCount = 0;
                    SendMessageW(m_hEditor, nKSciMarkerDeleteAll, nKRestoredChangeMarker, 0);
                    InvokeSafely(m_tDocumentChanged, pDocument->m_tId);
                    InvalidateRect(m_hHwnd, nullptr, FALSE);
                }
                UpdateStatus();
                return false;
            }
        }
        return false;
    }

    std::wstring FileCellText(const std::size_t nRow, const std::size_t nColumn) const
    {
        if (nRow >= m_arFileEntries.size() || nColumn != 0)
        {
            return {};
        }
        const auto &tEntry = m_arFileEntries[nRow];
        if (tEntry.placeholder && tEntry.m_pDetails && !tEntry.m_pDetails->status.empty())
        {
            return tEntry.name + L" · " + tEntry.m_pDetails->status;
        }
        return tEntry.local_shortcut ? local_shortcut::DisplayName(tEntry.name) : tEntry.name;
    }

    int FileIcon(const std::size_t nRow) const
    {
        if (nRow >= m_arFileEntries.size())
        {
            return m_nFileIcon;
        }
        const auto &tEntry = m_arFileEntries[nRow];
        if (tEntry.placeholder)
        {
            return -1;
        }
        if (tEntry.directory)
        {
            return m_nFolderIcon;
        }
        if (tEntry.m_pDetails && !tEntry.m_pDetails->icon_path.empty())
        {
            return file_icons::IconForPath(tEntry.m_pDetails->icon_path);
        }
        return file_icons::IconForFileName(tEntry.name);
    }

    void ActivateSelectedFile()
    {
        const int nSelected = table::SelectedRow(m_hFileList);
        if (nSelected < 0)
        {
            return;
        }
        const auto tIndex = static_cast<std::size_t>(nSelected);
        if (tIndex >= m_arFileEntries.size())
        {
            return;
        }
        if (m_arFileEntries[tIndex].placeholder)
        {
            if (m_tDirectoryState.action != ViewRecoveryAction::None)
            {
                InvokeSafely(m_tViewAction, m_tDirectoryState.action);
            }
            return;
        }
        EditorFileActivation tActivation;
        tActivation.server_id = SelectedServerId();
        tActivation.directory = WindowText(m_hPathEdit);
        tActivation.entry = m_arFileEntries[tIndex].Entry();
        InvokeSafely(m_tFileActivation, std::move(tActivation));
    }

    std::string SelectedServerId() const
    {
        return m_sSelectedServerId;
    }

    ResizeMode ResizeHandleAt(POINT tPoint) const noexcept
    {
        const int nHit = detail::ScaleForDpi(5, detail::WindowDpi(m_hHwnd));
        if (std::abs(tPoint.x - m_nLeftSplitterX) <= nHit)
        {
            return ResizeMode::file_sidebar;
        }
        if (m_bConflictVisible && m_nConflictSplitterY > 0 && std::abs(tPoint.y - m_nConflictSplitterY) <= nHit)
        {
            return ResizeMode::conflict;
        }
        return ResizeMode::none;
    }

    bool BeginResize(POINT tPoint)
    {
        const ResizeMode tMode = ResizeHandleAt(tPoint);
        if (tMode == ResizeMode::none)
        {
            return false;
        }
        m_tResizeMode = tMode;
        m_tResizeOrigin = tPoint;
        if (tMode == ResizeMode::file_sidebar)
        {
            m_nResizeStart = m_nLeftWidthOverride;
        }
        else
        {
            m_nResizeStart = m_nConflictHeightOverride;
        }
        m_nResizePreviewValue = m_nResizeStart;
        m_nResizePreviewPosition = tMode == ResizeMode::file_sidebar ? m_nLeftSplitterX : m_nConflictSplitterY;
        SetCapture(m_hHwnd);
        SetResizeCursor();
        ToggleResizeGuide();
        return true;
    }

    void ToggleResizeGuide() const
    {
        if (!m_hResizeGuide)
        {
            return;
        }
        if (m_tResizeMode == ResizeMode::none || m_nResizePreviewPosition < 0)
        {
            ShowWindow(m_hResizeGuide, SW_HIDE);
            return;
        }
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nThickness = std::max(1, detail::ScaleForDpi(2, nDpi));
        const int nGap = detail::ScaleForDpi(2, nDpi);
        int nX{};
        int nY{};
        int nWidth{};
        int nHeight{};
        if (m_tResizeMode == ResizeMode::file_sidebar)
        {
            nX = m_nResizePreviewPosition - nThickness / 2;
            nY = 0;
            nWidth = nThickness;
            nHeight = std::max(1L, tClient.bottom);
        }
        else
        {
            nX = m_nLeftSplitterX + nGap / 2;
            nY = m_nResizePreviewPosition - nThickness / 2;
            nWidth = std::max(1L, tClient.right - nX);
            nHeight = nThickness;
        }
        POINT tOrigin{nX, nY};
        ClientToScreen(m_hHwnd, &tOrigin);
        SetWindowPos(
            m_hResizeGuide, HWND_TOPMOST, tOrigin.x, tOrigin.y, nWidth, nHeight, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(m_hResizeGuide, nullptr, FALSE);
        UpdateWindow(m_hResizeGuide);
    }

    void UpdateResize(POINT tPoint)
    {
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        if (m_tResizeMode == ResizeMode::file_sidebar)
        {
            const int nAvailable = std::max(0, static_cast<int>(tClient.right));
            const int nMinimum = std::min(detail::ScaleForDpi(theme::kServerSidebarWidth, nDpi), nAvailable / 2);
            const int nMaximum = std::max(nMinimum, nAvailable / 2);
            const int nNextValue =
                std::clamp(m_nResizeStart + static_cast<int>(tPoint.x - m_tResizeOrigin.x), nMinimum, nMaximum);
            const int nGap = detail::ScaleForDpi(2, nDpi);
            const int nNextPosition = nNextValue + nGap / 2;
            if (nNextPosition != m_nResizePreviewPosition)
            {
                m_nResizePreviewValue = nNextValue;
                m_nResizePreviewPosition = nNextPosition;
                ToggleResizeGuide();
            }
        }
        else if (m_tResizeMode == ResizeMode::conflict)
        {
            const int nNextValue =
                std::clamp(m_nResizeStart - static_cast<int>(tPoint.y - m_tResizeOrigin.y),
                           detail::ScaleForDpi(60, nDpi),
                           std::max(detail::ScaleForDpi(60, nDpi), static_cast<int>(tClient.bottom / 2)));
            const int nNextPosition = static_cast<int>(tClient.bottom) - nNextValue - detail::ScaleForDpi(11, nDpi);
            if (nNextPosition != m_nResizePreviewPosition)
            {
                m_nResizePreviewValue = nNextValue;
                m_nResizePreviewPosition = nNextPosition;
                ToggleResizeGuide();
            }
        }
    }

    void EndResize()
    {
        const ResizeMode tCompletedMode = m_tResizeMode;
        ShowWindow(m_hResizeGuide, SW_HIDE);
        if (tCompletedMode == ResizeMode::file_sidebar)
        {
            m_nLeftWidthOverride = m_nResizePreviewValue;
        }
        else if (tCompletedMode == ResizeMode::conflict)
        {
            m_nConflictHeightOverride = m_nResizePreviewValue;
        }
        m_nResizePreviewValue = 0;
        m_nResizePreviewPosition = -1;
        m_tResizeMode = ResizeMode::none;
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        Layout(tClient.right, tClient.bottom);
        RedrawWindow(m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
        if (GetCapture() == m_hHwnd)
        {
            ReleaseCapture();
        }
    }

    bool SetResizeCursor() const
    {
        POINT tPoint{};
        GetCursorPos(&tPoint);
        ScreenToClient(m_hHwnd, &tPoint);
        const ResizeMode tMode = ResizeHandleAt(tPoint);
        if (m_tResizeMode == ResizeMode::file_sidebar || tMode == ResizeMode::file_sidebar)
        {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return true;
        }
        if (m_tResizeMode == ResizeMode::conflict || tMode == ResizeMode::conflict)
        {
            SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
            return true;
        }
        return false;
    }

    struct TPageMetrics
    {
        int pad{}, gap{}, row{}, m_tButton{}, m_tLeftWidth{}, right_x{}, right_width{};
        int m_nHeaderHeight{};
        int m_nPathHeight{};
        int m_nPathTop{};
        int m_nEditorY{};
        int m_nEditorHeight{};
        int m_nStatusY{};
        int m_nStatusHeight{};
        int m_nConflictHeight{};
        int m_nConflictY{};
        RECT m_tSave{}, m_tChanges{}, m_tOwner{}, m_tDetails{}, m_tEncoding{};
    };

    TPageMetrics Measure(const int nWidth, const int nHeight)
    {
        const auto tDpi = detail::WindowDpi(m_hHwnd);
        const auto tPx = [tDpi](int nValue)
        {
            return detail::ScaleForDpi(nValue, tDpi);
        };
        TPageMetrics tM;
        tM.pad = tPx(10);
        tM.gap = tPx(6);
        tM.row = tPx(26);
        tM.m_tButton = tPx(64);
        const int nMinLeft = std::min(tPx(theme::kServerSidebarWidth), std::max(0, nWidth / 2));
        const int nMaxLeft = std::max(nMinLeft, nWidth / 2);
        tM.m_tLeftWidth = std::clamp(m_nLeftWidthOverride > 0 ? m_nLeftWidthOverride : tPx(232), nMinLeft, nMaxLeft);
        m_nLeftWidthOverride = tM.m_tLeftWidth;
        tM.right_x = tM.m_tLeftWidth + tPx(2);
        tM.right_width = std::max(0, nWidth - tM.right_x - tPx(8));
        tM.m_nHeaderHeight = tPx(34);
        tM.m_nPathHeight = tPx(28);
        tM.m_nPathTop = tPx(3);
        tM.m_nEditorY = std::min(nHeight, tM.m_nHeaderHeight);
        if (m_bConflictVisible && m_nConflictHeightOverride == 0)
        {
            m_nConflictHeightOverride = tPx(84);
        }
        tM.m_nConflictHeight = m_bConflictVisible
                                   ? std::clamp(m_nConflictHeightOverride > 0 ? m_nConflictHeightOverride : tPx(84),
                                                tPx(60),
                                                std::max(tPx(60), nHeight / 2))
                                   : 0;
        tM.m_nStatusHeight = std::min(tM.row, std::max(0, nHeight - tM.m_nEditorY));
        tM.m_nStatusY = std::max(
            tM.m_nEditorY, nHeight - tM.m_nStatusHeight - tM.m_nConflictHeight - (m_bConflictVisible ? tPx(14) : 0));
        tM.m_nEditorHeight = std::max(0, tM.m_nStatusY - tM.m_nEditorY);
        tM.m_nConflictY = tM.m_nStatusY + tM.m_nStatusHeight + tPx(6);
        const int nRight = tM.right_x + tM.right_width;
        tM.m_tSave = {std::max(tM.right_x, nRight - tM.m_tButton), tPx(3), nRight, tPx(31)};
        tM.m_tChanges = {std::max<LONG>(tM.right_x, tM.m_tSave.left - tPx(60)),
                         tPx(3),
                         std::max<LONG>(tM.right_x, tM.m_tSave.left - tPx(4)),
                         tPx(31)};
        const auto *pDocument = ActiveDocument();
        const bool bEditable = pDocument && pDocument->m_tKind == EditorDocumentKind::Text && !pDocument->m_bReadOnly;
        const int nEncodingWidth = bEditable ? std::min(tPx(88), tM.right_width) : 0;
        tM.m_tEncoding = {
            nRight - nEncodingWidth, tM.m_nStatusY + tPx(2), nRight, tM.m_nStatusY + tM.m_nStatusHeight - tPx(2)};
        const int nMetadataWidth =
            tM.right_width >= tPx(620)
                ? tPx(240)
                : (tM.right_width >= tPx(440) ? tPx(170) : (tM.right_width >= tPx(320) ? tPx(100) : 0));
        const int nMetadataRight = nRight - nEncodingWidth - (nEncodingWidth ? tPx(8) : 0);
        tM.m_tDetails = {std::max(tM.right_x, nMetadataRight - nMetadataWidth),
                         tM.m_nStatusY,
                         nMetadataRight,
                         tM.m_nStatusY + tM.m_nStatusHeight};
        tM.m_tOwner = {tM.right_x + std::min(tPx(8), tM.right_width),
                       tM.m_nStatusY,
                       std::max<LONG>(tM.right_x, tM.m_tDetails.left - tPx(8)),
                       tM.m_nStatusY + tM.m_nStatusHeight};
        if (tM.m_tOwner.right < tM.m_tOwner.left)
        {
            tM.m_tOwner.right = tM.m_tOwner.left;
        }
        return tM;
    }

    void HandleSurfaceClick(int nId)
    {
        if (nId == nKTabPreviousId || nId == nKTabNextId)
        {
            if (nId == nKTabPreviousId && m_nFirstTab > 0)
            {
                --m_nFirstTab;
            }
            if (nId == nKTabNextId && m_nFirstTab + m_nVisibleTabs < m_arDocuments.size())
            {
                ++m_nFirstTab;
            }
            InvalidateTabStrip();
            if (ActiveDocument() && m_hEditor && IsWindowVisible(m_hEditor))
            {
                SetFocus(m_hEditor);
            }
            return;
        }
        if (nId >= nKDocumentCloseFirstId && nId < nKDocumentCloseFirstId + static_cast<int>(m_arDocuments.size()))
        {
            RequestCloseDocument(m_arDocuments[static_cast<std::size_t>(nId - nKDocumentCloseFirstId)].m_tId);
            return;
        }
        if (nId >= nKDocumentTabFirstId && nId < nKDocumentTabFirstId + static_cast<int>(m_arDocuments.size()))
        {
            ActivateDocument(m_arDocuments[static_cast<std::size_t>(nId - nKDocumentTabFirstId)].m_tId);
            return;
        }
        HandleCommand(nId, BN_CLICKED);
    }

    void BuildSurface(int nWidth, int nHeight)
    {
        m_tSurface.ClearElements();
        if (nWidth <= 0 || nHeight <= 0)
        {
            return;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const float fScale = static_cast<float>(nDpi) / 96.0F;
        const auto m = Measure(nWidth, nHeight);
        const int pad = m.pad, gap = m.gap, row = m.row;
        const int nLeftWidth = m.m_tLeftWidth;
        const int nFileLeft = 0;
        const int right_x = m.right_x, right_width = m.right_width;

        m_tSurface.Add({
            .role = detail::UiRole::panel,
            .bounds = detail::UiRect(static_cast<float>(nFileLeft),
                                     0.0F,
                                     static_cast<float>(nFileLeft + nLeftWidth),
                                     static_cast<float>(nHeight)),
        });
        m_tSurface.Add({
            .role = detail::UiRole::separator,
            .bounds = detail::UiRect(static_cast<float>(nFileLeft + nLeftWidth),
                                     0.0F,
                                     static_cast<float>(nFileLeft + nLeftWidth + 1),
                                     static_cast<float>(nHeight)),
        });
        const float fRefreshWidth = static_cast<float>(detail::ScaleForDpi(26, nDpi));
        m_tSurface.Add({
            .id = nKPathRefreshId,
            .role = detail::UiRole::icon_button,
            .bounds = detail::UiRect(static_cast<float>(nFileLeft + nLeftWidth - pad) - fRefreshWidth,
                                     static_cast<float>(m.m_nPathTop),
                                     static_cast<float>(nFileLeft + nLeftWidth - pad),
                                     static_cast<float>(m.m_nPathTop + m.m_nPathHeight)),
            .text = detail::kRefreshGlyph,
            .alignment = detail::UiTextAlign::center,
            .enabled = !m_sSelectedServerId.empty(),
        });
        // Match the terminal page: the tab strip starts at the top edge and
        // the active document surface joins it without an extra gap.
        const int nTabY = 0;
        const float fStripHeight = 34.0F * fScale;
        const int nTabRoom = std::max(1, static_cast<int>(m.m_tChanges.left) - right_x - detail::ScaleForDpi(12, nDpi));
        const int nArrow = std::min(detail::ScaleForDpi(20, nDpi), nTabRoom / 4);
        auto tViewport = ComputeTerminalTabViewport(
            nTabRoom,
            detail::ScaleForDpi(90, nDpi),
            detail::ScaleForDpi(170, nDpi),
            detail::ScaleForDpi(2, nDpi),
            nArrow * 2,
            m.m_tSave.left - right_x > detail::ScaleForDpi(18, nDpi) ? m_arDocuments.size() : 0,
            m_nFirstTab);
        if (m_tPreviousTabActive != m_tActiveId || m_nPreviousTabCount != m_arDocuments.size() ||
            m_nPreviousTabRoom != nTabRoom)
        {
            if (const auto tFound = std::ranges::find(m_arDocuments, m_tActiveId.value_or(0), &TDocumentState::m_tId);
                tFound != m_arDocuments.end())
            {
                tViewport.Reveal(static_cast<std::size_t>(std::distance(m_arDocuments.begin(), tFound)),
                                 m_arDocuments.size());
            }
        }
        m_nFirstTab = tViewport.first;
        m_nVisibleTabs = tViewport.count;
        m_tPreviousTabActive = m_tActiveId;
        m_nPreviousTabCount = m_arDocuments.size();
        m_nPreviousTabRoom = nTabRoom;
        const float fTabWidth = static_cast<float>(tViewport.tab_width);
        m_tSurface.Add({
            .role = detail::UiRole::panel,
            .bounds = detail::UiRect(static_cast<float>(right_x),
                                     static_cast<float>(nTabY),
                                     static_cast<float>(right_x + right_width),
                                     static_cast<float>(nTabY) + fStripHeight),
        });
        float fTabX = static_cast<float>(right_x) + 5.0F * fScale;
        for (std::size_t nIndex = tViewport.first; nIndex < tViewport.first + tViewport.count; ++nIndex)
        {
            const auto &tDocument = m_arDocuments[nIndex];
            std::wstring sLabel = tDocument.m_sTitle.empty() ? L"未命名" : tDocument.m_sTitle;
            if (tDocument.m_bSaving)
            {
                sLabel.insert(0, L"◌  ");
            }
            else if (tDocument.m_bDirty)
            {
                sLabel.insert(0, L"●  ");
            }
            const float fRight = fTabX + fTabWidth;
            m_tSurface.Add({
                .id = nKDocumentTabFirstId + static_cast<int>(nIndex),
                .role = detail::UiRole::file_tab,
                .bounds = detail::UiRect(fTabX,
                                         static_cast<float>(nTabY) + 3.0F * fScale,
                                         fRight,
                                         static_cast<float>(nTabY) + fStripHeight - 1.0F * fScale),
                .text = std::move(sLabel),
                .alignment = detail::UiTextAlign::leading,
                .selected = m_tActiveId && *m_tActiveId == tDocument.m_tId,
                .compact_text = true,
                .text_right_inset = 20.0F * fScale,
            });
            const float fCloseWidth = 18.0F * fScale;
            const bool bShowClose = (m_tActiveId && *m_tActiveId == tDocument.m_tId) ||
                                    m_tSurface.hovered_id() == nKDocumentTabFirstId + static_cast<int>(nIndex) ||
                                    m_tSurface.hovered_id() == nKDocumentCloseFirstId + static_cast<int>(nIndex);
            m_tSurface.Add({
                .id = nKDocumentCloseFirstId + static_cast<int>(nIndex),
                .role = detail::UiRole::tab_close,
                .bounds = detail::UiRect(fRight - fCloseWidth - 5.0F * fScale,
                                         static_cast<float>(nTabY) + (fStripHeight - fCloseWidth) / 2.0F,
                                         fRight - 5.0F * fScale,
                                         static_cast<float>(nTabY) + (fStripHeight + fCloseWidth) / 2.0F),
                .icon = detail::UiIcon::close,
                .alignment = detail::UiTextAlign::center,
                .visible = bShowClose,
            });
            fTabX = fRight + 2.0F * fScale;
        }
        if (tViewport.overflow)
        {
            const float fStart = static_cast<float>(right_x + nTabRoom - nArrow * 2) + 5.0F * fScale;
            m_tSurface.Add({.id = nKTabPreviousId,
                            .role = detail::UiRole::tab_close,
                            .bounds = detail::UiRect(fStart, 5.0F * fScale, fStart + nArrow, 29.0F * fScale),
                            .icon = detail::UiIcon::chevron_left,
                            .alignment = detail::UiTextAlign::center,
                            .enabled = tViewport.first > 0});
            m_tSurface.Add(
                {.id = nKTabNextId,
                 .role = detail::UiRole::tab_close,
                 .bounds = detail::UiRect(fStart + nArrow, 5.0F * fScale, fStart + nArrow * 2, 29.0F * fScale),
                 .icon = detail::UiIcon::chevron,
                 .alignment = detail::UiTextAlign::center,
                 .enabled = tViewport.first + tViewport.count < m_arDocuments.size()});
        }

        const int nStatusHeight = m.m_nStatusHeight;
        m_tSurface.Add({.role = detail::UiRole::separator,
                        .bounds = detail::UiRect(static_cast<float>(right_x),
                                                 static_cast<float>(m.m_nStatusY),
                                                 static_cast<float>(right_x + right_width),
                                                 static_cast<float>(m.m_nStatusY + 1))});
        const auto *pCurrent = ActiveDocument();
        m_tSurface.Add({.id = nKChangesId,
                        .role = detail::UiRole::ghost_button,
                        .bounds = detail::UiRect(static_cast<float>(m.m_tChanges.left),
                                                 static_cast<float>(m.m_tChanges.top),
                                                 static_cast<float>(m.m_tChanges.right),
                                                 static_cast<float>(m.m_tChanges.bottom)),
                        .text = L"改动",
                        .alignment = detail::UiTextAlign::center,
                        .enabled = pCurrent && pCurrent->m_bDirty && !pCurrent->m_bReadOnly && !pCurrent->m_bClosing &&
                                   !pCurrent->m_bSaving});
        m_tSurface.Add({
            .id = nKSaveId,
            .role = pCurrent && pCurrent->m_bDirty ? detail::UiRole::primary_button : detail::UiRole::ghost_button,
            .bounds = detail::UiRect(static_cast<float>(m.m_tSave.left),
                                     static_cast<float>(m.m_tSave.top),
                                     static_cast<float>(m.m_tSave.right),
                                     static_cast<float>(m.m_tSave.bottom)),
            .text = pCurrent && pCurrent->m_bSaving ? L"保存中" : L"保存",
            .alignment = detail::UiTextAlign::center,
            .enabled = ActiveDocument() && ActiveDocument()->m_tKind == EditorDocumentKind::Text &&
                       !ActiveDocument()->m_bReadOnly && !ActiveDocument()->m_bSaving && !ActiveDocument()->m_bClosing,
        });
        if (!pCurrent && !m_bScintillaAvailable)
        {
            const float fMiddle = static_cast<float>(m.m_nEditorY + m.m_nEditorHeight / 2);
            m_tSurface.Add({.role = detail::UiRole::heading,
                            .bounds = detail::UiRect(static_cast<float>(right_x),
                                                     fMiddle - 42.0F * fScale,
                                                     static_cast<float>(right_x + right_width),
                                                     fMiddle),
                            .text = L"编辑器组件未加载",
                            .alignment = detail::UiTextAlign::center});
            m_tSurface.Add({.role = detail::UiRole::muted,
                            .bounds = detail::UiRect(static_cast<float>(right_x),
                                                     fMiddle + 5.0F * fScale,
                                                     static_cast<float>(right_x + right_width),
                                                     fMiddle + 38.0F * fScale),
                            .text = L"请检查 Scintilla.dll 和 Lexilla.dll",
                            .alignment = detail::UiTextAlign::center});
        }

        if (m_bConflictVisible)
        {
            const int nVisibleConflictHeight = m.m_nConflictHeight;
            const int nConflictY = m.m_nConflictY;
            if (m_nConflictSplitterY > 0)
            {
                m_tSurface.Add({
                    .role = detail::UiRole::separator,
                    .bounds = detail::UiRect(static_cast<float>(right_x),
                                             static_cast<float>(m_nConflictSplitterY),
                                             static_cast<float>(right_x + right_width),
                                             static_cast<float>(m_nConflictSplitterY + 2)),
                });
            }
            m_tSurface.Add({
                .role = detail::UiRole::card,
                .bounds = detail::UiRect(static_cast<float>(right_x),
                                         static_cast<float>(nConflictY),
                                         static_cast<float>(right_x + right_width),
                                         static_cast<float>(nConflictY + nVisibleConflictHeight)),
            });
            const auto *pDocument = ActiveDocument();
            const bool bStacked = right_width < detail::ScaleForDpi(640, nDpi);
            const int nCloseWidth = detail::ScaleForDpi(26, nDpi);
            const int nActionWidth = bStacked ? std::max(1, (right_width - nCloseWidth - pad * 2 - gap * 3) / 3)
                                              : detail::ScaleForDpi(82, nDpi);
            const int nActionY = bStacked ? nConflictY + nVisibleConflictHeight - row - gap
                                          : nConflictY + (nVisibleConflictHeight - row) / 2;
            m_tSurface.Add({
                .role = detail::UiRole::status,
                .bounds = detail::UiRect(
                    static_cast<float>(right_x + pad),
                    static_cast<float>(nConflictY),
                    static_cast<float>(bStacked ? right_x + right_width - pad
                                                : right_x + right_width - detail::ScaleForDpi(350, nDpi)),
                    static_cast<float>(bStacked ? nActionY : nConflictY + nVisibleConflictHeight)),
                .text = pDocument ? pDocument->m_sConflict : L"远程文件发生变化",
            });
            int nActionX =
                bStacked ? right_x + pad : right_x + right_width - (nActionWidth * 3 + nCloseWidth + gap * 3 + pad * 2);
            static constexpr std::array<int, 3> arConflictIds = {nKDiffId, nKOverwriteId, nKSaveAsId};
            static constexpr std::array<const wchar_t *, 3> arConflictLabels = {L"查看差异", L"覆盖远端", L"另存为"};
            for (std::size_t nIndex = 0; nIndex < arConflictIds.size(); ++nIndex)
            {
                m_tSurface.Add({
                    .id = arConflictIds[nIndex],
                    .role = detail::UiRole::ghost_button,
                    .bounds = detail::UiRect(static_cast<float>(nActionX),
                                             static_cast<float>(nActionY),
                                             static_cast<float>(nActionX + nActionWidth),
                                             static_cast<float>(nActionY + row)),
                    .text = arConflictLabels[nIndex],
                    .alignment = detail::UiTextAlign::center,
                    .enabled = pDocument && !pDocument->m_bSaving && !pDocument->m_bClosing,
                });
                nActionX += nActionWidth + gap;
            }
            m_tSurface.Add({
                .id = nKDismissConflictId,
                .role = detail::UiRole::icon_button,
                .bounds = detail::UiRect(static_cast<float>(right_x + right_width - nCloseWidth - pad),
                                         static_cast<float>(nActionY),
                                         static_cast<float>(right_x + right_width - pad),
                                         static_cast<float>(nActionY + row)),
                .icon = detail::UiIcon::close,
                .alignment = detail::UiTextAlign::center,
            });
            (void)nStatusHeight;
        }
        StartTabMotionIfNeeded();
    }

    void InvalidateTabStrip() const
    {
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nRightX = m_nLeftSplitterX + detail::ScaleForDpi(2, nDpi) / 2;
        const RECT tStrip{nRightX, 0, tClient.right, detail::ScaleForDpi(35, nDpi)};
        InvalidateRect(m_hHwnd, &tStrip, FALSE);
    }

    void UpdateTabAccent()
    {
        if (!m_tActiveId)
        {
            m_tSurface.SetOverlayAccent(std::nullopt);
            return;
        }
        const auto tFound = std::ranges::find(m_arDocuments, *m_tActiveId, &TDocumentState::m_tId);
        if (tFound == m_arDocuments.end())
        {
            m_tSurface.SetOverlayAccent(std::nullopt);
            return;
        }
        const int nTabId = nKDocumentTabFirstId + static_cast<int>(std::distance(m_arDocuments.begin(), tFound));
        for (const auto &tElement : m_tSurface.elements())
        {
            if (tElement.id != nTabId || tElement.role != detail::UiRole::file_tab)
            {
                continue;
            }
            const float fScale = static_cast<float>(detail::WindowDpi(m_hHwnd)) / 96.0F;
            const float fHalfWidth = 14.0F * fScale * m_fTabMotionProgress;
            const float fCenter = (tElement.bounds.left + tElement.bounds.right) / 2.0F;
            m_tSurface.SetOverlayAccent(detail::UiRect(fCenter - fHalfWidth,
                                                       tElement.bounds.bottom - 2.0F * fScale,
                                                       fCenter + fHalfWidth,
                                                       tElement.bounds.bottom));
            return;
        }
        m_tSurface.SetOverlayAccent(std::nullopt);
    }

    void StartTabMotionIfNeeded()
    {
        if (m_tAnimatedTabId != m_tActiveId)
        {
            m_tAnimatedTabId = m_tActiveId;
            m_tTabMotionStart = GetTickCount64();
            m_bTabMotionActive = m_tActiveId.has_value() && m_bTabMotionEnabled &&
                                 SetTimer(m_hHwnd, tKTabMotionTimerId, 16, nullptr) != 0;
            m_fTabMotionProgress = m_bTabMotionActive ? 0.0F : 1.0F;
            if (!m_bTabMotionActive)
            {
                KillTimer(m_hHwnd, tKTabMotionTimerId);
            }
        }
        UpdateTabAccent();
    }

    void TickTabMotion()
    {
        if (!m_bTabMotionActive)
        {
            KillTimer(m_hHwnd, tKTabMotionTimerId);
            return;
        }
        const float fFraction = std::min(
            1.0F, static_cast<float>(GetTickCount64() - m_tTabMotionStart) / static_cast<float>(tKTabMotionDurationMs));
        m_fTabMotionProgress = 1.0F - (1.0F - fFraction) * (1.0F - fFraction);
        m_bTabMotionActive = fFraction < 1.0F;
        if (!m_bTabMotionActive)
        {
            KillTimer(m_hHwnd, tKTabMotionTimerId);
        }
        UpdateTabAccent();
        InvalidateTabStrip();
    }

    void Layout(int nWidth, int nHeight)
    {
        if (!m_hFileList || nWidth <= 0 || nHeight <= 0)
        {
            return;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const auto m = Measure(nWidth, nHeight);
        const int pad = m.pad, gap = m.gap;
        // 服务器侧栏由 MainWindow 统一创建和布局。EditorPage 收到的客户区已经是
        // 扣除共享侧栏后的页面区域，这里不能再次预留侧栏宽度，否则切换侧栏可见性时
        // 文件列表会被移出客户区，看起来像是“消失”了。
        const int nLeftWidth = m.m_tLeftWidth;
        const int nFileLeft = 0;
        const int right_x = m.right_x, right_width = m.right_width;
        m_nLeftSplitterX = nFileLeft + nLeftWidth + (right_x - nLeftWidth) / 2;

        const int nPathHeight = m.m_nPathHeight;
        const int nFileX = nFileLeft + pad;
        const int nFileWidth = std::max(1, nLeftWidth - pad - detail::ScaleForDpi(4, nDpi));
        const int nPathWidth = std::max(1, nLeftWidth - pad * 2 - detail::ScaleForDpi(32, nDpi));
        const int nPathTop = m.m_nPathTop;
        MoveWindow(m_hPathFrame, nFileX, nPathTop, nPathWidth, nPathHeight, TRUE);
        if (m_tPathFrameRegion.cx != nPathWidth || m_tPathFrameRegion.cy != nPathHeight)
        {
            detail::SetRoundedControlRegion(m_hPathFrame, nPathWidth, nPathHeight, detail::ScaleForDpi(7, nDpi));
            m_tPathFrameRegion = {nPathWidth, nPathHeight};
        }
        const int nPathBorder = std::max(1, detail::ScaleForDpi(1, nDpi));
        const int nPathEditWidth = std::max(1, nPathWidth - nPathBorder * 2);
        const int nPathEditHeight = std::max(1, nPathHeight - nPathBorder * 2);
        MoveWindow(m_hPathEdit, nPathBorder, nPathBorder, nPathEditWidth, nPathEditHeight, TRUE);
        if (m_tPathRegion.cx != nPathEditWidth || m_tPathRegion.cy != nPathEditHeight)
        {
            detail::SetRoundedControlRegion(m_hPathEdit, nPathEditWidth, nPathEditHeight, detail::ScaleForDpi(5, nDpi));
            m_tPathRegion = {nPathEditWidth, nPathEditHeight};
        }
        const int nFileListY = nPathTop + nPathHeight + gap;
        MoveWindow(m_hFileList, nFileX, nFileListY, nFileWidth, std::max(0, nHeight - nFileListY - pad), TRUE);
        if (m_nFileColumnWidth != nFileWidth)
        {
            table::SetColumnWidth(m_hFileList, 0, nFileWidth);
            m_nFileColumnWidth = nFileWidth;
        }

        MoveWindow(
            m_hEditor, right_x, m.m_nEditorY, right_width, m.m_nEditorHeight, m_tPendingWrapViewport ? FALSE : TRUE);
        UpdateHorizontalScrollbar();
        MoveWindow(m_hPreview, right_x, m.m_nEditorY, right_width, m.m_nEditorHeight, TRUE);
        const auto tPlace = [](HWND hControl, RECT tBounds)
        {
            MoveWindow(hControl,
                       tBounds.left,
                       tBounds.top,
                       std::max(0L, tBounds.right - tBounds.left),
                       std::max(0L, tBounds.bottom - tBounds.top),
                       TRUE);
        };
        tPlace(m_hStatusBar, m.m_tOwner);
        tPlace(m_hStatusDetails, m.m_tDetails);
        tPlace(m_hEncodingSelector, m.m_tEncoding);
        PlaceFindBar();

        if (m_tPendingWrapViewport)
        {
            RestoreWrapViewport();
            if (m_tPendingWrapViewport)
            {
                ScheduleHorizontalScrollbarUpdate();
            }
        }

        if (m_bConflictVisible)
        {
            m_nConflictSplitterY = m.m_nConflictY - gap / 2;
        }
        else
        {
            m_nConflictSplitterY = 0;
        }
    }
};

EditorPage::EditorPage() : m_pImpl(std::make_unique<Impl>())
{
}

EditorPage::~EditorPage()
{
    if (m_pImpl->m_hTooltip && IsWindow(m_pImpl->m_hTooltip))
    {
        DestroyWindow(m_pImpl->m_hTooltip);
    }
    if (m_pImpl->m_hResizeGuide && IsWindow(m_pImpl->m_hResizeGuide))
    {
        DestroyWindow(m_pImpl->m_hResizeGuide);
    }
    if (m_pImpl->m_hHwnd && IsWindow(m_pImpl->m_hHwnd))
    {
        DestroyWindow(m_pImpl->m_hHwnd);
    }
    if (m_pImpl->m_hLexillaModule)
    {
        FreeLibrary(m_pImpl->m_hLexillaModule);
    }
    if (m_pImpl->m_hScintillaModule)
    {
        FreeLibrary(m_pImpl->m_hScintillaModule);
    }
    DeleteObject(m_pImpl->m_hFont);
    DeleteObject(m_pImpl->m_hTitleFont);
    DeleteObject(m_pImpl->m_hMonoFont);
    DeleteObject(m_pImpl->m_hCaptionFont);
}

bool EditorPage::Create(HWND hParent, HINSTANCE instance)
{
    m_pImpl->m_hInstance = instance;
    if (!RegisterPageClass(instance, &Impl::WindowProc) || !RegisterPathFrameClass(instance) ||
        !RegisterResizeGuideClass(instance) || !selector::RegisterClass(instance))
    {
        return false;
    }
    m_pImpl->m_hHwnd = CreateWindowExW(0,
                                       chKEditorPageClass,
                                       L"",
                                       WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                       0,
                                       0,
                                       0,
                                       0,
                                       hParent,
                                       nullptr,
                                       instance,
                                       m_pImpl.get());
    if (!m_pImpl->m_hHwnd)
    {
        return false;
    }
    if (!m_pImpl->m_tSurface.Initialize(m_pImpl->m_hHwnd))
    {
        return false;
    }
    if (!m_pImpl->m_tFindBar.Create(m_pImpl->m_hHwnd, instance, true))
    {
        return false;
    }
    m_pImpl->m_tFindBar.m_tAction = [tSelf = m_pImpl.get()](detail::CFindBar::Action tAction)
    {
        if (tAction == detail::CFindBar::Action::Changed || tAction == detail::CFindBar::Action::Closed)
        {
            if (tAction == detail::CFindBar::Action::Closed)
            {
                tSelf->m_nFindBarTop.reset();
            }
            tSelf->PlaceFindBar();
            if (tAction == detail::CFindBar::Action::Closed)
            {
                InvalidateRect(tSelf->m_hEditor, nullptr, FALSE);
            }
        }
        else if (tAction == detail::CFindBar::Action::Replace || tAction == detail::CFindBar::Action::ReplaceAll)
        {
            tSelf->ReplaceText(tSelf->m_tFindBar.query(),
                               tSelf->m_tFindBar.Replacement(),
                               tAction == detail::CFindBar::Action::ReplaceAll,
                               tSelf->m_tFindBar.MatchCase(),
                               tSelf->m_tFindBar.Regex());
        }
        else
        {
            tSelf->FindText(tSelf->m_tFindBar.query(),
                            tAction == detail::CFindBar::Action::Previous,
                            tSelf->m_tFindBar.MatchCase(),
                            tSelf->m_tFindBar.Regex());
        }
    };
    m_pImpl->m_hResizeGuide = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                              chKEditorResizeGuideClass,
                                              L"",
                                              WS_POPUP,
                                              0,
                                              0,
                                              0,
                                              0,
                                              m_pImpl->m_hHwnd,
                                              nullptr,
                                              instance,
                                              nullptr);
    if (m_pImpl->m_hResizeGuide)
    {
        SetLayeredWindowAttributes(m_pImpl->m_hResizeGuide, tKResizeGuideTransparentColor, 0, LWA_COLORKEY);
    }

    const UINT nDpi = detail::WindowDpi(hParent);
    m_pImpl->m_hFont = detail::CreateUiFont(nDpi, 10);
    m_pImpl->m_hCaptionFont = detail::CreateUiFont(nDpi, 9);
    m_pImpl->m_hTitleFont = detail::CreateUiFont(nDpi, 11, true);
    m_pImpl->m_hMonoFont = CreateFontW(-MulDiv(10, static_cast<int>(nDpi), 72),
                                       0,
                                       0,
                                       0,
                                       FW_NORMAL,
                                       FALSE,
                                       FALSE,
                                       FALSE,
                                       DEFAULT_CHARSET,
                                       OUT_DEFAULT_PRECIS,
                                       CLIP_DEFAULT_PRECIS,
                                       CLEARTYPE_QUALITY,
                                       FIXED_PITCH | FF_MODERN,
                                       L"Consolas");

    m_pImpl->m_hPathFrame = CreateWindowExW(0,
                                            chKEditorPathFrameClass,
                                            L"",
                                            WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                                            0,
                                            0,
                                            0,
                                            0,
                                            m_pImpl->m_hHwnd,
                                            nullptr,
                                            instance,
                                            nullptr);
    m_pImpl->m_hPathEdit = CreateWindowExW(0,
                                           L"EDIT",
                                           L"/",
                                           WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                           0,
                                           0,
                                           0,
                                           0,
                                           m_pImpl->m_hPathFrame,
                                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKPathEditId)),
                                           instance,
                                           nullptr);
    SendMessageW(m_pImpl->m_hPathEdit,
                 EM_SETMARGINS,
                 EC_LEFTMARGIN | EC_RIGHTMARGIN,
                 MAKELPARAM(detail::ScaleForDpi(8, nDpi), detail::ScaleForDpi(8, nDpi)));
    m_pImpl->m_hFileList = table::Create(instance, m_pImpl->m_hHwnd, nKFileListId, false);
    table::SetMarqueeSelection(m_pImpl->m_hFileList, true);
    const auto &tSystemFileIcons = file_icons::SharedSystemFileIcons();
    m_pImpl->m_nFolderIcon = tSystemFileIcons.folder;
    m_pImpl->m_nFileIcon = tSystemFileIcons.file;
    table::SetImageList(m_pImpl->m_hFileList, tSystemFileIcons.image_list);
    const std::array arFileColumns{table::Column{L"名称", detail::ScaleForDpi(220, nDpi), 1}};
    table::SetColumns(m_pImpl->m_hFileList, arFileColumns);
    table::SetFillLastColumn(m_pImpl->m_hFileList, true);
    table::SetTextProvider(m_pImpl->m_hFileList,
                           [tPage = m_pImpl.get()](const std::size_t nRow, const std::size_t nColumn)
                           {
                               return tPage->FileCellText(nRow, nColumn);
                           });
    table::SetImageProvider(m_pImpl->m_hFileList,
                            [tPage = m_pImpl.get()](const std::size_t nRow)
                            {
                                return tPage->FileIcon(nRow);
                            });

    m_pImpl->m_hPreview =
        CreateWindowExW(0,
                        L"EDIT",
                        m_pImpl->m_bScintillaAvailable ? L""
                                                       : L"未找到 Scintilla.dll。\r\n请将 Scintilla.dll 和 "
                                                         L"Lexilla.dll 放在应用程序目录。",
                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | ES_MULTILINE | ES_READONLY |
                            ES_AUTOVSCROLL | ES_AUTOHSCROLL,
                        0,
                        0,
                        0,
                        0,
                        m_pImpl->m_hHwnd,
                        nullptr,
                        instance,
                        nullptr);
    m_pImpl->m_hStatusBar = CreateWindowExW(0,
                                            L"STATIC",
                                            L"未打开文件",
                                            WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS,
                                            0,
                                            0,
                                            0,
                                            0,
                                            m_pImpl->m_hHwnd,
                                            nullptr,
                                            instance,
                                            nullptr);
    m_pImpl->m_hStatusDetails = CreateWindowExW(0,
                                                L"STATIC",
                                                L"",
                                                WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_CENTERIMAGE | SS_ENDELLIPSIS,
                                                0,
                                                0,
                                                0,
                                                0,
                                                m_pImpl->m_hHwnd,
                                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKStatusDetailsId)),
                                                instance,
                                                nullptr);
    m_pImpl->m_hEncodingSelector = CreateWindowExW(0,
                                                   selector::kClassName,
                                                   L"选择编码",
                                                   WS_CHILD | WS_TABSTOP | WS_CLIPSIBLINGS,
                                                   0,
                                                   0,
                                                   0,
                                                   0,
                                                   m_pImpl->m_hHwnd,
                                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKEncodingSelectorId)),
                                                   instance,
                                                   nullptr);
    if (!m_pImpl->m_hEncodingSelector)
    {
        return false;
    }
    SendMessageW(m_pImpl->m_hEncodingSelector, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"UTF-8"));
    SendMessageW(m_pImpl->m_hEncodingSelector, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"GB2312"));
    SendMessageW(m_pImpl->m_hEncodingSelector, CB_SETCURSEL, 0, 0);
    SendMessageW(m_pImpl->m_hEncodingSelector, CB_SETITEMHEIGHT, 0, detail::ScaleForDpi(22, nDpi));
    selector::SetTerminalOverlayStyle(m_pImpl->m_hEncodingSelector, true);

    for (HWND hControl : {m_pImpl->m_hPathFrame,
                          m_pImpl->m_hPathEdit,
                          m_pImpl->m_hFileList,
                          m_pImpl->m_hEditor,
                          m_pImpl->m_hPreview,
                          m_pImpl->m_hStatusBar,
                          m_pImpl->m_hStatusDetails,
                          m_pImpl->m_hEncodingSelector})
    {
        detail::ApplySelfDrawnTheme(hControl);
        detail::SetControlFont(hControl, m_pImpl->m_hFont);
    }
    table::ApplyTheme(m_pImpl->m_hFileList);
    detail::SetControlFont(m_pImpl->m_hPathEdit, m_pImpl->m_hFont);
    detail::SetControlFont(m_pImpl->m_hStatusBar, m_pImpl->m_hCaptionFont);
    detail::SetControlFont(m_pImpl->m_hStatusDetails, m_pImpl->m_hCaptionFont);
    detail::SetControlFont(m_pImpl->m_hEncodingSelector, m_pImpl->m_hCaptionFont);
    detail::SetControlFont(m_pImpl->m_hPreview, m_pImpl->m_hMonoFont);
    for (HWND hControl : {m_pImpl->m_hEditor, m_pImpl->m_hPreview, m_pImpl->m_hFileList, m_pImpl->m_hPathEdit})
    {
        m_pImpl->Subclass(hControl);
    }
    m_pImpl->m_hTooltip = CreateWindowExW(WS_EX_TOPMOST,
                                          TOOLTIPS_CLASSW,
                                          nullptr,
                                          WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                          CW_USEDEFAULT,
                                          CW_USEDEFAULT,
                                          CW_USEDEFAULT,
                                          CW_USEDEFAULT,
                                          m_pImpl->m_hHwnd,
                                          nullptr,
                                          instance,
                                          nullptr);
    if (m_pImpl->m_hTooltip)
    {
        for (const auto tControl : {m_pImpl->m_hHwnd, m_pImpl->m_hStatusBar, m_pImpl->m_hPathEdit})
        {
            TOOLINFOW tInfo{sizeof(tInfo)};
            tInfo.uFlags = TTF_IDISHWND | TTF_SUBCLASS | TTF_TRANSPARENT;
            tInfo.hwnd = m_pImpl->m_hHwnd;
            tInfo.uId = reinterpret_cast<UINT_PTR>(tControl);
            tInfo.lpszText = LPSTR_TEXTCALLBACKW;
            SendMessageW(m_pImpl->m_hTooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tInfo));
        }
        SendMessageW(m_pImpl->m_hTooltip, TTM_SETMAXTIPWIDTH, 0, detail::ScaleForDpi(520, nDpi));
    }
    SetDirectoryState({ViewPhase::Idle, L"双击侧栏服务器以打开文件", ViewRecoveryAction::None});
    m_pImpl->LoadActiveDocument();
    return true;
}

void EditorPage::ReclaimInactiveCleanDocuments(std::size_t nBudgetBytes)
{
    m_pImpl->ReclaimInactiveCleanDocuments(nBudgetBytes);
}
std::size_t EditorPage::resident_document_bytes() const noexcept
{
    std::size_t nBytes{};
    for (const auto &tDocument : m_pImpl->m_arDocuments)
    {
        nBytes +=
            tDocument.m_sContent.capacity() + (tDocument.m_pSharedContent ? tDocument.m_pSharedContent->capacity() : 0);
    }
    return nBytes;
}

void EditorPage::SetBounds(int nX, int nY, int nWidth, int nHeight)
{
    detail::SetChildBounds(m_pImpl->m_hHwnd, nX, nY, nWidth, nHeight);
}

void EditorPage::Show(bool bVisible)
{
    if (m_pImpl->m_tSurface.HasCachedHeader())
    {
        if (bVisible)
        {
            KillTimer(m_pImpl->m_hHwnd, tKHeaderReleaseTimerId);
        }
        else if (!SetTimer(m_pImpl->m_hHwnd, tKHeaderReleaseTimerId, nKHeaderReuseMs, nullptr))
        {
            m_pImpl->m_tSurface.ReleaseCachedHeader();
        }
    }
    if (!bVisible)
    {
        ShowWindow(m_pImpl->m_hHwnd, SW_HIDE);
        return;
    }
    if (!m_pImpl->m_bEditorInitializationAttempted)
    {
        (void)m_pImpl->EnsureEditorControl();
        m_pImpl->LoadActiveDocument();
    }
    ShowWindow(m_pImpl->m_hHwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(m_pImpl->m_hHwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    const bool bRestoring = m_pImpl->m_tPendingWrapViewport.has_value();
    if (bRestoring)
    {
        m_pImpl->ScheduleHorizontalScrollbarUpdate();
    }
    // 保留整个子树的失效通知以防离页残影，但不在导航回调内同步擦除/重画 Scintilla。
    // 首帧由消息循环合并提交，未保存文本和待恢复的换行锚点不受影响。
    RedrawWindow(m_pImpl->m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
}

void EditorPage::ShowFindBar(bool bReplace)
{
    m_pImpl->ShowFindBar(bReplace);
}
bool EditorPage::FindText(std::wstring_view sQuery, bool bBackwards, bool bMatchCase, bool bRegex)
{
    return m_pImpl->FindText(sQuery, bBackwards, bMatchCase, bRegex);
}
std::size_t EditorPage::ReplaceText(
    std::wstring_view sQuery, std::wstring_view sReplacement, bool bAll, bool bMatchCase, bool bRegex)
{
    return m_pImpl->ReplaceText(sQuery, sReplacement, bAll, bMatchCase, bRegex);
}

void EditorPage::ApplyTheme()
{
    m_pImpl->m_tFindBar.ApplyTheme();
    detail::ApplyThemeToWindowTree(m_pImpl->m_hHwnd);
    table::ApplyTheme(m_pImpl->m_hFileList);
    if (m_pImpl->m_hEditor)
    {
        m_pImpl->ConfigureScintilla();
    }
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->Layout(tRect.right, tRect.bottom);
    RedrawWindow(m_pImpl->m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void EditorPage::SetWordWrap(bool bEnabled)
{
    if (m_pImpl->m_bWordWrap == bEnabled)
    {
        return;
    }
    m_pImpl->CaptureWrapViewport();
    m_pImpl->m_bWordWrap = bEnabled;
    if (!m_pImpl->m_hEditor || !m_pImpl->m_bScintillaAvailable)
    {
        return;
    }
    SendMessageW(m_pImpl->m_hEditor, nKSciSetWrapMode, bEnabled ? 1 : 0, 0);
    if (bEnabled)
    {
        SendMessageW(m_pImpl->m_hEditor, nKSciSetXOffset, 0, 0);
    }
    // 设置页操作时编辑控件是隐藏的，不能把未完成折行的几何当成最终结果。
    // 可见时立即恢复，隐藏时保留锚点，到页面重新显示后的消息轮次再应用。
    m_pImpl->RestoreWrapViewport();
    m_pImpl->ScheduleHorizontalScrollbarUpdate();
    m_pImpl->UpdateEditorScrollbarWindows();
}

bool EditorPage::word_wrap() const noexcept
{
    return m_pImpl->m_bWordWrap;
}

void EditorPage::RefreshLayout()
{
    if (!m_pImpl->m_hHwnd || !IsWindow(m_pImpl->m_hHwnd))
    {
        return;
    }
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->m_tSurface.Resize(tRect.right, tRect.bottom);
    m_pImpl->Layout(tRect.right, tRect.bottom);

    // file_list 从未随共享侧栏隐藏；这里显式恢复可见状态并刷新自绘表格，防止
    // SWP_NOREDRAW 调整父页面边界后，旧区域被主窗口背景覆盖而没有产生新的 WM_PAINT。
    ShowWindow(m_pImpl->m_hPathFrame, SW_SHOWNOACTIVATE);
    ShowWindow(m_pImpl->m_hFileList, SW_SHOWNOACTIVATE);
    table::Refresh(m_pImpl->m_hFileList, true);
    RedrawWindow(
        m_pImpl->m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void EditorPage::SetServer(EditorServerOption tServer)
{
    SetServers({std::move(tServer)});
}

void EditorPage::SetServers(std::vector<EditorServerOption> arServers, std::string sSelectedServerId)
{
    m_pImpl->m_arServerOptions = std::move(arServers);
    std::ranges::stable_sort(m_pImpl->m_arServerOptions,
                             [](const EditorServerOption &tLeft, const EditorServerOption &tRight)
                             {
                                 if (tLeft.fixed_first != tRight.fixed_first)
                                 {
                                     return tLeft.fixed_first;
                                 }
                                 return CompareStringOrdinal(tLeft.label.c_str(), -1, tRight.label.c_str(), -1, TRUE) ==
                                        CSTR_LESS_THAN;
                             });
    if (!sSelectedServerId.empty())
    {
        m_pImpl->m_sSelectedServerId = std::move(sSelectedServerId);
    }
    else if (!m_pImpl->m_sSelectedServerId.empty() &&
             std::ranges::none_of(m_pImpl->m_arServerOptions,
                                  [tImpl = m_pImpl.get()](const EditorServerOption &tOption)
                                  {
                                      return tOption.id == tImpl->m_sSelectedServerId;
                                  }))
    {
        m_pImpl->m_sSelectedServerId.clear();
    }
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
}

void EditorPage::SetRemotePath(std::wstring sRemotePath)
{
    SetWindowTextW(m_pImpl->m_hPathEdit, sRemotePath.c_str());
}

void EditorPage::SetFileEntries(std::vector<EditorFileEntry> arEntries)
{
    std::vector<Impl::TFileRow> arRows;
    arRows.reserve(arEntries.size());
    for (auto &tEntry : arEntries)
    {
        if (!tEntry.name.empty() && (tEntry.name == L".." || tEntry.name.front() != L'.'))
        {
            arRows.emplace_back(std::move(tEntry));
        }
    }
    std::ranges::sort(arRows,
                      [](const auto &tLeft, const auto &tRight)
                      {
                          if (tLeft.name == L".." || tRight.name == L"..")
                          {
                              return tLeft.name == L".." && tRight.name != L"..";
                          }
                          if (tLeft.directory != tRight.directory)
                          {
                              return tLeft.directory && !tRight.directory;
                          }
                          return _wcsicmp(tLeft.name.c_str(), tRight.name.c_str()) < 0;
                      });
    const bool bOnlyParent = arRows.size() == 1 && arRows.front().name == L"..";
    if (arRows.empty() || bOnlyParent)
    {
        m_pImpl->m_tDirectoryState = {ViewPhase::Empty, L"文件夹为空", ViewRecoveryAction::None};
        EditorFileEntry tPlaceholder;
        tPlaceholder.name = L"文件夹为空";
        tPlaceholder.placeholder = true;
        arRows.emplace_back(std::move(tPlaceholder));
    }
    else
    {
        m_pImpl->m_tDirectoryState = {ViewPhase::Ready, {}, ViewRecoveryAction::None};
    }
    m_pImpl->m_arFileEntries = std::move(arRows);
    table::SetRowCount(m_pImpl->m_hFileList, m_pImpl->m_arFileEntries.size());
    table::Refresh(m_pImpl->m_hFileList);
}

void EditorPage::SetDirectoryState(ViewState tState)
{
    m_pImpl->m_tDirectoryState = std::move(tState);
    if (m_pImpl->m_tDirectoryState.phase == ViewPhase::Ready)
    {
        return;
    }
    EditorFileEntry tPlaceholder;
    tPlaceholder.placeholder = true;
    tPlaceholder.name = m_pImpl->m_tDirectoryState.message;
    if (tPlaceholder.name.empty())
    {
        tPlaceholder.name =
            m_pImpl->m_tDirectoryState.phase == ViewPhase::Loading ? L"正在加载目录…" : L"选择服务器打开文件";
    }
    if (m_pImpl->m_tDirectoryState.action == ViewRecoveryAction::Retry)
    {
        tPlaceholder.status = L"双击重试";
    }
    else if (m_pImpl->m_tDirectoryState.action == ViewRecoveryAction::ManageServer)
    {
        tPlaceholder.status = L"双击管理";
    }
    std::vector<Impl::TFileRow> arRows;
    arRows.emplace_back(std::move(tPlaceholder));
    m_pImpl->m_arFileEntries = std::move(arRows);
    table::SetRowCount(m_pImpl->m_hFileList, 1);
    table::Refresh(m_pImpl->m_hFileList);
}

void EditorPage::SetViewActionCallback(ViewActionCallback tCallback)
{
    m_pImpl->m_tViewAction = std::move(tCallback);
}

bool EditorPage::ActivateServer(const std::string_view sServerId)
{
    if (sServerId.empty())
    {
        return false;
    }
    m_pImpl->m_sSelectedServerId.assign(sServerId);
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
    InvokeSafely(m_pImpl->m_tServerChanged, m_pImpl->m_sSelectedServerId);
    return true;
}

EditorDocumentId EditorPage::OpenDocument(EditorDocumentDescriptor tDocument)
{
    ++m_pImpl->m_nMemoryEpoch;
    if (tDocument.kind == EditorDocumentKind::Binary)
    {
        return OpenBinaryDocument(std::move(tDocument), {});
    }
    if (tDocument.id == 0)
    {
        tDocument.id = m_pImpl->m_tNextDocumentId++;
    }
    else
    {
        m_pImpl->m_tNextDocumentId = (std::max)(m_pImpl->m_tNextDocumentId, tDocument.id + 1U);
    }
    if (auto *pExisting = m_pImpl->FindDocument(tDocument.id))
    {
        pExisting->m_sTitle = std::move(tDocument.title);
        m_pImpl->BindDocumentServer(*pExisting, std::move(tDocument.server_id));
        pExisting->m_sRemotePath = std::move(tDocument.remote_path);
        pExisting->m_sContent = std::move(tDocument.content);
        pExisting->m_pSharedContent = tDocument.shared_content
                                          ? std::move(tDocument.shared_content)
                                          : std::make_shared<const std::string>(std::move(pExisting->m_sContent));
        pExisting->m_pReloadContent = std::move(tDocument.reload_content);
        pExisting->m_bReleaseCleanContent = std::move(tDocument.release_clean_content);
        pExisting->m_bTextUnloaded = false;
        pExisting->m_nLastUse = ++m_pImpl->m_nTextUseClock;
        pExisting->m_tEncoding = tDocument.encoding;
        pExisting->m_tEol = tDocument.eol;
        pExisting->m_tKind = tDocument.kind;
        pExisting->m_bReadOnly = tDocument.read_only || tDocument.kind == EditorDocumentKind::ReadOnlyLarge;
        pExisting->m_bDirty = tDocument.dirty;
        pExisting->m_arChangedLines.clear();
        pExisting->m_nTouchedMarkCount = 0;
        pExisting->m_sPreview =
            tDocument.kind == EditorDocumentKind::ReadOnlyLarge ? Utf8ToWide(Impl::Text(*pExisting)) : std::wstring{};
        InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
        if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == pExisting->m_tId)
        {
            m_pImpl->LoadActiveDocument();
        }
        else
        {
            m_pImpl->ActivateDocument(pExisting->m_tId);
        }
        return tDocument.id;
    }

    Impl::TDocumentState tState;
    tState.m_tId = tDocument.id;
    tState.m_sTitle = tDocument.title.empty() ? L"未命名" : std::move(tDocument.title);
    m_pImpl->BindDocumentServer(tState, std::move(tDocument.server_id));
    tState.m_sRemotePath = std::move(tDocument.remote_path);
    tState.m_sContent = std::move(tDocument.content);
    tState.m_pSharedContent = tDocument.shared_content
                                  ? std::move(tDocument.shared_content)
                                  : std::make_shared<const std::string>(std::move(tState.m_sContent));
    tState.m_pReloadContent = std::move(tDocument.reload_content);
    tState.m_bReleaseCleanContent = std::move(tDocument.release_clean_content);
    tState.m_tEncoding = tDocument.encoding;
    tState.m_tEol = tDocument.eol;
    tState.m_tKind = tDocument.kind;
    tState.m_bReadOnly = tDocument.read_only || tDocument.kind == EditorDocumentKind::ReadOnlyLarge;
    tState.m_bDirty = tDocument.dirty;
    if (tState.m_tKind == EditorDocumentKind::ReadOnlyLarge && !Impl::Text(tState).empty())
    {
        tState.m_sPreview = Utf8ToWide(Impl::Text(tState));
    }
    m_pImpl->m_arDocuments.push_back(std::move(tState));

    m_pImpl->ActivateDocument(tDocument.id);
    return tDocument.id;
}

EditorDocumentId EditorPage::OpenBinaryDocument(EditorDocumentDescriptor tDocument, std::span<const std::byte> arBytes)
{
    ++m_pImpl->m_nMemoryEpoch;
    tDocument.kind = EditorDocumentKind::Binary;
    tDocument.read_only = true;
    if (tDocument.id == 0)
    {
        tDocument.id = m_pImpl->m_tNextDocumentId++;
    }
    else
    {
        m_pImpl->m_tNextDocumentId = (std::max)(m_pImpl->m_tNextDocumentId, tDocument.id + 1U);
    }
    bool bTruncated = false;
    std::wstring sPreview = BuildHexPreview(arBytes, bTruncated);
    if (auto *pExisting = m_pImpl->FindDocument(tDocument.id))
    {
        pExisting->m_sTitle = std::move(tDocument.title);
        m_pImpl->BindDocumentServer(*pExisting, std::move(tDocument.server_id));
        pExisting->m_sRemotePath = std::move(tDocument.remote_path);
        // 同一路径重新打开可能已经变成二进制。必须同时解除旧正文和冷缓存回调，
        // 否则激活预览时会尝试恢复旧文本，甚至因旧快照不可用而无法切到该标签。
        std::string{}.swap(pExisting->m_sContent);
        pExisting->m_pSharedContent.reset();
        pExisting->m_pReloadContent = {};
        pExisting->m_bReleaseCleanContent = {};
        pExisting->m_bTextUnloaded = false;
        pExisting->m_arChangedLines.clear();
        pExisting->m_nTouchedMarkCount = 0;
        pExisting->m_sPreview = std::move(sPreview);
        pExisting->m_tEncoding = tDocument.encoding;
        pExisting->m_tEol = tDocument.eol;
        pExisting->m_tKind = EditorDocumentKind::Binary;
        pExisting->m_bReadOnly = true;
        pExisting->m_bDirty = false;
        pExisting->m_bPreviewTruncated = bTruncated;
        InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
        if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == pExisting->m_tId)
        {
            m_pImpl->LoadActiveDocument();
        }
        else
        {
            m_pImpl->ActivateDocument(pExisting->m_tId);
        }
        // 激活回调可以关闭标签或重分配文档数组，不再解引用进入回调前的指针。
        return tDocument.id;
    }

    Impl::TDocumentState tState;
    tState.m_tId = tDocument.id;
    tState.m_sTitle = tDocument.title.empty() ? L"未命名" : std::move(tDocument.title);
    m_pImpl->BindDocumentServer(tState, std::move(tDocument.server_id));
    tState.m_sRemotePath = std::move(tDocument.remote_path);
    tState.m_sPreview = std::move(sPreview);
    tState.m_tEncoding = tDocument.encoding;
    tState.m_tEol = tDocument.eol;
    tState.m_tKind = EditorDocumentKind::Binary;
    tState.m_bReadOnly = true;
    tState.m_bPreviewTruncated = bTruncated;
    m_pImpl->m_arDocuments.push_back(std::move(tState));
    m_pImpl->ActivateDocument(tDocument.id);
    return tDocument.id;
}

bool EditorPage::OpenDocument(std::wstring sTabTitle, const std::string &sUtf8Text, bool bReadOnly)
{
    if (m_pImpl->m_bEditorInitializationAttempted && !m_pImpl->m_bScintillaAvailable)
    {
        return false;
    }
    EditorDocumentDescriptor tDocument;
    tDocument.title = std::move(sTabTitle);
    tDocument.content = sUtf8Text;
    tDocument.read_only = bReadOnly;
    OpenDocument(std::move(tDocument));
    return true;
}

bool EditorPage::ActivateDocument(EditorDocumentId tId)
{
    return m_pImpl->ActivateDocument(tId);
}

bool EditorPage::CloseDocument(EditorDocumentId tId)
{
    return m_pImpl->CloseDocument(tId);
}

void EditorPage::RequestCloseDocument(EditorDocumentId tId)
{
    m_pImpl->RequestCloseDocument(tId);
}

bool EditorPage::SetDocumentContent(EditorDocumentId tId,
                                    std::string sContent,
                                    EditorTextEncoding tEncoding,
                                    EditorEolStyle tEol,
                                    EditorDocumentKind tKind,
                                    bool bReadOnly,
                                    bool bDirty)
{
    ++m_pImpl->m_nMemoryEpoch;
    auto *pDocument = m_pImpl->FindDocument(tId);
    if (!pDocument)
    {
        return false;
    }
    pDocument->m_sContent = std::move(sContent);
    pDocument->m_pSharedContent.reset();
    pDocument->m_bTextUnloaded = false;
    pDocument->m_tEncoding = tEncoding;
    pDocument->m_tEol = tEol;
    pDocument->m_tKind = tKind;
    pDocument->m_bReadOnly = bReadOnly || tKind != EditorDocumentKind::Text;
    pDocument->m_bDirty = bDirty;
    pDocument->m_bSaving = false;
    if (tKind == EditorDocumentKind::ReadOnlyLarge)
    {
        pDocument->m_sPreview = Utf8ToWide(pDocument->m_sContent);
    }
    else if (tKind == EditorDocumentKind::Binary)
    {
        pDocument->m_sPreview.clear();
        pDocument->m_bPreviewTruncated = false;
    }
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
    if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId)
    {
        m_pImpl->LoadActiveDocument();
    }
    return true;
}

void EditorPage::SetDocumentSaving(EditorDocumentId tId, bool bSaving)
{
    ++m_pImpl->m_nMemoryEpoch;
    auto *pDocument = m_pImpl->FindDocument(tId);
    if (!pDocument)
    {
        return;
    }
    pDocument->m_bSaving = bSaving;
    if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId && m_pImpl->m_hEncodingSelector)
    {
        EnableWindow(m_pImpl->m_hEncodingSelector, !bSaving && !pDocument->m_bClosing && !pDocument->m_bReadOnly);
    }
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
    if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId)
    {
        m_pImpl->UpdateStatus();
    }
}

void EditorPage::SetDocumentClosing(EditorDocumentId tId, bool bClosing)
{
    ++m_pImpl->m_nMemoryEpoch;
    auto *pDocument = m_pImpl->FindDocument(tId);
    if (!pDocument)
    {
        return;
    }
    pDocument->m_bClosing = bClosing;
    if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId)
    {
        SendMessageW(m_pImpl->m_hEditor,
                     nKSciSetReadOnly,
                     bClosing || pDocument->m_bReadOnly || pDocument->m_tKind != EditorDocumentKind::Text,
                     0);
        EnableWindow(m_pImpl->m_hEncodingSelector, !bClosing && !pDocument->m_bSaving && !pDocument->m_bReadOnly);
        m_pImpl->UpdateStatus();
    }
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
}

void EditorPage::MarkDocumentSaved(EditorDocumentId tId)
{
    ++m_pImpl->m_nMemoryEpoch;
    const std::weak_ptr<unsigned char> pWeak = m_pImpl->m_pMemoryLifetime;
    auto *pDocument = m_pImpl->FindDocument(tId);
    if (!pDocument)
    {
        return;
    }
    if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId)
    {
        m_pImpl->SyncActiveContent();
        if (m_pImpl->m_bScintillaAvailable && pDocument->m_tKind == EditorDocumentKind::Text)
        {
            m_pImpl->m_bLoadingDocument = true;
            SendMessageW(m_pImpl->m_hEditor, nKSciSetSavePoint, 0, 0);
            m_pImpl->m_bLoadingDocument = false;
        }
        // 延迟加载时正文仍只在DocumentState中；只有原生活动缓冲拥有正文才可释放副本。
        if (m_pImpl->m_bScintillaAvailable && m_pImpl->m_hEditor && pDocument->m_tKind == EditorDocumentKind::Text)
        {
            std::string{}.swap(pDocument->m_sContent);
        }
    }
    pDocument->m_bDirty = false;
    pDocument->m_bSaving = false;
    if (pDocument->m_pReloadContent && !m_pImpl->m_bMemoryCallbackActive)
    {
        const auto tReload = pDocument->m_pReloadContent;
        const auto tEpoch = m_pImpl->m_nMemoryEpoch;
        m_pImpl->m_bMemoryCallbackActive = true;
        try
        {
            auto tLoaded = tReload();
            if (pWeak.expired())
            {
                return;
            }
            m_pImpl->m_bMemoryCallbackActive = false;
            if (m_pImpl->m_nMemoryEpoch != tEpoch)
            {
                return;
            }
            pDocument = m_pImpl->FindDocument(tId);
            if (!pDocument)
            {
                return;
            }
            if (tLoaded)
            {
                pDocument->m_pSharedContent = std::move(tLoaded);
                std::string{}.swap(pDocument->m_sContent);
            }
        }
        catch (...)
        {
            if (pWeak.expired())
            {
                return;
            }
            m_pImpl->m_bMemoryCallbackActive = false;
            if (m_pImpl->m_nMemoryEpoch != tEpoch)
            {
                return;
            }
            pDocument = m_pImpl->FindDocument(tId);
            if (!pDocument)
            {
                return;
            }
            // 保存已完成；快照重取失败时保留已有副本/活动Scintilla正文。
        }
    }
    if (pWeak.expired())
    {
        return;
    }
    pDocument = m_pImpl->FindDocument(tId);
    if (!pDocument)
    {
        return;
    }
    pDocument->m_bTrustedSavepoint = true;
    pDocument->m_tSavedEncoding = pDocument->m_tEncoding;
    pDocument->m_arChangedLines.clear();
    pDocument->m_nTouchedMarkCount = 0;
    if (m_pImpl->m_tActiveId == tId)
    {
        SendMessageW(m_pImpl->m_hEditor, nKSciMarkerDeleteAll, nKRestoredChangeMarker, 0);
    }
    pDocument->m_sConflict.clear();
    if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId && m_pImpl->m_hEncodingSelector)
    {
        EnableWindow(m_pImpl->m_hEncodingSelector, true);
    }
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
    m_pImpl->UpdateStatus();
    m_pImpl->UpdateConflictBar();
    m_pImpl->ReclaimInactiveCleanDocuments(16U * 1024U * 1024U);
}

void EditorPage::SetDocumentLocation(EditorDocumentId tId,
                                     std::wstring sTitle,
                                     std::string sServerId,
                                     std::wstring sPath)
{
    if (auto *pDocument = m_pImpl->FindDocument(tId))
    {
        pDocument->m_sTitle = std::move(sTitle);
        m_pImpl->BindDocumentServer(*pDocument, std::move(sServerId));
        pDocument->m_sRemotePath = std::move(sPath);
        if (m_pImpl->m_tActiveId == tId && m_pImpl->m_bScintillaAvailable)
        {
            m_pImpl->ConfigureLexer(*pDocument);
        }
        m_pImpl->UpdateStatus();
        InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
    }
}

bool EditorPage::DocumentDirty(EditorDocumentId tId) const noexcept
{
    const auto *pDocument = m_pImpl->FindDocument(tId);
    return pDocument && pDocument->m_bDirty;
}

void EditorPage::SetDocumentDirty(EditorDocumentId tId, bool bDirty)
{
    ++m_pImpl->m_nMemoryEpoch;
    if (!bDirty)
    {
        MarkDocumentSaved(tId);
    }
    else if (auto *pDocument = m_pImpl->FindDocument(tId))
    {
        pDocument->m_bDirty = true;
        m_pImpl->UpdateStatus();
        InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
    }
}

void EditorPage::SetDocumentConflict(EditorDocumentId tId, std::wstring sMessage)
{
    if (auto *pDocument = m_pImpl->FindDocument(tId))
    {
        pDocument->m_bSaving = false;
        pDocument->m_sConflict = std::move(sMessage);
        if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId && m_pImpl->m_hEncodingSelector)
        {
            EnableWindow(m_pImpl->m_hEncodingSelector, true);
        }
        InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
        if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId)
        {
            m_pImpl->UpdateStatus();
            m_pImpl->UpdateConflictBar();
        }
    }
}

void EditorPage::ClearDocumentConflict(EditorDocumentId tId)
{
    if (auto *pDocument = m_pImpl->FindDocument(tId))
    {
        pDocument->m_sConflict.clear();
        if (m_pImpl->m_tActiveId && *m_pImpl->m_tActiveId == tId)
        {
            m_pImpl->UpdateConflictBar();
        }
    }
}

std::optional<std::string> EditorPage::DocumentText(EditorDocumentId tId)
{
    const std::weak_ptr<unsigned char> pWeak = m_pImpl->m_pMemoryLifetime;
    auto *pDocument = m_pImpl->FindDocument(tId);
    if (!pDocument || pDocument->m_tKind != EditorDocumentKind::Text)
    {
        return std::nullopt;
    }
    if (m_pImpl->m_tActiveId == tId && m_pImpl->m_bScintillaAvailable && m_pImpl->m_hEditor &&
        (pDocument->m_bDirty || !pDocument->m_pSharedContent))
    {
        // 草稿、差异和退出快照只读一次原生正文，直接移交给调用者。真正切换文档时
        // SyncActiveContent 才需要保留副本并收集行标记；不动原生选区和撤销栈。
        auto sText = m_pImpl->EditorText();
        pDocument->m_pSharedContent.reset();
        std::string{}.swap(pDocument->m_sContent);
        return sText;
    }
    if (!m_pImpl->EnsureDocumentText(tId) || pWeak.expired())
    {
        return std::nullopt;
    }
    pDocument = m_pImpl->FindDocument(tId);
    return pDocument ? std::optional<std::string>(Impl::Text(*pDocument)) : std::nullopt;
}

bool EditorPage::DocumentSaving(EditorDocumentId tId) const noexcept
{
    const auto *pDocument = m_pImpl->FindDocument(tId);
    return pDocument && pDocument->m_bSaving;
}

std::optional<EditorSaveRequest> EditorPage::DocumentSnapshot(EditorDocumentId tId)
{
    auto tText = DocumentText(tId);
    // 冷文档加载回调可以销毁页面。DocumentText 已检查生命周期，失败后不能再访问 m_pImpl。
    if (!tText)
    {
        return std::nullopt;
    }
    const auto *pDocument = m_pImpl->FindDocument(tId);
    if (!pDocument)
    {
        return std::nullopt;
    }
    return EditorSaveRequest{tId, std::move(*tText), pDocument->m_tEncoding, pDocument->m_tEol};
}

std::optional<EditorDocumentId> EditorPage::active_document() const noexcept
{
    return m_pImpl->m_tActiveId;
}

std::size_t EditorPage::document_count() const noexcept
{
    return m_pImpl->m_arDocuments.size();
}

void EditorPage::SetSaveRequestedCallback(SaveRequestCallback tCallback)
{
    m_pImpl->m_tSaveRequested = std::move(tCallback);
}

void EditorPage::SetEncodingChangedCallback(SaveRequestCallback tCallback)
{
    m_pImpl->m_tEncodingChanged = std::move(tCallback);
}

void EditorPage::SetOverwriteRequestedCallback(SaveRequestCallback tCallback)
{
    m_pImpl->m_tOverwriteRequested = std::move(tCallback);
}

void EditorPage::SetSaveAsRequestedCallback(SaveRequestCallback tCallback)
{
    m_pImpl->m_tSaveAsRequested = std::move(tCallback);
}

void EditorPage::SetDiffRequestedCallback(DocumentActionCallback tCallback)
{
    m_pImpl->m_tDiffRequested = std::move(tCallback);
}

void EditorPage::SetChangesRequestedCallback(DocumentActionCallback tCallback)
{
    m_pImpl->m_tChangesRequested = std::move(tCallback);
}

void EditorPage::RequestChanges()
{
    m_pImpl->HandleCommand(nKChangesId, BN_CLICKED);
}

HWND EditorPage::ShowChangesView(std::wstring sTitle, std::string sReport)
{
    WNDCLASSW tWc{};
    tWc.hInstance = m_pImpl->m_hInstance;
    tWc.lpfnWndProc = ChangesViewProc;
    tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWc.lpszClassName = chKChangesViewClass;
    if (!RegisterClassW(&tWc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        return nullptr;
    }
    auto tState = std::make_unique<ChangesViewContext>();
    tState->m_hModule = LoadLibraryW((detail::ExecutableDirectory() / L"Scintilla.dll").c_str());
    if (!tState->m_hModule)
    {
        return nullptr;
    }
    tState->m_sReport = std::move(sReport);
    const auto tOwner = GetAncestor(m_pImpl->m_hHwnd, GA_ROOT);
    const auto tDpi = detail::WindowDpi(tOwner);
    MONITORINFO tMonitor{sizeof(tMonitor)};
    GetMonitorInfoW(MonitorFromWindow(tOwner, MONITOR_DEFAULTTONEAREST), &tMonitor);
    RECT tAnchor{};
    if (!GetWindowRect(tOwner, &tAnchor))
    {
        tAnchor = tMonitor.rcWork;
    }
    const int nWidth =
        std::min(detail::ScaleForDpi(850, tDpi), static_cast<int>(tMonitor.rcWork.right - tMonitor.rcWork.left));
    const int nHeight =
        std::min(detail::ScaleForDpi(600, tDpi), static_cast<int>(tMonitor.rcWork.bottom - tMonitor.rcWork.top));
    const int nX = std::clamp(static_cast<int>(tAnchor.left + (tAnchor.right - tAnchor.left - nWidth) / 2),
                              static_cast<int>(tMonitor.rcWork.left),
                              static_cast<int>(tMonitor.rcWork.right) - nWidth);
    const int nY = std::clamp(static_cast<int>(tAnchor.top + (tAnchor.bottom - tAnchor.top - nHeight) / 2),
                              static_cast<int>(tMonitor.rcWork.top),
                              static_cast<int>(tMonitor.rcWork.bottom) - nHeight);
    const auto tView = CreateWindowExW(WS_EX_TOOLWINDOW,
                                       chKChangesViewClass,
                                       sTitle.c_str(),
                                       WS_OVERLAPPEDWINDOW,
                                       nX,
                                       nY,
                                       nWidth,
                                       nHeight,
                                       tOwner,
                                       nullptr,
                                       m_pImpl->m_hInstance,
                                       tState.get());
    if (tView)
    {
        // 创建成功后才移交上下文和 DLL 引用，资源不足时不影响源文件及撤销栈。
        tState->m_bWindowOwned = true;
        tState.release();
        ShowWindow(tView, SW_SHOW);
    }
    return tView;
}

std::wstring EditorPage::DocumentDisplayName(EditorDocumentId tId) const
{
    const auto *pDocument = m_pImpl->FindDocument(tId);
    if (!pDocument)
    {
        return {};
    }
    return pDocument->m_sServerName.empty() ? pDocument->m_sTitle
                                            : pDocument->m_sServerName + L" " + pDocument->m_sTitle;
}

void EditorPage::SetCloseRequestedCallback(CloseRequestCallback tCallback)
{
    m_pImpl->m_tCloseRequested = std::move(tCallback);
}

void EditorPage::SetDocumentChangedCallback(DocumentChangedCallback tCallback)
{
    m_pImpl->m_tDocumentChanged = std::move(tCallback);
}

void EditorPage::SetActiveDocumentChangedCallback(ActiveDocumentChangedCallback tCallback)
{
    m_pImpl->m_tActiveDocumentChanged = std::move(tCallback);
}

void EditorPage::SetFileActivationCallback(FileActivationCallback tCallback)
{
    m_pImpl->m_tFileActivation = std::move(tCallback);
}

void EditorPage::SetServerChangedCallback(ServerChangedCallback tCallback)
{
    m_pImpl->m_tServerChanged = std::move(tCallback);
}

void EditorPage::SetPathChangedCallback(PathChangedCallback tCallback)
{
    m_pImpl->m_tPathChanged = std::move(tCallback);
}

void EditorPage::SetHistoryNavigationCallback(HistoryNavigationCallback tCallback)
{
    m_pImpl->m_tHistoryNavigation = std::move(tCallback);
}

void EditorPage::RequestSave()
{
    m_pImpl->RequestSave();
}

void EditorPage::ShowConflict(std::wstring sMessage)
{
    if (m_pImpl->m_tActiveId)
    {
        SetDocumentConflict(*m_pImpl->m_tActiveId, std::move(sMessage));
    }
}

void EditorPage::HideConflict()
{
    if (m_pImpl->m_tActiveId)
    {
        ClearDocumentConflict(*m_pImpl->m_tActiveId);
    }
}

HWND EditorPage::editor_hwnd() const noexcept
{
    return m_pImpl->m_hEditor;
}
HWND EditorPage::hwnd() const noexcept
{
    return m_pImpl->m_hHwnd;
}
bool EditorPage::scintilla_available() const noexcept
{
    return m_pImpl->m_bScintillaAvailable;
}

} // namespace SLink::ui
