// 账户密码的按需查看与受保护的剪贴板复制。窗口列表只缓存服务器元数据，
// 显示中的密码放在 SecureBuffer，永不进入表格 Provider、窗口标题、日志或 UiSurface 文本。
#include "app/account_passwords.hpp"
#include "app/server_manager_dialog.hpp"
#include "storage/crash_reporter.h"
#include "ui/retained_ui.hpp"
#include "ui/table_control.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>
#include <windowsx.h>

namespace SLink::app {
namespace {
using storage::StorageErrc;
using storage::StorageStatus;
template <typename T> using Result = storage::StorageResult<T>;

StorageStatus PasswordError(StorageErrc code, const wchar_t* message) {
    return StorageStatus::Error(code, message);
}
bool HasPassword(const storage::ServerProfile& profile) {
    return profile.credential_ref &&
           (profile.authentication == storage::AuthenticationKind::Password ||
            profile.authentication == storage::AuthenticationKind::KeyboardInteractive);
}
std::wstring Wide(std::string_view text) {
    if (text.empty())
        return {};
    const auto count = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!count)
        return L"（无效文本）";
    std::wstring value(count, L'\0');
    MultiByteToWideChar(CP_UTF8,
                        MB_ERR_INVALID_CHARS,
                        text.data(),
                        static_cast<int>(text.size()),
                        value.data(),
                        count);
    return value;
}
Result<storage::SecureBuffer> WidePassword(std::span<const std::byte> bytes) {
    const auto* data = reinterpret_cast<const char*>(bytes.data());
    const int count =
        bytes.empty()
            ? 0
            : MultiByteToWideChar(
                  CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(bytes.size()), nullptr, 0);
    if (!bytes.empty() && !count)
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::corrupt_data, L"密码文本编码无效，未显示或复制。"));
    storage::SecureBuffer value((static_cast<std::size_t>(count) + 1) * sizeof(wchar_t));
    if (count)
        MultiByteToWideChar(CP_UTF8,
                            MB_ERR_INVALID_CHARS,
                            data,
                            static_cast<int>(bytes.size()),
                            reinterpret_cast<wchar_t*>(value.bytes().data()),
                            count);
    return Result<storage::SecureBuffer>::Success(std::move(value));
}
// 可注入的剪贴板边界用于隐藏测试；测试不会打开或改写用户的真实剪贴板。
struct ClipboardApi {
    std::function<UINT(const wchar_t*)> register_format = RegisterClipboardFormatW;
    std::function<BOOL(HWND)> open = OpenClipboard;
    std::function<BOOL()> empty = EmptyClipboard;
    std::function<HANDLE(UINT, HANDLE)> set = SetClipboardData;
    std::function<BOOL()> close = CloseClipboard;
    std::function<DWORD()> sequence = GetClipboardSequenceNumber;
    std::function<HWND()> owner = GetClipboardOwner;
};
struct ClipboardLease {
    HWND owner{};
    DWORD sequence{};
    ULONGLONG expires{};
    void Clear(const ClipboardApi& api, ULONGLONG now, bool force = false) {
        if (!owner || (!force && now < expires))
            return;
        if (api.sequence() != sequence || api.owner() != owner) {
            owner = nullptr;
            return;
        }
        if (!api.open(owner))
            return; // 被占用时下一次定时器重试。
        bool done = true;
        if (api.sequence() == sequence && api.owner() == owner)
            done = api.empty() != FALSE;
        api.close();
        if (done)
            owner = nullptr;
    }
};
StorageStatus CopyPasswordProtected(HWND owner,
                                    std::span<const std::byte> password,
                                    const ClipboardApi& api,
                                    ClipboardLease& lease) {
    storage::SensitiveOperationScope sensitive;
    if (std::ranges::find(password, std::byte{}) != password.end())
        return PasswordError(StorageErrc::unsupported, L"密码包含空字符，无法作为剪贴板文本复制。");
    auto wide = WidePassword(password);
    if (!wide)
        return wide.status();
    const auto size = wide.value().size();
    const auto memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
    if (!memory)
        return PasswordError(StorageErrc::io_error, L"无法分配剪贴板内存。");
    auto* target = GlobalLock(memory);
    if (!target) {
        GlobalFree(memory);
        return PasswordError(StorageErrc::io_error, L"无法访问剪贴板内存。");
    }
    std::memcpy(target, wide.value().bytes().data(), size);
    GlobalUnlock(memory);
    const auto discard = [&] {
        if (auto* data = GlobalLock(memory)) {
            SecureZeroMemory(data, size);
            GlobalUnlock(memory);
        }
        GlobalFree(memory);
    };
    const std::array names{L"CanIncludeInClipboardHistory",
                           L"CanUploadToCloudClipboard",
                           L"ExcludeClipboardContentFromMonitorProcessing"};
    std::array<UINT, 3> formats{};
    std::array<HGLOBAL, 3> flags{};
    struct FlagsGuard {
        std::array<HGLOBAL, 3>& flags;
        ~FlagsGuard() {
            for (auto flag : flags)
                if (flag)
                    GlobalFree(flag);
        }
    } flag_guard{flags};
    for (std::size_t i = 0; i < flags.size(); ++i) {
        formats[i] = api.register_format(names[i]);
        flags[i] = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
        if (!formats[i] || !flags[i]) {
            discard();
            return PasswordError(StorageErrc::io_error, L"无法设置剪贴板隐私保护，密码未复制。");
        }
    }
    if (!api.open(owner)) {
        discard();
        return PasswordError(StorageErrc::io_error, L"剪贴板正在使用，请重试。");
    }
    bool copied = api.empty() != FALSE;
    // 必须先成功放入全部隐私标记，再发布密码；任何失败均不降级为普通复制。
    for (std::size_t i = 0; i < flags.size() && copied; ++i) {
        copied = api.set(formats[i], flags[i]) != nullptr;
        if (copied)
            flags[i] = nullptr; // 系统取得所有权。
    }
    if (copied)
        copied = api.set(CF_UNICODETEXT, memory) != nullptr;
    if (!copied)
        api.empty();
    api.close();
    if (copied)
        lease = api.owner() == owner
                    ? ClipboardLease{owner, api.sequence(), GetTickCount64() + 30000}
                    : ClipboardLease{};
    if (!copied) {
        discard();
        return PasswordError(StorageErrc::io_error, L"无法复制密码。");
    }
    return StorageStatus::Ok(); // 成功后由系统持有剪贴板数据，不再由 SLink 释放。
}

