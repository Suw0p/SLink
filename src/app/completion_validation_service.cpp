// 补全专用元数据通道：既不借用终端的 SSH 发送门，也不与文件浏览/传输争用会话。
#include "app/completion_validation_service.hpp"

#include "ssh/session.hpp"
#include "transfer/sftp_endpoint.hpp"

#include <Windows.h>
#include <libssh2.h>
#include <libssh2_sftp.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <deque>
#include <future>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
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

constexpr bool IsExpectedMetadataRejection(int native_code, unsigned long protocol_code) noexcept {
    // 协议状态可能残留自上一次应答，只有本次明确的 SFTP 协议错误才能作业务否定。
    return native_code == LIBSSH2_ERROR_SFTP_PROTOCOL &&
           (protocol_code == LIBSSH2_FX_NO_SUCH_FILE || protocol_code == LIBSSH2_FX_NO_SUCH_PATH ||
            protocol_code == LIBSSH2_FX_PERMISSION_DENIED);
}

void Wipe(std::string& value) noexcept {
    if (!value.empty()) {
        SecureZeroMemory(value.data(), value.size());
        value.clear();
    }
}

void ClearAuthentication(FileSessionAuthentication& authentication) noexcept {
    std::visit(
        [](auto& value) noexcept {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, FilePasswordAuthentication>) {
                value.password.clear();
            } else if constexpr (std::is_same_v<T, FilePrivateKeyAuthentication>) {
                value.public_key.clear();
                value.private_key.clear();
                value.passphrase.clear();
            } else if constexpr (std::is_same_v<T, FileKeyboardInteractiveAuthentication>) {
                value.respond = {};
            }
        },
        authentication);
}

struct AuthenticationCleanup {
    FileSessionAuthentication& authentication;
    ~AuthenticationCleanup() {
        ClearAuthentication(authentication);
    }
};

void AssignPlain(std::string& destination, const storage::SecureBuffer& buffer) {
    // 直接赋值到已受Guard保护的最终对象，避免短密码经move留下SSO临时副本。
    if (buffer.empty())
        destination.clear();
    else
        destination.assign(reinterpret_cast<const char*>(buffer.bytes().data()),
                           buffer.bytes().size());
}

Status AuthenticateMetadata(ssh::SshSession& session,
                            const storage::ServerProfile& profile,
                            FileSessionAuthentication& authentication) {
    return std::visit(
        [&](auto& value) -> Status {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, FilePasswordAuthentication>) {
                ssh::PasswordAuth request;
                struct Guard {
                    ssh::PasswordAuth& value;
                    ~Guard() {
                        Wipe(value.password);
                    }
                } guard{request};
                request.username = profile.username;
                AssignPlain(request.password, value.password);
                return session.authenticate(request);
            } else if constexpr (std::is_same_v<T, FilePrivateKeyAuthentication>) {
                ssh::PrivateKeyAuth request;
                struct Guard {
                    ssh::PrivateKeyAuth& value;
                    ~Guard() {
                        Wipe(value.public_key);
                        Wipe(value.private_key);
                        Wipe(value.passphrase);
                    }
                } guard{request};
                // 先建立擦除守卫，再逐项分配；后续口令分配失败也会擦除已生成的私钥副本。
                request.username = profile.username;
                AssignPlain(request.public_key, value.public_key);
                AssignPlain(request.private_key, value.private_key);
                AssignPlain(request.passphrase, value.passphrase);
                return session.authenticate(request);
            } else if constexpr (std::is_same_v<T, FileAgentAuthentication>) {
                return session.authenticate(ssh::AgentAuth{profile.username});
            } else {
                // 自动补全不消费 OTP，也不会因为键盘交互回调而弹出新认证窗口。
                return {ErrorCode::unsupported, L"补全校验不支持交互式认证。"};
            }
        },
        authentication);
}

