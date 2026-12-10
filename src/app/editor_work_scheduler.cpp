#include "app/editor_work_scheduler.hpp"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace SLink::app {

#ifdef SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE
// 仅独立调度测试提供：模拟WorkerLoop返回后、原生句柄signaled前的慢收尾，
// 不在Windows loader lock下等待。生产构建没有该调用或测试钩子。
void EditorWorkerTestEpilogue() noexcept;
#endif

struct EditorWorkScheduler::Impl {
    struct WorkItem {
        std::chrono::steady_clock::time_point due;
        std::uint64_t sequence{};
        std::string lane;
        std::string key;
        std::function<void()> action;
    };

    struct WorkerSlot {
        std::thread thread;
        std::string lane;
        bool active{}, finished{}; // mutex保护；线程句柄仅在锁外join。
        ~WorkerSlot() {
            if (thread.joinable())
                thread.join();
        }
    };

    static thread_local Impl* worker_owner;
    ErrorHandler on_error;
    const std::size_t maximum_workers;
    const std::chrono::milliseconds idle_timeout;
    std::vector<std::unique_ptr<WorkerSlot>> workers;
    std::atomic_size_t live_workers{};
    std::size_t retiring{};
    std::mutex mutex;
    std::condition_variable ready;
    std::list<WorkItem> work;
    std::unordered_map<std::string, std::list<WorkItem>::iterator> latest;
    std::uint64_t next_sequence{};
    bool stopping{};
    bool joining{}, joined{};
    std::thread::id join_owner;
    std::thread::id cancellation_owner;
#if defined(SLINK_EDITOR_TESTS) || defined(SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE)
    unsigned rejected_worker_starts{};
#endif

    explicit Impl(std::size_t limit, ErrorHandler handler, std::chrono::milliseconds timeout)
        : on_error(std::move(handler)), maximum_workers(limit), idle_timeout(timeout) {
        if (maximum_workers == 0 || idle_timeout <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("Editor scheduler requires a worker");
        }
        workers.reserve(maximum_workers);
    }

    bool LaneAvailable(const std::string& lane) const {
        return std::none_of(workers.begin(), workers.end(), [&](const auto& slot) {
            return slot->active &&
                   (slot->lane == lane || slot->lane == "control" || lane == "control");
        });
    }

    void Report(std::exception_ptr failure) noexcept {
        try {
            if (on_error)
                on_error(std::move(failure));
        } catch (...) {
            // 错误汇报本身不得终止工作线程。
        }
    }

    void ReapFinished() {
        // 工作回调可重入Enqueue，但不能等待其他worker退出，避免TLS/回调彼此join。
        if (worker_owner == this)
            return;
        std::vector<std::unique_ptr<WorkerSlot>> retired;
        const auto fully_exited = [](const auto& slot) {
            // WorkerLoop结束不等于线程退出：CRT随后还会执行用户TLS析构。日常重启
            // 只join已signaled的线程句柄，不能让UI Enqueue等待慢TLS；Stop另行等待全部。
            return slot->finished && slot->thread.joinable() &&
                   WaitForSingleObject(slot->thread.native_handle(), 0) == WAIT_OBJECT_0;
        };
        {
            std::scoped_lock lock(mutex);
            if (stopping || std::none_of(workers.begin(), workers.end(), fully_exited))
                return;
            retired.reserve(workers.size());
            for (auto slot = workers.begin(); slot != workers.end();) {
                if (fully_exited(*slot)) {
                    retired.push_back(std::move(*slot));
                    slot = workers.erase(slot);
                } else {
                    ++slot;
                }
            }
            retiring += retired.size();
        }
        const auto count = retired.size();
        retired.clear(); // join及TLS析构全部在调度锁外。
        {
            std::scoped_lock lock(mutex);
            retiring -= count;
        }
        ready.notify_all();
    }

