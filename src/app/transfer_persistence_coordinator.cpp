#include "app/transfer_persistence_coordinator.hpp"
#include "core/logging.hpp"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace SLink::app
{
namespace
{

storage::TransferRecoveryConflictPolicy ToRecoveryConflict(const transfer::ConflictPolicy tValue)
{
    switch (tValue)
    {
    case transfer::ConflictPolicy::Overwrite:
        return storage::TransferRecoveryConflictPolicy::Overwrite;
    case transfer::ConflictPolicy::Skip:
        return storage::TransferRecoveryConflictPolicy::Skip;
    case transfer::ConflictPolicy::AutoRename:
        return storage::TransferRecoveryConflictPolicy::AutoRename;
    case transfer::ConflictPolicy::Resume:
        return storage::TransferRecoveryConflictPolicy::Resume;
    }
    return storage::TransferRecoveryConflictPolicy::Overwrite;
}

} // namespace

struct TransferPersistenceCoordinator::State final : std::enable_shared_from_this<State>
{
    using Batch = std::unordered_map<transfer::TransferId, transfer::TransferJob>;
    explicit State(storage::ApplicationRepository &tValue) : m_tRepository(tValue)
    {
    }
    ~State()
    {
        if (m_tWork)
        {
            CloseThreadpoolWork(m_tWork);
        }
    }

    storage::ApplicationRepository &m_tRepository;
    std::mutex mutex, m_tStopMutex;
    std::condition_variable changed;
    Batch m_tPending;
    PTP_WORK m_tWork{};
    bool m_bStopping{};
    bool m_bScheduled{};
    std::size_t m_nBatches{};
    inline static thread_local State *pCurrent{};

    static void CALLBACK Execute(PTP_CALLBACK_INSTANCE, void *context, PTP_WORK) noexcept
    {
        // Stop 等待线程池回调完成；此强引用还覆盖回调内重入 Stop/析构的收尾。
        const auto tState = static_cast<State *>(context)->shared_from_this();
        const auto tPrevious = pCurrent;
        pCurrent = tState.get();
        try
        {
            tState->Run();
        }
        catch (...)
        {
            // 线程池边界不能让分配异常终止进程；未领取的快照仍留给下次Queue/Stop。
            std::scoped_lock tLock(tState->mutex);
            tState->m_bScheduled = false;
            core::LogWarn(L"SLink: unable to allocate transfer persistence batch.\n");
        }
        pCurrent = tPrevious;
    }

    void Run()
    {
        for (;;)
        {
            Batch tBatch;
            {
                std::unique_lock tLock(mutex);
                if (m_tPending.empty())
                {
                    // 不保留空桶，也不为未来可能出现的传输常驻一条等待线程。
                    Batch{}.swap(m_tPending);
                    m_bScheduled = false;
                    return;
                }
                // 同一父任务的高频进度合并到一个250ms批次；Stop立即唤醒并冲刷最后快照。
                changed.wait_for(tLock,
                                 std::chrono::milliseconds(250),
                                 [this]
                                 {
                                     return m_bStopping;
                                 });
                tBatch.swap(m_tPending);
                ++m_nBatches;
            }
            // 数据库写入放在队列锁外，传输线程只替换快照，不等待磁盘提交。
            for (const auto &[id, snapshot] : tBatch)
            {
                (void)id;
                try
                {
                    Persist(snapshot);
                }
                catch (...)
                {
                    core::LogWarn(L"SLink: transfer recovery persistence failed unexpectedly.\n");
                }
            }
        }
    }

    void Persist(const transfer::TransferJob &tJob)
    {
        if (tJob.id == 0)
        {
            return;
        }
        // 完成或主动取消后不再恢复；其余运行状态映射为下次可重新排队的父任务记录。
        if (tJob.state == transfer::TransferState::Completed || tJob.state == transfer::TransferState::Cancelled)
        {
            const auto tRemoved = m_tRepository.RemoveTransferRecovery(tJob.id);
            if (!tRemoved)
            {
                core::LogWarn(L"Unable to remove transfer recovery record: {}", tRemoved.message);
            }
            return;
        }
        const auto tPersistedState =
            tJob.state == transfer::TransferState::Paused   ? storage::TransferRecoveryState::Paused
            : tJob.state == transfer::TransferState::Failed ? storage::TransferRecoveryState::Failed
                                                            : storage::TransferRecoveryState::Queued;
        const storage::TransferRecoveryRecord tRecord{tJob.id,
                                                      tJob.spec.source.to_string(),
                                                      tJob.spec.target.to_string(),
                                                      tJob.effective_target.to_string(),
                                                      tJob.bytes_transferred,
                                                      tJob.bytes_total,
                                                      tPersistedState,
                                                      ToRecoveryConflict(tJob.spec.conflict),
                                                      tJob.spec.move,
                                                      tJob.spec.verify_sha256,
                                                      tJob.error};
        const auto tSaved = m_tRepository.UpsertTransferRecovery(tRecord);
        if (!tSaved)
        {
            core::LogWarn(L"Unable to persist transfer recovery record: {}", tSaved.message);
        }
    }
};

TransferPersistenceCoordinator::TransferPersistenceCoordinator(storage::ApplicationRepository &tRepository)
    : state_(std::make_shared<State>(tRepository))
{
}

TransferPersistenceCoordinator::~TransferPersistenceCoordinator()
{
    Stop();
}

void TransferPersistenceCoordinator::Start()
{
    std::scoped_lock tStopLock(state_->m_tStopMutex);
    std::scoped_lock tLock(state_->mutex);
    state_->m_bStopping = false;
}

void TransferPersistenceCoordinator::Queue(transfer::TransferJob tSnapshot)
{
    const auto tState = state_;
    std::scoped_lock tLock(tState->mutex);
    if (tState->m_bStopping)
    {
        return;
    }
    if (!tState->m_tWork)
    {
        tState->m_tWork = CreateThreadpoolWork(&State::Execute, tState.get(), nullptr);
        if (!tState->m_tWork)
        {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
        }
    }
    tState->m_tPending.insert_or_assign(tSnapshot.id, std::move(tSnapshot));
    if (!tState->m_bScheduled)
    {
        tState->m_bScheduled = true;
        SubmitThreadpoolWork(tState->m_tWork);
    }
}

void TransferPersistenceCoordinator::Stop()
{
    const auto tState = state_;
    if (State::pCurrent == tState.get())
    {
        {
            std::scoped_lock tLock(tState->mutex);
            tState->m_bStopping = true;
        }
        tState->changed.notify_all();
        return; // 当前回调会继续冲刷队列，不能等待自身完成。
    }
    std::scoped_lock tStopLock(tState->m_tStopMutex);
    PTP_WORK tWork{};
    {
        std::scoped_lock tLock(tState->mutex);
        tState->m_bStopping = true;
        tWork = tState->m_tWork;
        if (tWork && !tState->m_tPending.empty() && !tState->m_bScheduled)
        {
            tState->m_bScheduled = true;
            SubmitThreadpoolWork(tWork);
        }
    }
    tState->changed.notify_all();
    if (tWork)
    {
        WaitForThreadpoolWorkCallbacks(tWork, FALSE);
    }
}

TransferPersistenceCoordinator::Diagnostics TransferPersistenceCoordinator::DiagnosticsForTests() const
{
    std::scoped_lock tLock(state_->mutex);
    return {state_->m_bScheduled, state_->m_tPending.size(), state_->m_nBatches};
}

} // namespace SLink::app
