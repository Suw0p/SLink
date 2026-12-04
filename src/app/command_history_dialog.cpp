#include "app/command_history_dialog.hpp"
#include "ssh/network_reactor.hpp"
#include "storage/crash_reporter.h"
#include "terminal/command_history.hpp"
#include "ui/file_operation_dialogs.hpp"
#include "ui/retained_ui.hpp"
#include "ui/selector_control.hpp"
#include "ui/table_control.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>
#include <windowsx.h>

namespace SLink::app {
namespace {
constexpr int kHistoryTable = 201;
constexpr int kSearchHistory = 202;
constexpr int kServerFilter = 203;
constexpr int kAccountFilter = 204;
constexpr int kShellFilter = 205;
constexpr int kDeleteHistory = 206;
constexpr int kClearContext = 207;
constexpr int kClearHistory = 208;
constexpr int kPreviousPage = 209;
constexpr int kNextPage = 210;
constexpr UINT_PTR kFilterTimer = 1;
constexpr std::size_t kPageSize = 100;

std::wstring HistoryWide(std::string_view text) {
    if (text.empty())
        return {};
    const int size = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!size)
        return L"（无效文本）";
    std::wstring result(size, L'\0');
    MultiByteToWideChar(CP_UTF8,
                        MB_ERR_INVALID_CHARS,
                        text.data(),
                        static_cast<int>(text.size()),
                        result.data(),
                        size);
    return result;
}
std::string HistoryUtf8(HWND edit) {
    const int length = GetWindowTextLengthW(edit);
    std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(edit, text.data(), static_cast<int>(text.size()));
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), copied, nullptr, 0, nullptr, nullptr);
    std::string result(size, '\0');
    if (size)
        WideCharToMultiByte(CP_UTF8,
                            WC_ERR_INVALID_CHARS,
                            text.data(),
                            copied,
                            result.data(),
                            size,
                            nullptr,
                            nullptr);
    SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
    return result;
}
void WipeHistoryItems(std::vector<terminal::CommandHistoryItem>& items) noexcept {
    for (auto& item : items) {
        SecureZeroMemory(item.command.data(), item.command.size());
        SecureZeroMemory(item.cwd.data(), item.cwd.size());
    }
    items.clear();
}
struct HistoryPageReply {
    storage::SensitiveDataLease sensitive;
    storage::StorageResult<terminal::CommandHistoryPage> result;
    explicit HistoryPageReply(storage::StorageResult<terminal::CommandHistoryPage> value)
        : result(std::move(value)) {}
    ~HistoryPageReply() {
        if (result)
            WipeHistoryItems(result.value().items);
    }
};
std::wstring HistoryTimestamp(std::int64_t milliseconds) {
    if (milliseconds <= 0)
        return L"—";
    // 存储时间是 Unix 毫秒；转换本地时间只影响显示，不修改排序或持久化值。
    ULARGE_INTEGER ticks{};
    ticks.QuadPart = static_cast<ULONGLONG>(milliseconds) * 10000ULL + 116444736000000000ULL;
    const FILETIME utc{ticks.LowPart, ticks.HighPart};
    FILETIME local{};
    SYSTEMTIME time{};
    if (!FileTimeToLocalFileTime(&utc, &local) || !FileTimeToSystemTime(&local, &time))
        return L"—";
    wchar_t text[32]{};
    swprintf_s(text,
               L"%04u-%02u-%02u %02u:%02u",
               time.wYear,
               time.wMonth,
               time.wDay,
               time.wHour,
               time.wMinute);
    return text;
}

