#pragma once

#include "ui/retained_ui.hpp"
#include "ui/view_state.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace SLink::ui::detail
{

inline constexpr int kTransferPaneTabBaseId = 3500;
inline constexpr int kTransferPaneTabCloseBaseId = 3700;
inline constexpr int kFileMutationCancelId = 3120;

struct TransferSurfaceTab
{
    std::wstring title;
    ViewPhase phase{ViewPhase::Idle};
    bool local{};
    bool selected{};
};

// tab_indexes 引用同一次布局快照中的 tabs，而不是端点 ID 或窗口句柄。
struct TransferSurfaceGroup
{
    RECT bounds{};
    std::vector<std::size_t> tab_indexes;
};

struct TransferTabInsertion
{
    float x{};
    float top{};
    float bottom{};
};

// 页面只生成状态快照；元素几何和样式在这里转换，绘制过程不接触连接或文件端点。
struct TransferSurfaceLayout
{
    UINT dpi{96};
    int width{};
    int client_bottom{};
    int content_left{};
    int queue_y{};
    int queue_toolbar_height{};
    int queue_splitter_y{};
    int concurrency_label_x{};
    int concurrency_label_width{};
    RECT concurrency_frame{};
    std::wstring status_text;
    bool mutation_cancellable{};
    std::vector<TransferSurfaceTab> tabs;
    std::vector<TransferSurfaceGroup> groups;
    std::optional<RECT> split_separator;
    std::optional<RECT> drop_zone;
    std::optional<TransferTabInsertion> insertion;
};

// 替换 surface 中的展示元素；调用方负责提供 UI 线程上的一致布局快照。
void BuildTransferPageSurface(UiSurface &surface, const TransferSurfaceLayout &layout);

} // namespace SLink::ui::detail
