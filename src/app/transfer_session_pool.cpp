// 传输专用 SFTP 连接池实现：按服务器隔离、按等待租约从 1 扩到 4 条连接，定时保活、
// 淘汰损坏连接并在空闲超时后回收线程和会话。
#include "app/transfer_session_pool.hpp"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace SLink::app
{
namespace
{

using namespace std::chrono_literals;

struct TConnectionSlot final
{
    std::shared_ptr<transfer::IFileEndpoint> m_pEndpoint;
    bool m_bLeased{};
    bool m_bCloseOnRelease{};
    bool m_bKeepalivePending{};
    bool m_bKeepaliveCancelledWhileLeased{};
    std::uint64_t m_nKeepaliveGeneration{};
    ssh::ReactorTaskHandle m_tKeepaliveTask;
    std::chrono::steady_clock::time_point m_tKeepaliveDeadline{};
    std::chrono::steady_clock::time_point m_tIdleSince{};
    std::chrono::steady_clock::time_point m_tLastKeepalive{};
};

struct TServerPool final
{
    std::vector<std::shared_ptr<TConnectionSlot>> m_arSlots;
    std::size_t m_nWaiters{};
    bool m_bConnecting{};
    std::shared_ptr<std::atomic_bool> m_pConnectingCancellation;
    bool m_bClosing{};
    std::size_t m_nConnectionFailures{};
    std::chrono::steady_clock::time_point m_tRetryAfter{};
};

bool RetryableConnectionError(const ErrorCode tCode) noexcept
{
    return tCode == ErrorCode::network_error || tCode == ErrorCode::io_error || tCode == ErrorCode::protocol_error;
}

std::chrono::seconds RetryDelay(const std::size_t nFailure) noexcept
{
    static constexpr std::array arDelays{1s, 2s, 5s, 10s, 30s};
    return arDelays[(std::min)(nFailure - 1, arDelays.size() - 1)];
}

std::string StatusMessageUtf8(const Status &tStatus)
{
    if (tStatus.message().empty())
    {
        return "Unable to create a dedicated SFTP transfer connection";
    }
    const int length = WideCharToMultiByte(CP_UTF8,
                                           WC_ERR_INVALID_CHARS,
                                           tStatus.message().data(),
                                           static_cast<int>(tStatus.message().size()),
                                           nullptr,
                                           0,
                                           nullptr,
                                           nullptr);
    if (length <= 0)
    {
        return "Unable to create a dedicated SFTP transfer connection";
    }
    std::string sResult(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8,
                            WC_ERR_INVALID_CHARS,
                            tStatus.message().data(),
                            static_cast<int>(tStatus.message().size()),
                            sResult.data(),
                            length,
                            nullptr,
                            nullptr) != length)
    {
        return "Unable to create a dedicated SFTP transfer connection";
    }
    return sResult;
}

} // namespace

struct TransferSessionPool::State final : public std::enable_shared_from_this<TransferSessionPool::State>
{
    explicit State(ConnectionFactory tValue) : m_tFactory(std::move(tValue))
    {
        if (!m_tFactory)
        {
            throw std::invalid_argument("TransferSessionPool requires a connection factory");
        }
    }

    struct TLeaseOwner final
    {
        std::weak_ptr<State> state;
        std::string m_sServerId;
        std::shared_ptr<TConnectionSlot> slot;

