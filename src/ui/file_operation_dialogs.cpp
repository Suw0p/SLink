// 权限与重命名模态对话框的自绘布局、输入校验及 owner 窗口激活行为实现。
#include "ui/file_operation_dialogs.hpp"

#include "storage/crash_reporter.h"
#include "ui/retained_ui.hpp"
#include "ui/win32_ui_internal.hpp"

#include <array>
#include <cwchar>
#include <functional>
#include <span>
#include <string_view>
#include <utility>
#include <windowsx.h>

namespace SLink::ui
{
namespace
{

constexpr int nKPermissionEditId = 5101;
constexpr int nKPermissionCheckBase = 5110;
constexpr int nKRecursiveId = 5120;

constexpr std::array<std::uint32_t, 9> arKPermissionBits{
    0400U,
    0200U,
    0100U,
    0040U,
    0020U,
    0010U,
    0004U,
    0002U,
    0001U,
};

bool IsPermissionCheckbox(const int nId)
{
    return nId >= nKPermissionCheckBase && nId < nKPermissionCheckBase + static_cast<int>(arKPermissionBits.size());
}

HFONT ChildFont(const UINT nDpi)
{
    return detail::CreateUiFont(nDpi, 10);
}

void SetFont(const HWND hControl, const HFONT hFont)
{
    if (hControl && hFont)
    {
        SendMessageW(hControl, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    }
}

// 程序内通知与文件关闭确认共用一个模态宿主，统一圆角、焦点及退出消息处理。
class CFilePromptDialog final
{
public:
    CFilePromptDialog(HWND hOwner, std::wstring sLabel)
        : m_hOwner(detail::RootWindowForModalOwner(hOwner)), text_(std::move(sLabel))
    {
        text_ += L"\r\n\r\n保存会写回原文件；放弃会删除本地草稿。"
                 L"\r\n保留草稿仅在本机保存，下次打开时恢复。";
    }
    CFilePromptDialog(HWND hOwner, const wchar_t *pMessage, const wchar_t *pTitle, UINT nFlags)
        : m_hOwner(detail::RootWindowForModalOwner(hOwner)), text_(pMessage ? pMessage : L""),
          m_sTitle(pTitle ? pTitle : L"SLink"), m_nMessageFlags(nFlags), m_bUnsaved(false)
    {
    }
    ~CFilePromptDialog()
    {
        if (window_)
        {
            DestroyWindow(window_);
        }
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        if (m_tSmallFont)
        {
            DeleteObject(m_tSmallFont);
        }
    }
    int Run()
    {
        WNDCLASSW tWc{};
        tWc.lpfnWndProc = Proc;
        tWc.hInstance = GetModuleHandleW(nullptr);
        tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tWc.lpszClassName = m_bUnsaved ? L"SLink.UnsavedFileDialog" : L"SLink.MessageDialog";
        if (!RegisterClassW(&tWc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return 0;
        }
        const auto tDpi = m_hOwner ? detail::WindowDpi(m_hOwner) : 96U;
        RECT tBounds{};
        GetWindowRect(m_hOwner, &tBounds);
        MONITORINFO tMonitor{sizeof(tMonitor)};
        GetMonitorInfoW(MonitorFromWindow(m_hOwner, MONITOR_DEFAULTTONEAREST), &tMonitor);
        if (!m_hOwner || !IsWindow(m_hOwner))
        {
            tBounds = tMonitor.rcWork;
        }
        const int nWidth =
            std::min(detail::ScaleForDpi(560, tDpi), static_cast<int>(tMonitor.rcWork.right - tMonitor.rcWork.left));
        // 初始尺寸只用于在目标屏幕创建隐藏窗口。最终尺寸必须按窗口实际 DPI 测量，
        // 无 owner 的启动错误框也不能把 96 DPI 的尺寸与高 DPI 字体混用。
        const int nHeight =
            std::min(detail::ScaleForDpi(220, tDpi),
                     static_cast<int>(tMonitor.rcWork.bottom - tMonitor.rcWork.top) - detail::ScaleForDpi(20, tDpi));
        const int nX = std::clamp(static_cast<int>((tBounds.left + tBounds.right - nWidth) / 2),
                                  static_cast<int>(tMonitor.rcWork.left),
                                  static_cast<int>(tMonitor.rcWork.right) - nWidth);
        const int nY = std::clamp(static_cast<int>((tBounds.top + tBounds.bottom - nHeight) / 2),
                                  static_cast<int>(tMonitor.rcWork.top),
                                  static_cast<int>(tMonitor.rcWork.bottom) - nHeight);
        window_ = CreateWindowExW(0,
                                  tWc.lpszClassName,
                                  m_sTitle.c_str(),
                                  WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                  nX,
                                  nY,
                                  nWidth,
                                  nHeight,
                                  m_hOwner,
                                  nullptr,
                                  tWc.hInstance,
                                  this);
        if (!window_)
        {
            return 0;
        }
        if (!FitToWorkArea(detail::WindowDpi(window_), true))
        {
            return 0;
        }
        detail::ApplyPopupWindowTheme(window_);
        const HWND hPreviousFocus = GetFocus();
        const bool bEnabled = m_hOwner && IsWindowEnabled(m_hOwner);
        m_bOwnerWasEnabled = bEnabled;
        if (bEnabled)
        {
            EnableWindow(m_hOwner, FALSE);
        }
        ShowWindow(window_, SW_SHOW);
        SetFocus(GetDlgItem(window_, DefaultId()));
        UpdateWindow(window_);
        MSG tMessage{};
        while (window_)
        {
            const int nRead = GetMessageW(&tMessage, nullptr, 0, 0);
            if (nRead <= 0)
            {
                if (nRead == 0)
                {
                    PostQuitMessage(static_cast<int>(tMessage.wParam));
                }
                break;
            }
            if (tMessage.message == WM_KEYDOWN && (tMessage.hwnd == window_ || IsChild(window_, tMessage.hwnd)))
            {
                if (tMessage.wParam == VK_ESCAPE || tMessage.wParam == VK_RETURN)
                {
                    // 按键属于它投递到的控件；焦点可能在排队期间变化，不能据此把
                    // 原本给某个按钮的回车改派给另一个按钮。正文/宿主上的回车用默认值。
                    int nId = DefaultId();
                    if (tMessage.wParam == VK_ESCAPE)
                    {
                        nId = CancelId();
                    }
                    else
                    {
                        for (int nButton : ButtonIds())
                        {
                            if (tMessage.hwnd == GetDlgItem(window_, nButton))
                            {
                                nId = nButton;
                                break;
                            }
                        }
                    }
                    Choose(nId);
                    continue;
                }
            }
            if (!IsDialogMessageW(window_, &tMessage))
            {
                TranslateMessage(&tMessage);
                DispatchMessageW(&tMessage);
            }
        }
        // 异常退出消息循环也销毁窗口，不能留下指向栈上对话框对象的回调。
        if (bEnabled && IsWindow(m_hOwner))
        {
            EnableWindow(m_hOwner, TRUE);
        }
        if (window_)
        {
            DestroyWindow(window_);
        }
        if (bEnabled && IsWindow(m_hOwner))
        {
            detail::ActivateModalOwner(m_hOwner);
            if (IsWindow(hPreviousFocus))
            {
                SetFocus(hPreviousFocus);
            }
        }
        return m_nChoice ? m_nChoice : CancelId();
    }

private:
    HWND m_hOwner{}, window_{};
    HFONT m_hFont{}, m_tSmallFont{};
    detail::UiSurface m_tSurface;
    std::wstring text_;
    std::wstring m_sTitle{L"未保存的更改"};
    UINT m_nMessageFlags{};
    bool m_bUnsaved{true};
    UINT layout_dpi_{};
    bool m_bPlacing{};
    int m_nChoice{};
    bool m_bOwnerWasEnabled{};
    bool YesNo() const
    {
        return !m_bUnsaved && (m_nMessageFlags & MB_TYPEMASK) == MB_YESNO;
    }
    int CancelId() const
    {
        return m_bUnsaved ? IDCANCEL : YesNo() ? IDNO : IDOK;
    }
    int DefaultId() const
    {
        return m_bUnsaved ? IDCANCEL
               : YesNo()  ? ((m_nMessageFlags & MB_DEFMASK) == MB_DEFBUTTON2 ? IDNO : IDYES)
                          : IDOK;
    }
    static constexpr std::array<const wchar_t *, 3> arTitles{L"保存并关闭", L"放弃修改", L"保留本地草稿"};
    std::span<const int> ButtonIds() const
    {
        static constexpr std::array arCloseIds{100, 101, 102, IDCANCEL};
        static constexpr std::array arConfirmationIds{IDYES, IDNO};
        static constexpr std::array arNotificationIds{IDOK};
        return m_bUnsaved ? std::span<const int>(arCloseIds)
               : YesNo()  ? std::span<const int>(arConfirmationIds)
                          : std::span<const int>(arNotificationIds);
    }
    int ButtonColumns(int nWidth, UINT nDpi) const
    {
        const int nAvailable = std::max(1, nWidth - detail::ScaleForDpi(48, nDpi));
        if (!m_bUnsaved)
        {
            return nAvailable >= detail::ScaleForDpi(184, nDpi) ? (YesNo() ? 2 : 1) : 1;
        }
        return nAvailable >= detail::ScaleForDpi(416, nDpi) ? 4 : nAvailable >= detail::ScaleForDpi(204, nDpi) ? 2 : 1;
    }
    bool EnsureFonts(UINT dpi)
    {
        if (layout_dpi_ == dpi && m_hFont && m_tSmallFont)
        {
            return true;
        }
        const auto font = detail::CreateUiFont(dpi, 10), caption_font = detail::CreateUiFont(dpi, 9);
        if (!font || !caption_font)
        {
            if (font)
            {
                DeleteObject(font);
            }
            if (caption_font)
            {
                DeleteObject(caption_font);
            }
            return false;
        }
        SendMessageW(GetDlgItem(window_, 10), WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        for (int nId : ButtonIds())
        {
            SendMessageW(GetDlgItem(window_, nId), WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        }
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        if (m_tSmallFont)
        {
            DeleteObject(m_tSmallFont);
        }
        m_hFont = font;
        m_tSmallFont = caption_font;
        layout_dpi_ = dpi;
        return true;
    }
    bool FitToWorkArea(UINT nDpi, bool bCenter)
    {
        if (m_bPlacing || !window_)
        {
            return true;
        }
        if (!EnsureFonts(std::max(96U, nDpi)))
        {
            return false;
        }
        MONITORINFO tMonitor{sizeof(tMonitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST), &tMonitor))
        {
            return false;
        }
        const auto tS = [this](int nN)
        {
            return detail::ScaleForDpi(nN, layout_dpi_);
        };
        const int width = std::min(tS(560), static_cast<int>(tMonitor.rcWork.right - tMonitor.rcWork.left));
        const auto tDc = GetDC(window_);
        if (!tDc)
        {
            return false;
        }
        const auto tPrevious = SelectObject(tDc, m_hFont);
        RECT tText{0, 0, std::max(1, width - tS(48) - 4), 0};
        DrawTextW(tDc,
                  text_.c_str(),
                  static_cast<int>(text_.size()),
                  &tText,
                  DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EXPANDTABS | DT_EDITCONTROL);
        SelectObject(tDc, tPrevious);
        ReleaseDC(window_, tDc);
        const int count = static_cast<int>(ButtonIds().size()), columns = ButtonColumns(width, layout_dpi_);
        const int nRows = (count + columns - 1) / columns;
        const int nFooter = tS(48 + nRows * 36 + (nRows - 1) * 8);
        const int nPreferred =
            tS(56) + std::max(m_bUnsaved ? tS(72) : tS(54), static_cast<int>(tText.bottom) + tS(4)) + nFooter;
        const int nHeight =
            std::min<int>(nPreferred, std::max(1L, tMonitor.rcWork.bottom - tMonitor.rcWork.top - tS(20)));
        RECT tOrigin{};
        GetWindowRect(window_, &tOrigin);
        if (bCenter)
        {
            if (!m_hOwner || !GetWindowRect(m_hOwner, &tOrigin))
            {
                tOrigin = tMonitor.rcWork;
            }
            tOrigin.left += (tOrigin.right - tOrigin.left - width) / 2;
            tOrigin.top += (tOrigin.bottom - tOrigin.top - nHeight) / 2;
        }
        const int nX = std::clamp(static_cast<int>(tOrigin.left),
                                  static_cast<int>(tMonitor.rcWork.left),
                                  static_cast<int>(tMonitor.rcWork.right) - width);
        const int nY = std::clamp(static_cast<int>(tOrigin.top),
                                  static_cast<int>(tMonitor.rcWork.top),
                                  static_cast<int>(tMonitor.rcWork.bottom) - nHeight);
        m_bPlacing = true;
        SetWindowPos(window_, nullptr, nX, nY, width, nHeight, SWP_NOACTIVATE | SWP_NOZORDER);
        m_bPlacing = false;
        Layout();
        return true;
    }
    void Choose(int nId)
    {
        m_nChoice = nId == IDCANCEL ? CancelId() : nId;
        // 先恢复 owner 再销毁弹窗，避免 Windows 激活其他程序。
        if (m_bOwnerWasEnabled && IsWindow(m_hOwner))
        {
            EnableWindow(m_hOwner, TRUE);
            detail::RaiseOwnedWindowGroup(window_);
        }
        DestroyWindow(window_);
    }
    void Layout()
    {
        if (!layout_dpi_)
        {
            return; // WM_CREATE 后、首次显示前统一测量，避免使用临时尺寸。
        }
        const auto dpi = layout_dpi_;
        const auto s = [dpi](int nN)
        {
            return detail::ScaleForDpi(nN, dpi);
        };
        RECT rc{};
        GetClientRect(window_, &rc);
        const int pad = s(24), width = rc.right;
        m_tSurface.ClearElements();
        const auto tRect = [&](int nL, int nT, int nR, int nB)
        {
            return detail::UiRect(
                static_cast<float>(nL), static_cast<float>(nT), static_cast<float>(nR), static_cast<float>(nB));
        };
        m_tSurface.Add({.role = detail::UiRole::card, .bounds = tRect(0, 0, width, rc.bottom)});
        m_tSurface.Add({.role = detail::UiRole::section_heading,
                        .bounds = tRect(pad, s(10), width - s(48), s(40)),
                        .text = m_sTitle});
        m_tSurface.Add({.id = IDCANCEL,
                        .role = detail::UiRole::tab_close,
                        .bounds = tRect(width - s(42), s(8), width - s(10), s(40)),
                        .icon = detail::UiIcon::close});
        const auto tBody = GetDlgItem(window_, 10);
        SendMessageW(tBody, WM_SETFONT, reinterpret_cast<WPARAM>(m_hFont), FALSE);
        const auto ids = ButtonIds();
        const int columns = ButtonColumns(width, dpi), rows = (static_cast<int>(ids.size()) + columns - 1) / columns;
        const int nButtonsTop = rc.bottom - s(24 + rows * 36 + (rows - 1) * 8);
        const int nBodyY = s(56);
        const int nBodyHeight = std::max(1, nButtonsTop - s(24) - nBodyY);
        MoveWindow(tBody, pad, nBodyY, width - pad * 2, nBodyHeight, TRUE);
        const auto tScrollbar = GetDlgItem(window_, 11);
        const auto tMetrics = BodyMetrics();
        const bool bNeedsScroll = tMetrics.m_nMaximum > 0;
        if (bNeedsScroll)
        {
            MoveWindow(tBody, pad, nBodyY, width - pad * 2 - s(10), nBodyHeight, TRUE);
        }
        MoveWindow(tScrollbar, width - pad - s(7), nBodyY, s(7), nBodyHeight, FALSE);
        ShowWindow(tScrollbar, bNeedsScroll ? SW_SHOWNOACTIVATE : SW_HIDE);
        const std::array arWidths{s(104), s(92), s(124), s(72)};
        const auto tButtonWidth = [&](int nIndex)
        {
            const int nAvailable = std::max(1, width - pad * 2);
            return columns == 1 && ids.size() > 1 ? nAvailable
                                                  : std::min(nAvailable, m_bUnsaved ? arWidths[nIndex] : s(88));
        };
        for (int row = 0; row < rows; ++row)
        {
            const int first = row * columns, last = std::min(first + columns, static_cast<int>(ids.size()));
            int nLeft = width - pad - s(8) * (last - first - 1);
            for (int nIndex = first; nIndex < last; ++nIndex)
            {
                nLeft -= tButtonWidth(nIndex);
            }
            for (int nIndex = first; nIndex < last; ++nIndex)
            {
                const int nSize = tButtonWidth(nIndex);
                MoveWindow(GetDlgItem(window_, ids[nIndex]), nLeft, nButtonsTop + row * s(44), nSize, s(36), TRUE);
                nLeft += nSize + s(8);
            }
        }
        InvalidateRect(window_, nullptr, FALSE);
    }
    struct TBodyScroll
    {
        int m_nMaximum{};
        int m_tPosition{};
        int m_tLength{1};
        int m_nThumbSize{1};
        int m_nThumbStart{};
    };
    int m_nBodyDragOffset{};
    TBodyScroll BodyMetrics() const
    {
        TBodyScroll tM;
        const auto body = GetDlgItem(window_, 10), bar = GetDlgItem(window_, 11);
        RECT rc{}, track{};
        GetClientRect(body, &rc);
        GetClientRect(bar, &track);
        const auto tDc = GetDC(body);
        const auto tPrevious = SelectObject(tDc, m_hFont);
        TEXTMETRICW tMetrics{};
        GetTextMetricsW(tDc, &tMetrics);
        SelectObject(tDc, tPrevious);
        ReleaseDC(body, tDc);
        const int nPage = std::max(1L, rc.bottom / std::max(1L, tMetrics.tmHeight));
        const int nTotal = std::max(nPage, static_cast<int>(SendMessageW(body, EM_GETLINECOUNT, 0, 0)));
        tM.m_nMaximum = nTotal - nPage;
        tM.m_tPosition =
            std::clamp(static_cast<int>(SendMessageW(body, EM_GETFIRSTVISIBLELINE, 0, 0)), 0, tM.m_nMaximum);
        tM.m_tLength = std::max(1L, track.bottom);
        tM.m_nThumbSize = std::clamp(MulDiv(tM.m_tLength, nPage, nTotal),
                                     std::min(tM.m_tLength, detail::ScaleForDpi(18, detail::WindowDpi(window_))),
                                     tM.m_tLength);
        tM.m_nThumbStart =
            tM.m_nMaximum > 0 ? MulDiv(tM.m_tLength - tM.m_nThumbSize, tM.m_tPosition, tM.m_nMaximum) : 0;
        return tM;
    }
    static LRESULT CALLBACK
    BodyScrollProc(HWND hBar, UINT nMessage, WPARAM nWp, LPARAM nLp, UINT_PTR tId, DWORD_PTR tValue)
    {
        auto *pSelf = reinterpret_cast<CFilePromptDialog *>(tValue);
        if (nMessage == WM_PAINT || nMessage == WM_PRINTCLIENT)
        {
            PAINTSTRUCT tPaint{};
            const auto dc = nMessage == WM_PAINT ? BeginPaint(hBar, &tPaint) : reinterpret_cast<HDC>(nWp);
            RECT tRc{};
            GetClientRect(hBar, &tRc);
            FillRect(dc, &tRc, detail::PanelThemeBrush());
            const auto tM = pSelf->BodyMetrics();
            const auto fill = CreateSolidBrush(theme::IsDark() ? RGB(80, 83, 89) : RGB(164, 169, 178));
            const auto old_brush = SelectObject(dc, fill), old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
            RoundRect(dc, 1, tM.m_nThumbStart, tRc.right - 1, tM.m_nThumbStart + tM.m_nThumbSize, 5, 5);
            SelectObject(dc, old_pen);
            SelectObject(dc, old_brush);
            DeleteObject(fill);
            if (nMessage == WM_PAINT)
            {
                EndPaint(hBar, &tPaint);
            }
            return 0;
        }
        if (nMessage == WM_ERASEBKGND)
        {
            return 1;
        }
        if (nMessage == WM_LBUTTONDOWN || (nMessage == WM_MOUSEMOVE && GetCapture() == hBar))
        {
            const auto tM = pSelf->BodyMetrics();
            const int nY = GET_Y_LPARAM(nLp);
            if (nMessage == WM_LBUTTONDOWN)
            {
                pSelf->m_nBodyDragOffset = nY >= tM.m_nThumbStart && nY < tM.m_nThumbStart + tM.m_nThumbSize
                                               ? nY - tM.m_nThumbStart
                                               : tM.m_nThumbSize / 2;
                SetCapture(hBar);
            }
            const int nTarget =
                MulDiv(std::clamp(nY - pSelf->m_nBodyDragOffset, 0, std::max(0, tM.m_tLength - tM.m_nThumbSize)),
                       tM.m_nMaximum,
                       std::max(1, tM.m_tLength - tM.m_nThumbSize));
            SendMessageW(GetDlgItem(pSelf->window_, 10), EM_LINESCROLL, 0, nTarget - tM.m_tPosition);
            InvalidateRect(hBar, nullptr, FALSE);
            return 0;
        }
        if (nMessage == WM_LBUTTONUP && GetCapture() == hBar)
        {
            ReleaseCapture();
            return 0;
        }
        if (nMessage == WM_MOUSEWHEEL)
        {
            SendMessageW(GetDlgItem(pSelf->window_, 10), nMessage, nWp, nLp);
            return 0;
        }
        if (nMessage == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hBar, BodyScrollProc, tId);
        }
        return DefSubclassProc(hBar, nMessage, nWp, nLp);
    }
    static LRESULT CALLBACK Proc(HWND hWindow, UINT nMessage, WPARAM nWp, LPARAM nLp)
    {
        auto *pSelf = reinterpret_cast<CFilePromptDialog *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            pSelf = static_cast<CFilePromptDialog *>(reinterpret_cast<CREATESTRUCTW *>(nLp)->lpCreateParams);
            pSelf->window_ = hWindow;
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWp, nLp);
        }
        switch (nMessage)
        {
        case WM_CREATE:
            if (!pSelf->m_tSurface.Initialize(hWindow))
            {
                return -1;
            }
            for (int nId : pSelf->ButtonIds())
            {
                const auto tButton =
                    CreateWindowExW(0,
                                    L"BUTTON",
                                    pSelf->m_bUnsaved ? (nId == IDCANCEL ? L"取消" : arTitles[nId - 100])
                                    : nId == IDYES    ? L"是"
                                    : nId == IDNO     ? L"否"
                                                      : L"确定",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                    0,
                                    0,
                                    0,
                                    0,
                                    hWindow,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                                    GetModuleHandleW(nullptr),
                                    nullptr);
                if (!tButton)
                {
                    return -1;
                }
                detail::ApplySelfDrawnTheme(tButton);
            }
            {
                const auto tBody = CreateWindowExW(0,
                                                   L"EDIT",
                                                   pSelf->text_.c_str(),
                                                   WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                                   0,
                                                   0,
                                                   0,
                                                   0,
                                                   hWindow,
                                                   reinterpret_cast<HMENU>(10),
                                                   GetModuleHandleW(nullptr),
                                                   nullptr);
                if (!tBody)
                {
                    return -1;
                }
                detail::ApplySelfDrawnTheme(tBody);
                const auto tBar = CreateWindowExW(0,
                                                  L"STATIC",
                                                  L"",
                                                  WS_CHILD,
                                                  0,
                                                  0,
                                                  0,
                                                  0,
                                                  hWindow,
                                                  reinterpret_cast<HMENU>(11),
                                                  GetModuleHandleW(nullptr),
                                                  nullptr);
                if (!tBar)
                {
                    return -1;
                }
                SetWindowSubclass(tBar, BodyScrollProc, 1, reinterpret_cast<DWORD_PTR>(pSelf));
            }
            return 0;
        case WM_COMMAND:
            if (HIWORD(nWp) == BN_CLICKED)
            {
                pSelf->Choose(LOWORD(nWp));
            }
            else if (HIWORD(nWp) == EN_VSCROLL)
            {
                InvalidateRect(GetDlgItem(hWindow, 11), nullptr, FALSE);
            }
            return 0;
        case WM_CLOSE:
            pSelf->Choose(pSelf->CancelId());
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
            SetTextColor(reinterpret_cast<HDC>(nWp), pSelf->m_bUnsaved ? theme::kMutedTextColor : theme::kTextColor);
            SetBkColor(reinterpret_cast<HDC>(nWp), theme::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        case WM_NCDESTROY:
            pSelf->window_ = nullptr;
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
            break;
        case WM_SIZE:
            pSelf->m_tSurface.Resize(LOWORD(nLp), HIWORD(nLp));
            if (!pSelf->m_bPlacing)
            {
                pSelf->Layout();
            }
            return 0;
        case WM_DPICHANGED:
        {
            const auto *pBounds = reinterpret_cast<RECT *>(nLp);
            pSelf->m_bPlacing = true;
            SetWindowPos(hWindow,
                         nullptr,
                         pBounds->left,
                         pBounds->top,
                         pBounds->right - pBounds->left,
                         pBounds->bottom - pBounds->top,
                         SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW);
            pSelf->m_bPlacing = false;
            pSelf->m_tSurface.DpiChanged();
            pSelf->FitToWorkArea(HIWORD(nWp), false);
            return 0;
        }
        case WM_PAINT:
            pSelf->m_tSurface.Paint(detail::UiColor(theme::kPanelColor));
            return 0;
        case WM_PRINTCLIENT:
        {
            RECT tRc{};
            GetClientRect(hWindow, &tRc);
            pSelf->m_tSurface.PaintTo(reinterpret_cast<HDC>(nWp), tRc, detail::UiColor(theme::kPanelColor));
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEMOVE:
            pSelf->m_tSurface.PointerMove({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)});
            return 0;
        case WM_MOUSELEAVE:
            pSelf->m_tSurface.PointerLeave();
            return 0;
        case WM_LBUTTONDOWN:
            pSelf->m_tSurface.PointerDown({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)});
            return 0;
        case WM_LBUTTONUP:
            if (auto tId = pSelf->m_tSurface.PointerUp({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)}))
            {
                pSelf->Choose(*tId);
            }
            return 0;
        case WM_NCHITTEST:
        {
            POINT tPt{GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)};
            ScreenToClient(hWindow, &tPt);
            RECT tRc{};
            GetClientRect(hWindow, &tRc);
            if (tPt.y < detail::ScaleForDpi(40, detail::WindowDpi(hWindow)) &&
                tPt.x < tRc.right - detail::ScaleForDpi(48, detail::WindowDpi(hWindow)))
            {
                return HTCAPTION;
            }
            break;
        }
        case WM_DRAWITEM:
        {
            const auto *pDraw = reinterpret_cast<DRAWITEMSTRUCT *>(nLp);
            if (pDraw && pDraw->CtlType == ODT_BUTTON)
            {
                detail::DrawSelfDrawnButton(*pDraw, pDraw->CtlID == 100);
                if (pDraw->itemState & ODS_FOCUS)
                {
                    const auto hPen = CreatePen(PS_SOLID, 1, theme::kAccentColor);
                    const auto tPreviousPen = SelectObject(pDraw->hDC, hPen);
                    const auto tPreviousBrush = SelectObject(pDraw->hDC, GetStockObject(NULL_BRUSH));
                    RoundRect(pDraw->hDC,
                              pDraw->rcItem.left,
                              pDraw->rcItem.top,
                              pDraw->rcItem.right - 1,
                              pDraw->rcItem.bottom - 1,
                              7,
                              7);
                    SelectObject(pDraw->hDC, tPreviousPen);
                    SelectObject(pDraw->hDC, tPreviousBrush);
                    DeleteObject(hPen);
                }
                return TRUE;
            }
            break;
        }
        }
        return DefWindowProcW(hWindow, nMessage, nWp, nLp);
    }
};

