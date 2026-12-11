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

namespace SLink::app {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

Status Cancelled() {
    return {ErrorCode::cancelled, L"补全校验已取消。"};
}

Status Unavailable() {
    return {ErrorCode::io_error, L"补全文件校验暂不可用。"};
}

bool IsCancelled(const CompletionValidationCancellation& cancellation) noexcept {
    return cancellation && cancellation->load(std::memory_order_acquire);
}

std::string IdentityKey(const CompletionValidationIdentity& identity) {
    std::string key;
    const auto append = [&](std::string_view value) {
        key += std::to_string(value.size());
        key += ':';
        key += value;
    };
    append(identity.profile.id);
    append(identity.context.username);
    append(identity.context.target_identity);
    append(identity.profile.host);
    append(std::to_string(identity.profile.port));
    append(identity.profile.credential_ref.value_or(std::string{}));
    append(identity.profile.initial_directory);
    append(std::to_string(static_cast<unsigned>(identity.profile.authentication)));
    append(std::to_string(identity.configuration_generation));
    return key;
}

} // namespace

struct CompletionValidationService::Impl {
    // 请求/身份槽/线程登记各有自己的生命周期；不在总锁内销毁连接或用户完成回调。
    struct RequestState {
        std::uint64_t pane{}, id{};
        CompletionValidationIdentity identity;
        std::string key;
        std::vector<CompletionValidationTarget> targets;
        Completion completion;
        std::shared_ptr<std::atomic_bool> stale{std::make_shared<std::atomic_bool>(false)};
        std::shared_ptr<std::atomic_bool> cancellation{std::make_shared<std::atomic_bool>(false)};
    };
    struct Slot {
        struct CachedResult {
            std::array<unsigned char, 32> digest{};
            bool valid{};
            Clock::time_point checked;
        };
        std::string key;
        std::string server_id;
        bool busy{};
        bool invalidated{};
        std::shared_ptr<std::atomic_bool> active_cancellation;
        Clock::time_point last_used{Clock::now()};
        std::unique_ptr<ICompletionMetadataConnection> connection;
        // 每连接最多64项，仅存临时加盐摘要，不保存路径明文。代次防止失效后的迟到回填。
        std::vector<CachedResult> results;
        std::uint64_t results_generation{};
    };
    struct Client {
        std::string key;
        std::string server_id;
    };
    // latest只持有纯原子标记，不在总锁内临时延长RequestState/Completion的生命周期。
    struct Latest {
        std::uint64_t id{};
        std::shared_ptr<std::atomic_bool> stale;
        std::shared_ptr<std::atomic_bool> cancellation;
    };
    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        bool stopping{};
        std::uint64_t serial{};
        std::size_t retiring{};
        std::size_t running_workers{};
        std::shared_ptr<ssh::IUiDispatcher> dispatcher;
        Factory factory;
        Options options;
        std::deque<std::shared_ptr<RequestState>> pending;
        std::unordered_map<std::uint64_t, Latest> latest;
        std::unordered_map<std::uint64_t, Client> clients;
        std::unordered_map<std::string, std::shared_ptr<Slot>> slots;
        std::unordered_map<std::string, Clock::time_point> cooldown;
        std::unordered_set<std::string> retiring_keys;
        std::array<unsigned char, 32> cache_salt{};
    };

    struct WorkerSignal {
        std::atomic_bool exiting{}, finished{};
    };
    struct WorkerRecord {
        std::thread thread;
        std::shared_ptr<WorkerSignal> signal;
    };
    struct JoiningThreads {
        std::array<std::thread, 4> threads;
        std::size_t count{};
        ~JoiningThreads() {
            Join();
        }
        void Join() {
            for (std::size_t index = 0; index < count; ++index)
                if (threads[index].joinable())
                    threads[index].join();
            count = 0;
        }
    };

    static inline thread_local State* current_worker_state{};
    static inline thread_local State* current_shutdown_state{};

    std::shared_ptr<State> state;
    std::mutex workers_mutex;
    std::mutex shutdown_mutex;
    std::vector<WorkerRecord> workers;

    // 仅由后台线程调用。Slot还可能被刚完成的工作线程短暂持有，不能以shared_ptr
    // 从map消失代替连接物理关闭，否则回收计数先下降会瞬时突破四条上限。
    static void DestroyRetiredSlots(std::vector<std::shared_ptr<Slot>>& retired) {
        for (auto& slot : retired)
            slot->connection.reset();
    }

    static void
    RetireClientIdentity(State& state, std::uint64_t pane, std::string_view key) noexcept {
        const bool shared = std::ranges::any_of(state.clients, [&](const auto& entry) {
            return entry.first != pane && entry.second.key == key;
        });
        if (!shared)
            for (auto& [slot_key, slot] : state.slots)
                if (slot_key == key) {
                    slot->invalidated = true;
                    if (slot->active_cancellation)
                        slot->active_cancellation->store(true, std::memory_order_release);
                }
    }

    static void ReleaseClient(State& state, std::uint64_t pane) noexcept {
        const auto found = state.clients.find(pane);
        if (found == state.clients.end())
            return;
        RetireClientIdentity(state, pane, found->second.key);
        state.clients.erase(found);
    }

    Impl(std::shared_ptr<ssh::IUiDispatcher> dispatcher, Factory factory, Options options)
        : state(std::make_shared<State>()) {
        if (!dispatcher || !factory || options.maximum_connections == 0 ||
            options.maximum_connections > 4 || options.idle_timeout <= 0ms ||
            options.failure_cooldown < 0ms || options.query_timeout <= 0ms ||
            options.worker_idle_timeout <= 0ms)
            throw std::invalid_argument("Invalid completion validation service options");
        state->dispatcher = std::move(dispatcher);
        state->factory = std::move(factory);
        state->options = options;
        randombytes_buf(state->cache_salt.data(), state->cache_salt.size());
        // 创建std::thread之后不得再因registry扩容失败而析构joinable临时对象。
        workers.reserve(options.maximum_connections);
    }

    static void Deliver(const std::shared_ptr<State>& state,
                        const std::shared_ptr<RequestState>& request,
                        CompletionValidationResult result) noexcept {
        if (request->stale->load(std::memory_order_acquire) || IsCancelled(request->cancellation))
            return;
        const std::weak_ptr weak = state;
        try {
            state->dispatcher->post([weak, request, result = std::move(result)]() mutable {
                const auto active = weak.lock();
                if (!active)
                    return;
                {
                    std::scoped_lock lock(active->mutex);
                    const auto found = active->latest.find(request->pane);
                    if (active->stopping || request->stale->load(std::memory_order_acquire) ||
                        IsCancelled(request->cancellation) || found == active->latest.end() ||
                        found->second.id != request->id)
                        return;
                    active->latest.erase(found);
                }
                try {
                    request->completion(std::move(result));
                } catch (...) {}
            });
        } catch (...) {
            // 投递失败不永久持有 callback；调用方的弱查询租约可在下次输入重新开始。
        }
    }

    // 领取与回收在锁内登记，认证/元数据查询及真实连接销毁全部放在锁外。
    static void WorkerLoop(const std::shared_ptr<State>& state,
                           const std::shared_ptr<WorkerSignal>& signal) {
        auto last_work = Clock::now();
        while (true) {
            std::shared_ptr<RequestState> request;
            // 候选的最后一个强引用必须比队列锁活得更久；入容器分配失败时，
            // Completion捕获析构仍可重入服务而不会在state->mutex内自锁。
            std::shared_ptr<RequestState> candidate;
            std::shared_ptr<Slot> slot;
            std::vector<std::shared_ptr<Slot>> retired;
            std::vector<std::shared_ptr<RequestState>> discarded_requests;
            bool cooling{};
            {
                std::unique_lock lock(state->mutex);
                while (!state->stopping && !request) {
                    const auto now = Clock::now();
                    for (auto it = state->slots.begin(); it != state->slots.end();) {
                        if (!it->second->busy &&
                            (it->second->invalidated ||
                             now - it->second->last_used >= state->options.idle_timeout)) {
                            state->retiring_keys.insert(it->first);
                            retired.push_back(it->second);
                            ++state->retiring;
                            it = state->slots.erase(it);
                        } else
                            ++it;
                    }
                    for (auto it = state->cooldown.begin(); it != state->cooldown.end();) {
                        if (it->second <= now)
                            it = state->cooldown.erase(it);
                        else
                            ++it;
                    }
                    const auto count = state->pending.size();
                    for (std::size_t index = 0; index < count; ++index) {
                        candidate = std::move(state->pending.front());
                        state->pending.pop_front();
                        if (candidate->stale->load(std::memory_order_acquire) ||
                            IsCancelled(candidate->cancellation)) {
                            discarded_requests.push_back(candidate);
                            candidate.reset();
                            continue;
                        }
                        if (state->retiring_keys.contains(candidate->key)) {
                            state->pending.push_back(candidate);
                            candidate.reset();
                            continue;
                        }
                        const auto cooldown = state->cooldown.find(candidate->key);
                        if (cooldown != state->cooldown.end()) {
                            request = std::move(candidate);
                            cooling = true;
                            break;
                        }
                        const auto found = state->slots.find(candidate->key);
                        if (found != state->slots.end()) {
                            if (!found->second->busy) {
                                request = std::move(candidate);
                                slot = found->second;
                                slot->busy = true;
                                slot->active_cancellation = request->cancellation;
                                break;
                            }
                        } else {
                            if (state->slots.size() + state->retiring >=
                                state->options.maximum_connections) {
                                auto oldest = state->slots.end();
                                for (auto it = state->slots.begin(); it != state->slots.end(); ++it)
                                    if (!it->second->busy &&
                                        (oldest == state->slots.end() ||
                                         it->second->last_used < oldest->second->last_used))
                                        oldest = it;
                                if (oldest != state->slots.end()) {
                                    state->retiring_keys.insert(oldest->first);
                                    retired.push_back(oldest->second);
                                    ++state->retiring;
                                    state->slots.erase(oldest);
                                }
                            }
                            if (state->slots.size() + state->retiring <
                                state->options.maximum_connections) {
                                request = std::move(candidate);
                                slot = std::make_shared<Slot>();
                                slot->key = request->key;
                                slot->server_id = request->identity.profile.id;
                                slot->busy = true;
                                slot->active_cancellation = request->cancellation;
                                state->slots.emplace(slot->key, slot);
                                break;
                            }
                        }
                        state->pending.push_back(candidate);
                        candidate.reset();
                    }
                    if (!request) {
                        // 只有真正需要析构时才解锁，且重新加锁后必须重扫。空列表也
                        // 先解锁再直接wait会丢掉窗口内的Request/Cancel通知。
                        if (!retired.empty() || !discarded_requests.empty()) {
                            const auto retirement_count = retired.size();
                            lock.unlock();
                            DestroyRetiredSlots(retired);
                            discarded_requests.clear(); // Completion捕获析构允许重入服务。
                            lock.lock();
                            for (const auto& closed : retired)
                                state->retiring_keys.erase(closed->key);
                            retired.clear();
                            state->retiring -= retirement_count;
                            state->changed.notify_all();
                            continue;
                        }
                        if (!state->stopping) {
                            const auto worker_deadline =
                                last_work + state->options.worker_idle_timeout;
                            const bool can_exit = state->running_workers > 1 ||
                                                  (state->slots.empty() && state->retiring == 0);
                            // 最后标签已关闭时没有复用价值：先完成真实连接回收，再立即
                            // 退出，不为无人消费的服务保留最多60秒的线程栈/TLS。
                            const bool unused = state->clients.empty() && state->latest.empty() &&
                                                state->pending.empty() && state->slots.empty() &&
                                                state->retiring == 0;
                            if (can_exit && (unused || Clock::now() >= worker_deadline)) {
                                // 在队列锁内发布退出意图，Request不能把即将退出的线程
                                // 当成仍会消费新请求的worker而漏掉重启。
                                signal->exiting.store(true, std::memory_order_release);
                                --state->running_workers;
                                state->changed.notify_all();
                                return;
                            }
                            auto idle_deadline = Clock::time_point::max();
                            for (const auto& [key, waiting] : state->slots) {
                                (void)key;
                                if (!waiting->busy)
                                    idle_deadline = (std::min)(idle_deadline,
                                                               waiting->last_used +
                                                                   state->options.idle_timeout);
                            }
                            if (can_exit)
                                idle_deadline = (std::min)(idle_deadline, worker_deadline);
                            if (idle_deadline == Clock::time_point::max())
                                state->changed.wait(lock);
                            else
                                state->changed.wait_until(lock, idle_deadline);
                        }
                    }
                }
                if (state->stopping)
                    return;
            }
            discarded_requests.clear(); // 不在state->mutex内析构用户Completion。
            if (!retired.empty()) {
                const auto retirement_count = retired.size();
                DestroyRetiredSlots(retired);
                std::scoped_lock lock(state->mutex);
                for (const auto& closed : retired)
                    state->retiring_keys.erase(closed->key);
                retired.clear();
                state->retiring -= retirement_count;
                state->changed.notify_all();
            }
            CompletionValidationResult result;
            std::vector<std::shared_ptr<RequestState>> coalesced;
            result.request_id = request->id;
            result.status = Unavailable();
            if (!cooling) {
                try {
                    if (!slot->connection) {
                        auto opened = state->factory(request->identity, request->cancellation);
                        if (opened)
                            slot->connection = std::move(opened).value();
                        else
                            result.status = opened.status();
                    }
                    if (slot->connection && !IsCancelled(request->cancellation)) {
                        result.verified_home = slot->connection->verified_home();
                        // 连续输入及其他标签的同路径请求只复用很短的已完成元数据结果。
                        // 时间戳保持原值，命中缓存不能把原来的两秒接受期限向后续期。
                        std::vector<CompletionValidationTarget> missing;
                        std::vector<std::size_t> indices;
                        std::vector<std::array<unsigned char, 32>> digests;
                        std::vector<bool> values(request->targets.size());
                        auto oldest = Clock::time_point::max();
                        std::uint64_t cache_generation{};
                        for (const auto& target : request->targets) {
                            std::array<unsigned char, 32> digest{};
                            crypto_generichash_state hash;
                            crypto_generichash_init(&hash,
                                                    state->cache_salt.data(),
                                                    state->cache_salt.size(),
                                                    digest.size());
                            crypto_generichash_update(
                                &hash,
                                reinterpret_cast<const unsigned char*>(target.path.data()),
                                target.path.size());
                            const unsigned char semantics[]{
                                static_cast<unsigned char>(target.expected_kind),
                                static_cast<unsigned char>(target.allow_directory),
                                static_cast<unsigned char>(target.requirement)};
                            crypto_generichash_update(&hash, semantics, sizeof(semantics));
                            crypto_generichash_final(&hash, digest.data(), digest.size());
                            digests.push_back(digest);
                        }
                        {
                            std::scoped_lock lock(state->mutex);
                            cache_generation = slot->results_generation;
                            const auto now = Clock::now();
                            std::erase_if(slot->results, [now](const auto& item) {
                                return now - item.checked >= (item.valid ? 500ms : 250ms);
                            });
                            for (std::size_t i = 0; i < request->targets.size(); ++i) {
                                const auto found = std::ranges::find(
                                    slot->results, digests[i], &Slot::CachedResult::digest);
                                if (found != slot->results.end()) {
                                    values[i] = found->valid;
                                    oldest = (std::min)(oldest, found->checked);
                                } else {
                                    missing.push_back(request->targets[i]);
                                    indices.push_back(i);
                                }
                            }
                        }
                        auto checked = missing.empty() && !request->targets.empty()
                                           ? Result<std::vector<bool>>(std::vector<bool>{})
                                           : slot->connection->Validate(
                                                 missing,
                                                 Clock::now() + state->options.query_timeout,
                                                 request->cancellation);
                        if (checked && checked.value().size() == indices.size()) {
                            const auto checked_at = Clock::now();
                            if (!indices.empty() || request->targets.empty())
                                oldest = (std::min)(oldest, checked_at);
                            std::scoped_lock lock(state->mutex);
                            for (std::size_t n = 0; n < indices.size(); ++n) {
                                const auto i = indices[n];
                                values[i] = checked.value()[n];
                                if (cache_generation == slot->results_generation &&
                                    !slot->invalidated && !request->stale->load() &&
                                    !IsCancelled(request->cancellation)) {
                                    if (slot->results.size() == 64)
                                        slot->results.erase(slot->results.begin());
                                    try {
                                        slot->results.push_back(
                                            {digests[i], values[i], checked_at});
                                    } catch (...) {
                                    } // 可选复用失败不能撤销已经成功的本次元数据结果。
                                }
                            }
                            checked = std::move(values);
                        }
                        if (checked && checked.value().size() == request->targets.size()) {
                            result.valid = std::move(checked).value();
                            result.validated_at = oldest;
                            result.status = Status::ok();
                        } else if (!checked)
                            result.status = checked.status();
                    } else if (IsCancelled(request->cancellation))
                        result.status = Cancelled();
                } catch (...) {
                    result.status = Unavailable();
                }
                // 被取消的认证可能返回网络错误或认证错误，取消语义始终优先，
                // 不得给新连接重新写回已经清除的30秒失败冷却。
                if (IsCancelled(request->cancellation))
                    result.status = Cancelled();
                std::unique_ptr<ICompletionMetadataConnection> discarded;
                bool retiring{};
                {
                    std::scoped_lock lock(state->mutex);
                    slot->last_used = Clock::now();
                    slot->busy = false;
                    slot->active_cancellation.reset();
                    const auto found = state->slots.find(slot->key);
                    if (!result.status || slot->invalidated || found == state->slots.end() ||
                        found->second != slot) {
                        discarded = std::move(slot->connection);
                        if (discarded) {
                            state->retiring_keys.insert(slot->key);
                            ++state->retiring;
                            retiring = true;
                        }
                        if (found != state->slots.end() && found->second == slot)
                            state->slots.erase(found);
                        if (!state->stopping && !slot->invalidated &&
                            !IsCancelled(request->cancellation) && !result.status &&
                            result.status.code() != ErrorCode::cancelled) {
                            if (state->cooldown.size() >= 256)
                                state->cooldown.erase(state->cooldown.begin());
                            state->cooldown[slot->key] =
                                Clock::now() + state->options.failure_cooldown;
                        }
                    } else if (!request->stale->load(std::memory_order_acquire)) {
                        // 只合并本轮尚在执行时进入队列的同路径请求，不跨已完成查询缓存结果。
                        for (auto it = state->pending.begin(); it != state->pending.end();) {
                            if ((*it)->key == request->key && (*it)->targets == request->targets &&
                                !(*it)->stale->load(std::memory_order_acquire) &&
                                !IsCancelled((*it)->cancellation)) {
                                coalesced.push_back(*it);
                                it = state->pending.erase(it);
                            } else
                                ++it;
                        }
                    }
                }
                discarded.reset();
                if (retiring) {
                    std::scoped_lock lock(state->mutex);
                    state->retiring_keys.erase(slot->key);
                    --state->retiring;
                }
                state->changed.notify_all();
            }
            for (const auto& other : coalesced) {
                auto duplicate = result;
                duplicate.request_id = other->id;
                Deliver(state, other, std::move(duplicate));
            }
            Deliver(state, request, std::move(result));
            last_work = Clock::now();
        }
    }

    static void Worker(const std::shared_ptr<State>& state,
                       const std::shared_ptr<WorkerSignal>& signal) noexcept {
        const auto previous_worker = current_worker_state;
        current_worker_state = state.get();
        try {
            WorkerLoop(state, signal);
        } catch (...) {
            // 队列/连接分配失败不能穿出 std::thread 造成整应用 terminate。
            // 当前服务保守停用，终端输入和其他文件会话完全不受影响。
            try {
                std::scoped_lock lock(state->mutex);
                state->stopping = true;
                for (const auto& [key, slot] : state->slots) {
                    (void)key;
                    if (slot->active_cancellation)
                        slot->active_cancellation->store(true, std::memory_order_release);
                }
            } catch (...) {}
            state->changed.notify_all();
            OutputDebugStringW(
                L"SLink: completion metadata service stopped after resource failure.\n");
        }
        // 最后一个异常/主动停止的worker顺带释放剩余资源；不需要常驻reaper。
        bool last_stopping_worker{};
        {
            std::scoped_lock lock(state->mutex);
            if (!signal->exiting.load(std::memory_order_acquire)) {
                last_stopping_worker = state->stopping && state->running_workers == 1;
                signal->exiting.store(true, std::memory_order_release);
                --state->running_workers;
            }
        }
        if (last_stopping_worker) {
            DrainPending(state);
            DrainSlots(state);
        }
        current_worker_state = previous_worker;
        signal->finished.store(true, std::memory_order_release);
        state->changed.notify_all();
    }

    static std::size_t DesiredWorkers(const State& state) noexcept {
        std::array<std::string_view, 4> identities;
        std::size_t count{};
        const auto add = [&](std::string_view key) {
            for (std::size_t index = 0; index < count; ++index)
                if (identities[index] == key)
                    return;
            if (count < state.options.maximum_connections)
                identities[count++] = key;
        };
        for (const auto& [key, slot] : state.slots)
            if (slot->busy)
                add(key);
        bool pending{};
        const auto now = Clock::now();
        for (const auto& request : state.pending) {
            if (request->stale->load(std::memory_order_acquire) ||
                IsCancelled(request->cancellation))
                continue;
            pending = true;
            const auto cooldown = state.cooldown.find(request->key);
            if (!state.retiring_keys.contains(request->key) &&
                (cooldown == state.cooldown.end() || cooldown->second <= now))
                add(request->key);
        }
        // Request入队后、EnsureWorkers之前可被Cancel撤销。即使已经没有有效请求，
        // 仍须有一个worker在锁外释放最后一批取消载荷，不能滞留到下次输入/退出。
        return count == 0 && (pending || !state.pending.empty()) ? 1 : count;
    }

    // 按仍有消费价值的身份启动线程。只join原生线程已完成的记录，不等慢TLS收尾；
    // 正在收尾的记录仍计入总上限，资源不足时拒绝本次可选补全，不阻塞终端输入。
    bool EnsureWorkers() {
        for (;;) {
            JoiningThreads joining;
            {
                std::scoped_lock lock(workers_mutex);
                for (auto it = workers.begin(); it != workers.end();) {
                    if (it->signal->exiting.load(std::memory_order_acquire) &&
                        it->thread.get_id() != std::this_thread::get_id() &&
                        WaitForSingleObject(it->thread.native_handle(), 0) == WAIT_OBJECT_0) {
                        joining.threads[joining.count++] = std::move(it->thread);
                        it = workers.erase(it);
                    } else
                        ++it;
                }
            }
            // 原生handle已signaled才可join；finished/exiting均早于运行库TLS析构。
            // join时既不持registry锁也不持队列锁，重入Request不会形成锁环。
            joining.Join();
            std::scoped_lock lock(workers_mutex);
            std::scoped_lock state_lock(state->mutex);
            if (state->stopping)
                return false;
            const auto desired = DesiredWorkers(*state);
            try {
                while (state->running_workers < desired &&
                       workers.size() < state->options.maximum_connections) {
                    auto signal = std::make_shared<WorkerSignal>();
                    ++state->running_workers;
                    try {
                        std::thread thread([shared = state, signal] {
                            Worker(shared, signal);
                        });
                        workers.push_back({std::move(thread), std::move(signal)});
                    } catch (...) {
                        --state->running_workers;
                        throw;
                    }
                }
            } catch (...) {
                // 保留已经创建的worker；完全无法创建时Request撤回本次入队，不遗留loading。
            }
            // 请求可能已被现有worker完成/合并；此时没有待处理任务并不表示拒绝入队。
            return state->running_workers != 0 || desired == 0;
        }
    }

    static void DrainPending(const std::shared_ptr<State>& state) noexcept {
        for (;;) {
            std::shared_ptr<RequestState> discarded;
            {
                std::scoped_lock lock(state->mutex);
                if (state->pending.empty())
                    break;
                discarded = std::move(state->pending.front());
                state->pending.pop_front();
            }
            discarded.reset(); // 无分配且锁外释放用户Completion；允许重入所有停止接口。
        }
    }

    static void DrainSlots(const std::shared_ptr<State>& state) noexcept {
        for (;;) {
            decltype(state->slots)::node_type retired;
            {
                std::scoped_lock lock(state->mutex);
                if (state->slots.empty())
                    break;
                retired = state->slots.extract(state->slots.begin());
            }
            // 默认node_handle及extract都不分配内存，OOM时也能在锁外关闭真实连接。
            retired.mapped()->connection.reset();
        }
        std::scoped_lock lock(state->mutex);
        state->latest.clear();
        state->clients.clear();
        state->cooldown.clear();
        state->retiring_keys.clear();
        // 仅在最后一个停止中的worker或owner已join后执行。OOM可能跳过中途的
        // 退役计数递减，此时所有真实连接已关闭，不保留虚假的占用统计。
        state->retiring = 0;
    }

    void RequestStop() noexcept {
        std::scoped_lock lock(state->mutex);
        state->stopping = true;
        for (const auto& [key, slot] : state->slots) {
            (void)key;
            if (slot->active_cancellation)
                slot->active_cancellation->store(true, std::memory_order_release);
        }
        state->latest.clear();
        state->clients.clear();
    }

    // 退出与重入：调用方线程收齐所有 worker；worker/捕获析构中的重入只请求停止。
    void Shutdown(bool wait_for_other = false) noexcept {
        // worker捕获析构以及同线程退出回调可重入；这里只发停止信号，禁止自join。
        // 服务对象本身仍须由其所有者线程销毁，所有者稍后的Shutdown会收齐thread句柄。
        if (current_worker_state == state.get() || current_shutdown_state == state.get()) {
            RequestStop();
            state->changed.notify_all();
            return;
        }
        std::unique_lock shutdown_lock(shutdown_mutex, std::defer_lock);
        if (wait_for_other)
            shutdown_lock.lock();
        else if (!shutdown_lock.try_lock()) {
            // 捕获析构可能同步等待另一个线程调用Shutdown；并发调用不能反过来
            // 等待持有此捕获的关闭者。公开重入只发停止，真正析构必须等待join。
            RequestStop();
            state->changed.notify_all();
            return;
        }
        struct ShutdownScope {
            State* previous;
            ~ShutdownScope() {
                current_shutdown_state = previous;
            }
        } scope{current_shutdown_state};
        current_shutdown_state = state.get();
        JoiningThreads joining;
        {
            std::scoped_lock workers_lock(workers_mutex);
            RequestStop();
            for (auto& worker : workers)
                joining.threads[joining.count++] = std::move(worker.thread);
            workers.clear();
        }
        state->changed.notify_all();
        // 捕获析构可调用Cancel/Request；join也不能持workers_mutex，否则工作线程
        // 在释放过期请求时重入Request会与退出线程互相等待。
        DrainPending(state);
        joining.Join();
        DrainPending(state);
        DrainSlots(state);
    }
};

