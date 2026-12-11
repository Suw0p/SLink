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

namespace SLink::app
{

#ifdef SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE
// 仅独立调度测试提供：模拟WorkerLoop返回后、原生句柄signaled前的慢收尾，
// 不在Windows loader lock下等待。生产构建没有该调用或测试钩子。
void EditorWorkerTestEpilogue() noexcept;
#endif

struct EditorWorkScheduler::Impl
{
    struct TWorkItem
    {
        std::chrono::steady_clock::time_point m_tDue;
        std::uint64_t m_nSequence{};
        std::string m_sLane;
        std::string m_sKey;
        std::function<void()> m_tAction;
    };

    struct WorkerSlot
    {
        std::thread m_tThread;
        std::string m_sLane;
        // mutex保护；线程句柄仅在锁外join。
        bool m_bActive{};
        bool m_tFinished{};
        ~WorkerSlot()
        {
            if (m_tThread.joinable())
            {
                m_tThread.join();
            }
        }
    };

    static thread_local Impl *pWorkerOwner;
    ErrorHandler m_tOnError;
    const std::size_t m_nMaximumWorkers;
    const std::chrono::milliseconds m_tIdleTimeout;
    std::vector<std::unique_ptr<WorkerSlot>> m_arWorkers;
    std::atomic_size_t m_tLiveWorkers{};
    std::size_t m_nRetiring{};
    std::mutex mutex;
    std::condition_variable m_tReady;
    std::list<TWorkItem> m_arWork;
    std::unordered_map<std::string, std::list<TWorkItem>::iterator> m_arLatest;
    std::uint64_t m_nNextSequence{};
    bool m_bStopping{};
    bool m_bJoining{};
    bool m_bJoined{};
    std::thread::id m_tJoinOwner;
    std::thread::id m_tCancellationOwner;
#if defined(SLINK_EDITOR_TESTS) || defined(SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE)
    unsigned m_nRejectedWorkerStarts{};
#endif

    explicit Impl(std::size_t nLimit, ErrorHandler tHandler, std::chrono::milliseconds tTimeout)
        : m_tOnError(std::move(tHandler)), m_nMaximumWorkers(nLimit), m_tIdleTimeout(tTimeout)
    {
        if (m_nMaximumWorkers == 0 || m_tIdleTimeout <= std::chrono::milliseconds::zero())
        {
            throw std::invalid_argument("Editor scheduler requires a worker");
        }
        m_arWorkers.reserve(m_nMaximumWorkers);
    }

    bool LaneAvailable(const std::string &sLane) const
    {
        return std::none_of(m_arWorkers.begin(),
                            m_arWorkers.end(),
                            [&](const auto &tSlot)
                            {
                                return tSlot->m_bActive &&
                                       (tSlot->m_sLane == sLane || tSlot->m_sLane == "control" || sLane == "control");
                            });
    }

    void Report(std::exception_ptr tFailure) noexcept
    {
        try
        {
            if (m_tOnError)
            {
                m_tOnError(std::move(tFailure));
            }
        }
        catch (...)
        {
            // 错误汇报本身不得终止工作线程。
        }
    }

    void ReapFinished()
    {
        // 工作回调可重入Enqueue，但不能等待其他worker退出，避免TLS/回调彼此join。
        if (pWorkerOwner == this)
        {
            return;
        }
        std::vector<std::unique_ptr<WorkerSlot>> arRetired;
        const auto tFullyExited = [](const auto &tSlot)
        {
            // WorkerLoop结束不等于线程退出：CRT随后还会执行用户TLS析构。日常重启
            // 只join已signaled的线程句柄，不能让UI Enqueue等待慢TLS；Stop另行等待全部。
            return tSlot->m_tFinished && tSlot->m_tThread.joinable() &&
                   WaitForSingleObject(tSlot->m_tThread.native_handle(), 0) == WAIT_OBJECT_0;
        };
        {
            std::scoped_lock tLock(mutex);
            if (m_bStopping || std::none_of(m_arWorkers.begin(), m_arWorkers.end(), tFullyExited))
            {
                return;
            }
            arRetired.reserve(m_arWorkers.size());
            for (auto tSlot = m_arWorkers.begin(); tSlot != m_arWorkers.end();)
            {
                if (tFullyExited(*tSlot))
                {
                    arRetired.push_back(std::move(*tSlot));
                    tSlot = m_arWorkers.erase(tSlot);
                }
                else
                {
                    ++tSlot;
                }
            }
            m_nRetiring += arRetired.size();
        }
        const auto tCount = arRetired.size();
        arRetired.clear(); // join及TLS析构全部在调度锁外。
        {
            std::scoped_lock tLock(mutex);
            m_nRetiring -= tCount;
        }
        m_tReady.notify_all();
    }

