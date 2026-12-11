#include "core/logging.hpp"
// 补全校验调度：只管理请求代次、身份隔离、连接限额与工作线程，不直接操作 SSH/SFTP。
#include "app/completion_validation_service.hpp"

#include <sodium.h>

#include <Windows.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace SLink::app
{
namespace
{

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

Status Cancelled()
{
    return {ErrorCode::cancelled, L"补全校验已取消。"};
}

Status Unavailable()
{
    return {ErrorCode::io_error, L"补全文件校验暂不可用。"};
}

bool IsCancelled(const CompletionValidationCancellation &tCancellation) noexcept
{
    return tCancellation && tCancellation->load(std::memory_order_acquire);
}

std::string IdentityKey(const CompletionValidationIdentity &tIdentity)
{
    std::string sKey;
    const auto tAppend = [&](std::string_view sValue)
    {
        sKey += std::to_string(sValue.size());
        sKey += ':';
        sKey += sValue;
    };
    tAppend(tIdentity.profile.id);
    tAppend(tIdentity.context.username);
    tAppend(tIdentity.context.target_identity);
    tAppend(tIdentity.profile.host);
    tAppend(std::to_string(tIdentity.profile.port));
    tAppend(tIdentity.profile.credential_ref.value_or(std::string{}));
    tAppend(tIdentity.profile.initial_directory);
    tAppend(std::to_string(static_cast<unsigned>(tIdentity.profile.authentication)));
    tAppend(std::to_string(tIdentity.configuration_generation));
    return sKey;
}

} // namespace

struct CompletionValidationService::Impl
{
    // 请求/身份槽/线程登记各有自己的生命周期；不在总锁内销毁连接或用户完成回调。
    struct TRequestState
    {
        std::uint64_t m_nPane{};
        std::uint64_t m_tId{};
        CompletionValidationIdentity m_tIdentity;
        std::string m_sKey;
        std::vector<CompletionValidationTarget> m_arTargets;
        Completion m_tCompletion;
        std::shared_ptr<std::atomic_bool> m_pStale{std::make_shared<std::atomic_bool>(false)};
        std::shared_ptr<std::atomic_bool> m_pCancellation{std::make_shared<std::atomic_bool>(false)};
    };
    struct TSlot
    {
        struct TCachedResult
        {
            std::array<unsigned char, 32> m_arDigest{};
            bool m_bValid{};
            Clock::time_point m_tChecked;
        };
        std::string m_sKey;
        std::string m_sServerId;
        bool m_bBusy{};
        bool m_bInvalidated{};
        std::shared_ptr<std::atomic_bool> m_pActiveCancellation;
        Clock::time_point m_tLastUsed{Clock::now()};
        std::unique_ptr<ICompletionMetadataConnection> m_pConnection;
        // 每连接最多64项，仅存临时加盐摘要，不保存路径明文。代次防止失效后的迟到回填。
        std::vector<TCachedResult> m_arResults;
        std::uint64_t m_nResultsGeneration{};
    };
    struct Client
    {
        std::string m_sKey;
        std::string m_sServerId;
    };
    // latest只持有纯原子标记，不在总锁内临时延长RequestState/Completion的生命周期。
    struct Latest
    {
        std::uint64_t id{};
        std::shared_ptr<std::atomic_bool> m_pStale;
        std::shared_ptr<std::atomic_bool> m_pCancellation;
    };
    struct TState
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool m_bStopping{};
        std::uint64_t m_nSerial{};
        std::size_t m_nRetiring{};
        std::size_t m_nRunningWorkers{};
        std::shared_ptr<ssh::IUiDispatcher> m_pDispatcher;
        Factory m_tFactory;
        Options m_tOptions;
        std::deque<std::shared_ptr<TRequestState>> m_arPending;
        std::unordered_map<std::uint64_t, Latest> m_arLatest;
        std::unordered_map<std::uint64_t, Client> m_arClients;
        std::unordered_map<std::string, std::shared_ptr<TSlot>> m_arSlots;
        std::unordered_map<std::string, Clock::time_point> m_arCooldown;
        std::unordered_set<std::string> m_arRetiringKeys;
        std::array<unsigned char, 32> m_arCacheSalt{};
    };

    struct TWorkerSignal
    {
        std::atomic_bool m_bExiting{};
        std::atomic_bool m_tFinished{};
    };
    struct TWorkerRecord
    {
        std::thread m_tThread;
        std::shared_ptr<TWorkerSignal> m_pSignal;
    };
    struct TJoiningThreads
    {
        std::array<std::thread, 4> m_arThreads;
        std::size_t m_nCount{};
        ~TJoiningThreads()
        {
            Join();
        }
        void Join()
        {
            for (std::size_t nIndex = 0; nIndex < m_nCount; ++nIndex)
            {
                if (m_arThreads[nIndex].joinable())
                {
                    m_arThreads[nIndex].join();
                }
            }
            m_nCount = 0;
        }
    };

    static inline thread_local TState *pCurrentWorkerState{};
    static inline thread_local TState *pCurrentShutdownState{};

    std::shared_ptr<TState> state;
    std::mutex m_tWorkersMutex;
    std::mutex m_tShutdownMutex;
    std::vector<TWorkerRecord> m_arWorkers;

    // 仅由后台线程调用。Slot还可能被刚完成的工作线程短暂持有，不能以shared_ptr
    // 从map消失代替连接物理关闭，否则回收计数先下降会瞬时突破四条上限。
    static void DestroyRetiredSlots(std::vector<std::shared_ptr<TSlot>> &arRetired)
    {
        for (auto &tSlot : arRetired)
        {
            tSlot->m_pConnection.reset();
        }
    }

    static void RetireClientIdentity(TState &tState, std::uint64_t nPane, std::string_view sKey) noexcept
    {
        const bool bShared = std::ranges::any_of(tState.m_arClients,
                                                 [&](const auto &tEntry)
                                                 {
                                                     return tEntry.first != nPane && tEntry.second.m_sKey == sKey;
                                                 });
        if (!bShared)
        {
            for (auto &[slot_key, slot] : tState.m_arSlots)
            {
                if (slot_key == sKey)
                {
                    slot->m_bInvalidated = true;
                    if (slot->m_pActiveCancellation)
                    {
                        slot->m_pActiveCancellation->store(true, std::memory_order_release);
                    }
                }
            }
        }
    }

    static void ReleaseClient(TState &tState, std::uint64_t nPane) noexcept
    {
        const auto tFound = tState.m_arClients.find(nPane);
        if (tFound == tState.m_arClients.end())
        {
            return;
        }
        RetireClientIdentity(tState, nPane, tFound->second.m_sKey);
        tState.m_arClients.erase(tFound);
    }

    Impl(std::shared_ptr<ssh::IUiDispatcher> pDispatcher, Factory tFactory, Options tOptions)
        : state(std::make_shared<TState>())
    {
        if (!pDispatcher || !tFactory || tOptions.maximum_connections == 0 || tOptions.maximum_connections > 4 ||
            tOptions.idle_timeout <= 0ms || tOptions.failure_cooldown < 0ms || tOptions.query_timeout <= 0ms ||
            tOptions.worker_idle_timeout <= 0ms)
        {
            throw std::invalid_argument("Invalid completion validation service options");
        }
        state->m_pDispatcher = std::move(pDispatcher);
        state->m_tFactory = std::move(tFactory);
        state->m_tOptions = tOptions;
        randombytes_buf(state->m_arCacheSalt.data(), state->m_arCacheSalt.size());
        // 创建std::thread之后不得再因registry扩容失败而析构joinable临时对象。
        m_arWorkers.reserve(tOptions.maximum_connections);
    }

    static void Deliver(const std::shared_ptr<TState> &pState,
                        const std::shared_ptr<TRequestState> &pRequest,
                        CompletionValidationResult tResult) noexcept
    {
        if (pRequest->m_pStale->load(std::memory_order_acquire) || IsCancelled(pRequest->m_pCancellation))
        {
            return;
        }
        // 工作完成到 UI 消费之间仍可能换目录、关闭标签或发起新查询，投递后必须再次验代。
        const std::weak_ptr tWeak = pState;
        try
        {
            pState->m_pDispatcher->post(
                [tWeak, pRequest, tResult = std::move(tResult)]() mutable
                {
                    const auto tActive = tWeak.lock();
                    if (!tActive)
                    {
                        return;
                    }
                    {
                        std::scoped_lock tLock(tActive->mutex);
                        const auto tFound = tActive->m_arLatest.find(pRequest->m_nPane);
                        if (tActive->m_bStopping || pRequest->m_pStale->load(std::memory_order_acquire) ||
                            IsCancelled(pRequest->m_pCancellation) || tFound == tActive->m_arLatest.end() ||
                            tFound->second.id != pRequest->m_tId)
                        {
                            return;
                        }
                        tActive->m_arLatest.erase(tFound);
                    }
                    try
                    {
                        pRequest->m_tCompletion(std::move(tResult));
                    }
                    catch (...)
                    {
                    }
                });
        }
        catch (...)
        {
            // 投递失败不永久持有 callback；调用方的弱查询租约可在下次输入重新开始。
        }
    }

    // 领取与回收在锁内登记，认证/元数据查询及真实连接销毁全部放在锁外。
    static void WorkerLoop(const std::shared_ptr<TState> &pState, const std::shared_ptr<TWorkerSignal> &pSignal)
    {
        auto tLastWork = Clock::now();
        while (true)
        {
            std::shared_ptr<TRequestState> pRequest;
            // 候选的最后一个强引用必须比队列锁活得更久；入容器分配失败时，
            // Completion捕获析构仍可重入服务而不会在state->mutex内自锁。
            std::shared_ptr<TRequestState> pCandidate;
            std::shared_ptr<TSlot> pSlot;
            std::vector<std::shared_ptr<TSlot>> arRetired;
            std::vector<std::shared_ptr<TRequestState>> arDiscardedRequests;
            bool bCooling{};
            {
                std::unique_lock tLock(pState->mutex);
                while (!pState->m_bStopping && !pRequest)
                {
                    const auto tNow = Clock::now();
                    for (auto tIt = pState->m_arSlots.begin(); tIt != pState->m_arSlots.end();)
                    {
                        if (!tIt->second->m_bBusy &&
                            (tIt->second->m_bInvalidated ||
                             tNow - tIt->second->m_tLastUsed >= pState->m_tOptions.idle_timeout))
                        {
                            pState->m_arRetiringKeys.insert(tIt->first);
                            arRetired.push_back(tIt->second);
                            ++pState->m_nRetiring;
                            tIt = pState->m_arSlots.erase(tIt);
                        }
                        else
                        {
                            ++tIt;
                        }
                    }
                    for (auto tIt = pState->m_arCooldown.begin(); tIt != pState->m_arCooldown.end();)
                    {
                        if (tIt->second <= tNow)
                        {
                            tIt = pState->m_arCooldown.erase(tIt);
                        }
                        else
                        {
                            ++tIt;
                        }
                    }
                    const auto tCount = pState->m_arPending.size();
                    for (std::size_t nIndex = 0; nIndex < tCount; ++nIndex)
                    {
                        pCandidate = std::move(pState->m_arPending.front());
                        pState->m_arPending.pop_front();
                        if (pCandidate->m_pStale->load(std::memory_order_acquire) ||
                            IsCancelled(pCandidate->m_pCancellation))
                        {
                            arDiscardedRequests.push_back(pCandidate);
                            pCandidate.reset();
                            continue;
                        }
                        if (pState->m_arRetiringKeys.contains(pCandidate->m_sKey))
                        {
                            pState->m_arPending.push_back(pCandidate);
                            pCandidate.reset();
                            continue;
                        }
                        const auto tCooldown = pState->m_arCooldown.find(pCandidate->m_sKey);
                        if (tCooldown != pState->m_arCooldown.end())
                        {
                            pRequest = std::move(pCandidate);
                            bCooling = true;
                            break;
                        }
                        const auto tFound = pState->m_arSlots.find(pCandidate->m_sKey);
                        if (tFound != pState->m_arSlots.end())
                        {
                            if (!tFound->second->m_bBusy)
                            {
                                pRequest = std::move(pCandidate);
                                pSlot = tFound->second;
                                pSlot->m_bBusy = true;
                                pSlot->m_pActiveCancellation = pRequest->m_pCancellation;
                                break;
                            }
                        }
                        else
                        {
                            if (pState->m_arSlots.size() + pState->m_nRetiring >=
                                pState->m_tOptions.maximum_connections)
                            {
                                auto tOldest = pState->m_arSlots.end();
                                for (auto tIt = pState->m_arSlots.begin(); tIt != pState->m_arSlots.end(); ++tIt)
                                {
                                    if (!tIt->second->m_bBusy &&
                                        (tOldest == pState->m_arSlots.end() ||
                                         tIt->second->m_tLastUsed < tOldest->second->m_tLastUsed))
                                    {
                                        tOldest = tIt;
                                    }
                                }
                                if (tOldest != pState->m_arSlots.end())
                                {
                                    pState->m_arRetiringKeys.insert(tOldest->first);
                                    arRetired.push_back(tOldest->second);
                                    ++pState->m_nRetiring;
                                    pState->m_arSlots.erase(tOldest);
                                }
                            }
                            if (pState->m_arSlots.size() + pState->m_nRetiring < pState->m_tOptions.maximum_connections)
                            {
                                pRequest = std::move(pCandidate);
                                pSlot = std::make_shared<TSlot>();
                                pSlot->m_sKey = pRequest->m_sKey;
                                pSlot->m_sServerId = pRequest->m_tIdentity.profile.id;
                                pSlot->m_bBusy = true;
                                pSlot->m_pActiveCancellation = pRequest->m_pCancellation;
                                pState->m_arSlots.emplace(pSlot->m_sKey, pSlot);
                                break;
                            }
                        }
                        pState->m_arPending.push_back(pCandidate);
                        pCandidate.reset();
                    }
                    if (!pRequest)
                    {
                        // 只有真正需要析构时才解锁，且重新加锁后必须重扫。空列表也
                        // 先解锁再直接wait会丢掉窗口内的Request/Cancel通知。
                        if (!arRetired.empty() || !arDiscardedRequests.empty())
                        {
                            const auto tRetirementCount = arRetired.size();
                            tLock.unlock();
                            DestroyRetiredSlots(arRetired);
                            arDiscardedRequests.clear(); // Completion捕获析构允许重入服务。
                            tLock.lock();
                            for (const auto &tClosed : arRetired)
                            {
                                pState->m_arRetiringKeys.erase(tClosed->m_sKey);
                            }
                            arRetired.clear();
                            pState->m_nRetiring -= tRetirementCount;
                            pState->changed.notify_all();
                            continue;
                        }
                        if (!pState->m_bStopping)
                        {
                            const auto tWorkerDeadline = tLastWork + pState->m_tOptions.worker_idle_timeout;
                            const bool bCanExit = pState->m_nRunningWorkers > 1 ||
                                                  (pState->m_arSlots.empty() && pState->m_nRetiring == 0);
                            // 最后标签已关闭时没有复用价值：先完成真实连接回收，再立即
                            // 退出，不为无人消费的服务保留最多60秒的线程栈/TLS。
                            const bool bUnused = pState->m_arClients.empty() && pState->m_arLatest.empty() &&
                                                 pState->m_arPending.empty() && pState->m_arSlots.empty() &&
                                                 pState->m_nRetiring == 0;
                            if (bCanExit && (bUnused || Clock::now() >= tWorkerDeadline))
                            {
                                // 在队列锁内发布退出意图，Request不能把即将退出的线程
                                // 当成仍会消费新请求的worker而漏掉重启。
                                pSignal->m_bExiting.store(true, std::memory_order_release);
                                --pState->m_nRunningWorkers;
                                pState->changed.notify_all();
                                return;
                            }
                            auto tIdleDeadline = Clock::time_point::max();
                            for (const auto &[key, waiting] : pState->m_arSlots)
                            {
                                (void)key;
                                if (!waiting->m_bBusy)
                                {
                                    tIdleDeadline = (std::min)(tIdleDeadline,
                                                               waiting->m_tLastUsed + pState->m_tOptions.idle_timeout);
                                }
                            }
                            if (bCanExit)
                            {
                                tIdleDeadline = (std::min)(tIdleDeadline, tWorkerDeadline);
                            }
                            if (tIdleDeadline == Clock::time_point::max())
                            {
                                pState->changed.wait(tLock);
                            }
                            else
                            {
                                pState->changed.wait_until(tLock, tIdleDeadline);
                            }
                        }
                    }
                }
                if (pState->m_bStopping)
                {
                    return;
                }
            }
            arDiscardedRequests.clear(); // 不在state->mutex内析构用户Completion。
            if (!arRetired.empty())
            {
                const auto tRetirementCount = arRetired.size();
                DestroyRetiredSlots(arRetired);
                std::scoped_lock tLock(pState->mutex);
                for (const auto &tClosed : arRetired)
                {
                    pState->m_arRetiringKeys.erase(tClosed->m_sKey);
                }
                arRetired.clear();
                pState->m_nRetiring -= tRetirementCount;
                pState->changed.notify_all();
            }
            CompletionValidationResult tResult;
            std::vector<std::shared_ptr<TRequestState>> arCoalesced;
            tResult.request_id = pRequest->m_tId;
            tResult.status = Unavailable();
            if (!bCooling)
            {
                try
                {
                    if (!pSlot->m_pConnection)
                    {
                        auto tOpened = pState->m_tFactory(pRequest->m_tIdentity, pRequest->m_pCancellation);
                        if (tOpened)
                        {
                            pSlot->m_pConnection = std::move(tOpened).value();
                        }
                        else
                        {
                            tResult.status = tOpened.status();
                        }
                    }
                    if (pSlot->m_pConnection && !IsCancelled(pRequest->m_pCancellation))
                    {
                        tResult.verified_home = pSlot->m_pConnection->verified_home();
                        // 连续输入及其他标签的同路径请求只复用很短的已完成元数据结果。
                        // 时间戳保持原值，命中缓存不能把原来的两秒接受期限向后续期。
                        std::vector<CompletionValidationTarget> arMissing;
                        std::vector<std::size_t> arIndices;
                        std::vector<std::array<unsigned char, 32>> arDigests;
                        std::vector<bool> arValues(pRequest->m_arTargets.size());
                        auto tOldest = Clock::time_point::max();
                        std::uint64_t nCacheGeneration{};
                        for (const auto &tTarget : pRequest->m_arTargets)
                        {
                            std::array<unsigned char, 32> arDigest{};
                            crypto_generichash_state tHash;
                            crypto_generichash_init(
                                &tHash, pState->m_arCacheSalt.data(), pState->m_arCacheSalt.size(), arDigest.size());
                            crypto_generichash_update(&tHash,
                                                      reinterpret_cast<const unsigned char *>(tTarget.path.data()),
                                                      tTarget.path.size());
                            const unsigned char nSemantics[]{static_cast<unsigned char>(tTarget.expected_kind),
                                                             static_cast<unsigned char>(tTarget.allow_directory),
                                                             static_cast<unsigned char>(tTarget.requirement)};
                            crypto_generichash_update(&tHash, nSemantics, sizeof(nSemantics));
                            crypto_generichash_final(&tHash, arDigest.data(), arDigest.size());
                            arDigests.push_back(arDigest);
                        }
                        {
                            std::scoped_lock tLock(pState->mutex);
                            nCacheGeneration = pSlot->m_nResultsGeneration;
                            const auto tNow = Clock::now();
                            std::erase_if(pSlot->m_arResults,
                                          [tNow](const auto &tItem)
                                          {
                                              return tNow - tItem.m_tChecked >= (tItem.m_bValid ? 500ms : 250ms);
                                          });
                            for (std::size_t nI = 0; nI < pRequest->m_arTargets.size(); ++nI)
                            {
                                const auto tFound = std::ranges::find(
                                    pSlot->m_arResults, arDigests[nI], &TSlot::TCachedResult::m_arDigest);
                                if (tFound != pSlot->m_arResults.end())
                                {
                                    arValues[nI] = tFound->m_bValid;
                                    tOldest = (std::min)(tOldest, tFound->m_tChecked);
                                }
                                else
                                {
                                    arMissing.push_back(pRequest->m_arTargets[nI]);
                                    arIndices.push_back(nI);
                                }
                            }
                        }
                        auto tChecked =
                            arMissing.empty() && !pRequest->m_arTargets.empty()
                                ? Result<std::vector<bool>>(std::vector<bool>{})
                                : pSlot->m_pConnection->Validate(arMissing,
                                                                 Clock::now() + pState->m_tOptions.query_timeout,
                                                                 pRequest->m_pCancellation);
                        if (tChecked && tChecked.value().size() == arIndices.size())
                        {
                            const auto tCheckedAt = Clock::now();
                            if (!arIndices.empty() || pRequest->m_arTargets.empty())
                            {
                                tOldest = (std::min)(tOldest, tCheckedAt);
                            }
                            std::scoped_lock tLock(pState->mutex);
                            for (std::size_t nN = 0; nN < arIndices.size(); ++nN)
                            {
                                const auto tI = arIndices[nN];
                                arValues[tI] = tChecked.value()[nN];
                                if (nCacheGeneration == pSlot->m_nResultsGeneration && !pSlot->m_bInvalidated &&
                                    !pRequest->m_pStale->load() && !IsCancelled(pRequest->m_pCancellation))
                                {
                                    if (pSlot->m_arResults.size() == 64)
                                    {
                                        pSlot->m_arResults.erase(pSlot->m_arResults.begin());
                                    }
                                    try
                                    {
                                        pSlot->m_arResults.push_back({arDigests[tI], arValues[tI], tCheckedAt});
                                    }
                                    catch (...)
                                    {
                                    } // 可选复用失败不能撤销已经成功的本次元数据结果。
                                }
                            }
                            tChecked = std::move(arValues);
                        }
                        if (tChecked && tChecked.value().size() == pRequest->m_arTargets.size())
                        {
                            tResult.valid = std::move(tChecked).value();
                            tResult.validated_at = tOldest;
                            tResult.status = Status::ok();
                        }
                        else if (!tChecked)
                        {
                            tResult.status = tChecked.status();
                        }
                    }
                    else if (IsCancelled(pRequest->m_pCancellation))
                    {
                        tResult.status = Cancelled();
                    }
                }
                catch (...)
                {
                    tResult.status = Unavailable();
                }
                // 被取消的认证可能返回网络错误或认证错误，取消语义始终优先，
                // 不得给新连接重新写回已经清除的30秒失败冷却。
                if (IsCancelled(pRequest->m_pCancellation))
                {
                    tResult.status = Cancelled();
                }
                std::unique_ptr<ICompletionMetadataConnection> pDiscarded;
                bool bRetiring{};
                {
                    std::scoped_lock tLock(pState->mutex);
                    pSlot->m_tLastUsed = Clock::now();
                    pSlot->m_bBusy = false;
                    pSlot->m_pActiveCancellation.reset();
                    const auto tFound = pState->m_arSlots.find(pSlot->m_sKey);
                    if (!tResult.status || pSlot->m_bInvalidated || tFound == pState->m_arSlots.end() ||
                        tFound->second != pSlot)
                    {
                        pDiscarded = std::move(pSlot->m_pConnection);
                        if (pDiscarded)
                        {
                            pState->m_arRetiringKeys.insert(pSlot->m_sKey);
                            ++pState->m_nRetiring;
                            bRetiring = true;
                        }
                        if (tFound != pState->m_arSlots.end() && tFound->second == pSlot)
                        {
                            pState->m_arSlots.erase(tFound);
                        }
                        if (!pState->m_bStopping && !pSlot->m_bInvalidated && !IsCancelled(pRequest->m_pCancellation) &&
                            !tResult.status && tResult.status.code() != ErrorCode::cancelled)
                        {
                            if (pState->m_arCooldown.size() >= 256)
                            {
                                pState->m_arCooldown.erase(pState->m_arCooldown.begin());
                            }
                            pState->m_arCooldown[pSlot->m_sKey] = Clock::now() + pState->m_tOptions.failure_cooldown;
                        }
                    }
                    else if (!pRequest->m_pStale->load(std::memory_order_acquire))
                    {
                        // 只合并本轮尚在执行时进入队列的同路径请求，不跨已完成查询缓存结果。
                        for (auto tIt = pState->m_arPending.begin(); tIt != pState->m_arPending.end();)
                        {
                            if ((*tIt)->m_sKey == pRequest->m_sKey && (*tIt)->m_arTargets == pRequest->m_arTargets &&
                                !(*tIt)->m_pStale->load(std::memory_order_acquire) &&
                                !IsCancelled((*tIt)->m_pCancellation))
                            {
                                arCoalesced.push_back(*tIt);
                                tIt = pState->m_arPending.erase(tIt);
                            }
                            else
                            {
                                ++tIt;
                            }
                        }
                    }
                }
                pDiscarded.reset();
                if (bRetiring)
                {
                    std::scoped_lock tLock(pState->mutex);
                    pState->m_arRetiringKeys.erase(pSlot->m_sKey);
                    --pState->m_nRetiring;
                }
                pState->changed.notify_all();
            }
            for (const auto &tOther : arCoalesced)
            {
                auto tDuplicate = tResult;
                tDuplicate.request_id = tOther->m_tId;
                Deliver(pState, tOther, std::move(tDuplicate));
            }
            Deliver(pState, pRequest, std::move(tResult));
            tLastWork = Clock::now();
        }
    }

    static void Worker(const std::shared_ptr<TState> &pState, const std::shared_ptr<TWorkerSignal> &pSignal) noexcept
    {
        const auto tPreviousWorker = pCurrentWorkerState;
        pCurrentWorkerState = pState.get();
        try
        {
            WorkerLoop(pState, pSignal);
        }
        catch (...)
        {
            // 队列/连接分配失败不能穿出 std::thread 造成整应用 terminate。
            // 当前服务保守停用，终端输入和其他文件会话完全不受影响。
            try
            {
                std::scoped_lock tLock(pState->mutex);
                pState->m_bStopping = true;
                for (const auto &[key, slot] : pState->m_arSlots)
                {
                    (void)key;
                    if (slot->m_pActiveCancellation)
                    {
                        slot->m_pActiveCancellation->store(true, std::memory_order_release);
                    }
                }
            }
            catch (...)
            {
            }
            pState->changed.notify_all();
            core::LogWarn(L"SLink: completion metadata service stopped after resource failure.\n");
        }
        // 最后一个异常/主动停止的worker顺带释放剩余资源；不需要常驻reaper。
        bool bLastStoppingWorker{};
        {
            std::scoped_lock tLock(pState->mutex);
            if (!pSignal->m_bExiting.load(std::memory_order_acquire))
            {
                bLastStoppingWorker = pState->m_bStopping && pState->m_nRunningWorkers == 1;
                pSignal->m_bExiting.store(true, std::memory_order_release);
                --pState->m_nRunningWorkers;
            }
        }
        if (bLastStoppingWorker)
        {
            DrainPending(pState);
            DrainSlots(pState);
        }
        pCurrentWorkerState = tPreviousWorker;
        pSignal->m_tFinished.store(true, std::memory_order_release);
        pState->changed.notify_all();
    }

    static std::size_t DesiredWorkers(const TState &tState) noexcept
    {
        std::array<std::string_view, 4> arIdentities;
        std::size_t nCount{};
        const auto tAdd = [&](std::string_view sKey)
        {
            for (std::size_t nIndex = 0; nIndex < nCount; ++nIndex)
            {
                if (arIdentities[nIndex] == sKey)
                {
                    return;
                }
            }
            if (nCount < tState.m_tOptions.maximum_connections)
            {
                arIdentities[nCount++] = sKey;
            }
        };
        for (const auto &[key, slot] : tState.m_arSlots)
        {
            if (slot->m_bBusy)
            {
                tAdd(key);
            }
        }
        bool bPending{};
        const auto tNow = Clock::now();
        for (const auto &tRequest : tState.m_arPending)
        {
            if (tRequest->m_pStale->load(std::memory_order_acquire) || IsCancelled(tRequest->m_pCancellation))
            {
                continue;
            }
            bPending = true;
            const auto tCooldown = tState.m_arCooldown.find(tRequest->m_sKey);
            if (!tState.m_arRetiringKeys.contains(tRequest->m_sKey) &&
                (tCooldown == tState.m_arCooldown.end() || tCooldown->second <= tNow))
            {
                tAdd(tRequest->m_sKey);
            }
        }
        // Request入队后、EnsureWorkers之前可被Cancel撤销。即使已经没有有效请求，
        // 仍须有一个worker在锁外释放最后一批取消载荷，不能滞留到下次输入/退出。
        return nCount == 0 && (bPending || !tState.m_arPending.empty()) ? 1 : nCount;
    }

    // 按仍有消费价值的身份启动线程。只join原生线程已完成的记录，不等慢TLS收尾；
    // 正在收尾的记录仍计入总上限，资源不足时拒绝本次可选补全，不阻塞终端输入。
    bool EnsureWorkers()
    {
        for (;;)
        {
            TJoiningThreads tJoining;
            {
                std::scoped_lock tLock(m_tWorkersMutex);
                for (auto tIt = m_arWorkers.begin(); tIt != m_arWorkers.end();)
                {
                    if (tIt->m_pSignal->m_bExiting.load(std::memory_order_acquire) &&
                        tIt->m_tThread.get_id() != std::this_thread::get_id() &&
                        WaitForSingleObject(tIt->m_tThread.native_handle(), 0) == WAIT_OBJECT_0)
                    {
                        tJoining.m_arThreads[tJoining.m_nCount++] = std::move(tIt->m_tThread);
                        tIt = m_arWorkers.erase(tIt);
                    }
                    else
                    {
                        ++tIt;
                    }
                }
            }
            // 原生handle已signaled才可join；finished/exiting均早于运行库TLS析构。
            // join时既不持registry锁也不持队列锁，重入Request不会形成锁环。
            tJoining.Join();
            std::scoped_lock tLock(m_tWorkersMutex);
            std::scoped_lock tStateLock(state->mutex);
            if (state->m_bStopping)
            {
                return false;
            }
            const auto tDesired = DesiredWorkers(*state);
            try
            {
                while (state->m_nRunningWorkers < tDesired &&
                       m_arWorkers.size() < state->m_tOptions.maximum_connections)
                {
                    auto tSignal = std::make_shared<TWorkerSignal>();
                    ++state->m_nRunningWorkers;
                    try
                    {
                        std::thread tThread(
                            [tShared = state, tSignal]
                            {
                                Worker(tShared, tSignal);
                            });
                        m_arWorkers.push_back({std::move(tThread), std::move(tSignal)});
                    }
                    catch (...)
                    {
                        --state->m_nRunningWorkers;
                        throw;
                    }
                }
            }
            catch (...)
            {
                // 保留已经创建的worker；完全无法创建时Request撤回本次入队，不遗留loading。
            }
            // 请求可能已被现有worker完成/合并；此时没有待处理任务并不表示拒绝入队。
            return state->m_nRunningWorkers != 0 || tDesired == 0;
        }
    }

    static void DrainPending(const std::shared_ptr<TState> &pState) noexcept
    {
        for (;;)
        {
            std::shared_ptr<TRequestState> pDiscarded;
            {
                std::scoped_lock tLock(pState->mutex);
                if (pState->m_arPending.empty())
                {
                    break;
                }
                pDiscarded = std::move(pState->m_arPending.front());
                pState->m_arPending.pop_front();
            }
            pDiscarded.reset(); // 无分配且锁外释放用户Completion；允许重入所有停止接口。
        }
    }

    static void DrainSlots(const std::shared_ptr<TState> &pState) noexcept
    {
        for (;;)
        {
            decltype(pState->m_arSlots)::node_type tRetired;
            {
                std::scoped_lock tLock(pState->mutex);
                if (pState->m_arSlots.empty())
                {
                    break;
                }
                tRetired = pState->m_arSlots.extract(pState->m_arSlots.begin());
            }
            // 默认node_handle及extract都不分配内存，OOM时也能在锁外关闭真实连接。
            tRetired.mapped()->m_pConnection.reset();
        }
        std::scoped_lock tLock(pState->mutex);
        pState->m_arLatest.clear();
        pState->m_arClients.clear();
        pState->m_arCooldown.clear();
        pState->m_arRetiringKeys.clear();
        // 仅在最后一个停止中的worker或owner已join后执行。OOM可能跳过中途的
        // 退役计数递减，此时所有真实连接已关闭，不保留虚假的占用统计。
        pState->m_nRetiring = 0;
    }

    void RequestStop() noexcept
    {
        std::scoped_lock tLock(state->mutex);
        state->m_bStopping = true;
        for (const auto &[key, slot] : state->m_arSlots)
        {
            (void)key;
            if (slot->m_pActiveCancellation)
            {
                slot->m_pActiveCancellation->store(true, std::memory_order_release);
            }
        }
        state->m_arLatest.clear();
        state->m_arClients.clear();
    }

    // 退出与重入：调用方线程收齐所有 worker；worker/捕获析构中的重入只请求停止。
    void Shutdown(bool bWaitForOther = false) noexcept
    {
        // worker捕获析构以及同线程退出回调可重入；这里只发停止信号，禁止自join。
        // 服务对象本身仍须由其所有者线程销毁，所有者稍后的Shutdown会收齐thread句柄。
        if (pCurrentWorkerState == state.get() || pCurrentShutdownState == state.get())
        {
            RequestStop();
            state->changed.notify_all();
            return;
        }
        std::unique_lock tShutdownLock(m_tShutdownMutex, std::defer_lock);
        if (bWaitForOther)
        {
            tShutdownLock.lock();
        }
        else if (!tShutdownLock.try_lock())
        {
            // 捕获析构可能同步等待另一个线程调用Shutdown；并发调用不能反过来
            // 等待持有此捕获的关闭者。公开重入只发停止，真正析构必须等待join。
            RequestStop();
            state->changed.notify_all();
            return;
        }
        struct TShutdownScope
        {
            TState *m_pPrevious;
            ~TShutdownScope()
            {
                pCurrentShutdownState = m_pPrevious;
            }
        } tScope{pCurrentShutdownState};
        pCurrentShutdownState = state.get();
        TJoiningThreads tJoining;
        {
            std::scoped_lock tWorkersLock(m_tWorkersMutex);
            RequestStop();
            for (auto &tWorker : m_arWorkers)
            {
                tJoining.m_arThreads[tJoining.m_nCount++] = std::move(tWorker.m_tThread);
            }
            m_arWorkers.clear();
        }
        state->changed.notify_all();
        // 捕获析构可调用Cancel/Request；join也不能持workers_mutex，否则工作线程
        // 在释放过期请求时重入Request会与退出线程互相等待。
        DrainPending(state);
        tJoining.Join();
        DrainPending(state);
        DrainSlots(state);
    }
};