// 消息窗口没有可见界面，独立于模态账户窗口存活；关闭账户窗口后仍能按时清理。
class PasswordClipboardGuardian {
public:
    ClipboardApi api;
    ClipboardLease lease;
    HWND window{};
    ~PasswordClipboardGuardian() {
        lease.Clear(api, 0, true);
        if (window)
            DestroyWindow(window);
    }
    bool EnsureWindow() {
        if (window)
            return SetTimer(window, 1, 1000, nullptr) != 0;
        WNDCLASSW cls{};
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpfnWndProc = Proc;
        cls.lpszClassName = L"SLink.PasswordClipboard";
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
        window = CreateWindowExW(
            0, cls.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, cls.hInstance, this);
        if (!window)
            return false;
        if (SetTimer(window, 1, 1000, nullptr))
            return true;
        DestroyWindow(window);
        window = nullptr;
        return false;
    }
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self =
            reinterpret_cast<PasswordClipboardGuardian*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<PasswordClipboardGuardian*>(
                reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (msg == WM_TIMER && self) {
            self->lease.Clear(self->api, GetTickCount64());
            if (!self->lease.owner)
                KillTimer(hwnd, 1);
            return 0;
        }
        if (msg == WM_NCDESTROY) {
            KillTimer(hwnd, 1);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
};
StorageStatus CopyPassword(HWND, std::span<const std::byte> password) {
    static PasswordClipboardGuardian guardian;
    if (!guardian.EnsureWindow())
        return PasswordError(StorageErrc::io_error, L"无法启动密码剪贴板保护，未复制。");
    return CopyPasswordProtected(guardian.window, password, guardian.api, guardian.lease);
}
} // namespace

Result<storage::SecureBuffer> ReadAccountPassword(storage::ApplicationRepository& repository,
                                                  storage::Vault& vault,
                                                  const std::string& server_id) {
    auto found = repository.FindServerProfile(server_id);
    if (!found)
        return Result<storage::SecureBuffer>::Failure(found.status());
    if (!found.value())
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::not_found, L"服务器配置已不存在，请重新打开账户列表。"));
    const auto& profile = *found.value();
    if (!HasPassword(profile))
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::not_found, L"此账户没有已保存的登录密码。"));
    if (!vault.is_unlocked())
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::locked, L"密码库尚未解锁。"));
    auto encoded = vault.Get(*profile.credential_ref);
    if (!encoded)
        return Result<storage::SecureBuffer>::Failure(encoded.status());
    auto decoded = DecodeStoredCredential(encoded.value().bytes());
    encoded.value().clear();
    if (!decoded)
        return Result<storage::SecureBuffer>::Failure(decoded.status());
    if (decoded.value().kind != StoredCredentialKind::Password)
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::corrupt_data, L"凭据类型与账户认证方式不匹配。"));
    const auto bytes = decoded.value().password.bytes();
    if (!bytes.empty() && !MultiByteToWideChar(CP_UTF8,
                                               MB_ERR_INVALID_CHARS,
                                               reinterpret_cast<const char*>(bytes.data()),
                                               static_cast<int>(bytes.size()),
                                               nullptr,
                                               0))
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::corrupt_data, L"密码文本编码无效。"));
    return Result<storage::SecureBuffer>::Success(std::move(decoded.value().password));
}

