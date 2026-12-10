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

namespace SLink::app {
namespace {

using namespace std::chrono_literals;

struct ConnectionSlot final {
    std::shared_ptr<transfer::IFileEndpoint> endpoint;
    bool leased{};
    bool close_on_release{};
    bool keepalive_pending{};
    bool keepalive_cancelled_while_leased{};
    std::uint64_t keepalive_generation{};
    ssh::ReactorTaskHandle keepalive_task;
    std::chrono::steady_clock::time_point keepalive_deadline{};
    std::chrono::steady_clock::time_point idle_since{};
    std::chrono::steady_clock::time_point last_keepalive{};
};

struct ServerPool final {
    std::vector<std::shared_ptr<ConnectionSlot>> slots;
    std::size_t waiters{};
    bool connecting{};
    std::shared_ptr<std::atomic_bool> connecting_cancellation;
    bool closing{};
    std::size_t connection_failures{};
    std::chrono::steady_clock::time_point retry_after{};
};

bool retryable_connection_error(const ErrorCode code) noexcept {
    return code == ErrorCode::network_error || code == ErrorCode::io_error ||
           code == ErrorCode::protocol_error;
}

std::chrono::seconds retry_delay(const std::size_t failure) noexcept {
    static constexpr std::array delays{1s, 2s, 5s, 10s, 30s};
    return delays[(std::min)(failure - 1, delays.size() - 1)];
}

std::string status_message_utf8(const Status& status) {
    if (status.message().empty()) {
        return "Unable to create a dedicated SFTP transfer connection";
    }
    const int length = WideCharToMultiByte(CP_UTF8,
                                           WC_ERR_INVALID_CHARS,
                                           status.message().data(),
                                           static_cast<int>(status.message().size()),
                                           nullptr,
                                           0,
                                           nullptr,
                                           nullptr);
    if (length <= 0) {
        return "Unable to create a dedicated SFTP transfer connection";
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8,
                            WC_ERR_INVALID_CHARS,
                            status.message().data(),
                            static_cast<int>(status.message().size()),
                            result.data(),
                            length,
                            nullptr,
                            nullptr) != length) {
        return "Unable to create a dedicated SFTP transfer connection";
    }
    return result;
}

} // namespace

