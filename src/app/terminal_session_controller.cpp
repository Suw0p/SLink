// SSH 终端会话实现：每个终端窗格建立独立 Reactor、SSH Session 和 Shell Channel，
// 输入、输出、保活及防抖后的 PTY resize 均在会话线程处理。
#include "app/terminal_session_controller.hpp"

#include "app/local_terminal_session.hpp"
#include "core/perf_trace.hpp"
#include "ssh/session.hpp"
#include "ssh/terminal_ssh_backend.hpp"
#include "storage/crash_reporter.h"
#include "terminal/cached_path_completion.hpp"
#include "terminal/command_catalog.hpp"
#include "terminal/command_history.hpp"
#include "terminal/terminal_input_queue.hpp"
#include "ui/terminal_control.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <ws2tcpip.h>

namespace SLink::app {
namespace {

constexpr std::size_t kMinimumPtyRows = 2;
constexpr std::size_t kMinimumPtyColumns = 8;
constexpr auto kKeepaliveInterval = std::chrono::seconds(60);
constexpr std::size_t kMaximumQueuedInput = 1U * 1024U * 1024U;

// 对实际传给 SSH 的 string 擦除，不依赖另一个已被复制的中间字符串。
struct SecretTextGuard {
    std::string& text;
    ~SecretTextGuard() {
        if (!text.empty())
            SecureZeroMemory(text.data(), text.size());
    }
};

struct HistoryCandidateSuffix {
    storage::SensitiveDataLease sensitive;
    std::wstring text;
    explicit HistoryCandidateSuffix(std::wstring_view value) : text(value) {}
    ~HistoryCandidateSuffix() {
        if (!text.empty())
            SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
    }
};

struct HistorySuggestionReply {
    storage::SensitiveDataLease sensitive;
    storage::StorageResult<std::vector<terminal::CommandHistoryItem>> result;
    explicit HistorySuggestionReply(
        storage::StorageResult<std::vector<terminal::CommandHistoryItem>> value)
        : result(std::move(value)) {}
    ~HistorySuggestionReply() {
        if (result) {
            for (auto& item : result.value()) {
                SecureZeroMemory(item.command.data(), item.command.size());
                SecureZeroMemory(item.cwd.data(), item.cwd.size());
            }
        }
    }
};

struct HistoryResultGuard {
    storage::StorageResult<std::vector<terminal::CommandHistoryItem>>& result;
    ~HistoryResultGuard() {
        if (result)
            for (auto& item : result.value()) {
                SecureZeroMemory(item.command.data(), item.command.size());
                SecureZeroMemory(item.cwd.data(), item.cwd.size());
            }
    }
};

struct SecretWideTextGuard {
    std::wstring& text;
    ~SecretWideTextGuard() {
        if (!text.empty())
            SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
    }
};

struct CommandCandidatesGuard {
    std::vector<std::string>& commands;
    ~CommandCandidatesGuard() {
        for (auto& command : commands)
            if (!command.empty())
                SecureZeroMemory(command.data(), command.size());
    }
};

enum class PaneConnectionState {
    Connecting,
    Connected,
    DisconnectedReconnectable,
    Reconnecting,
    FailedNonRetryable,
    Closing,
};

std::wstring Utf8ToWide(std::string_view input) {
    if (input.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring(input.begin(), input.end());
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8,
                        MB_ERR_INVALID_CHARS,
                        input.data(),
                        static_cast<int>(input.size()),
                        result.data(),
                        length);
    return result;
}

std::string WideToUtf8(std::wstring_view input) {
    if (input.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(CP_UTF8,
                                           WC_ERR_INVALID_CHARS,
                                           input.data(),
                                           static_cast<int>(input.size()),
                                           nullptr,
                                           0,
                                           nullptr,
                                           nullptr);
    if (length <= 0) {
        return "Unknown error";
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        input.data(),
                        static_cast<int>(input.size()),
                        result.data(),
                        length,
                        nullptr,
                        nullptr);
    return result;
}

void FeedStatus(ui::TerminalControl* terminal, std::wstring_view text, bool error = false) {
    if (!terminal) {
        return;
    }
    std::string line = error ? "\r\n\x1b[31m" : "\r\n\x1b[36m";
    line += WideToUtf8(text);
    line += "\x1b[0m\r\n";
    terminal->FeedUtf8(line);
}

struct HostKeyDecision {
    std::mutex mutex;
    std::condition_variable changed;
    bool ready{};
    bool approved{};
};

struct PaneSession {
    PaneSession(ui::TerminalControl* value, storage::ServerProfile server_profile)
        : terminal(value), profile(std::move(server_profile)) {}

    ui::TerminalControl* terminal{};
    storage::ServerProfile profile;
    std::atomic<PaneConnectionState> state{PaneConnectionState::Connecting};
    std::atomic_bool close_requested{};
    std::uint64_t generation{};
    // 数组下标、窗口地址和连接代次都可能重用；每个标签另有不可复用的弱生命周期。
    std::shared_ptr<int> lifetime{std::make_shared<int>(0)};
    terminal::HistoryContext history_context;
    bool history_revoked{};
    bool history_query_pending{};
    std::weak_ptr<int> history_query_lifetime;
    std::uint64_t history_query_serial{};
    std::mutex command_mutex;
    std::shared_ptr<terminal::TerminalInputQueue> input{
        std::make_shared<terminal::TerminalInputQueue>(kMaximumQueuedInput)};
    std::optional<std::pair<std::uint32_t, std::uint32_t>> resize;
    std::unique_ptr<ssh::NetworkReactor> reactor;
    ssh::ReactorTaskHandle task;
};

bool IsNonRetryable(const Status& status) {
    return status.code() == ErrorCode::authentication_failed ||
           status.code() == ErrorCode::host_key_rejected ||
           status.code() == ErrorCode::invalid_argument || status.code() == ErrorCode::not_found;
}

Status CancelledStatus() {
    return {ErrorCode::cancelled, L"SSH terminal connection was cancelled."};
}

using HistoryReadyCallback = std::function<void(terminal::HistoryContext)>;

Result<std::shared_ptr<ssh::SshSession>>
ConnectSession(const ssh::SessionConfig& config,
               ssh::NetworkReactor& reactor,
               const ssh::CancellationToken& cancellation) {
    // DNS 可能返回 IPv4/IPv6 多个候选；在统一截止时间内依次尝试非阻塞 connect，
    // 每次等待同时监听 Reactor 唤醒事件，使关闭窗格可以立即终止连接尝试。
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* addresses = nullptr;
    const std::string service = std::to_string(config.port);
    if (getaddrinfo(config.host.c_str(), service.c_str(), &hints, &addresses) != 0) {
        return Status{ErrorCode::network_error, L"无法解析 SSH 服务器地址。"};
    }
    struct AddressGuard {
        addrinfo* value{};
        ~AddressGuard() {
            if (value) {
                freeaddrinfo(value);
            }
        }
    } guard{addresses};

    const auto deadline = std::chrono::steady_clock::now() + config.connect_timeout;
    for (auto* address = addresses; address != nullptr; address = address->ai_next) {
        if (cancellation.is_cancelled()) {
            return CancelledStatus();
        }
        const SOCKET candidate =
            socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (candidate == INVALID_SOCKET) {
            continue;
        }
        u_long nonblocking = 1;
        if (ioctlsocket(candidate, FIONBIO, &nonblocking) != 0) {
            closesocket(candidate);
            continue;
        }
        const int connected =
            ::connect(candidate, address->ai_addr, static_cast<int>(address->ai_addrlen));
        bool ready = connected == 0;
        if (!ready && WSAGetLastError() == WSAEWOULDBLOCK) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining > std::chrono::milliseconds::zero()) {
                ready = reactor.wait_socket(static_cast<std::uintptr_t>(candidate),
                                            ssh::WaitDirection::write,
                                            remaining,
                                            cancellation);
            }
        }
        if (ready) {
            int socket_error = 0;
            int length = sizeof(socket_error);
            if (getsockopt(candidate,
                           SOL_SOCKET,
                           SO_ERROR,
                           reinterpret_cast<char*>(&socket_error),
                           &length) == 0 &&
                socket_error == 0) {
                return ssh::SshSession::adopt_connected_socket(
                    static_cast<std::uintptr_t>(candidate), true, config);
            }
        }
        closesocket(candidate);
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
    }
    return cancellation.is_cancelled()
               ? Result<std::shared_ptr<ssh::SshSession>>(CancelledStatus())
               : Result<std::shared_ptr<ssh::SshSession>>(
                     Status{ErrorCode::network_error, L"在连接超时前无法连接 SSH 服务器。"});
}

Status RunTerminalSession(
    PaneSession& pane,
    ssh::NetworkReactor& reactor,
    const ssh::CancellationToken& cancellation,
    const storage::ServerProfile& profile,
    const std::filesystem::path& known_hosts,
    const std::shared_ptr<ssh::IUiDispatcher>& ui_dispatcher,
    const TerminalSessionController::HostKeyApproval& host_key_approval,
    TerminalAuthentication authentication,
    HWND owner,
    bool reconnecting,
    std::function<void(ui::ViewPhase)> notify_state,
    HistoryReadyCallback history_ready,
    std::function<Result<std::shared_ptr<ssh::SshSession>>()> connect_override = {}) {
    // 阶段 1：建立 TCP 并推进非阻塞 SSH 握手。会话一经创建即绑定当前任务的取消等待器，
    // 后续所有 libssh2 EAGAIN 都由同一 Reactor 统一等待。
    FeedStatus(pane.terminal,
               (reconnecting ? L"正在重新连接 " : L"正在连接 ") + Utf8ToWide(profile.host) +
                   L" ...");

    ssh::SessionConfig config;
    config.host = profile.host;
    config.port = profile.port;
    // 私有测试接缝只替换TCP创建；生产始终走真实连接，后续鉴权/普通Shell/泵一致。
    auto connected =
        connect_override ? connect_override() : ConnectSession(config, reactor, cancellation);
    if (!connected) {
        FeedStatus(pane.terminal, connected.status().message(), true);
        return connected.status();
    }
    auto session = std::move(connected).value();
    if (auto status = reactor.bind_session_waiter(session, cancellation); !status) {
        FeedStatus(pane.terminal, status.message(), true);
        (void)session->disconnect();
        session.reset();
        return status;
    }

    // 非阻塞 libssh2 不会替调用方累计 banner/KEX 总超时。每次就绪或收到部分数据
    // 都沿用同一截止时间，防止只接通 TCP 的服务永久占用终端与网络线程。
    const auto handshake_deadline = std::chrono::steady_clock::now() + session->config().io_timeout;
    while (!session->handshake_complete()) {
        if (cancellation.is_cancelled()) {
            (void)session->abandon();
            session.reset();
            return CancelledStatus();
        }
        if (std::chrono::steady_clock::now() >= handshake_deadline) {
            const Status timeout{ErrorCode::network_error,
                                 L"SSH 握手超时，未能在截止时间内完成连接。"};
            FeedStatus(pane.terminal, timeout.message(), true);
            // 截止后直接关闭传输，不再为尚未完成握手的连接等待一次协议disconnect。
            (void)session->abandon();
            session.reset();
            return timeout;
        }
        auto progress = session->advance_handshake();
        if (!progress) {
            FeedStatus(pane.terminal, progress.status().message(), true);
            (void)session->abandon();
            session.reset();
            return progress.status();
        }
        if (progress.value().state == ssh::AsyncState::would_block) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
                handshake_deadline - std::chrono::steady_clock::now());
            if (remaining <= std::chrono::milliseconds::zero())
                continue;
            (void)reactor.wait_socket(session->native_socket(),
                                      progress.value().wait_for,
                                      (std::min)(std::chrono::milliseconds(100), remaining),
                                      cancellation);
        }
    }

    // 阶段 2：在发送凭据前校验主机密钥。密钥变化立即阻断；首次连接把指纹投递给
    // UI 确认，Reactor 只等待决策对象，不直接创建窗口。
    auto inspected = session->inspect_known_host(known_hosts);
    if (!inspected) {
        FeedStatus(pane.terminal, inspected.status().message(), true);
        (void)session->disconnect();
        session.reset();
        return inspected.status();
    }
    if (inspected.value().state == ssh::HostKeyState::mismatch) {
        const Status changed{ErrorCode::host_key_rejected,
                             L"主机密钥已经变化，连接已阻止。\r\n服务器当前报告的 "
                             L"SHA-256 指纹：" +
                                 Utf8ToWide(inspected.value().sha256_fingerprint) +
                                 L"\r\n请通过可信渠道人工核对 data\\known_hosts。"};
        FeedStatus(pane.terminal, changed.message(), true);
        (void)session->disconnect();
        session.reset();
        return changed;
    }
    if (inspected.value().state == ssh::HostKeyState::not_found) {
        auto decision = std::make_shared<HostKeyDecision>();
        ui_dispatcher->post(
            [decision, profile, host_key = inspected.value(), host_key_approval, owner] {
                bool approved = false;
                if (IsWindow(owner) && host_key_approval) {
                    approved = host_key_approval(profile, host_key);
                }
                {
                    std::scoped_lock lock(decision->mutex);
                    decision->approved = approved;
                    decision->ready = true;
                }
                decision->changed.notify_all();
            });

        std::unique_lock lock(decision->mutex);
        while (!decision->ready && !cancellation.is_cancelled()) {
            decision->changed.wait_for(lock, std::chrono::milliseconds(100));
        }
        const bool approved = decision->ready && decision->approved;
        lock.unlock();
        if (!approved || cancellation.is_cancelled()) {
            const Status rejected{ErrorCode::host_key_rejected,
                                  L"首次连接的主机密钥未获确认，连接已取消。"};
            FeedStatus(pane.terminal, rejected.message(), true);
            (void)session->disconnect();
            session.reset();
            return rejected;
        }
        if (auto status = session->accept_host_key(known_hosts, false); !status) {
            FeedStatus(pane.terminal, status.message(), true);
            (void)session->disconnect();
            session.reset();
            return status;
        }
    }

    // 阶段 3：按配置执行单一认证方式。直接填充传给 SSH 的认证对象，避免临时
    // 聚合体再次复制明文；守卫在正常返回或异常展开时都先擦除该对象的秘密字段。
    Status authentication_status;
    switch (authentication.mode) {
    case TerminalAuthentication::Mode::password: {
        const auto secret_bytes = authentication.secret.bytes();
        ssh::PasswordAuth request;
        SecretTextGuard guard{request.password};
        request.username = authentication.username;
        request.password.assign(reinterpret_cast<const char*>(secret_bytes.data()),
                                secret_bytes.size());
        authentication_status = session->authenticate(request);
        break;
    }
    case TerminalAuthentication::Mode::private_key: {
        const auto key_bytes = authentication.private_key.bytes();
        const auto passphrase_bytes = authentication.private_key_passphrase.bytes();
        ssh::PrivateKeyAuth request;
        SecretTextGuard key_guard{request.private_key}, passphrase_guard{request.passphrase};
        request.username = authentication.username;
        request.private_key.assign(reinterpret_cast<const char*>(key_bytes.data()),
                                   key_bytes.size());
        request.passphrase.assign(reinterpret_cast<const char*>(passphrase_bytes.data()),
                                  passphrase_bytes.size());
        authentication_status = session->authenticate(request);
        break;
    }
    case TerminalAuthentication::Mode::open_ssh_agent:
        authentication_status = session->authenticate(ssh::AgentAuth{authentication.username});
        break;
    case TerminalAuthentication::Mode::keyboard_interactive:
        authentication_status = session->authenticate(ssh::KeyboardInteractiveAuth{
            authentication.username, authentication.keyboard_respond, [cancellation] {
                return cancellation.is_cancelled();
            }});
        break;
    }
    authentication.secret.clear();
    authentication.private_key.clear();
    authentication.private_key_passphrase.clear();
    authentication.keyboard_respond = {};
    if (!authentication_status) {
        FeedStatus(pane.terminal, authentication_status.message(), true);
        (void)session->disconnect();
        session.reset();
        return authentication_status;
    }

    if (auto status = session->configure_keepalive(kKeepaliveInterval, true); !status) {
        FeedStatus(pane.terminal, status.message(), true);
        (void)session->disconnect();
        session.reset();
        return status;
    }

    // 历史身份只取已认证账户及已校验主机密钥，不执行远端Shell/目录探测。
    const terminal::HistoryContext history_context{
        profile.id,
        profile.host + ":" + std::to_string(profile.port) + "/" + inspected.value().algorithm +
            "/" + inspected.value().sha256_fingerprint,
        authentication.username,
        "client-posix"};

    // 阶段 4：用 UI 已上报的最新尺寸创建 PTY。
    // 最小行列限制可避免窗口布局瞬间变窄时把 shell 提示符重排成逐字符输出。
    std::uint32_t initial_rows = 24;
    std::uint32_t initial_columns = 80;
    {
        std::scoped_lock lock(pane.command_mutex);
        if (pane.resize) {
            initial_rows = pane.resize->first;
            initial_columns = pane.resize->second;
            pane.resize.reset();
        }
    }
    initial_rows =
        std::max<std::uint32_t>(initial_rows, static_cast<std::uint32_t>(kMinimumPtyRows));
    initial_columns =
        std::max<std::uint32_t>(initial_columns, static_cast<std::uint32_t>(kMinimumPtyColumns));
    auto opened = session->open_shell("xterm-256color", initial_columns, initial_rows);
    if (!opened) {
        FeedStatus(pane.terminal, opened.status().message(), true);
        (void)session->disconnect();
        return opened.status();
    }
    auto channel = std::move(opened).value();
    auto created_backend = ssh::TerminalSshBackend::Create(session);
    if (!created_backend) {
        FeedStatus(pane.terminal, created_backend.status().message(), true);
        channel.reset();
        (void)session->abandon();
        return created_backend.status();
    }
    auto backend = std::move(created_backend).value();
    if (auto status = backend->AttachPty(1, channel); !status) {
        FeedStatus(pane.terminal, status.message(), true);
        channel.reset();
        (void)backend->Abandon();
        return status;
    }
    // 普通输入、辅助流、resize 和保活共用唯一发送门；UI 不操作 native。
    ssh::TerminalPtyPump io(std::move(backend), session->config().io_timeout);
    pane.state.store(PaneConnectionState::Connected, std::memory_order_release);
    notify_state(ui::ViewPhase::Ready);
    FeedStatus(pane.terminal, reconnecting ? L"重新连接成功。" : L"连接成功。");
    if (history_ready)
        history_ready(history_context);

    std::string pending_write;
    struct PendingInputGuard {
        std::string& bytes;
        ~PendingInputGuard() {
            if (!bytes.empty())
                SecureZeroMemory(bytes.data(), bytes.size());
        }
    } pending_input_guard{pending_write};
    std::size_t write_offset = 0;

    Status final_status = Status::ok();
    while (!cancellation.is_cancelled() && !pane.close_requested.load(std::memory_order_acquire) &&
           !io.eof()) {
        std::optional<std::pair<std::uint32_t, std::uint32_t>> resize;
        if (pending_write.empty() && !io.write_pending() && pane.input->Pop(pending_write))
            write_offset = 0;
        {
            std::scoped_lock lock(pane.command_mutex);
            resize = std::exchange(pane.resize, std::nullopt);
        }

        if (resize) {
            resize->first =
                std::max<std::uint32_t>(resize->first, static_cast<std::uint32_t>(kMinimumPtyRows));
            resize->second = std::max<std::uint32_t>(
                resize->second, static_cast<std::uint32_t>(kMinimumPtyColumns));
            if (auto status = io.Resize(resize->second, resize->first); !status) {
                final_status = status;
                break;
            }
        }

        if (!pending_write.empty() && !io.write_pending()) {
            const auto count = (std::min)(ssh::TerminalPtyPump::kMaximumWrite,
                                          pending_write.size() - write_offset);
            if (auto status = io.Write(std::string_view(pending_write).substr(write_offset, count));
                !status) {
                final_status = status;
                break;
            }
            write_offset += count; // Coordinator now owns this exact stable chunk.
            if (write_offset == pending_write.size()) {
                SecureZeroMemory(pending_write.data(), pending_write.size());
                pending_write.clear();
                write_offset = 0;
            }
        }

        if (cancellation.is_cancelled() || pane.close_requested.load(std::memory_order_acquire))
            break;
        const auto progress = io.Pump(std::chrono::steady_clock::now(),
                                      [&](std::string_view bytes) {
                                          // Both 4KiB stdout/stderr reads still go only to the
                                          // canvas. Remote OSC/Ready text cannot create history
                                          // capabilities or extra input.
                                          pane.terminal->FeedTransportBytes(bytes);
                                      },
                                      {});
        if (!io.status()) {
            final_status = io.status(); // Preserve the original native Status.
            break;
        }
        if (cancellation.is_cancelled() || pane.close_requested.load(std::memory_order_acquire) ||
            io.eof())
            break;
        if (progress.made_progress || (!pending_write.empty() && !io.write_pending()))
            continue;

        auto wait_duration =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds(30));
        if (progress.next_deadline) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                *progress.next_deadline - std::chrono::steady_clock::now());
            if (remaining <= std::chrono::milliseconds::zero())
                continue;
            wait_duration = (std::min)(wait_duration, remaining);
        }
        // Do not OR idle-read readiness into an exclusive pending write. Only
        // the coordinator's current owner can be serviced after outbound EAGAIN.
        (void)reactor.wait_socket(
            session->native_socket(), progress.wait_for, wait_duration, cancellation, true);
    }

    // Also runs on exceptions via TerminalPtyPump's RAII boundary. An unresolved
    // native close retains the whole coordinator/backend rather than freeing a
    // buffer that libssh2 may still borrow or touching the ordinary PTY again.
    const auto closed = io.Close();
    const bool closing = pane.close_requested.load(std::memory_order_acquire);
    if (!closed) {
        if (final_status)
            final_status = closed;
        FeedStatus(pane.terminal, final_status.message(), true);
    } else if (cancellation.is_cancelled()) {
        final_status = CancelledStatus();
    } else if (closing) {
        final_status = Status::ok();
    } else if (final_status) {
        final_status = {ErrorCode::network_error, L"远端终端已关闭。"};
        FeedStatus(pane.terminal, final_status.message(), true);
    } else {
        FeedStatus(pane.terminal, final_status.message(), true);
    }
    session.reset();
    return final_status;
}

} // namespace