bool ValidPath(std::string_view path) noexcept {
    return !path.empty() && path.front() == '/' && path.size() <= 32768 &&
           std::none_of(path.begin(), path.end(), [](unsigned char ch) {
               return ch < 0x20 || ch == 0x7f;
           });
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

bool ValidIdentity(const CompletionValidationIdentity& identity) noexcept {
    return !identity.profile.id.empty() && !identity.profile.host.empty() &&
           identity.profile.port != 0 && !identity.profile.username.empty() &&
           identity.context.server_id == identity.profile.id &&
           identity.context.username == identity.profile.username &&
           !identity.context.target_identity.empty() &&
           identity.context.target_identity.size() <= 4096;
}

Result<std::shared_ptr<ssh::SshSession>>
ConnectMetadataSession(const ssh::SessionConfig& config,
                       ssh::NetworkReactor& reactor,
                       const ssh::CancellationToken& token,
                       const CompletionValidationCancellation& cancellation) {
    const auto stopped = [&] {
        return token.is_cancelled() || IsCancelled(cancellation);
    };
    if (stopped())
        return Cancelled();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* addresses{};
    const auto service = std::to_string(config.port);
    // DNS 沿用系统解析；TCP 候选共用一个截止时间，每 50ms 检查服务取消，不逐地址等满。
    const auto deadline = Clock::now() + config.connect_timeout;
    if (getaddrinfo(config.host.c_str(), service.c_str(), &hints, &addresses) != 0)
        return stopped() ? Cancelled()
                         : Status{ErrorCode::network_error, L"补全连接无法解析服务器地址。"};
    struct AddressGuard {
        addrinfo* addresses{};
        ~AddressGuard() {
            freeaddrinfo(addresses);
        }
    } address_guard{addresses};
    for (auto* address = addresses; address && !stopped() && Clock::now() < deadline;
         address = address->ai_next) {
        struct SocketGuard {
            SOCKET socket{INVALID_SOCKET};
            ~SocketGuard() {
                if (socket != INVALID_SOCKET)
                    closesocket(socket);
            }
        } candidate{socket(address->ai_family, address->ai_socktype, address->ai_protocol)};
        if (candidate.socket == INVALID_SOCKET)
            continue;
        u_long nonblocking = 1;
        if (ioctlsocket(candidate.socket, FIONBIO, &nonblocking) != 0)
            continue;
        const auto connected =
            ::connect(candidate.socket, address->ai_addr, static_cast<int>(address->ai_addrlen));
        bool ready = connected == 0;
        const auto error = ready ? 0 : WSAGetLastError();
        if (!ready && error != WSAEWOULDBLOCK && error != WSAEINPROGRESS && error != WSAEALREADY)
            continue;
        while (!ready && !stopped() && Clock::now() < deadline) {
            const auto remaining =
                std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (remaining <= 0ms)
                break;
            ready = reactor.wait_socket(static_cast<std::uintptr_t>(candidate.socket),
                                        ssh::WaitDirection::write,
                                        (std::min)(remaining, 50ms),
                                        token);
        }
        if (stopped())
            return Cancelled();
        if (!ready)
            continue;
        int socket_error{};
        int length = sizeof(socket_error);
        if (getsockopt(candidate.socket,
                       SOL_SOCKET,
                       SO_ERROR,
                       reinterpret_cast<char*>(&socket_error),
                       &length) != 0 ||
            socket_error != 0)
            continue;
        // adopt_connected_socket 接管成功/失败均负责句柄；本地 guard 不得重复关闭。
        const auto native_socket = std::exchange(candidate.socket, INVALID_SOCKET);
        return ssh::SshSession::adopt_connected_socket(
            static_cast<std::uintptr_t>(native_socket), true, config);
    }
    return stopped() ? Cancelled()
                     : Status{ErrorCode::network_error, L"补全连接 TCP 建连已超时或失败。"};
}

// 同步门面只供服务后台线程调用；实际 Session、Adapter 始终属于独立 Reactor。
class NativeMetadataConnection final : public ICompletionMetadataConnection {
public:
    struct State {
        std::mutex mutex;
        std::condition_variable available;
        std::deque<std::function<void(const ssh::CancellationToken&)>> commands;
        bool stopping{};
        std::shared_ptr<ssh::SshSession> session;
        std::shared_ptr<transfer::ISftpAdapter> adapter;
        std::string home;
    };

    NativeMetadataConnection()
        : reactor_(std::make_shared<ssh::NetworkReactor>(
              std::make_shared<ssh::FunctionUiDispatcher>([](std::function<void()>) {}))),
          state_(std::make_shared<State>()) {}

    ~NativeMetadataConnection() override {
        // 关闭不再临时分配 packaged_task 或向 Reactor 投递；内存紧张时也由原 owner 收尾。
        {
            std::scoped_lock lock(state_->mutex);
            state_->stopping = true;
        }
        owner_task_.cancel();
        state_->available.notify_all();
        reactor_->shutdown();
    }

    template <typename Function>
    auto Invoke(Function function)
        -> std::invoke_result_t<Function, const ssh::CancellationToken&> {
        using Value = std::invoke_result_t<Function, const ssh::CancellationToken&>;
        auto work = std::make_shared<std::packaged_task<Value(const ssh::CancellationToken&)>>(
            std::move(function));
        auto result = work->get_future();
        EnsureOwnerTask();
        {
            std::scoped_lock lock(state_->mutex);
            if (state_->stopping)
                throw std::runtime_error("Completion metadata connection is closed");
            state_->commands.emplace_back([work](const ssh::CancellationToken& cancellation) {
                (*work)(cancellation);
            });
        }
        state_->available.notify_one();
        // 队列关闭会在 owner 线程销毁未执行任务，future 得到 broken_promise 而不会挂住。
        work.reset();
        return result.get();
    }

    const std::string& verified_home() const noexcept override {
        return state_->home;
    }

    Status Open(const CompletionValidationIdentity& identity,
                FileSessionAuthentication authentication,
                const std::filesystem::path& known_hosts,
                const CompletionValidationCancellation& cancellation) {
        auto material = std::make_shared<FileSessionAuthentication>(std::move(authentication));
        return Invoke(
            [state = state_, reactor = reactor_, identity, material, known_hosts, cancellation](
                const ssh::CancellationToken& token) -> Status {
                AuthenticationCleanup clear{*material};
                if (token.is_cancelled() || IsCancelled(cancellation))
                    return Cancelled();
                ssh::SessionConfig config;
                config.host = identity.profile.host;
                config.port = identity.profile.port;
                auto connected = ConnectMetadataSession(config, *reactor, token, cancellation);
                if (!connected)
                    return connected.status();
                state->session = std::move(connected).value();
                const auto session = state->session;
                const auto deadline = Clock::now() + config.io_timeout;
                if (auto bound = InstallWaiter(session, reactor, token, cancellation, deadline);
                    !bound)
                    return bound;
                while (!session->handshake_complete()) {
                    if (token.is_cancelled() || IsCancelled(cancellation))
                        return Cancelled();
                    if (Clock::now() >= deadline)
                        return Status{ErrorCode::network_error, L"补全连接握手超时。"};
                    auto progress = session->advance_handshake();
                    if (!progress)
                        return progress.status();
                    if (progress.value().state == ssh::AsyncState::would_block) {
                        (void)reactor->wait_socket(
                            session->native_socket(), progress.value().wait_for, 50ms, token);
                    }
                }
                auto inspected = session->inspect_known_host(known_hosts);
                if (!inspected)
                    return inspected.status();
                const auto expected =
                    identity.profile.host + ':' + std::to_string(identity.profile.port) + '/' +
                    inspected.value().algorithm + '/' + inspected.value().sha256_fingerprint;
                if (inspected.value().state != ssh::HostKeyState::matched ||
                    expected != identity.context.target_identity) {
                    return {ErrorCode::host_key_rejected, L"补全连接身份与终端不一致。"};
                }
                if (auto bound = InstallWaiter(
                        session, reactor, token, cancellation, Clock::now() + config.io_timeout);
                    !bound)
                    return bound;
                if (auto status = AuthenticateMetadata(*session, identity.profile, *material);
                    !status)
                    return status;
                ClearAuthentication(*material);
                if (token.is_cancelled() || IsCancelled(cancellation))
                    return Cancelled();
                auto adapter = session->create_sftp_adapter(identity.profile.id);
                if (!adapter)
                    return adapter.status();
                state->adapter = std::move(adapter).value();
                try {
                    state->home = state->adapter->realpath(".");
                    if (!ValidPath(state->home) ||
                        state->adapter->stat(state->home).kind != transfer::FileKind::Directory)
                        return Unavailable();
                } catch (...) {
                    return Unavailable();
                }
                return Status::ok();
            });
    }

    Result<std::vector<bool>>
    Validate(std::span<const CompletionValidationTarget> targets,
             const Clock::time_point deadline,
             const CompletionValidationCancellation& cancellation) override {
        std::vector<CompletionValidationTarget> copy(targets.begin(), targets.end());
        return Invoke(
            [state = state_, reactor = reactor_, targets = std::move(copy), deadline, cancellation](
                const ssh::CancellationToken& token) -> Result<std::vector<bool>> {
                if (!state->session || !state->adapter)
                    return Unavailable();
                const auto session = state->session;
                const auto interrupted = [&] {
                    return token.is_cancelled() || IsCancelled(cancellation) ||
                           Clock::now() >= deadline;
                };
                if (auto bound = InstallWaiter(session, reactor, token, cancellation, deadline);
                    !bound)
                    return bound;
                std::vector<bool> valid(targets.size(), false);
                for (std::size_t index = 0; index < targets.size(); ++index) {
                    if (interrupted()) {
                        (void)session->abandon();
                        return IsCancelled(cancellation) ? Cancelled() : Unavailable();
                    }
                    try {
                        // realpath 跟随符号链接，避免把链接自身或 /proc 目录误当成可执行文件。
                        const auto resolved = state->adapter->realpath(targets[index].path);
                        if (!ValidPath(resolved))
                            continue;
                        if (interrupted()) {
                            (void)session->abandon();
                            return IsCancelled(cancellation) ? Cancelled() : Unavailable();
                        }
                        const auto kind = state->adapter->stat(resolved).kind;
                        valid[index] =
                            kind == targets[index].expected_kind ||
                            (targets[index].expected_kind == transfer::FileKind::Regular &&
                             targets[index].allow_directory &&
                             kind == transfer::FileKind::Directory);
                    } catch (const transfer::SftpOperationError& error) {
                        if (!interrupted() && IsExpectedMetadataRejection(error.native_code(),
                                                                          error.protocol_code())) {
                            valid[index] = false;
                            continue;
                        }
                        // 网络/协议损坏及取消绝不能伪装成“文件不存在”，否则坏连接会被池复用。
                        (void)session->abandon();
                        return token.is_cancelled() || IsCancelled(cancellation) ? Cancelled()
                                                                                 : Unavailable();
                    } catch (...) {
                        (void)session->abandon();
                        return token.is_cancelled() || IsCancelled(cancellation) ? Cancelled()
                                                                                 : Unavailable();
                    }
                }
                if (interrupted()) {
                    (void)session->abandon();
                    return IsCancelled(cancellation) ? Cancelled() : Unavailable();
                }
                return valid;
            });
    }

private:
    friend struct NativeMetadataConnectionTestAccess;

    void EnsureOwnerTask() {
        if (owner_task_.valid())
            return;
        owner_task_ = reactor_->submit([state = state_](const ssh::CancellationToken& token) {
            struct OwnerCleanup {
                State& state;
                ~OwnerCleanup() {
                    // 父会话先物理销毁，SFTP wrapper 析构就不会重入半途协议状态。
                    if (state.session) {
                        try {
                            (void)state.session->abandon();
                        } catch (...) {
                            OutputDebugStringW(L"SLink: completion native finalization failed.\n");
                        }
                    }
                    state.adapter.reset();
                    state.session.reset();
                    Wipe(state.home);
                }
            } cleanup{*state};
            for (;;) {
                std::function<void(const ssh::CancellationToken&)> command;
                {
                    std::unique_lock lock(state->mutex);
                    state->available.wait(lock, [&] {
                        return state->stopping || token.is_cancelled() || !state->commands.empty();
                    });
                    if (state->stopping || token.is_cancelled()) {
                        state->commands.clear();
                        break;
                    }
                    command = std::move(state->commands.front());
                    state->commands.pop_front();
                }
                command(token); // packaged_task 自行保存异常，不跨 owner 生命周期任务传播。
            }
            return Status::ok();
        });
    }

    static Status InstallWaiter(const std::shared_ptr<ssh::SshSession>& session,
                                const std::shared_ptr<ssh::NetworkReactor>& reactor,
                                const ssh::CancellationToken& token,
                                CompletionValidationCancellation cancellation,
                                const Clock::time_point deadline) {
        const std::weak_ptr weak_session = session;
        const std::weak_ptr weak_reactor = reactor;
        return session->set_socket_waiter(
            [weak_session, weak_reactor, token, cancellation = std::move(cancellation), deadline](
                ssh::WaitDirection direction, std::chrono::milliseconds timeout) {
                const auto active_session = weak_session.lock();
                const auto active_reactor = weak_reactor.lock();
                if (!active_session || !active_reactor)
                    return false;
                const auto wait_end = (std::min)(deadline, Clock::now() + timeout);
                while (!token.is_cancelled() && !IsCancelled(cancellation)) {
                    const auto now = Clock::now();
                    if (now >= wait_end)
                        return false;
                    const auto remaining =
                        std::chrono::ceil<std::chrono::milliseconds>(wait_end - now);
                    if (active_reactor->wait_socket(active_session->native_socket(),
                                                    direction,
                                                    (std::min)(remaining, 50ms),
                                                    token))
                        return true;
                }
                return false;
            });
    }

    std::shared_ptr<ssh::NetworkReactor> reactor_;
    std::shared_ptr<State> state_;
    ssh::ReactorTaskHandle owner_task_;
};

} // namespace

