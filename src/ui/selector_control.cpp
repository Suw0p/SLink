#include "ui/selector_control.hpp"

#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>
#include <windowsx.h>

namespace SLink::ui::selector
{
namespace
{

inline constexpr wchar_t chKPopupClassName[] = L"SLink.SelectorPopup";
inline constexpr UINT nKSetTerminalOverlayStyleMessage = WM_APP + 0x227;

struct TState
{
    HWND m_hWindow{};
    HWND m_hPopup{};
    HFONT m_hFont{};
    std::vector<std::wstring> m_arItems;
    int m_nSelected{-1};
    int m_nHover{-1};
    int m_nItemHeight{28};
    int m_nPopupFirst{};
    int m_nPopupVisibleRows{};
    bool m_bCustomItemHeight{};
    bool m_bTerminalOverlay{};
};

TState *GetState(HWND hWindow)
{
    return reinterpret_cast<TState *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
}

void NotifySelection(HWND hWindow)
{
    const int nId = GetDlgCtrlID(hWindow);
    SendMessageW(GetParent(hWindow),
                 WM_COMMAND,
                 MAKEWPARAM(static_cast<WORD>(nId), CBN_SELCHANGE),
                 reinterpret_cast<LPARAM>(hWindow));
}

COLORREF BackgroundColor(const TState &tState) noexcept
{
    return tState.m_bTerminalOverlay ? theme::TerminalBackgroundColor() : detail::kPanelAltColor;
}

COLORREF TextColor(const TState &tState) noexcept
{
    return tState.m_bTerminalOverlay ? theme::TerminalForegroundColor() : detail::kTextColor;
}

void PaintFrame(HDC hDc, const RECT &tRect, bool bFocused, const TState &tState)
{
    HBRUSH hBackground = CreateSolidBrush(BackgroundColor(tState));
    FillRect(hDc, &tRect, hBackground);
    DeleteObject(hBackground);
    // 终端浮层依靠与画布相同的底色自然融合，不绘制矩形边框。
    if (tState.m_bTerminalOverlay)
    {
        return;
    }
    const COLORREF tBorderColor = bFocused ? detail::kAccentColor : detail::kBorderColor;
    HPEN hBorder = CreatePen(PS_SOLID, 1, tBorderColor);
    const HGDIOBJ hOldPen = SelectObject(hDc, hBorder);
    const HGDIOBJ hOldBrush = SelectObject(hDc, GetStockObject(NULL_BRUSH));
    Rectangle(hDc, tRect.left, tRect.top, tRect.right, tRect.bottom);
    SelectObject(hDc, hOldBrush);
    SelectObject(hDc, hOldPen);
    DeleteObject(hBorder);
}

LRESULT CALLBACK PopupProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    TState *pState = GetState(hWindow);
    if (nMessage == WM_NCCREATE)
    {
        const auto *pCreate = reinterpret_cast<const CREATESTRUCTW *>(nLparam);
        pState = static_cast<TState *>(pCreate->lpCreateParams);
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
    }
    if (!pState)
    {
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
    switch (nMessage)
    {
    case WM_THEMECHANGED:
        detail::ApplyPopupWindowTheme(hWindow);
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_PAINT:
    {
        PAINTSTRUCT tPaint{};
        HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tBounds{};
        GetClientRect(hWindow, &tBounds);
        PaintFrame(hDc, tBounds, false, *pState);
        const HGDIOBJ hOldFont = pState->m_hFont ? SelectObject(hDc, pState->m_hFont) : nullptr;
        SetBkMode(hDc, TRANSPARENT);
        SetTextColor(hDc, TextColor(*pState));
        const int nLast =
            (std::min)(static_cast<int>(pState->m_arItems.size()), pState->m_nPopupFirst + pState->m_nPopupVisibleRows);
        for (int nIndex = pState->m_nPopupFirst; nIndex < nLast; ++nIndex)
        {
            RECT tRow{1,
                      1 + static_cast<LONG>(nIndex - pState->m_nPopupFirst) * pState->m_nItemHeight,
                      tBounds.right - 1,
                      1 + static_cast<LONG>(nIndex - pState->m_nPopupFirst + 1) * pState->m_nItemHeight};
            if (nIndex == pState->m_nSelected || nIndex == pState->m_nHover)
            {
                const bool bSelected = nIndex == pState->m_nSelected;
                const COLORREF tRowColor = bSelected ? theme::kSelectedRowColor : theme::kPanelHoverColor;
                HBRUSH hBrush = CreateSolidBrush(tRowColor);
                FillRect(hDc, &tRow, hBrush);
                DeleteObject(hBrush);
            }
            tRow.left += 10;
            DrawTextW(hDc,
                      pState->m_arItems[nIndex].c_str(),
                      -1,
                      &tRow,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        if (hOldFont)
        {
            SelectObject(hDc, hOldFont);
        }
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        RECT tBounds{};
        GetClientRect(hWindow, &tBounds);
        const POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        const int nIndex = pState->m_nPopupFirst + (tPoint.y - 1) / std::max(1, pState->m_nItemHeight);
        const int nNext = PtInRect(&tBounds, tPoint) && nIndex >= pState->m_nPopupFirst &&
                                  nIndex < static_cast<int>(pState->m_arItems.size())
                              ? nIndex
                              : -1;
        if (nNext != pState->m_nHover)
        {
            pState->m_nHover = nNext;
            InvalidateRect(hWindow, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP:
    {
        // 父窗口可以在同步 CBN_SELCHANGE 中销毁选择器。先完成弹层清理，再把通知
        // 作为最后一步发送；之后绝不能再解引用 state 或操作已销毁的弹层。
        const HWND hControl = pState->m_hWindow;
        bool bChanged{};
        const POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        RECT tBounds{};
        GetClientRect(hWindow, &tBounds);
        if (PtInRect(&tBounds, tPoint))
        {
            const int nIndex = pState->m_nPopupFirst + (tPoint.y - 1) / std::max(1, pState->m_nItemHeight);
            if (nIndex >= 0 && nIndex < static_cast<int>(pState->m_arItems.size()) && nIndex != pState->m_nSelected)
            {
                pState->m_nSelected = nIndex;
                bChanged = true;
            }
        }
        if (GetCapture() == hWindow)
        {
            ReleaseCapture();
        }
        if (IsWindow(hWindow))
        {
            DestroyWindow(hWindow);
        }
        if (bChanged && GetState(hControl) == pState)
        {
            InvalidateRect(hControl, nullptr, FALSE);
            NotifySelection(hControl);
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
    {
        const int nDelta = GET_WHEEL_DELTA_WPARAM(nWparam);
        const int nRows = (std::max)(1, std::abs(nDelta) / WHEEL_DELTA) * 3;
        const int nMaximum = (std::max)(0, static_cast<int>(pState->m_arItems.size()) - pState->m_nPopupVisibleRows);
        pState->m_nPopupFirst = std::clamp(pState->m_nPopupFirst + (nDelta > 0 ? -nRows : nRows), 0, nMaximum);
        pState->m_nHover = -1;
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (IsWindow(hWindow))
        {
            DestroyWindow(hWindow);
        }
        return 0;
    case WM_NCDESTROY:
        if (pState->m_hPopup == hWindow)
        {
            pState->m_hPopup = nullptr;
        }
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
        return 0;
    default:
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
}

void ShowPopup(TState &tState)
{
    if (tState.m_arItems.empty() || tState.m_hPopup)
    {
        return;
    }
    RECT tControl{};
    GetWindowRect(tState.m_hWindow, &tControl);
    if (!tState.m_bCustomItemHeight)
    {
        tState.m_nItemHeight = detail::ScaleForDpi(28, detail::WindowDpi(tState.m_hWindow));
    }
    HMONITOR hMonitor = MonitorFromRect(&tControl, MONITOR_DEFAULTTONEAREST);
    MONITORINFO tInfo{sizeof(tInfo)};
    GetMonitorInfoW(hMonitor, &tInfo);
    const int nBelow = (std::max)(0, static_cast<int>(tInfo.rcWork.bottom - tControl.bottom));
    const int nAbove = (std::max)(0, static_cast<int>(tControl.top - tInfo.rcWork.top));
    const int nUsable = (std::max)(nBelow, nAbove);
    const int nRowsThatFit = (std::max)(1, (nUsable - 2) / tState.m_nItemHeight);
    tState.m_nPopupVisibleRows = (std::min)({8, static_cast<int>(tState.m_arItems.size()), nRowsThatFit});
    const int nHeight = tState.m_nItemHeight * tState.m_nPopupVisibleRows + 2;
    const bool bOpenBelow = nBelow >= nHeight || nBelow >= nAbove;
    const int nTop =
        std::clamp(bOpenBelow ? static_cast<int>(tControl.bottom) : static_cast<int>(tControl.top) - nHeight,
                   static_cast<int>(tInfo.rcWork.top),
                   (std::max)(static_cast<int>(tInfo.rcWork.top), static_cast<int>(tInfo.rcWork.bottom) - nHeight));
    tState.m_nPopupFirst = std::clamp(tState.m_nSelected - tState.m_nPopupVisibleRows / 2,
                                      0,
                                      static_cast<int>(tState.m_arItems.size()) - tState.m_nPopupVisibleRows);
    tState.m_hPopup = CreateWindowExW(WS_EX_TOOLWINDOW,
                                      chKPopupClassName,
                                      L"",
                                      WS_POPUP,
                                      tControl.left,
                                      nTop,
                                      tControl.right - tControl.left,
                                      nHeight,
                                      GetAncestor(tState.m_hWindow, GA_ROOT),
                                      nullptr,
                                      reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(tState.m_hWindow, GWLP_HINSTANCE)),
                                      &tState);
    if (!tState.m_hPopup)
    {
        return;
    }
    detail::ApplyPopupWindowTheme(tState.m_hPopup);
    ShowWindow(tState.m_hPopup, SW_SHOWNOACTIVATE);
    UpdateWindow(tState.m_hPopup);
    SetCapture(tState.m_hPopup);
}

LRESULT CALLBACK SelectorProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    TState *pState = GetState(hWindow);
    if (nMessage == WM_NCCREATE)
    {
        pState = new TState{};
        pState->m_hWindow = hWindow;
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
    }
    if (!pState)
    {
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
    switch (nMessage)
    {
    case CB_ADDSTRING:
        pState->m_arItems.emplace_back(reinterpret_cast<const wchar_t *>(nLparam));
        InvalidateRect(hWindow, nullptr, FALSE);
        return static_cast<LRESULT>(pState->m_arItems.size() - 1);
    case CB_RESETCONTENT:
        pState->m_arItems.clear();
        pState->m_nSelected = -1;
        InvalidateRect(hWindow, nullptr, FALSE);
        return CB_OKAY;
    case CB_GETCOUNT:
        return static_cast<LRESULT>(pState->m_arItems.size());
    case CB_GETCURSEL:
        return pState->m_nSelected < 0 ? CB_ERR : pState->m_nSelected;
    case CB_SETCURSEL:
        if (static_cast<std::size_t>(nWparam) >= pState->m_arItems.size())
        {
            pState->m_nSelected = -1;
            return CB_ERR;
        }
        pState->m_nSelected = static_cast<int>(nWparam);
        InvalidateRect(hWindow, nullptr, FALSE);
        return pState->m_nSelected;
    case CB_GETLBTEXTLEN:
        return static_cast<std::size_t>(nWparam) < pState->m_arItems.size()
                   ? static_cast<LRESULT>(pState->m_arItems[nWparam].size())
                   : CB_ERR;
    case CB_GETLBTEXT:
        if (static_cast<std::size_t>(nWparam) >= pState->m_arItems.size())
        {
            return CB_ERR;
        }
        std::copy(
            pState->m_arItems[nWparam].begin(), pState->m_arItems[nWparam].end(), reinterpret_cast<wchar_t *>(nLparam));
        reinterpret_cast<wchar_t *>(nLparam)[pState->m_arItems[nWparam].size()] = L'\0';
        return static_cast<LRESULT>(pState->m_arItems[nWparam].size());
    case CB_SETITEMHEIGHT:
        pState->m_nItemHeight = static_cast<int>(nLparam);
        pState->m_bCustomItemHeight = true;
        return CB_OKAY;
    case nKSetTerminalOverlayStyleMessage:
        pState->m_bTerminalOverlay = nWparam != 0;
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_SETFONT:
        pState->m_hFont = reinterpret_cast<HFONT>(nWparam);
        if (nLparam)
        {
            InvalidateRect(hWindow, nullptr, FALSE);
        }
        return 0;
    case WM_GETFONT:
        return reinterpret_cast<LRESULT>(pState->m_hFont);
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    case WM_LBUTTONDOWN:
        SetFocus(hWindow);
        // 不要在按下阶段创建并捕获弹层。否则用于打开选择器的同一次
        // WM_LBUTTONUP 会直接送到弹层并把它关闭，用户只能靠一直按住鼠标查看内容。
        // 在完整单击结束后再展开，认证方式和冲突策略选择器可正常单击使用。
        SetCapture(hWindow);
        return 0;
    case WM_LBUTTONUP:
    {
        RECT tBounds{};
        GetClientRect(hWindow, &tBounds);
        const POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        const bool bOpen = GetCapture() == hWindow && PtInRect(&tBounds, tPoint);
        if (GetCapture() == hWindow)
        {
            ReleaseCapture();
        }
        if (bOpen)
        {
            ShowPopup(*pState);
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (nWparam == VK_F4 || nWparam == VK_SPACE || nWparam == VK_RETURN)
        {
            ShowPopup(*pState);
            return 0;
        }
        if ((nWparam == VK_UP || nWparam == VK_DOWN) && !pState->m_arItems.empty())
        {
            const int nDelta = nWparam == VK_UP ? -1 : 1;
            const int nNext =
                std::clamp(pState->m_nSelected + nDelta, 0, static_cast<int>(pState->m_arItems.size()) - 1);
            if (nNext != pState->m_nSelected)
            {
                pState->m_nSelected = nNext;
                if (pState->m_hPopup)
                {
                    if (nNext < pState->m_nPopupFirst)
                    {
                        pState->m_nPopupFirst = nNext;
                    }
                    else if (nNext >= pState->m_nPopupFirst + pState->m_nPopupVisibleRows)
                    {
                        pState->m_nPopupFirst = nNext - pState->m_nPopupVisibleRows + 1;
                    }
                    InvalidateRect(pState->m_hPopup, nullptr, FALSE);
                }
                InvalidateRect(hWindow, nullptr, FALSE);
                NotifySelection(hWindow); // 通知可能销毁本控件，此后不再访问 state。
            }
            return 0;
        }
        break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_ENABLE:
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_THEMECHANGED:
        // 选择器与终端画布是兄弟窗口，不能依赖画布重绘；弹层也不是子窗口，
        // 必须单独转发主题变化，同时保留当前选择、焦点与鼠标捕获。
        if (pState->m_hPopup)
        {
            SendMessageW(pState->m_hPopup, WM_THEMECHANGED, 0, 0);
        }
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_PAINT:
    {
        PAINTSTRUCT tPaint{};
        HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tBounds{};
        GetClientRect(hWindow, &tBounds);
        PaintFrame(hDc, tBounds, GetFocus() == hWindow, *pState);
        const HGDIOBJ hOldFont = pState->m_hFont ? SelectObject(hDc, pState->m_hFont) : nullptr;
        SetBkMode(hDc, TRANSPARENT);
        SetTextColor(hDc, IsWindowEnabled(hWindow) ? TextColor(*pState) : detail::kMutedTextColor);
        RECT tText = tBounds;
        tText.left += 11;
        tText.right -= 32;
        if (pState->m_nSelected >= 0 && pState->m_nSelected < static_cast<int>(pState->m_arItems.size()))
        {
            DrawTextW(hDc,
                      pState->m_arItems[pState->m_nSelected].c_str(),
                      -1,
                      &tText,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        else
        {
            wchar_t chPlaceholder[64]{};
            if (GetWindowTextW(hWindow, chPlaceholder, 64) > 0)
            {
                DrawTextW(hDc,
                          chPlaceholder,
                          -1,
                          &tText,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
        }
        const int nCenterX = tBounds.right - 17;
        const int nCenterY = (tBounds.top + tBounds.bottom) / 2;
        HPEN hPen = CreatePen(PS_SOLID, 1, detail::kMutedTextColor);
        const HGDIOBJ hOldPen = SelectObject(hDc, hPen);
        MoveToEx(hDc, nCenterX - 4, nCenterY - 2, nullptr);
        LineTo(hDc, nCenterX, nCenterY + 2);
        LineTo(hDc, nCenterX + 4, nCenterY - 2);
        SelectObject(hDc, hOldPen);
        DeleteObject(hPen);
        if (hOldFont)
        {
            SelectObject(hDc, hOldFont);
        }
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    case WM_NCDESTROY:
        if (pState->m_hPopup)
        {
            DestroyWindow(pState->m_hPopup);
        }
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
        delete pState;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

} // namespace

bool RegisterClass(HINSTANCE instance)
{
    WNDCLASSEXW tSelector{sizeof(tSelector)};
    tSelector.lpfnWndProc = SelectorProc;
    tSelector.hInstance = instance;
    tSelector.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tSelector.lpszClassName = kClassName;
    if (!RegisterClassExW(&tSelector) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        return false;
    }
    WNDCLASSEXW tPopup{sizeof(tPopup)};
    tPopup.lpfnWndProc = PopupProc;
    tPopup.hInstance = instance;
    tPopup.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tPopup.lpszClassName = chKPopupClassName;
    return RegisterClassExW(&tPopup) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

void SetTerminalOverlayStyle(const HWND hWindow, const bool bEnabled)
{
    if (hWindow)
    {
        SendMessageW(hWindow, nKSetTerminalOverlayStyleMessage, bEnabled ? 1 : 0, 0);
    }
}

} // namespace SLink::ui::selector