// 一个远程终端对应一个 SessionState 和独立 Reactor；本地 CMD 另存于 local_sessions。
// 映射只在 UI 线程修改，网络任务通过弱生命周期标记回传，关闭后到达的输出会被丢弃。
struct TerminalSessionController::Impl {
    HWND owner{};
    std::shared_ptr<ssh::IUiDispatcher> ui_dispatcher;
    std::filesystem::path known_hosts;
    AuthenticationProvider authentication_provider;
    HostKeyApproval host_key_approval;
    StateCallback state_callback;
    std::shared_ptr<terminal::CommandHistoryService> command_history;
    std::shared_ptr<terminal::CachedPathCompletion> cached_paths;
    std::shared_ptr<int> callback_lifetime{std::make_shared<int>(0)};
    std::vector<std::unique_ptr<PaneSession>> sessions;
    std::vector<std::unique_ptr<LocalTerminalSession>> local_sessions;

    PaneSession* Find(ui::TerminalControl& terminal) const {
        const auto it =
            std::find_if(sessions.begin(), sessions.end(), [&terminal](const auto& value) {
                return value->terminal == &terminal;
            });
        return it == sessions.end() ? nullptr : it->get();
    }

    void ConfigureClientHistory(PaneSession& pane) {
        pane.history_query_pending = false;
        ++pane.history_query_serial;
        const bool enabled =
            command_history && command_history->preferences().enabled && !pane.history_revoked &&
            !pane.history_context.server_id.empty() &&
            pane.state.load(std::memory_order_acquire) == PaneConnectionState::Connected;
        pane.terminal->SetCompletionQueryCallback({});
        if (!enabled) {
            pane.terminal->EnableClientCompletion(false);
            return;
        }
        const auto generation = pane.generation;
        const std::weak_ptr weak_controller = callback_lifetime;
        const std::weak_ptr weak_pane = pane.lifetime;
        auto* terminal = pane.terminal;
        terminal->EnableClientCompletion(
            true, [this, weak_controller, weak_pane, terminal, generation](std::string command) {
                if (weak_controller.expired() || weak_pane.expired()) {
                    SecureZeroMemory(command.data(), command.size());
                    return;
                }
                auto* current = Find(*terminal);
                if (current && current->generation == generation && !current->history_revoked &&
                    command_history && command_history->preferences().enabled &&
                    current->state.load(std::memory_order_acquire) ==
                        PaneConnectionState::Connected)
                    (void)command_history->Record(current->history_context, {}, std::move(command));
                if (!command.empty())
                    SecureZeroMemory(command.data(), command.size());
            });
        terminal->SetCompletionQueryCallback(
            [this, weak_controller, weak_pane, terminal](std::uint64_t) {
                if (!weak_controller.expired() && !weak_pane.expired())
                    if (auto* current = Find(*terminal))
                        QueryHistory(*current);
            });
    }