Result<std::unique_ptr<ICompletionMetadataConnection>>
OpenCompletionMetadataConnection(CompletionValidationIdentity identity,
                                 FileSessionAuthentication authentication,
                                 std::filesystem::path known_hosts,
                                 const CompletionValidationCancellation& cancellation) {
    AuthenticationCleanup cleanup{authentication};
    if (!ValidIdentity(identity) || known_hosts.empty() || !known_hosts.is_absolute())
        return Status{ErrorCode::invalid_argument, L"补全连接缺少可信身份。"};
    if (IsCancelled(cancellation))
        return Cancelled();
    try {
        auto connection = std::make_unique<NativeMetadataConnection>();
        auto status =
            connection->Open(identity, std::move(authentication), known_hosts, cancellation);
        if (!status)
            return status;
        return std::unique_ptr<ICompletionMetadataConnection>(std::move(connection));
    } catch (...) {
        return Unavailable();
    }
}

struct CompletionValidationService::Impl {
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
        std::string key;
        std::string server_id;
        bool busy{};
        bool invalidated{};
        std::shared_ptr<std::atomic_bool> active_cancellation;
        Clock::time_point last_used{Clock::now()};
        std::unique_ptr<ICompletionMetadataConnection> connection;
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
        std::shared_ptr<ssh::IUiDispatcher> dispatcher;
        Factory factory;
        Options options;
        std::deque<std::shared_ptr<RequestState>> pending;
        std::unordered_map<std::uint64_t, Latest> latest;
        std::unordered_map<std::uint64_t, Client> clients;
        std::unordered_map<std::string, std::shared_ptr<Slot>> slots;
        std::unordered_map<std::string, Clock::time_point> cooldown;
        std::unordered_set<std::string> retiring_keys;
    };

    std::shared_ptr<State> state;
    std::mutex workers_mutex;
    std::mutex shutdown_mutex;
    std::vector<std::thread> workers;

    // 仅由后台线程调用。Slot还可能被刚完成的工作线程短暂持有，不能以shared_ptr
    // 从map消失代替连接物理关闭，否则回收计数先下降会瞬时突破四条上限。
    static void DestroyRetiredSlots(std::vector<std::shared_ptr<Slot>>& retired) {
        for (auto& slot : retired)
            slot->connection.reset();
    }

    static void ReleaseClient(State& state, std::uint64_t pane) noexcept {
        const auto found = state.clients.find(pane);
        if (found == state.clients.end())
            return;
        const auto& key = found->second.key;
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
        state.clients.erase(found);
    }

    Impl(std::shared_ptr<ssh::IUiDispatcher> dispatcher, Factory factory, Options options)
        : state(std::make_shared<State>()) {
        if (!dispatcher || !factory || options.maximum_connections == 0 ||
            options.maximum_connections > 4 || options.idle_timeout <= 0ms ||
            options.failure_cooldown < 0ms || options.query_timeout <= 0ms)
            throw std::invalid_argument("Invalid completion validation service options");
        state->dispatcher = std::move(dispatcher);
        state->factory = std::move(factory);
        state->options = options;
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

    static void WorkerLoop(const std::shared_ptr<State>& state) {
        while (true) {
            std::shared_ptr<RequestState> request;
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
                            retired.push_back(std::move(it->second));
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
                        auto candidate = std::move(state->pending.front());
                        state->pending.pop_front();
                        if (candidate->stale->load(std::memory_order_acquire) ||
                            IsCancelled(candidate->cancellation)) {
                            discarded_requests.push_back(std::move(candidate));
                            continue;
                        }
                        if (state->retiring_keys.contains(candidate->key)) {
                            state->pending.push_back(std::move(candidate));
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
                                    retired.push_back(std::move(oldest->second));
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
                        state->pending.push_back(std::move(candidate));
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
                            auto idle_deadline = Clock::time_point::max();
                            for (const auto& [key, waiting] : state->slots) {
                                (void)key;
                                if (!waiting->busy)
                                    idle_deadline = (std::min)(idle_deadline,
                                                               waiting->last_used +
                                                                   state->options.idle_timeout);
                            }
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
                        auto checked =
                            slot->connection->Validate(request->targets,
                                                       Clock::now() + state->options.query_timeout,
                                                       request->cancellation);
                        if (checked && checked.value().size() == request->targets.size()) {
                            result.valid = std::move(checked).value();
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
                                coalesced.push_back(std::move(*it));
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
        }
    }

    static void Worker(const std::shared_ptr<State>& state) noexcept {
        try {
            WorkerLoop(state);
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
    }

    void StartWorkers() {
        std::scoped_lock lock(workers_mutex);
        if (!workers.empty())
            return;
        {
            std::scoped_lock state_lock(state->mutex);
            if (state->stopping)
                return;
        }
        try {
            for (std::size_t index = 0; index < state->options.maximum_connections; ++index)
                workers.emplace_back([shared = state] {
                    Worker(shared);
                });
        } catch (...) {
            // 至少一条已启动线程仍可处理所有请求；完全无工作线程时由 Request 返回 false。
        }
    }

    void Shutdown() noexcept {
        std::scoped_lock shutdown_lock(shutdown_mutex);
        std::deque<std::shared_ptr<RequestState>> discarded_requests;
        std::vector<std::thread> joining;
        {
            std::scoped_lock workers_lock(workers_mutex);
            {
                std::scoped_lock lock(state->mutex);
                state->stopping = true;
                for (const auto& [key, slot] : state->slots) {
                    (void)key;
                    if (slot->active_cancellation)
                        slot->active_cancellation->store(true, std::memory_order_release);
                }
                discarded_requests.swap(state->pending);
                state->latest.clear();
                state->clients.clear();
            }
            joining.swap(workers);
        }
        state->changed.notify_all();
        // 捕获析构可调用Cancel/Request；join也不能持workers_mutex，否则工作线程
        // 在释放过期请求时重入Request会与退出线程互相等待。
        discarded_requests.clear();
        for (auto& worker : joining)
            if (worker.joinable())
                worker.join();
        std::unordered_map<std::string, std::shared_ptr<Slot>> retired;
        {
            std::scoped_lock lock(state->mutex);
            retired.swap(state->slots);
            state->cooldown.clear();
            state->retiring_keys.clear();
        }
    }
};

CompletionValidationService::CompletionValidationService(
    std::shared_ptr<ssh::IUiDispatcher> dispatcher, Factory factory)
    : CompletionValidationService(std::move(dispatcher), std::move(factory), Options{}) {}

CompletionValidationService::CompletionValidationService(
    std::shared_ptr<ssh::IUiDispatcher> dispatcher, Factory factory, Options options)
    : impl_(std::make_unique<Impl>(std::move(dispatcher), std::move(factory), options)) {}

CompletionValidationService::~CompletionValidationService() {
    Shutdown();
}

bool CompletionValidationService::Request(std::uint64_t pane_id,
                                          CompletionValidationIdentity identity,
                                          std::vector<CompletionValidationTarget> targets,
                                          Completion completion) {
    if (pane_id == 0 || !completion || !ValidIdentity(identity) || targets.size() > 5 ||
        std::ranges::any_of(targets, [](const auto& target) {
            return !ValidPath(target.path) ||
                   (target.expected_kind != transfer::FileKind::Regular &&
                    target.expected_kind != transfer::FileKind::Directory);
        }))
        return false;
    impl_->StartWorkers();
    {
        std::scoped_lock worker_lock(impl_->workers_mutex);
        if (impl_->workers.empty())
            return false;
    }
    auto request = std::make_shared<Impl::RequestState>();
    request->pane = pane_id;
    request->key = IdentityKey(identity);
    request->identity = std::move(identity);
    request->targets = std::move(targets);
    request->completion = std::move(completion);
    const auto state = impl_->state;
    std::vector<std::shared_ptr<Impl::RequestState>> discarded_requests;
    {
        std::scoped_lock lock(state->mutex);
        if (state->stopping)
            return false;
        for (auto it = state->pending.begin(); it != state->pending.end();) {
            if ((*it)->stale->load(std::memory_order_acquire) || IsCancelled((*it)->cancellation)) {
                discarded_requests.push_back(std::move(*it));
                it = state->pending.erase(it);
            } else
                ++it;
        }
        if (state->pending.size() >= 256)
            return false;
        request->id = ++state->serial;
        const auto found = state->latest.find(pane_id);
        if (found != state->latest.end())
            found->second.stale->store(true, std::memory_order_release);
        const auto client = state->clients.find(pane_id);
        if (client != state->clients.end() && client->second.key != request->key)
            Impl::ReleaseClient(*state, pane_id);
        state->clients.insert_or_assign(pane_id,
                                        Impl::Client{request->key, request->identity.profile.id});
        state->latest[pane_id] = Impl::Latest{request->id, request->stale, request->cancellation};
        state->pending.push_back(std::move(request));
    }
    state->changed.notify_all();
    return true;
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