CompletionValidationService::CompletionValidationService(
    std::shared_ptr<ssh::IUiDispatcher> dispatcher, Factory factory)
    : CompletionValidationService(std::move(dispatcher), std::move(factory), Options{}) {}

CompletionValidationService::CompletionValidationService(
    std::shared_ptr<ssh::IUiDispatcher> dispatcher, Factory factory, Options options)
    : impl_(std::make_unique<Impl>(std::move(dispatcher), std::move(factory), options)) {}

CompletionValidationService::~CompletionValidationService() {
    if (impl_)
        impl_->Shutdown(true);
}

bool CompletionValidationService::Request(std::uint64_t pane_id,
                                          CompletionValidationIdentity identity,
                                          std::vector<CompletionValidationTarget> targets,
                                          Completion completion) try {
    if (pane_id == 0 || !completion || !identity.valid() || targets.size() > 5 ||
        std::ranges::any_of(targets, [](const auto& target) {
            return !target.valid();
        }))
        return false;
    const auto state = impl_->state;
    {
        std::scoped_lock lock(state->mutex);
        if (state->stopping)
            return false; // 退出期间捕获析构重入时，不再为新请求分配任何队列载荷。
    }
    auto request = std::make_shared<Impl::RequestState>();
    request->pane = pane_id;
    request->key = IdentityKey(identity);
    request->identity = std::move(identity);
    request->targets = std::move(targets);
    request->completion = std::move(completion);
    Impl::Client prepared_client{request->key, request->identity.profile.id};
    std::vector<std::shared_ptr<Impl::RequestState>> discarded_requests;
    {
        std::scoped_lock lock(state->mutex);
        if (state->stopping)
            return false;
        for (auto it = state->pending.begin(); it != state->pending.end();) {
            if ((*it)->stale->load(std::memory_order_acquire) || IsCancelled((*it)->cancellation)) {
                discarded_requests.push_back(*it);
                it = state->pending.erase(it);
            } else
                ++it;
        }
        if (state->pending.size() >= 256)
            return false;
        request->id = ++state->serial;
        // 队列和两张登记表都可能分配。全部准备成功后才撤销旧代次/身份；否则既不能
        // 遗留无人消费的新请求，也不能让原请求因一次OOM永久丢失完成回调。
        state->pending.push_back(request);
        bool inserted_client{};
        try {
            auto [client, inserted] =
                state->clients.try_emplace(pane_id, std::move(prepared_client));
            inserted_client = inserted;
            auto [latest, inserted_latest] = state->latest.try_emplace(
                pane_id, Impl::Latest{request->id, request->stale, request->cancellation});
            if (!inserted_latest) {
                latest->second.stale->store(true, std::memory_order_release);
                latest->second = {request->id, request->stale, request->cancellation};
            }
            if (!inserted) {
                if (client->second.key != request->key)
                    Impl::RetireClientIdentity(*state, pane_id, client->second.key);
                client->second = std::move(prepared_client);
            }
        } catch (...) {
            if (inserted_client)
                state->clients.erase(pane_id);
            state->pending.pop_back(); // request局部引用让用户捕获在解锁后才析构。
            throw;
        }
    }
    state->changed.notify_all();
    if (!impl_->EnsureWorkers()) {
        // 线程资源耗尽或退出已开始：撤回自己的请求，且不破坏同时提交的更新请求。
        {
            std::scoped_lock lock(state->mutex);
            request->stale->store(true, std::memory_order_release);
            request->cancellation->store(true, std::memory_order_release);
            const auto latest = state->latest.find(pane_id);
            if (latest != state->latest.end() && latest->second.id == request->id) {
                state->latest.erase(latest);
                Impl::ReleaseClient(*state, pane_id);
            }
            const auto queued = std::find(state->pending.begin(), state->pending.end(), request);
            if (queued != state->pending.end())
                state->pending.erase(queued); // request局部强引用保证用户捕获在锁外析构。
        }
        state->changed.notify_all();
        return false;
    }
    return true;
} catch (...) {
    // 资源不足仅拒绝本次可选补全，不影响已连接终端或上一轮已接收的请求。
    return false;
}