    void BindClientHistory(ui::TerminalControl& terminal,
                           std::uint64_t generation,
                           terminal::HistoryContext context) {
        auto* pane = Find(terminal);
        if (!pane || pane->generation != generation ||
            pane->state.load(std::memory_order_acquire) != PaneConnectionState::Connected)
            return;
        pane->history_context = std::move(context);
        ConfigureClientHistory(*pane);
    }

    void QueryHistory(PaneSession& pane) noexcept {
        try {
            QueryHistoryImpl(pane);
        } catch (...) {
            pane.history_query_pending = false;
            pane.history_query_lifetime.reset();
            ++pane.history_query_serial;
            pane.terminal->ClearCompletionSuggestion();
            OutputDebugStringW(L"SLink: completion query was not accepted.\n");
        }
    }

    void QueryHistoryImpl(PaneSession& pane) {
        // 工作回调或UI投递失败会销毁租约；下次输入可恢复，不需要永久重试计时器。
        if (pane.history_query_pending && pane.history_query_lifetime.expired())
            pane.history_query_pending = false;
        if (!command_history || !command_history->preferences().enabled || pane.history_revoked ||
            pane.history_query_pending || pane.history_context.server_id.empty() ||
            pane.state.load(std::memory_order_acquire) != PaneConnectionState::Connected)
            return;
        auto captured = pane.terminal->CaptureClientCompletion();
        if (!captured)
            return;
        auto snapshot = std::make_shared<ui::TerminalCompletionSnapshot>(std::move(*captured));
        auto prefix = WideToUtf8(snapshot->prefix);
        SecretTextGuard prefix_guard{prefix};
        const auto generation = pane.generation;
        const auto revision = command_history->revision();
        const auto serial = ++pane.history_query_serial;
        const auto context = pane.history_context;
        const std::weak_ptr weak_controller = callback_lifetime;
        const std::weak_ptr weak_pane = pane.lifetime;
        auto* terminal = pane.terminal;
        const auto query_lifetime = std::make_shared<int>(0);
        pane.history_query_lifetime = query_lifetime;
        pane.history_query_pending = true;
        const bool queued = command_history->Suggest(
            terminal::HistorySuggestionScope{context},
            {},
            prefix,
            [this,
             weak_controller,
             weak_pane,
             terminal,
             generation,
             revision,
             serial,
             snapshot,
             query_lifetime,
             dispatcher = ui_dispatcher](auto result) mutable {
                HistoryResultGuard wipe{result};
                if (weak_controller.expired() || weak_pane.expired())
                    return;
                auto reply = std::make_shared<HistorySuggestionReply>(std::move(result));
                dispatcher->post([this,
                                  weak_controller,
                                  weak_pane,
                                  terminal,
                                  generation,
                                  revision,
                                  serial,
                                  snapshot,
                                  query_lifetime,
                                  reply]() mutable {
                    if (weak_controller.expired() || weak_pane.expired())
                        return;
                    auto* current = Find(*terminal);
                    if (!current || current->generation != generation ||
                        current->history_query_serial != serial)
                        return;
                    current->history_query_pending = false;
                    if (!command_history || current->history_revoked ||
                        !command_history->preferences().enabled ||
                        command_history->revision() != revision ||
                        current->state.load(std::memory_order_acquire) !=
                            PaneConnectionState::Connected)
                        return;
                    const auto now = terminal->CaptureClientCompletion();
                    if (!now || now->input_revision != snapshot->input_revision ||
                        now->tracker_revision != snapshot->tracker_revision ||
                        now->output_generation != snapshot->output_generation ||
                        now->model_generation != snapshot->model_generation ||
                        now->transport.generation != snapshot->transport.generation ||
                        now->prefix != snapshot->prefix) {
                        terminal->RequestCompletionQuery();
                        return;
                    }
                    auto prefix = WideToUtf8(snapshot->prefix);
                    SecretTextGuard prefix_guard{prefix};
                    std::vector<std::string> commands;
                    CommandCandidatesGuard commands_guard{commands};
                    const auto append = [&](const std::string& candidate) {
                        if (commands.size() < 5 && candidate.starts_with(prefix) &&
                            candidate.size() > prefix.size() &&
                            std::ranges::find(commands, candidate) == commands.end()) {
                            auto suffix =
                                Utf8ToWide(std::string_view(candidate).substr(prefix.size()));
                            SecretWideTextGuard wipe{suffix};
                            if (terminal->CanDisplayCompletionSuggestion(suffix))
                                commands.push_back(candidate);
                        }
                    };
                    if (reply->result)
                        for (const auto& item : reply->result.value())
                            append(item.command);
                    std::vector<std::string> paths;
                    CommandCandidatesGuard paths_guard{paths};
                    std::uint64_t path_revision{};
                    if (cached_paths) {
                        path_revision = cached_paths->revision();
                        paths = cached_paths->Suggest(current->history_context, prefix, 5);
                        if (path_revision == cached_paths->revision())
                            for (const auto& item : paths)
                                append(item);
                    }
                    auto builtins = terminal::CompleteBuiltinCommands(prefix, 5);
                    CommandCandidatesGuard builtins_guard{builtins};
                    for (const auto& item : builtins)
                        append(item);
                    std::vector<ui::TerminalControl::CompletionSuggestion> candidates;
                    candidates.reserve(commands.size());
                    for (const auto& candidate : commands) {
                        const bool from_path =
                            std::ranges::find(paths, candidate) != paths.end() &&
                            (!reply->result ||
                             std::ranges::none_of(reply->result.value(), [&](const auto& item) {
                                 return item.command == candidate;
                             }));
                        auto suffix = Utf8ToWide(std::string_view(candidate).substr(prefix.size()));
                        SecretWideTextGuard suffix_guard{suffix};
                        auto owned_suffix = std::make_shared<HistoryCandidateSuffix>(suffix);
                        candidates.emplace_back(
                            owned_suffix->text,
                            [this,
                             weak_controller,
                             weak_pane,
                             terminal,
                             generation,
                             revision,
                             from_path,
                             path_revision,
                             snapshot,
                             owned_suffix](std::uint64_t) {
                                if (weak_controller.expired() || weak_pane.expired())
                                    return false;
                                auto* active = Find(*terminal);
                                if (!active || active->generation != generation ||
                                    active->history_revoked || !command_history ||
                                    !command_history->preferences().enabled ||
                                    command_history->revision() != revision ||
                                    (from_path && (!cached_paths ||
                                                   cached_paths->revision() != path_revision)) ||
                                    active->state.load(std::memory_order_acquire) !=
                                        PaneConnectionState::Connected)
                                    return false;
                                const bool accepted = terminal->TryAcceptClientCompletion(
                                    *snapshot,
                                    owned_suffix->text,
                                    [input = active->input](std::string_view bytes) {
                                        return input->Push(bytes);
                                    });
                                if (accepted)
                                    active->task.notify(); // 锁外唤醒，后缀与Enter同一FIFO。
                                return accepted;
                            });
                    }
                    terminal->SetCompletionSuggestions(
                        std::move(candidates), snapshot->input_revision, snapshot->prefix);
                });
            },
            terminal::CommandHistoryService::kMaximumSuggestionCandidates);
        if (!queued)
            pane.history_query_pending = false;
    }