    void StartWorkerLocked() {
#if defined(SLINK_EDITOR_TESTS) || defined(SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE)
        if (rejected_worker_starts) {
            --rejected_worker_starts;
            throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
                                    "Injected editor worker creation failure");
        }
#endif
        // 允许最多同等数量的有限TLS收尾余量，但不增加工作并发。除法避免上限乘2溢出。
        if (workers.size() / 2 >= maximum_workers)
            throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
                                    "Editor workers are still completing thread-local cleanup");
        auto slot = std::make_unique<WorkerSlot>();
        auto* raw = slot.get();
        // 先放入登记表，再启动；若扩容/线程创建失败，不留下无主的joinable线程。
        workers.push_back(std::move(slot));
        try {
            raw->thread = std::thread([this, raw] {
                worker_owner = this;
                WorkerLoop(*raw);
#ifdef SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE
                EditorWorkerTestEpilogue();
#endif
            });
        } catch (...) {
            workers.pop_back();
            throw;
        }
        live_workers.fetch_add(1, std::memory_order_release);
    }

    void FinishWorkerLocked(WorkerSlot& slot) {
        slot.finished = true;
        live_workers.fetch_sub(1, std::memory_order_release);
        ready.notify_all();
    }

    std::exception_ptr GrowRunnableWorkersLocked() noexcept {
        const auto active = static_cast<std::size_t>(
            std::count_if(workers.begin(), workers.end(), [](const auto& slot) {
                return slot->active;
            }));
        std::size_t runnable_lanes{};
        bool needs_timer_keeper{};
        const auto now = std::chrono::steady_clock::now();
        for (auto current = work.begin(); current != work.end(); ++current) {
            const auto& item = *current;
            if (!LaneAvailable(item.lane))
                continue;
            if (item.due > now) {
                needs_timer_keeper = true;
                continue;
            }
            if (item.lane == "control") {
                if (runnable_lanes == 0)
                    runnable_lanes = 1;
                break;
            }
            if (std::none_of(work.begin(), current, [&](const auto& earlier) {
                    return earlier.due <= now && earlier.lane == item.lane;
                }))
                ++runnable_lanes;
            if (active + runnable_lanes >= maximum_workers)
                break;
        }
        const auto desired =
            (std::min)(maximum_workers,
                       active + runnable_lanes + static_cast<std::size_t>(needs_timer_keeper));
        while (live_workers.load(std::memory_order_acquire) < desired &&
               workers.size() / 2 < maximum_workers) {
            try {
                StartWorkerLocked();
            } catch (...) {
                return std::current_exception();
            }
        }
        return {};
    }

    void WorkerLoop(WorkerSlot& slot) {
        for (;;) {
            std::function<void()> action;
            std::exception_ptr growth_failure;
            {
                std::unique_lock lock(mutex);
                const auto idle_deadline = std::chrono::steady_clock::now() + idle_timeout;
                for (;;) {
                    if (stopping) {
                        FinishWorkerLocked(slot);
                        return;
                    }
                    const auto now = std::chrono::steady_clock::now();
                    auto runnable = work.end();
                    std::optional<std::chrono::steady_clock::time_point> next_due;
                    for (auto item = work.begin(); item != work.end(); ++item) {
                        if (!LaneAvailable(item->lane)) {
                            continue;
                        }
                        if (item->due > now) {
                            if (!next_due || item->due < *next_due) {
                                next_due = item->due;
                            }
                            continue;
                        }
                        if (runnable == work.end() || item->due < runnable->due ||
                            (item->due == runnable->due && item->sequence < runnable->sequence)) {
                            runnable = item;
                        }
                    }
                    if (runnable == work.end()) {
                        // 保留一个真正空闲的计时keeper，而不是仅保留一个live线程。
                        // 其他线程可能被慢服务器占用；它们不能负责唤醒独立lane的延迟任务。
                        const auto active = static_cast<std::size_t>(
                            std::count_if(workers.begin(), workers.end(), [](const auto& worker) {
                                return worker->active;
                            }));
                        const bool can_retire = !next_due || live_workers.load() > active + 1;
                        if (can_retire && now >= idle_deadline) {
                            FinishWorkerLocked(slot);
                            return;
                        }
                        auto wake = next_due.value_or(std::chrono::steady_clock::time_point::max());
                        if (can_retire)
                            wake = (std::min)(wake, idle_deadline);
                        ready.wait_until(lock, wake);
                        continue;
                    }
                    // 移动lane而不是复制进unordered_set；认领任务后不再分配内存，
                    // 避免分配失败把已从队列移除的任务静默丢掉。
                    slot.lane = std::move(runnable->lane);
                    slot.active = true;
                    action = std::move(runnable->action);
                    if (!runnable->key.empty())
                        latest.erase(runnable->key);
                    work.erase(runnable);
                    // 延迟任务到期也要按可运行lane扩容，不能只在Enqueue时计算。
                    growth_failure = GrowRunnableWorkersLocked();
                    break;
                }
            }
            if (growth_failure)
                Report(std::move(growth_failure));
            try {
                action();
            } catch (...) {
                Report(std::current_exception());
            }
            {
                std::scoped_lock lock(mutex);
                slot.active = false;
                slot.lane.clear();
            }
            ready.notify_all();
        }
    }

    void CancelPending() {
        // 不默认构造list临时容器：MSVC会为sentinel分配，低内存析构同样会失败。
        for (;;) {
            std::function<void()> cancelled;
            {
                std::scoped_lock lock(mutex);
                if (work.empty()) {
                    cancellation_owner = {};
                    return;
                }
                cancelled.swap(work.front().action);
                work.pop_front();
            }
            cancelled = {}; // 资源/计数归还与闭包析构重入都不持调度锁。
        }
    }

    void Stop() {
        std::vector<std::unique_ptr<WorkerSlot>> closing;
        bool cancel_pending{};
        {
            std::unique_lock lock(mutex);
            stopping = true;
            latest.clear();
            // 取消闭包析构重入时不能等待另一个Stop的join，否则其worker可能正等
            // 当前闭包归还计数。只有首个取消者消费队列，其他Stop只参加退出合流。
            if (cancellation_owner == std::this_thread::get_id())
                return;
            if (cancellation_owner == std::thread::id{} && !work.empty()) {
                cancellation_owner = std::this_thread::get_id();
                cancel_pending = true;
            }
            // worker内Stop只请求停止；外部Stop/析构仍须等待完整join。
            if (worker_owner == this) {
                lock.unlock();
                ready.notify_all();
                if (cancel_pending)
                    CancelPending();
                return;
            }
            if (joining) {
                if (join_owner == std::this_thread::get_id())
                    return; // 取消捕获析构重入，外层调用会完成join。
                ready.wait(lock, [&] {
                    return joined;
                });
                return;
            }
            if (joined)
                return;
            joining = true;
            join_owner = std::this_thread::get_id();
            closing.swap(workers);
        }
        ready.notify_all();
        if (cancel_pending)
            CancelPending();
        closing.clear(); // join时不持锁，错误回调/任务仍可安全返回。
        {
            std::unique_lock lock(mutex);
            ready.wait(lock, [&] {
                return retiring == 0;
            });
            joined = true;
            joining = false;
            join_owner = {};
        }
        ready.notify_all();
    }

    bool Enqueue(std::string lane,
                 std::string key,
                 std::function<void()> action,
                 std::chrono::milliseconds delay) {
        if (!action)
            return false;
        ReapFinished();
        std::function<void()> replaced;
        std::exception_ptr growth_failure;
        {
            std::unique_lock lock(mutex);
            if (stopping)
                return false;
            // 至少一个worker成功建立后才接收新任务。首个线程创建失败仍向调用方
            // 抛出，与过去构造失败一致；已经排队的任务绝不因扩容失败被丢弃。
            if (live_workers.load(std::memory_order_acquire) == 0 &&
                workers.size() / 2 >= maximum_workers && worker_owner != this) {
                lock.unlock();
                ReapFinished(); // 接受前再作一次非阻塞回收，覆盖刚完成TLS的边界。
                lock.lock();
                if (stopping)
                    return false;
            }
            if (live_workers.load(std::memory_order_acquire) == 0) {
                try {
                    StartWorkerLocked();
                } catch (...) {
                    const auto failure = std::current_exception();
                    lock.unlock();
                    std::rethrow_exception(failure);
                }
            }
            const auto due = std::chrono::steady_clock::now() + delay;
            const auto found = key.empty() ? latest.end() : latest.find(key);
            if (found != latest.end()) {
                auto& item = *found->second;
                replaced = std::move(item.action);
                item.action = std::move(action);
                item.lane = std::move(lane);
                item.due = due;
                item.sequence = next_sequence++;
            } else {
                auto item = work.emplace(work.end(),
                                         due,
                                         next_sequence++,
                                         std::move(lane),
                                         std::move(key),
                                         std::move(action));
                if (!item->key.empty()) {
                    try {
                        latest.emplace(item->key, item);
                    } catch (...) {
                        replaced = std::move(item->action);
                        work.erase(item);
                        throw;
                    }
                }
            }
            // 排队数量不等于可运行并发：同一服务器永远串行，control与所有lane互斥。
            // 只为已经到期的独立lane扩容；延迟任务由现有的一个keeper负责唤醒。
            growth_failure = GrowRunnableWorkersLocked();
        }
        ready.notify_all();
        if (growth_failure)
            Report(std::move(growth_failure));
        return true;
    }
};