CompletionValidationService::Diagnostics CompletionValidationService::DiagnosticsForTests() const {
    Diagnostics result;
    std::scoped_lock workers_lock(impl_->workers_mutex);
    for (auto& worker : impl_->workers) {
        ++result.registered_threads;
        if (!worker.signal->finished.load(std::memory_order_acquire))
            ++result.running_workers;
        if (WaitForSingleObject(worker.thread.native_handle(), 0) == WAIT_OBJECT_0)
            ++result.native_finished_threads;
    }
    std::scoped_lock state_lock(impl_->state->mutex);
    result.connections = impl_->state->slots.size();
    result.retiring = impl_->state->retiring;
    result.pending_requests = impl_->state->pending.size();
    result.clients = impl_->state->clients.size();
    result.latest_requests = impl_->state->latest.size();
    for (const auto& [key, slot] : impl_->state->slots)
        result.cached_results += slot->results.size();
    return result;
}

void CompletionValidationService::Cancel(std::uint64_t pane_id) noexcept {
    const auto state = impl_->state;
    std::scoped_lock lock(state->mutex);
    const auto found = state->latest.find(pane_id);
    if (found != state->latest.end()) {
        found->second.stale->store(true, std::memory_order_release);
        found->second.cancellation->store(true, std::memory_order_release);
        state->latest.erase(found);
    }
    Impl::ReleaseClient(*state, pane_id);
    state->changed.notify_all();
}