    void StartWorkerLocked()
    {
#if defined(SLINK_EDITOR_TESTS) || defined(SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE)
        if (m_nRejectedWorkerStarts)
        {
            --m_nRejectedWorkerStarts;
            throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
                                    "Injected editor worker creation failure");
        }
#endif
        // 允许最多同等数量的有限TLS收尾余量，但不增加工作并发。除法避免上限乘2溢出。
        if (m_arWorkers.size() / 2 >= m_nMaximumWorkers)
        {
            throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
                                    "Editor workers are still completing thread-local cleanup");
        }
        auto tSlot = std::make_unique<WorkerSlot>();
        auto *pRaw = tSlot.get();
        // 先放入登记表，再启动；若扩容/线程创建失败，不留下无主的joinable线程。
        m_arWorkers.push_back(std::move(tSlot));
        try
        {
            pRaw->m_tThread = std::thread(
                [this, pRaw]
                {
                    pWorkerOwner = this;
                    WorkerLoop(*pRaw);
#ifdef SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE
                    EditorWorkerTestEpilogue();
#endif
                });
        }
        catch (...)
        {
            m_arWorkers.pop_back();
            throw;
        }
        m_tLiveWorkers.fetch_add(1, std::memory_order_release);
    }

    void FinishWorkerLocked(WorkerSlot &tSlot)
    {
        tSlot.m_tFinished = true;
        m_tLiveWorkers.fetch_sub(1, std::memory_order_release);
        m_tReady.notify_all();
    }

    std::exception_ptr GrowRunnableWorkersLocked() noexcept
    {
        const auto tActive = static_cast<std::size_t>(std::count_if(m_arWorkers.begin(),
                                                                    m_arWorkers.end(),
                                                                    [](const auto &tSlot)
                                                                    {
                                                                        return tSlot->m_bActive;
                                                                    }));
        std::size_t nRunnableLanes{};
        bool bNeedsTimerKeeper{};
        const auto tNow = std::chrono::steady_clock::now();
        for (auto tCurrent = m_arWork.begin(); tCurrent != m_arWork.end(); ++tCurrent)
        {
            const auto &tItem = *tCurrent;
            if (!LaneAvailable(tItem.m_sLane))
            {
                continue;
            }
            if (tItem.m_tDue > tNow)
            {
                bNeedsTimerKeeper = true;
                continue;
            }
            if (tItem.m_sLane == "control")
            {
                if (nRunnableLanes == 0)
                {
                    nRunnableLanes = 1;
                }
                break;
            }
            if (std::none_of(m_arWork.begin(),
                             tCurrent,
                             [&](const auto &tEarlier)
                             {
                                 return tEarlier.m_tDue <= tNow && tEarlier.m_sLane == tItem.m_sLane;
                             }))
            {
                ++nRunnableLanes;
            }
            if (tActive + nRunnableLanes >= m_nMaximumWorkers)
            {
                break;
            }
        }
        const auto tDesired =
            (std::min)(m_nMaximumWorkers, tActive + nRunnableLanes + static_cast<std::size_t>(bNeedsTimerKeeper));
        while (m_tLiveWorkers.load(std::memory_order_acquire) < tDesired && m_arWorkers.size() / 2 < m_nMaximumWorkers)
        {
            try
            {
                StartWorkerLocked();
            }
            catch (...)
            {
                return std::current_exception();
            }
        }
        return {};
    }

    void WorkerLoop(WorkerSlot &tSlot)
    {
        for (;;)
        {
            std::function<void()> tAction;
            std::exception_ptr tGrowthFailure;
            {
                std::unique_lock tLock(mutex);
                const auto tIdleDeadline = std::chrono::steady_clock::now() + m_tIdleTimeout;
                for (;;)
                {
                    if (m_bStopping)
                    {
                        FinishWorkerLocked(tSlot);
                        return;
                    }
                    const auto tNow = std::chrono::steady_clock::now();
                    auto tRunnable = m_arWork.end();
                    std::optional<std::chrono::steady_clock::time_point> tNextDue;
                    // 只从当前可用 lane 中选最早到期项；同服务器串行，其他服务器不被其占锁阻塞。
                    for (auto tItem = m_arWork.begin(); tItem != m_arWork.end(); ++tItem)
                    {
                        if (!LaneAvailable(tItem->m_sLane))
                        {
                            continue;
                        }
                        if (tItem->m_tDue > tNow)
                        {
                            if (!tNextDue || tItem->m_tDue < *tNextDue)
                            {
                                tNextDue = tItem->m_tDue;
                            }
                            continue;
                        }
                        if (tRunnable == m_arWork.end() || tItem->m_tDue < tRunnable->m_tDue ||
                            (tItem->m_tDue == tRunnable->m_tDue && tItem->m_nSequence < tRunnable->m_nSequence))
                        {
                            tRunnable = tItem;
                        }
                    }
                    if (tRunnable == m_arWork.end())
                    {
                        // 保留一个真正空闲的计时keeper，而不是仅保留一个live线程。
                        // 其他线程可能被慢服务器占用；它们不能负责唤醒独立lane的延迟任务。
                        const auto tActive = static_cast<std::size_t>(std::count_if(m_arWorkers.begin(),
                                                                                    m_arWorkers.end(),
                                                                                    [](const auto &tWorker)
                                                                                    {
                                                                                        return tWorker->m_bActive;
                                                                                    }));
                        const bool bCanRetire = !tNextDue || m_tLiveWorkers.load() > tActive + 1;
                        if (bCanRetire && tNow >= tIdleDeadline)
                        {
                            FinishWorkerLocked(tSlot);
                            return;
                        }
                        auto tWake = tNextDue.value_or(std::chrono::steady_clock::time_point::max());
                        if (bCanRetire)
                        {
                            tWake = (std::min)(tWake, tIdleDeadline);
                        }
                        m_tReady.wait_until(tLock, tWake);
                        continue;
                    }
                    // 移动lane而不是复制进unordered_set；认领任务后不再分配内存，
                    // 避免分配失败把已从队列移除的任务静默丢掉。
                    tSlot.m_sLane = std::move(tRunnable->m_sLane);
                    tSlot.m_bActive = true;
                    tAction = std::move(tRunnable->m_tAction);
                    if (!tRunnable->m_sKey.empty())
                    {
                        m_arLatest.erase(tRunnable->m_sKey);
                    }
                    m_arWork.erase(tRunnable);
                    // 延迟任务到期也要按可运行lane扩容，不能只在Enqueue时计算。
                    tGrowthFailure = GrowRunnableWorkersLocked();
                    break;
                }
            }
            if (tGrowthFailure)
            {
                Report(std::move(tGrowthFailure));
            }
            try
            {
                // 业务 I/O 不持调度锁；任务失败也必须释放 lane，让后续保存/关闭继续运行。
                tAction();
            }
            catch (...)
            {
                Report(std::current_exception());
            }
            {
                std::scoped_lock tLock(mutex);
                tSlot.m_bActive = false;
                tSlot.m_sLane.clear();
            }
            m_tReady.notify_all();
        }
    }

    void CancelPending()
    {
        // 不默认构造list临时容器：MSVC会为sentinel分配，低内存析构同样会失败。
        for (;;)
        {
            std::function<void()> tCancelled;
            {
                std::scoped_lock tLock(mutex);
                if (m_arWork.empty())
                {
                    m_tCancellationOwner = {};
                    return;
                }
                tCancelled.swap(m_arWork.front().m_tAction);
                m_arWork.pop_front();
            }
            tCancelled = {}; // 资源/计数归还与闭包析构重入都不持调度锁。
        }
    }

    void Stop()
    {
        std::vector<std::unique_ptr<WorkerSlot>> arClosing;
        bool bCancelPending{};
        {
            std::unique_lock tLock(mutex);
            m_bStopping = true;
            m_arLatest.clear();
            // 取消闭包析构重入时不能等待另一个Stop的join，否则其worker可能正等
            // 当前闭包归还计数。只有首个取消者消费队列，其他Stop只参加退出合流。
            if (m_tCancellationOwner == std::this_thread::get_id())
            {
                return;
            }
            if (m_tCancellationOwner == std::thread::id{} && !m_arWork.empty())
            {
                m_tCancellationOwner = std::this_thread::get_id();
                bCancelPending = true;
            }
            // worker内Stop只请求停止；外部Stop/析构仍须等待完整join。
            if (pWorkerOwner == this)
            {
                tLock.unlock();
                m_tReady.notify_all();
                if (bCancelPending)
                {
                    CancelPending();
                }
                return;
            }
            if (m_bJoining)
            {
                if (m_tJoinOwner == std::this_thread::get_id())
                {
                    return; // 取消捕获析构重入，外层调用会完成join。
                }
                m_tReady.wait(tLock,
                              [&]
                              {
                                  return m_bJoined;
                              });
                return;
            }
            if (m_bJoined)
            {
                return;
            }
            m_bJoining = true;
            m_tJoinOwner = std::this_thread::get_id();
            arClosing.swap(m_arWorkers);
        }
        m_tReady.notify_all();
        if (bCancelPending)
        {
            CancelPending();
        }
        arClosing.clear(); // join时不持锁，错误回调/任务仍可安全返回。
        {
            std::unique_lock tLock(mutex);
            m_tReady.wait(tLock,
                          [&]
                          {
                              return m_nRetiring == 0;
                          });
            m_bJoined = true;
            m_bJoining = false;
            m_tJoinOwner = {};
        }
        m_tReady.notify_all();
    }

    bool Enqueue(std::string sLane, std::string sKey, std::function<void()> tAction, std::chrono::milliseconds tDelay)
    {
        if (!tAction)
        {
            return false;
        }
        ReapFinished();
        std::function<void()> tReplaced;
        std::exception_ptr tGrowthFailure;
        {
            std::unique_lock tLock(mutex);
            if (m_bStopping)
            {
                return false;
            }
            // 至少一个worker成功建立后才接收新任务。首个线程创建失败仍向调用方
            // 抛出，与过去构造失败一致；已经排队的任务绝不因扩容失败被丢弃。
            if (m_tLiveWorkers.load(std::memory_order_acquire) == 0 && m_arWorkers.size() / 2 >= m_nMaximumWorkers &&
                pWorkerOwner != this)
            {
                tLock.unlock();
                ReapFinished(); // 接受前再作一次非阻塞回收，覆盖刚完成TLS的边界。
                tLock.lock();
                if (m_bStopping)
                {
                    return false;
                }
            }
            if (m_tLiveWorkers.load(std::memory_order_acquire) == 0)
            {
                try
                {
                    StartWorkerLocked();
                }
                catch (...)
                {
                    const auto tFailure = std::current_exception();
                    tLock.unlock();
                    std::rethrow_exception(tFailure);
                }
            }
            const auto tDue = std::chrono::steady_clock::now() + tDelay;
            const auto tFound = sKey.empty() ? m_arLatest.end() : m_arLatest.find(sKey);
            if (tFound != m_arLatest.end())
            {
                auto &tItem = *tFound->second;
                tReplaced = std::move(tItem.m_tAction);
                tItem.m_tAction = std::move(tAction);
                tItem.m_sLane = std::move(sLane);
                tItem.m_tDue = tDue;
                tItem.m_nSequence = m_nNextSequence++;
            }
            else
            {
                auto tItem = m_arWork.emplace(
                    m_arWork.end(), tDue, m_nNextSequence++, std::move(sLane), std::move(sKey), std::move(tAction));
                if (!tItem->m_sKey.empty())
                {
                    try
                    {
                        m_arLatest.emplace(tItem->m_sKey, tItem);
                    }
                    catch (...)
                    {
                        tReplaced = std::move(tItem->m_tAction);
                        m_arWork.erase(tItem);
                        throw;
                    }
                }
            }
            // 排队数量不等于可运行并发：同一服务器永远串行，control与所有lane互斥。
            // 只为已经到期的独立lane扩容；延迟任务由现有的一个keeper负责唤醒。
            tGrowthFailure = GrowRunnableWorkersLocked();
        }
        m_tReady.notify_all();
        if (tGrowthFailure)
        {
            Report(std::move(tGrowthFailure));
        }
        return true;
    }
};