struct TransferSessionPool::State final
    : public std::enable_shared_from_this<TransferSessionPool::State> {
    explicit State(ConnectionFactory value) : factory(std::move(value)) {
        if (!factory) {
            throw std::invalid_argument("TransferSessionPool requires a connection factory");
        }
    }

    struct LeaseOwner final {
        std::weak_ptr<State> state;
        std::string server_id;
        std::shared_ptr<ConnectionSlot> slot;

        ~LeaseOwner() {
            // aliasing shared_ptr 的控制块由 LeaseOwner 持有；最后一个端点副本析构时
            // 才把槽位归还池中。关闭端点放在锁外执行，避免 Reactor 退出等待阻塞池锁。
            const auto locked = state.lock();
            if (!locked || !slot)
                return;
            std::shared_ptr<transfer::IFileEndpoint> endpoint;
            bool check_health{};
            {
                std::scoped_lock guard(locked->mutex);
                const auto found = locked->servers.find(server_id);
                endpoint = slot->endpoint;
                check_health = !slot->close_on_release && !locked->stopping &&
                               found != locked->servers.end() && !found->second.closing;
            }
            // available() 可能封送到 Reactor 等待，绝不能在连接池全局锁内调用。
            const bool healthy = check_health && endpoint && endpoint->available();
            std::shared_ptr<transfer::IFileEndpoint> close;
            {
                std::scoped_lock guard(locked->mutex);
                const auto found = locked->servers.find(server_id);
                slot->leased = false;
                slot->idle_since = std::chrono::steady_clock::now();
                if (slot->close_on_release || !healthy || locked->stopping ||
                    found == locked->servers.end() || found->second.closing) {
                    close = std::move(slot->endpoint);
                    if (found != locked->servers.end()) {
                        std::erase(found->second.slots, slot);
                        if (found->second.slots.empty() && !found->second.connecting &&
                            found->second.waiters == 0) {
                            locked->servers.erase(found);
                        }
                    }
                }
            }
            locked->changed.notify_all();
            close.reset();
        }
    };

    std::shared_ptr<transfer::IFileEndpoint>
    lease_locked(const std::string& server_id, const std::shared_ptr<ConnectionSlot>& slot) {
        // 返回指向 endpoint 的别名 shared_ptr，同时以 LeaseOwner 作为真实控制块。
        // 调用方因此只能通过正常释放 shared_ptr 归还连接，不会忘记手工 unlock。
        auto owner = std::make_shared<LeaseOwner>();
        owner->state = weak_from_this();
        owner->server_id = server_id;
        owner->slot = slot;
        // 所有可能抛异常的分配均完成后才提交占用标记，失败不会永久吃掉一个槽位。
        slot->leased = true;
        return std::shared_ptr<transfer::IFileEndpoint>(owner, slot->endpoint.get());
    }

    void ensure_maintenance_locked() {
        if (maintenance_running)
            return;
        if (maintenance.joinable())
            maintenance.join();
        maintenance = std::thread([this] {
            maintenance_loop();
        });
        maintenance_running = true;
    }

    static void finish_keepalive(const std::weak_ptr<State>& weak,
                                 const std::weak_ptr<ConnectionSlot>& weak_slot,
                                 std::uint64_t generation,
                                 Status status) noexcept {
        const auto state = weak.lock();
        const auto slot = weak_slot.lock();
        if (!state || !slot)
            return;
        {
            std::scoped_lock lock(state->mutex);
            if (!slot->keepalive_pending || slot->keepalive_generation != generation)
                return;
            slot->keepalive_pending = false;
            slot->keepalive_task = {};
            // 业务I/O占用Reactor时，保活可能仅因排队超过预算而被取消，不能据此淘汰忙连接。
            const bool queued_behind_active_io =
                status.code() == ErrorCode::cancelled && slot->keepalive_cancelled_while_leased;
            slot->close_on_release |= !status && !queued_behind_active_io;
        }
        // 回执可能在Reactor线程，绝不在这里销毁最后一份端点/等待其线程。
        state->changed.notify_all();
    }

    void maintenance_pass(std::unique_lock<std::mutex>& lock,
                          std::chrono::steady_clock::time_point now) {
        std::vector<std::shared_ptr<transfer::IFileEndpoint>> close;
        std::vector<
            std::pair<std::shared_ptr<ConnectionSlot>, std::shared_ptr<transfer::IFileEndpoint>>>
            keepalive;
        for (auto pool = servers.begin(); pool != servers.end();) {
            auto& slots = pool->second.slots;
            std::erase_if(slots, [&close, &keepalive, now](const auto& slot) {
                if (!slot->endpoint)
                    return true;
                if (slot->keepalive_pending && now >= slot->keepalive_deadline) {
                    slot->keepalive_cancelled_while_leased |= slot->leased;
                    if (!slot->leased && !slot->keepalive_cancelled_while_leased)
                        slot->close_on_release = true;
                    slot->keepalive_task.cancel();
                }
                if (!slot->leased && !slot->keepalive_pending &&
                    (slot->close_on_release ||
                     (slot->idle_since != std::chrono::steady_clock::time_point{} &&
                      now - slot->idle_since >= 120s))) {
                    close.push_back(std::move(slot->endpoint));
                    return true;
                }
                if (!slot->keepalive_pending && !slot->close_on_release &&
                    (slot->last_keepalive == std::chrono::steady_clock::time_point{} ||
                     now - slot->last_keepalive >= 60s)) {
                    keepalive.emplace_back(slot, slot->endpoint);
                    slot->keepalive_pending = true;
                    slot->keepalive_cancelled_while_leased = false;
                    ++slot->keepalive_generation;
                    slot->keepalive_deadline = now + 15s;
                    slot->last_keepalive = now;
                }
                return false;
            });
            if (slots.empty() && !pool->second.connecting && pool->second.waiters == 0) {
                pool = servers.erase(pool);
            } else {
                ++pool;
            }
        }
        if (!close.empty() || !keepalive.empty()) {
            lock.unlock();
            close.clear();
            for (const auto& [slot, endpoint] : keepalive) {
                const auto dedicated = dynamic_cast<IDedicatedFileEndpoint*>(endpoint.get());
                std::uint64_t generation{};
                {
                    std::scoped_lock guard(mutex);
                    generation = slot->keepalive_generation;
                }
                const auto finish = [weak = weak_from_this(),
                                     weak_slot = std::weak_ptr<ConnectionSlot>(slot),
                                     generation](Status status) {
                    finish_keepalive(weak, weak_slot, generation, std::move(status));
                };
                if (!dedicated) {
                    finish(Status::ok());
                    continue;
                }
                try {
                    auto pending = dedicated->BeginKeepalive(finish);
                    if (!pending) {
                        finish(pending.status());
                        continue;
                    }
                    bool cancel{};
                    {
                        std::scoped_lock guard(mutex);
                        if (slot->keepalive_pending && slot->keepalive_generation == generation) {
                            slot->keepalive_task = pending.value();
                            cancel = stopping || slot->close_on_release;
                        }
                    }
                    if (cancel)
                        pending.value().cancel();
                } catch (...) {
                    finish(Status{ErrorCode::io_error, L"无法启动传输连接保活。"});
                }
            }
            lock.lock();
        }
        // keepalive 也持有端点；它可能是最后一份引用，必须在锁外释放。
        lock.unlock();
        keepalive.clear();
        close.clear();
        lock.lock();
    }

    void maintenance_loop() noexcept {
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait_for(lock, 5s, [this] {
                return stopping;
            });
            if (stopping)
                break;
            maintenance_pass(lock, std::chrono::steady_clock::now());
            if (servers.empty())
                break;
        }
        maintenance_running = false;
    }

    std::shared_ptr<transfer::IFileEndpoint>
    Acquire(const transfer::FileUri& uri,
            const std::shared_ptr<const std::atomic_bool>& cancellation) {
        // 步骤 1：按 server-id 登记等待者。WaiterGuard 确保取消、异常或建连失败时也会
        // 归还 waiters 计数，避免连接池误以为仍有需求而持续扩容。
        if (!uri.is_sftp() || uri.authority().empty()) {
            throw std::invalid_argument("TransferSessionPool only accepts sftp:// URIs");
        }
        const std::string server_id(uri.authority());
        // 先声明所有权再声明锁：异常展开时先解锁，再析构可能等待 Reactor 的新端点。
        std::shared_ptr<ConnectionSlot> pending_connection;
        std::unique_lock lock(mutex);
        if (stopping || (cancellation && cancellation->load(std::memory_order_acquire)))
            throw std::runtime_error("SFTP transfer lease cancelled");
        auto& initial = servers[server_id];
        if (initial.closing)
            initial.closing = false;
        struct WaiterGuard final {
            State& state;
            std::string server_id;
            std::unique_lock<std::mutex>& lock;
            bool active{true};
            ~WaiterGuard() {
                if (!active)
                    return;
                if (!lock.owns_lock())
                    lock.lock();
                const auto found = state.servers.find(server_id);
                if (found != state.servers.end() && found->second.waiters != 0) {
                    --found->second.waiters;
                }
            }
        } waiter{*this, server_id, lock, false};
        ++initial.waiters;
        waiter.active = true;

        for (;;) {
            // 步骤 2：每轮先淘汰不可用的空闲端点，再优先复用健康连接。端点析构可能
            // 等待 Reactor 退出，因此 stale 必须移动到锁外释放。
            if (stopping || (cancellation && cancellation->load(std::memory_order_acquire))) {
                throw std::runtime_error("SFTP transfer lease cancelled");
            }
            auto found = servers.find(server_id);
            if (found == servers.end()) {
                found = servers.emplace(server_id, ServerPool{}).first;
                found->second.waiters = 1;
            }
            auto& pool = found->second;
            pool.closing = false;
            std::erase_if(pool.slots, [](const auto& slot) {
                return !slot->endpoint;
            });
            bool rejected_idle{};
            for (const auto& slot : pool.slots) {
                if (!slot->leased && !slot->keepalive_pending && slot->endpoint) {
                    // 临时租约负责预留槽位和异常回滚，健康检查在锁外执行。
                    auto lease = lease_locked(server_id, slot);
                    const auto candidate = slot;
                    lock.unlock();
                    const bool healthy = lease->available();
                    lock.lock();
                    if (healthy && !candidate->close_on_release && !stopping &&
                        !(cancellation && cancellation->load(std::memory_order_acquire))) {
                        auto current = servers.find(server_id);
                        if (current != servers.end())
                            --current->second.waiters;
                        waiter.active = false;
                        return lease;
                    }
                    candidate->close_on_release =
                        candidate->close_on_release || !healthy || stopping;
                    lock.unlock();
                    lease.reset();
                    lock.lock();
                    // pool 的引用在解锁后可能失效，必须重新查找，不继续遍历。
                    rejected_idle = true;
                    break;
                }
            }
            if (rejected_idle)
                continue;
            // 上面的预留/淘汰可能修改了 slots，统一重新取得池引用。
            found = servers.find(server_id);
            if (found == servers.end())
                continue;
            auto& available_pool = found->second;

            // 步骤 3：没有空闲连接时按“现有连接 + 等待者”计算目标规模，且每台服务器
            // 同时只允许一个建连操作，最大不超过 4，避免并发认证风暴。
            const std::size_t desired = std::min(
                kMaximumConnectionsPerServer, available_pool.slots.size() + available_pool.waiters);
            const auto now = std::chrono::steady_clock::now();
            if (!available_pool.connecting && available_pool.slots.size() < desired &&
                now >= available_pool.retry_after) {
                struct ConnectAttempt {
                    State& state;
                    const std::string& id;
                    std::unique_lock<std::mutex>& lock;
                    bool active{true};
                    ~ConnectAttempt() {
                        if (!active)
                            return;
                        if (!lock.owns_lock())
                            lock.lock();
                        const auto found = state.servers.find(id);
                        if (found != state.servers.end()) {
                            found->second.connecting = false;
                            found->second.connecting_cancellation.reset();
                        }
                        state.changed.notify_all();
                    }
                } attempt{*this, server_id, lock};
                auto attempt_cancellation = std::make_shared<std::atomic_bool>(false);
                available_pool.connecting_cancellation = attempt_cancellation;
                available_pool.connecting = true;
                const auto cancelled = [cancellation, attempt_cancellation] {
                    return attempt_cancellation->load(std::memory_order_acquire) ||
                           (cancellation && cancellation->load(std::memory_order_acquire));
                };
                lock.unlock();
                Result<std::shared_ptr<transfer::IFileEndpoint>> opened =
                    Status{ErrorCode::io_error, L"无法创建传输专用 SFTP 连接。"};
                try {
                    opened = factory(server_id, cancelled);
                } catch (...) {}
                if (opened) {
                    try {
                        pending_connection = std::make_shared<ConnectionSlot>();
                        pending_connection->endpoint = std::move(opened).value();
                        pending_connection->last_keepalive = std::chrono::steady_clock::now();
                    } catch (...) {
                        lock.lock();
                        const auto current = servers.find(server_id);
                        if (current != servers.end()) {
                            current->second.connecting = false;
                            current->second.connecting_cancellation.reset();
                        }
                        attempt.active = false;
                        changed.notify_all();
                        // opened 仍可能持有端点，必须先解锁再让它退出作用域。
                        lock.unlock();
                        throw;
                    }
                }
                lock.lock();
                auto current = servers.find(server_id);
                if (current == servers.end()) {
                    current = servers.emplace(server_id, ServerPool{}).first;
                    current->second.waiters = 1;
                }
                current->second.connecting = false;
                current->second.connecting_cancellation.reset();
                attempt.active = false;
                if (cancelled() || stopping || current->second.closing) {
                    // 工厂即使刚成功也不能把取消后的连接发布为租约；在池锁外关闭它。
                    if (current->second.waiters != 0)
                        --current->second.waiters;
                    waiter.active = false;
                    changed.notify_all();
                    lock.unlock();
                    pending_connection.reset();
                    throw std::runtime_error("SFTP transfer lease cancelled");
                }
                if (!opened) {
                    // 网络/协议错误按 1、2、5、10、30 秒退避；认证和主机密钥错误直接
                    // 返回，不进行无意义重试或重复提示用户。
                    const ErrorCode code = opened.status().code();
                    const std::string failure_message = status_message_utf8(opened.status());
                    if (retryable_connection_error(code) &&
                        current->second.connection_failures < 5) {
                        ++current->second.connection_failures;
                        current->second.retry_after =
                            std::chrono::steady_clock::now() +
                            retry_delay(current->second.connection_failures);
                        changed.notify_all();
                        continue;
                    }
                    if (current->second.waiters != 0)
                        --current->second.waiters;
                    waiter.active = false;
                    changed.notify_all();
                    throw std::runtime_error(failure_message);
                }
                current->second.connection_failures = 0;
                current->second.retry_after = {};
                // 步骤 4：新连接先进入池，再启动维护线程并立即以 RAII 租约返回。
                // 维护线程负责 60 秒保活和 120 秒空闲回收。
                ensure_maintenance_locked();
                // 先构造租约，再提交到池。若 push_back 失败，锁外释放租约以免重入池锁。
                auto lease = lease_locked(server_id, pending_connection);
                try {
                    current->second.slots.push_back(pending_connection);
                } catch (...) {
                    pending_connection->close_on_release = true;
                    lock.unlock();
                    lease.reset();
                    lock.lock();
                    throw;
                }
                --current->second.waiters;
                waiter.active = false;
                changed.notify_all();
                return lease;
            }
            changed.wait_for(lock, 100ms);
        }
    }

    ConnectionFactory factory;
    std::mutex shutdown_mutex;
    mutable std::mutex mutex;
    std::condition_variable changed;
    bool stopping{};
    bool maintenance_running{};
    std::thread maintenance;
    std::unordered_map<std::string, ServerPool> servers;
};