    void NotifyState(PaneSession& pane, const ui::ViewPhase phase, std::wstring message = {}) {
        if (state_callback) {
            state_callback(*pane.terminal,
                           {phase, std::move(message), ui::ViewRecoveryAction::None});
        }
    }

    void OnAttemptComplete(ui::TerminalControl* terminal,
                           const std::uint64_t generation,
                           ssh::ReactorTaskResult result) {
        if (!terminal)
            return;
        auto* pane = Find(*terminal);
        if (!pane || pane->generation != generation ||
            pane->state.load(std::memory_order_acquire) == PaneConnectionState::Closing) {
            return;
        }
        pane->history_query_pending = false;
        ++pane->history_query_serial;
        pane->history_context = {};
        pane->terminal->SetCompletionQueryCallback({});
        pane->terminal->EnableClientCompletion(false);
        if (result.cancelled)
            return;
        pane->state.store(IsNonRetryable(result.status)
                              ? PaneConnectionState::FailedNonRetryable
                              : PaneConnectionState::DisconnectedReconnectable,
                          std::memory_order_release);
        NotifyState(*pane,
                    IsNonRetryable(result.status) ? ui::ViewPhase::Error
                                                  : ui::ViewPhase::Disconnected,
                    result.status.message());
    }

    void StartAttempt(PaneSession& pane, const bool reconnecting) {
        pane.terminal->SetCompletionQueryCallback({});
        pane.terminal->ResetClientCompletionSession();
        if (!authentication_provider)
            return;
        auto authentication = authentication_provider(pane.profile);
        if (!authentication) {
            if (authentication.status().code() != ErrorCode::cancelled)
                FeedStatus(pane.terminal, authentication.status().message(), true);
            pane.state.store(PaneConnectionState::FailedNonRetryable, std::memory_order_release);
            NotifyState(pane, ui::ViewPhase::Error, authentication.status().message());
            return;
        }
        if (pane.reactor) {
            pane.reactor->shutdown();
            pane.reactor.reset();
        }
        pane.history_context = {};
        pane.history_query_pending = false;
        ++pane.history_query_serial;
        pane.terminal->EnableClientCompletion(false);
        pane.close_requested.store(false, std::memory_order_release);
        pane.state.store(reconnecting ? PaneConnectionState::Reconnecting
                                      : PaneConnectionState::Connecting,
                         std::memory_order_release);
        const std::uint64_t generation = ++pane.generation;
        NotifyState(pane, ui::ViewPhase::Connecting);
        const std::weak_ptr<int> weak_lifetime = callback_lifetime;
        const std::weak_ptr<int> weak_pane = pane.lifetime;
        auto notify_state = [this, weak_lifetime, weak_pane, terminal = pane.terminal, generation](
                                const ui::ViewPhase phase) {
            ui_dispatcher->post([this, weak_lifetime, weak_pane, terminal, generation, phase] {
                if (weak_lifetime.expired() || weak_pane.expired()) {
                    return;
                }
                if (auto* current = Find(*terminal); current && current->generation == generation) {
                    NotifyState(*current, phase);
                }
            });
        };
        HistoryReadyCallback history_ready = [this,
                                              weak_lifetime,
                                              weak_pane,
                                              terminal = pane.terminal,
                                              generation,
                                              dispatcher =
                                                  ui_dispatcher](terminal::HistoryContext context) {
            dispatcher->post([this,
                              weak_lifetime,
                              weak_pane,
                              terminal,
                              generation,
                              context = std::move(context)]() mutable {
                if (!weak_lifetime.expired() && !weak_pane.expired())
                    BindClientHistory(*terminal, generation, std::move(context));
            });
        };
        try {
            pane.reactor = std::make_unique<ssh::NetworkReactor>(ui_dispatcher);
            auto* reactor = pane.reactor.get();
            auto authentication_data =
                std::make_shared<TerminalAuthentication>(std::move(authentication).value());
            auto* pane_pointer = &pane;
            pane.task = pane.reactor->submit(
                [pane_pointer,
                 reactor,
                 profile = pane.profile,
                 known_hosts = known_hosts,
                 dispatcher = ui_dispatcher,
                 approval = host_key_approval,
                 authentication = std::move(authentication_data),
                 owner = owner,
                 reconnecting,
                 history_ready = std::move(history_ready),
                 notify_state =
                     std::move(notify_state)](const ssh::CancellationToken& cancellation) mutable {
                    return RunTerminalSession(*pane_pointer,
                                              *reactor,
                                              cancellation,
                                              profile,
                                              known_hosts,
                                              dispatcher,
                                              approval,
                                              std::move(*authentication),
                                              owner,
                                              reconnecting,
                                              notify_state,
                                              std::move(history_ready));
                },
                [this, weak_lifetime, weak_pane, terminal = pane.terminal, generation](
                    ssh::ReactorTaskResult result) {
                    if (weak_lifetime.expired() || weak_pane.expired()) {
                        return;
                    }
                    OnAttemptComplete(terminal, generation, std::move(result));
                });
        } catch (const std::exception& error) {
            pane.state.store(PaneConnectionState::FailedNonRetryable, std::memory_order_release);
            NotifyState(pane, ui::ViewPhase::Error, L"无法启动 SSH 网络线程");
            FeedStatus(pane.terminal,
                       L"无法启动 SSH 网络线程：" + Utf8ToWide(error.what() ? error.what() : ""),
                       true);
        }
    }