        ~TLeaseOwner()
        {
            // aliasing shared_ptr 的控制块由 LeaseOwner 持有；最后一个端点副本析构时
            // 才把槽位归还池中。关闭端点放在锁外执行，避免 Reactor 退出等待阻塞池锁。
            const auto tLocked = state.lock();
            if (!tLocked || !slot)
            {
                return;
            }
            std::shared_ptr<transfer::IFileEndpoint> pEndpoint;
            bool bCheckHealth{};
            {
                std::scoped_lock tGuard(tLocked->mutex);
                const auto tFound = tLocked->m_arServers.find(m_sServerId);
                pEndpoint = slot->m_pEndpoint;
                bCheckHealth = !slot->m_bCloseOnRelease && !tLocked->m_bStopping &&
                               tFound != tLocked->m_arServers.end() && !tFound->second.m_bClosing;
            }
            // available() 可能封送到 Reactor 等待，绝不能在连接池全局锁内调用。
            const bool bHealthy = bCheckHealth && pEndpoint && pEndpoint->available();
            std::shared_ptr<transfer::IFileEndpoint> pClose;
            {
                std::scoped_lock tGuard(tLocked->mutex);
                const auto tFound = tLocked->m_arServers.find(m_sServerId);
                slot->m_bLeased = false;
                slot->m_tIdleSince = std::chrono::steady_clock::now();
                if (slot->m_bCloseOnRelease || !bHealthy || tLocked->m_bStopping ||
                    tFound == tLocked->m_arServers.end() || tFound->second.m_bClosing)
                {
                    pClose = std::move(slot->m_pEndpoint);
                    if (tFound != tLocked->m_arServers.end())
                    {
                        std::erase(tFound->second.m_arSlots, slot);
                        if (tFound->second.m_arSlots.empty() && !tFound->second.m_bConnecting &&
                            tFound->second.m_nWaiters == 0)
                        {
                            tLocked->m_arServers.erase(tFound);
                        }
                    }
                }
            }
            tLocked->changed.notify_all();
            pClose.reset();
        }
    };

    std::shared_ptr<transfer::IFileEndpoint> lease_locked(const std::string &sServerId,
                                                          const std::shared_ptr<TConnectionSlot> &pSlot)
    {
        // 返回指向 endpoint 的别名 shared_ptr，同时以 LeaseOwner 作为真实控制块。
        // 调用方因此只能通过正常释放 shared_ptr 归还连接，不会忘记手工 unlock。
        auto tOwner = std::make_shared<TLeaseOwner>();
        tOwner->state = weak_from_this();
        tOwner->m_sServerId = sServerId;
        tOwner->slot = pSlot;
        // 所有可能抛异常的分配均完成后才提交占用标记，失败不会永久吃掉一个槽位。
        pSlot->m_bLeased = true;
        return std::shared_ptr<transfer::IFileEndpoint>(tOwner, pSlot->m_pEndpoint.get());
    }

    void ensure_maintenance_locked()
    {
        if (m_bMaintenanceRunning)
        {
            return;
        }
        if (m_tMaintenance.joinable())
        {
            m_tMaintenance.join();
        }
        m_tMaintenance = std::thread(
            [this]
            {
                MaintenanceLoop();
            });
        m_bMaintenanceRunning = true;
    }

    static void FinishKeepalive(const std::weak_ptr<State> &pWeak,
                                const std::weak_ptr<TConnectionSlot> &pWeakSlot,
                                std::uint64_t nGeneration,
                                Status tStatus) noexcept
    {
        const auto tState = pWeak.lock();
        const auto tSlot = pWeakSlot.lock();
        if (!tState || !tSlot)
        {
            return;
        }
        {
            std::scoped_lock tLock(tState->mutex);
            if (!tSlot->m_bKeepalivePending || tSlot->m_nKeepaliveGeneration != nGeneration)
            {
                return;
            }
            tSlot->m_bKeepalivePending = false;
            tSlot->m_tKeepaliveTask = {};
            // 业务I/O占用Reactor时，保活可能仅因排队超过预算而被取消，不能据此淘汰忙连接。
            const bool bQueuedBehindActiveIo =
                tStatus.code() == ErrorCode::cancelled && tSlot->m_bKeepaliveCancelledWhileLeased;
            tSlot->m_bCloseOnRelease |= !tStatus && !bQueuedBehindActiveIo;
        }
        // 回执可能在Reactor线程，绝不在这里销毁最后一份端点/等待其线程。
        tState->changed.notify_all();
    }