class CPermissionDialog final
{
public:
    CPermissionDialog(HWND hOwner, std::wstring sItemName, const std::uint32_t nPermissions, const bool bDirectory)
        : m_hOwner(detail::RootWindowForModalOwner(hOwner)), m_sItemName(std::move(sItemName)),
          m_nInitialPermissions(nPermissions & 0777U), m_bDirectory(bDirectory)
    {
    }

    std::optional<PermissionDialogResult> Run()
    {
        WNDCLASSEXW tWc{sizeof(tWc)};
        tWc.lpfnWndProc = &WindowProc;
        tWc.hInstance = GetModuleHandleW(nullptr);
        tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tWc.hbrBackground = detail::PanelThemeBrush();
        tWc.lpszClassName = chKClassName;
        const ATOM tAtom = RegisterClassExW(&tWc);
        if (tAtom == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return std::nullopt;
        }

        const UINT nDpi = detail::WindowDpi(m_hOwner);
        MONITORINFO tMonitor{sizeof(tMonitor)};
        GetMonitorInfoW(MonitorFromWindow(m_hOwner, MONITOR_DEFAULTTONEAREST), &tMonitor);
        const int nWidth = std::min(detail::ScaleForDpi(520, nDpi), int(tMonitor.rcWork.right - tMonitor.rcWork.left));
        const int nHeight = std::min(detail::ScaleForDpi(430, nDpi), int(tMonitor.rcWork.bottom - tMonitor.rcWork.top));
        RECT tOwnerRect{};
        GetWindowRect(m_hOwner, &tOwnerRect);
        const int nX = std::clamp(int(tOwnerRect.left + (tOwnerRect.right - tOwnerRect.left - nWidth) / 2),
                                  int(tMonitor.rcWork.left),
                                  int(tMonitor.rcWork.right) - nWidth);
        const int nY = std::clamp(int(tOwnerRect.top + (tOwnerRect.bottom - tOwnerRect.top - nHeight) / 2),
                                  int(tMonitor.rcWork.top),
                                  int(tMonitor.rcWork.bottom) - nHeight);
        m_hWindow = CreateWindowExW(WS_EX_DLGMODALFRAME,
                                    chKClassName,
                                    L"更改权限",
                                    WS_POPUP | WS_CAPTION | WS_SYSMENU,
                                    nX,
                                    nY,
                                    nWidth,
                                    nHeight,
                                    m_hOwner,
                                    nullptr,
                                    GetModuleHandleW(nullptr),
                                    this);
        if (!m_hWindow)
        {
            return std::nullopt;
        }

        detail::ApplyPopupWindowTheme(m_hWindow);
        EnableWindow(m_hOwner, FALSE);
        ShowWindow(m_hWindow, SW_SHOW);
        UpdateWindow(m_hWindow);

        MSG tMessage{};
        while (!m_bDone && GetMessageW(&tMessage, nullptr, 0, 0) > 0)
        {
            if (!IsDialogMessageW(m_hWindow, &tMessage))
            {
                TranslateMessage(&tMessage);
                DispatchMessageW(&tMessage);
            }
        }
        EnableWindow(m_hOwner, TRUE);
        detail::ActivateModalOwner(m_hOwner);
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        return m_bAccepted ? std::optional<PermissionDialogResult>(m_tResult) : std::nullopt;
    }

private:
    static constexpr wchar_t chKClassName[] = L"SLink.PermissionDialog";