CompletionValidationService::CompletionValidationService(std::shared_ptr<ssh::IUiDispatcher> pDispatcher,
                                                         Factory tFactory)
    : CompletionValidationService(std::move(pDispatcher), std::move(tFactory), Options{})
{
}

CompletionValidationService::CompletionValidationService(std::shared_ptr<ssh::IUiDispatcher> pDispatcher,
                                                         Factory tFactory,
                                                         Options tOptions)
    : m_pImpl(std::make_unique<Impl>(std::move(pDispatcher), std::move(tFactory), tOptions))
{
}

CompletionValidationService::~CompletionValidationService()
{
    if (m_pImpl)
    {
        m_pImpl->Shutdown(true);
    }
}

bool CompletionValidationService::Request(std::uint64_t nPaneId,
                                          CompletionValidationIdentity tIdentity,
                                          std::vector<CompletionValidationTarget> arTargets,
                                          Completion tCompletion)
try
{
    if (nPaneId == 0 || !tCompletion || !tIdentity.valid() || arTargets.size() > 5 ||
        std::ranges::any_of(arTargets,
                            [](const auto &tTarget)
                            {
                                return !tTarget.valid();
                            }))
    {
        return false;
    }
    const auto tState = m_pImpl->state;
    {
        std::scoped_lock tLock(tState->mutex);
        if (tState->m_bStopping)
        {
            return false; // 退出期间捕获析构重入时，不再为新请求分配任何队列载荷。
        }
    }
    auto tRequest = std::make_shared<Impl::TRequestState>();
    tRequest->m_nPane = nPaneId;
    tRequest->m_sKey = IdentityKey(tIdentity);
    tRequest->m_tIdentity = std::move(tIdentity);
    tRequest->m_arTargets = std::move(arTargets);
    tRequest->m_tCompletion = std::move(tCompletion);
    Impl::Client tPreparedClient{tRequest->m_sKey, tRequest->m_tIdentity.profile.id};
    std::vector<std::shared_ptr<Impl::TRequestState>> arDiscardedRequests;
    {
        std::scoped_lock tLock(tState->mutex);
        if (tState->m_bStopping)
        {
            return false;
        }
        for (auto tIt = tState->m_arPending.begin(); tIt != tState->m_arPending.end();)
        {
            if ((*tIt)->m_pStale->load(std::memory_order_acquire) || IsCancelled((*tIt)->m_pCancellation))
            {
                arDiscardedRequests.push_back(*tIt);
                tIt = tState->m_arPending.erase(tIt);
            }
            else
            {
                ++tIt;
            }
        }
        if (tState->m_arPending.size() >= 256)
        {
            return false;
        }
        tRequest->m_tId = ++tState->m_nSerial;
        // 队列和两张登记表都可能分配。全部准备成功后才撤销旧代次/身份；否则既不能
        // 遗留无人消费的新请求，也不能让原请求因一次OOM永久丢失完成回调。
        tState->m_arPending.push_back(tRequest);
        bool bInsertedClient{};
        try
        {
            auto [client, inserted] = tState->m_arClients.try_emplace(nPaneId, std::move(tPreparedClient));
            bInsertedClient = inserted;
            auto [latest, inserted_latest] = tState->m_arLatest.try_emplace(
                nPaneId, Impl::Latest{tRequest->m_tId, tRequest->m_pStale, tRequest->m_pCancellation});
            if (!inserted_latest)
            {
                latest->second.m_pStale->store(true, std::memory_order_release);
                latest->second = {tRequest->m_tId, tRequest->m_pStale, tRequest->m_pCancellation};
            }
            if (!inserted)
            {
                if (client->second.m_sKey != tRequest->m_sKey)
                {
                    Impl::RetireClientIdentity(*tState, nPaneId, client->second.m_sKey);
                }
                client->second = std::move(tPreparedClient);
            }
        }
        catch (...)
        {
            if (bInsertedClient)
            {
                tState->m_arClients.erase(nPaneId);
            }
            tState->m_arPending.pop_back(); // request局部引用让用户捕获在解锁后才析构。
            throw;
        }
    }
    tState->changed.notify_all();
    if (!m_pImpl->EnsureWorkers())
    {
        // 线程资源耗尽或退出已开始：撤回自己的请求，且不破坏同时提交的更新请求。
        {
            std::scoped_lock tLock(tState->mutex);
            tRequest->m_pStale->store(true, std::memory_order_release);
            tRequest->m_pCancellation->store(true, std::memory_order_release);
            const auto tLatest = tState->m_arLatest.find(nPaneId);
            if (tLatest != tState->m_arLatest.end() && tLatest->second.id == tRequest->m_tId)
            {
                tState->m_arLatest.erase(tLatest);
                Impl::ReleaseClient(*tState, nPaneId);
            }
            const auto tQueued = std::find(tState->m_arPending.begin(), tState->m_arPending.end(), tRequest);
            if (tQueued != tState->m_arPending.end())
            {
                tState->m_arPending.erase(tQueued); // request局部强引用保证用户捕获在锁外析构。
            }
        }
        tState->changed.notify_all();
        return false;
    }
    return true;
}
catch (...)
{
    // 资源不足仅拒绝本次可选补全，不影响已连接终端或上一轮已接收的请求。
    return false;
}