    void MaintenancePass(std::unique_lock<std::mutex> &tLock, std::chrono::steady_clock::time_point tNow)
    {
        std::vector<std::shared_ptr<transfer::IFileEndpoint>> arClose;
        std::vector<std::pair<std::shared_ptr<TConnectionSlot>, std::shared_ptr<transfer::IFileEndpoint>>> arKeepalive;
        for (auto tPool = m_arServers.begin(); tPool != m_arServers.end();)
        {
            auto &tSlots = tPool->second.m_arSlots;
            std::erase_if(
                tSlots,
                [&arClose, &arKeepalive, tNow](const auto &tSlot)
                {
                    if (!tSlot->m_pEndpoint)
                    {
                        return true;
                    }
                    if (tSlot->m_bKeepalivePending && tNow >= tSlot->m_tKeepaliveDeadline)
                    {
                        tSlot->m_bKeepaliveCancelledWhileLeased |= tSlot->m_bLeased;
                        if (!tSlot->m_bLeased && !tSlot->m_bKeepaliveCancelledWhileLeased)
                        {
                            tSlot->m_bCloseOnRelease = true;
                        }
                        tSlot->m_tKeepaliveTask.cancel();
                    }
                    if (!tSlot->m_bLeased && !tSlot->m_bKeepalivePending &&
                        (tSlot->m_bCloseOnRelease || (tSlot->m_tIdleSince != std::chrono::steady_clock::time_point{} &&
                                                      tNow - tSlot->m_tIdleSince >= 120s)))
                    {
                        arClose.push_back(std::move(tSlot->m_pEndpoint));
                        return true;
                    }
                    if (!tSlot->m_bKeepalivePending && !tSlot->m_bCloseOnRelease &&
                        (tSlot->m_tLastKeepalive == std::chrono::steady_clock::time_point{} ||
                         tNow - tSlot->m_tLastKeepalive >= 60s))
                    {
                        arKeepalive.emplace_back(tSlot, tSlot->m_pEndpoint);
                        tSlot->m_bKeepalivePending = true;
                        tSlot->m_bKeepaliveCancelledWhileLeased = false;
                        ++tSlot->m_nKeepaliveGeneration;
                        tSlot->m_tKeepaliveDeadline = tNow + 15s;
                        tSlot->m_tLastKeepalive = tNow;
                    }
                    return false;
                });
            if (tSlots.empty() && !tPool->second.m_bConnecting && tPool->second.m_nWaiters == 0)
            {
                tPool = m_arServers.erase(tPool);
            }
            else
            {
                ++tPool;
            }
        }
        if (!arClose.empty() || !arKeepalive.empty())
        {
            tLock.unlock();
            arClose.clear();
            for (const auto &[slot, endpoint] : arKeepalive)
            {
                const auto tDedicated = dynamic_cast<IDedicatedFileEndpoint *>(endpoint.get());
                std::uint64_t nGeneration{};
                {
                    std::scoped_lock tGuard(mutex);
                    nGeneration = slot->m_nKeepaliveGeneration;
                }
                const auto tFinish = [tWeak = weak_from_this(),
                                      tWeakSlot = std::weak_ptr<TConnectionSlot>(slot),
                                      nGeneration](Status tStatus)
                {
                    FinishKeepalive(tWeak, tWeakSlot, nGeneration, std::move(tStatus));
                };
                if (!tDedicated)
                {
                    tFinish(Status::ok());
                    continue;
                }
                try
                {
                    auto tPending = tDedicated->BeginKeepalive(tFinish);
                    if (!tPending)
                    {
                        tFinish(tPending.status());
                        continue;
                    }
                    bool bCancel{};
                    {
                        std::scoped_lock tGuard(mutex);
                        if (slot->m_bKeepalivePending && slot->m_nKeepaliveGeneration == nGeneration)
                        {
                            slot->m_tKeepaliveTask = tPending.value();
                            bCancel = m_bStopping || slot->m_bCloseOnRelease;
                        }
                    }
                    if (bCancel)
                    {
                        tPending.value().cancel();
                    }
                }
                catch (...)
                {
                    tFinish(Status{ErrorCode::io_error, L"无法启动传输连接保活。"});
                }
            }
            tLock.lock();
        }
        // keepalive 也持有端点；它可能是最后一份引用，必须在锁外释放。
        tLock.unlock();
        arKeepalive.clear();
        arClose.clear();
        tLock.lock();
    }

    void MaintenanceLoop() noexcept
    {
        std::unique_lock tLock(mutex);
        for (;;)
        {
            changed.wait_for(tLock,
                             5s,
                             [this]
                             {
                                 return m_bStopping;
                             });
            if (m_bStopping)
            {
                break;
            }
            MaintenancePass(tLock, std::chrono::steady_clock::now());
            if (m_arServers.empty())
            {
                break;
            }
        }
        m_bMaintenanceRunning = false;
    }

