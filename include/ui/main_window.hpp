#pragma once

#include "ui/theme.hpp"

#include <windows.h>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace SLink::ui {

class TerminalPage;
class TerminalWorkspace;
class TransferPage;
class EditorPage;
class PortForwardPage;

enum class MainPage {
    Terminal,
    Transfer,
    Editor,
    PortForward,
    Settings,
};

struct ServerSidebarItem {
    std::string id;
    std::wstring label;
    bool fixed_first{};
    std::optional<std::string> group_id;
};

struct ServerSidebarGroup {
    std::string id;
    std::wstring label;
    std::int32_t sort_order{};
};

class MainWindow final {
public:
    // 主窗口拥有全部页面和消息循环，但不持有 SSH/SFTP 业务会话；会话生命周期由
    // Application 协调，以保证窗口销毁前先停止后台回调。
    MainWindow();
    ~MainWindow();

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

    bool Create(HINSTANCE instance, int show_command);
    // 必须在Create之前注入；Application统一拥有主页面和所有独立终端的视图。
    [[nodiscard]] bool SetTerminalWorkspace(TerminalWorkspace& workspace);
    int RunMessageLoop();

    HWND hwnd() const noexcept;
    MainPage active_page() const noexcept;
    void ShowPage(MainPage page);
    void SetServerManagerCallback(std::function<void()> callback);
    void SetAccountPasswordsCallback(std::function<void()> callback);
    void SetCommandHistoryManagerCallback(std::function<void()> callback);
    // 总开关与保存开关独立；关闭总开关不删除已有历史。
    void SetCommandHistoryPreferences(bool enabled,
                                      bool persist,
                                      std::function<bool(bool, bool)> changed_callback);
    // UI 线程异步关闭检查；completed(false) 保留窗口，true 才结束消息循环。
    void SetCloseRequestCallback(std::function<void(std::function<void(bool)>)> callback);
    void SetServerSidebarItems(std::vector<ServerSidebarGroup> groups,
                               std::vector<ServerSidebarItem> servers);
    void SetCollapsedServerGroups(std::vector<std::string> group_ids,
                                  std::function<bool(const std::vector<std::string>&)> changed);
    void SetServerUngroupedPreference(bool ungrouped, std::function<bool(bool)> changed_callback);
    void SetEditorWordWrapPreference(bool enabled, std::function<bool(bool)> changed_callback);
    bool SelectServerSidebarItem(std::string_view server_id);
    void SetThemePreference(theme::Mode selected,
                            std::function<bool(theme::Mode)> changed_callback);
    // 线程安全 UI 投递。回调所有权转移给窗口，并始终通过 PostMessage 在窗口线程执行。
    bool PostUiTask(std::function<void()> callback);
    // 仅在确有到期资源时安排一次维护；不增加空闲轮询或后台线程。
    void SetIdleMaintenance(
        std::function<std::optional<std::chrono::steady_clock::time_point>()> callback);
    void ScheduleIdleMaintenance(std::chrono::steady_clock::time_point deadline);

    TerminalPage& terminal_page() noexcept;
    TransferPage& transfer_page() noexcept;
    EditorPage& editor_page() noexcept;
    PortForwardPage& port_forward_page() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace SLink::ui