CompletionValidationService::Diagnostics CompletionValidationService::DiagnosticsForTests() const
{
    Diagnostics tResult;
    std::scoped_lock tWorkersLock(m_pImpl->m_tWorkersMutex);
    for (auto &tWorker : m_pImpl->m_arWorkers)
    {
        ++tResult.registered_threads;
        if (!tWorker.m_pSignal->m_tFinished.load(std::memory_order_acquire))
        {
            ++tResult.running_workers;
        }
        if (WaitForSingleObject(tWorker.m_tThread.native_handle(), 0) == WAIT_OBJECT_0)
        {
            ++tResult.native_finished_threads;
        }
    }
    std::scoped_lock tStateLock(m_pImpl->state->mutex);
    tResult.connections = m_pImpl->state->m_arSlots.size();
    tResult.retiring = m_pImpl->state->m_nRetiring;
    tResult.pending_requests = m_pImpl->state->m_arPending.size();
    tResult.clients = m_pImpl->state->m_arClients.size();
    tResult.latest_requests = m_pImpl->state->m_arLatest.size();
    for (const auto &[key, slot] : m_pImpl->state->m_arSlots)
    {
        tResult.cached_results += slot->m_arResults.size();
    }
    return tResult;
}

void CompletionValidationService::Cancel(std::uint64_t nPaneId) noexcept
{
    const auto tState = m_pImpl->state;
    std::scoped_lock tLock(tState->mutex);
    const auto tFound = tState->m_arLatest.find(nPaneId);
    if (tFound != tState->m_arLatest.end())
    {
        tFound->second.m_pStale->store(true, std::memory_order_release);
        tFound->second.m_pCancellation->store(true, std::memory_order_release);
        tState->m_arLatest.erase(tFound);
    }
    Impl::ReleaseClient(*tState, nPaneId);
    tState->changed.notify_all();
}