    std::shared_ptr<transfer::IFileEndpoint> Acquire(const transfer::FileUri &tUri,
                                                     const std::shared_ptr<const std::atomic_bool> &pCancellation)
    {
        // 步骤 1：按 server-id 登记等待者。WaiterGuard 确保取消、异常或建连失败时也会
        // 归还 waiters 计数，避免连接池误以为仍有需求而持续扩容。
        if (!tUri.is_sftp() || tUri.authority().empty())
        {
            throw std::invalid_argument("TransferSessionPool only accepts sftp:// URIs");
        }
        const std::string sServerId(tUri.authority());
        // 先声明所有权再声明锁：异常展开时先解锁，再析构可能等待 Reactor 的新端点。
        std::shared_ptr<TConnectionSlot> pPendingConnection;
        std::unique_lock tLock(mutex);
        if (m_bStopping || (pCancellation && pCancellation->load(std::memory_order_acquire)))
        {
            throw std::runtime_error("SFTP transfer lease cancelled");
        }
        auto &tInitial = m_arServers[sServerId];
        if (tInitial.m_bClosing)
        {
            tInitial.m_bClosing = false;
        }
        struct TWaiterGuard final
        {
            State &m_tState;
            std::string m_sServerId;
            std::unique_lock<std::mutex> &m_tLock;
            bool m_bActive{true};
            ~TWaiterGuard()
            {
                if (!m_bActive)
                {
                    return;
                }
                if (!m_tLock.owns_lock())
                {
                    m_tLock.lock();
                }
                const auto tFound = m_tState.m_arServers.find(m_sServerId);
                if (tFound != m_tState.m_arServers.end() && tFound->second.m_nWaiters != 0)
                {
                    --tFound->second.m_nWaiters;
                }
            }
        } tWaiter{*this, sServerId, tLock, false};
        ++tInitial.m_nWaiters;
        tWaiter.m_bActive = true;

        for (;;)
        {
            // 步骤 2：每轮先淘汰不可用的空闲端点，再优先复用健康连接。端点析构可能
            // 等待 Reactor 退出，因此 stale 必须移动到锁外释放。
            if (m_bStopping || (pCancellation && pCancellation->load(std::memory_order_acquire)))
            {
                throw std::runtime_error("SFTP transfer lease cancelled");
            }
            auto tFound = m_arServers.find(sServerId);
            if (tFound == m_arServers.end())
            {
                tFound = m_arServers.emplace(sServerId, TServerPool{}).first;
                tFound->second.m_nWaiters = 1;
            }
            auto &tPool = tFound->second;
            tPool.m_bClosing = false;
            std::erase_if(tPool.m_arSlots,
                          [](const auto &tSlot)
                          {
                              return !tSlot->m_pEndpoint;
                          });
            bool bRejectedIdle{};
            for (const auto &tSlot : tPool.m_arSlots)
            {
                if (!tSlot->m_bLeased && !tSlot->m_bKeepalivePending && tSlot->m_pEndpoint)
                {
                    // 临时租约负责预留槽位和异常回滚，健康检查在锁外执行。
                    auto tLease = lease_locked(sServerId, tSlot);
                    const auto tCandidate = tSlot;
                    tLock.unlock();
                    const bool bHealthy = tLease->available();
                    tLock.lock();
                    if (bHealthy && !tCandidate->m_bCloseOnRelease && !m_bStopping &&
                        !(pCancellation && pCancellation->load(std::memory_order_acquire)))
                    {
                        auto tCurrent = m_arServers.find(sServerId);
                        if (tCurrent != m_arServers.end())
                        {
                            --tCurrent->second.m_nWaiters;
                        }
                        tWaiter.m_bActive = false;
                        return tLease;
                    }
                    tCandidate->m_bCloseOnRelease = tCandidate->m_bCloseOnRelease || !bHealthy || m_bStopping;
                    tLock.unlock();
                    tLease.reset();
                    tLock.lock();
                    // pool 的引用在解锁后可能失效，必须重新查找，不继续遍历。
                    bRejectedIdle = true;
                    break;
                }
            }
            if (bRejectedIdle)
            {
                continue;
            }
            // 上面的预留/淘汰可能修改了 slots，统一重新取得池引用。
            tFound = m_arServers.find(sServerId);
            if (tFound == m_arServers.end())
            {
                continue;
            }
            auto &tAvailablePool = tFound->second;

            // 步骤 3：没有空闲连接时按“现有连接 + 等待者”计算目标规模，且每台服务器
            // 同时只允许一个建连操作，最大不超过 4，避免并发认证风暴。
            const std::size_t nDesired =
                std::min(kMaximumConnectionsPerServer, tAvailablePool.m_arSlots.size() + tAvailablePool.m_nWaiters);
            const auto tNow = std::chrono::steady_clock::now();
            if (!tAvailablePool.m_bConnecting && tAvailablePool.m_arSlots.size() < nDesired &&
                tNow >= tAvailablePool.m_tRetryAfter)
            {
                struct TConnectAttempt
                {
                    State &m_tState;
                    const std::string &m_sId;
                    std::unique_lock<std::mutex> &m_tLock;
                    bool m_bActive{true};
                    ~TConnectAttempt()
                    {
                        if (!m_bActive)
                        {
                            return;
                        }
                        if (!m_tLock.owns_lock())
                        {
                            m_tLock.lock();
                        }
                        const auto tFound = m_tState.m_arServers.find(m_sId);
                        if (tFound != m_tState.m_arServers.end())
                        {
                            tFound->second.m_bConnecting = false;
                            tFound->second.m_pConnectingCancellation.reset();
                        }
                        m_tState.changed.notify_all();
                    }
                } tAttempt{*this, sServerId, tLock};
                auto tAttemptCancellation = std::make_shared<std::atomic_bool>(false);
                tAvailablePool.m_pConnectingCancellation = tAttemptCancellation;
                tAvailablePool.m_bConnecting = true;
                const auto tCancelled = [pCancellation, tAttemptCancellation]
                {
                    return tAttemptCancellation->load(std::memory_order_acquire) ||
                           (pCancellation && pCancellation->load(std::memory_order_acquire));
                };
                tLock.unlock();
                Result<std::shared_ptr<transfer::IFileEndpoint>> pOpened =
                    Status{ErrorCode::io_error, L"无法创建传输专用 SFTP 连接。"};
                try
                {
                    pOpened = m_tFactory(sServerId, tCancelled);
                }
                catch (...)
                {
                }
                if (pOpened)
                {
                    try
                    {
                        pPendingConnection = std::make_shared<TConnectionSlot>();
                        pPendingConnection->m_pEndpoint = std::move(pOpened).value();
                        pPendingConnection->m_tLastKeepalive = std::chrono::steady_clock::now();
                    }
                    catch (...)
                    {
                        tLock.lock();
                        const auto tCurrent = m_arServers.find(sServerId);
                        if (tCurrent != m_arServers.end())
                        {
                            tCurrent->second.m_bConnecting = false;
                            tCurrent->second.m_pConnectingCancellation.reset();
                        }
                        tAttempt.m_bActive = false;
                        changed.notify_all();
                        // opened 仍可能持有端点，必须先解锁再让它退出作用域。
                        tLock.unlock();
                        throw;
                    }
                }
                tLock.lock();
                auto tCurrent = m_arServers.find(sServerId);
                if (tCurrent == m_arServers.end())
                {
                    tCurrent = m_arServers.emplace(sServerId, TServerPool{}).first;
                    tCurrent->second.m_nWaiters = 1;
                }
                tCurrent->second.m_bConnecting = false;
                tCurrent->second.m_pConnectingCancellation.reset();
                tAttempt.m_bActive = false;
                if (tCancelled() || m_bStopping || tCurrent->second.m_bClosing)
                {
                    // 工厂即使刚成功也不能把取消后的连接发布为租约；在池锁外关闭它。
                    if (tCurrent->second.m_nWaiters != 0)
                    {
                        --tCurrent->second.m_nWaiters;
                    }
                    tWaiter.m_bActive = false;
                    changed.notify_all();
                    tLock.unlock();
                    pPendingConnection.reset();
                    throw std::runtime_error("SFTP transfer lease cancelled");
                }
                if (!pOpened)
                {
                    // 网络/协议错误按 1、2、5、10、30 秒退避；认证和主机密钥错误直接
                    // 返回，不进行无意义重试或重复提示用户。
                    const ErrorCode tCode = pOpened.status().code();
                    const std::string sFailureMessage = StatusMessageUtf8(pOpened.status());
                    if (RetryableConnectionError(tCode) && tCurrent->second.m_nConnectionFailures < 5)
                    {
                        ++tCurrent->second.m_nConnectionFailures;
                        tCurrent->second.m_tRetryAfter =
                            std::chrono::steady_clock::now() + RetryDelay(tCurrent->second.m_nConnectionFailures);
                        changed.notify_all();
                        continue;
                    }
                    if (tCurrent->second.m_nWaiters != 0)
                    {
                        --tCurrent->second.m_nWaiters;
                    }
                    tWaiter.m_bActive = false;
                    changed.notify_all();
                    throw std::runtime_error(sFailureMessage);
                }
                tCurrent->second.m_nConnectionFailures = 0;
                tCurrent->second.m_tRetryAfter = {};
                // 步骤 4：新连接先进入池，再启动维护线程并立即以 RAII 租约返回。
                // 维护线程负责 60 秒保活和 120 秒空闲回收。
                ensure_maintenance_locked();
                // 先构造租约，再提交到池。若 push_back 失败，锁外释放租约以免重入池锁。
                auto tLease = lease_locked(sServerId, pPendingConnection);
                try
                {
                    tCurrent->second.m_arSlots.push_back(pPendingConnection);
                }
                catch (...)
                {
                    pPendingConnection->m_bCloseOnRelease = true;
                    tLock.unlock();
                    tLease.reset();
                    tLock.lock();
                    throw;
                }
                --tCurrent->second.m_nWaiters;
                tWaiter.m_bActive = false;
                changed.notify_all();
                return tLease;
            }
            changed.wait_for(tLock, 100ms);
        }
    }

