#pragma once

#include <windows.h>
#include "ui/terminal_workspace.hpp"
#include "ui/view_state.hpp"
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace SLink::ui {

class TerminalControl;

// 终端页面只维护稳定标签ID的顺序、标签组和左右分屏布局；控件与连接身份统一
// 归 TerminalWorkspace 所有。拖到另一组标签栏表示合并，正文区才创建左右分屏。
// 页面本身不建立 SSH 连接，只通过回调把连接和关闭请求交给应用控制器。
class TerminalPage final {
public:
    static constexpr std::size_t kMaximumTotalScrollbackBytes =
        TerminalWorkspace::kMaximumTotalScrollbackBytes;
    using ServerActivatedCallback =
        std::function<void(std::string_view server_id, TerminalTabId tab_id)>;
    using PaneClosingCallback = std::function<void(TerminalTabId tab_id)>;
    using PaneCreatedCallback = std::function<void(TerminalTabId tab_id, TerminalControl& pane)>;

    TerminalPage();
    ~TerminalPage();

    TerminalPage(const TerminalPage&) = delete;
    TerminalPage& operator=(const TerminalPage&) = delete;

    bool Create(HWND parent, HINSTANCE instance);
    // 主窗口在Create前注入应用级所有者；默认独立测试使用页面自带的工作区。
    bool SetWorkspace(TerminalWorkspace& workspace);
    TerminalWorkspace& workspace() noexcept;
    const TerminalWorkspace& workspace() const noexcept;
    void SetBounds(int x, int y, int width, int height);
    void Show(bool visible);
    void ApplyTheme();
    void AddServer(std::string server_id,
                   std::wstring display_name,
                   std::wstring tab_name,
                   bool fixed_first = false);
    void ClearServers();
    bool ActivateServer(std::string_view server_id);
    void SetPaneViewState(TerminalControl& pane, ViewState state);
    void SetServerActivatedCallback(ServerActivatedCallback callback);
    void SetPaneClosingCallback(PaneClosingCallback callback);
    void SetPaneCreatedCallback(PaneCreatedCallback callback);
    void AddHorizontalPane();
    void CloseActivePane();
    void FocusPane(std::size_t index);
    // 按滚轮消息的屏幕坐标定位当前可见窗格，不改变键盘焦点、标签或 SSH 会话。
    bool HandleMouseWheel(WPARAM keys_and_delta, LPARAM screen_point);
    std::size_t active_pane_index() const noexcept;
    std::size_t pane_count() const noexcept;
    TerminalControl* pane_at(std::size_t index) noexcept;
    const TerminalControl* pane_at(std::size_t index) const noexcept;
    TerminalTabId tab_id_at(std::size_t index) const noexcept;
    TerminalControl* pane_by_id(TerminalTabId id) noexcept;
    const TerminalControl* pane_by_id(TerminalTabId id) const noexcept;

    // 迁移只修改布局，不触发Created/Closing、不销毁或重建任何会话控件。
    bool PrepareTabMove(TerminalTabId id);
    bool PrepareTabInsert();
    std::optional<TerminalTabPlacement> ExtractTabSlot(TerminalTabId id) noexcept;
    bool InsertTabSlot(TerminalTabId id, const TerminalTabPlacement& placement) noexcept;
    // 以现存稳定标签作为插入锚点；不依赖排队前缓存的像素/数组下标。
    std::optional<TerminalTabPlacement> PlacementForTab(TerminalTabId id) const noexcept;
    std::optional<MainTabDropTarget> DropTargetAtScreen(POINT screen) const;
    bool HitMainTabStrip(POINT screen, TerminalTabPlacement& placement) const;
    void SetExternalDropHint(const MainTabDropTarget& target);
    void ClearExternalDropHint();
    void RefreshTabs();
    void RevealTab(TerminalTabId id);
    HWND hwnd() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace SLink::ui
