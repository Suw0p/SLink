#include "app/transfer_persistence_coordinator.hpp"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace SLink::app {
namespace {

storage::TransferRecoveryConflictPolicy ToRecoveryConflict(const transfer::ConflictPolicy value) {
    switch (value) {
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

struct TransferPersistenceCoordinator::State final : std::enable_shared_from_this<State> {
    using Batch = std::unordered_map<transfer::TransferId, transfer::TransferJob>;
    explicit State(storage::ApplicationRepository& value) : repository(value) {}
    ~State() {
        if (work)
            CloseThreadpoolWork(work);
    }

    storage::ApplicationRepository& repository;
    std::mutex mutex, stop_mutex;
    std::condition_variable changed;
    Batch pending;
    PTP_WORK work{};
    bool stopping{}, scheduled{};
    std::size_t batches{};
    inline static thread_local State* current{};

    static void CALLBACK Execute(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
        // Stop 等待线程池回调完成；此强引用还覆盖回调内重入 Stop/析构的收尾。
        const auto state = static_cast<State*>(context)->shared_from_this();
        const auto previous = current;
        current = state.get();
        try {
            state->Run();
        } catch (...) {
            // 线程池边界不能让分配异常终止进程；未领取的快照仍留给下次Queue/Stop。
            std::scoped_lock lock(state->mutex);
            state->scheduled = false;
            OutputDebugStringW(L"SLink: unable to allocate transfer persistence batch.\n");
        }
        current = previous;
    }

    void Run() {
        for (;;) {
            Batch batch;
            {
                std::unique_lock lock(mutex);
                if (pending.empty()) {
                    // 不保留空桶，也不为未来可能出现的传输常驻一条等待线程。
                    Batch{}.swap(pending);
                    scheduled = false;
                    return;
                }
                // 同一父任务的高频进度合并到一个250ms批次；Stop立即唤醒并冲刷最后快照。
                changed.wait_for(lock, std::chrono::milliseconds(250), [this] {
                    return stopping;
                });
                batch.swap(pending);
                ++batches;
            }
            for (const auto& [id, snapshot] : batch) {
                (void)id;
                try {
                    Persist(snapshot);
                } catch (...) {
                    OutputDebugStringW(
                        L"SLink: transfer recovery persistence failed unexpectedly.\n");
                }
            }
        }
    }

    void Persist(const transfer::TransferJob& job) {
        if (job.id == 0)
            return;
        if (job.state == transfer::TransferState::Completed ||
            job.state == transfer::TransferState::Cancelled) {
            const auto removed = repository.RemoveTransferRecovery(job.id);
            if (!removed)
                OutputDebugStringW(
                    (L"Unable to remove transfer recovery record: " + removed.message + L"\r\n")
                        .c_str());
            return;
        }
        const auto persisted_state =
            job.state == transfer::TransferState::Paused   ? storage::TransferRecoveryState::Paused
            : job.state == transfer::TransferState::Failed ? storage::TransferRecoveryState::Failed
                                                           : storage::TransferRecoveryState::Queued;
        const storage::TransferRecoveryRecord record{job.id,
                                                     job.spec.source.to_string(),
                                                     job.spec.target.to_string(),
                                                     job.effective_target.to_string(),
                                                     job.bytes_transferred,
                                                     job.bytes_total,
                                                     persisted_state,
                                                     ToRecoveryConflict(job.spec.conflict),
                                                     job.spec.move,
                                                     job.spec.verify_sha256,
                                                     job.error};
        const auto saved = repository.UpsertTransferRecovery(record);
        if (!saved)
            OutputDebugStringW(
                (L"Unable to persist transfer recovery record: " + saved.message + L"\r\n")
                    .c_str());
    }
};

TransferPersistenceCoordinator::TransferPersistenceCoordinator(
    storage::ApplicationRepository& repository)
    : state_(std::make_shared<State>(repository)) {}

TransferPersistenceCoordinator::~TransferPersistenceCoordinator() {
    Stop();
}

void TransferPersistenceCoordinator::Start() {
    std::scoped_lock stop_lock(state_->stop_mutex);
    std::scoped_lock lock(state_->mutex);
    state_->stopping = false;
}

void TransferPersistenceCoordinator::Queue(transfer::TransferJob snapshot) {
    const auto state = state_;
    std::scoped_lock lock(state->mutex);
    if (state->stopping)
        return;
    if (!state->work) {
        state->work = CreateThreadpoolWork(&State::Execute, state.get(), nullptr);
        if (!state->work)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category());
    }
    state->pending.insert_or_assign(snapshot.id, std::move(snapshot));
    if (!state->scheduled) {
        state->scheduled = true;
        SubmitThreadpoolWork(state->work);
    }
}

void TransferPersistenceCoordinator::Stop() {
    const auto state = state_;
    if (State::current == state.get()) {
        {
            std::scoped_lock lock(state->mutex);
            state->stopping = true;
        }
        state->changed.notify_all();
        return; // 当前回调会继续冲刷队列，不能等待自身完成。
    }
    std::scoped_lock stop_lock(state->stop_mutex);
    PTP_WORK work{};
    {
        std::scoped_lock lock(state->mutex);
        state->stopping = true;
        work = state->work;
        if (work && !state->pending.empty() && !state->scheduled) {
            state->scheduled = true;
            SubmitThreadpoolWork(work);
        }
    }
    state->changed.notify_all();
    if (work)
        WaitForThreadpoolWorkCallbacks(work, FALSE);
}

TransferPersistenceCoordinator::Diagnostics
TransferPersistenceCoordinator::DiagnosticsForTests() const {
    std::scoped_lock lock(state_->mutex);
    return {state_->scheduled, state_->pending.size(), state_->batches};
}

} // namespace SLink::app