    ConnectionFactory m_tFactory;
    std::mutex m_tShutdownMutex;
    mutable std::mutex mutex;
    std::condition_variable changed;
    bool m_bStopping{};
    bool m_bMaintenanceRunning{};
    std::thread m_tMaintenance;
    std::unordered_map<std::string, TServerPool> m_arServers;
};

TransferSessionPool::TransferSessionPool(ConnectionFactory tFactory)
    : state_(std::make_shared<State>(std::move(tFactory)))
{
}

TransferSessionPool::~TransferSessionPool()
{
    Shutdown();
}

std::shared_ptr<transfer::IFileEndpoint>
TransferSessionPool::Acquire(const transfer::FileUri &tUri, std::shared_ptr<const std::atomic_bool> pCancellation)
{
    if (!state_)
    {
        throw std::runtime_error("SFTP transfer pool is unavailable");
    }
    const auto tState = state_;
    return tState->Acquire(tUri, pCancellation);
}

void TransferSessionPool::CloseServer(const std::string_view sServerId) noexcept
{
    if (!state_)
    {
        return;
    }
    std::vector<std::shared_ptr<transfer::IFileEndpoint>> arClose;
    {
        std::scoped_lock tLock(state_->mutex);
        const auto tFound = state_->m_arServers.find(std::string(sServerId));
        if (tFound == state_->m_arServers.end())
        {
            return;
        }
        tFound->second.m_bClosing = true;
        if (tFound->second.m_pConnectingCancellation)
        {
            tFound->second.m_pConnectingCancellation->store(true, std::memory_order_release);
        }
        for (const auto &tSlot : tFound->second.m_arSlots)
        {
            if (tSlot->m_bLeased || tSlot->m_bKeepalivePending)
            {
                tSlot->m_bCloseOnRelease = true;
                tSlot->m_tKeepaliveTask.cancel();
            }
            else if (tSlot->m_pEndpoint)
            {
                arClose.push_back(std::move(tSlot->m_pEndpoint));
            }
        }
        std::erase_if(tFound->second.m_arSlots,
                      [](const auto &tSlot)
                      {
                          return !tSlot->m_pEndpoint;
                      });
        if (tFound->second.m_arSlots.empty() && !tFound->second.m_bConnecting && tFound->second.m_nWaiters == 0)
        {
            state_->m_arServers.erase(tFound);
        }
    }
    state_->changed.notify_all();
    arClose.clear();
}