void CompletionValidationService::InvalidateResults(std::string_view sServerId) noexcept
{
    const auto tState = m_pImpl->state;
    std::scoped_lock tLock(tState->mutex);
    for (auto &[key, slot] : tState->m_arSlots)
    {
        if (slot->m_sServerId == sServerId)
        {
            ++slot->m_nResultsGeneration;
            std::vector<Impl::TSlot::TCachedResult>{}.swap(slot->m_arResults);
        }
    }
    for (const auto &[pane, latest] : tState->m_arLatest)
    {
        const auto tClient = tState->m_arClients.find(pane);
        if (tClient != tState->m_arClients.end() && tClient->second.m_sServerId == sServerId)
        {
            latest.m_pStale->store(true, std::memory_order_release);
        }
    }
    tState->changed.notify_all();
}

void CompletionValidationService::InvalidateServer(std::string_view sServerId) noexcept
{
    const auto tState = m_pImpl->state;
    try
    {
        std::scoped_lock tLock(tState->mutex);
        for (auto tIt = tState->m_arLatest.begin(); tIt != tState->m_arLatest.end();)
        {
            const auto tClient = tState->m_arClients.find(tIt->first);
            if (tClient == tState->m_arClients.end() || tClient->second.m_sServerId == sServerId)
            {
                tIt->second.m_pStale->store(true, std::memory_order_release);
                tIt->second.m_pCancellation->store(true, std::memory_order_release);
                tIt = tState->m_arLatest.erase(tIt);
            }
            else
            {
                ++tIt;
            }
        }
        for (auto &[key, slot] : tState->m_arSlots)
        {
            (void)key;
            if (slot->m_sServerId != sServerId)
            {
                continue;
            }
            // UI只标记，不销毁连接；后台回收真实完成前仍占用容量。
            slot->m_bInvalidated = true;
            if (slot->m_pActiveCancellation)
            {
                slot->m_pActiveCancellation->store(true, std::memory_order_release);
            }
        }
        for (auto tIt = tState->m_arClients.begin(); tIt != tState->m_arClients.end();)
        {
            if (tIt->second.m_sServerId == sServerId)
            {
                tIt = tState->m_arClients.erase(tIt);
            }
            else
            {
                ++tIt;
            }
        }
        for (auto tIt = tState->m_arCooldown.begin(); tIt != tState->m_arCooldown.end();)
        {
            const auto tColon = tIt->first.find(':');
            std::size_t length{};
            const auto tBegin = tIt->first.data();
            const auto tParsed = tColon != std::string::npos ? std::from_chars(tBegin, tBegin + tColon, length)
                                                             : std::from_chars(tBegin, tBegin, length);
            const bool bMatches = tColon != std::string::npos && tParsed.ec == std::errc{} &&
                                  tParsed.ptr == tBegin + tColon && length == sServerId.size() &&
                                  std::string_view(tIt->first).substr(tColon + 1, length) == sServerId;
            if (bMatches)
            {
                tIt = tState->m_arCooldown.erase(tIt);
            }
            else
            {
                ++tIt;
            }
        }
    }
    catch (...)
    {
        core::LogWarn(L"SLink: completion metadata invalidation could not finish.\n");
    }
    tState->changed.notify_all();
}

void CompletionValidationService::Shutdown() noexcept
{
    if (m_pImpl)
    {
        m_pImpl->Shutdown();
    }
}

} // namespace SLink::app