    static LRESULT CALLBACK WindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        auto *pSelf = reinterpret_cast<CPermissionDialog *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            const auto *pCreate = reinterpret_cast<CREATESTRUCTW *>(nLparam);
            pSelf = static_cast<CPermissionDialog *>(pCreate->lpCreateParams);
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
            pSelf->m_hWindow = hWindow;
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }

        switch (nMessage)
        {
        case WM_ACTIVATE:
            if (LOWORD(nWparam) != WA_INACTIVE)
            {
                detail::RaiseOwnedWindowGroup(hWindow);
            }
            return 0;
        case WM_CREATE:
            pSelf->CreateControls();
            return 0;
        case WM_COMMAND:
            pSelf->OnCommand(LOWORD(nWparam), HIWORD(nWparam));
            return 0;
        case WM_DRAWITEM:
        {
            const auto *pDraw = reinterpret_cast<const DRAWITEMSTRUCT *>(nLparam);
            if (pDraw &&
                detail::DrawSelfDrawnButton(
                    *pDraw, pDraw->CtlID == IDOK, IsPermissionCheckbox(pDraw->CtlID) || pDraw->CtlID == nKRecursiveId))
            {
                return TRUE;
            }
            break;
        }
        case WM_PAINT:
        {
            PAINTSTRUCT tPaint{};
            pSelf->PaintGroups(BeginPaint(hWindow, &tPaint));
            EndPaint(hWindow, &tPaint);
            return 0;
        }
        case WM_PRINTCLIENT:
            pSelf->PaintGroups(reinterpret_cast<HDC>(nWparam));
            return 0;
        case WM_SIZE:
            pSelf->Layout();
            return 0;
        case WM_DPICHANGED:
        {
            const auto *pBounds = reinterpret_cast<RECT *>(nLparam);
            SetWindowPos(hWindow,
                         nullptr,
                         pBounds->left,
                         pBounds->top,
                         pBounds->right - pBounds->left,
                         pBounds->bottom - pBounds->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            pSelf->RefreshFont(HIWORD(nWparam));
            pSelf->Layout();
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            SetTextColor(
                hDc, reinterpret_cast<HWND>(nLparam) == pSelf->m_tNote ? theme::kMutedTextColor : detail::kTextColor);
            SetBkColor(hDc, detail::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        }
        case WM_CTLCOLOREDIT:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            SetTextColor(hDc, detail::kTextColor);
            SetBkColor(hDc, detail::kPanelAltColor);
            return reinterpret_cast<LRESULT>(detail::PanelAltThemeBrush());
        }
        case WM_CLOSE:
            pSelf->Cancel();
            return 0;
        case WM_DESTROY:
            pSelf->m_bDone = true;
            pSelf->m_hWindow = nullptr;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    void CreateControls()
    {
        const UINT nDpi = detail::WindowDpi(m_hWindow);
        m_nLayoutDpi = nDpi;
        const auto tS = [nDpi](const int nValue)
        {
            return detail::ScaleForDpi(nValue, nDpi);
        };
        m_hFont = ChildFont(nDpi);

        m_hModeLabel = MakeStatic(L"权限模式", 24, 20, 180, 36);
        m_hPermissionEdit = CreateWindowExW(0,
                                            L"EDIT",
                                            L"",
                                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_CENTER | ES_MULTILINE | ES_NUMBER,
                                            tS(350),
                                            tS(18),
                                            tS(100),
                                            tS(25),
                                            m_hWindow,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKPermissionEditId)),
                                            GetModuleHandleW(nullptr),
                                            nullptr);
        SendMessageW(m_hPermissionEdit, EM_SETLIMITTEXT, 4, 0);

        constexpr std::array<const wchar_t *, 3> arHeadings{L"所有者", L"组", L"其他"};
        constexpr std::array<const wchar_t *, 3> arLabels{L"读取", L"写入", L"执行"};
        for (std::size_t nGroup = 0; nGroup < 3; ++nGroup)
        {
            const int nX = 20 + static_cast<int>(nGroup) * 150;
            m_hHeadings[nGroup] = MakeStatic(arHeadings[nGroup], nX + 10, 59, 90, 22);
            for (std::size_t nAccess = 0; nAccess < 3; ++nAccess)
            {
                const std::size_t nIndex = nGroup * 3 + nAccess;
                m_hChecks[nIndex] = MakeCheckbox(arLabels[nAccess],
                                                 nKPermissionCheckBase + static_cast<int>(nIndex),
                                                 nX + 14,
                                                 84 + static_cast<int>(nAccess) * 36,
                                                 105,
                                                 26);
            }
        }

        m_hRecursive = MakeCheckbox(L"包含子目录", nKRecursiveId, 20, 213, 170, 28);
        EnableWindow(m_hRecursive, m_bDirectory ? TRUE : FALSE);
        m_tNote = MakeStatic(L"仅适用于支持 UNIX 权限的远端文件系统。", 24, 292, 410, 32);
        m_hOk = MakeButton(L"确定", IDOK, 270, 292, 88, 32);
        MakeButton(L"取消", IDCANCEL, 368, 292, 88, 32);

        EnumChildWindows(
            m_hWindow,
            [](HWND hChild, LPARAM nValue) -> BOOL
            {
                detail::ApplySelfDrawnTheme(hChild);
                SetFont(hChild, reinterpret_cast<HFONT>(nValue));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(m_hFont));

        RECT tEditClient{};
        GetClientRect(m_hPermissionEdit, &tEditClient);
        const HDC hEditDc = GetDC(m_hPermissionEdit);
        if (hEditDc)
        {
            const HGDIOBJ hPrevious = SelectObject(hEditDc, m_hFont);
            TEXTMETRICW tMetrics{};
            GetTextMetricsW(hEditDc, &tMetrics);
            if (hPrevious)
            {
                SelectObject(hEditDc, hPrevious);
            }
            ReleaseDC(m_hPermissionEdit, hEditDc);
            const int nTextHeight = tMetrics.tmHeight;
            const int nTop = std::max(0, (static_cast<int>(tEditClient.bottom) - nTextHeight) / 2);
            RECT tFormatting{tEditClient.left + tS(2),
                             nTop,
                             tEditClient.right - tS(2),
                             std::min<int>(tEditClient.bottom, nTop + nTextHeight + tS(1))};
            SendMessageW(m_hPermissionEdit, EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&tFormatting));
        }

        m_bUpdating = true;
        wchar_t chMode[8]{};
        swprintf_s(chMode, L"%03o", m_nInitialPermissions);
        SetWindowTextW(m_hPermissionEdit, chMode);
        UpdateChecks(m_nInitialPermissions);
        m_bUpdating = false;
        SendMessageW(m_hPermissionEdit, EM_SETSEL, 0, -1);
        SetFocus(m_hPermissionEdit);
        Layout();
    }

    void RefreshFont(UINT nDpi)
    {
        const auto tReplacement = ChildFont(nDpi);
        if (!tReplacement)
        {
            return;
        }
        EnumChildWindows(
            m_hWindow,
            [](HWND hChild, LPARAM nFont) -> BOOL
            {
                SetFont(hChild, reinterpret_cast<HFONT>(nFont));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(tReplacement));
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        m_hFont = tReplacement;
        m_nLayoutDpi = nDpi;
    }

    void Layout()
    {
        if (!m_hPermissionEdit)
        {
            return;
        }
        const auto s = [this](int nValue)
        {
            return detail::ScaleForDpi(nValue, m_nLayoutDpi ? m_nLayoutDpi : detail::WindowDpi(m_hWindow));
        };
        RECT rc{};
        GetClientRect(m_hWindow, &rc);
        const int pad = s(24), gap = s(12), footer = rc.bottom - pad - s(36);
        const int nColumn = std::max(1, (int(rc.right) - pad * 2 - gap * 2) / 3);
        m_nGroupTop = s(72);
        m_nGroupBottom = std::max(m_nGroupTop + s(104), std::min(s(236), footer - s(84)));
        const int nRowHeight = std::max(s(20), std::min(s(28), (m_nGroupBottom - m_nGroupTop - s(36)) / 3));
        const int nRowPitch = std::max(nRowHeight, (m_nGroupBottom - m_nGroupTop - s(44)) / 3);
        MoveWindow(m_hModeLabel, pad, s(20), std::max(1, int(rc.right) - pad * 2 - s(120)), s(36), TRUE);
        MoveWindow(m_hPermissionEdit, rc.right - pad - s(96), s(27), s(88), s(22), TRUE);
        RECT tEditClient{};
        GetClientRect(m_hPermissionEdit, &tEditClient);
        const auto tDc = GetDC(m_hPermissionEdit);
        if (tDc)
        {
            const auto tPrevious = SelectObject(tDc, m_hFont);
            TEXTMETRICW tMetrics{};
            GetTextMetricsW(tDc, &tMetrics);
            SelectObject(tDc, tPrevious);
            ReleaseDC(m_hPermissionEdit, tDc);
            const int nTop = std::max(0, (int(tEditClient.bottom) - int(tMetrics.tmHeight)) / 2);
            RECT tFormat{s(2), nTop, tEditClient.right - s(2), nTop + tMetrics.tmHeight};
            SendMessageW(m_hPermissionEdit, EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&tFormat));
        }
        for (std::size_t nGroup = 0; nGroup < 3; ++nGroup)
        {
            const int nLeft = pad + int(nGroup) * (nColumn + gap);
            MoveWindow(
                m_hHeadings[nGroup], nLeft + s(12), m_nGroupTop + s(8), std::max(1, nColumn - s(24)), s(24), TRUE);
            for (std::size_t nAccess = 0; nAccess < 3; ++nAccess)
            {
                MoveWindow(m_hChecks[nGroup * 3 + nAccess],
                           nLeft + s(12),
                           m_nGroupTop + s(32) + int(nAccess) * nRowPitch,
                           std::max(1, nColumn - s(24)),
                           nRowHeight,
                           TRUE);
            }
        }
        MoveWindow(m_hRecursive, pad, m_nGroupBottom + s(12), rc.right - pad * 2, s(24), TRUE);
        MoveWindow(m_tNote, pad, m_nGroupBottom + s(44), rc.right - pad * 2, s(28), TRUE);
        MoveWindow(m_hOk, rc.right - pad - s(184), footer, s(88), s(36), TRUE);
        MoveWindow(GetDlgItem(m_hWindow, IDCANCEL), rc.right - pad - s(88), footer, s(88), s(36), TRUE);
        InvalidateRect(m_hWindow, nullptr, FALSE);
    }

    HWND MakeStatic(const wchar_t *pText, const int nX, const int nY, const int nWidth, const int nHeight) const
    {
        const UINT nDpi = m_nLayoutDpi ? m_nLayoutDpi : detail::WindowDpi(m_hWindow);
        return CreateWindowExW(0,
                               L"STATIC",
                               pText,
                               WS_CHILD | WS_VISIBLE | SS_LEFT,
                               detail::ScaleForDpi(nX, nDpi),
                               detail::ScaleForDpi(nY, nDpi),
                               detail::ScaleForDpi(nWidth, nDpi),
                               detail::ScaleForDpi(nHeight, nDpi),
                               m_hWindow,
                               nullptr,
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    HWND MakeButton(
        const wchar_t *pText, const int nId, const int nX, const int nY, const int nWidth, const int nHeight) const
    {
        const UINT nDpi = detail::WindowDpi(m_hWindow);
        return CreateWindowExW(0,
                               L"BUTTON",
                               pText,
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                               detail::ScaleForDpi(nX, nDpi),
                               detail::ScaleForDpi(nY, nDpi),
                               detail::ScaleForDpi(nWidth, nDpi),
                               detail::ScaleForDpi(nHeight, nDpi),
                               m_hWindow,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    HWND MakeCheckbox(
        const wchar_t *pText, const int nId, const int nX, const int nY, const int nWidth, const int nHeight) const
    {
        return MakeButton(pText, nId, nX, nY, nWidth, nHeight);
    }

    void PaintGroups(HDC hDc) const
    {
        const UINT nDpi = m_nLayoutDpi ? m_nLayoutDpi : detail::WindowDpi(m_hWindow);
        const auto tS = [nDpi](const int nValue)
        {
            return detail::ScaleForDpi(nValue, nDpi);
        };
        RECT tRc{};
        GetClientRect(m_hWindow, &tRc);
        FillRect(hDc, &tRc, detail::PanelThemeBrush());
        const HPEN hPen = CreatePen(PS_SOLID, 1, detail::kBorderColor);
        const HGDIOBJ hOldPen = SelectObject(hDc, hPen);
        const HGDIOBJ hOldBrush = SelectObject(hDc, GetStockObject(NULL_BRUSH));
        SelectObject(hDc, detail::PanelAltThemeBrush());
        RoundRect(hDc, tRc.right - tS(128), tS(20), tRc.right - tS(24), tS(56), tS(8), tS(8));
        SelectObject(hDc, GetStockObject(NULL_BRUSH));
        const int nColumn = std::max(1, (int(tRc.right) - tS(48) - tS(24)) / 3);
        for (int nGroup = 0; nGroup < 3; ++nGroup)
        {
            const int nX = tS(24) + nGroup * (nColumn + tS(12));
            RoundRect(hDc, nX, m_nGroupTop, nX + nColumn, m_nGroupBottom, tS(12), tS(12));
        }
        SelectObject(hDc, hOldBrush);
        SelectObject(hDc, hOldPen);
        DeleteObject(hPen);
    }

    void OnCommand(const int nId, const int nNotification)
    {
        if (nId == nKPermissionEditId && nNotification == EN_CHANGE)
        {
            if (!m_bUpdating)
            {
                SyncChecksFromEdit();
            }
            return;
        }
        if ((IsPermissionCheckbox(nId) || nId == nKRecursiveId) && nNotification == BN_CLICKED)
        {
            HWND hControl =
                nId == nKRecursiveId ? m_hRecursive : m_hChecks[static_cast<std::size_t>(nId - nKPermissionCheckBase)];
            detail::SetSelfDrawnCheckboxChecked(hControl, !detail::SelfDrawnCheckboxChecked(hControl));
            if (nId != nKRecursiveId)
            {
                SyncEditFromChecks();
            }
            return;
        }
        if (nId == IDOK && nNotification == BN_CLICKED)
        {
            Accept();
            return;
        }
        if (nId == IDCANCEL && nNotification == BN_CLICKED)
        {
            Cancel();
        }
    }

    std::optional<std::uint32_t> ParsedMode() const
    {
        wchar_t chText[8]{};
        GetWindowTextW(m_hPermissionEdit, chText, static_cast<int>(std::size(chText)));
        std::wstring_view sValue(chText);
        if (sValue.size() == 4 && sValue.front() == L'0')
        {
            sValue.remove_prefix(1);
        }
        if (sValue.size() != 3)
        {
            return std::nullopt;
        }
        std::uint32_t nMode = 0;
        for (const wchar_t chDigit : sValue)
        {
            if (chDigit < L'0' || chDigit > L'7')
            {
                return std::nullopt;
            }
            nMode = (nMode << 3U) | static_cast<std::uint32_t>(chDigit - L'0');
        }
        return nMode;
    }

    void UpdateChecks(const std::uint32_t nMode)
    {
        for (std::size_t nIndex = 0; nIndex < m_hChecks.size(); ++nIndex)
        {
            detail::SetSelfDrawnCheckboxChecked(m_hChecks[nIndex], (nMode & arKPermissionBits[nIndex]) != 0);
        }
    }

    void SyncChecksFromEdit()
    {
        const auto tMode = ParsedMode();
        EnableWindow(m_hOk, tMode ? TRUE : FALSE);
        if (tMode)
        {
            UpdateChecks(*tMode);
        }
    }

    void SyncEditFromChecks()
    {
        std::uint32_t nMode = 0;
        for (std::size_t nIndex = 0; nIndex < m_hChecks.size(); ++nIndex)
        {
            if (detail::SelfDrawnCheckboxChecked(m_hChecks[nIndex]))
            {
                nMode |= arKPermissionBits[nIndex];
            }
        }
        wchar_t chText[8]{};
        swprintf_s(chText, L"%03o", nMode);
        m_bUpdating = true;
        SetWindowTextW(m_hPermissionEdit, chText);
        m_bUpdating = false;
        EnableWindow(m_hOk, TRUE);
    }

    void Accept()
    {
        const auto tMode = ParsedMode();
        if (!tMode)
        {
            MessageBeep(MB_ICONWARNING);
            SetFocus(m_hPermissionEdit);
            SendMessageW(m_hPermissionEdit, EM_SETSEL, 0, -1);
            return;
        }
        m_tResult.permissions = *tMode;
        m_tResult.recursive = m_bDirectory && detail::SelfDrawnCheckboxChecked(m_hRecursive);
        m_bAccepted = true;
        detail::PrepareModalWindowClose(m_hWindow);
        DestroyWindow(m_hWindow);
    }

    void Cancel()
    {
        m_bAccepted = false;
        detail::PrepareModalWindowClose(m_hWindow);
        DestroyWindow(m_hWindow);
    }

    HWND m_hOwner{};
    HWND m_hWindow{};
    HWND m_hPermissionEdit{};
    HWND m_hRecursive{};
    HWND m_hOk{};
    HWND m_hModeLabel{}, m_tNote{};
    std::array<HWND, 3> m_hHeadings{};
    int m_nGroupTop{};
    int m_nGroupBottom{};
    UINT m_nLayoutDpi{};
    std::array<HWND, 9> m_hChecks{};
    HFONT m_hFont{};
    std::wstring m_sItemName;
    std::uint32_t m_nInitialPermissions{};
    bool m_bDirectory{};
    bool m_bUpdating{};
    bool m_bAccepted{};
    bool m_bDone{};
    PermissionDialogResult m_tResult{};
};

// 重命名和认证输入复用同一主题输入外壳；只有文件名模式执行文件名校验。
class CRenameDialog final
{
public:
    CRenameDialog(HWND hOwner, std::wstring sCurrentName, bool bLocalPath)
        : m_hOwner(detail::RootWindowForModalOwner(hOwner)), m_sCurrentName(std::move(sCurrentName)),
          m_bLocalPath(bLocalPath)
    {
    }
    CRenameDialog(HWND hOwner,
                  std::wstring sTitle,
                  std::wstring sPrompt,
                  bool bPassword,
                  std::wstring_view sInitialValue,
                  std::function<bool()> bCancelled)
        : m_hOwner(detail::RootWindowForModalOwner(hOwner)), m_sCurrentName(sInitialValue), m_sTitle(std::move(sTitle)),
          m_tPrompt(std::move(sPrompt)), m_tCredential(true), m_tPassword(bPassword),
          m_bCancelled(std::move(bCancelled))
    {
    }
    ~CRenameDialog()
    {
        if (m_tWindow)
        {
            if (m_tEdit)
            {
                SetWindowTextW(m_tEdit, L"");
            }
            DestroyWindow(m_tWindow);
        }
        Wipe(m_sCurrentName);
        Wipe(m_tResult);
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
    }

    std::optional<std::wstring> Run()
    {
        if (ShouldCancel())
        {
            return std::nullopt;
        }
        std::optional<storage::SensitiveOperationScope> tSensitive;
        if (m_tCredential)
        {
            tSensitive.emplace();
        }
        WNDCLASSEXW tWc{sizeof(tWc)};
        tWc.lpfnWndProc = WindowProc;
        tWc.hInstance = GetModuleHandleW(nullptr);
        tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tWc.lpszClassName = m_tCredential ? L"SLink.CredentialPrompt" : L"SLink.RenameDialog";
        if (!RegisterClassExW(&tWc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return std::nullopt;
        }
        const auto tDpi = m_hOwner && IsWindow(m_hOwner) ? detail::WindowDpi(m_hOwner) : 96U;
        MONITORINFO tMonitor{sizeof(tMonitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(m_hOwner, MONITOR_DEFAULTTONEAREST), &tMonitor))
        {
            return std::nullopt;
        }
        RECT tAnchor{};
        if (!m_hOwner || !GetWindowRect(m_hOwner, &tAnchor))
        {
            tAnchor = tMonitor.rcWork;
        }
        const int nWidth = std::min(detail::ScaleForDpi(520, tDpi), int(tMonitor.rcWork.right - tMonitor.rcWork.left));
        const int nHeight = std::min(detail::ScaleForDpi(240, tDpi), int(tMonitor.rcWork.bottom - tMonitor.rcWork.top));
        const int nX = std::clamp(int((tAnchor.left + tAnchor.right - nWidth) / 2),
                                  int(tMonitor.rcWork.left),
                                  int(tMonitor.rcWork.right) - nWidth);
        const int nY = std::clamp(int((tAnchor.top + tAnchor.bottom - nHeight) / 2),
                                  int(tMonitor.rcWork.top),
                                  int(tMonitor.rcWork.bottom) - nHeight);
        m_tWindow = CreateWindowExW(0,
                                    tWc.lpszClassName,
                                    m_sTitle.c_str(),
                                    WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                    nX,
                                    nY,
                                    nWidth,
                                    nHeight,
                                    m_hOwner,
                                    nullptr,
                                    tWc.hInstance,
                                    this);
        if (!m_tWindow || !Fit(true))
        {
            return std::nullopt;
        }
        detail::ApplyPopupWindowTheme(m_tWindow);
        if (m_bCancelled && !SetTimer(m_tWindow, 1, 50, nullptr))
        {
            return std::nullopt;
        }
        const HWND hPreviousFocus = GetFocus();
        const bool bOwnerEnabled = m_hOwner && IsWindowEnabled(m_hOwner);
        if (bOwnerEnabled)
        {
            EnableWindow(m_hOwner, FALSE);
        }
        ShowWindow(m_tWindow, SW_SHOW);
        SetFocus(m_tEdit);
        const auto tDot = m_tCredential ? std::wstring::npos : m_sCurrentName.find_last_of(L'.');
        SendMessageW(m_tEdit, EM_SETSEL, 0, tDot != std::wstring::npos && tDot != 0 ? static_cast<LPARAM>(tDot) : -1);
        UpdateWindow(m_tWindow);
        MSG tMessage{};
        while (m_tWindow)
        {
            const int nRead = GetMessageW(&tMessage, nullptr, 0, 0);
            if (nRead <= 0)
            {
                if (nRead == 0)
                {
                    PostQuitMessage(static_cast<int>(tMessage.wParam));
                }
                break;
            }
            if (tMessage.message == WM_KEYDOWN && (tMessage.hwnd == m_tWindow || IsChild(m_tWindow, tMessage.hwnd)) &&
                (tMessage.wParam == VK_ESCAPE || tMessage.wParam == VK_RETURN))
            {
                if (tMessage.wParam == VK_ESCAPE || tMessage.hwnd == GetDlgItem(m_tWindow, IDCANCEL))
                {
                    Cancel();
                }
                else
                {
                    Accept();
                }
                continue;
            }
            if (!IsDialogMessageW(m_tWindow, &tMessage))
            {
                TranslateMessage(&tMessage);
                DispatchMessageW(&tMessage);
            }
        }
        if (m_tWindow)
        {
            SetWindowTextW(m_tEdit, L"");
            DestroyWindow(m_tWindow);
        }
        if (bOwnerEnabled && IsWindow(m_hOwner))
        {
            EnableWindow(m_hOwner, TRUE);
            detail::ActivateModalOwner(m_hOwner);
            if (IsWindow(hPreviousFocus))
            {
                SetFocus(hPreviousFocus);
            }
        }
        // 返回副本后本对象析构会擦除内部明文；避免短字符串 move 留下不可见的 SSO 副本。
        return m_tAccepted ? std::optional<std::wstring>(m_tResult) : std::nullopt;
    }

private:
    static constexpr int nKEditId = 5201;
    static void Wipe(std::wstring &sText) noexcept
    {
        if (!sText.empty())
        {
            SecureZeroMemory(sText.data(), sText.size() * sizeof(wchar_t));
        }
        sText.clear();
    }
    bool ShouldCancel() const noexcept
    {
        try
        {
            return m_bCancelled && m_bCancelled();
        }
        catch (...)
        {
            return true;
        }
    }
    bool Fonts(UINT nDpi)
    {
        if (m_nDpi == nDpi && m_hFont)
        {
            return true;
        }
        const auto tReplacement = ChildFont(nDpi);
        if (!tReplacement)
        {
            return false;
        }
        for (const auto tId : {nKEditId, 5202, 5203, IDOK, IDCANCEL})
        {
            SetFont(GetDlgItem(m_tWindow, tId), tReplacement);
        }
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        m_hFont = tReplacement;
        m_nDpi = nDpi;
        return true;
    }
    bool Fit(bool bCenter, UINT nRequestedDpi = 0)
    {
        if (!m_tWindow || !Fonts(nRequestedDpi ? nRequestedDpi : detail::WindowDpi(m_tWindow)))
        {
            return false;
        }
        MONITORINFO tMonitor{sizeof(tMonitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(m_tWindow, MONITOR_DEFAULTTONEAREST), &tMonitor))
        {
            return false;
        }
        const auto tS = [this](int nValue)
        {
            return detail::ScaleForDpi(nValue, m_nDpi);
        };
        const int nWidth = std::min(tS(520), int(tMonitor.rcWork.right - tMonitor.rcWork.left));
        const auto tDc = GetDC(m_tWindow);
        if (!tDc)
        {
            return false;
        }
        const auto tPrevious = SelectObject(tDc, m_hFont);
        RECT tMeasured{0, 0, std::max(1, nWidth - tS(48)), 0};
        DrawTextW(tDc, m_tPrompt.c_str(), -1, &tMeasured, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
        SelectObject(tDc, tPrevious);
        ReleaseDC(m_tWindow, tDc);
        const int nMeasuredHeight = tS(m_tCredential ? 188 : 204) + std::max(tS(24), int(tMeasured.bottom));
        // 长认证说明在正文内滚动，不把一次性输入窗口扩成接近全屏的长面板。
        const int nPreferredHeight = m_tCredential ? std::min(nMeasuredHeight, tS(460)) : nMeasuredHeight;
        const int nHeight =
            std::min(nPreferredHeight, std::max(1, int(tMonitor.rcWork.bottom - tMonitor.rcWork.top) - tS(24)));
        RECT tAnchor{};
        if (!GetWindowRect(bCenter && m_hOwner ? m_hOwner : m_tWindow, &tAnchor))
        {
            tAnchor = tMonitor.rcWork;
        }
        const int nLeft = bCenter ? (tAnchor.left + tAnchor.right - nWidth) / 2 : tAnchor.left;
        const int nTop = bCenter ? (tAnchor.top + tAnchor.bottom - nHeight) / 2 : tAnchor.top;
        m_tPlacing = true;
        SetWindowPos(m_tWindow,
                     nullptr,
                     std::clamp(nLeft, int(tMonitor.rcWork.left), int(tMonitor.rcWork.right) - nWidth),
                     std::clamp(nTop, int(tMonitor.rcWork.top), int(tMonitor.rcWork.bottom) - nHeight),
                     nWidth,
                     nHeight,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        m_tPlacing = false;
        Layout();
        return true;
    }
    void Layout()
    {
        if (!m_tWindow || !m_nDpi)
        {
            return;
        }
        RECT rc{};
        GetClientRect(m_tWindow, &rc);
        const auto s = [this](int nValue)
        {
            return detail::ScaleForDpi(nValue, m_nDpi);
        };
        const int pad = s(24), footer = rc.bottom - pad - s(36);
        const int nInputTop = footer - s(m_tCredential ? 64 : 80);
        const int nPromptHeight = std::max(s(24), nInputTop - s(68));
        MoveWindow(GetDlgItem(m_tWindow, 5202), pad, s(56), rc.right - pad * 2, nPromptHeight, TRUE);
        MoveWindow(m_tEdit, pad + s(12), nInputTop + s(7), rc.right - pad * 2 - s(24), s(26), TRUE);
        MoveWindow(m_tError, pad, nInputTop + s(46), rc.right - pad * 2, s(26), TRUE);
        ShowWindow(m_tError, m_tCredential ? SW_HIDE : SW_SHOWNOACTIVATE);
        MoveWindow(GetDlgItem(m_tWindow, IDOK), rc.right - pad - s(184), footer, s(88), s(36), TRUE);
        MoveWindow(GetDlgItem(m_tWindow, IDCANCEL), rc.right - pad - s(88), footer, s(88), s(36), TRUE);
        const auto tRect = [](int nLeft, int nTop, int nRight, int nBottom)
        {
            return detail::UiRect(float(nLeft), float(nTop), float(nRight), float(nBottom));
        };
        m_tSurface.ClearElements();
        m_tSurface.Add({.role = detail::UiRole::card, .bounds = tRect(0, 0, rc.right, rc.bottom)});
        m_tSurface.Add({.role = detail::UiRole::section_heading,
                        .bounds = tRect(pad, s(8), rc.right - s(52), s(42)),
                        .text = m_sTitle});
        m_tSurface.Add({.id = IDCANCEL,
                        .role = detail::UiRole::tab_close,
                        .bounds = tRect(rc.right - s(42), s(8), rc.right - s(10), s(40)),
                        .icon = detail::UiIcon::close});
        m_tSurface.Add({.role = detail::UiRole::input_field,
                        .bounds = tRect(pad, nInputTop, rc.right - pad, nInputTop + s(40)),
                        .outlined = true});
        InvalidateRect(m_tWindow, nullptr, FALSE);
    }
    bool CreateControls()
    {
        if (!m_tSurface.Initialize(m_tWindow))
        {
            return false;
        }
        const auto tInstance = GetModuleHandleW(nullptr);
        const auto tChild = [&](const wchar_t *pCls, const wchar_t *pText, DWORD nStyle, int nId)
        {
            return CreateWindowExW(0,
                                   pCls,
                                   pText,
                                   WS_CHILD | WS_VISIBLE | nStyle,
                                   0,
                                   0,
                                   0,
                                   0,
                                   m_tWindow,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                                   tInstance,
                                   nullptr);
        };
        // 提示保留完整文本并可滚动/选择，不用省略号丢掉主机密钥或 MFA 的关键内容。
        const HWND hLabel =
            tChild(L"EDIT", m_tPrompt.c_str(), ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_TABSTOP, 5202);
        m_tEdit = tChild(
            L"EDIT", m_sCurrentName.c_str(), WS_TABSTOP | ES_AUTOHSCROLL | (m_tPassword ? ES_PASSWORD : 0), nKEditId);
        m_tError = tChild(L"STATIC", L"", SS_LEFT, 5203);
        const HWND hOk = tChild(L"BUTTON", L"确定", WS_TABSTOP | BS_OWNERDRAW, IDOK);
        const HWND hCancel = tChild(L"BUTTON", L"取消", WS_TABSTOP | BS_OWNERDRAW, IDCANCEL);
        if (!hLabel || !m_tEdit || !m_tError || !hOk || !hCancel)
        {
            return false;
        }
        for (const auto tControl : {hLabel, m_tEdit, m_tError, hOk, hCancel})
        {
            detail::ApplySelfDrawnTheme(tControl);
        }
        SendMessageW(m_tEdit, EM_SETLIMITTEXT, m_tCredential ? 16 * 1024 : 255, 0);
        return true;
    }
    std::wstring Validate(std::wstring_view sValue) const
    {
        if (m_tCredential)
        {
            return {};
        }
        if (sValue.empty())
        {
            return L"名称不能为空";
        }
        if (sValue == L"." || sValue == L"..")
        {
            return L"不能使用此名称";
        }
        if (sValue.find_first_of(L"/\\") != sValue.npos)
        {
            return L"名称不能包含 / 或 \\";
        }
        if (m_bLocalPath)
        {
            if (sValue.find_first_of(L"<>:\"|?*") != sValue.npos)
            {
                return L"本地名称包含 Windows 不允许的字符";
            }
            if (sValue.back() == L'.' || sValue.back() == L' ')
            {
                return L"本地名称不能以句点或空格结尾";
            }
        }
        return {};
    }
    void Accept()
    {
        if (ShouldCancel())
        {
            Cancel();
            return;
        }
        const int length = std::clamp(GetWindowTextLengthW(m_tEdit), 0, m_tCredential ? 16 * 1024 : 255);
        m_tResult.assign(static_cast<std::size_t>(length) + 1, L'\0');
        const int nCopied = GetWindowTextW(m_tEdit, m_tResult.data(), length + 1);
        m_tResult.resize(static_cast<std::size_t>(std::max(0, nCopied)));
        const auto tError = Validate(m_tResult);
        if (!tError.empty())
        {
            SetWindowTextW(m_tError, tError.c_str());
            Wipe(m_tResult);
            MessageBeep(MB_ICONWARNING);
            SetFocus(m_tEdit);
            return;
        }
        m_tAccepted = true;
        SetWindowTextW(m_tEdit, L"");
        detail::PrepareModalWindowClose(m_tWindow);
        DestroyWindow(m_tWindow);
    }
    void Cancel()
    {
        m_tAccepted = false;
        SetWindowTextW(m_tEdit, L"");
        detail::PrepareModalWindowClose(m_tWindow);
        DestroyWindow(m_tWindow);
    }
    static LRESULT CALLBACK WindowProc(HWND hWindow, UINT nMessage, WPARAM nWp, LPARAM nLp)
    {
        auto *pSelf = reinterpret_cast<CRenameDialog *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            pSelf = static_cast<CRenameDialog *>(reinterpret_cast<CREATESTRUCTW *>(nLp)->lpCreateParams);
            pSelf->m_tWindow = hWindow;
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWp, nLp);
        }
        switch (nMessage)
        {
        case WM_CREATE:
            return pSelf->CreateControls() ? 0 : -1;
        case WM_COMMAND:
            if (LOWORD(nWp) == IDOK && HIWORD(nWp) == BN_CLICKED)
            {
                pSelf->Accept();
            }
            else if (LOWORD(nWp) == IDCANCEL && HIWORD(nWp) == BN_CLICKED)
            {
                pSelf->Cancel();
            }
            else if (LOWORD(nWp) == nKEditId && HIWORD(nWp) == EN_CHANGE)
            {
                SetWindowTextW(pSelf->m_tError, L"");
            }
            return 0;
        case WM_TIMER:
            if (nWp == 1 && pSelf->ShouldCancel())
            {
                pSelf->Cancel();
            }
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(nWp) != WA_INACTIVE)
            {
                detail::RaiseOwnedWindowGroup(hWindow);
            }
            return 0;
        case WM_CLOSE:
            pSelf->Cancel();
            return 0;
        case WM_NCDESTROY:
            pSelf->m_tWindow = nullptr;
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
            break;
        case WM_SIZE:
            pSelf->m_tSurface.Resize(LOWORD(nLp), HIWORD(nLp));
            if (!pSelf->m_tPlacing)
            {
                pSelf->Layout();
            }
            return 0;
        case WM_DPICHANGED:
        {
            const auto *pRc = reinterpret_cast<RECT *>(nLp);
            SetWindowPos(hWindow,
                         nullptr,
                         pRc->left,
                         pRc->top,
                         pRc->right - pRc->left,
                         pRc->bottom - pRc->top,
                         SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW);
            pSelf->m_tSurface.DpiChanged();
            pSelf->Fit(false, HIWORD(nWp));
            return 0;
        }
        case WM_PAINT:
            pSelf->m_tSurface.Paint(detail::UiColor(theme::kPanelColor));
            return 0;
        case WM_PRINTCLIENT:
        {
            RECT tRc{};
            GetClientRect(hWindow, &tRc);
            pSelf->m_tSurface.PaintTo(reinterpret_cast<HDC>(nWp), tRc, detail::UiColor(theme::kPanelColor));
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        {
            const auto tDc = reinterpret_cast<HDC>(nWp);
            const auto tControl = reinterpret_cast<HWND>(nLp);
            SetTextColor(tDc, tControl == pSelf->m_tError ? RGB(232, 93, 93) : theme::kTextColor);
            SetBkColor(tDc, tControl == pSelf->m_tEdit ? theme::kWindowColor : theme::kPanelColor);
            return reinterpret_cast<LRESULT>(tControl == pSelf->m_tEdit ? detail::WindowThemeBrush()
                                                                        : detail::PanelThemeBrush());
        }
        case WM_DRAWITEM:
            if (const auto tDraw = reinterpret_cast<DRAWITEMSTRUCT *>(nLp);
                tDraw && detail::DrawSelfDrawnButton(*tDraw, tDraw->CtlID == IDOK))
            {
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE:
            pSelf->m_tSurface.PointerMove({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)});
            return 0;
        case WM_MOUSELEAVE:
            pSelf->m_tSurface.PointerLeave();
            return 0;
        case WM_LBUTTONDOWN:
            pSelf->m_tSurface.PointerDown({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)});
            return 0;
        case WM_LBUTTONUP:
            if (pSelf->m_tSurface.PointerUp({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)}))
            {
                pSelf->Cancel();
            }
            return 0;
        case WM_NCHITTEST:
        {
            POINT tPoint{GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)};
            ScreenToClient(hWindow, &tPoint);
            RECT tRc{};
            GetClientRect(hWindow, &tRc);
            if (tPoint.y < detail::ScaleForDpi(44, detail::WindowDpi(hWindow)) &&
                tPoint.x < tRc.right - detail::ScaleForDpi(48, detail::WindowDpi(hWindow)))
            {
                return HTCAPTION;
            }
            break;
        }
        }
        return DefWindowProcW(hWindow, nMessage, nWp, nLp);
    }

    HWND m_hOwner{}, m_tWindow{}, m_tEdit{}, m_tError{};
    HFONT m_hFont{};
    detail::UiSurface m_tSurface;
    std::wstring m_sCurrentName, m_tResult;
    std::wstring m_sTitle{L"重命名"}, m_tPrompt{L"新名称"};
    bool m_bLocalPath{};
    bool m_tCredential{};
    bool m_tPassword{};
    bool m_tAccepted{};
    bool m_tPlacing{};
    UINT m_nDpi{};
    std::function<bool()> m_bCancelled;
};

} // namespace