thread_local EditorWorkScheduler::Impl *EditorWorkScheduler::Impl::pWorkerOwner{};

EditorWorkScheduler::EditorWorkScheduler(std::size_t nMaximumWorkers,
                                         ErrorHandler tOnError,
                                         std::chrono::milliseconds tIdleTimeout)
    : m_pImpl(std::make_unique<Impl>(nMaximumWorkers, std::move(tOnError), tIdleTimeout))
{
}

EditorWorkScheduler::~EditorWorkScheduler()
{
    m_pImpl->Stop();
}

bool EditorWorkScheduler::Enqueue(std::string sLane, std::function<void()> tAction, std::chrono::milliseconds tDelay)
{
    return m_pImpl->Enqueue(std::move(sLane), {}, std::move(tAction), tDelay);
}

bool EditorWorkScheduler::EnqueueLatest(std::string sLane,
                                        std::string sKey,
                                        std::function<void()> tAction,
                                        std::chrono::milliseconds tDelay)
{
    if (sKey.empty())
    {
        throw std::invalid_argument("Coalesced editor task requires a key");
    }
    return m_pImpl->Enqueue(std::move(sLane), std::move(sKey), std::move(tAction), tDelay);
}

void EditorWorkScheduler::CancelLatest(const std::string &sKey)
{
    std::function<void()> tCancelled;
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        const auto tFound = m_pImpl->m_arLatest.find(sKey);
        if (tFound == m_pImpl->m_arLatest.end())
        {
            return;
        }
        tCancelled = std::move(tFound->second->m_tAction);
        m_pImpl->m_arWork.erase(tFound->second);
        m_pImpl->m_arLatest.erase(tFound);
    }
    m_pImpl->m_tReady.notify_all();
}

std::size_t EditorWorkScheduler::pending_count() const
{
    std::scoped_lock tLock(m_pImpl->mutex);
    return m_pImpl->m_bStopping ? 0 : m_pImpl->m_arWork.size();
}

void EditorWorkScheduler::Stop()
{
    m_pImpl->Stop();
}

std::size_t EditorWorkScheduler::worker_count() const noexcept
{
    return m_pImpl->m_tLiveWorkers.load(std::memory_order_acquire);
}

#if defined(SLINK_EDITOR_TESTS) || defined(SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE)
void EditorWorkScheduler::FailWorkerStartsForTesting(unsigned nCount)
{
    std::scoped_lock tLock(m_pImpl->mutex);
    m_pImpl->m_nRejectedWorkerStarts = nCount;
}
#endif

} // namespace SLink::app
