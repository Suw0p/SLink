// 同UI线程的终端标签所有权、原生独立宿主及双向迁移事务。
#include "ui/terminal_workspace.hpp"

#include "ui/file_operation_dialogs.hpp"
#include "ui/terminal_control.hpp"
#include "ui/terminal_page.hpp"
#include "ui/theme.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <atomic>
#include <commctrl.h>
#include <dwmapi.h>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windowsx.h>

namespace SLink::ui {
namespace {

constexpr wchar_t kHostClass[] = L"SLink.TerminalWorkspace.Host";
constexpr wchar_t kDispatchClass[] = L"SLink.TerminalWorkspace.Dispatch";
constexpr UINT kDockMessage = WM_APP + 0x647;
// 原生标题/边框已全部自绘，不再让 WS_CAPTION 在激活、置顶时补画系统浅蓝外框。
constexpr DWORD kHostStyle =
    WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_CLIPCHILDREN;
constexpr UINT kPinSystemCommand = 0x1fe0;
constexpr int kCaptionHeightDip = 32, kCaptionButtonWidthDip = 40;
enum class CaptionButton {
    None = -1,
    Pin,
    Minimize,
    Maximize,
    Close
};
std::atomic<std::uint64_t> next_tab_id{1}, next_host_id{1};

std::uint64_t AllocateId(std::atomic<std::uint64_t>& sequence) {
    const auto value = sequence.fetch_add(1, std::memory_order_relaxed);
    if (value == 0 || value == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("Terminal identity space exhausted");
    return value;
}

bool Reparent(HWND child, HWND parent) noexcept {
    if (!child || !IsWindow(child) || !parent || !IsWindow(parent))
        return false;
    SetLastError(ERROR_SUCCESS);
    const auto previous = SetParent(child, parent);
    return (previous || GetLastError() == ERROR_SUCCESS) && GetParent(child) == parent;
}

void CloseSelectorPopup(const TerminalTab& tab) noexcept {
    const auto capture = GetCapture();
    if (!capture || !tab.encoding_selector)
        return;
    wchar_t name[80]{};
    GetClassNameW(capture, name, static_cast<int>(std::size(name)));
    if (std::wstring_view(name).starts_with(L"SLink.Selector") &&
        GetWindow(capture, GW_OWNER) == GetAncestor(tab.encoding_selector, GA_ROOT))
        ReleaseCapture(); // 自绘popup由WM_CAPTURECHANGED销毁，不能发送未实现的Combo消息。
}

struct HostMoveScope {
    TerminalControl* control{};
    explicit HostMoveScope(TerminalControl* value) noexcept : control(value) {
        if (control)
            control->BeginHostMove();
    }
    ~HostMoveScope() {
        if (control)
            control->EndHostMove(false);
    }
};

} // namespace

TerminalTab::TerminalTab() = default;
TerminalTab::~TerminalTab() {
    const auto selector = std::exchange(encoding_selector, nullptr);
    if (selector && IsWindow(selector))
        DestroyWindow(selector);
}
TerminalTab::TerminalTab(TerminalTab&& other) noexcept
    : id(std::exchange(other.id, 0)), control(std::move(other.control)),
      encoding_selector(std::exchange(other.encoding_selector, nullptr)),
      title(std::move(other.title)), view_state(std::move(other.view_state)),
      assigned(other.assigned), encoding_selectable(other.encoding_selectable),
      host_id(std::exchange(other.host_id, 0)), generation(other.generation), moving(other.moving),
      closing(other.closing) {}

struct TerminalWorkspace::Impl {
    struct DockRequest {
        TerminalTabId tab{};
        std::uint64_t tab_generation{}, gesture{};
        POINT point{};
        TerminalTabPlacement placement;
    };
    struct Host {
        Impl* owner{};
        TerminalHostId id{};
        TerminalTabId tab{};
        HWND window{};
        HFONT font{}, caption_font{};
        CaptionButton hovered{CaptionButton::None}, pressed{CaptionButton::None};
        bool frozen{}, restore_enabled{}, restore_topmost{};
        bool caption_pending{}, caption_gesture{}, in_move{}, cancelled{}, released{}, moved{};
        std::uint64_t gesture{};
        RECT initial_rect{};
        std::optional<DockRequest> pending_dock;
        ~Host() {
            if (window && IsWindow(window))
                DestroyWindow(window);
            if (font)
                DeleteObject(font);
            if (caption_font)
                DeleteObject(caption_font);
        }
    };
    struct HookOwners {
        HHOOK hook{};
        std::vector<Impl*> owners;
    };
    static HookOwners& ThreadHooks() {
        static thread_local HookOwners hooks;
        return hooks;
    }

    TerminalWorkspace& api;
    const DWORD ui_thread{GetCurrentThreadId()};
    const TerminalHostId main_host{AllocateId(next_host_id)};
    TerminalPage* main_page{};
    HWND main_window{}, dispatch_window{};
    bool enabled{true}, stopping{};
    TabCallback created, closing;
    ErrorCallback error;
    std::unordered_map<TerminalTabId, std::unique_ptr<TerminalTab>> tabs;
    std::unordered_map<TerminalHostId, std::unique_ptr<Host>> hosts;
    TerminalHostId moving_host{};
    unsigned hook_depth{};
    std::optional<MainTabDropTarget> last_hint;
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
    unsigned failed_windows{}, fail_reparent_step{}, reparent_step{};
#endif

