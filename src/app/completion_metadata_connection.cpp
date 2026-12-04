// 补全专用元数据通道：既不借用终端的 SSH 发送门，也不与文件浏览/传输争用会话。
#include "app/completion_validation_service.hpp"

#include "ssh/async_dns.hpp"
#include "ssh/session.hpp"
#include "transfer/sftp_endpoint.hpp"

#include <Windows.h>
#include <libssh2.h>
#include <libssh2_sftp.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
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
            protocol_code == LIBSSH2_FX_PERMISSION_DENIED ||
            protocol_code == LIBSSH2_FX_NOT_A_DIRECTORY || protocol_code == LIBSSH2_FX_LINK_LOOP);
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

// 认证材料只在原生连接 owner 上短暂展开；上层调度器不接触任何明文凭据。
Status AuthenticateMetadata(ssh::SshSession& session,
                            const storage::ServerProfile& profile,
                            FileSessionAuthentication& authentication,
                            std::chrono::milliseconds timeout = std::chrono::seconds(15),
                            ssh::OperationCancelled cancelled = {}) {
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
                return session.authenticate(ssh::AgentAuth{profile.username}, timeout, cancelled);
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
    // 在创建任何 socket 前完成可能分配的配置副本；接管句柄的参数求值只做 noexcept move。
    auto adopted_config = config;
    // DNS 与所有 TCP 候选共用截止时间；解析使用 Win32 异步取消，不遗留自建解析线程。
    const auto deadline = Clock::now() + config.connect_timeout;
    auto addresses = ssh::ResolveSocketAddresses(config.host, config.port, deadline, stopped);
    if (!addresses)
        return addresses.status();
    for (const auto& address : addresses.value()) {
        if (stopped() || Clock::now() >= deadline)
            break;
        struct SocketGuard {
            SOCKET socket{INVALID_SOCKET};
            ~SocketGuard() {
                if (socket != INVALID_SOCKET)
                    closesocket(socket);
            }
        } candidate{socket(address.family, address.socket_type, address.protocol)};
        if (candidate.socket == INVALID_SOCKET)
            continue;
        u_long nonblocking = 1;
        if (ioctlsocket(candidate.socket, FIONBIO, &nonblocking) != 0)
            continue;
        const auto connected =
            ::connect(candidate.socket, address.native_address(), address.address_length);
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
            static_cast<std::uintptr_t>(native_socket), true, std::move(adopted_config));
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
                if (auto status = AuthenticateMetadata(*session,
                                                       identity.profile,
                                                       *material,
                                                       config.io_timeout,
                                                       [token, cancellation] {
                                                           return token.is_cancelled() ||
                                                                  IsCancelled(cancellation);
                                                       });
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
        // 本门面也可被直接调用；非法目标必须在排队/网络调用之前拒绝，不污染健康连接。
        if (std::ranges::any_of(targets, [](const auto& target) {
                return !target.valid();
            }))
            return Status{ErrorCode::invalid_argument, L"补全校验目标无效。"};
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
                        const auto& target = targets[index];
                        using Requirement = terminal::CompletionPathRequirement;
                        if (target.requirement != Requirement::Existing) {
                            // 创建目标只读取元数据。先 lstat 区分“确实缺失”与悬空链接，
                            // 不能因为 realpath 的失败便把已有坏链接误判为可创建目录。
                            std::string candidate = target.path;
                            while (candidate.size() > 1 && candidate.back() == '/')
                                candidate.pop_back();
                            bool checking_target = true;
                            for (unsigned depth = 0; depth < 64; ++depth) {
                                if (interrupted()) {
                                    (void)session->abandon();
                                    return IsCancelled(cancellation) ? Cancelled() : Unavailable();
                                }
                                bool missing = false;
                                try {
                                    (void)state->adapter->stat(candidate);
                                } catch (const transfer::SftpOperationError& error) {
                                    missing = error.native_code() == LIBSSH2_ERROR_SFTP_PROTOCOL &&
                                              (error.protocol_code() == LIBSSH2_FX_NO_SUCH_FILE ||
                                               error.protocol_code() == LIBSSH2_FX_NO_SUCH_PATH);
                                    if (!missing)
                                        throw;
                                }
                                if (!missing) {
                                    const auto resolved = state->adapter->realpath(candidate);
                                    if (!ValidPath(resolved))
                                        break;
                                    const auto kind = state->adapter->stat(resolved).kind;
                                    valid[index] = checking_target
                                                       ? kind == target.expected_kind ||
                                                             (target.allow_directory &&
                                                              kind == transfer::FileKind::Directory)
                                                       : kind == transfer::FileKind::Directory;
                                    break;
                                }
                                if ((!checking_target &&
                                     target.requirement == Requirement::ParentDirectory) ||
                                    candidate == "/")
                                    break;
                                const auto slash = candidate.rfind('/');
                                if (slash == std::string::npos)
                                    break;
                                candidate.resize(slash == 0 ? 1 : slash);
                                while (candidate.size() > 1 && candidate.back() == '/')
                                    candidate.pop_back();
                                checking_target = false;
                            }
                            continue;
                        }
                        // realpath 跟随符号链接，避免把链接自身或 /proc 目录误当成可执行文件。
                        const auto resolved = state->adapter->realpath(target.path);
                        if (!ValidPath(resolved))
                            continue;
                        if (interrupted()) {
                            (void)session->abandon();
                            return IsCancelled(cancellation) ? Cancelled() : Unavailable();
                        }
                        const auto kind = state->adapter->stat(resolved).kind;
                        valid[index] =
                            kind == target.expected_kind ||
                            (target.expected_kind == transfer::FileKind::Regular &&
                             target.allow_directory && kind == transfer::FileKind::Directory);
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

bool CompletionValidationIdentity::valid() const noexcept {
    return !profile.id.empty() && !profile.host.empty() && profile.port != 0 &&
           !profile.username.empty() && context.server_id == profile.id &&
           context.username == profile.username && !context.target_identity.empty() &&
           context.target_identity.size() <= 4096;
}

bool CompletionValidationTarget::valid() const noexcept {
    using Requirement = terminal::CompletionPathRequirement;
    return ValidPath(path) &&
           (expected_kind == transfer::FileKind::Regular ||
            expected_kind == transfer::FileKind::Directory) &&
           (requirement == Requirement::Existing || requirement == Requirement::ParentDirectory ||
            requirement == Requirement::ExistingAncestor);
}

Result<std::unique_ptr<ICompletionMetadataConnection>>
OpenCompletionMetadataConnection(CompletionValidationIdentity identity,
                                 FileSessionAuthentication authentication,
                                 std::filesystem::path known_hosts,
                                 const CompletionValidationCancellation& cancellation) {
    AuthenticationCleanup cleanup{authentication};
    if (!identity.valid() || known_hosts.empty() || !known_hosts.is_absolute())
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

} // namespace SLink::app