namespace {
constexpr int kAccountList = 6300, kReveal = 6301, kCopy = 6302;

struct AccountPasswordDialog {
    storage::SensitiveOperationScope sensitive;
    HWND owner{}, window{}, list{};
    storage::ApplicationRepository& repository;
    storage::Vault& vault;
    std::vector<storage::ServerProfile> profiles;
    ui::detail::UiSurface surface, reveal_surface;
    HFONT font{};
    UINT dpi{};
    storage::SecureBuffer shown;
    bool revealed{};
    RECT password_bounds{};
    int columns_width{};
    std::wstring status;
    std::function<StorageStatus(std::span<const std::byte>)> copy_sink;

    AccountPasswordDialog(HWND parent,
                          storage::ApplicationRepository& repo,
                          storage::Vault& secrets)
        : owner(ui::detail::RootWindowForModalOwner(parent)), repository(repo), vault(secrets) {
        copy_sink = [this](auto bytes) {
            return CopyPassword(window, bytes);
        };
    }
    ~AccountPasswordDialog() {
        if (window)
            DestroyWindow(window);
        if (font)
            DeleteObject(font);
    }
    int Scale(int n) const {
        return ui::detail::ScaleForDpi(n, dpi ? dpi : 96);
    }
    const storage::ServerProfile* Selected() const {
        const int row = ui::table::SelectedRow(list);
        return row >= 0 && static_cast<std::size_t>(row) < profiles.size() ? &profiles[row]
                                                                           : nullptr;
    }
    void Hide() {
        const bool was_revealed = revealed;
        shown = {}; // SecureBuffer::clear 只清零；移动空缓冲还会解锁并释放这段临时内存。
        revealed = false;
        if (window) {
            SetWindowTextW(GetDlgItem(window, kReveal), L"显示密码");
            Layout();
            if (was_revealed)
                RedrawWindow(window,
                             nullptr,
                             nullptr,
                             RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN | RDW_NOERASE);
        }
    }
    void Reveal() {
        if (revealed) {
            Hide();
            return;
        }
        const auto* profile = Selected();
        if (!profile)
            return;
        auto password = ReadAccountPassword(repository, vault, profile->id);
        if (!password) {
            status = password.status().message;
            Layout();
            return;
        }
        auto text = WidePassword(password.value().bytes());
        password.value().clear();
        if (!text) {
            status = text.status().message;
            Layout();
            return;
        }
        shown = std::move(text).value();
        revealed = true;
        status.clear();
        SetWindowTextW(GetDlgItem(window, kReveal), L"隐藏密码");
        Layout();
    }
    void Copy() {
        const auto* profile = Selected();
        if (!profile)
            return;
        auto password = ReadAccountPassword(repository, vault, profile->id);
        if (!password)
            status = password.status().message;
        else {
            const auto copied = copy_sink(password.value().bytes());
            password.value().clear();
            status = copied ? L"已复制 · 30 秒后清理，不影响随后复制的内容" : copied.message;
        }
        Layout();
    }
    void CloseWindow() {
        ui::detail::PrepareModalWindowClose(window);
        DestroyWindow(window);
    }
    void RequestClose() {
        Hide();
        CloseWindow();
    }
    bool Fonts(UINT next_dpi) {
        const auto next = ui::detail::CreateUiFont(next_dpi, 10);
        if (!next)
            return false;
        dpi = next_dpi;
        columns_width = 0; // 字体/DPI 变化后由 Layout 按可用宽度重新分配。
        SendMessageW(list, WM_SETFONT, reinterpret_cast<WPARAM>(next), FALSE);
        for (int id : {kReveal, kCopy, IDCANCEL})
            SendMessageW(GetDlgItem(window, id), WM_SETFONT, reinterpret_cast<WPARAM>(next), FALSE);
        if (font)
            DeleteObject(font);
        font = next;
        return true;
    }
    void Layout() {
        if (!window || !dpi)
            return;
        RECT rc{};
        GetClientRect(window, &rc);
        const int width = rc.right, height = rc.bottom, pad = Scale(24);
        // 为密码栏、说明及操作区预留固定高度；屏幕工作区较小时优先压缩列表。
        const int list_bottom = std::max(Scale(58), height - Scale(180));
        const int list_width = std::max(1, width - pad * 2);
        const int list_height = std::max(1, list_bottom - Scale(56));
        MoveWindow(list, pad, Scale(56), list_width, list_height, TRUE);
        ui::detail::SetRoundedControlRegion(list, list_width, list_height, Scale(12));
        if (columns_width != list_width) {
            columns_width = list_width;
            const int usable = std::max(Scale(160), list_width - Scale(14));
            const int name = usable * 25 / 100, host = usable * 31 / 100;
            const int user = usable * 22 / 100;
            ui::table::SetColumnWidths(list,
                                       std::array{name, host, user, usable - name - host - user});
        }
        password_bounds = {pad + Scale(14),
                           list_bottom + Scale(44),
                           width - pad - Scale(48),
                           list_bottom + Scale(88)};
        MoveWindow(GetDlgItem(window, kReveal),
                   width - pad - Scale(36),
                   list_bottom + Scale(48),
                   Scale(36),
                   Scale(36),
                   TRUE);
        const int footer = height - Scale(48);
        MoveWindow(GetDlgItem(window, kCopy),
                   width - pad - Scale(200),
                   footer,
                   Scale(112),
                   Scale(34),
                   TRUE);
        MoveWindow(GetDlgItem(window, IDCANCEL),
                   width - pad - Scale(80),
                   footer,
                   Scale(80),
                   Scale(34),
                   TRUE);
        const auto* selected = Selected();
        const bool has = selected && HasPassword(*selected);
        EnableWindow(GetDlgItem(window, kReveal), has);
        EnableWindow(GetDlgItem(window, kCopy), has);
        surface.ClearElements();
        const auto rect = [](int l, int t, int r, int b) {
            return ui::detail::UiRect(float(l), float(t), float(r), float(b));
        };
        surface.Add({.role = ui::detail::UiRole::card, .bounds = rect(0, 0, width, height)});
        surface.Add({.role = ui::detail::UiRole::section_heading,
                     .bounds = rect(pad, Scale(8), width - Scale(50), Scale(43)),
                     .text = L"账户密码"});
        surface.Add({.id = IDCANCEL,
                     .role = ui::detail::UiRole::tab_close,
                     .bounds = rect(width - Scale(42), Scale(8), width - Scale(10), Scale(40)),
                     .icon = ui::detail::UiIcon::close});
        surface.Add(
            {.role = ui::detail::UiRole::label,
             .bounds = rect(pad, list_bottom + Scale(12), width - pad, list_bottom + Scale(36)),
             .text = L"登录密码"});
        surface.Add(
            {.role = ui::detail::UiRole::input_field,
             .bounds = rect(pad, list_bottom + Scale(44), width - pad, list_bottom + Scale(88)),
             .outlined = true});
        if (!revealed) {
            std::wstring label =
                !selected ? L"选择一个账户"
                : has     ? L"••••••••"
                : selected->authentication == storage::AuthenticationKind::PrivateKey ? L"私钥认证"
                : selected->authentication == storage::AuthenticationKind::OpenSshAgent
                    ? L"OpenSSH Agent"
                    : L"未保存密码";
            surface.Add({.role = ui::detail::UiRole::muted,
                         .bounds = rect(password_bounds.left,
                                        password_bounds.top,
                                        password_bounds.right,
                                        password_bounds.bottom),
                         .text = std::move(label)});
        }
        surface.Add({.role = ui::detail::UiRole::muted,
                     .bounds = rect(pad, list_bottom + Scale(96), width - pad, footer - Scale(8)),
                     .text = status.empty()
                                 ? (profiles.empty() ? L"暂无已保存的服务器账户"
                                                     : L"离开窗口自动隐藏 · 复制内容约 30 秒后清理")
                                 : status});
        reveal_surface.ClearElements();
        reveal_surface.Add(
            {.role = ui::detail::UiRole::icon_button,
             .bounds = rect(0, 0, Scale(36), Scale(36)),
             .icon = revealed ? ui::detail::UiIcon::eye_off : ui::detail::UiIcon::eye,
             .selected = revealed,
             .enabled = has});
        InvalidateRect(window, nullptr, FALSE);
        InvalidateRect(GetDlgItem(window, kReveal), nullptr, FALSE);
    }
    void Paint(HDC dc, RECT rc) {
        surface.PaintTo(dc, rc, ui::detail::UiColor(ui::theme::kPanelColor));
        if (revealed && !shown.empty()) {
            const auto previous = SelectObject(dc, font);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, ui::theme::kTextColor);
            auto bounds = password_bounds;
            DrawTextW(dc,
                      reinterpret_cast<const wchar_t*>(shown.bytes().data()),
                      static_cast<int>(shown.size() / sizeof(wchar_t) - 1),
                      &bounds,
                      DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(dc, previous);
        }
    }
    bool Create(HINSTANCE instance) {
        auto rows = repository.ListServerProfiles();
        if (!rows) {
            status = rows.status().message;
            return false;
        }
        profiles = std::move(rows).value();
        std::ranges::sort(profiles, [](const auto& a, const auto& b) {
            return a.name < b.name || (a.name == b.name && a.id < b.id);
        });
        WNDCLASSW cls{};
        cls.lpfnWndProc = Proc;
        cls.hInstance = instance;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        cls.lpszClassName = L"SLink.AccountPasswords";
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
        window = CreateWindowExW(0,
                                 cls.lpszClassName,
                                 L"账户密码",
                                 WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                 0,
                                 0,
                                 Scale(760),
                                 Scale(520),
                                 owner,
                                 nullptr,
                                 instance,
                                 this);
        if (!window)
            return false;
        if (!Fonts(ui::detail::WindowDpi(window)))
            return false;
        Fit(true);
        ui::detail::ApplyPopupWindowTheme(window);
        ui::table::SetRowCount(list, profiles.size(), false);
        if (!profiles.empty())
            ui::table::SelectRow(list, 0);
        Layout();
        return true;
    }
    void Fit(bool center) {
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(MonitorFromWindow(owner ? owner : window, MONITOR_DEFAULTTONEAREST), &info);
        RECT anchor{};
        if (!GetWindowRect(center ? owner : window, &anchor))
            anchor = info.rcWork;
        const int width = std::min(Scale(760), int(info.rcWork.right - info.rcWork.left));
        const int height =
            std::min(Scale(520), int(info.rcWork.bottom - info.rcWork.top - Scale(16)));
        const int x = center ? anchor.left + (anchor.right - anchor.left - width) / 2 : anchor.left;
        const int y = center ? anchor.top + (anchor.bottom - anchor.top - height) / 2 : anchor.top;
        SetWindowPos(window,
                     nullptr,
                     std::clamp(x, int(info.rcWork.left), int(info.rcWork.right) - width),
                     std::clamp(y, int(info.rcWork.top), int(info.rcWork.bottom) - height),
                     width,
                     height,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        Layout();
    }
    void Run() {
        const HWND previous = GetFocus();
        const bool enabled = owner && IsWindowEnabled(owner);
        struct RestoreOwner {
            HWND owner;
            bool enabled;
            ~RestoreOwner() {
                if (enabled && IsWindow(owner))
                    EnableWindow(owner, TRUE);
            }
        } restore{owner, enabled};
        if (enabled)
            EnableWindow(owner, FALSE);
        ShowWindow(window, SW_SHOW);
        SetFocus(list);
        MSG msg{};
        bool quit = false;
        int code{};
        while (window) {
            const int read = GetMessageW(&msg, nullptr, 0, 0);
            if (read <= 0) {
                quit = read == 0;
                code = static_cast<int>(msg.wParam);
                break;
            }
            if (msg.message == WM_KEYDOWN && (msg.hwnd == window || IsChild(window, msg.hwnd))) {
                if (msg.wParam == VK_ESCAPE) {
                    SendMessageW(window, WM_CLOSE, 0, 0);
                    continue;
                }
                if (msg.wParam == VK_RETURN && msg.hwnd == list) {
                    SendMessageW(window, WM_COMMAND, MAKEWPARAM(kReveal, BN_CLICKED), 0);
                    continue;
                }
            }
            if (!IsDialogMessageW(window, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (enabled && IsWindow(owner))
            EnableWindow(owner, TRUE);
        if (window)
            DestroyWindow(window);
        if (enabled && IsWindow(owner) && !quit) {
            ui::detail::ActivateModalOwner(owner);
            if (IsWindow(previous))
                SetFocus(previous);
        }
        if (quit)
            PostQuitMessage(code);
    }
    static LRESULT CALLBACK Proc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        auto* self =
            reinterpret_cast<AccountPasswordDialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<AccountPasswordDialog*>(
                reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->window = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self)
            return DefWindowProcW(hwnd, message, wp, lp);
        try {
            switch (message) {
            case WM_CREATE: {
                if (!self->surface.Initialize(hwnd))
                    return -1;
                self->list = ui::table::Create(GetModuleHandleW(nullptr), hwnd, kAccountList, true);
                if (!self->list)
                    return -1;
                ui::table::SetColumns(
                    self->list,
                    std::array<ui::table::Column, 4>{
                        {{L"服务器", 180}, {L"主机", 220}, {L"用户名", 150}, {L"认证", 140}}});
                ui::table::SetTextProvider(self->list, [self](auto row, auto col) {
                    if (row >= self->profiles.size())
                        return std::wstring{};
                    const auto& p = self->profiles[row];
                    if (col == 0)
                        return Wide(p.name);
                    if (col == 1)
                        return Wide(p.host) + L":" + std::to_wstring(p.port);
                    if (col == 2)
                        return Wide(p.username);
                    return std::wstring(
                        p.authentication == storage::AuthenticationKind::PrivateKey     ? L"私钥"
                        : p.authentication == storage::AuthenticationKind::OpenSshAgent ? L"Agent"
                        : HasPassword(p) ? L"已保存密码"
                                         : L"未保存密码");
                });
                for (auto [id, text] : std::array<std::pair<int, const wchar_t*>, 3>{
                         {{kReveal, L"显示密码"}, {kCopy, L"复制密码"}, {IDCANCEL, L"关闭"}}}) {
                    const auto button =
                        CreateWindowExW(0,
                                        L"BUTTON",
                                        text,
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                        0,
                                        0,
                                        0,
                                        0,
                                        hwnd,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                        nullptr,
                                        nullptr);
                    if (!button)
                        return -1;
                    ui::detail::ApplySelfDrawnTheme(button);
                    if (id == kReveal && !self->reveal_surface.Initialize(button))
                        return -1;
                }
                return 0;
            }
            case WM_NOTIFY:
                if (reinterpret_cast<NMHDR*>(lp)->hwndFrom == self->list &&
                    reinterpret_cast<NMHDR*>(lp)->code == LVN_ITEMCHANGED) {
                    self->status.clear();
                    self->Hide();
                    return 0;
                }
                break;
            case WM_COMMAND:
                if (HIWORD(wp) == BN_CLICKED) {
                    switch (LOWORD(wp)) {
                    case kReveal:
                        self->Reveal();
                        break;
                    case kCopy:
                        self->Copy();
                        break;
                    case IDCANCEL:
                        self->RequestClose();
                        break;
                    }
                    return 0;
                }
                break;
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE)
                    self->Hide();
                return 0;
            case WM_SHOWWINDOW:
                if (!wp)
                    self->Hide();
                break;
            case WM_SIZE:
                self->surface.Resize(LOWORD(lp), HIWORD(lp));
                if (wp == SIZE_MINIMIZED)
                    self->Hide();
                else
                    self->Layout();
                return 0;
            case WM_DPICHANGED: {
                const auto* rc = reinterpret_cast<RECT*>(lp);
                self->Hide();
                SetWindowPos(hwnd,
                             nullptr,
                             rc->left,
                             rc->top,
                             rc->right - rc->left,
                             rc->bottom - rc->top,
                             SWP_NOACTIVATE | SWP_NOZORDER);
                self->Fonts(HIWORD(wp));
                self->surface.DpiChanged();
                self->reveal_surface.DpiChanged();
                self->Fit(false);
                return 0;
            }
            case WM_PAINT: {
                PAINTSTRUCT paint{};
                const auto dc = BeginPaint(hwnd, &paint);
                RECT rc{};
                GetClientRect(hwnd, &rc);
                self->Paint(dc, rc);
                EndPaint(hwnd, &paint);
                return 0;
            }
            case WM_PRINTCLIENT: {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                self->Paint(reinterpret_cast<HDC>(wp), rc);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_DRAWITEM: {
                const auto* draw = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
                if (draw && draw->CtlType == ODT_BUTTON) {
                    if (draw->CtlID == kReveal) {
                        self->reveal_surface.PaintTo(
                            draw->hDC,
                            draw->rcItem,
                            ui::detail::UiColor(ui::theme::kPanelAltColor));
                        if (draw->itemState & ODS_FOCUS) {
                            auto rc = draw->rcItem;
                            InflateRect(&rc, -2, -2);
                            DrawFocusRect(draw->hDC, &rc);
                        }
                    } else
                        ui::detail::DrawSelfDrawnButton(*draw, false);
                    return TRUE;
                }
                break;
            }
            case WM_MOUSEMOVE:
                self->surface.PointerMove({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
                return 0;
            case WM_MOUSELEAVE:
                self->surface.PointerLeave();
                return 0;
            case WM_LBUTTONDOWN:
                self->surface.PointerDown({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
                return 0;
            case WM_LBUTTONUP:
                if (auto id = self->surface.PointerUp({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
                    id && *id == IDCANCEL)
                    self->RequestClose();
                return 0;
            case WM_NCHITTEST: {
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd, &p);
                RECT rc{};
                GetClientRect(hwnd, &rc);
                if (p.y < self->Scale(42) && p.x < rc.right - self->Scale(48))
                    return HTCAPTION;
                break;
            }
            case WM_CLOSE:
                self->RequestClose();
                return 0;
            case WM_NCDESTROY:
                self->shown = {};
                self->revealed = false;
                self->window = nullptr;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                break;
            }
        } catch (...) {
            self->shown = {};
            self->revealed = false;
            if (message == WM_CREATE)
                return -1;
            try {
                self->status = L"操作未完成：可用内存不足或发生内部错误。";
                self->Layout();
            } catch (...) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        return DefWindowProcW(hwnd, message, wp, lp);
    }
};
} // namespace

void ShowAccountPasswordsDialog(HWND owner,
                                storage::ApplicationRepository& repository,
                                storage::Vault& vault) {
    storage::SensitiveOperationScope sensitive; // 也覆盖可能发生的密码库自动解锁。
    try {
        if (!vault.is_unlocked()) {
            const auto unlocked = vault.UnlockPortable();
            if (!unlocked) {
                ui::ShowMessageDialog(
                    owner, unlocked.message.c_str(), L"账户密码", MB_OK | MB_ICONERROR);
                return;
            }
        }
        AccountPasswordDialog dialog(owner, repository, vault);
        if (!dialog.Create(GetModuleHandleW(nullptr))) {
            ui::ShowMessageDialog(owner,
                                  dialog.status.empty() ? L"无法打开账户密码窗口。"
                                                        : dialog.status.c_str(),
                                  L"SLink",
                                  MB_OK | MB_ICONERROR);
            return;
        }
        dialog.Run();
    } catch (...) {
        // 不允许密码库/锁页内存分配异常越过主窗口回调边界；模态对象先析构清理明文。
        ui::ShowMessageDialog(
            owner, L"无法完成账户密码操作，请稍后重试。", L"账户密码", MB_OK | MB_ICONERROR);
    }
}
} // namespace SLink::app
