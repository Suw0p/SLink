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

namespace SLink::ui {
namespace {

constexpr int kPermissionEditId = 5101;
constexpr int kPermissionCheckBase = 5110;
constexpr int kRecursiveId = 5120;

constexpr std::array<std::uint32_t, 9> kPermissionBits{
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

bool IsPermissionCheckbox(const int id) {
    return id >= kPermissionCheckBase &&
           id < kPermissionCheckBase + static_cast<int>(kPermissionBits.size());
}

HFONT ChildFont(const UINT dpi) {
    return detail::CreateUiFont(dpi, 10);
}

void SetFont(const HWND control, const HFONT font) {
    if (control && font) {
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
}

// 程序内通知与文件关闭确认共用一个模态宿主，统一圆角、焦点及退出消息处理。
class FilePromptDialog final {
public:
    FilePromptDialog(HWND owner, std::wstring label)
        : owner_(detail::RootWindowForModalOwner(owner)), text_(std::move(label)) {
        text_ += L"\r\n\r\n保存会写回原文件；放弃会删除本地草稿。"
                 L"\r\n保留草稿仅在本机保存，下次打开时恢复。";
    }
    FilePromptDialog(HWND owner, const wchar_t* message, const wchar_t* title, UINT flags)
        : owner_(detail::RootWindowForModalOwner(owner)), text_(message ? message : L""),
          title_(title ? title : L"SLink"), message_flags_(flags), unsaved_(false) {}
    ~FilePromptDialog() {
        if (window_)
            DestroyWindow(window_);
        if (font_)
            DeleteObject(font_);
        if (small_font_)
            DeleteObject(small_font_);
    }
    int Run() {
        WNDCLASSW wc{};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = unsaved_ ? L"SLink.UnsavedFileDialog" : L"SLink.MessageDialog";
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return 0;
        const auto dpi = owner_ ? detail::WindowDpi(owner_) : 96U;
        RECT bounds{};
        GetWindowRect(owner_, &bounds);
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromWindow(owner_, MONITOR_DEFAULTTONEAREST), &monitor);
        if (!owner_ || !IsWindow(owner_))
            bounds = monitor.rcWork;
        const int width = std::min(detail::ScaleForDpi(560, dpi),
                                   static_cast<int>(monitor.rcWork.right - monitor.rcWork.left));
        // 初始尺寸只用于在目标屏幕创建隐藏窗口。最终尺寸必须按窗口实际 DPI 测量，
        // 无 owner 的启动错误框也不能把 96 DPI 的尺寸与高 DPI 字体混用。
        const int height = std::min(detail::ScaleForDpi(220, dpi),
                                    static_cast<int>(monitor.rcWork.bottom - monitor.rcWork.top) -
                                        detail::ScaleForDpi(20, dpi));
        const int x = std::clamp(static_cast<int>((bounds.left + bounds.right - width) / 2),
                                 static_cast<int>(monitor.rcWork.left),
                                 static_cast<int>(monitor.rcWork.right) - width);
        const int y = std::clamp(static_cast<int>((bounds.top + bounds.bottom - height) / 2),
                                 static_cast<int>(monitor.rcWork.top),
                                 static_cast<int>(monitor.rcWork.bottom) - height);
        window_ = CreateWindowExW(0,
                                  wc.lpszClassName,
                                  title_.c_str(),
                                  WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                  x,
                                  y,
                                  width,
                                  height,
                                  owner_,
                                  nullptr,
                                  wc.hInstance,
                                  this);
        if (!window_)
            return 0;
        if (!FitToWorkArea(detail::WindowDpi(window_), true))
            return 0;
        detail::ApplyPopupWindowTheme(window_);
        const HWND previous_focus = GetFocus();
        const bool enabled = owner_ && IsWindowEnabled(owner_);
        owner_was_enabled_ = enabled;
        if (enabled)
            EnableWindow(owner_, FALSE);
        ShowWindow(window_, SW_SHOW);
        SetFocus(GetDlgItem(window_, DefaultId()));
        UpdateWindow(window_);
        MSG message{};
        while (window_) {
            const int read = GetMessageW(&message, nullptr, 0, 0);
            if (read <= 0) {
                if (read == 0)
                    PostQuitMessage(static_cast<int>(message.wParam));
                break;
            }
            if (message.message == WM_KEYDOWN &&
                (message.hwnd == window_ || IsChild(window_, message.hwnd))) {
                if (message.wParam == VK_ESCAPE || message.wParam == VK_RETURN) {
                    // 按键属于它投递到的控件；焦点可能在排队期间变化，不能据此把
                    // 原本给某个按钮的回车改派给另一个按钮。正文/宿主上的回车用默认值。
                    int id = DefaultId();
                    if (message.wParam == VK_ESCAPE)
                        id = CancelId();
                    else
                        for (int button : ButtonIds())
                            if (message.hwnd == GetDlgItem(window_, button)) {
                                id = button;
                                break;
                            }
                    Choose(id);
                    continue;
                }
            }
            if (!IsDialogMessageW(window_, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        // 异常退出消息循环也销毁窗口，不能留下指向栈上对话框对象的回调。
        if (enabled && IsWindow(owner_))
            EnableWindow(owner_, TRUE);
        if (window_)
            DestroyWindow(window_);
        if (enabled && IsWindow(owner_)) {
            detail::ActivateModalOwner(owner_);
            if (IsWindow(previous_focus))
                SetFocus(previous_focus);
        }
        return choice_ ? choice_ : CancelId();
    }

private:
    HWND owner_{}, window_{};
    HFONT font_{}, small_font_{};
    detail::UiSurface surface_;
    std::wstring text_;
    std::wstring title_{L"未保存的更改"};
    UINT message_flags_{};
    bool unsaved_{true};
    UINT layout_dpi_{};
    bool placing_{};
    int choice_{};
    bool owner_was_enabled_{};
    bool YesNo() const {
        return !unsaved_ && (message_flags_ & MB_TYPEMASK) == MB_YESNO;
    }
    int CancelId() const {
        return unsaved_ ? IDCANCEL : YesNo() ? IDNO : IDOK;
    }
    int DefaultId() const {
        return unsaved_  ? IDCANCEL
               : YesNo() ? ((message_flags_ & MB_DEFMASK) == MB_DEFBUTTON2 ? IDNO : IDYES)
                         : IDOK;
    }
    static constexpr std::array<const wchar_t*, 3> titles{
        L"保存并关闭", L"放弃修改", L"保留本地草稿"};
    std::span<const int> ButtonIds() const {
        static constexpr std::array close_ids{100, 101, 102, IDCANCEL};
        static constexpr std::array confirmation_ids{IDYES, IDNO};
        static constexpr std::array notification_ids{IDOK};
        return unsaved_  ? std::span<const int>(close_ids)
               : YesNo() ? std::span<const int>(confirmation_ids)
                         : std::span<const int>(notification_ids);
    }
    int ButtonColumns(int width, UINT dpi) const {
        const int available = std::max(1, width - detail::ScaleForDpi(48, dpi));
        if (!unsaved_)
            return available >= detail::ScaleForDpi(184, dpi) ? (YesNo() ? 2 : 1) : 1;
        return available >= detail::ScaleForDpi(416, dpi)   ? 4
               : available >= detail::ScaleForDpi(204, dpi) ? 2
                                                            : 1;
    }
    bool EnsureFonts(UINT dpi) {
        if (layout_dpi_ == dpi && font_ && small_font_)
            return true;
        const auto font = detail::CreateUiFont(dpi, 10),
                   caption_font = detail::CreateUiFont(dpi, 9);
        if (!font || !caption_font) {
            if (font)
                DeleteObject(font);
            if (caption_font)
                DeleteObject(caption_font);
            return false;
        }
        SendMessageW(GetDlgItem(window_, 10), WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        for (int id : ButtonIds())
            SendMessageW(
                GetDlgItem(window_, id), WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        if (font_)
            DeleteObject(font_);
        if (small_font_)
            DeleteObject(small_font_);
        font_ = font;
        small_font_ = caption_font;
        layout_dpi_ = dpi;
        return true;
    }
    bool FitToWorkArea(UINT dpi, bool center) {
        if (placing_ || !window_)
            return true;
        if (!EnsureFonts(std::max(96U, dpi)))
            return false;
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST), &monitor))
            return false;
        const auto s = [this](int n) {
            return detail::ScaleForDpi(n, layout_dpi_);
        };
        const int width =
            std::min(s(560), static_cast<int>(monitor.rcWork.right - monitor.rcWork.left));
        const auto dc = GetDC(window_);
        if (!dc)
            return false;
        const auto previous = SelectObject(dc, font_);
        RECT text{0, 0, std::max(1, width - s(48) - 4), 0};
        DrawTextW(dc,
                  text_.c_str(),
                  static_cast<int>(text_.size()),
                  &text,
                  DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EXPANDTABS | DT_EDITCONTROL);
        SelectObject(dc, previous);
        ReleaseDC(window_, dc);
        const int count = static_cast<int>(ButtonIds().size()),
                  columns = ButtonColumns(width, layout_dpi_);
        const int rows = (count + columns - 1) / columns;
        const int footer = s(48 + rows * 36 + (rows - 1) * 8);
        const int preferred =
            s(56) + std::max(unsaved_ ? s(72) : s(54), static_cast<int>(text.bottom) + s(4)) +
            footer;
        const int height = std::min<int>(
            preferred, std::max(1L, monitor.rcWork.bottom - monitor.rcWork.top - s(20)));
        RECT origin{};
        GetWindowRect(window_, &origin);
        if (center) {
            if (!owner_ || !GetWindowRect(owner_, &origin))
                origin = monitor.rcWork;
            origin.left += (origin.right - origin.left - width) / 2;
            origin.top += (origin.bottom - origin.top - height) / 2;
        }
        const int x = std::clamp(static_cast<int>(origin.left),
                                 static_cast<int>(monitor.rcWork.left),
                                 static_cast<int>(monitor.rcWork.right) - width);
        const int y = std::clamp(static_cast<int>(origin.top),
                                 static_cast<int>(monitor.rcWork.top),
                                 static_cast<int>(monitor.rcWork.bottom) - height);
        placing_ = true;
        SetWindowPos(window_, nullptr, x, y, width, height, SWP_NOACTIVATE | SWP_NOZORDER);
        placing_ = false;
        Layout();
        return true;
    }
    void Choose(int id) {
        choice_ = id == IDCANCEL ? CancelId() : id;
        // 先恢复 owner 再销毁弹窗，避免 Windows 激活其他程序。
        if (owner_was_enabled_ && IsWindow(owner_)) {
            EnableWindow(owner_, TRUE);
            detail::RaiseOwnedWindowGroup(window_);
        }
        DestroyWindow(window_);
    }
    void Layout() {
        if (!layout_dpi_)
            return; // WM_CREATE 后、首次显示前统一测量，避免使用临时尺寸。
        const auto dpi = layout_dpi_;
        const auto s = [dpi](int n) {
            return detail::ScaleForDpi(n, dpi);
        };
        RECT rc{};
        GetClientRect(window_, &rc);
        const int pad = s(24), width = rc.right;
        surface_.ClearElements();
        const auto rect = [&](int l, int t, int r, int b) {
            return detail::UiRect(static_cast<float>(l),
                                  static_cast<float>(t),
                                  static_cast<float>(r),
                                  static_cast<float>(b));
        };
        surface_.Add({.role = detail::UiRole::card, .bounds = rect(0, 0, width, rc.bottom)});
        surface_.Add({.role = detail::UiRole::section_heading,
                      .bounds = rect(pad, s(10), width - s(48), s(40)),
                      .text = title_});
        surface_.Add({.id = IDCANCEL,
                      .role = detail::UiRole::tab_close,
                      .bounds = rect(width - s(42), s(8), width - s(10), s(40)),
                      .icon = detail::UiIcon::close});
        const auto body = GetDlgItem(window_, 10);
        SendMessageW(body, WM_SETFONT, reinterpret_cast<WPARAM>(font_), FALSE);
        const auto ids = ButtonIds();
        const int columns = ButtonColumns(width, dpi),
                  rows = (static_cast<int>(ids.size()) + columns - 1) / columns;
        const int buttons_top = rc.bottom - s(24 + rows * 36 + (rows - 1) * 8);
        const int body_y = s(56);
        const int body_height = std::max(1, buttons_top - s(24) - body_y);
        MoveWindow(body, pad, body_y, width - pad * 2, body_height, TRUE);
        const auto scrollbar = GetDlgItem(window_, 11);
        const auto metrics = BodyMetrics();
        const bool needs_scroll = metrics.maximum > 0;
        if (needs_scroll)
            MoveWindow(body, pad, body_y, width - pad * 2 - s(10), body_height, TRUE);
        MoveWindow(scrollbar, width - pad - s(7), body_y, s(7), body_height, FALSE);
        ShowWindow(scrollbar, needs_scroll ? SW_SHOWNOACTIVATE : SW_HIDE);
        const std::array widths{s(104), s(92), s(124), s(72)};
        const auto button_width = [&](int index) {
            const int available = std::max(1, width - pad * 2);
            return columns == 1 && ids.size() > 1
                       ? available
                       : std::min(available, unsaved_ ? widths[index] : s(88));
        };
        for (int row = 0; row < rows; ++row) {
            const int first = row * columns,
                      last = std::min(first + columns, static_cast<int>(ids.size()));
            int left = width - pad - s(8) * (last - first - 1);
            for (int index = first; index < last; ++index)
                left -= button_width(index);
            for (int index = first; index < last; ++index) {
                const int size = button_width(index);
                MoveWindow(GetDlgItem(window_, ids[index]),
                           left,
                           buttons_top + row * s(44),
                           size,
                           s(36),
                           TRUE);
                left += size + s(8);
            }
        }
        InvalidateRect(window_, nullptr, FALSE);
    }
    struct BodyScroll {
        int maximum{}, position{}, length{1}, thumb_size{1}, thumb_start{};
    };
    int body_drag_offset_{};
    BodyScroll BodyMetrics() const {
        BodyScroll m;
        const auto body = GetDlgItem(window_, 10), bar = GetDlgItem(window_, 11);
        RECT rc{}, track{};
        GetClientRect(body, &rc);
        GetClientRect(bar, &track);
        const auto dc = GetDC(body);
        const auto previous = SelectObject(dc, font_);
        TEXTMETRICW metrics{};
        GetTextMetricsW(dc, &metrics);
        SelectObject(dc, previous);
        ReleaseDC(body, dc);
        const int page = std::max(1L, rc.bottom / std::max(1L, metrics.tmHeight));
        const int total =
            std::max(page, static_cast<int>(SendMessageW(body, EM_GETLINECOUNT, 0, 0)));
        m.maximum = total - page;
        m.position = std::clamp(
            static_cast<int>(SendMessageW(body, EM_GETFIRSTVISIBLELINE, 0, 0)), 0, m.maximum);
        m.length = std::max(1L, track.bottom);
        m.thumb_size =
            std::clamp(MulDiv(m.length, page, total),
                       std::min(m.length, detail::ScaleForDpi(18, detail::WindowDpi(window_))),
                       m.length);
        m.thumb_start = m.maximum > 0 ? MulDiv(m.length - m.thumb_size, m.position, m.maximum) : 0;
        return m;
    }
    static LRESULT CALLBACK
    BodyScrollProc(HWND bar, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR value) {
        auto* self = reinterpret_cast<FilePromptDialog*>(value);
        if (message == WM_PAINT || message == WM_PRINTCLIENT) {
            PAINTSTRUCT paint{};
            const auto dc =
                message == WM_PAINT ? BeginPaint(bar, &paint) : reinterpret_cast<HDC>(wp);
            RECT rc{};
            GetClientRect(bar, &rc);
            FillRect(dc, &rc, detail::PanelThemeBrush());
            const auto m = self->BodyMetrics();
            const auto fill =
                CreateSolidBrush(theme::IsDark() ? RGB(80, 83, 89) : RGB(164, 169, 178));
            const auto old_brush = SelectObject(dc, fill),
                       old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
            RoundRect(dc, 1, m.thumb_start, rc.right - 1, m.thumb_start + m.thumb_size, 5, 5);
            SelectObject(dc, old_pen);
            SelectObject(dc, old_brush);
            DeleteObject(fill);
            if (message == WM_PAINT)
                EndPaint(bar, &paint);
            return 0;
        }
        if (message == WM_ERASEBKGND)
            return 1;
        if (message == WM_LBUTTONDOWN || (message == WM_MOUSEMOVE && GetCapture() == bar)) {
            const auto m = self->BodyMetrics();
            const int y = GET_Y_LPARAM(lp);
            if (message == WM_LBUTTONDOWN) {
                self->body_drag_offset_ = y >= m.thumb_start && y < m.thumb_start + m.thumb_size
                                              ? y - m.thumb_start
                                              : m.thumb_size / 2;
                SetCapture(bar);
            }
            const int target = MulDiv(
                std::clamp(y - self->body_drag_offset_, 0, std::max(0, m.length - m.thumb_size)),
                m.maximum,
                std::max(1, m.length - m.thumb_size));
            SendMessageW(GetDlgItem(self->window_, 10), EM_LINESCROLL, 0, target - m.position);
            InvalidateRect(bar, nullptr, FALSE);
            return 0;
        }
        if (message == WM_LBUTTONUP && GetCapture() == bar) {
            ReleaseCapture();
            return 0;
        }
        if (message == WM_MOUSEWHEEL) {
            SendMessageW(GetDlgItem(self->window_, 10), message, wp, lp);
            return 0;
        }
        if (message == WM_NCDESTROY)
            RemoveWindowSubclass(bar, BodyScrollProc, id);
        return DefSubclassProc(bar, message, wp, lp);
    }
    static LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<FilePromptDialog*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<FilePromptDialog*>(
                reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->window_ = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self)
            return DefWindowProcW(window, message, wp, lp);
        switch (message) {
        case WM_CREATE:
            if (!self->surface_.Initialize(window))
                return -1;
            for (int id : self->ButtonIds()) {
                const auto button =
                    CreateWindowExW(0,
                                    L"BUTTON",
                                    self->unsaved_ ? (id == IDCANCEL ? L"取消" : titles[id - 100])
                                    : id == IDYES  ? L"是"
                                    : id == IDNO   ? L"否"
                                                   : L"确定",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                    0,
                                    0,
                                    0,
                                    0,
                                    window,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                    GetModuleHandleW(nullptr),
                                    nullptr);
                if (!button)
                    return -1;
                detail::ApplySelfDrawnTheme(button);
            }
            {
                const auto body = CreateWindowExW(0,
                                                  L"EDIT",
                                                  self->text_.c_str(),
                                                  WS_CHILD | WS_VISIBLE | ES_MULTILINE |
                                                      ES_READONLY | ES_AUTOVSCROLL,
                                                  0,
                                                  0,
                                                  0,
                                                  0,
                                                  window,
                                                  reinterpret_cast<HMENU>(10),
                                                  GetModuleHandleW(nullptr),
                                                  nullptr);
                if (!body)
                    return -1;
                detail::ApplySelfDrawnTheme(body);
                const auto bar = CreateWindowExW(0,
                                                 L"STATIC",
                                                 L"",
                                                 WS_CHILD,
                                                 0,
                                                 0,
                                                 0,
                                                 0,
                                                 window,
                                                 reinterpret_cast<HMENU>(11),
                                                 GetModuleHandleW(nullptr),
                                                 nullptr);
                if (!bar)
                    return -1;
                SetWindowSubclass(bar, BodyScrollProc, 1, reinterpret_cast<DWORD_PTR>(self));
            }
            return 0;
        case WM_COMMAND:
            if (HIWORD(wp) == BN_CLICKED)
                self->Choose(LOWORD(wp));
            else if (HIWORD(wp) == EN_VSCROLL)
                InvalidateRect(GetDlgItem(window, 11), nullptr, FALSE);
            return 0;
        case WM_CLOSE:
            self->Choose(self->CancelId());
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
            SetTextColor(reinterpret_cast<HDC>(wp),
                         self->unsaved_ ? theme::kMutedTextColor : theme::kTextColor);
            SetBkColor(reinterpret_cast<HDC>(wp), theme::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        case WM_NCDESTROY:
            self->window_ = nullptr;
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            break;
        case WM_SIZE:
            self->surface_.Resize(LOWORD(lp), HIWORD(lp));
            if (!self->placing_)
                self->Layout();
            return 0;
        case WM_DPICHANGED: {
            const auto* bounds = reinterpret_cast<RECT*>(lp);
            self->placing_ = true;
            SetWindowPos(window,
                         nullptr,
                         bounds->left,
                         bounds->top,
                         bounds->right - bounds->left,
                         bounds->bottom - bounds->top,
                         SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW);
            self->placing_ = false;
            self->surface_.DpiChanged();
            self->FitToWorkArea(HIWORD(wp), false);
            return 0;
        }
        case WM_PAINT:
            self->surface_.Paint(detail::UiColor(theme::kPanelColor));
            return 0;
        case WM_PRINTCLIENT: {
            RECT rc{};
            GetClientRect(window, &rc);
            self->surface_.PaintTo(
                reinterpret_cast<HDC>(wp), rc, detail::UiColor(theme::kPanelColor));
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEMOVE:
            self->surface_.PointerMove({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
            return 0;
        case WM_MOUSELEAVE:
            self->surface_.PointerLeave();
            return 0;
        case WM_LBUTTONDOWN:
            self->surface_.PointerDown({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
            return 0;
        case WM_LBUTTONUP:
            if (auto id = self->surface_.PointerUp({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}))
                self->Choose(*id);
            return 0;
        case WM_NCHITTEST: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(window, &pt);
            RECT rc{};
            GetClientRect(window, &rc);
            if (pt.y < detail::ScaleForDpi(40, detail::WindowDpi(window)) &&
                pt.x < rc.right - detail::ScaleForDpi(48, detail::WindowDpi(window)))
                return HTCAPTION;
            break;
        }
        case WM_DRAWITEM: {
            const auto* draw = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (draw && draw->CtlType == ODT_BUTTON) {
                detail::DrawSelfDrawnButton(*draw, draw->CtlID == 100);
                if (draw->itemState & ODS_FOCUS) {
                    const auto pen = CreatePen(PS_SOLID, 1, theme::kAccentColor);
                    const auto previous_pen = SelectObject(draw->hDC, pen);
                    const auto previous_brush = SelectObject(draw->hDC, GetStockObject(NULL_BRUSH));
                    RoundRect(draw->hDC,
                              draw->rcItem.left,
                              draw->rcItem.top,
                              draw->rcItem.right - 1,
                              draw->rcItem.bottom - 1,
                              7,
                              7);
                    SelectObject(draw->hDC, previous_pen);
                    SelectObject(draw->hDC, previous_brush);
                    DeleteObject(pen);
                }
                return TRUE;
            }
            break;
        }
        }
        return DefWindowProcW(window, message, wp, lp);
    }
};

class PermissionDialog final {
public:
    PermissionDialog(HWND owner,
                     std::wstring item_name,
                     const std::uint32_t permissions,
                     const bool directory)
        : owner_(detail::RootWindowForModalOwner(owner)), item_name_(std::move(item_name)),
          initial_permissions_(permissions & 0777U), directory_(directory) {}

    std::optional<PermissionDialogResult> Run() {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = &WindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = detail::PanelThemeBrush();
        wc.lpszClassName = kClassName;
        const ATOM atom = RegisterClassExW(&wc);
        if (atom == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return std::nullopt;
        }

        const UINT dpi = detail::WindowDpi(owner_);
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromWindow(owner_, MONITOR_DEFAULTTONEAREST), &monitor);
        const int width = std::min(detail::ScaleForDpi(520, dpi),
                                   int(monitor.rcWork.right - monitor.rcWork.left));
        const int height = std::min(detail::ScaleForDpi(430, dpi),
                                    int(monitor.rcWork.bottom - monitor.rcWork.top));
        RECT owner_rect{};
        GetWindowRect(owner_, &owner_rect);
        const int x =
            std::clamp(int(owner_rect.left + (owner_rect.right - owner_rect.left - width) / 2),
                       int(monitor.rcWork.left),
                       int(monitor.rcWork.right) - width);
        const int y =
            std::clamp(int(owner_rect.top + (owner_rect.bottom - owner_rect.top - height) / 2),
                       int(monitor.rcWork.top),
                       int(monitor.rcWork.bottom) - height);
        window_ = CreateWindowExW(WS_EX_DLGMODALFRAME,
                                  kClassName,
                                  L"更改权限",
                                  WS_POPUP | WS_CAPTION | WS_SYSMENU,
                                  x,
                                  y,
                                  width,
                                  height,
                                  owner_,
                                  nullptr,
                                  GetModuleHandleW(nullptr),
                                  this);
        if (!window_)
            return std::nullopt;

        detail::ApplyPopupWindowTheme(window_);
        EnableWindow(owner_, FALSE);
        ShowWindow(window_, SW_SHOW);
        UpdateWindow(window_);

        MSG message{};
        while (!done_ && GetMessageW(&message, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(window_, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        EnableWindow(owner_, TRUE);
        detail::ActivateModalOwner(owner_);
        if (font_)
            DeleteObject(font_);
        return accepted_ ? std::optional<PermissionDialogResult>(result_) : std::nullopt;
    }

private:
    static constexpr wchar_t kClassName[] = L"SLink.PermissionDialog";

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<PermissionDialog*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            self = static_cast<PermissionDialog*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->window_ = window;
        }
        if (!self)
            return DefWindowProcW(window, message, wparam, lparam);

        switch (message) {
        case WM_ACTIVATE:
            if (LOWORD(wparam) != WA_INACTIVE) {
                detail::RaiseOwnedWindowGroup(window);
            }
            return 0;
        case WM_CREATE:
            self->CreateControls();
            return 0;
        case WM_COMMAND:
            self->OnCommand(LOWORD(wparam), HIWORD(wparam));
            return 0;
        case WM_DRAWITEM: {
            const auto* draw = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
            if (draw && detail::DrawSelfDrawnButton(*draw,
                                                    draw->CtlID == IDOK,
                                                    IsPermissionCheckbox(draw->CtlID) ||
                                                        draw->CtlID == kRecursiveId)) {
                return TRUE;
            }
            break;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            self->PaintGroups(BeginPaint(window, &paint));
            EndPaint(window, &paint);
            return 0;
        }
        case WM_PRINTCLIENT:
            self->PaintGroups(reinterpret_cast<HDC>(wparam));
            return 0;
        case WM_SIZE:
            self->Layout();
            return 0;
        case WM_DPICHANGED: {
            const auto* bounds = reinterpret_cast<RECT*>(lparam);
            SetWindowPos(window,
                         nullptr,
                         bounds->left,
                         bounds->top,
                         bounds->right - bounds->left,
                         bounds->bottom - bounds->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            self->RefreshFont(HIWORD(wparam));
            self->Layout();
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            const HDC dc = reinterpret_cast<HDC>(wparam);
            SetTextColor(dc,
                         reinterpret_cast<HWND>(lparam) == self->note_ ? theme::kMutedTextColor
                                                                       : detail::kTextColor);
            SetBkColor(dc, detail::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        }
        case WM_CTLCOLOREDIT: {
            const HDC dc = reinterpret_cast<HDC>(wparam);
            SetTextColor(dc, detail::kTextColor);
            SetBkColor(dc, detail::kPanelAltColor);
            return reinterpret_cast<LRESULT>(detail::PanelAltThemeBrush());
        }
        case WM_CLOSE:
            self->Cancel();
            return 0;
        case WM_DESTROY:
            self->done_ = true;
            self->window_ = nullptr;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    void CreateControls() {
        const UINT dpi = detail::WindowDpi(window_);
        layout_dpi_ = dpi;
        const auto s = [dpi](const int value) {
            return detail::ScaleForDpi(value, dpi);
        };
        font_ = ChildFont(dpi);

        mode_label_ = MakeStatic(L"权限模式", 24, 20, 180, 36);
        permission_edit_ = CreateWindowExW(
            0,
            L"EDIT",
            L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_CENTER | ES_MULTILINE | ES_NUMBER,
            s(350),
            s(18),
            s(100),
            s(25),
            window_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPermissionEditId)),
            GetModuleHandleW(nullptr),
            nullptr);
        SendMessageW(permission_edit_, EM_SETLIMITTEXT, 4, 0);

        constexpr std::array<const wchar_t*, 3> headings{L"所有者", L"组", L"其他"};
        constexpr std::array<const wchar_t*, 3> labels{L"读取", L"写入", L"执行"};
        for (std::size_t group = 0; group < 3; ++group) {
            const int x = 20 + static_cast<int>(group) * 150;
            headings_[group] = MakeStatic(headings[group], x + 10, 59, 90, 22);
            for (std::size_t access = 0; access < 3; ++access) {
                const std::size_t index = group * 3 + access;
                checks_[index] = MakeCheckbox(labels[access],
                                              kPermissionCheckBase + static_cast<int>(index),
                                              x + 14,
                                              84 + static_cast<int>(access) * 36,
                                              105,
                                              26);
            }
        }

        recursive_ = MakeCheckbox(L"包含子目录", kRecursiveId, 20, 213, 170, 28);
        EnableWindow(recursive_, directory_ ? TRUE : FALSE);
        note_ = MakeStatic(L"仅适用于支持 UNIX 权限的远端文件系统。", 24, 292, 410, 32);
        ok_ = MakeButton(L"确定", IDOK, 270, 292, 88, 32);
        MakeButton(L"取消", IDCANCEL, 368, 292, 88, 32);

        EnumChildWindows(
            window_,
            [](HWND child, LPARAM value) -> BOOL {
                detail::ApplySelfDrawnTheme(child);
                SetFont(child, reinterpret_cast<HFONT>(value));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(font_));

        RECT edit_client{};
        GetClientRect(permission_edit_, &edit_client);
        const HDC edit_dc = GetDC(permission_edit_);
        if (edit_dc) {
            const HGDIOBJ previous = SelectObject(edit_dc, font_);
            TEXTMETRICW metrics{};
            GetTextMetricsW(edit_dc, &metrics);
            if (previous)
                SelectObject(edit_dc, previous);
            ReleaseDC(permission_edit_, edit_dc);
            const int text_height = metrics.tmHeight;
            const int top = std::max(0, (static_cast<int>(edit_client.bottom) - text_height) / 2);
            RECT formatting{edit_client.left + s(2),
                            top,
                            edit_client.right - s(2),
                            std::min<int>(edit_client.bottom, top + text_height + s(1))};
            SendMessageW(permission_edit_, EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&formatting));
        }

        updating_ = true;
        wchar_t mode[8]{};
        swprintf_s(mode, L"%03o", initial_permissions_);
        SetWindowTextW(permission_edit_, mode);
        UpdateChecks(initial_permissions_);
        updating_ = false;
        SendMessageW(permission_edit_, EM_SETSEL, 0, -1);
        SetFocus(permission_edit_);
        Layout();
    }

    void RefreshFont(UINT dpi) {
        const auto replacement = ChildFont(dpi);
        if (!replacement)
            return;
        EnumChildWindows(
            window_,
            [](HWND child, LPARAM font) -> BOOL {
                SetFont(child, reinterpret_cast<HFONT>(font));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(replacement));
        if (font_)
            DeleteObject(font_);
        font_ = replacement;
        layout_dpi_ = dpi;
    }

    void Layout() {
        if (!permission_edit_)
            return;
        const auto s = [this](int value) {
            return detail::ScaleForDpi(value,
                                       layout_dpi_ ? layout_dpi_ : detail::WindowDpi(window_));
        };
        RECT rc{};
        GetClientRect(window_, &rc);
        const int pad = s(24), gap = s(12), footer = rc.bottom - pad - s(36);
        const int column = std::max(1, (int(rc.right) - pad * 2 - gap * 2) / 3);
        group_top_ = s(72);
        group_bottom_ = std::max(group_top_ + s(104), std::min(s(236), footer - s(84)));
        const int row_height =
            std::max(s(20), std::min(s(28), (group_bottom_ - group_top_ - s(36)) / 3));
        const int row_pitch = std::max(row_height, (group_bottom_ - group_top_ - s(44)) / 3);
        MoveWindow(
            mode_label_, pad, s(20), std::max(1, int(rc.right) - pad * 2 - s(120)), s(36), TRUE);
        MoveWindow(permission_edit_, rc.right - pad - s(96), s(27), s(88), s(22), TRUE);
        RECT edit_client{};
        GetClientRect(permission_edit_, &edit_client);
        const auto dc = GetDC(permission_edit_);
        if (dc) {
            const auto previous = SelectObject(dc, font_);
            TEXTMETRICW metrics{};
            GetTextMetricsW(dc, &metrics);
            SelectObject(dc, previous);
            ReleaseDC(permission_edit_, dc);
            const int top = std::max(0, (int(edit_client.bottom) - int(metrics.tmHeight)) / 2);
            RECT format{s(2), top, edit_client.right - s(2), top + metrics.tmHeight};
            SendMessageW(permission_edit_, EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&format));
        }
        for (std::size_t group = 0; group < 3; ++group) {
            const int left = pad + int(group) * (column + gap);
            MoveWindow(headings_[group],
                       left + s(12),
                       group_top_ + s(8),
                       std::max(1, column - s(24)),
                       s(24),
                       TRUE);
            for (std::size_t access = 0; access < 3; ++access)
                MoveWindow(checks_[group * 3 + access],
                           left + s(12),
                           group_top_ + s(32) + int(access) * row_pitch,
                           std::max(1, column - s(24)),
                           row_height,
                           TRUE);
        }
        MoveWindow(recursive_, pad, group_bottom_ + s(12), rc.right - pad * 2, s(24), TRUE);
        MoveWindow(note_, pad, group_bottom_ + s(44), rc.right - pad * 2, s(28), TRUE);
        MoveWindow(ok_, rc.right - pad - s(184), footer, s(88), s(36), TRUE);
        MoveWindow(
            GetDlgItem(window_, IDCANCEL), rc.right - pad - s(88), footer, s(88), s(36), TRUE);
        InvalidateRect(window_, nullptr, FALSE);
    }

    HWND MakeStatic(
        const wchar_t* text, const int x, const int y, const int width, const int height) const {
        const UINT dpi = layout_dpi_ ? layout_dpi_ : detail::WindowDpi(window_);
        return CreateWindowExW(0,
                               L"STATIC",
                               text,
                               WS_CHILD | WS_VISIBLE | SS_LEFT,
                               detail::ScaleForDpi(x, dpi),
                               detail::ScaleForDpi(y, dpi),
                               detail::ScaleForDpi(width, dpi),
                               detail::ScaleForDpi(height, dpi),
                               window_,
                               nullptr,
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    HWND MakeButton(const wchar_t* text,
                    const int id,
                    const int x,
                    const int y,
                    const int width,
                    const int height) const {
        const UINT dpi = detail::WindowDpi(window_);
        return CreateWindowExW(0,
                               L"BUTTON",
                               text,
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                               detail::ScaleForDpi(x, dpi),
                               detail::ScaleForDpi(y, dpi),
                               detail::ScaleForDpi(width, dpi),
                               detail::ScaleForDpi(height, dpi),
                               window_,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    HWND MakeCheckbox(const wchar_t* text,
                      const int id,
                      const int x,
                      const int y,
                      const int width,
                      const int height) const {
        return MakeButton(text, id, x, y, width, height);
    }

    void PaintGroups(HDC dc) const {
        const UINT dpi = layout_dpi_ ? layout_dpi_ : detail::WindowDpi(window_);
        const auto s = [dpi](const int value) {
            return detail::ScaleForDpi(value, dpi);
        };
        RECT rc{};
        GetClientRect(window_, &rc);
        FillRect(dc, &rc, detail::PanelThemeBrush());
        const HPEN pen = CreatePen(PS_SOLID, 1, detail::kBorderColor);
        const HGDIOBJ old_pen = SelectObject(dc, pen);
        const HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        SelectObject(dc, detail::PanelAltThemeBrush());
        RoundRect(dc, rc.right - s(128), s(20), rc.right - s(24), s(56), s(8), s(8));
        SelectObject(dc, GetStockObject(NULL_BRUSH));
        const int column = std::max(1, (int(rc.right) - s(48) - s(24)) / 3);
        for (int group = 0; group < 3; ++group) {
            const int x = s(24) + group * (column + s(12));
            RoundRect(dc, x, group_top_, x + column, group_bottom_, s(12), s(12));
        }
        SelectObject(dc, old_brush);
        SelectObject(dc, old_pen);
        DeleteObject(pen);
    }

    void OnCommand(const int id, const int notification) {
        if (id == kPermissionEditId && notification == EN_CHANGE) {
            if (!updating_)
                SyncChecksFromEdit();
            return;
        }
        if ((IsPermissionCheckbox(id) || id == kRecursiveId) && notification == BN_CLICKED) {
            HWND control = id == kRecursiveId
                               ? recursive_
                               : checks_[static_cast<std::size_t>(id - kPermissionCheckBase)];
            detail::SetSelfDrawnCheckboxChecked(control,
                                                !detail::SelfDrawnCheckboxChecked(control));
            if (id != kRecursiveId)
                SyncEditFromChecks();
            return;
        }
        if (id == IDOK && notification == BN_CLICKED) {
            Accept();
            return;
        }
        if (id == IDCANCEL && notification == BN_CLICKED) {
            Cancel();
        }
    }

    std::optional<std::uint32_t> ParsedMode() const {
        wchar_t text[8]{};
        GetWindowTextW(permission_edit_, text, static_cast<int>(std::size(text)));
        std::wstring_view value(text);
        if (value.size() == 4 && value.front() == L'0') {
            value.remove_prefix(1);
        }
        if (value.size() != 3)
            return std::nullopt;
        std::uint32_t mode = 0;
        for (const wchar_t digit : value) {
            if (digit < L'0' || digit > L'7')
                return std::nullopt;
            mode = (mode << 3U) | static_cast<std::uint32_t>(digit - L'0');
        }
        return mode;
    }

    void UpdateChecks(const std::uint32_t mode) {
        for (std::size_t index = 0; index < checks_.size(); ++index) {
            detail::SetSelfDrawnCheckboxChecked(checks_[index],
                                                (mode & kPermissionBits[index]) != 0);
        }
    }

    void SyncChecksFromEdit() {
        const auto mode = ParsedMode();
        EnableWindow(ok_, mode ? TRUE : FALSE);
        if (mode)
            UpdateChecks(*mode);
    }

    void SyncEditFromChecks() {
        std::uint32_t mode = 0;
        for (std::size_t index = 0; index < checks_.size(); ++index) {
            if (detail::SelfDrawnCheckboxChecked(checks_[index])) {
                mode |= kPermissionBits[index];
            }
        }
        wchar_t text[8]{};
        swprintf_s(text, L"%03o", mode);
        updating_ = true;
        SetWindowTextW(permission_edit_, text);
        updating_ = false;
        EnableWindow(ok_, TRUE);
    }

    void Accept() {
        const auto mode = ParsedMode();
        if (!mode) {
            MessageBeep(MB_ICONWARNING);
            SetFocus(permission_edit_);
            SendMessageW(permission_edit_, EM_SETSEL, 0, -1);
            return;
        }
        result_.permissions = *mode;
        result_.recursive = directory_ && detail::SelfDrawnCheckboxChecked(recursive_);
        accepted_ = true;
        detail::PrepareModalWindowClose(window_);
        DestroyWindow(window_);
    }

    void Cancel() {
        accepted_ = false;
        detail::PrepareModalWindowClose(window_);
        DestroyWindow(window_);
    }

    HWND owner_{};
    HWND window_{};
    HWND permission_edit_{};
    HWND recursive_{};
    HWND ok_{};
    HWND mode_label_{}, note_{};
    std::array<HWND, 3> headings_{};
    int group_top_{}, group_bottom_{};
    UINT layout_dpi_{};
    std::array<HWND, 9> checks_{};
    HFONT font_{};
    std::wstring item_name_;
    std::uint32_t initial_permissions_{};
    bool directory_{};
    bool updating_{};
    bool accepted_{};
    bool done_{};
    PermissionDialogResult result_{};
};

// 重命名和认证输入复用同一主题输入外壳；只有文件名模式执行文件名校验。
class RenameDialog final {
public:
    RenameDialog(HWND owner, std::wstring current_name, bool local_path)
        : owner_(detail::RootWindowForModalOwner(owner)), current_name_(std::move(current_name)),
          local_path_(local_path) {}
    RenameDialog(HWND owner,
                 std::wstring title,
                 std::wstring prompt,
                 bool password,
                 std::wstring_view initial_value,
                 std::function<bool()> cancelled)
        : owner_(detail::RootWindowForModalOwner(owner)), current_name_(initial_value),
          title_(std::move(title)), prompt_(std::move(prompt)), credential_(true),
          password_(password), cancelled_(std::move(cancelled)) {}
    ~RenameDialog() {
        if (window_) {
            if (edit_)
                SetWindowTextW(edit_, L"");
            DestroyWindow(window_);
        }
        Wipe(current_name_);
        Wipe(result_);
        if (font_)
            DeleteObject(font_);
    }

    std::optional<std::wstring> Run() {
        if (ShouldCancel())
            return std::nullopt;
        std::optional<storage::SensitiveOperationScope> sensitive;
        if (credential_)
            sensitive.emplace();
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = WindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = credential_ ? L"SLink.CredentialPrompt" : L"SLink.RenameDialog";
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return std::nullopt;
        const auto dpi = owner_ && IsWindow(owner_) ? detail::WindowDpi(owner_) : 96U;
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(owner_, MONITOR_DEFAULTTONEAREST), &monitor))
            return std::nullopt;
        RECT anchor{};
        if (!owner_ || !GetWindowRect(owner_, &anchor))
            anchor = monitor.rcWork;
        const int width = std::min(detail::ScaleForDpi(520, dpi),
                                   int(monitor.rcWork.right - monitor.rcWork.left));
        const int height = std::min(detail::ScaleForDpi(240, dpi),
                                    int(monitor.rcWork.bottom - monitor.rcWork.top));
        const int x = std::clamp(int((anchor.left + anchor.right - width) / 2),
                                 int(monitor.rcWork.left),
                                 int(monitor.rcWork.right) - width);
        const int y = std::clamp(int((anchor.top + anchor.bottom - height) / 2),
                                 int(monitor.rcWork.top),
                                 int(monitor.rcWork.bottom) - height);
        window_ = CreateWindowExW(0,
                                  wc.lpszClassName,
                                  title_.c_str(),
                                  WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                  x,
                                  y,
                                  width,
                                  height,
                                  owner_,
                                  nullptr,
                                  wc.hInstance,
                                  this);
        if (!window_ || !Fit(true))
            return std::nullopt;
        detail::ApplyPopupWindowTheme(window_);
        if (cancelled_ && !SetTimer(window_, 1, 50, nullptr))
            return std::nullopt;
        const HWND previous_focus = GetFocus();
        const bool owner_enabled = owner_ && IsWindowEnabled(owner_);
        if (owner_enabled)
            EnableWindow(owner_, FALSE);
        ShowWindow(window_, SW_SHOW);
        SetFocus(edit_);
        const auto dot = credential_ ? std::wstring::npos : current_name_.find_last_of(L'.');
        SendMessageW(edit_,
                     EM_SETSEL,
                     0,
                     dot != std::wstring::npos && dot != 0 ? static_cast<LPARAM>(dot) : -1);
        UpdateWindow(window_);
        MSG message{};
        while (window_) {
            const int read = GetMessageW(&message, nullptr, 0, 0);
            if (read <= 0) {
                if (read == 0)
                    PostQuitMessage(static_cast<int>(message.wParam));
                break;
            }
            if (message.message == WM_KEYDOWN &&
                (message.hwnd == window_ || IsChild(window_, message.hwnd)) &&
                (message.wParam == VK_ESCAPE || message.wParam == VK_RETURN)) {
                if (message.wParam == VK_ESCAPE || message.hwnd == GetDlgItem(window_, IDCANCEL))
                    Cancel();
                else
                    Accept();
                continue;
            }
            if (!IsDialogMessageW(window_, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        if (window_) {
            SetWindowTextW(edit_, L"");
            DestroyWindow(window_);
        }
        if (owner_enabled && IsWindow(owner_)) {
            EnableWindow(owner_, TRUE);
            detail::ActivateModalOwner(owner_);
            if (IsWindow(previous_focus))
                SetFocus(previous_focus);
        }
        // 返回副本后本对象析构会擦除内部明文；避免短字符串 move 留下不可见的 SSO 副本。
        return accepted_ ? std::optional<std::wstring>(result_) : std::nullopt;
    }

private:
    static constexpr int kEditId = 5201;
    static void Wipe(std::wstring& text) noexcept {
        if (!text.empty())
            SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
        text.clear();
    }
    bool ShouldCancel() const noexcept {
        try {
            return cancelled_ && cancelled_();
        } catch (...) {
            return true;
        }
    }
    bool Fonts(UINT dpi) {
        if (dpi_ == dpi && font_)
            return true;
        const auto replacement = ChildFont(dpi);
        if (!replacement)
            return false;
        for (const auto id : {kEditId, 5202, 5203, IDOK, IDCANCEL})
            SetFont(GetDlgItem(window_, id), replacement);
        if (font_)
            DeleteObject(font_);
        font_ = replacement;
        dpi_ = dpi;
        return true;
    }
    bool Fit(bool center, UINT requested_dpi = 0) {
        if (!window_ || !Fonts(requested_dpi ? requested_dpi : detail::WindowDpi(window_)))
            return false;
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST), &monitor))
            return false;
        const auto s = [this](int value) {
            return detail::ScaleForDpi(value, dpi_);
        };
        const int width = std::min(s(520), int(monitor.rcWork.right - monitor.rcWork.left));
        const auto dc = GetDC(window_);
        if (!dc)
            return false;
        const auto previous = SelectObject(dc, font_);
        RECT measured{0, 0, std::max(1, width - s(48)), 0};
        DrawTextW(dc,
                  prompt_.c_str(),
                  -1,
                  &measured,
                  DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
        SelectObject(dc, previous);
        ReleaseDC(window_, dc);
        const int measured_height =
            s(credential_ ? 188 : 204) + std::max(s(24), int(measured.bottom));
        // 长认证说明在正文内滚动，不把一次性输入窗口扩成接近全屏的长面板。
        const int preferred_height =
            credential_ ? std::min(measured_height, s(460)) : measured_height;
        const int height = std::min(
            preferred_height, std::max(1, int(monitor.rcWork.bottom - monitor.rcWork.top) - s(24)));
        RECT anchor{};
        if (!GetWindowRect(center && owner_ ? owner_ : window_, &anchor))
            anchor = monitor.rcWork;
        const int left = center ? (anchor.left + anchor.right - width) / 2 : anchor.left;
        const int top = center ? (anchor.top + anchor.bottom - height) / 2 : anchor.top;
        placing_ = true;
        SetWindowPos(window_,
                     nullptr,
                     std::clamp(left, int(monitor.rcWork.left), int(monitor.rcWork.right) - width),
                     std::clamp(top, int(monitor.rcWork.top), int(monitor.rcWork.bottom) - height),
                     width,
                     height,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        placing_ = false;
        Layout();
        return true;
    }
    void Layout() {
        if (!window_ || !dpi_)
            return;
        RECT rc{};
        GetClientRect(window_, &rc);
        const auto s = [this](int value) {
            return detail::ScaleForDpi(value, dpi_);
        };
        const int pad = s(24), footer = rc.bottom - pad - s(36);
        const int input_top = footer - s(credential_ ? 64 : 80);
        const int prompt_height = std::max(s(24), input_top - s(68));
        MoveWindow(GetDlgItem(window_, 5202), pad, s(56), rc.right - pad * 2, prompt_height, TRUE);
        MoveWindow(edit_, pad + s(12), input_top + s(7), rc.right - pad * 2 - s(24), s(26), TRUE);
        MoveWindow(error_, pad, input_top + s(46), rc.right - pad * 2, s(26), TRUE);
        ShowWindow(error_, credential_ ? SW_HIDE : SW_SHOWNOACTIVATE);
        MoveWindow(GetDlgItem(window_, IDOK), rc.right - pad - s(184), footer, s(88), s(36), TRUE);
        MoveWindow(
            GetDlgItem(window_, IDCANCEL), rc.right - pad - s(88), footer, s(88), s(36), TRUE);
        const auto rect = [](int left, int top, int right, int bottom) {
            return detail::UiRect(float(left), float(top), float(right), float(bottom));
        };
        surface_.ClearElements();
        surface_.Add({.role = detail::UiRole::card, .bounds = rect(0, 0, rc.right, rc.bottom)});
        surface_.Add({.role = detail::UiRole::section_heading,
                      .bounds = rect(pad, s(8), rc.right - s(52), s(42)),
                      .text = title_});
        surface_.Add({.id = IDCANCEL,
                      .role = detail::UiRole::tab_close,
                      .bounds = rect(rc.right - s(42), s(8), rc.right - s(10), s(40)),
                      .icon = detail::UiIcon::close});
        surface_.Add({.role = detail::UiRole::input_field,
                      .bounds = rect(pad, input_top, rc.right - pad, input_top + s(40)),
                      .outlined = true});
        InvalidateRect(window_, nullptr, FALSE);
    }
    bool CreateControls() {
        if (!surface_.Initialize(window_))
            return false;
        const auto instance = GetModuleHandleW(nullptr);
        const auto child = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
            return CreateWindowExW(0,
                                   cls,
                                   text,
                                   WS_CHILD | WS_VISIBLE | style,
                                   0,
                                   0,
                                   0,
                                   0,
                                   window_,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                   instance,
                                   nullptr);
        };
        // 提示保留完整文本并可滚动/选择，不用省略号丢掉主机密钥或 MFA 的关键内容。
        const HWND label = child(L"EDIT",
                                 prompt_.c_str(),
                                 ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_TABSTOP,
                                 5202);
        edit_ = child(L"EDIT",
                      current_name_.c_str(),
                      WS_TABSTOP | ES_AUTOHSCROLL | (password_ ? ES_PASSWORD : 0),
                      kEditId);
        error_ = child(L"STATIC", L"", SS_LEFT, 5203);
        const HWND ok = child(L"BUTTON", L"确定", WS_TABSTOP | BS_OWNERDRAW, IDOK);
        const HWND cancel = child(L"BUTTON", L"取消", WS_TABSTOP | BS_OWNERDRAW, IDCANCEL);
        if (!label || !edit_ || !error_ || !ok || !cancel)
            return false;
        for (const auto control : {label, edit_, error_, ok, cancel})
            detail::ApplySelfDrawnTheme(control);
        SendMessageW(edit_, EM_SETLIMITTEXT, credential_ ? 16 * 1024 : 255, 0);
        return true;
    }
    std::wstring Validate(std::wstring_view value) const {
        if (credential_)
            return {};
        if (value.empty())
            return L"名称不能为空";
        if (value == L"." || value == L"..")
            return L"不能使用此名称";
        if (value.find_first_of(L"/\\") != value.npos)
            return L"名称不能包含 / 或 \\";
        if (local_path_) {
            if (value.find_first_of(L"<>:\"|?*") != value.npos)
                return L"本地名称包含 Windows 不允许的字符";
            if (value.back() == L'.' || value.back() == L' ')
                return L"本地名称不能以句点或空格结尾";
        }
        return {};
    }
    void Accept() {
        if (ShouldCancel()) {
            Cancel();
            return;
        }
        const int length =
            std::clamp(GetWindowTextLengthW(edit_), 0, credential_ ? 16 * 1024 : 255);
        result_.assign(static_cast<std::size_t>(length) + 1, L'\0');
        const int copied = GetWindowTextW(edit_, result_.data(), length + 1);
        result_.resize(static_cast<std::size_t>(std::max(0, copied)));
        const auto error = Validate(result_);
        if (!error.empty()) {
            SetWindowTextW(error_, error.c_str());
            Wipe(result_);
            MessageBeep(MB_ICONWARNING);
            SetFocus(edit_);
            return;
        }
        accepted_ = true;
        SetWindowTextW(edit_, L"");
        detail::PrepareModalWindowClose(window_);
        DestroyWindow(window_);
    }
    void Cancel() {
        accepted_ = false;
        SetWindowTextW(edit_, L"");
        detail::PrepareModalWindowClose(window_);
        DestroyWindow(window_);
    }
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<RenameDialog*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<RenameDialog*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->window_ = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self)
            return DefWindowProcW(window, message, wp, lp);
        switch (message) {
        case WM_CREATE:
            return self->CreateControls() ? 0 : -1;
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK && HIWORD(wp) == BN_CLICKED)
                self->Accept();
            else if (LOWORD(wp) == IDCANCEL && HIWORD(wp) == BN_CLICKED)
                self->Cancel();
            else if (LOWORD(wp) == kEditId && HIWORD(wp) == EN_CHANGE)
                SetWindowTextW(self->error_, L"");
            return 0;
        case WM_TIMER:
            if (wp == 1 && self->ShouldCancel())
                self->Cancel();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) != WA_INACTIVE)
                detail::RaiseOwnedWindowGroup(window);
            return 0;
        case WM_CLOSE:
            self->Cancel();
            return 0;
        case WM_NCDESTROY:
            self->window_ = nullptr;
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            break;
        case WM_SIZE:
            self->surface_.Resize(LOWORD(lp), HIWORD(lp));
            if (!self->placing_)
                self->Layout();
            return 0;
        case WM_DPICHANGED: {
            const auto* rc = reinterpret_cast<RECT*>(lp);
            SetWindowPos(window,
                         nullptr,
                         rc->left,
                         rc->top,
                         rc->right - rc->left,
                         rc->bottom - rc->top,
                         SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW);
            self->surface_.DpiChanged();
            self->Fit(false, HIWORD(wp));
            return 0;
        }
        case WM_PAINT:
            self->surface_.Paint(detail::UiColor(theme::kPanelColor));
            return 0;
        case WM_PRINTCLIENT: {
            RECT rc{};
            GetClientRect(window, &rc);
            self->surface_.PaintTo(
                reinterpret_cast<HDC>(wp), rc, detail::UiColor(theme::kPanelColor));
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT: {
            const auto dc = reinterpret_cast<HDC>(wp);
            const auto control = reinterpret_cast<HWND>(lp);
            SetTextColor(dc, control == self->error_ ? RGB(232, 93, 93) : theme::kTextColor);
            SetBkColor(dc, control == self->edit_ ? theme::kWindowColor : theme::kPanelColor);
            return reinterpret_cast<LRESULT>(control == self->edit_ ? detail::WindowThemeBrush()
                                                                    : detail::PanelThemeBrush());
        }
        case WM_DRAWITEM:
            if (const auto draw = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
                draw && detail::DrawSelfDrawnButton(*draw, draw->CtlID == IDOK))
                return TRUE;
            break;
        case WM_MOUSEMOVE:
            self->surface_.PointerMove({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
            return 0;
        case WM_MOUSELEAVE:
            self->surface_.PointerLeave();
            return 0;
        case WM_LBUTTONDOWN:
            self->surface_.PointerDown({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
            return 0;
        case WM_LBUTTONUP:
            if (self->surface_.PointerUp({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}))
                self->Cancel();
            return 0;
        case WM_NCHITTEST: {
            POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(window, &point);
            RECT rc{};
            GetClientRect(window, &rc);
            if (point.y < detail::ScaleForDpi(44, detail::WindowDpi(window)) &&
                point.x < rc.right - detail::ScaleForDpi(48, detail::WindowDpi(window)))
                return HTCAPTION;
            break;
        }
        }
        return DefWindowProcW(window, message, wp, lp);
    }

    HWND owner_{}, window_{}, edit_{}, error_{};
    HFONT font_{};
    detail::UiSurface surface_;
    std::wstring current_name_, result_;
    std::wstring title_{L"重命名"}, prompt_{L"新名称"};
    bool local_path_{}, credential_{}, password_{}, accepted_{}, placing_{};
    UINT dpi_{};
    std::function<bool()> cancelled_;
};

} // namespace

std::optional<std::wstring> ShowCredentialPrompt(HWND owner,
                                                 std::wstring title,
                                                 std::wstring prompt,
                                                 bool password,
                                                 std::wstring initial_value,
                                                 std::function<bool()> cancelled) {
    struct InitialValueWiper {
        std::wstring& text;
        ~InitialValueWiper() {
            if (!text.empty())
                SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
        }
    } wipe{initial_value};
    return RenameDialog(owner,
                        std::move(title),
                        std::move(prompt),
                        password,
                        std::wstring_view(initial_value),
                        std::move(cancelled))
        .Run();
}

UnsavedFileChoice ShowUnsavedFileDialog(HWND owner, std::wstring document_label) {
    const auto result = FilePromptDialog(owner, std::move(document_label)).Run();
    return result == 100   ? UnsavedFileChoice::Save
           : result == 101 ? UnsavedFileChoice::Discard
           : result == 102 ? UnsavedFileChoice::KeepDraft
                           : UnsavedFileChoice::Cancel;
}

int ShowMessageDialog(HWND owner, const wchar_t* message, const wchar_t* title, UINT flags) {
    const auto buttons = flags & MB_TYPEMASK;
    if (buttons != MB_OK && buttons != MB_YESNO)
        return ::MessageBoxW(
            owner, message, title, flags); // 不把未来的取消/重试等按钮误解释为确认。
    const auto result = FilePromptDialog(owner, message, title, flags).Run();
    // 仅在连自绘窗口都无法创建的资源耗尽场景，保留系统错误提示作为最后兜底。
    return result ? result : ::MessageBoxW(owner, message, title, flags);
}

std::optional<PermissionDialogResult> ShowPermissionDialog(const HWND owner,
                                                           std::wstring item_name,
                                                           const std::uint32_t current_permissions,
                                                           const bool directory) {
    return PermissionDialog(owner, std::move(item_name), current_permissions, directory).Run();
}

std::optional<std::wstring>
ShowRenameDialog(const HWND owner, std::wstring current_name, const bool local_path) {
    return RenameDialog(owner, std::move(current_name), local_path).Run();
}

} // namespace SLink::ui