TransferSessionPool::TransferSessionPool(ConnectionFactory factory)
    : state_(std::make_shared<State>(std::move(factory))) {}

TransferSessionPool::~TransferSessionPool() {
    Shutdown();
}

std::shared_ptr<transfer::IFileEndpoint>
TransferSessionPool::Acquire(const transfer::FileUri& uri,
                             std::shared_ptr<const std::atomic_bool> cancellation) {
    if (!state_) {
        throw std::runtime_error("SFTP transfer pool is unavailable");
    }
    const auto state = state_;
    return state->Acquire(uri, cancellation);
}

void TransferSessionPool::CloseServer(const std::string_view server_id) noexcept {
    if (!state_)
        return;
    std::vector<std::shared_ptr<transfer::IFileEndpoint>> close;
    {
        std::scoped_lock lock(state_->mutex);
        const auto found = state_->servers.find(std::string(server_id));
        if (found == state_->servers.end())
            return;
        found->second.closing = true;
        if (found->second.connecting_cancellation)
            found->second.connecting_cancellation->store(true, std::memory_order_release);
        for (const auto& slot : found->second.slots) {
            if (slot->leased || slot->keepalive_pending) {
                slot->close_on_release = true;
                slot->keepalive_task.cancel();
            } else if (slot->endpoint) {
                close.push_back(std::move(slot->endpoint));
            }
        }
        std::erase_if(found->second.slots, [](const auto& slot) {
            return !slot->endpoint;
        });
        if (found->second.slots.empty() && !found->second.connecting &&
            found->second.waiters == 0) {
            state_->servers.erase(found);
        }
    }
    state_->changed.notify_all();
    close.clear();
}

