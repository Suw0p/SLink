#pragma once

#include "storage/application_repository.h"
#include "transfer/transfer.hpp"

#include <cstddef>
#include <memory>

namespace SLink::app
{

// 传输工作线程只投递父任务快照；按需提交线程池工作，合并更新并串行写入 Repository。
// 必须在 TransferManager 停止后调用 Stop，确保最后的暂停/失败状态也写入数据库。
class TransferPersistenceCoordinator
{
public:
    explicit TransferPersistenceCoordinator(storage::ApplicationRepository &repository);
    ~TransferPersistenceCoordinator();

    TransferPersistenceCoordinator(const TransferPersistenceCoordinator &) = delete;
    TransferPersistenceCoordinator &operator=(const TransferPersistenceCoordinator &) = delete;

    // 只启用接收，不提前占用专用线程；首个 Queue 才提交实际工作。
    void Start();
    // 传入独立快照而非借用任务对象；同任务的连续进度允许合并为较新状态。
    void Queue(transfer::TransferJob snapshot);
    void Stop();

private:
    friend struct TransferPersistenceCoordinatorTestAccess;
    struct Diagnostics
    {
        bool scheduled{};
        std::size_t pending{}, batches{};
    };
    [[nodiscard]] Diagnostics DiagnosticsForTests() const;
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace SLink::app
