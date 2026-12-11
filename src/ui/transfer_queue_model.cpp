#include "ui/transfer_queue_model.hpp"

#include <utility>

namespace SLink::ui::detail
{

std::string TransferQueueItemKey(transfer::TransferId tJobId, transfer::TransferItemId tItemId)
{
    return std::to_string(tJobId) + ":" + std::to_string(tItemId);
}

TransferQueueTree BuildTransferQueueTree(std::span<const transfer::TransferJob> arJobs,
                                         const QueueDetailLookup &tDetails,
                                         const std::unordered_set<transfer::TransferId> &arExpandedJobs,
                                         const std::unordered_set<std::string> &arExpandedItems)
{
    TransferQueueTree tTree;
    tTree.rows.reserve(arJobs.size());
    for (std::size_t nJobIndex = 0; nJobIndex < arJobs.size(); ++nJobIndex)
    {
        const auto &tJob = arJobs[nJobIndex];
        const bool bJobExpanded = arExpandedJobs.contains(tJob.id);
        tTree.job_rows[tJob.id] = tTree.rows.size();
        tTree.rows.push_back({nJobIndex, 0, 0, tJob.source_is_directory, bJobExpanded, true, 0});
        if (!tJob.source_is_directory || !bJobExpanded)
        {
            continue;
        }
        const auto tItems = tDetails(tJob.id);
        // 根目录已由父任务行表达，不再额外显示一行；从它的直接子项开始展开。
        transfer::TransferItemId tRootId{};
        for (const auto &tItem : tItems)
        {
            if (tItem.parent_id == 0)
            {
                tRootId = tItem.id;
                break;
            }
        }
        if (tRootId == 0)
        {
            continue;
        }
        // 先索引父子关系，再递归访问已展开分支；指针只借用本次详情快照。
        std::unordered_map<transfer::TransferItemId, std::vector<const transfer::TransferItemProgress *>> arChildren;
        arChildren.reserve(tItems.size());
        for (const auto &tItem : tItems)
        {
            if (tItem.id != tRootId)
            {
                arChildren[tItem.parent_id].push_back(&tItem);
            }
        }
        const auto tAppend = [&](auto &&tSelf,
                                 transfer::TransferItemId tParentId,
                                 std::size_t nDepth,
                                 std::uint64_t nAncestorLines) -> void
        {
            const auto tFound = arChildren.find(tParentId);
            if (tFound == arChildren.end())
            {
                return;
            }
            const auto &tSiblings = tFound->second;
            for (std::size_t nIndex = 0; nIndex < tSiblings.size(); ++nIndex)
            {
                const auto &tItem = *tSiblings[nIndex];
                const bool bLast = nIndex + 1 == tSiblings.size();
                const auto tChildFound = arChildren.find(tItem.id);
                const bool bExpandable =
                    tItem.directory && tChildFound != arChildren.end() && !tChildFound->second.empty();
                const bool bExpanded = bExpandable && arExpandedItems.contains(TransferQueueItemKey(tJob.id, tItem.id));
                tTree.visible_item_rows[tJob.id][tItem.id] = tTree.rows.size();
                if (tItem.state == transfer::TransferState::Running)
                {
                    tTree.running_visible_items[tJob.id].insert(tItem.id);
                }
                tTree.rows.push_back({nJobIndex, tItem.id, nDepth, bExpandable, bExpanded, bLast, nAncestorLines});
                if (!bExpanded)
                {
                    continue;
                }
                std::uint64_t nDescendantLines = nAncestorLines;
                // 位图只负责前 64 层的连接线；更深层仍生成行，避免移位越界。
                if (nDepth > 0 && nDepth <= 64 && !bLast)
                {
                    nDescendantLines |= std::uint64_t{1} << (nDepth - 1);
                }
                tSelf(tSelf, tItem.id, nDepth + 1, nDescendantLines);
            }
        };
        tAppend(tAppend, tRootId, 1, 0);
    }
    return tTree;
}

} // namespace SLink::ui::detail
