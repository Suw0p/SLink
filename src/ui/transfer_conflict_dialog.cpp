// 文件冲突策略对话框实现，显示友好源/目标路径并返回单次或批量应用选择。
#include "ui/transfer_conflict_dialog.hpp"

#include "ui/selector_control.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <commctrl.h>
#include <string>
#include <utility>

namespace SLink::ui {
namespace {

std::wstring FromUtf8(const std::string_view input) {
    if (input.empty())
        return {};
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8,
                        MB_ERR_INVALID_CHARS,
                        input.data(),
                        static_cast<int>(input.size()),
                        result.data(),
                        length);
    return result;
}

class TransferConflictDialog final {
public:
    TransferConflictDialog(HWND owner,
                           const transfer::FileUri& source,
                           const transfer::FileUri& target,
                           std::wstring source_display,
                           std::wstring target_display)
        : owner_(detail::RootWindowForModalOwner(owner)),
          source_(source_display.empty() ? FromUtf8(source.to_string())
                                         : std::move(source_display)),
          target_(target_display.empty() ? FromUtf8(target.to_string())
                                         : std::move(target_display)),
          name_(FromUtf8(source.filename())) {}

    std::optional<TransferConflictChoice> Run() {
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
        if (!selector::RegisterClass(GetModuleHandleW(nullptr))) {
            return std::nullopt;
        }

        const UINT dpi = detail::WindowDpi(owner_);
        // 冲突信息只有三行内容和一行操作项，使用紧凑尺寸，避免信息之间出现大片空白。
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromWindow(owner_, MONITOR_DEFAULTTONEAREST), &monitor);
        const int width = std::min(detail::ScaleForDpi(620, dpi),
                                   int(monitor.rcWork.right - monitor.rcWork.left));
        const int height = std::min(detail::ScaleForDpi(360, dpi),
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
                                  L"文件已存在",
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
        const bool owner_enabled = owner_ && IsWindowEnabled(owner_);
        if (owner_enabled)
            EnableWindow(owner_, FALSE);
        ShowWindow(window_, SW_SHOW);
        UpdateWindow(window_);

        MSG message{};
        while (!done_) {
            const int read = GetMessageW(&message, nullptr, 0, 0);
            if (read <= 0) {
                if (read == 0)
                    PostQuitMessage(static_cast<int>(message.wParam));
                break;
            }
            if (!IsDialogMessageW(window_, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        if (window_)
            DestroyWindow(window_);
        if (owner_enabled) {
            EnableWindow(owner_, TRUE);
            detail::ActivateModalOwner(owner_);
        }
        if (font_)
            DeleteObject(font_);
        return accepted_ ? std::optional<TransferConflictChoice>(choice_) : std::nullopt;
    }

private:
    static constexpr wchar_t kClassName[] = L"SLink.TransferConflict";
    // IDOK and IDCANCEL are 1 and 2. Keep every child control outside that
    // range so a combo/checkbox notification cannot be mistaken for a dialog
    // action (and so Cancel is not painted as a checkbox).
    static constexpr int kPolicyId = 1001;
    static constexpr int kApplyAllId = 1002;
    static constexpr int kVerifyId = 1003;

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self =
            reinterpret_cast<TransferConflictDialog*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            self = static_cast<TransferConflictDialog*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->window_ = window;
        }
        if (!self)
            return DefWindowProcW(window, message, wparam, lparam);

        switch (message) {
        case WM_ERASEBKGND: {
            RECT client{};
            GetClientRect(window, &client);
            FillRect(reinterpret_cast<HDC>(wparam), &client, detail::PanelThemeBrush());
            return 1;
        }
        case WM_PAINT:
        case WM_PRINTCLIENT: {
            PAINTSTRUCT paint{};
            const auto dc =
                message == WM_PAINT ? BeginPaint(window, &paint) : reinterpret_cast<HDC>(wparam);
            RECT client{};
            GetClientRect(window, &client);
            FillRect(dc, &client, detail::PanelThemeBrush());
            if (message == WM_PAINT)
                EndPaint(window, &paint);
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(wparam) != WA_INACTIVE) {
                detail::RaiseOwnedWindowGroup(window);
            }
            return 0;
        case WM_CREATE:
            self->CreateControls();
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
        case WM_COMMAND:
            if (LOWORD(wparam) == kApplyAllId || LOWORD(wparam) == kVerifyId) {
                if (HIWORD(wparam) != BN_CLICKED) {
                    return 0;
                }
                const HWND checkbox =
                    LOWORD(wparam) == kApplyAllId ? self->apply_all_ : self->verify_;
                detail::SetSelfDrawnCheckboxChecked(checkbox,
                                                    !detail::SelfDrawnCheckboxChecked(checkbox));
                return 0;
            }
            if (LOWORD(wparam) == IDOK) {
                self->Accept();
                return 0;
            }
            if (LOWORD(wparam) == IDCANCEL) {
                self->Cancel();
                return 0;
            }
            break;
        case WM_DRAWITEM: {
            const auto* draw = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
            if (draw && (detail::DrawSelfDrawnComboItem(*draw) ||
                         detail::DrawSelfDrawnButton(*draw,
                                                     draw->CtlID == IDOK,
                                                     draw->CtlID == kApplyAllId ||
                                                         draw->CtlID == kVerifyId))) {
                return TRUE;
            }
            break;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORLISTBOX: {
            const HDC dc = reinterpret_cast<HDC>(wparam);
            const bool label = std::ranges::find(self->labels_, reinterpret_cast<HWND>(lparam)) !=
                               self->labels_.end();
            SetTextColor(dc, label ? theme::kMutedTextColor : detail::kTextColor);
            SetBkColor(dc, detail::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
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

    HWND MakeStatic(const wchar_t* text, int x, int y, int width, int height) {
        return CreateWindowExW(0,
                               L"STATIC",
                               text,
                               WS_CHILD | WS_VISIBLE | SS_LEFT,
                               x,
                               y,
                               width,
                               height,
                               window_,
                               nullptr,
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    HWND MakePathStatic(const wchar_t* text, int x, int y, int width, int height) {
        return CreateWindowExW(0,
                               L"EDIT",
                               text,
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_READONLY | ES_AUTOHSCROLL,
                               x,
                               y,
                               width,
                               height,
                               window_,
                               nullptr,
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    void CreateControls() {
        const UINT dpi = detail::WindowDpi(window_);
        layout_dpi_ = dpi;
        const auto s = [dpi](int value) {
            return detail::ScaleForDpi(value, dpi);
        };
        // 系统标题已说明冲突，不再重复一条说明 tag；路径保留全文，可选择和横向回看。
        labels_[0] = MakeStatic(L"名称", 0, 0, 0, 0);
        labels_[1] = MakeStatic(L"目标", 0, 0, 0, 0);
        labels_[2] = MakeStatic(L"来源", 0, 0, 0, 0);
        labels_[3] = MakeStatic(L"处理方式", 0, 0, 0, 0);
        name_control_ = MakePathStatic(name_.c_str(), 0, 0, 0, 0);
        target_control_ = MakePathStatic(target_.c_str(), 0, 0, 0, 0);
        source_control_ = MakePathStatic(source_.c_str(), 0, 0, 0, 0);
        policy_ = CreateWindowExW(0,
                                  selector::kClassName,
                                  L"",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                  s(92),
                                  s(148),
                                  s(210),
                                  s(28),
                                  window_,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPolicyId)),
                                  GetModuleHandleW(nullptr),
                                  nullptr);
        for (const wchar_t* text : {L"覆盖", L"跳过", L"重命名"}) {
            SendMessageW(policy_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
        }
        SendMessageW(policy_, CB_SETCURSEL, 0, 0);
        apply_all_ = MakeButton(L"应用到全部", kApplyAllId, 24, 198, 124, 30);
        verify_ = MakeButton(L"SHA-256 校验", kVerifyId, 164, 198, 140, 30);
        // 主操作按钮靠右对齐，并与上方内容保持适度分隔。
        MakeButton(L"确定", IDOK, 362, 238, 90, 34);
        MakeButton(L"取消", IDCANCEL, 464, 238, 90, 34);
        font_ = detail::CreateUiFont(dpi, 10);
        EnumChildWindows(
            window_,
            [](HWND child, LPARAM value) -> BOOL {
                detail::ApplySelfDrawnTheme(child);
                detail::SetControlFont(child, reinterpret_cast<HFONT>(value));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(font_));
        Layout();
    }

    void RefreshFont(UINT dpi) {
        const auto replacement = detail::CreateUiFont(dpi, 10);
        if (!replacement)
            return;
        EnumChildWindows(
            window_,
            [](HWND child, LPARAM font) -> BOOL {
                detail::SetControlFont(child, reinterpret_cast<HFONT>(font));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(replacement));
        if (font_)
            DeleteObject(font_);
        font_ = replacement;
        layout_dpi_ = dpi;
    }

    void Layout() {
        if (!policy_)
            return;
        const auto s = [this](int value) {
            return detail::ScaleForDpi(value,
                                       layout_dpi_ ? layout_dpi_ : detail::WindowDpi(window_));
        };
        RECT rc{};
        GetClientRect(window_, &rc);
        const int pad = s(24), content_left = s(92);
        const int content_width = std::max(1, int(rc.right) - content_left - pad);
        for (std::size_t index = 0; index < 3; ++index) {
            const int top = s(20 + int(index) * 40);
            MoveWindow(labels_[index], pad, top, s(60), s(28), TRUE);
        }
        MoveWindow(name_control_, content_left, s(24), content_width, s(26), TRUE);
        MoveWindow(target_control_, content_left, s(64), content_width, s(26), TRUE);
        MoveWindow(source_control_, content_left, s(104), content_width, s(26), TRUE);
        MoveWindow(labels_[3], pad, s(152), s(68), s(28), TRUE);
        MoveWindow(policy_, content_left, s(148), std::min(s(210), content_width), s(36), TRUE);
        const int checkbox_width = std::max(1, (int(rc.right) - pad * 2 - s(16)) / 2);
        MoveWindow(apply_all_, pad, s(198), std::min(s(124), checkbox_width), s(30), TRUE);
        MoveWindow(verify_,
                   pad + std::min(s(124), checkbox_width) + s(16),
                   s(198),
                   std::min(s(150), checkbox_width),
                   s(30),
                   TRUE);
        const int button_width = std::min(s(88), std::max(1, (int(rc.right) - pad * 2 - s(8)) / 2));
        const int footer = rc.bottom - pad - s(36);
        MoveWindow(GetDlgItem(window_, IDOK),
                   rc.right - pad - button_width * 2 - s(8),
                   footer,
                   button_width,
                   s(36),
                   TRUE);
        MoveWindow(GetDlgItem(window_, IDCANCEL),
                   rc.right - pad - button_width,
                   footer,
                   button_width,
                   s(36),
                   TRUE);
        InvalidateRect(window_, nullptr, FALSE);
    }

    HWND MakeButton(const wchar_t* text, int id, int x, int y, int width, int height) const {
        const UINT dpi = detail::WindowDpi(window_);
        const auto s = [dpi](int value) {
            return detail::ScaleForDpi(value, dpi);
        };
        return CreateWindowExW(0,
                               L"BUTTON",
                               text,
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                               s(x),
                               s(y),
                               s(width),
                               s(height),
                               window_,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    void Accept() {
        const LRESULT selected = SendMessageW(policy_, CB_GETCURSEL, 0, 0);
        choice_.policy = selected == 1   ? transfer::ConflictPolicy::Skip
                         : selected == 2 ? transfer::ConflictPolicy::AutoRename
                                         : transfer::ConflictPolicy::Overwrite;
        choice_.apply_all = detail::SelfDrawnCheckboxChecked(apply_all_);
        choice_.verify_sha256 = detail::SelfDrawnCheckboxChecked(verify_);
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
    HWND policy_{};
    HWND apply_all_{};
    HWND verify_{};
    std::array<HWND, 4> labels_{};
    HWND name_control_{}, target_control_{}, source_control_{};
    HFONT font_{};
    UINT layout_dpi_{};
    std::wstring source_;
    std::wstring target_;
    std::wstring name_;
    TransferConflictChoice choice_;
    bool accepted_{};
    bool done_{};
};

} // namespace

std::optional<TransferConflictChoice> ShowTransferConflictDialog(const HWND owner,
                                                                 const transfer::FileUri& source,
                                                                 const transfer::FileUri& target,
                                                                 std::wstring source_display,
                                                                 std::wstring target_display) {
    return TransferConflictDialog(
               owner, source, target, std::move(source_display), std::move(target_display))
        .Run();
}

} // namespace SLink::ui
