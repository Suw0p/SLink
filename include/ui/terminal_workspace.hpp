#pragma once

#include "ui/view_state.hpp"

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace SLink::ui
{

class TerminalControl;
class TerminalPage;

using TerminalTabId = std::uint64_t;
using TerminalHostId = std::uint64_t;

// 页内下标只是布局位置，不是连接身份；before_tab_id供迟到落点提交时重新核对。
struct TerminalTabPlacement
{
    std::size_t index{};
    unsigned group{};
    bool was_active{};
    TerminalTabId before_tab_id{};
};

struct MainTabDropTarget
{
    unsigned group{};
    TerminalTabId before_tab_id{};
};

// 控件和编码选择器只有这一份所有者。移动宿主不替换control、不重建HWND、不重连SSH。
// 页面只保存id与位置，连接控制器继续引用同一个TerminalControl对象。
struct TerminalTab
{
    TerminalTabId id{};
    std::unique_ptr<TerminalControl> control;
    HWND encoding_selector{};
    std::wstring title;
    ViewState view_state;
    bool assigned{};
    bool encoding_selectable{};
    TerminalHostId host_id{};
    std::uint64_t generation{1};
    bool moving{};
    bool closing{};

    TerminalTab();
    ~TerminalTab();
    TerminalTab(TerminalTab &&other) noexcept;
    TerminalTab &operator=(TerminalTab &&) = delete;
    TerminalTab(const TerminalTab &) = delete;
    TerminalTab &operator=(const TerminalTab &) = delete;
};

// Application级、同UI线程的标签/窗口所有者。独立宿主仅是原控件的原生顶层窗口，
// 不创建TerminalPage、TerminalControl、SSH连接或ConPTY进程。
class TerminalWorkspace final
{
public:
    using TabCallback = std::function<void(TerminalTabId, TerminalControl &)>;
    using ErrorCallback = std::function<void(std::wstring_view)>;
    static constexpr std::size_t kMaximumTotalScrollbackBytes = 256ULL * 1024ULL * 1024ULL;

    TerminalWorkspace();
    ~TerminalWorkspace();
    TerminalWorkspace(const TerminalWorkspace &) = delete;
    TerminalWorkspace &operator=(const TerminalWorkspace &) = delete;

    void SetMainPage(TerminalPage *page) noexcept;
    void UnregisterMainPage(TerminalPage &page) noexcept;
    void SetMainWindow(HWND window) noexcept;
    void SetCreatedCallback(TabCallback callback);
    void SetClosingCallback(TabCallback callback);
    void SetErrorCallback(ErrorCallback callback);
    [[nodiscard]] TerminalHostId main_host_id() const noexcept;
    [[nodiscard]] TerminalTab *FindTab(TerminalTabId id) noexcept;
    [[nodiscard]] const TerminalTab *FindTab(TerminalTabId id) const noexcept;
    [[nodiscard]] TerminalTabId TabIdFor(const TerminalControl &control) const noexcept;
    [[nodiscard]] HWND OwnerFor(TerminalTabId id) const noexcept;
    [[nodiscard]] HWND OwnerFor(const TerminalControl &control) const noexcept;

    // AddTab成功后工作区接管两个控件；失败抛异常，调用方仍由临时Tab释放未提交资源。
    TerminalTabId AddTab(TerminalTab &&tab, TerminalPage &page);
    void NotifyCreated(TerminalTabId id) noexcept;
    bool CloseTab(TerminalTabId id);
    bool DetachTab(TerminalTabId id, POINT screen_point);
    bool AttachTab(TerminalTabId id, const TerminalTabPlacement &placement);
    void UpdateState(TerminalControl &control, ViewState state);
    void RebalanceScrollback();

    // 主窗退出协调期间冻结所有独立宿主；独立窗口关闭本身绝不PostQuitMessage。
    void SetEnabled(bool enabled) noexcept;
    void ApplyTheme();
    bool RouteMessage(MSG &message);
    bool HandleMouseWheel(WPARAM keys_and_delta, LPARAM screen_point);
    // Application先停止全部会话/解绑关闭回调，再释放视图；析构不访问已注销的Page。
    void ShutdownViews() noexcept;
    [[nodiscard]] std::size_t tab_count() const noexcept;
    [[nodiscard]] std::size_t detached_window_count() const noexcept;

private:
    struct Impl;
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
    friend struct TerminalWorkspaceTestAccess;
#endif
    std::unique_ptr<Impl> m_pImpl;
};

#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
// 仅独立工作区测试编译，注入尚未提交的宿主/SetParent失败；生产没有这些分支。
struct TerminalWorkspaceTestAccess
{
    // 客户区坐标，顺序为置顶/最小化/最大化/关闭；仅供隔离UI验收。
    static RECT CaptionButtonBounds(TerminalWorkspace &workspace, TerminalTabId id, unsigned button);
    static int CaptionHeight(TerminalWorkspace &workspace, TerminalTabId id);
    static void FailWindowCreation(TerminalWorkspace &workspace, unsigned count);
    static void FailReparent(TerminalWorkspace &workspace, unsigned step = 2);
    static bool CaptionDrop(TerminalWorkspace &workspace,
                            TerminalTabId id,
                            POINT screen_point,
                            bool cancelled = false,
                            bool sizing = false);
};
#endif

} // namespace SLink::ui