    void Disconnect(ui::TerminalControl& terminal) {
        core::PerfScope timing("terminal_disconnect");
        terminal.SetTransportEncodingCallback({});
        terminal.EnableClientCompletion(false);
        terminal.SetCompletionQueryCallback({});
        const auto local = std::find_if(
            local_sessions.begin(), local_sessions.end(), [&terminal](const auto& value) {
                return value->terminal() == &terminal;
            });
        if (local != local_sessions.end()) {
            (*local)->Stop();
            local_sessions.erase(local);
        }
        const auto it =
            std::find_if(sessions.begin(), sessions.end(), [&terminal](const auto& value) {
                return value->terminal == &terminal;
            });
        if (it == sessions.end()) {
            terminal.SetInputCallback({});
            terminal.SetResizeCallback({});
            return;
        }
        terminal.SetInputCallback({});
        terminal.SetResizeCallback({});
        auto& pane = **it;
        pane.state.store(PaneConnectionState::Closing, std::memory_order_release);
        pane.close_requested.store(true, std::memory_order_release);
        pane.task.notify();
        pane.task.cancel();
        if (pane.reactor) {
            pane.reactor->shutdown();
        }
        sessions.erase(it);
    }

    void Shutdown() {
        callback_lifetime.reset();
        while (!local_sessions.empty()) {
            auto session = std::move(local_sessions.back());
            local_sessions.pop_back();
            session->Stop();
        }
        while (!sessions.empty())
            Disconnect(*sessions.back()->terminal);
    }
};