void TransferSessionPool::Shutdown() noexcept
{
    const auto tState = state_;
    if (!tState)
    {
        return;
    }
    // 多次/并发 Shutdown 只能由一个调用方 join 维护线程；不占用连接池数据锁。
    std::scoped_lock tShutdownLock(tState->m_tShutdownMutex);
    std::vector<std::shared_ptr<transfer::IFileEndpoint>> arClose;
    {
        std::scoped_lock tLock(tState->mutex);
        tState->m_bStopping = true;
        for (auto &[id, pool] : tState->m_arServers)
        {
            (void)id;
            pool.m_bClosing = true;
            if (pool.m_pConnectingCancellation)
            {
                pool.m_pConnectingCancellation->store(true, std::memory_order_release);
            }
            for (const auto &tSlot : pool.m_arSlots)
            {
                if (tSlot->m_bLeased || tSlot->m_bKeepalivePending)
                {
                    tSlot->m_bCloseOnRelease = true;
                    tSlot->m_tKeepaliveTask.cancel();
                }
                else if (tSlot->m_pEndpoint)
                {
                    arClose.push_back(std::move(tSlot->m_pEndpoint));
                }
            }
        }
    }
    tState->changed.notify_all();
    arClose.clear();
    if (tState->m_tMaintenance.joinable() && tState->m_tMaintenance.get_id() != std::this_thread::get_id())
    {
        tState->m_tMaintenance.join();
    }
    // 保活回执只持weak引用。停止维护后也在调用方移走闲置端点，不能让最后一个
    // 回执在Reactor线程释放State、进而同步析构自己的DedicatedOwner。
    {
        std::scoped_lock tLock(tState->mutex);
        for (auto tPool = tState->m_arServers.begin(); tPool != tState->m_arServers.end();)
        {
            for (const auto &tSlot : tPool->second.m_arSlots)
            {
                if (!tSlot->m_bLeased && tSlot->m_pEndpoint)
                {
                    arClose.push_back(std::move(tSlot->m_pEndpoint));
                }
            }
            std::erase_if(tPool->second.m_arSlots,
                          [](const auto &tSlot)
                          {
                              return !tSlot->m_pEndpoint;
                          });
            if (tPool->second.m_arSlots.empty() && !tPool->second.m_bConnecting && tPool->second.m_nWaiters == 0)
            {
                tPool = tState->m_arServers.erase(tPool);
            }
            else
            {
                ++tPool;
            }
        }
    }
    arClose.clear();
}

