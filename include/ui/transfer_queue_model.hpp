#pragma once

#include "transfer/transfer.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace SLink::ui::detail
{

// 表格行仅引用任务快照，不拥有任务；job_index 随快照重建，不能作为跨刷新身份。
// item_id 为零表示父任务行，子项身份由任务 ID 与 item_id 共同确定。
struct TransferQueueRow
{
    std::size_t job_index{};
    transfer::TransferItemId item_id{};
    std::size_t depth{};
    bool expandable{};
    bool expanded{};
    bool last_sibling{true};
    std::uint64_t ancestor_lines{};

    [[nodiscard]] bool is_job() const noexcept
    {
        return item_id == 0;
    }
};

// 展开状态决定可见行映射；进度更新通过 ID 定位重绘行，避免重新遍历整棵树。
struct TransferQueueTree
{
    std::vector<TransferQueueRow> rows;
    std::unordered_map<transfer::TransferId, std::size_t> job_rows;
    std::unordered_map<transfer::TransferId, std::unordered_map<transfer::TransferItemId, std::size_t>>
        visible_item_rows;
    std::unordered_map<transfer::TransferId, std::unordered_set<transfer::TransferItemId>> running_visible_items;
};

// 回调返回借用视图；其底层详情快照须在本次建树期间保持有效。
using QueueDetailLookup = std::function<std::span<const transfer::TransferItemProgress>(transfer::TransferId)>;

[[nodiscard]] std::string TransferQueueItemKey(transfer::TransferId job_id, transfer::TransferItemId item_id);
[[nodiscard]] TransferQueueTree BuildTransferQueueTree(std::span<const transfer::TransferJob> jobs,
                                                       const QueueDetailLookup &details,
                                                       const std::unordered_set<transfer::TransferId> &expanded_jobs,
                                                       const std::unordered_set<std::string> &expanded_items);

} // namespace SLink::ui::detail
