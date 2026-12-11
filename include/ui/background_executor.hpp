#pragma once

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace SLink::ui::detail
{

// 提交、取消和异常都通过最后一个 ticket 的析构归还计数，不能依赖任务手工调用 End。
class BackgroundActivity final
{
    struct State
    {
        std::mutex mutex;
        std::condition_variable idle;
        std::size_t count{};
    };
    struct Ticket
    {
        std::shared_ptr<State> state;
        bool armed{};
        ~Ticket()
        {
            if (!armed)
            {
                return;
            }
            std::scoped_lock lock(state->mutex);
            if (--state->count == 0)
            {
                state->idle.notify_all();
            }
        }
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();

public:
    [[nodiscard]] std::shared_ptr<void> Track()
    {
        auto ticket = std::make_shared<Ticket>();
        ticket->state = state_;
        std::scoped_lock lock(state_->mutex);
        ++state_->count;
        ticket->armed = true;
        return ticket;
    }
    // 只能从不持有本活动 ticket 的外部线程等待，否则会等待自己的最后一个引用。
    void WaitForIdle() const
    {
        std::unique_lock lock(state_->mutex);
        state_->idle.wait(lock,
                          [&]
                          {
                              return state_->count == 0;
                          });
    }
};

// UI 页面共享的小型工作池，用于本地目录枚举、图标解析等短任务。析构时停止接收任务
// 并清空尚未开始的队列。远程 libssh2 操作不得提交到这里。
class BackgroundExecutor final
{
public:
    using ThreadFactory = std::function<std::jthread(std::function<void(std::stop_token)>)>;

    explicit BackgroundExecutor(const std::size_t worker_count = 2,
                                ThreadFactory factory = {},
                                std::chrono::milliseconds idle_timeout = std::chrono::seconds(3))
        : m_nMaximumWorkers(std::max<std::size_t>(1, worker_count)), m_tFactory(std::move(factory)),
          m_tIdleTimeout(std::max(idle_timeout, std::chrono::milliseconds(1)))
    {
    }

    ~BackgroundExecutor()
    {
        Stop();
    }

    void Stop()
    {
        std::vector<std::unique_ptr<Worker>> closing;
        bool cancel_pending{};
        {
            std::unique_lock lock(mutex_);
            m_bStopping = true;
            if (m_tCancellationOwner == std::this_thread::get_id())
            {
                return;
            }
            if (m_tCancellationOwner == std::thread::id{} && !m_arTasks.empty())
            {
                m_tCancellationOwner = std::this_thread::get_id();
                cancel_pending = true;
            }
            if (worker_owner_ == this)
            {
                lock.unlock();
                changed_.notify_all();
                if (cancel_pending)
                {
                    CancelPending();
                }
                return;
            }
            if (m_bJoining)
            {
                if (m_tJoinOwner == std::this_thread::get_id())
                {
                    return;
                }
                changed_.wait(lock,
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
            closing.swap(m_arWorkers);
        }
        changed_.notify_all();
        // 先归还未开始任务的计数，再等待仍在执行的线程，不能倒过来互相等待。
        if (cancel_pending)
        {
            CancelPending();
        }
        for (auto &worker : closing)
        {
            if (worker->thread.joinable())
            {
                worker->thread.join();
            }
        }
        {
            std::scoped_lock lock(mutex_);
            m_bJoined = true;
            m_bJoining = false;
            m_tJoinOwner = {};
        }
        changed_.notify_all();
        // 任务捕获的端点/RAII 守卫可能阻塞或获取其他锁，在队列锁外析构。
    }

    BackgroundExecutor(const BackgroundExecutor &) = delete;
    BackgroundExecutor &operator=(const BackgroundExecutor &) = delete;

    bool Submit(std::function<void()> task)
    {
        return SubmitLatest({}, std::move(task));
    }

    // 同键尚未开始的目录请求仅保留最新一次；已开始的I/O由代次检查安全丢弃。
    bool SubmitLatest(std::string key, std::function<void()> task)
    {
        if (!task)
        {
            return false;
        }
        std::function<void()> replaced;
        {
            std::scoped_lock lock(mutex_);
            if (m_bStopping)
            {
                return false;
            }
            // 只回收原生句柄已signaled的线程，绝不在UI提交时等待慢TLS清理。
            std::erase_if(m_arWorkers,
                          [](const auto &worker)
                          {
                              if (!worker->finished ||
                                  WaitForSingleObject(worker->thread.native_handle(), 0) != WAIT_OBJECT_0)
                              {
                                  return false;
                              }
                              worker->thread.join();
                              return true;
                          });
            if (m_nLiveWorkers == 0)
            {
                StartWorkerLocked(); // 未接受任务时的创建失败可向调用者抛出。
            }
            const auto found = key.empty() ? m_arTasks.end()
                                           : std::find_if(m_arTasks.begin(),
                                                          m_arTasks.end(),
                                                          [&](const auto &item)
                                                          {
                                                              return item.key == key;
                                                          });
            if (found != m_arTasks.end())
            {
                replaced = std::move(found->action);
                found->action = std::move(task);
            }
            else
            {
                // 先分配空节点；分配失败时task仍在参数中，捕获析构发生在解锁后。
                auto &item = m_arTasks.emplace_back();
                item.key = std::move(key);
                item.action = std::move(task);
            }
            const auto desired = (std::min)(m_nMaximumWorkers, m_nActiveWorkers + m_arTasks.size());
            while (m_nLiveWorkers < desired)
            {
                try
                {
                    StartWorkerLocked();
                }
                catch (...)
                {
                    break;
                } // 已接受任务仍由存活线程执行，不能假报提交失败。
            }
        }
        changed_.notify_one();
        return true;
    }

    [[nodiscard]] std::size_t worker_count() const
    {
        std::scoped_lock lock(mutex_);
        return m_nLiveWorkers;
    }

private:
    void CancelPending()
    {
        // 直接消费已有节点，不能为了析构再默认构造会分配内存的deque。
        for (;;)
        {
            std::function<void()> cancelled;
            {
                std::scoped_lock lock(mutex_);
                if (m_arTasks.empty())
                {
                    m_tCancellationOwner = {};
                    return;
                }
                cancelled.swap(m_arTasks.front().action);
                m_arTasks.pop_front();
            }
            cancelled = {}; // 计数票据及重入Stop的捕获都在队列锁外析构。
        }
    }

    struct Work
    {
        std::string key;
        std::function<void()> action;
    };
    struct Worker
    {
        std::jthread thread;
        bool finished{};
    };
    inline static thread_local BackgroundExecutor *worker_owner_{};

    void StartWorkerLocked()
    {
        if (m_arWorkers.size() / 2 >= m_nMaximumWorkers)
        {
            throw std::runtime_error("Background workers are still retiring");
        }
        auto slot = std::make_unique<Worker>();
        auto *raw = slot.get();
        m_arWorkers.push_back(std::move(slot));
        try
        {
            auto action = [this, raw](std::stop_token stop)
            {
                worker_owner_ = this;
                Run(*raw, stop);
            };
            raw->thread = m_tFactory ? m_tFactory(action) : std::jthread(action);
            if (!raw->thread.joinable())
            {
                throw std::runtime_error("Background worker factory returned no thread");
            }
        }
        catch (...)
        {
            m_arWorkers.pop_back();
            throw;
        }
        ++m_nLiveWorkers;
    }

    void Run(Worker &slot, const std::stop_token stop) noexcept
    {
        for (;;)
        {
            std::function<void()> task;
            {
                std::unique_lock lock(mutex_);
                const bool ready =
                    changed_.wait_for(lock,
                                      m_tIdleTimeout,
                                      [this, stop]
                                      {
                                          return stop.stop_requested() || m_bStopping || !m_arTasks.empty();
                                      });
                if (!ready || stop.stop_requested() || m_bStopping)
                {
                    slot.finished = true;
                    --m_nLiveWorkers;
                    return;
                }
                task = std::move(m_arTasks.front().action);
                m_arTasks.pop_front();
                ++m_nActiveWorkers;
            }
            try
            {
                task();
            }
            catch (...)
            {
                // 任务应自行上报错误；此处只作为最后边界，防止共享工作线程退出。
            }
            // 捕获资源的析构也算本次任务的一部分，且不可持队列锁。
            task = {};
            {
                std::scoped_lock lock(mutex_);
                --m_nActiveWorkers;
            }
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Work> m_arTasks;
    std::vector<std::unique_ptr<Worker>> m_arWorkers;
    const std::size_t m_nMaximumWorkers;
    ThreadFactory m_tFactory;
    const std::chrono::milliseconds m_tIdleTimeout;
    std::size_t m_nLiveWorkers{};
    std::size_t m_nActiveWorkers{};
    bool m_bStopping{};
    bool m_bJoining{};
    bool m_bJoined{};
    std::thread::id m_tJoinOwner;
    std::thread::id m_tCancellationOwner;
};

} // namespace SLink::ui::detail
