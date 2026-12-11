#pragma once

#include "ui/retained_ui.hpp"
#include "ui/win32_ui_internal.hpp"

#include <functional>
#include <utility>
#include <windowsx.h>

namespace SLink::ui::detail
{

// 两个页面共用有界、非模态的查找条。只保存查询条件，不接触文件、SSH 或正文。
// 按钮仍使用现有自绘层，原生 EDIT 负责 Unicode、IME 和剪贴板输入。
class CFindBar final
{
public:
    enum class Action
    {
        Next,
        Previous,
        Replace,
        ReplaceAll,
        Changed,
        Closed
    };
    std::function<void(Action)> m_tAction;

    bool Create(HWND hParent, HINSTANCE instance, bool bAllowReplace)
    {
        m_bDestroying = false;
        m_bAllowReplace = bAllowReplace;
        WNDCLASSW tWc{};
        tWc.lpfnWndProc = WindowProc;
        tWc.hInstance = instance;
        tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tWc.lpszClassName = L"SLink.FindBar";
        if (!RegisterClassW(&tWc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
        m_hWindow = CreateWindowExW(0,
                                    tWc.lpszClassName,
                                    L"查找",
                                    WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                    0,
                                    0,
                                    0,
                                    0,
                                    hParent,
                                    nullptr,
                                    instance,
                                    this);
        if (!m_hWindow || !m_tSurface.Initialize(m_hWindow))
        {
            AbortCreate();
            return false;
        }
        for (int nId : {1, 2})
        {
            HWND hEdit = CreateWindowExW(0,
                                         L"EDIT",
                                         L"",
                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                         0,
                                         0,
                                         0,
                                         0,
                                         m_hWindow,
                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                                         instance,
                                         nullptr);
            if (!hEdit)
            {
                AbortCreate();
                return false;
            }
            (nId == 1 ? m_tQuery : m_tReplacement) = hEdit;
            SendMessageW(hEdit, EM_SETLIMITTEXT, 4096, 0);
            SendMessageW(hEdit, EM_SETCUEBANNER, 0, reinterpret_cast<LPARAM>(nId == 1 ? L"查找" : L"替换为"));
            SetWindowSubclass(hEdit, EditProc, 1, reinterpret_cast<DWORD_PTR>(this));
            ApplySelfDrawnTheme(hEdit);
        }
        ApplyTheme();
        return true;
    }

    void Show(bool bReplace, HWND hReturnFocus)
    {
        const bool bChanged = !m_tVisible || (m_bAllowReplace && bReplace && !m_bReplace);
        if (!m_tVisible || bReplace)
        {
            m_bReplace = m_bAllowReplace && bReplace;
        }
        m_tReturnFocus = hReturnFocus;
        m_tVisible = true;
        const bool bHadError = std::exchange(m_bError, false);
        if (bChanged && m_tAction)
        {
            m_tAction(Action::Changed); // 宿主据此重新放置查找条。
        }
        else if (bChanged)
        {
            ShowWindow(m_hWindow, SW_SHOWNOACTIVATE);
        }
        else if (bHadError)
        {
            Layout(false);
        }
        if (GetFocus() != m_tQuery)
        {
            SetFocus(m_tQuery);
        }
        SendMessageW(m_tQuery, EM_SETSEL, 0, -1);
    }
    void Hide(bool bRestoreFocus = true)
    {
        m_tVisible = false;
        ShowWindow(m_hWindow, SW_HIDE);
        if (bRestoreFocus && m_tReturnFocus && IsWindow(m_tReturnFocus))
        {
            SetFocus(m_tReturnFocus);
        }
        if (m_tAction)
        {
            m_tAction(Action::Closed);
        }
    }
    bool Visible() const noexcept
    {
        return m_tVisible;
    }
    bool MatchCase() const noexcept
    {
        return m_bCase;
    }
    bool Regex() const noexcept
    {
        return m_bRegex && m_bRegexEnabled;
    }
    void EnableRegex(bool bEnabled)
    {
        if (std::exchange(m_bRegexEnabled, bEnabled) != bEnabled)
        {
            Layout(false);
        }
    }
    HWND Hwnd() const noexcept
    {
        return m_hWindow;
    }
    std::wstring query() const
    {
        return Text(m_tQuery);
    }
    std::wstring Replacement() const
    {
        return Text(m_tReplacement);
    }
    void Status(std::wstring, bool bError = false)
    {
        if (std::exchange(m_bError, bError) != bError)
        {
            Layout(false);
        }
    }
    int Height() const
    {
        return ScaleForDpi(m_bReplace ? 72 : 40, WindowDpi(m_hWindow));
    }
    void Place(int nLeft, int nTop, int nWidth)
    {
        if (!m_hWindow || !m_tVisible)
        {
            return;
        }
        RECT tPrevious{};
        GetWindowRect(m_hWindow, &tPrevious);
        MapWindowPoints(HWND_DESKTOP, GetParent(m_hWindow), reinterpret_cast<POINT *>(&tPrevious), 2);
        const RECT tCurrent{nLeft, nTop, nLeft + nWidth, nTop + Height()};
        const bool bChanged = !EqualRect(&tPrevious, &tCurrent) || !IsWindowVisible(m_hWindow);
        if (!bChanged && m_tRegionSize.cx == nWidth && m_tRegionSize.cy == Height())
        {
            return;
        }
        m_bPlacing = true;
        SetWindowPos(m_hWindow,
                     HWND_TOP,
                     nLeft,
                     nTop,
                     std::max(0, nWidth),
                     Height(),
                     SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
        if (m_tRegionSize.cx != nWidth || m_tRegionSize.cy != Height())
        {
            const int nRadius = ScaleForDpi(14, WindowDpi(m_hWindow));
            HRGN hRegion = CreateRoundRectRgn(0, 0, nWidth + 1, Height() + 1, nRadius, nRadius);
            if (hRegion && !SetWindowRgn(m_hWindow, hRegion, FALSE))
            {
                DeleteObject(hRegion);
            }
            m_tRegionSize = {nWidth, Height()};
        }
        Layout();
        m_bPlacing = false;
        RedrawWindow(m_hWindow, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
        if (!EqualRect(&tPrevious, &tCurrent) && !IsRectEmpty(&tPrevious))
        {
            RedrawWindow(GetParent(m_hWindow), &tPrevious, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
        }
    }
    void ApplyTheme()
    {
        if (!m_hWindow)
        {
            return;
        }
        const auto tDpi = WindowDpi(m_hWindow);
        HFONT hNext = CreateFontW(-ScaleForDpi(14, tDpi),
                                  0,
                                  0,
                                  0,
                                  FW_NORMAL,
                                  FALSE,
                                  FALSE,
                                  FALSE,
                                  DEFAULT_CHARSET,
                                  0,
                                  0,
                                  CLEARTYPE_QUALITY,
                                  0,
                                  L"Segoe UI");
        for (HWND hEdit : {m_tQuery, m_tReplacement})
        {
            ApplySelfDrawnTheme(hEdit);
            SendMessageW(hEdit, WM_SETFONT, reinterpret_cast<WPARAM>(hNext), TRUE);
        }
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        m_hFont = hNext;
        m_tSurface.DpiChanged();
        Layout();
    }
    ~CFindBar()
    {
        m_bDestroying = true;
        if (m_hWindow && IsWindow(m_hWindow))
        {
            DestroyWindow(m_hWindow);
        }
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
    }

private:
    void AbortCreate()
    {
        if (m_hWindow)
        {
            DestroyWindow(m_hWindow);
        }
        m_hWindow = m_tQuery = m_tReplacement = nullptr;
    }
    HWND m_hWindow{}, m_tQuery{}, m_tReplacement{}, m_tReturnFocus{};
    HFONT m_hFont{};
    SIZE m_tRegionSize{};
    UiSurface m_tSurface;
    bool m_bAllowReplace{};
    bool m_bReplace{};
    bool m_tVisible{};
    bool m_bCase{};
    bool m_bRegex{};
    bool m_bRegexEnabled{true};
    bool m_bError{};
    bool m_bDestroying{};
    bool m_bPlacing{};

    static std::wstring Text(HWND hEdit)
    {
        std::wstring sText(static_cast<std::size_t>(GetWindowTextLengthW(hEdit)) + 1, L'\0');
        sText.resize(static_cast<std::size_t>(GetWindowTextW(hEdit, sText.data(), static_cast<int>(sText.size()))));
        return sText;
    }
    void Invoke(Action tValue)
    {
        if (m_tAction)
        {
            m_tAction(tValue);
        }
    }
    void PositionInput(HWND hControl, int nLeft, int nTop, int nWidth, int nHeight)
    {
        RECT tPrevious{};
        GetWindowRect(hControl, &tPrevious);
        MapWindowPoints(HWND_DESKTOP, m_hWindow, reinterpret_cast<POINT *>(&tPrevious), 2);
        const RECT tDesired{nLeft, nTop, nLeft + nWidth, nTop + nHeight};
        if (!EqualRect(&tPrevious, &tDesired))
        {
            MoveWindow(hControl, nLeft, nTop, nWidth, nHeight, FALSE);
            InvalidateRect(hControl, nullptr, FALSE);
        }
    }
    void Layout(bool bUpdateControls = true)
    {
        if (!m_tQuery || !m_hWindow || m_bDestroying)
        {
            return;
        }
        RECT tRc{};
        GetClientRect(m_hWindow, &tRc);
        const float fScale = WindowDpi(m_hWindow) / 96.0F;
        const float fWidth = tRc.right / fScale;
        // 窄分屏只收起上下箭头，大小写/正则状态仍可见，不隐藏已经启用的选项。
        const bool bCompact = fWidth < 200;
        const float fInputLeft = m_bAllowReplace ? 24.0F : 6.0F;
        const float fEnd = std::max(fInputLeft + 24, fWidth - 8 - (bCompact ? 24 : 72));
        const float fOptionWidth = m_bAllowReplace ? 48.0F : 24.0F;
        const float fTextEnd = std::max(fInputLeft + 10, fEnd - fOptionWidth - 2);
        const float fReplaceEnd = std::max(fInputLeft + 20, std::min(fEnd, fWidth - 56));
        if (bUpdateControls)
        {
            PositionInput(m_tQuery,
                          static_cast<int>((fInputLeft + 6) * fScale),
                          static_cast<int>(10 * fScale),
                          std::max(1, static_cast<int>((fTextEnd - fInputLeft - 8) * fScale)),
                          static_cast<int>(20 * fScale));
            // 搜索和替换输入框始终一起创建、预布局。展开只提交高度和可见性，
            // 不在旧客户区先绘一遍替换区，也不触发子控件同步擦背景。
            PositionInput(m_tReplacement,
                          static_cast<int>((fInputLeft + 6) * fScale),
                          static_cast<int>(42 * fScale),
                          std::max(1, static_cast<int>((fReplaceEnd - fInputLeft - 12) * fScale)),
                          static_cast<int>(20 * fScale));
            const bool bReplacementVisible = (GetWindowLongPtrW(m_tReplacement, GWL_STYLE) & WS_VISIBLE) != 0;
            if (bReplacementVisible != m_bReplace)
            {
                SetWindowPos(m_tReplacement,
                             nullptr,
                             0,
                             0,
                             0,
                             0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW |
                                 (m_bReplace ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
            }
        }
        m_tSurface.ClearElements();
        m_tSurface.Add({.role = UiRole::card,
                        .bounds = UiRect(fScale, fScale, (fWidth - 1) * fScale, (m_bReplace ? 71 : 39) * fScale)});
        m_tSurface.Add({.role = UiRole::input_field,
                        .bounds = UiRect(fInputLeft * fScale, 6 * fScale, fEnd * fScale, 34 * fScale),
                        .selected = GetFocus() == m_tQuery,
                        .error = m_bError});
        const auto tButton = [&](int nId,
                                 float fX,
                                 float fY,
                                 float fW,
                                 std::wstring sText,
                                 bool bSelected = false,
                                 UiIcon tIcon = UiIcon::none) -> UiElement &
        {
            return m_tSurface.Add({.id = nId,
                                   .role = UiRole::search_button,
                                   .bounds = UiRect(fX * fScale, fY * fScale, (fX + fW) * fScale, (fY + 26) * fScale),
                                   .text = std::move(sText),
                                   .icon = tIcon,
                                   .alignment = UiTextAlign::center,
                                   .selected = bSelected,
                                   .compact_text = true});
        };
        if (m_bAllowReplace)
        {
            tButton(17, 2, 6, 20, m_bReplace ? L"⌄" : L"›");
        }
        tButton(12, fEnd - fOptionWidth, 8, 24, L"Aa", m_bCase);
        if (m_bAllowReplace)
        {
            tButton(13, fEnd - 24, 8, 24, L".*", Regex()).enabled = m_bRegexEnabled;
        }
        float fX = fEnd + 2;
        if (!bCompact)
        {
            tButton(10, fX, 8, 24, L"↑");
            fX += 24;
            tButton(11, fX, 8, 24, L"↓");
            fX += 24;
        }
        tButton(14, fX, 8, 24, L"×");
        if (m_bReplace)
        {
            m_tSurface.Add({.role = UiRole::input_field,
                            .bounds = UiRect(fInputLeft * fScale, 38 * fScale, fReplaceEnd * fScale, 66 * fScale),
                            .selected = GetFocus() == m_tReplacement});
            tButton(15, fReplaceEnd + 2, 38, 24, L"", false, UiIcon::replace_one);
            tButton(16, fReplaceEnd + 26, 38, 24, L"", false, UiIcon::replace_all);
        }
        InvalidateRect(m_hWindow, nullptr, FALSE);
    }
    static LRESULT CALLBACK
    EditProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam, UINT_PTR, DWORD_PTR tData)
    {
        auto *pSelf = reinterpret_cast<CFindBar *>(tData);
        if (nMessage == WM_GETDLGCODE)
        {
            return DLGC_WANTALLKEYS;
        }
        if (nMessage == WM_SETFOCUS || nMessage == WM_KILLFOCUS)
        {
            const auto tResult = DefSubclassProc(hWindow, nMessage, nWparam, nLparam);
            pSelf->Layout(false);
            return tResult;
        }
        if (nMessage == WM_KEYDOWN)
        {
            if ((GetKeyState(VK_CONTROL) & 0x8000) && (nWparam == 'F' || nWparam == 'H'))
            {
                if (pSelf->m_bAllowReplace && nWparam == 'F')
                {
                    pSelf->Show(false, pSelf->m_tReturnFocus);
                }
                return 0;
            }
            if (nWparam == VK_ESCAPE)
            {
                pSelf->Hide();
                return 0;
            }
            if (nWparam == VK_RETURN || nWparam == VK_F3)
            {
                pSelf->Invoke((GetKeyState(VK_SHIFT) & 0x8000) ? Action::Previous : Action::Next);
                return 0;
            }
            if (nWparam == VK_TAB)
            {
                SetFocus(hWindow == pSelf->m_tQuery && pSelf->m_bReplace ? pSelf->m_tReplacement : pSelf->m_tQuery);
                return 0;
            }
        }
        if (nMessage == WM_CHAR && (nWparam == VK_RETURN || nWparam == VK_ESCAPE || nWparam == VK_TAB))
        {
            return 0;
        }
        if (nMessage == WM_CHAR && (GetKeyState(VK_CONTROL) & 0x8000) && (nWparam == 6 || nWparam == 8))
        {
            return 0;
        }
        if (nMessage == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hWindow, EditProc, 1);
        }
        return DefSubclassProc(hWindow, nMessage, nWparam, nLparam);
    }
    static LRESULT CALLBACK WindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        auto *pSelf = reinterpret_cast<CFindBar *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            pSelf = static_cast<CFindBar *>(reinterpret_cast<CREATESTRUCTW *>(nLparam)->lpCreateParams);
            pSelf->m_hWindow = hWindow;
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }
        switch (nMessage)
        {
        case WM_DESTROY:
            pSelf->m_bDestroying = true;
            return 0;
        case WM_NCDESTROY:
            pSelf->m_hWindow = nullptr;
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
            break;
        case WM_PAINT:
            pSelf->m_tSurface.Paint(UiColor(kPanelColor));
            return 0;
        case WM_PRINTCLIENT:
        {
            RECT tRc{};
            GetClientRect(hWindow, &tRc);
            pSelf->m_tSurface.PaintTo(reinterpret_cast<HDC>(nWparam), tRc, UiColor(kPanelColor));
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            pSelf->m_tSurface.Resize(LOWORD(nLparam), HIWORD(nLparam));
            if (!pSelf->m_bPlacing)
            {
                pSelf->Layout();
            }
            return 0;
        case WM_MOUSEMOVE:
            pSelf->m_tSurface.PointerMove({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            return 0;
        case WM_MOUSELEAVE:
            pSelf->m_tSurface.PointerLeave();
            return 0;
        case WM_LBUTTONDOWN:
            pSelf->m_tSurface.PointerDown({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            return 0;
        case WM_LBUTTONUP:
            if (auto tId = pSelf->m_tSurface.PointerUp({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                switch (*tId)
                {
                case 10:
                    pSelf->Invoke(Action::Previous);
                    break;
                case 11:
                    pSelf->Invoke(Action::Next);
                    break;
                case 12:
                    pSelf->m_bCase = !pSelf->m_bCase;
                    pSelf->m_bError = false;
                    pSelf->Layout(false);
                    break;
                case 13:
                    pSelf->m_bRegex = !pSelf->m_bRegex;
                    pSelf->m_bError = false;
                    pSelf->Layout(false);
                    break;
                case 14:
                    pSelf->Hide();
                    break;
                case 15:
                    pSelf->Invoke(Action::Replace);
                    break;
                case 16:
                    pSelf->Invoke(Action::ReplaceAll);
                    break;
                case 17:
                    pSelf->m_bReplace = !pSelf->m_bReplace;
                    if (pSelf->m_tAction)
                    {
                        pSelf->Invoke(Action::Changed);
                    }
                    else
                    {
                        pSelf->Layout();
                    }
                    SetFocus(pSelf->m_tQuery);
                    break;
                }
            }
            return 0;
        case WM_COMMAND:
            if (HIWORD(nWparam) == EN_CHANGE)
            {
                if (std::exchange(pSelf->m_bError, false))
                {
                    pSelf->Layout(false);
                }
            }
            return 0;
        case WM_CTLCOLOREDIT:
            SetTextColor(reinterpret_cast<HDC>(nWparam), kTextColor);
            SetBkColor(reinterpret_cast<HDC>(nWparam), kWindowColor);
            return reinterpret_cast<LRESULT>(WindowThemeBrush());
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
};
} // namespace SLink::ui::detail