TerminalSessionController::TerminalSessionController(
    HWND owner,
    std::shared_ptr<ssh::IUiDispatcher> ui_dispatcher,
    std::filesystem::path known_hosts,
    AuthenticationProvider authentication_provider,
    HostKeyApproval host_key_approval)
    : impl_(std::make_unique<Impl>()) {
    impl_->owner = owner;
    impl_->ui_dispatcher = std::move(ui_dispatcher);
    impl_->known_hosts = std::move(known_hosts);
    impl_->authentication_provider = std::move(authentication_provider);
    impl_->host_key_approval = std::move(host_key_approval);
}

TerminalSessionController::~TerminalSessionController() {
    Shutdown();
}

void TerminalSessionController::Connect(ui::TerminalControl& terminal,
                                        const storage::ServerProfile& profile) {
    impl_->Disconnect(terminal);
    if (!ssh::libssh2_enabled()) {
        FeedStatus(&terminal, L"此构建未启用 libssh2，无法建立真实 SSH 连接。", true);
        if (impl_->state_callback) {
            impl_->state_callback(
                terminal, {ui::ViewPhase::Error, L"未启用 SSH", ui::ViewRecoveryAction::None});
        }
        return;
    }
    if (!impl_->authentication_provider) {
        FeedStatus(&terminal, L"没有可用的安全认证提供器。", true);
        if (impl_->state_callback) {
            impl_->state_callback(
                terminal, {ui::ViewPhase::Error, L"无认证提供器", ui::ViewRecoveryAction::None});
        }
        return;
    }
    auto pane = std::make_unique<PaneSession>(&terminal, profile);
    auto* pane_pointer = pane.get();
    terminal.SetInputEnqueueCallback([controller = impl_.get(),
                                      pane_pointer](const ui::TerminalInputEvent event) {
        if (event.bytes.empty()) {
            return false;
        }
        const bool invalidates_prompt = event.origin == ui::TerminalInputOrigin::User &&
                                        (event.bytes == "\r" || event.bytes == "\n");
        const auto state = pane_pointer->state.load(std::memory_order_acquire);
        if (state == PaneConnectionState::Closing ||
            state == PaneConnectionState::FailedNonRetryable ||
            (event.origin == ui::TerminalInputOrigin::Protocol &&
             state != PaneConnectionState::Connected)) {
            return false;
        }
        if (!pane_pointer->input->Push(event.bytes, invalidates_prompt)) {
            pane_pointer->terminal->EnableClientCompletion(false);
            FeedStatus(pane_pointer->terminal, L"断线输入缓存已达到 1 MiB，后续输入已拒绝。", true);
            return false;
        }
        if (event.origin == ui::TerminalInputOrigin::User &&
            state == PaneConnectionState::DisconnectedReconnectable) {
            auto expected = PaneConnectionState::DisconnectedReconnectable;
            if (pane_pointer->state.compare_exchange_strong(
                    expected, PaneConnectionState::Reconnecting, std::memory_order_acq_rel)) {
                controller->StartAttempt(*pane_pointer, true);
                return true;
            }
        }
        pane_pointer->task.notify();
        return true;
    });
    terminal.SetResizeCallback([pane_pointer](std::size_t rows, std::size_t columns) {
        {
            std::scoped_lock lock(pane_pointer->command_mutex);
            pane_pointer->resize = {
                static_cast<std::uint32_t>(std::clamp<std::size_t>(rows, kMinimumPtyRows, 4096)),
                static_cast<std::uint32_t>(
                    std::clamp<std::size_t>(columns, kMinimumPtyColumns, 4096))};
        }
        pane_pointer->task.notify();
    });
    {
        std::scoped_lock lock(pane_pointer->command_mutex);
        pane_pointer->resize = {static_cast<std::uint32_t>(std::clamp<std::size_t>(
                                    terminal.rows(), kMinimumPtyRows, 4096)),
                                static_cast<std::uint32_t>(std::clamp<std::size_t>(
                                    terminal.columns(), kMinimumPtyColumns, 4096))};
    }

    impl_->sessions.push_back(std::move(pane));
    impl_->StartAttempt(*pane_pointer, false);
}

