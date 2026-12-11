// 单连接 Reactor 实现：串行执行网络任务，并用内部唤醒 socket 统一处理中止、带外输入
// 和 WinSock 就绪等待，避免 libssh2 被多线程并发调用。
#include "ssh/network_reactor.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace SLink::ssh
{

void ReactorTaskHandle::notify() const
{
    if (m_tWake)
    {
        m_tWake();
    }
}

void ReactorTaskHandle::cancel() const
{
    if (!state_)
    {
        return;
    }
    state_->store(true, std::memory_order_release);
    if (m_tWake)
    {
        m_tWake();
    }
}

class NetworkReactor::Impl : public std::enable_shared_from_this<Impl>
{
public:
    struct TItem
    {
        ReactorTaskId m_tId{};
        ReactorTask m_tTask;
        ReactorCompletion m_tCompletion;
        std::shared_ptr<std::atomic_bool> cancelled;
    };

    explicit Impl(std::shared_ptr<IUiDispatcher> pDispatcher) : m_pUiDispatcher(std::move(pDispatcher))
    {
        if (!m_pUiDispatcher)
        {
            throw std::invalid_argument("NetworkReactor requires a UI dispatcher");
        }
        WSADATA tData{};
        if (WSAStartup(MAKEWORD(2, 2), &tData) != 0)
        {
            throw std::runtime_error("WSAStartup failed for NetworkReactor");
        }
        m_bWinsockStarted = true;
        try
        {
            CreateWakePair();
        }
        catch (...)
        {
            if (m_hWakeSender != INVALID_SOCKET)
            {
                closesocket(m_hWakeSender);
                m_hWakeSender = INVALID_SOCKET;
            }
            if (m_hWakeReceiver != INVALID_SOCKET)
            {
                closesocket(m_hWakeReceiver);
                m_hWakeReceiver = INVALID_SOCKET;
            }
            WSACleanup();
            m_bWinsockStarted = false;
            throw;
        }
    }

    ~Impl()
    {
        if (m_hWakeSender != INVALID_SOCKET)
        {
            closesocket(m_hWakeSender);
        }
        if (m_hWakeReceiver != INVALID_SOCKET)
        {
            closesocket(m_hWakeReceiver);
        }
        if (m_bWinsockStarted)
        {
            WSACleanup();
        }
    }

    void Start()
    {
        // 构造线程必须等 worker_id 发布后才能返回，否则紧接着调用 is_reactor_thread
        // 或 submit/关闭时可能观察到尚未初始化的线程状态。
        auto tSelf = shared_from_this();
        m_tWorker = std::thread(
            [tSelf = std::move(tSelf)]
            {
                tSelf->Run();
            });
        std::unique_lock tLock(mutex);
        m_tStarted.wait(tLock,
                        [this]
                        {
                            return m_bWorkerStarted;
                        });
    }

    void CreateWakePair()
    {
        m_hWakeReceiver = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        m_hWakeSender = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_hWakeReceiver == INVALID_SOCKET || m_hWakeSender == INVALID_SOCKET)
        {
            throw std::runtime_error("Cannot create NetworkReactor wake sockets");
        }
        sockaddr_in tAddress{};
        tAddress.sin_family = AF_INET;
        tAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        tAddress.sin_port = 0;
        if (bind(m_hWakeReceiver, reinterpret_cast<const sockaddr *>(&tAddress), sizeof(tAddress)) != 0)
        {
            throw std::runtime_error("Cannot bind NetworkReactor wake socket");
        }
        int nAddressLength = sizeof(tAddress);
        if (getsockname(m_hWakeReceiver, reinterpret_cast<sockaddr *>(&tAddress), &nAddressLength) != 0 ||
            connect(m_hWakeSender, reinterpret_cast<const sockaddr *>(&tAddress), sizeof(tAddress)) != 0)
        {
            throw std::runtime_error("Cannot connect NetworkReactor wake socket");
        }
        u_long tNonblocking = 1;
        if (ioctlsocket(m_hWakeReceiver, FIONBIO, &tNonblocking) != 0 ||
            ioctlsocket(m_hWakeSender, FIONBIO, &tNonblocking) != 0)
        {
            throw std::runtime_error("Cannot make NetworkReactor wake sockets non-blocking");
        }
    }

    void Wake() noexcept
    {
        if (m_hWakeSender == INVALID_SOCKET)
        {
            return;
        }
        const char chByte = 1;
        const auto tIgnored = send(m_hWakeSender, &chByte, 1, 0);
        (void)tIgnored;
        m_tQueueChanged.notify_one();
    }

    void DrainWakeSocket() noexcept
    {
        std::array<char, 128> arBuffer{};
        while (recv(m_hWakeReceiver, arBuffer.data(), static_cast<int>(arBuffer.size()), 0) > 0)
        {
        }
    }

    void DispatchCompletion(TItem tItem, Status tStatus, bool bWasCancelled)
    {
        if (!tItem.m_tCompletion)
        {
            return;
        }
        ReactorTaskResult tResult{tItem.m_tId, std::move(tStatus), bWasCancelled};
        auto tCompletion = std::move(tItem.m_tCompletion);
        m_pUiDispatcher->post(
            [tCompletion = std::move(tCompletion), tResult = std::move(tResult)]() mutable
            {
                tCompletion(std::move(tResult));
            });
    }

    void Run()
    {
        // 队列中的任务严格串行执行。锁只用于领取任务和更新 active_cancellation，
        // 实际网络操作及完成回调投递均在锁外，避免阻塞其他线程的 cancel/submit。
        {
            std::scoped_lock tLock(mutex);
            m_tWorkerId = std::this_thread::get_id();
            m_bWorkerStarted = true;
        }
        m_tStarted.notify_all();

        for (;;)
        {
            TItem tItem;
            {
                std::unique_lock tLock(mutex);
                m_tQueueChanged.wait(tLock,
                                     [this]
                                     {
                                         return m_bStopping || !m_arQueue.empty();
                                     });
                if (m_bStopping && m_arQueue.empty())
                {
                    break;
                }
                tItem = std::move(m_arQueue.front());
                m_arQueue.pop_front();
                m_pActiveCancellation = tItem.cancelled;
            }

            const CancellationToken tToken(tItem.cancelled);
            Status tStatus;
            bool bCancelled = tToken.is_cancelled();
            if (bCancelled)
            {
                tStatus = {ErrorCode::cancelled, L"Network task was cancelled."};
            }
            else
            {
                try
                {
                    tStatus = tItem.m_tTask(tToken);
                }
                catch (const std::exception &tError)
                {
                    std::string_view sText(tError.what() != nullptr ? tError.what() : "");
                    tStatus = {ErrorCode::io_error, std::wstring(sText.begin(), sText.end())};
                }
                catch (...)
                {
                    tStatus = {ErrorCode::io_error, L"Unhandled exception in network reactor task."};
                }
                bCancelled = tToken.is_cancelled();
                if (bCancelled && tStatus.is_ok())
                {
                    tStatus = {ErrorCode::cancelled, L"Network task was cancelled."};
                }
            }
            {
                std::scoped_lock tLock(mutex);
                m_pActiveCancellation.reset();
            }
            try
            {
                DispatchCompletion(std::move(tItem), std::move(tStatus), bCancelled);
            }
            catch (...)
            {
                // UI Dispatcher 异常不能杀死唯一网络所有者并遗留 SSH 句柄；Dispatcher
                // 本身应在抛出前记录失败。
            }
        }
    }

    void ReleaseResource(const std::function<void(std::shared_ptr<void> &)> &pTransfer)
    {
        // 空holder及队列节点全部准备好后，才在同一队列锁内接收引用。worker在解锁前
        // 不可能消费它，避免“后台先释放、最后一份引用反而在UI析构”的竞态。
        auto tHolder = std::make_shared<std::shared_ptr<void>>();
        ReactorTask tTask = [tHolder](const CancellationToken &)
        {
            return Status::ok();
        };
        auto tCancellation = std::make_shared<std::atomic_bool>(false);
        {
            std::scoped_lock tLock(mutex);
            if (m_bStopping)
            {
                throw std::logic_error("NetworkReactor is shutting down");
            }
            m_arQueue.push_back({m_tNextId, std::move(tTask), {}, std::move(tCancellation)});
            tTask = {};          // 不依赖std::function移动后的状态；UI局部捕获在交接前全部清空。
            pTransfer(*tHolder); // 只调用头文件内的noexcept shared_ptr移动，不分配内存。
            tHolder.reset();     // 解锁前仅队列拥有holder；取消任务时也在run中释放。
            ++m_tNextId;
        }
        Wake();
    }

    ReactorTaskHandle Submit(ReactorTask tTask, ReactorCompletion tCompletion)
    {
        // 为每个任务分配独立原子取消状态，入队后唤醒 Reactor。返回句柄只持有弱唤醒
        // 回调，因此句柄晚于 Reactor 销毁也不会延长整个网络线程生命周期。
        if (!tTask)
        {
            throw std::invalid_argument("Network reactor task cannot be empty");
        }
        auto tCancellation = std::make_shared<std::atomic_bool>(false);
        ReactorTaskId tId = 0;
        {
            std::scoped_lock tLock(mutex);
            if (m_bStopping)
            {
                throw std::logic_error("NetworkReactor is shutting down");
            }
            tId = m_tNextId++;
            m_arQueue.push_back({tId, std::move(tTask), std::move(tCompletion), tCancellation});
        }
        const std::weak_ptr<Impl> pWeak = shared_from_this();
        Wake();
        return ReactorTaskHandle(tId,
                                 std::move(tCancellation),
                                 [pWeak]
                                 {
                                     if (const auto tSelf = pWeak.lock())
                                     {
                                         tSelf->Wake();
                                     }
                                 });
    }

    bool WaitSocket(std::uintptr_t tNativeSocket,
                    WaitDirection tDirections,
                    std::chrono::milliseconds tTimeout,
                    const CancellationToken &tCancellation,
                    bool bReturnOnNotification)
    {
        if (std::this_thread::get_id() != m_tWorkerId || tCancellation.is_cancelled())
        {
            return false;
        }
        const auto tSocketValue = static_cast<SOCKET>(tNativeSocket);
        if (tSocketValue == INVALID_SOCKET)
        {
            return false;
        }

        const auto tDeadline = std::chrono::steady_clock::now() + std::max(tTimeout, std::chrono::milliseconds::zero());
        for (;;)
        {
            if (tCancellation.is_cancelled())
            {
                return false;
            }
            const auto tNow = std::chrono::steady_clock::now();
            if (tNow >= tDeadline)
            {
                return false;
            }
            const auto tRemaining = std::chrono::duration_cast<std::chrono::milliseconds>(tDeadline - tNow);
            const auto tWaitMs =
                static_cast<int>(std::min<std::int64_t>(tRemaining.count(), std::numeric_limits<int>::max()));

            // 同时等待网络与本地唤醒，取消/新输入不必等网络超时才能被工作线程处理。
            WSAPOLLFD tDescriptors[2]{};
            tDescriptors[0].fd = tSocketValue;
            if (tDirections == WaitDirection::none || has_direction(tDirections, WaitDirection::read))
            {
                tDescriptors[0].events |= POLLRDNORM;
            }
            if (tDirections == WaitDirection::none || has_direction(tDirections, WaitDirection::write))
            {
                tDescriptors[0].events |= POLLWRNORM;
            }
            tDescriptors[1].fd = m_hWakeReceiver;
            tDescriptors[1].events = POLLRDNORM;

            const auto tResult = WSAPoll(tDescriptors, 2, tWaitMs);
            if (tResult == SOCKET_ERROR || tResult == 0)
            {
                return false;
            }
            if ((tDescriptors[1].revents & POLLRDNORM) != 0)
            {
                DrainWakeSocket();
                if (tCancellation.is_cancelled())
                {
                    return false;
                }
                if (bReturnOnNotification)
                {
                    return false;
                }
            }
            if ((tDescriptors[0].revents & (POLLRDNORM | POLLWRNORM | POLLERR | POLLHUP | POLLNVAL)) != 0)
            {
                return (tDescriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL)) == 0;
            }
        }
    }

    bool WaitForNotification(std::chrono::milliseconds tTimeout, const CancellationToken &tCancellation)
    {
        if (std::this_thread::get_id() != m_tWorkerId || tCancellation.is_cancelled() ||
            tTimeout <= std::chrono::milliseconds::zero())
        {
            return false;
        }
        const auto tDeadline = std::chrono::steady_clock::now() + tTimeout;
        for (;;)
        {
            if (tCancellation.is_cancelled())
            {
                return false;
            }
            const auto tNow = std::chrono::steady_clock::now();
            if (tNow >= tDeadline)
            {
                return false;
            }
            const auto tRemaining = std::chrono::duration_cast<std::chrono::milliseconds>(tDeadline - tNow);
            const auto tWaitMs =
                static_cast<int>(std::min<std::int64_t>(tRemaining.count(), std::numeric_limits<int>::max()));
            WSAPOLLFD tDescriptor{};
            tDescriptor.fd = m_hWakeReceiver;
            tDescriptor.events = POLLRDNORM;
            // 不在进入等待前清空队列。通知可以先于WSAPoll到达，必须仍能唤醒本轮。
            const auto tResult = WSAPoll(&tDescriptor, 1, tWaitMs);
            if (tResult == SOCKET_ERROR || tResult == 0 || (tDescriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            {
                return false;
            }
            if ((tDescriptor.revents & POLLRDNORM) != 0)
            {
                DrainWakeSocket();
                return !tCancellation.is_cancelled();
            }
        }
    }

    void Shutdown()
    {
        // 先在锁内标记排队和活动任务取消，再通过 wake socket 中断 WSAPoll，最后 join。
        // 禁止从 Reactor 自身任务调用，以免线程等待自己造成死锁。
        {
            std::scoped_lock tLock(mutex);
            if (!m_bStopping)
            {
                m_bStopping = true;
                for (auto &tItem : m_arQueue)
                {
                    tItem.cancelled->store(true, std::memory_order_release);
                }
                if (m_pActiveCancellation)
                {
                    m_pActiveCancellation->store(true, std::memory_order_release);
                }
            }
        }
        Wake();
        if (m_tWorker.joinable())
        {
            if (m_tWorker.get_id() == std::this_thread::get_id())
            {
                throw std::logic_error("NetworkReactor cannot be destroyed from its own task");
            }
            m_tWorker.join();
        }
    }

    std::shared_ptr<IUiDispatcher> m_pUiDispatcher;
    mutable std::mutex mutex;
    std::condition_variable m_tQueueChanged;
    std::condition_variable m_tStarted;
    std::deque<TItem> m_arQueue;
    std::shared_ptr<std::atomic_bool> m_pActiveCancellation;
    std::thread m_tWorker;
    std::thread::id m_tWorkerId;
    bool m_bWorkerStarted{};
    bool m_bStopping{};
    bool m_bWinsockStarted{};
    ReactorTaskId m_tNextId{1};
    SOCKET m_hWakeReceiver{INVALID_SOCKET};
    SOCKET m_hWakeSender{INVALID_SOCKET};
};

NetworkReactor::NetworkReactor(std::shared_ptr<IUiDispatcher> pUiDispatcher)
    : m_pImpl(std::make_shared<Impl>(std::move(pUiDispatcher)))
{
    m_pImpl->Start();
}

NetworkReactor::~NetworkReactor()
{
    if (!m_pImpl)
    {
        return;
    }
    try
    {
        m_pImpl->Shutdown();
    }
    catch (...)
    {
        std::terminate();
    }
}

void NetworkReactor::release_on_reactor_impl(const std::function<void(std::shared_ptr<void> &)> &pTransfer)
{
    m_pImpl->ReleaseResource(pTransfer);
}

ReactorTaskHandle NetworkReactor::submit(ReactorTask tTask, ReactorCompletion tCompletion)
{
    return m_pImpl->Submit(std::move(tTask), std::move(tCompletion));
}

void NetworkReactor::shutdown()
{
    m_pImpl->Shutdown();
}

std::function<void()> NetworkReactor::make_waker() const
{
    const std::weak_ptr<Impl> pWeak = m_pImpl;
    return [pWeak]
    {
        if (const auto tSelf = pWeak.lock())
        {
            tSelf->Wake();
        }
    };
}

bool NetworkReactor::is_reactor_thread() const noexcept
{
    return std::this_thread::get_id() == m_pImpl->m_tWorkerId;
}

std::thread::id NetworkReactor::thread_id() const noexcept
{
    return m_pImpl->m_tWorkerId;
}

std::size_t NetworkReactor::pending_count() const noexcept
{
    std::scoped_lock tLock(m_pImpl->mutex);
    return m_pImpl->m_arQueue.size();
}

bool NetworkReactor::wait_socket(std::uintptr_t tNativeSocket,
                                 WaitDirection tDirections,
                                 std::chrono::milliseconds tTimeout,
                                 const CancellationToken &tCancellation,
                                 bool bReturnOnNotification)
{
    return m_pImpl->WaitSocket(tNativeSocket, tDirections, tTimeout, tCancellation, bReturnOnNotification);
}

bool NetworkReactor::wait_for_notification(std::chrono::milliseconds tTimeout, const CancellationToken &tCancellation)
{
    return m_pImpl->WaitForNotification(tTimeout, tCancellation);
}

SocketWaitCallback NetworkReactor::make_socket_waiter(CancellationToken tCancellation,
                                                      std::function<std::uintptr_t()> tSocketProvider)
{
    if (!tSocketProvider)
    {
        throw std::invalid_argument("Socket provider cannot be empty");
    }
    const std::weak_ptr<Impl> pWeak = m_pImpl;
    return [pWeak, tCancellation = std::move(tCancellation), tSocketProvider = std::move(tSocketProvider)](
               WaitDirection tDirections, std::chrono::milliseconds tTimeout)
    {
        const auto tSelf = pWeak.lock();
        return tSelf && tSelf->WaitSocket(tSocketProvider(), tDirections, tTimeout, tCancellation, false);
    };
}

Status NetworkReactor::bind_session_waiter(const std::shared_ptr<SshSession> &pSession, CancellationToken tCancellation)
{
    if (!pSession)
    {
        return {ErrorCode::invalid_argument, L"Cannot bind a null SSH session."};
    }
    if (!is_reactor_thread())
    {
        return {ErrorCode::invalid_argument, L"SSH waiter must be bound on the network reactor thread."};
    }
    const std::weak_ptr<SshSession> pWeak = pSession;
    return pSession->set_socket_waiter(make_socket_waiter(std::move(tCancellation),
                                                          [pWeak]
                                                          {
                                                              const auto tLocked = pWeak.lock();
                                                              return tLocked
                                                                         ? tLocked->native_socket()
                                                                         : std::numeric_limits<std::uintptr_t>::max();
                                                          }));
}

Status NetworkReactor::bind_session_waiter_non_interruptible(const std::shared_ptr<SshSession> &pSession)
{
    return bind_session_waiter(pSession, CancellationToken(std::make_shared<std::atomic_bool>(false)));
}

} // namespace SLink::ssh