std::size_t TransferSessionPool::connection_count(const std::string_view sServerId) const noexcept
{
    if (!state_)
    {
        return 0;
    }
    std::scoped_lock tLock(state_->mutex);
    const auto tFound = state_->m_arServers.find(std::string(sServerId));
    return tFound == state_->m_arServers.end() ? 0 : tFound->second.m_arSlots.size();
}

std::size_t TransferSessionPool::leased_count(const std::string_view sServerId) const noexcept
{
    if (!state_)
    {
        return 0;
    }
    std::scoped_lock tLock(state_->mutex);
    const auto tFound = state_->m_arServers.find(std::string(sServerId));
    if (tFound == state_->m_arServers.end())
    {
        return 0;
    }
    return static_cast<std::size_t>(std::ranges::count_if(tFound->second.m_arSlots,
                                                          [](const auto &tSlot)
                                                          {
                                                              return tSlot->m_bLeased;
                                                          }));
}

#ifdef SLINK_TRANSFER_POOL_TESTS
void TransferSessionPoolTestAccess::Maintain(TransferSessionPool &tPool, std::chrono::seconds tAdvance)
{
    std::unique_lock tLock(tPool.state_->mutex);
    if (!tPool.state_->m_bStopping)
    {
        tPool.state_->MaintenancePass(tLock, std::chrono::steady_clock::now() + tAdvance);
    }
}
#endif

} // namespace SLink::app