std::optional<std::wstring> ShowCredentialPrompt(HWND hOwner,
                                                 std::wstring sTitle,
                                                 std::wstring sPrompt,
                                                 bool bPassword,
                                                 std::wstring sInitialValue,
                                                 std::function<bool()> bCancelled)
{
    struct TInitialValueWiper
    {
        std::wstring &text;
        ~TInitialValueWiper()
        {
            if (!text.empty())
            {
                SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
            }
        }
    } tWipe{sInitialValue};
    return CRenameDialog(hOwner,
                         std::move(sTitle),
                         std::move(sPrompt),
                         bPassword,
                         std::wstring_view(sInitialValue),
                         std::move(bCancelled))
        .Run();
}

UnsavedFileChoice ShowUnsavedFileDialog(HWND hOwner, std::wstring sDocumentLabel)
{
    const auto tResult = CFilePromptDialog(hOwner, std::move(sDocumentLabel)).Run();
    return tResult == 100   ? UnsavedFileChoice::Save
           : tResult == 101 ? UnsavedFileChoice::Discard
           : tResult == 102 ? UnsavedFileChoice::KeepDraft
                            : UnsavedFileChoice::Cancel;
}

int ShowMessageDialog(HWND hOwner, const wchar_t *pMessage, const wchar_t *pTitle, UINT nFlags)
{
    const auto tButtons = nFlags & MB_TYPEMASK;
    if (tButtons != MB_OK && tButtons != MB_YESNO)
    {
        return ::MessageBoxW(hOwner, pMessage, pTitle, nFlags); // 不把未来的取消/重试等按钮误解释为确认。
    }
    const auto tResult = CFilePromptDialog(hOwner, pMessage, pTitle, nFlags).Run();
    // 仅在连自绘窗口都无法创建的资源耗尽场景，保留系统错误提示作为最后兜底。
    return tResult ? tResult : ::MessageBoxW(hOwner, pMessage, pTitle, nFlags);
}

std::optional<PermissionDialogResult> ShowPermissionDialog(const HWND hOwner,
                                                           std::wstring sItemName,
                                                           const std::uint32_t nCurrentPermissions,
                                                           const bool bDirectory)
{
    return CPermissionDialog(hOwner, std::move(sItemName), nCurrentPermissions, bDirectory).Run();
}

std::optional<std::wstring> ShowRenameDialog(const HWND hOwner, std::wstring sCurrentName, const bool bLocalPath)
{
    return CRenameDialog(hOwner, std::move(sCurrentName), bLocalPath).Run();
}

} // namespace SLink::ui