    explicit Impl(TerminalWorkspace& workspace) : api(workspace) {}
    bool OnUiThread() const noexcept {
        return GetCurrentThreadId() == ui_thread;
    }
    TerminalTab* Tab(TerminalTabId id) const noexcept {
        const auto found = tabs.find(id);
        return found == tabs.end() ? nullptr : found->second.get();
    }
    Host* HostFor(TerminalHostId id) const noexcept {
        const auto found = hosts.find(id);
        return found == hosts.end() ? nullptr : found->second.get();
    }
    void RetireEmptyHosts() noexcept {
        for (auto current = hosts.begin(); current != hosts.end();) {
            const auto* tab = Tab(current->second->tab);
            const auto window = current->second->window;
            const bool owns_child =
                tab && (GetParent(tab->control->hwnd()) == window ||
                        (tab->encoding_selector && GetParent(tab->encoding_selector) == window));
            if (!owns_child && (!tab || tab->host_id != current->first))
                current = hosts.erase(current);
            else
                ++current;
        }
    }
    HWND MainOwner() const noexcept {
        if (main_window && IsWindow(main_window))
            return main_window;
        return main_page && IsWindow(main_page->hwnd()) ? GetAncestor(main_page->hwnd(), GA_ROOT)
                                                        : nullptr;
    }
    void Report(std::wstring_view message, HWND owner = nullptr) noexcept {
        try {
            if (error)
                error(message);
            else if (!stopping)
                ShowMessageDialog(owner ? owner : MainOwner(),
                                  std::wstring(message).c_str(),
                                  L"终端窗口",
                                  MB_OK | MB_ICONERROR);
        } catch (...) {
            OutputDebugStringW(L"SLink: terminal host operation failed.\n");
        }
    }
    void ClearHint() noexcept {
        if (last_hint && main_page) {
            try {
                main_page->ClearExternalDropHint();
            } catch (...) {}
        }
        last_hint.reset();
    }
    bool
    DropAt(POINT point, TerminalTabPlacement& placement, TerminalHostId source_host = 0) const {
        if (!(enabled && !stopping && main_page && IsWindowVisible(main_page->hwnd()) &&
              IsWindowEnabled(MainOwner()) && !IsIconic(MainOwner()) &&
              main_page->HitMainTabStrip(point, placement)))
            return false;
        auto hit = GetAncestor(WindowFromPoint(point), GA_ROOT);
        if (source_host == 0)
            source_host = moving_host;
        const auto* source = HostFor(source_host);
        if (source && hit == source->window) {
            // 原生标题拖动时鼠标必然在移动窗的caption内。只排除正在移动的源窗，
            // 其后首个可见顶层若属于其它应用，则绝不能隔着遮挡停靠到主窗。
            hit = nullptr;
            for (auto below = GetWindow(source->window, GW_HWNDNEXT); below;
                 below = GetWindow(below, GW_HWNDNEXT)) {
                RECT bounds{};
                DWORD cloaked{};
                if (!IsWindowVisible(below) || IsIconic(below) ||
                    (SUCCEEDED(
                         DwmGetWindowAttribute(below, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
                     cloaked) ||
                    !GetWindowRect(below, &bounds) || !PtInRect(&bounds, point))
                    continue;
                hit = GetAncestor(below, GA_ROOT);
                break;
            }
        }
        return hit == MainOwner();
    }
    void UpdateHint(POINT point) noexcept {
        try {
            TerminalTabPlacement placement;
            if (!DropAt(point, placement)) {
                ClearHint();
                return;
            }
            MainTabDropTarget next{placement.group, placement.before_tab_id};
            if (!last_hint || last_hint->group != next.group ||
                last_hint->before_tab_id != next.before_tab_id) {
                main_page->SetExternalDropHint(next);
                last_hint = next;
            }
        } catch (...) {
            ClearHint();
        }
    }
    static LRESULT CALLBACK Filter(int code, WPARAM wparam, LPARAM lparam) {
        auto& hooks = ThreadHooks();
        if (code >= 0 && wparam == PM_REMOVE && lparam) {
            const auto& message = *reinterpret_cast<const MSG*>(lparam);
            for (auto* workspace : hooks.owners) {
                auto* host = workspace->HostFor(workspace->moving_host);
                if (!host || !host->in_move || !host->caption_gesture)
                    continue;
                if ((message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN) &&
                    (message.wParam == VK_ESCAPE || message.wParam == VK_SPACE)) {
                    host->cancelled = true;
                    workspace->ClearHint();
                } else if (message.message == WM_RBUTTONDOWN || message.message == WM_CANCELMODE) {
                    host->cancelled = true;
                    workspace->ClearHint();
                } else if (message.message == WM_LBUTTONUP) {
                    host->released = true;
                } else if ((message.message == WM_MOUSEMOVE || message.message == WM_NCMOUSEMOVE) &&
                           !host->cancelled) {
                    POINT point{};
                    if (GetCursorPos(&point))
                        workspace->UpdateHint(point);
                }
            }
        }
        return CallNextHookEx(hooks.hook, code, wparam, lparam);
    }
    bool Infrastructure() {
        WNDCLASSEXW host_class{sizeof(host_class)};
        host_class.hInstance = GetModuleHandleW(nullptr);
        host_class.style = CS_DBLCLKS;
        host_class.lpfnWndProc = HostProc;
        host_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        host_class.lpszClassName = kHostClass;
        if (!RegisterClassExW(&host_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
        WNDCLASSEXW dispatch_class{sizeof(dispatch_class)};
        dispatch_class.hInstance = host_class.hInstance;
        dispatch_class.lpfnWndProc = DispatchProc;
        dispatch_class.lpszClassName = kDispatchClass;
        if (!RegisterClassExW(&dispatch_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
        if (!dispatch_window) {
            dispatch_window = CreateWindowExW(0,
                                              kDispatchClass,
                                              L"",
                                              0,
                                              0,
                                              0,
                                              0,
                                              0,
                                              HWND_MESSAGE,
                                              nullptr,
                                              host_class.hInstance,
                                              this);
            if (!dispatch_window)
                return false;
        }
        return true;
    }
    bool BeginGestureHook() {
        if (hook_depth != 0) {
            ++hook_depth;
            return true;
        }
        auto& hooks = ThreadHooks();
        hooks.owners.push_back(this);
        if (!hooks.hook) {
            hooks.hook = SetWindowsHookExW(WH_GETMESSAGE, Filter, nullptr, ui_thread);
            if (!hooks.hook) {
                hooks.owners.pop_back();
                return false;
            }
        }
        hook_depth = 1;
        return true;
    }
    void EndGestureHook() noexcept {
        if (hook_depth == 0 || --hook_depth != 0)
            return;
        auto& hooks = ThreadHooks();
        std::erase(hooks.owners, this);
        if (hooks.owners.empty() && hooks.hook) {
            UnhookWindowsHookEx(hooks.hook);
            hooks.hook = nullptr;
        }
    }
    void ReleaseInfrastructure() noexcept {
        if (!hosts.empty())
            return;
        ClearHint();
        moving_host = 0;
        auto& hooks = ThreadHooks();
        std::erase(hooks.owners, this);
        hook_depth = 0;
        if (hooks.owners.empty() && hooks.hook) {
            UnhookWindowsHookEx(hooks.hook);
            hooks.hook = nullptr;
        }
        const auto window = std::exchange(dispatch_window, nullptr);
        if (window && IsWindow(window))
            DestroyWindow(window);
    }
    bool ParentStep(HWND child, HWND parent) noexcept {
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
        if (fail_reparent_step != 0 && ++reparent_step == fail_reparent_step) {
            fail_reparent_step = 0; // 只拒绝正向操作，真实回滚不再注入失败。
            return false;
        }
#endif
        return Reparent(child, parent);
    }
    void BeginParentSteps() noexcept {
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
        reparent_step = 0;
#endif
    }
    void SetTitle(Host& host) noexcept {
        try {
            auto* tab = Tab(host.tab);
            if (!tab)
                return;
            // 独立窗口沿用服务器标签名；连接反馈留在终端正文，不混入窗口标题。
            SetWindowTextW(host.window, tab->title.empty() ? L"终端" : tab->title.c_str());
        } catch (...) {}
    }
    void SelectorFont(Host& host, TerminalTab& tab) {
        const auto font = detail::CreateUiFont(detail::WindowDpi(host.window), 8);
        if (font) {
            const auto previous = std::exchange(host.font, font);
            if (tab.encoding_selector)
                SendMessageW(
                    tab.encoding_selector, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            if (previous)
                DeleteObject(previous);
        }
        if (tab.encoding_selector)
            SendMessageW(tab.encoding_selector,
                         CB_SETITEMHEIGHT,
                         static_cast<WPARAM>(-1),
                         detail::ScaleForDpi(19, detail::WindowDpi(host.window)));
    }
    void Layout(Host& host) {
        auto* tab = Tab(host.tab);
        if (!tab || tab->host_id != host.id || !tab->control || IsIconic(host.window))
            return;
        RECT client{};
        GetClientRect(host.window, &client);
        if (client.right <= 0 || client.bottom <= 0)
            return;
        const auto caption_height = std::min<LONG>(client.bottom, CaptionHeight(host.window));
        const auto edge = ResizeBorder(host.window);
        // 自绘外框已无系统非客户区；正文和覆盖选择器都必须让出真正可命中的缩放边缘。
        const auto body_left = std::min<LONG>(edge, client.right);
        const RECT body{body_left,
                        caption_height,
                        std::max<LONG>(body_left, client.right - edge),
                        std::max<LONG>(caption_height, client.bottom - edge)};
        tab->control->SetBounds(body.left,
                                body.top,
                                std::max(0L, body.right - body.left),
                                std::max(0L, body.bottom - body.top));
        if (tab->encoding_selector) {
            const auto dpi = detail::WindowDpi(host.window);
            const int width = std::min<LONG>(body.right - body.left, detail::ScaleForDpi(85, dpi));
            const int height = std::min<LONG>(body.bottom - body.top, detail::ScaleForDpi(18, dpi));
            SetWindowPos(tab->encoding_selector,
                         HWND_TOP,
                         std::max(body.left, body.right - width),
                         std::max(body.top, body.bottom - height),
                         width,
                         height,
                         SWP_NOACTIVATE);
            ShowWindow(tab->encoding_selector,
                       tab->encoding_selectable ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
    }
    static RECT WorkArea(POINT point) noexcept {
        MONITORINFO info{sizeof(info)};
        if (GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &info))
            return info.rcWork;
        return {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    static RECT FrameForClient(HWND window, LONG width, LONG height) noexcept {
        // 外框补回实际预留的左右/底边，避免迁出时缩小原终端网格；顶边已含在标题区内。
        const auto edge = ResizeBorder(window);
        return {0, 0, width + 2 * edge, height + CaptionHeight(window) + edge};
    }
    static int ResizeBorder(HWND window) noexcept {
        if (IsZoomed(window))
            return 0;
        const auto dpi = detail::WindowDpi(window);
        return GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) +
               GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    }
    static int CaptionHeight(HWND window) noexcept {
        return detail::ScaleForDpi(kCaptionHeightDip, detail::WindowDpi(window));
    }
    static RECT CaptionBounds(HWND window) noexcept {
        RECT bounds{};
        GetClientRect(window, &bounds);
        bounds.bottom = std::min<LONG>(bounds.bottom, CaptionHeight(window));
        return bounds;
    }
    static RECT ButtonBounds(HWND window, CaptionButton button) noexcept {
        if (button == CaptionButton::None)
            return {};
        RECT bounds = CaptionBounds(window);
        const int width = detail::ScaleForDpi(kCaptionButtonWidthDip, detail::WindowDpi(window));
        bounds.left = std::max(0L, bounds.right - (4 - static_cast<int>(button)) * width);
        bounds.right = std::min(bounds.right, bounds.left + width);
        return bounds;
    }
    static CaptionButton ButtonAt(HWND window, POINT point) noexcept {
        for (int index = 0; index < 4; ++index) {
            const auto button = static_cast<CaptionButton>(index);
            const auto bounds = ButtonBounds(window, button);
            if (PtInRect(&bounds, point))
                return button;
        }
        return CaptionButton::None;
    }
    static bool Pinned(HWND window) noexcept {
        return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    }
    static void InvalidateCaption(HWND window) noexcept {
        const auto bounds = CaptionBounds(window);
        InvalidateRect(window, &bounds, FALSE);
    }
    static void RefreshCaptionFont(Host& host) noexcept {
        if (const auto font = detail::CreateUiFont(detail::WindowDpi(host.window), 10, true)) {
            const auto previous = std::exchange(host.caption_font, font);
            if (previous)
                DeleteObject(previous);
        }
    }
    static LRESULT HitTest(HWND window, POINT screen) noexcept {
        RECT frame{};
        GetWindowRect(window, &frame);
        if (!PtInRect(&frame, screen))
            return HTNOWHERE;
        if (!IsZoomed(window)) {
            const int edge = ResizeBorder(window);
            const bool left = screen.x < frame.left + edge, right = screen.x >= frame.right - edge;
            const bool top = screen.y < frame.top + edge, bottom = screen.y >= frame.bottom - edge;
            if (top && left)
                return HTTOPLEFT;
            if (top && right)
                return HTTOPRIGHT;
            if (bottom && left)
                return HTBOTTOMLEFT;
            if (bottom && right)
                return HTBOTTOMRIGHT;
            if (left)
                return HTLEFT;
            if (right)
                return HTRIGHT;
            if (top)
                return HTTOP;
            if (bottom)
                return HTBOTTOM;
        }
        ScreenToClient(window, &screen);
        const auto button = ButtonAt(window, screen);
        if (button == CaptionButton::Maximize)
            return HTMAXBUTTON; // Windows 11仍可用最大化按钮的Snap布局，不把它误判为拖动。
        if (button != CaptionButton::None)
            return HTCLIENT;
        return screen.y < CaptionHeight(window) ? HTCAPTION : HTCLIENT;
    }
    void TogglePin(Host& host) noexcept {
        if (!enabled || stopping || !IsWindowEnabled(host.window))
            return;
        if (SetWindowPos(host.window,
                         Pinned(host.window) ? HWND_NOTOPMOST : HWND_TOPMOST,
                         0,
                         0,
                         0,
                         0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)) {
            CheckMenuItem(GetSystemMenu(host.window, FALSE),
                          kPinSystemCommand,
                          MF_BYCOMMAND | (Pinned(host.window) ? MF_CHECKED : MF_UNCHECKED));
            InvalidateCaption(host.window);
        }
    }
    static void DrawCaption(const Host& host, HDC dc) noexcept {
        const auto window = host.window;
        const auto bounds = CaptionBounds(window);
        const auto brush = CreateSolidBrush(theme::kPanelColor);
        FillRect(dc, &bounds, brush);
        DeleteObject(brush);
        const auto saved = SaveDC(dc);
        if (!saved)
            return;
        IntersectClipRect(dc, bounds.left, bounds.top, bounds.right, bounds.bottom);
        SetBkMode(dc, TRANSPARENT);
        if (host.caption_font)
            SelectObject(dc, host.caption_font);
        SetTextColor(dc, IsWindowEnabled(window) ? theme::kTextColor : theme::kMutedTextColor);
        const auto dpi = detail::WindowDpi(window);
        const auto scale = [dpi](int value) {
            return detail::ScaleForDpi(value, dpi);
        };
        RECT title = bounds;
        title.left += scale(12);
        title.right =
            std::max(title.left, ButtonBounds(window, CaptionButton::Pin).left - scale(8));
        wchar_t text[1024]{};
        GetWindowTextW(window, text, static_cast<int>(std::size(text)));
        DrawTextW(dc, text, -1, &title, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        for (int index = 0; index < 4; ++index) {
            const auto button = static_cast<CaptionButton>(index);
            const auto box = ButtonBounds(window, button);
            const int cx = (box.left + box.right) / 2, cy = (box.top + box.bottom) / 2;
            const bool selected = button == CaptionButton::Pin && Pinned(window);
            const bool hot = host.hovered == button && IsWindowEnabled(window);
            if (hot) {
                RECT fill = box;
                if (button == CaptionButton::Pin) {
                    // 保留完整点击热区，只收紧图钉的视觉底色，与其余窗口按钮区分层级。
                    fill = {cx - scale(12), cy - scale(12), cx + scale(12), cy + scale(12)};
                } else {
                    InflateRect(&fill, -scale(4), -scale(4));
                }
                const auto color =
                    button == CaptionButton::Close ? RGB(196, 43, 28) : theme::kPanelHoverColor;
                const auto fill_brush = CreateSolidBrush(color);
                const auto old_brush = SelectObject(dc, fill_brush);
                const auto old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
                const int corner = scale(button == CaptionButton::Pin ? 6 : 7);
                RoundRect(dc, fill.left, fill.top, fill.right, fill.bottom, corner, corner);
                SelectObject(dc, old_pen);
                SelectObject(dc, old_brush);
                DeleteObject(fill_brush);
            }
            const auto color = !IsWindowEnabled(window)                ? theme::kMutedTextColor
                               : button == CaptionButton::Close && hot ? RGB(255, 255, 255)
                               : button == CaptionButton::Pin && !hot && !selected
                                   ? theme::kMutedTextColor
                                   : theme::kTextColor;
            const auto pen = CreatePen(PS_SOLID, std::max(1, scale(1)), color);
            const auto old_pen = SelectObject(dc, pen);
            const auto old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
            const auto line = [&](int x1, int y1, int x2, int y2) {
                MoveToEx(dc, cx + scale(x1), cy + scale(y1), nullptr);
                LineTo(dc, cx + scale(x2), cy + scale(y2));
            };
            if (button == CaptionButton::Pin) {
                // E款「向上置顶」：顶线加向上箭头，置顶时实心箭头，不使用彩色底框。
                line(-7, -8, 7, -8);
                line(0, 8, 0, -3);
                if (selected) {
                    const POINT arrow[]{{cx, cy - scale(3)},
                                        {cx - scale(4), cy + scale(1)},
                                        {cx + scale(4), cy + scale(1)}};
                    const auto fill = CreateSolidBrush(color);
                    const auto previous = SelectObject(dc, fill);
                    Polygon(dc, arrow, static_cast<int>(std::size(arrow)));
                    SelectObject(dc, previous);
                    DeleteObject(fill);
                } else {
                    line(-4, 1, 0, -3);
                    line(0, -3, 4, 1);
                }
            } else if (button == CaptionButton::Minimize) {
                line(-5, 0, 6, 0);
            } else if (button == CaptionButton::Maximize) {
                if (IsZoomed(window)) {
                    Rectangle(dc, cx - scale(3), cy - scale(5), cx + scale(6), cy + scale(4));
                    const auto background =
                        CreateSolidBrush(hot ? theme::kPanelHoverColor : theme::kPanelColor);
                    const auto previous = SelectObject(dc, background);
                    Rectangle(dc, cx - scale(6), cy - scale(2), cx + scale(3), cy + scale(7));
                    SelectObject(dc, previous);
                    DeleteObject(background);
                } else {
                    Rectangle(dc, cx - scale(5), cy - scale(5), cx + scale(6), cy + scale(6));
                }
            } else {
                line(-5, -5, 6, 6);
                line(5, -5, -6, 6);
            }
            SelectObject(dc, old_brush);
            SelectObject(dc, old_pen);
            DeleteObject(pen);
        }
        RestoreDC(dc, saved);
    }
    void CancelCaptionPress(Host& host, bool release_capture) noexcept {
        if (std::exchange(host.pressed, CaptionButton::None) == CaptionButton::None)
            return;
        if (release_capture && GetCapture() == host.window)
            ReleaseCapture();
        InvalidateCaption(host.window);
    }
    void HoverCaption(Host& host, POINT point, bool nonclient) noexcept {
        const auto hovered = ButtonAt(host.window, point);
        if (std::exchange(host.hovered, hovered) != hovered)
            InvalidateCaption(host.window);
        TRACKMOUSEEVENT track{
            sizeof(track), TME_LEAVE | (nonclient ? TME_NONCLIENT : 0U), host.window, 0};
        TrackMouseEvent(&track);
    }
    void BeginCaptionPress(Host& host, CaptionButton button) noexcept {
        if (button == CaptionButton::None || !enabled || stopping || !IsWindowEnabled(host.window))
            return;
        host.pending_dock.reset();
        host.caption_pending = false;
        host.cancelled = true;
        ++host.gesture;
        ClearHint();
        host.hovered = host.pressed = button;
        SetCapture(host.window);
        if (GetCapture() != host.window)
            host.pressed = CaptionButton::None;
        InvalidateCaption(host.window);
    }
    void EndCaptionPress(Host& host, POINT point) noexcept {
        const auto button = host.pressed;
        const bool activate = button != CaptionButton::None &&
                              button == ButtonAt(host.window, point) && enabled && !stopping &&
                              IsWindowEnabled(host.window);
        CancelCaptionPress(host, true);
        if (!activate)
            return;
        switch (button) {
        case CaptionButton::Pin:
            TogglePin(host);
            break;
        case CaptionButton::Minimize:
            ShowWindow(host.window, SW_MINIMIZE);
            break;
        case CaptionButton::Maximize:
            ShowWindow(host.window, IsZoomed(host.window) ? SW_RESTORE : SW_MAXIMIZE);
            break;
        case CaptionButton::Close:
            PostMessageW(host.window, WM_CLOSE, 0, 0);
            break;
        default:
            break;
        }
    }
    Host* CreateHost(TerminalTab& tab, POINT point) {
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
        if (failed_windows != 0) {
            --failed_windows;
            return nullptr;
        }
#endif
        if (!Infrastructure())
            return nullptr;
        auto host = std::make_unique<Host>();
        host->owner = this;
        host->id = AllocateId(next_host_id);
        host->tab = tab.id;
        auto* raw = host.get();
        const auto id = host->id;
        hosts.emplace(id, std::move(host));
        RECT source{};
        GetClientRect(tab.control->hwnd(), &source);
        raw->window = CreateWindowExW(WS_EX_APPWINDOW,
                                      kHostClass,
                                      L"终端",
                                      kHostStyle,
                                      point.x - 32,
                                      point.y - 12,
                                      std::max(200L, source.right),
                                      std::max(120L, source.bottom),
                                      nullptr,
                                      nullptr,
                                      GetModuleHandleW(nullptr),
                                      raw);
        if (!raw->window) {
            hosts.erase(id);
            ReleaseInfrastructure();
            return nullptr;
        }
        detail::EnableDarkTitleBar(raw->window);
        RefreshCaptionFont(*raw);
        if (const auto menu = GetSystemMenu(raw->window, FALSE)) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, kPinSystemCommand, L"窗口置顶(&T)");
        }
        const auto source_dpi = detail::WindowDpi(tab.control->hwnd());
        const auto target_dpi = detail::WindowDpi(raw->window);
        const auto frame =
            FrameForClient(raw->window,
                           std::max(detail::ScaleForDpi(480, target_dpi),
                                    MulDiv(std::max(1L, source.right), target_dpi, source_dpi)),
                           std::max(detail::ScaleForDpi(300, target_dpi),
                                    MulDiv(std::max(1L, source.bottom), target_dpi, source_dpi)));
        const auto work = WorkArea(point);
        const auto width = std::min(frame.right - frame.left, work.right - work.left);
        const auto height = std::min(frame.bottom - frame.top, work.bottom - work.top);
        SetWindowPos(raw->window,
                     nullptr,
                     std::clamp(point.x - 32, work.left, work.right - width),
                     std::clamp(point.y - 12, work.top, work.bottom - height),
                     width,
                     height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        SetTitle(*raw);
        return raw;
    }
    bool PrepareDock(Host& host, POINT point) {
        auto* tab = Tab(host.tab);
        TerminalTabPlacement placement;
        if (!tab || tab->host_id != host.id || tab->moving || tab->closing ||
            !DropAt(point, placement, host.id))
            return false;
        host.pending_dock = DockRequest{tab->id, tab->generation, host.gesture, point, placement};
        return true;
    }
    bool PostDock(Host& host) {
        if (!host.pending_dock)
            return false;
        if (!PostMessageW(dispatch_window, kDockMessage, static_cast<WPARAM>(host.id), 0)) {
            host.pending_dock.reset();
            return false;
        }
        return true;
    }
    static LRESULT CALLBACK DispatchProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self && message == kDockMessage) {
            auto* host = self->HostFor(static_cast<TerminalHostId>(wparam));
            if (!host || !host->pending_dock)
                return 0;
            const auto request = std::exchange(host->pending_dock, std::nullopt).value();
            auto* tab = self->Tab(request.tab);
            TerminalTabPlacement current;
            if (tab && tab->host_id == host->id && tab->generation == request.tab_generation &&
                host->gesture == request.gesture && !host->in_move && !host->cancelled &&
                IsWindowEnabled(host->window) && !IsZoomed(host->window) &&
                !IsIconic(host->window) && self->DropAt(request.point, current, host->id) &&
                current.group == request.placement.group) {
                auto stable = request.placement;
                if (stable.before_tab_id != 0) {
                    const auto target = self->main_page->PlacementForTab(stable.before_tab_id);
                    if (!target || target->group != stable.group)
                        return 0;
                    stable.index = target->index;
                } else {
                    stable.index = self->main_page->pane_count();
                }
                self->api.AttachTab(request.tab, stable);
            }
            return 0;
        }
        if (message == WM_NCDESTROY)
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        return DefWindowProcW(window, message, wparam, lparam);
    }
    static LRESULT CALLBACK HostProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* host = reinterpret_cast<Host*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            host = static_cast<Host*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            host->window = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(host));
        }
        if (!host)
            return DefWindowProcW(window, message, wparam, lparam);
        auto& self = *host->owner;
        try {
            switch (message) {
            case WM_NCCALCSIZE: {
                // 标题及按钮统一在客户区绘制，不再预留原生图标或额外一圈系统外框。
                auto* bounds = wparam ? &reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam)->rgrc[0]
                                      : reinterpret_cast<RECT*>(lparam);
                if (bounds && IsZoomed(window)) {
                    MONITORINFO monitor{sizeof(monitor)};
                    // 最大化外框可能越过相邻屏幕几像素，不能用左上角点误选另一台显示器。
                    if (GetMonitorInfoW(MonitorFromRect(bounds, MONITOR_DEFAULTTONEAREST),
                                        &monitor)) {
                        bounds->left = std::max(bounds->left, monitor.rcWork.left);
                        bounds->top = std::max(bounds->top, monitor.rcWork.top);
                        bounds->right = std::min(bounds->right, monitor.rcWork.right);
                        bounds->bottom = std::min(bounds->bottom, monitor.rcWork.bottom);
                    }
                }
                return 0;
            }
            case WM_NCHITTEST:
                return HitTest(window, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            case WM_NCACTIVATE:
                InvalidateCaption(window);
                if (!IsIconic(window))
                    return DefWindowProcW(window, message, wparam, -1);
                break;
            case WM_NCPAINT:
                if (!IsIconic(window))
                    return 0;
                break;
            case WM_SETTEXT: {
                const auto result = DefWindowProcW(window, message, wparam, lparam);
                InvalidateCaption(window);
                return result;
            }
            case WM_GETMINMAXINFO: {
                auto* limits = reinterpret_cast<MINMAXINFO*>(lparam);
                const auto dpi = detail::WindowDpi(window);
                const auto minimum = FrameForClient(
                    window, detail::ScaleForDpi(480, dpi), detail::ScaleForDpi(300, dpi));
                RECT bounds{};
                GetWindowRect(window, &bounds);
                const auto work = WorkArea({bounds.left, bounds.top});
                limits->ptMinTrackSize.x =
                    std::min(minimum.right - minimum.left, work.right - work.left);
                limits->ptMinTrackSize.y =
                    std::min(minimum.bottom - minimum.top, work.bottom - work.top);
                return 0;
            }
            case WM_CLOSE:
                if (auto* tab = self.Tab(host->tab);
                    self.enabled && !self.stopping && tab && tab->host_id == host->id)
                    self.api.CloseTab(host->tab);
                return 0;
            case WM_SIZE:
                if (wparam == SIZE_MAXIMIZED || wparam == SIZE_MINIMIZED) {
                    host->cancelled = true;
                    host->pending_dock.reset();
                    ++host->gesture;
                }
                if (wparam != SIZE_MINIMIZED)
                    self.Layout(*host);
                InvalidateCaption(window);
                return 0;
            case WM_DPICHANGED: {
                auto* tab = self.Tab(host->tab);
                HostMoveScope moving(tab && tab->control ? tab->control.get() : nullptr);
                const auto& suggested = *reinterpret_cast<const RECT*>(lparam);
                SetWindowPos(window,
                             nullptr,
                             suggested.left,
                             suggested.top,
                             suggested.right - suggested.left,
                             suggested.bottom - suggested.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                if (tab) {
                    self.SelectorFont(*host, *tab);
                    self.Layout(*host);
                }
                RefreshCaptionFont(*host);
                InvalidateCaption(window);
                return 0;
            }
            case WM_SETFOCUS:
                if (auto* tab = self.Tab(host->tab); tab && !tab->moving && !tab->closing)
                    SetFocus(tab->control->hwnd());
                return 0;
            case WM_ENABLE:
                if (!wparam)
                    self.CancelCaptionPress(*host, true);
                if (wparam && !self.enabled) {
                    host->restore_enabled = true; // modal结束的恢复意图延迟到全局取消后生效。
                    EnableWindow(window, FALSE);
                }
                InvalidateCaption(window);
                return 0;
            case WM_LBUTTONDOWN:
                self.BeginCaptionPress(
                    *host, ButtonAt(window, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)}));
                return 0;
            case WM_LBUTTONUP:
                self.EndCaptionPress(*host, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
                return 0;
            case WM_NCLBUTTONUP: {
                POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                ScreenToClient(window, &point);
                if (host->pressed != CaptionButton::None) {
                    self.EndCaptionPress(*host, point);
                    return 0;
                }
                break;
            }
            case WM_MOUSEMOVE:
                self.HoverCaption(*host, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)}, false);
                return 0;
            case WM_NCMOUSEMOVE: {
                POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                ScreenToClient(window, &point);
                self.HoverCaption(*host, point, true);
                break; // 最大化区保留系统非客户区悬停处理（Win11 Snap）。
            }
            case WM_MOUSELEAVE:
            case WM_NCMOUSELEAVE:
                if (std::exchange(host->hovered, CaptionButton::None) != CaptionButton::None)
                    InvalidateCaption(window);
                return 0;
            case WM_CAPTURECHANGED:
                self.CancelCaptionPress(*host, false);
                return 0;
            case WM_KEYDOWN:
                if (wparam == VK_ESCAPE && host->pressed != CaptionButton::None) {
                    self.CancelCaptionPress(*host, true);
                    return 0;
                }
                break;
            case WM_COMMAND:
                if (auto* tab = self.Tab(host->tab);
                    tab && !tab->moving && !tab->closing && HIWORD(wparam) == CBN_SELCHANGE &&
                    reinterpret_cast<HWND>(lparam) == tab->encoding_selector) {
                    const auto selected = SendMessageW(tab->encoding_selector, CB_GETCURSEL, 0, 0);
                    if (tab->encoding_selectable && (selected == 0 || selected == 1))
                        tab->control->SetTransportEncoding(
                            selected == 0 ? terminal::TerminalEncoding::Utf8
                                          : terminal::TerminalEncoding::Gb18030);
                    SetFocus(tab->control->hwnd());
                }
                return 0;
            case WM_NCLBUTTONDOWN: {
                if (wparam == HTMAXBUTTON) {
                    self.BeginCaptionPress(*host, CaptionButton::Maximize);
                    return 0;
                }
                const auto id = host->id;
                host->pending_dock.reset();
                ++host->gesture;
                const bool observe = wparam == HTCAPTION && self.enabled && self.BeginGestureHook();
                host->caption_pending = observe;
                const auto result = DefWindowProcW(window, message, wparam, lparam);
                // 这里已退出最外层原生move loop。退出通知内只保存candidate，不能pump时销毁源窗。
                if (observe)
                    self.EndGestureHook();
                if (auto* current = self.HostFor(id)) {
                    current->caption_pending = false;
                    if (current->pending_dock && !current->in_move && !current->cancelled)
                        self.PostDock(*current);
                }
                return result;
            }
            case WM_NCLBUTTONDBLCLK:
                if (wparam == HTMAXBUTTON)
                    return 0; // 首次按下已处理，不能双击额外执行一次原生按钮动作。
                host->caption_pending = false;
                host->cancelled = true;
                host->pending_dock.reset();
                ++host->gesture;
                break;
            case WM_SYSCOMMAND:
                if ((wparam & 0xfff0) == kPinSystemCommand) {
                    host->pending_dock.reset();
                    host->caption_pending = false;
                    host->cancelled = true;
                    ++host->gesture;
                    self.ClearHint();
                    self.TogglePin(*host);
                    return 0;
                }
                if ((wparam & 0xfff0) != SC_MOVE || !host->caption_pending) {
                    host->caption_pending = false;
                    host->cancelled = true;
                    host->pending_dock.reset();
                    ++host->gesture;
                    self.ClearHint();
                }
                break;
            case WM_ENTERSIZEMOVE:
                ++host->gesture;
                host->in_move = true;
                host->caption_gesture = host->caption_pending && !IsZoomed(window);
                host->cancelled = false;
                host->released = host->moved = false;
                host->pending_dock.reset();
                GetWindowRect(window, &host->initial_rect);
                self.moving_host = host->id;
                break;
            case WM_MOVING:
                if (host->caption_gesture && lparam) {
                    const auto& next = *reinterpret_cast<RECT*>(lparam);
                    host->moved |=
                        next.left != host->initial_rect.left || next.top != host->initial_rect.top;
                }
                break;
            case WM_SIZING:
            case WM_CANCELMODE:
                self.CancelCaptionPress(*host, true);
                host->cancelled = true;
                self.ClearHint();
                break;
            case WM_EXITSIZEMOVE: {
                const bool accepted = host->in_move && host->caption_gesture && host->moved &&
                                      !host->cancelled && !IsZoomed(window) && !IsIconic(window) &&
                                      (host->released || !(GetAsyncKeyState(VK_LBUTTON) & 0x8000));
                host->in_move = false;
                host->caption_pending = false;
                self.moving_host = 0;
                self.ClearHint();
                POINT point{};
                if (accepted && GetCursorPos(&point))
                    self.PrepareDock(*host, point); // 此处不post；最外层DefWindowProc返回后才投递。
                break;
            }
            case WM_THEMECHANGED:
                detail::EnableDarkTitleBar(window);
                RefreshCaptionFont(*host);
                if (auto* tab = self.Tab(host->tab)) {
                    tab->control->ApplyTheme();
                    SendMessageW(tab->encoding_selector, WM_THEMECHANGED, 0, 0);
                }
                InvalidateRect(window, nullptr, FALSE);
                return 0;
            case WM_STYLECHANGED:
                if (wparam == GWL_EXSTYLE) {
                    CheckMenuItem(GetSystemMenu(window, FALSE),
                                  kPinSystemCommand,
                                  MF_BYCOMMAND | (Pinned(window) ? MF_CHECKED : MF_UNCHECKED));
                    InvalidateCaption(window);
                }
                break;
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT paint{};
                const auto dc = BeginPaint(window, &paint);
                RECT bounds{};
                GetClientRect(window, &bounds);
                const auto brush = CreateSolidBrush(theme::TerminalBackgroundColor());
                FillRect(dc, &bounds, brush);
                DeleteObject(brush);
                DrawCaption(*host, dc);
                EndPaint(window, &paint);
                return 0;
            }
            case WM_PRINTCLIENT:
                DrawCaption(*host, reinterpret_cast<HDC>(wparam));
                return 0;
            case WM_NCDESTROY:
                if (self.moving_host == host->id)
                    self.moving_host = 0;
                host->window = nullptr;
                SetWindowLongPtrW(window, GWLP_USERDATA, 0);
                break;
            }
        } catch (...) {
            OutputDebugStringW(L"SLink: terminal host UI update deferred.\n");
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }
};

TerminalWorkspace::TerminalWorkspace() : impl_(std::make_unique<Impl>(*this)) {}
TerminalWorkspace::~TerminalWorkspace() {
    ShutdownViews();
}
void TerminalWorkspace::SetMainPage(TerminalPage* page) noexcept {
    impl_->main_page = page;
}
void TerminalWorkspace::SetMainWindow(HWND window) noexcept {
    impl_->main_window = window;
}
void TerminalWorkspace::SetCreatedCallback(TabCallback callback) {
    impl_->created = std::move(callback);
}
void TerminalWorkspace::SetClosingCallback(TabCallback callback) {
    impl_->closing = std::move(callback);
}
void TerminalWorkspace::SetErrorCallback(ErrorCallback callback) {
    impl_->error = std::move(callback);
}
TerminalHostId TerminalWorkspace::main_host_id() const noexcept {
    return impl_->main_host;
}
TerminalTab* TerminalWorkspace::FindTab(TerminalTabId id) noexcept {
    return impl_->Tab(id);
}
const TerminalTab* TerminalWorkspace::FindTab(TerminalTabId id) const noexcept {
    return impl_->Tab(id);
}
TerminalTabId TerminalWorkspace::TabIdFor(const TerminalControl& control) const noexcept {
    for (const auto& [id, tab] : impl_->tabs)
        if (tab->control.get() == &control)
            return id;
    return 0;
}
HWND TerminalWorkspace::OwnerFor(TerminalTabId id) const noexcept {
    const auto* tab = impl_->Tab(id);
    if (!tab)
        return nullptr;
    if (tab->host_id == impl_->main_host)
        return impl_->MainOwner();
    const auto* host = impl_->HostFor(tab->host_id);
    return host && IsWindow(host->window) ? host->window : nullptr;
}
HWND TerminalWorkspace::OwnerFor(const TerminalControl& control) const noexcept {
    return OwnerFor(TabIdFor(control));
}
TerminalTabId TerminalWorkspace::AddTab(TerminalTab&& tab, TerminalPage& page) {
    if (!impl_->OnUiThread() || impl_->stopping || !tab.control || !IsWindow(tab.control->hwnd()) ||
        (impl_->main_page && impl_->main_page != &page))
        throw std::invalid_argument("Terminal tab owner is unavailable");
    if (!impl_->main_page)
        impl_->main_page = &page;
    const auto id = AllocateId(next_tab_id);
    const auto [slot, inserted] = impl_->tabs.try_emplace(id);
    try {
        slot->second = std::make_unique<TerminalTab>(std::move(tab));
    } catch (...) {
        impl_->tabs.erase(slot);
        throw;
    }
    slot->second->id = id;
    slot->second->host_id = impl_->main_host;
    RebalanceScrollback();
    return id;
}
void TerminalWorkspace::NotifyCreated(TerminalTabId id) noexcept {
    auto* tab = impl_->Tab(id);
    if (tab && impl_->created) {
        try {
            impl_->created(id, *tab->control);
        } catch (...) {
            impl_->Report(L"终端已创建，但初始化通知未能完成。");
        }
    }
}
void TerminalWorkspace::RebalanceScrollback() {
    if (impl_->tabs.empty())
        return;
    const auto limit = kMaximumTotalScrollbackBytes / impl_->tabs.size();
    for (auto& [id, tab] : impl_->tabs) {
        (void)id;
        try {
            tab->control->SetScrollbackByteLimit(limit);
        } catch (...) {
            OutputDebugStringW(L"SLink: terminal scrollback budget update deferred.\n");
        }
    }
}

bool TerminalWorkspace::CloseTab(TerminalTabId id) {
    auto* tab = impl_->Tab(id);
    if (!impl_->OnUiThread() || !impl_->enabled || impl_->stopping || !tab || tab->moving ||
        tab->closing)
        return false;
    tab->closing = true;
    const auto host_id = tab->host_id;
    try {
        if (host_id == impl_->main_host && impl_->main_page &&
            !impl_->main_page->PrepareTabMove(id)) {
            tab->closing = false;
            return false;
        }
        if (impl_->closing)
            impl_->closing(id, *tab->control); // 原控件仍活着，先停止并join它自己的会话。
    } catch (...) {
        tab->closing = false;
        impl_->Report(L"无法关闭此终端，连接和现有内容已保留。", OwnerFor(id));
        return false;
    }
    if (host_id == impl_->main_host && impl_->main_page)
        (void)impl_->main_page->ExtractTabSlot(id);
    impl_->tabs.erase(id);
    if (host_id != impl_->main_host)
        impl_->hosts.erase(host_id); // 先销毁控件，再销毁其原生父窗。
    impl_->RetireEmptyHosts();
    impl_->ReleaseInfrastructure();
    RebalanceScrollback();
    if (host_id == impl_->main_host && impl_->main_page) {
        try {
            impl_->main_page->RefreshTabs();
        } catch (...) {
            InvalidateRect(impl_->main_page->hwnd(), nullptr, FALSE);
        }
    }
    return true;
}

bool TerminalWorkspace::DetachTab(TerminalTabId id, POINT screen_point) {
    auto* tab = impl_->Tab(id);
    if (!impl_->OnUiThread() || !impl_->enabled || impl_->stopping || !tab || tab->moving ||
        tab->closing || !tab->assigned || tab->host_id != impl_->main_host || !impl_->main_page)
        return false;
    const auto old_focus = GetFocus();
    const auto old_parent = GetParent(tab->control->hwnd());
    const auto old_selector_parent = GetParent(tab->encoding_selector);
    Impl::Host* host{};
    std::optional<TerminalTabPlacement> original;
    bool begun{};
    tab->moving = true;
    ++tab->generation;
    try {
        host = impl_->CreateHost(*tab, screen_point);
        if (!host || !impl_->main_page->PrepareTabMove(id))
            throw std::runtime_error("Cannot create terminal host");
        CloseSelectorPopup(*tab);
        original = impl_->main_page->ExtractTabSlot(id);
        if (!original)
            throw std::runtime_error("Terminal tab changed during detach");
        tab->control->BeginHostMove();
        begun = true;
        impl_->BeginParentSteps();
        if (!impl_->ParentStep(tab->control->hwnd(), host->window) ||
            (tab->encoding_selector && !impl_->ParentStep(tab->encoding_selector, host->window)))
            throw std::runtime_error("Cannot reparent terminal controls");
        tab->host_id = host->id;
        impl_->SelectorFont(*host, *tab);
        impl_->Layout(*host);
        tab->control->Show(true);
        tab->control->EndHostMove(false);
        begun = false;
        tab->moving = false;
        ShowWindow(host->window, SW_SHOWNORMAL);
        SetForegroundWindow(host->window);
        SetFocus(tab->control->hwnd());
        try {
            impl_->main_page->RefreshTabs();
        } catch (...) {
            InvalidateRect(impl_->main_page->hwnd(), nullptr, FALSE);
        }
        return true;
    } catch (...) {
        const bool restored_control = GetParent(tab->control->hwnd()) == old_parent ||
                                      Reparent(tab->control->hwnd(), old_parent);
        const bool restored_selector = !tab->encoding_selector ||
                                       GetParent(tab->encoding_selector) == old_selector_parent ||
                                       Reparent(tab->encoding_selector, old_selector_parent);
        const bool restored = restored_control && restored_selector;
        bool recovered_detached{};
        if (!restored && host && IsWindow(host->window)) {
            // 系统若连逆向SetParent也拒绝，尽量把两个控件收拢到仍有效的目标宿主。
            // 不得把实际仍在浮窗中的终端谎报为main，再隐藏/销毁它的父窗口。
            Reparent(tab->control->hwnd(), host->window);
            if (tab->encoding_selector)
                Reparent(tab->encoding_selector, host->window);
            recovered_detached = GetParent(tab->control->hwnd()) == host->window;
        }
        tab->host_id = recovered_detached ? host->id : impl_->main_host;
        if (!recovered_detached && original)
            (void)impl_->main_page->InsertTabSlot(id, *original);
        if (recovered_detached) {
            try {
                impl_->SelectorFont(*host, *tab);
                impl_->Layout(*host);
                tab->control->Show(true);
            } catch (...) {}
            if (tab->encoding_selector && GetParent(tab->encoding_selector) != host->window)
                ShowWindow(tab->encoding_selector, SW_HIDE);
        }
        if (begun)
            tab->control->EndHostMove(false);
        tab->moving = false;
        if (recovered_detached)
            ShowWindow(host->window, SW_SHOWNORMAL);
        // 只有确定没有存活child仍依赖该父窗才回收；主控件恢复源页但selector仍在旧父窗
        // 的极端情况，也会保留父窗至该Tab关闭，避免销毁尚由Tab唯一拥有的HWND。
        impl_->RetireEmptyHosts();
        impl_->ReleaseInfrastructure();
        try {
            impl_->main_page->RefreshTabs();
        } catch (...) {}
        if (recovered_detached)
            SetFocus(tab->control->hwnd());
        else if (IsWindow(old_focus))
            SetFocus(old_focus);
        impl_->Report(recovered_detached ? L"原窗口恢复受到系统限制，连接已保留在可用的独立终端中。"
                                         : L"无法创建独立终端窗口，原连接和标签已保留。",
                      recovered_detached ? host->window : impl_->MainOwner());
        return false;
    }
}

bool TerminalWorkspace::AttachTab(TerminalTabId id, const TerminalTabPlacement& placement) {
    auto* tab = impl_->Tab(id);
    if (!impl_->OnUiThread() || !impl_->enabled || impl_->stopping || !tab || tab->moving ||
        tab->closing || tab->host_id == impl_->main_host || !impl_->main_page)
        return false;
    auto* host = impl_->HostFor(tab->host_id);
    if (!host || !IsWindow(host->window) || !IsWindowEnabled(host->window))
        return false;
    const auto old_focus = GetFocus();
    const auto host_id = host->id;
    bool begun{}, inserted{};
    tab->moving = true;
    ++tab->generation;
    host->pending_dock.reset();
    try {
        if (!impl_->main_page->PrepareTabInsert())
            throw std::runtime_error("Cannot prepare main terminal tab");
        CloseSelectorPopup(*tab);
        tab->control->BeginHostMove();
        begun = true;
        impl_->BeginParentSteps();
        if (!impl_->ParentStep(tab->control->hwnd(), impl_->main_page->hwnd()) ||
            (tab->encoding_selector &&
             !impl_->ParentStep(tab->encoding_selector, impl_->main_page->hwnd())))
            throw std::runtime_error("Cannot restore terminal controls");
        if (!impl_->main_page->InsertTabSlot(id, placement))
            throw std::runtime_error("Cannot insert main terminal tab");
        inserted = true;
        tab->host_id = impl_->main_host;
    } catch (...) {
        if (inserted)
            (void)impl_->main_page->ExtractTabSlot(id);
        const bool restored_control = GetParent(tab->control->hwnd()) == host->window ||
                                      Reparent(tab->control->hwnd(), host->window);
        const bool restored_selector = !tab->encoding_selector ||
                                       GetParent(tab->encoding_selector) == host->window ||
                                       Reparent(tab->encoding_selector, host->window);
        bool recovered_main{};
        if (!restored_control || !restored_selector) {
            Reparent(tab->control->hwnd(), impl_->main_page->hwnd());
            if (tab->encoding_selector)
                Reparent(tab->encoding_selector, impl_->main_page->hwnd());
            recovered_main = GetParent(tab->control->hwnd()) == impl_->main_page->hwnd() &&
                             impl_->main_page->InsertTabSlot(id, placement);
        }
        tab->host_id = recovered_main ? impl_->main_host : host_id;
        if (!recovered_main) {
            try {
                impl_->SelectorFont(*host, *tab);
                impl_->Layout(*host);
                tab->control->Show(true);
            } catch (...) {}
            if (tab->encoding_selector && GetParent(tab->encoding_selector) != host->window)
                ShowWindow(tab->encoding_selector, SW_HIDE);
        } else if (tab->encoding_selector && GetParent(tab->encoding_selector) == host->window) {
            ShowWindow(host->window, SW_HIDE);
        }
        if (begun)
            tab->control->EndHostMove(false);
        tab->moving = false;
        try {
            impl_->main_page->RefreshTabs();
        } catch (...) {}
        if (recovered_main)
            SetFocus(tab->control->hwnd());
        else if (IsWindow(old_focus))
            SetFocus(old_focus);
        impl_->RetireEmptyHosts();
        impl_->ReleaseInfrastructure();
        impl_->Report(recovered_main ? L"独立窗口恢复受到系统限制，连接已保留在主窗口标签中。"
                                     : L"无法移回主窗口，独立终端和连接已保留。",
                      recovered_main ? impl_->MainOwner() : OwnerFor(id));
        return false;
    }
    // Insert+host_id是提交点。此后Surface/提示文字分配失败只延期布局，不能再次提取
    // 目标slot来“回滚”，否则会丢失主页面原来的活动组、比例和滚动位置。
    try {
        impl_->main_page->RefreshTabs();
        impl_->main_page->RevealTab(id);
    } catch (...) {
        RECT bounds{};
        GetClientRect(impl_->main_page->hwnd(), &bounds);
        PostMessageW(impl_->main_page->hwnd(),
                     WM_SIZE,
                     SIZE_RESTORED,
                     MAKELPARAM(bounds.right, bounds.bottom));
        InvalidateRect(impl_->main_page->hwnd(), nullptr, FALSE);
    }
    tab->control->EndHostMove(false);
    begun = false;
    tab->moving = false;
    impl_->hosts.erase(host_id);
    impl_->ReleaseInfrastructure();
    SetForegroundWindow(impl_->MainOwner());
    SetFocus(tab->control->hwnd());
    return true;
}

void TerminalWorkspace::UpdateState(TerminalControl& control, ViewState state) {
    auto* tab = FindTab(TabIdFor(control));
    if (!tab)
        return;
    tab->view_state = std::move(state);
    if (tab->host_id == impl_->main_host && impl_->main_page)
        impl_->main_page->SetPaneViewState(control, tab->view_state);
    else if (auto* host = impl_->HostFor(tab->host_id))
        impl_->SetTitle(*host);
}
void TerminalWorkspace::SetEnabled(bool enabled) noexcept {
    if (impl_->enabled == enabled)
        return;
    impl_->enabled = enabled;
    if (!enabled)
        impl_->ClearHint();
    for (auto& [id, host] : impl_->hosts) {
        (void)id;
        if (!IsWindow(host->window))
            continue;
        if (!enabled) {
            host->frozen = true;
            host->restore_enabled = IsWindowEnabled(host->window) != FALSE;
            // 独立窗没有main owner，退出检查时不能以topmost遮住主窗口的保存/确认弹窗。
            host->restore_topmost = Impl::Pinned(host->window);
            if (host->restore_topmost)
                SetWindowPos(host->window,
                             HWND_NOTOPMOST,
                             0,
                             0,
                             0,
                             0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            EnableWindow(host->window, FALSE);
        } else if (host->frozen) {
            host->frozen = false;
            if (std::exchange(host->restore_topmost, false))
                SetWindowPos(host->window,
                             HWND_TOPMOST,
                             0,
                             0,
                             0,
                             0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (host->restore_enabled)
                EnableWindow(host->window, TRUE);
        }
    }
}
void TerminalWorkspace::ApplyTheme() {
    for (auto& [id, host] : impl_->hosts) {
        (void)id;
        if (host->window)
            SendMessageW(host->window, WM_THEMECHANGED, 0, 0);
    }
}
bool TerminalWorkspace::HandleMouseWheel(WPARAM keys_and_delta, LPARAM screen_point) {
    if (!impl_->enabled || impl_->stopping)
        return false;
    const POINT point{GET_X_LPARAM(screen_point), GET_Y_LPARAM(screen_point)};
    const auto hit = WindowFromPoint(point);
    const auto actual_root = GetAncestor(hit, GA_ROOT);
    for (const auto& [id, host] : impl_->hosts) {
        auto* tab = impl_->Tab(host->tab);
        RECT bounds{};
        if (actual_root == host->window && tab && tab->host_id == id && !tab->moving &&
            !tab->closing && IsWindowVisible(host->window) && IsWindowEnabled(host->window) &&
            !IsIconic(host->window) &&
            (hit == tab->control->hwnd() || IsChild(tab->control->hwnd(), hit)) &&
            GetWindowRect(tab->control->hwnd(), &bounds) && PtInRect(&bounds, point)) {
            SendMessageW(tab->control->hwnd(), WM_MOUSEWHEEL, keys_and_delta, screen_point);
            return true;
        }
    }
    return actual_root == impl_->MainOwner() && impl_->main_page &&
           IsWindowVisible(impl_->main_page->hwnd()) && IsWindowEnabled(impl_->MainOwner()) &&
           impl_->main_page->HandleMouseWheel(keys_and_delta, screen_point);
}
bool TerminalWorkspace::RouteMessage(MSG& message) {
    if (message.message == WM_MOUSEWHEEL && HandleMouseWheel(message.wParam, message.lParam))
        return true;
    const auto root = GetAncestor(message.hwnd, GA_ROOT);
    Impl::Host* host{};
    for (const auto& [id, candidate] : impl_->hosts) {
        (void)id;
        if (candidate->window == root) {
            host = candidate.get();
            break;
        }
    }
    if (!host)
        return false;
    const bool system_input = message.message == WM_SYSKEYDOWN || message.message == WM_SYSKEYUP ||
                              message.message == WM_SYSCHAR;
    if (system_input) {
        const bool alt =
            (message.lParam & (LPARAM{1} << 29)) != 0 || (GetKeyState(VK_MENU) & 0x8000) != 0;
        const bool modified =
            (GetKeyState(VK_CONTROL) & 0x8000) != 0 || (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (alt && !modified) {
            // 独立窗口的系统快捷键先于终端编解码/TranslateMessage处理。保留其它Alt组合
            // 和Ctrl+Alt(AltGr)远端输入；SYSCHAR的字符值不能拿VK_F4(恰好为's')比较。
            if ((message.message == WM_SYSKEYDOWN || message.message == WM_SYSKEYUP) &&
                (message.wParam == VK_F4 || message.wParam == VK_SPACE)) {
                if (message.message == WM_SYSKEYDOWN && !(message.lParam & (LPARAM{1} << 30)) &&
                    impl_->enabled && !impl_->stopping && IsWindowEnabled(host->window)) {
                    const auto window = host->window;
                    const auto command = message.wParam == VK_F4 ? SC_CLOSE : SC_KEYMENU;
                    // 原生菜单会运行嵌套消息循环，甚至关闭此Host；发送后不能再访问host指针。
                    SendMessageW(window,
                                 WM_SYSCOMMAND,
                                 command,
                                 command == SC_KEYMENU ? static_cast<LPARAM>(VK_SPACE) : 0);
                }
                return true;
            }
            if (message.message == WM_SYSCHAR && message.wParam == L' ')
                return true; // 兼容已经排队的Alt+Space字符，菜单返回/ALT松开后依旧按消息上下文识别。
        }
    }
    if (message.message == WM_KEYDOWN && message.wParam == VK_ESCAPE &&
        host->pressed != CaptionButton::None) {
        impl_->CancelCaptionPress(*host, true);
        return true; // 按钮捕获期间的Esc不落到仍持有键盘焦点的远端终端。
    }
    if (message.message == WM_MOUSEWHEEL) {
        // 焦点窗可能仍收到其它自有控件/selector popup上方的滚轮。交还真实控件，
        // 但绝不把事件送往被遮挡终端，也不向外部应用跨进程转发输入。
        const POINT point{GET_X_LPARAM(message.lParam), GET_Y_LPARAM(message.lParam)};
        const auto hit = WindowFromPoint(point);
        const auto hit_root = GetAncestor(hit, GA_ROOT);
        const auto owner_root = GetAncestor(GetWindow(hit_root, GW_OWNER), GA_ROOT);
        const auto main_owner = impl_->MainOwner();
        bool owned = main_owner && (hit_root == main_owner || owner_root == main_owner);
        for (const auto& [id, candidate] : impl_->hosts) {
            (void)id;
            owned |= candidate->window &&
                     (hit_root == candidate->window || owner_root == candidate->window);
        }
        if (hit && owned) {
            if (hit == message.hwnd)
                DispatchMessageW(&message);
            else
                SendMessageW(hit, WM_MOUSEWHEEL, message.wParam, message.lParam);
        }
        return true;
    }
    if (message.message == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000) &&
        (GetKeyState(VK_SHIFT) & 0x8000)) {
        if (message.wParam == 'W') {
            CloseTab(host->tab);
            return true;
        }
        if (message.wParam == 'D')
            return true; // 单终端宿主不能误触发主页面分屏。
    }
    TranslateMessage(&message);
    DispatchMessageW(&message);
    return true;
}
void TerminalWorkspace::UnregisterMainPage(TerminalPage& page) noexcept {
    if (impl_->main_page != &page)
        return;
    impl_->main_page = nullptr; // 之后的析构/迟到dock绝不访问正在销毁的Page。
    impl_->ClearHint();
    for (;;) {
        const auto found =
            std::find_if(impl_->tabs.begin(), impl_->tabs.end(), [&](const auto& entry) {
                return entry.second->host_id == impl_->main_host;
            });
        if (found == impl_->tabs.end())
            break;
        const auto id = found->first;
        found->second->closing = true;
        // 与原Page析构约定一致：视图注销不是用户关闭，不再调用外部Closing回调。
        // 其捕获变量可能已按栈/成员顺序析构；业务所有者必须先停止会话再销毁视图。
        // 显式CloseTab才发通知，Application正常退出和异常析构都已先解除这些回调。
        impl_->tabs.erase(id);
    }
    impl_->RetireEmptyHosts();
    impl_->ReleaseInfrastructure();
    RebalanceScrollback();
}
void TerminalWorkspace::ShutdownViews() noexcept {
    if (!impl_ || impl_->stopping)
        return;
    impl_->stopping = true;
    impl_->enabled = false;
    impl_->ClearHint();
    // Application已停止会话；清除回调后，不让视图析构反向访问已释放的控制器。
    impl_->created = {};
    impl_->closing = {};
    while (!impl_->tabs.empty()) {
        const auto id = impl_->tabs.begin()->first;
        if (impl_->main_page && impl_->tabs.begin()->second->host_id == impl_->main_host)
            (void)impl_->main_page->ExtractTabSlot(id);
        impl_->tabs.erase(id);
    }
    impl_->main_page = nullptr;
    impl_->hosts.clear();
    impl_->ReleaseInfrastructure();
}
std::size_t TerminalWorkspace::tab_count() const noexcept {
    return impl_->tabs.size();
}
std::size_t TerminalWorkspace::detached_window_count() const noexcept {
    return impl_->hosts.size();
}

#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
RECT TerminalWorkspaceTestAccess::CaptionButtonBounds(TerminalWorkspace& workspace,
                                                      TerminalTabId id,
                                                      unsigned button) {
    const auto* tab = workspace.impl_->Tab(id);
    const auto* host = tab ? workspace.impl_->HostFor(tab->host_id) : nullptr;
    return host && button < 4 ? TerminalWorkspace::Impl::ButtonBounds(
                                    host->window, static_cast<CaptionButton>(button))
                              : RECT{};
}
int TerminalWorkspaceTestAccess::CaptionHeight(TerminalWorkspace& workspace, TerminalTabId id) {
    const auto* tab = workspace.impl_->Tab(id);
    const auto* host = tab ? workspace.impl_->HostFor(tab->host_id) : nullptr;
    return host ? TerminalWorkspace::Impl::CaptionHeight(host->window) : 0;
}
void TerminalWorkspaceTestAccess::FailWindowCreation(TerminalWorkspace& workspace, unsigned count) {
    workspace.impl_->failed_windows = count;
}
void TerminalWorkspaceTestAccess::FailReparent(TerminalWorkspace& workspace, unsigned step) {
    workspace.impl_->fail_reparent_step = step;
    workspace.impl_->reparent_step = 0;
}
bool TerminalWorkspaceTestAccess::CaptionDrop(TerminalWorkspace& workspace,
                                              TerminalTabId id,
                                              POINT screen_point,
                                              bool cancelled,
                                              bool sizing) {
    auto* tab = workspace.impl_->Tab(id);
    auto* host = tab ? workspace.impl_->HostFor(tab->host_id) : nullptr;
    if (!host)
        return false;
    ++host->gesture;
    host->in_move = false;
    host->cancelled = cancelled || sizing;
    if (host->cancelled)
        return false;
    return workspace.impl_->PrepareDock(*host, screen_point) && workspace.impl_->PostDock(*host);
}
#endif

} // namespace SLink::ui