void TransferSessionPool::Shutdown() noexcept {
    const auto state = state_;
    if (!state)
        return;
    // 多次/并发 Shutdown 只能由一个调用方 join 维护线程；不占用连接池数据锁。
    std::scoped_lock shutdown_lock(state->shutdown_mutex);
    std::vector<std::shared_ptr<transfer::IFileEndpoint>> close;
    {
        std::scoped_lock lock(state->mutex);
        state->stopping = true;
        for (auto& [id, pool] : state->servers) {
            (void)id;
            pool.closing = true;
            if (pool.connecting_cancellation)
                pool.connecting_cancellation->store(true, std::memory_order_release);
            for (const auto& slot : pool.slots) {
                if (slot->leased || slot->keepalive_pending) {
                    slot->close_on_release = true;
                    slot->keepalive_task.cancel();
                } else if (slot->endpoint) {
                    close.push_back(std::move(slot->endpoint));
                }
            }
        }
    }
    state->changed.notify_all();
    close.clear();
    if (state->maintenance.joinable() &&
        state->maintenance.get_id() != std::this_thread::get_id()) {
        state->maintenance.join();
    }
    // 保活回执只持weak引用。停止维护后也在调用方移走闲置端点，不能让最后一个
    // 回执在Reactor线程释放State、进而同步析构自己的DedicatedOwner。
    {
        std::scoped_lock lock(state->mutex);
        for (auto pool = state->servers.begin(); pool != state->servers.end();) {
            for (const auto& slot : pool->second.slots)
                if (!slot->leased && slot->endpoint)
                    close.push_back(std::move(slot->endpoint));
            std::erase_if(pool->second.slots, [](const auto& slot) {
                return !slot->endpoint;
            });
            if (pool->second.slots.empty() && !pool->second.connecting && pool->second.waiters == 0)
                pool = state->servers.erase(pool);
            else
                ++pool;
        }
    }
    close.clear();
}

std::size_t TransferSessionPool::connection_count(const std::string_view server_id) const noexcept {
    if (!state_)
        return 0;
    std::scoped_lock lock(state_->mutex);
    const auto found = state_->servers.find(std::string(server_id));
    return found == state_->servers.end() ? 0 : found->second.slots.size();
}

std::size_t TransferSessionPool::leased_count(const std::string_view server_id) const noexcept {
    if (!state_)
        return 0;
    std::scoped_lock lock(state_->mutex);
    const auto found = state_->servers.find(std::string(server_id));
    if (found == state_->servers.end())
        return 0;
    return static_cast<std::size_t>(
        std::ranges::count_if(found->second.slots, [](const auto& slot) {
            return slot->leased;
        }));
}

#ifdef SLINK_TRANSFER_POOL_TESTS
void TransferSessionPoolTestAccess::Maintain(TransferSessionPool& pool,
                                             std::chrono::seconds advance) {
    std::unique_lock lock(pool.state_->mutex);
    if (!pool.state_->stopping)
        pool.state_->maintenance_pass(lock, std::chrono::steady_clock::now() + advance);
}
#endif

} // namespace SLink::app