void TerminalSessionController::ConnectLocalCmd(ui::TerminalControl& terminal) {
    impl_->Disconnect(terminal);
    auto session = std::make_unique<LocalTerminalSession>(terminal);
    if (const Status status = session->Start(); !status) {
        FeedStatus(&terminal, status.message(), true);
        if (impl_->state_callback) {
            impl_->state_callback(
                terminal, {ui::ViewPhase::Error, status.message(), ui::ViewRecoveryAction::None});
        }
        return;
    }
    impl_->local_sessions.push_back(std::move(session));
    if (impl_->state_callback) {
        impl_->state_callback(terminal, {ui::ViewPhase::Ready, {}, ui::ViewRecoveryAction::None});
    }
}

void TerminalSessionController::Disconnect(ui::TerminalControl& terminal) {
    impl_->Disconnect(terminal);
}

void TerminalSessionController::Shutdown() {
    if (impl_) {
        impl_->Shutdown();
    }
}

void TerminalSessionController::SetStateCallback(StateCallback callback) {
    impl_->state_callback = std::move(callback);
}

void TerminalSessionController::SetCommandHistoryService(
    std::shared_ptr<terminal::CommandHistoryService> history) {
    impl_->command_history = std::move(history);
    InvalidateCommandSuggestions(true);
}

void TerminalSessionController::SetCachedPathCompletion(
    std::shared_ptr<terminal::CachedPathCompletion> cache) {
    impl_->cached_paths = std::move(cache);
    InvalidateCommandSuggestions();
}

void TerminalSessionController::InvalidateCommandSuggestions(bool) {
    for (auto& pane : impl_->sessions)
        impl_->ConfigureClientHistory(*pane);
}

void TerminalSessionController::RevokeCommandHistory(std::string_view server_id) {
    for (auto& pane : impl_->sessions) {
        if (pane->profile.id != server_id)
            continue;
        pane->history_revoked = true;
        impl_->ConfigureClientHistory(*pane);
    }
}

} // namespace SLink::app