void CompletionValidationService::InvalidateResults(std::string_view server_id) noexcept {
    const auto state = impl_->state;
    std::scoped_lock lock(state->mutex);
    for (auto& [key, slot] : state->slots)
        if (slot->server_id == server_id) {
            ++slot->results_generation;
            std::vector<Impl::Slot::CachedResult>{}.swap(slot->results);
        }
    for (const auto& [pane, latest] : state->latest) {
        const auto client = state->clients.find(pane);
        if (client != state->clients.end() && client->second.server_id == server_id)
            latest.stale->store(true, std::memory_order_release);
    }
    state->changed.notify_all();
}

void CompletionValidationService::InvalidateServer(std::string_view server_id) noexcept {
    const auto state = impl_->state;
    try {
        std::scoped_lock lock(state->mutex);
        for (auto it = state->latest.begin(); it != state->latest.end();) {
            const auto client = state->clients.find(it->first);
            if (client == state->clients.end() || client->second.server_id == server_id) {
                it->second.stale->store(true, std::memory_order_release);
                it->second.cancellation->store(true, std::memory_order_release);
                it = state->latest.erase(it);
            } else
                ++it;
        }
        for (auto& [key, slot] : state->slots) {
            (void)key;
            if (slot->server_id != server_id)
                continue;
            // UI只标记，不销毁连接；后台回收真实完成前仍占用容量。
            slot->invalidated = true;
            if (slot->active_cancellation)
                slot->active_cancellation->store(true, std::memory_order_release);
        }
        for (auto it = state->clients.begin(); it != state->clients.end();)
            if (it->second.server_id == server_id)
                it = state->clients.erase(it);
            else
                ++it;
        for (auto it = state->cooldown.begin(); it != state->cooldown.end();) {
            const auto colon = it->first.find(':');
            std::size_t length{};
            const auto begin = it->first.data();
            const auto parsed = colon != std::string::npos
                                    ? std::from_chars(begin, begin + colon, length)
                                    : std::from_chars(begin, begin, length);
            const bool matches = colon != std::string::npos && parsed.ec == std::errc{} &&
                                 parsed.ptr == begin + colon && length == server_id.size() &&
                                 std::string_view(it->first).substr(colon + 1, length) == server_id;
            if (matches)
                it = state->cooldown.erase(it);
            else
                ++it;
        }
    } catch (...) {
        OutputDebugStringW(L"SLink: completion metadata invalidation could not finish.\n");
    }
    state->changed.notify_all();
}

void CompletionValidationService::Shutdown() noexcept {
    if (impl_)
        impl_->Shutdown();
}

} // namespace SLink::app