struct CommandHistoryDialog;
// 该指针只在 UI 线程读取/清空。工作线程只捕获 weak_ptr，绝不跨线程访问 HWND。
struct HistoryDialogTarget {
    CommandHistoryDialog* dialog{};
};
struct CommandHistoryDialog {
    storage::SensitiveOperationScope sensitive;
    HWND owner{}, window{}, table{};
    HFONT font{};
    UINT dpi{96};
    ui::detail::UiSurface surface;
    std::shared_ptr<terminal::CommandHistoryService> history;
    std::shared_ptr<ssh::IUiDispatcher> dispatcher;
    std::vector<CommandHistoryServerName> servers;
    std::function<void()> changed;
    std::shared_ptr<HistoryDialogTarget> target = std::make_shared<HistoryDialogTarget>();
    std::vector<terminal::CommandHistoryItem> items;
    std::size_t offset{}, total{};
    std::uint64_t generation{};
    int columns_width{};
    bool loading{}, mutating{}, initializing{true};
    std::wstring status;
    // 隐藏测试替换此边界，不会展示确认窗口或操作真实历史。
    std::function<bool(const std::wstring&)> confirm;

    CommandHistoryDialog(HWND parent,
                         std::shared_ptr<terminal::CommandHistoryService> service,
                         std::shared_ptr<ssh::IUiDispatcher> ui,
                         std::vector<CommandHistoryServerName> names,
                         std::function<void()> on_changed)
        : owner(ui::detail::RootWindowForModalOwner(parent)), history(std::move(service)),
          dispatcher(std::move(ui)), servers(std::move(names)), changed(std::move(on_changed)) {
        target->dialog = this;
        confirm = [this](const std::wstring& message) {
            return ui::ShowMessageDialog(window,
                                         message.c_str(),
                                         L"命令历史",
                                         MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES;
        };
    }
    ~CommandHistoryDialog() {
        target->dialog = nullptr;
        if (window)
            DestroyWindow(window);
        WipeHistoryItems(items);
        if (font)
            DeleteObject(font);
    }
    int Scale(int n) const {
        return ui::detail::ScaleForDpi(n, dpi);
    }
    std::wstring ServerName(const std::string& id) const {
        const auto found = std::ranges::find(servers, id, &CommandHistoryServerName::id);
        return found == servers.end() ? L"已移除的服务器" : found->name;
    }
    terminal::CommandHistoryFilter Filter() const {
        terminal::CommandHistoryFilter filter;
        const auto selected = SendDlgItemMessageW(window, kServerFilter, CB_GETCURSEL, 0, 0);
        if (selected > 0 && static_cast<std::size_t>(selected) <= servers.size())
            filter.server_id = servers[static_cast<std::size_t>(selected) - 1].id;
        filter.username = HistoryUtf8(GetDlgItem(window, kAccountFilter));
        filter.shell = HistoryUtf8(GetDlgItem(window, kShellFilter));
        return filter;
    }
    const terminal::CommandHistoryItem* Selected() const {
        const int row = ui::table::SelectedRow(table);
        return row >= 0 && static_cast<std::size_t>(row) < items.size() ? &items[row] : nullptr;
    }
    void Close() {
        if (!window)
            return;
        target->dialog = nullptr;
        ++generation;
        ui::detail::PrepareModalWindowClose(window);
        DestroyWindow(window);
    }
    void RequestPage(bool first = false) {
        if (!window || !history || mutating)
            return;
        KillTimer(window, kFilterTimer);
        if (first)
            offset = 0;
        const auto request = ++generation;
        const auto revision = history->revision();
        loading = true;
        status = L"正在读取…";
        Layout();
        const auto weak = std::weak_ptr(target);
        const auto ui = dispatcher;
        const bool accepted = history->ListPage(
            Filter(),
            HistoryUtf8(GetDlgItem(window, kSearchHistory)),
            offset,
            kPageSize,
            [weak, ui, request, revision](auto result) mutable {
                if (weak.expired()) {
                    if (result)
                        WipeHistoryItems(result.value().items);
                    return;
                }
                auto reply = std::make_shared<HistoryPageReply>(std::move(result));
                ui->post([weak, request, revision, reply = std::move(reply)]() mutable {
                    const auto alive = weak.lock();
                    if (!alive || !alive->dialog)
                        return;
                    auto& self = *alive->dialog;
                    if (!self.window || self.generation != request)
                        return; // 过滤、翻页或关闭后的迟到结果不能覆盖当前列表。
                    if (self.history->revision() != revision) {
                        self.RequestPage(true); // 删除/清空后的旧页不能重新显示已移除的正文。
                        return;
                    }
                    self.loading = false;
                    if (!reply->result) {
                        self.status = L"读取历史失败，请重新筛选或重新打开窗口。";
                        WipeHistoryItems(self.items);
                        self.offset = 0;
                        self.total = 0;
                    } else {
                        auto& page = reply->result.value();
                        self.total = page.total;
                        if (self.offset && self.offset >= self.total) {
                            self.offset =
                                self.total ? ((self.total - 1) / kPageSize) * kPageSize : 0;
                            self.RequestPage();
                            return; // 其他窗口删除了末页数据，回到仍然存在的最后一页。
                        }
                        WipeHistoryItems(self.items);
                        self.items = std::move(page.items);
                        self.status.clear();
                    }
                    ui::table::SetRowCount(self.table, self.items.size(), false);
                    ui::table::ClearSelection(self.table);
                    ui::table::Refresh(self.table);
                    self.Layout();
                });
            });
        if (!accepted) {
            loading = false;
            status = L"历史正在处理其他操作，请稍后重新筛选。";
            WipeHistoryItems(items);
            total = offset = 0;
            ui::table::SetRowCount(table, 0, false);
            ui::table::ClearSelection(table);
            Layout();
        }
    }
    void Mutation(std::function<bool(terminal::CommandHistoryService::StatusCallback)> start) {
        if (mutating || loading || !window)
            return;
        ++generation;
        mutating = true;
        status = L"正在更新…";
        Layout();
        const auto weak = std::weak_ptr(target);
        const auto ui = dispatcher;
        // 必须先同步失效采集，再调用 Delete/Clear：存储层会在入口提升自己的代次，
        // 若等异步完成才挡旧 H，期间迟到的确认会被当成“删除后新命令”重新入队。
        const auto invalidated = changed;
        try {
            if (invalidated)
                invalidated();
        } catch (...) {
            const auto alive = weak.lock();
            if (alive && alive->dialog) {
                auto& self = *alive->dialog;
                self.mutating = false;
                self.status = L"无法更新历史采集状态，本次操作未执行。";
                self.Layout();
            }
            return;
        }
        // 应用回调可能关闭管理窗口；不得继续调用捕获旧 this 的 start。
        const auto alive = weak.lock();
        if (!alive || !alive->dialog || !alive->dialog->window)
            return;
        const bool accepted = start([weak, ui](auto result) {
            ui->post([weak, result = std::move(result)] {
                const auto alive = weak.lock();
                if (!alive || !alive->dialog)
                    return;
                auto& self = *alive->dialog;
                self.mutating = false;
                if (result)
                    self.RequestPage(true);
                else {
                    // 跨 Vault/SQLite 的清空可能已逻辑完成但密钥精简失败，不能声称
                    // 数据一定未变，也不能继续把旧缓存当成当前结果显示。
                    self.status = L"操作未完全完成，请重新筛选核对后重试。";
                    WipeHistoryItems(self.items);
                    self.total = self.offset = 0;
                    ui::table::SetRowCount(self.table, 0, false);
                    ui::table::ClearSelection(self.table);
                    self.Layout();
                }
            });
        });
        if (!accepted) {
            mutating = false;
            status = L"历史正在处理其他操作，本次请求未接收，请稍后重试。";
            Layout();
        }
    }
    void DeleteSelected() {
        if (loading || mutating)
            return;
        std::vector<std::string> ids;
        for (const int row : ui::table::SelectedRows(table))
            if (row >= 0 && static_cast<std::size_t>(row) < items.size())
                ids.push_back(items[row].id);
        if (ids.empty() || !confirm(L"删除选中的 " + std::to_wstring(ids.size()) +
                                    L" 条命令历史？此操作不可撤销。"))
            return;
        Mutation([this, ids = std::move(ids)](auto done) mutable {
            return history->Delete(std::move(ids), std::move(done));
        });
    }
    void ClearSelectedContext() {
        if (loading || mutating)
            return;
        const auto* selected = Selected();
        if (!selected)
            return;
        auto context = selected->context;
        if (context.shell == "bash")
            context.shell = "client-posix";
        const auto label = ServerName(context.server_id) + L" · " + HistoryWide(context.username) +
                           L" · " + HistoryWide(context.shell);
        if (!confirm(L"清空该连接身份的客户端历史和旧版 Bash 历史？\n" + label +
                     L"\n其他服务器和账号的历史不受影响。"))
            return;
        Mutation([this, context](auto done) {
            return history->Clear(terminal::HistorySuggestionScope{context}, std::move(done));
        });
    }
    void ClearAll() {
        if (loading || mutating ||
            !confirm(L"清空全部命令历史？已保存与仅本次运行的历史都会删除，此操作不可撤销。"))
            return;
        Mutation([this](auto done) {
            return history->Clear({}, std::move(done));
        });
    }
    void Action(int id) {
        if (id == IDCANCEL)
            Close();
        else if (id == kDeleteHistory)
            DeleteSelected();
        else if (id == kClearContext)
            ClearSelectedContext();
        else if (id == kClearHistory)
            ClearAll();
        else if (!loading && !mutating && id == kPreviousPage && offset) {
            offset = offset >= kPageSize ? offset - kPageSize : 0;
            RequestPage();
        } else if (!loading && !mutating && id == kNextPage && offset + items.size() < total) {
            offset += kPageSize;
            RequestPage();
        }
    }
    bool Fonts(UINT next) {
        const auto replacement = ui::detail::CreateUiFont(next, 10);
        if (!replacement)
            return false;
        dpi = next;
        for (int id : {kHistoryTable,
                       kSearchHistory,
                       kServerFilter,
                       kAccountFilter,
                       kShellFilter,
                       kDeleteHistory,
                       kClearContext,
                       kClearHistory,
                       kPreviousPage,
                       kNextPage,
                       IDCANCEL})
            SendDlgItemMessageW(
                window, id, WM_SETFONT, reinterpret_cast<WPARAM>(replacement), FALSE);
        columns_width = 0;
        if (font)
            DeleteObject(font);
        font = replacement;
        return true;
    }
    void Layout() {
        if (!window || !table)
            return;
        RECT rc{};
        GetClientRect(window, &rc);
        const int width = rc.right, height = rc.bottom, pad = Scale(24), gap = Scale(8);
        const auto place = [&](int id, int x, int y, int w, int h) {
            MoveWindow(GetDlgItem(window, id), x, y, std::max(1, w), std::max(1, h), TRUE);
        };
        const int content = std::max(1, width - pad * 2);
        // 宽窗口共用一行工具栏，窄窗口才换成两行；不让提示性文字占据正文高度。
        const bool one_row = width >= Scale(760);
        const int search_width = one_row ? content * 40 / 100 : content;
        const int filter_width =
            std::max(1, one_row ? (content - search_width - gap * 3) / 3 : (content - gap * 2) / 3);
        const int filter_left = one_row ? pad + search_width + gap : pad;
        const int filter_top = Scale(one_row ? 54 : 98);
        place(kSearchHistory, pad + Scale(11), Scale(59), search_width - Scale(22), Scale(25));
        place(kServerFilter, filter_left, filter_top, filter_width, Scale(34));
        place(kAccountFilter,
              filter_left + filter_width + gap + Scale(10),
              filter_top + Scale(5),
              filter_width - Scale(20),
              Scale(25));
        place(kShellFilter,
              filter_left + (filter_width + gap) * 2 + Scale(10),
              filter_top + Scale(5),
              filter_width - Scale(20),
              Scale(25));
        const bool narrow = width < Scale(700);
        const bool compact = width < Scale(470);
        const int footer = height - Scale(compact ? 152 : narrow ? 112 : 70);
        const int table_top = Scale(one_row ? 100 : 144);
        const int table_height = std::max(1, footer - table_top);
        place(kHistoryTable, pad, table_top, content, table_height);
        ui::detail::SetRoundedControlRegion(table, content, table_height, Scale(12));
        if (columns_width != content) {
            columns_width = content;
            // 正常宽度不再默认横向溢出；窄窗口保留必要最小列宽，仍可横向查看完整字段。
            const int usable = std::max(Scale(820), content - Scale(14));
            // Shell/时间/次数/保存是短字段，保留足够的文字与内边距；其余空间给长字段。
            const int shell = Scale(64), recent = Scale(128), count = Scale(64), saved = Scale(90);
            const int flexible = usable - shell - recent - count - saved;
            const int command = flexible * 40 / 100, server = flexible * 20 / 100;
            const int account = flexible * 15 / 100;
            const int directory = flexible - command - server - account;
            ui::table::SetColumnWidths(
                table,
                std::array{command, server, account, shell, directory, recent, count, saved});
        }
        const int button_top = footer + Scale(8);
        place(kPreviousPage, pad, button_top, Scale(32), Scale(32));
        place(kNextPage, pad + Scale(38), button_top, Scale(32), Scale(32));
        const int actions_top = narrow ? button_top + Scale(38) : button_top;
        const int start = narrow ? pad : width - pad - Scale(400);
        place(kDeleteHistory, start, actions_top, Scale(92), Scale(32));
        place(kClearContext, start + Scale(100), actions_top, Scale(112), Scale(32));
        place(kClearHistory,
              compact ? pad : start + Scale(220),
              compact ? actions_top + Scale(38) : actions_top,
              Scale(92),
              Scale(32));
        place(IDCANCEL,
              narrow ? width - pad - Scale(72) : start + Scale(328),
              compact ? actions_top + Scale(38) : actions_top,
              Scale(72),
              Scale(32));
        const bool idle = !loading && !mutating;
        EnableWindow(GetDlgItem(window, kDeleteHistory), idle && Selected());
        EnableWindow(GetDlgItem(window, kClearContext), idle && Selected());
        EnableWindow(GetDlgItem(window, kClearHistory), idle);
        EnableWindow(GetDlgItem(window, kPreviousPage), idle && offset > 0);
        EnableWindow(GetDlgItem(window, kNextPage), idle && offset + items.size() < total);
        for (int id : {kSearchHistory, kServerFilter, kAccountFilter, kShellFilter})
            EnableWindow(GetDlgItem(window, id), !mutating);
        surface.ClearElements();
        const auto rect = [](int l, int t, int r, int b) {
            return ui::detail::UiRect(float(l), float(t), float(r), float(b));
        };
        surface.Add({.role = ui::detail::UiRole::card, .bounds = rect(0, 0, width, height)});
        surface.Add({.role = ui::detail::UiRole::section_heading,
                     .bounds = rect(pad, Scale(7), width - Scale(50), Scale(42)),
                     .text = L"命令历史"});
        surface.Add({.id = IDCANCEL,
                     .role = ui::detail::UiRole::tab_close,
                     .bounds = rect(width - Scale(42), Scale(8), width - Scale(10), Scale(40)),
                     .icon = ui::detail::UiIcon::close});
        surface.Add({.role = ui::detail::UiRole::input_field,
                     .bounds = rect(pad, Scale(54), pad + search_width, Scale(88)),
                     .outlined = true});
        for (int i : {1, 2})
            surface.Add({.role = ui::detail::UiRole::input_field,
                         .bounds = rect(filter_left + (filter_width + gap) * i,
                                        filter_top,
                                        filter_left + (filter_width + gap) * i + filter_width,
                                        filter_top + Scale(34)),
                         .outlined = true});
        const auto page_label = std::to_wstring(total ? offset + 1 : 0) + L"–" +
                                std::to_wstring(offset + items.size()) + L" / " +
                                std::to_wstring(total);
        surface.Add({.role = ui::detail::UiRole::muted,
                     .bounds = rect(pad + Scale(80),
                                    button_top,
                                    narrow ? width - pad : start - Scale(8),
                                    button_top + Scale(32)),
                     .text = page_label});
        if (!status.empty() || items.empty())
            surface.Add({.role = ui::detail::UiRole::muted,
                         .bounds = rect(pad, height - Scale(26), width - pad, height - Scale(6)),
                         .text = !status.empty() ? status : L"没有匹配的命令历史"});
        InvalidateRect(window, nullptr, FALSE);
    }
    bool Create(HINSTANCE instance) {
        if (!history || !dispatcher || !ui::selector::RegisterClass(instance))
            return false;
        WNDCLASSW cls{};
        cls.lpfnWndProc = Proc;
        cls.hInstance = instance;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        cls.lpszClassName = L"SLink.CommandHistory";
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
        window = CreateWindowExW(0,
                                 cls.lpszClassName,
                                 L"命令历史",
                                 WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                 0,
                                 0,
                                 Scale(1040),
                                 Scale(620),
                                 owner,
                                 nullptr,
                                 instance,
                                 this);
        if (!window || !Fonts(ui::detail::WindowDpi(window)))
            return false;
        Fit(true);
        ui::detail::ApplyPopupWindowTheme(window);
        initializing = false;
        RequestPage(true);
        return true;
    }
    void Fit(bool center) {
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(owner ? owner : window, MONITOR_DEFAULTTONEAREST),
                             &monitor))
            return;
        RECT anchor{};
        if (!GetWindowRect(center ? owner : window, &anchor))
            anchor = monitor.rcWork;
        const int width = std::min(Scale(1040), int(monitor.rcWork.right - monitor.rcWork.left));
        const int height = std::min(Scale(620), int(monitor.rcWork.bottom - monitor.rcWork.top));
        const int x = center ? anchor.left + (anchor.right - anchor.left - width) / 2 : anchor.left;
        const int y = center ? anchor.top + (anchor.bottom - anchor.top - height) / 2 : anchor.top;
        SetWindowPos(window,
                     nullptr,
                     std::clamp(x, int(monitor.rcWork.left), int(monitor.rcWork.right) - width),
                     std::clamp(y, int(monitor.rcWork.top), int(monitor.rcWork.bottom) - height),
                     width,
                     height,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        Layout();
    }
    void Run() {
        const auto previous = GetFocus();
        const bool enabled = owner && IsWindowEnabled(owner);
        struct OwnerGuard {
            HWND owner{};
            bool enabled{};
            ~OwnerGuard() {
                if (enabled && IsWindow(owner))
                    EnableWindow(owner, TRUE);
            }
        } guard{owner, enabled};
        if (enabled)
            EnableWindow(owner, FALSE);
        ShowWindow(window, SW_SHOW);
        SetFocus(GetDlgItem(window, kSearchHistory));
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
                    Close();
                    continue;
                }
                if (msg.wParam == VK_DELETE && msg.hwnd == table) {
                    DeleteSelected();
                    continue;
                }
                if (msg.wParam == 'F' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                    SetFocus(GetDlgItem(window, kSearchHistory));
                    SendDlgItemMessageW(window, kSearchHistory, EM_SETSEL, 0, -1);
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
            Close();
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
            reinterpret_cast<CommandHistoryDialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<CommandHistoryDialog*>(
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
                self->table = ui::table::Create(GetModuleHandleW(nullptr), hwnd, kHistoryTable);
                if (!self->table)
                    return -1;
                ui::table::SetColumns(self->table,
                                      std::array<ui::table::Column, 8>{{{L"命令", 360},
                                                                        {L"服务器", 150},
                                                                        {L"账号", 110},
                                                                        {L"Shell", 76},
                                                                        {L"目录", 220},
                                                                        {L"最近使用", 150},
                                                                        {L"次数", 70},
                                                                        {L"保存", 80}}});
                ui::table::SetTextProvider(self->table, [self](auto row, auto column) {
                    if (row >= self->items.size())
                        return std::wstring{};
                    const auto& item = self->items[row];
                    switch (column) {
                    case 0:
                        return HistoryWide(item.command);
                    case 1:
                        return self->ServerName(item.context.server_id);
                    case 2:
                        return HistoryWide(item.context.username);
                    case 3:
                        return HistoryWide(item.context.shell);
                    case 4:
                        return HistoryWide(item.cwd);
                    case 5:
                        return HistoryTimestamp(item.last_used);
                    case 6:
                        return std::to_wstring(item.use_count);
                    default:
                        return std::wstring(item.persistent ? L"持久" : L"本次");
                    }
                });
                for (int id : {kSearchHistory, kAccountFilter, kShellFilter}) {
                    const auto edit =
                        CreateWindowExW(0,
                                        L"EDIT",
                                        L"",
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                        0,
                                        0,
                                        0,
                                        0,
                                        hwnd,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                        nullptr,
                                        nullptr);
                    if (!edit)
                        return -1;
                    SendMessageW(edit, EM_SETLIMITTEXT, id == kSearchHistory ? 512 : 256, 0);
                    SendMessageW(edit,
                                 EM_SETCUEBANNER,
                                 TRUE,
                                 reinterpret_cast<LPARAM>(id == kSearchHistory   ? L"搜索命令"
                                                          : id == kAccountFilter ? L"账号"
                                                                                 : L"Shell"));
                    ui::detail::ApplySelfDrawnTheme(edit);
                }
                const auto selector =
                    CreateWindowExW(0,
                                    ui::selector::kClassName,
                                    L"",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                    0,
                                    0,
                                    0,
                                    0,
                                    hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kServerFilter)),
                                    nullptr,
                                    nullptr);
                if (!selector)
                    return -1;
                SendMessageW(selector, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"全部服务器"));
                for (const auto& server : self->servers)
                    SendMessageW(
                        selector, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(server.name.c_str()));
                SendMessageW(selector, CB_SETCURSEL, 0, 0);
                for (auto [id, text] :
                     std::array<std::pair<int, const wchar_t*>, 6>{{{kDeleteHistory, L"删除选中"},
                                                                    {kClearContext, L"清空分区"},
                                                                    {kClearHistory, L"清空全部"},
                                                                    {kPreviousPage, L"‹"},
                                                                    {kNextPage, L"›"},
                                                                    {IDCANCEL, L"关闭"}}}) {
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
                }
                return 0;
            }
            case WM_COMMAND: {
                const int id = LOWORD(wp);
                if (!self->initializing &&
                    ((HIWORD(wp) == EN_CHANGE &&
                      (id == kSearchHistory || id == kAccountFilter || id == kShellFilter)) ||
                     (HIWORD(wp) == CBN_SELCHANGE && id == kServerFilter))) {
                    // 立即失效旧回调，避免输入后 150ms 内旧结果覆盖新的筛选意图。
                    ++self->generation;
                    self->loading = true;
                    self->status = L"正在筛选…";
                    SetTimer(hwnd, kFilterTimer, 150, nullptr);
                    self->Layout(); // 防抖等待期间也不能误删旧筛选中的选中项。
                    return 0;
                }
                if (HIWORD(wp) == BN_CLICKED) {
                    self->Action(id);
                    return 0;
                }
                break;
            }
            case WM_TIMER:
                if (wp == kFilterTimer) {
                    self->RequestPage(true);
                    return 0;
                }
                break;
            case WM_NOTIFY:
                if (reinterpret_cast<NMHDR*>(lp)->hwndFrom == self->table &&
                    reinterpret_cast<NMHDR*>(lp)->code == LVN_ITEMCHANGED)
                    self->Layout();
                return 0;
            case WM_SIZE:
                self->surface.Resize(LOWORD(lp), HIWORD(lp));
                if (wp != SIZE_MINIMIZED)
                    self->Layout();
                return 0;
            case WM_DPICHANGED: {
                const auto* rect = reinterpret_cast<RECT*>(lp);
                SetWindowPos(hwnd,
                             nullptr,
                             rect->left,
                             rect->top,
                             rect->right - rect->left,
                             rect->bottom - rect->top,
                             SWP_NOACTIVATE | SWP_NOZORDER);
                self->Fonts(HIWORD(wp));
                self->surface.DpiChanged();
                self->Fit(false);
                return 0;
            }
            case WM_CTLCOLORSTATIC:
            case WM_CTLCOLOREDIT:
                SetBkColor(reinterpret_cast<HDC>(wp), ui::theme::kWindowColor);
                SetTextColor(reinterpret_cast<HDC>(wp), ui::theme::kTextColor);
                return reinterpret_cast<LRESULT>(ui::detail::WindowThemeBrush());
            case WM_DRAWITEM: {
                const auto* draw = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
                if (draw && draw->CtlType == ODT_BUTTON) {
                    ui::detail::DrawSelfDrawnButton(*draw, false);
                    return TRUE;
                }
                break;
            }
            case WM_PAINT: {
                PAINTSTRUCT paint{};
                const auto dc = BeginPaint(hwnd, &paint);
                RECT rc{};
                GetClientRect(hwnd, &rc);
                self->surface.PaintTo(dc, rc, ui::detail::UiColor(ui::theme::kPanelColor));
                EndPaint(hwnd, &paint);
                return 0;
            }
            case WM_PRINTCLIENT: {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                self->surface.PaintTo(
                    reinterpret_cast<HDC>(wp), rc, ui::detail::UiColor(ui::theme::kPanelColor));
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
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
                if (auto id = self->surface.PointerUp({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}))
                    self->Action(*id);
                return 0;
            case WM_NCHITTEST: {
                POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd, &point);
                RECT rc{};
                GetClientRect(hwnd, &rc);
                if (point.y < self->Scale(42) && point.x < rc.right - self->Scale(48))
                    return HTCAPTION;
                break;
            }
            case WM_CLOSE:
                self->Close();
                return 0;
            case WM_NCDESTROY:
                self->target->dialog = nullptr;
                self->window = nullptr;
                WipeHistoryItems(self->items);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                break;
            }
        } catch (...) {
            // Win32 边界禁止异常逃逸，也不把命令正文或存储错误细节写入日志。
            if (message == WM_CREATE)
                return -1;
            return 0;
        }
        return DefWindowProcW(hwnd, message, wp, lp);
    }
};
} // namespace

void ShowCommandHistoryDialog(HWND owner,
                              std::shared_ptr<terminal::CommandHistoryService> history,
                              std::shared_ptr<ssh::IUiDispatcher> dispatcher,
                              std::vector<CommandHistoryServerName> servers,
                              std::function<void()> history_changed) {
    CommandHistoryDialog dialog(owner,
                                std::move(history),
                                std::move(dispatcher),
                                std::move(servers),
                                std::move(history_changed));
    if (dialog.Create(GetModuleHandleW(nullptr)))
        dialog.Run();
    else
        ui::ShowMessageDialog(
            owner, L"无法打开命令历史管理窗口。", L"命令历史", MB_OK | MB_ICONERROR);
}
} // namespace SLink::app