thread_local EditorWorkScheduler::Impl* EditorWorkScheduler::Impl::worker_owner{};

EditorWorkScheduler::EditorWorkScheduler(std::size_t maximum_workers,
                                         ErrorHandler on_error,
                                         std::chrono::milliseconds idle_timeout)
    : impl_(std::make_unique<Impl>(maximum_workers, std::move(on_error), idle_timeout)) {}

EditorWorkScheduler::~EditorWorkScheduler() {
    impl_->Stop();
}

bool EditorWorkScheduler::Enqueue(std::string lane,
                                  std::function<void()> action,
                                  std::chrono::milliseconds delay) {
    return impl_->Enqueue(std::move(lane), {}, std::move(action), delay);
}

bool EditorWorkScheduler::EnqueueLatest(std::string lane,
                                        std::string key,
                                        std::function<void()> action,
                                        std::chrono::milliseconds delay) {
    if (key.empty())
        throw std::invalid_argument("Coalesced editor task requires a key");
    return impl_->Enqueue(std::move(lane), std::move(key), std::move(action), delay);
}

void EditorWorkScheduler::CancelLatest(const std::string& key) {
    std::function<void()> cancelled;
    {
        std::scoped_lock lock(impl_->mutex);
        const auto found = impl_->latest.find(key);
        if (found == impl_->latest.end())
            return;
        cancelled = std::move(found->second->action);
        impl_->work.erase(found->second);
        impl_->latest.erase(found);
    }
    impl_->ready.notify_all();
}

std::size_t EditorWorkScheduler::pending_count() const {
    std::scoped_lock lock(impl_->mutex);
    return impl_->stopping ? 0 : impl_->work.size();
}

void EditorWorkScheduler::Stop() {
    impl_->Stop();
}

std::size_t EditorWorkScheduler::worker_count() const noexcept {
    return impl_->live_workers.load(std::memory_order_acquire);
}

#if defined(SLINK_EDITOR_TESTS) || defined(SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE)
void EditorWorkScheduler::FailWorkerStartsForTesting(unsigned count) {
    std::scoped_lock lock(impl_->mutex);
    impl_->rejected_worker_starts = count;
}
#endif

} // namespace SLink::app
