// SSH 终端会话实现：每个终端窗格建立独立 Reactor、SSH Session 和 Shell Channel，
// 输入、输出、保活及防抖后的 PTY resize 均在会话线程处理。
#include "app/terminal_session_controller.hpp"

#include "app/completion_validation_service.hpp"
#include "app/local_terminal_session.hpp"
#include "core/perf_trace.hpp"
#include "ssh/async_dns.hpp"
#include "ssh/session.hpp"
#include "ssh/terminal_ssh_backend.hpp"
#include "storage/crash_reporter.h"
#include "terminal/cached_path_completion.hpp"
#include "terminal/command_catalog.hpp"
#include "terminal/command_history.hpp"
#include "terminal/completion_ranking.hpp"
#include "terminal/terminal_input_queue.hpp"
#include "terminal/working_directory.hpp"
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
std::atomic<std::uint64_t> next_completion_pane_id{};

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

// 目录候选必须等本轮只读校验通过才能显示；明文跟随请求生命周期擦除。
struct CompletionCandidateBatch {
    struct Entry {
        std::string command;
        bool from_cache{};
        std::array<std::optional<std::size_t>, 5> validation_indices{};
        terminal::CompletionRankingFeedback::Token feedback;
    };
    storage::SensitiveDataLease sensitive;
    std::vector<Entry> entries;
    std::vector<CompletionValidationTarget> targets;
    std::uint64_t cache_revision{};
    // 全轮最多32个唯一目标，每次仍只提交5个；无效候选不占后续补足名额。
    static constexpr std::size_t kMaximumTargets = 32;
    static constexpr std::size_t kMaximumTargetBytes = 5 * 32768;
    std::size_t target_bytes{};
    std::vector<signed char> checked;
    std::vector<std::chrono::steady_clock::time_point> checked_at;
    std::chrono::steady_clock::time_point first_checked{}, deadline{};
    std::vector<std::size_t> NextTargets(bool cache_current = true) {
        checked.resize(targets.size(), -1);
        checked_at.resize(targets.size());
        const auto now = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < checked.size(); ++i)
            if (checked[i] == 1 && checked_at[i] != std::chrono::steady_clock::time_point{} &&
                now >= checked_at[i] + std::chrono::seconds(2))
                checked[i] = 0; // 慢批次不能让过期项占据前五名，也不反复验证同一目标。
        std::vector<std::size_t> next;
        std::size_t ready{};
        for (const auto& entry : entries) {
            if (entry.from_cache && !cache_current)
                continue;
            if (std::ranges::any_of(entry.validation_indices, [&](auto i) {
                    return i && checked[*i] == 0;
                }))
                continue;
            bool complete = true;
            for (const auto i : entry.validation_indices)
                if (i && checked[*i] < 0) {
                    complete = false;
                    if (std::ranges::find(next, *i) == next.end()) {
                        next.push_back(*i);
                        if (next.size() == 5)
                            return next;
                    }
                }
            if (complete && ++ready == 5)
                break;
        }
        return next;
    }
    std::vector<bool> Validated() const {
        std::vector<bool> values;
        values.reserve(checked.size());
        for (auto value : checked)
            values.push_back(value == 1);
        return values;
    }
    // 同路径且校验语义相同的候选共用一个本轮结果；配额按唯一目标计算，不跨轮缓存。
    // 配额不足会回滚该候选新增的目标；分配异常由查询入口中止整轮，不继续使用此批次。
    bool AddTargets(std::span<const terminal::CompletionPathCandidate> paths,
                    std::array<std::optional<std::size_t>, 5>& indices) {
        indices = {};
        if (paths.size() > indices.size())
            return false;
        if (targets.empty())
            targets.reserve(kMaximumTargets); // 仅路径查询分配；避免扩容搬移路径明文。
        const auto previous_size = targets.size();
        for (std::size_t index = 0; index < paths.size(); ++index) {
            const auto& path = paths[index];
            const bool directory = path.kind == terminal::CompletionPathKind::Directory ||
                                   (path.kind == terminal::CompletionPathKind::FileArgument &&
                                    path.path.ends_with('/'));
            CompletionValidationTarget target{
                path.path,
                directory ? transfer::FileKind::Directory : transfer::FileKind::Regular,
                path.kind == terminal::CompletionPathKind::FileArgument,
                path.requirement};
            const auto found = std::find(targets.begin(), targets.end(), target);
            if (found != targets.end()) {
                indices[index] = static_cast<std::size_t>(found - targets.begin());
            } else if (targets.size() < kMaximumTargets &&
                       target.path.size() <= kMaximumTargetBytes - target_bytes) {
                indices[index] = targets.size();
                targets.push_back(std::move(target));
                target_bytes += targets.back().path.size();
            } else {
                while (targets.size() > previous_size) {
                    auto& text = targets.back().path;
                    target_bytes -= text.size();
                    if (!text.empty())
                        SecureZeroMemory(text.data(), text.size());
                    targets.pop_back();
                }
                indices = {};
                return false;
            }
        }
        return true;
    }
    ~CompletionCandidateBatch() {
        for (auto& entry : entries)
            if (!entry.command.empty())
                SecureZeroMemory(entry.command.data(), entry.command.size());
        for (auto& target : targets)
            if (!target.path.empty())
                SecureZeroMemory(target.path.data(), target.path.size());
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
    bool has_path_suggestions{};
    std::shared_ptr<std::atomic_bool> history_query_cancel;
    std::weak_ptr<int> history_query_lifetime;
    std::uint64_t history_query_serial{};
    const std::uint64_t completion_pane_id{
        next_completion_pane_id.fetch_add(1, std::memory_order_relaxed) + 1};
    std::uint64_t validation_generation{};
    std::string completion_home;
    std::weak_ptr<int> home_query_lifetime;
    std::shared_ptr<ui::TerminalCompletionSnapshot> history_query_snapshot;
    std::mutex command_mutex;
    std::shared_ptr<terminal::TerminalInputQueue> input{
        std::make_shared<terminal::TerminalInputQueue>(kMaximumQueuedInput)};
    std::optional<std::pair<std::uint32_t, std::uint32_t>> resize;
    std::unique_ptr<ssh::NetworkReactor> reactor;
    ssh::ReactorTaskHandle task;

    void CancelHistoryQuery() noexcept {
        if (history_query_cancel)
            history_query_cancel->store(true, std::memory_order_release);
        history_query_cancel.reset();
        history_query_pending = false;
        history_query_snapshot.reset();
    }
    ~PaneSession() {
        CancelHistoryQuery();
    }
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
    // 在持有 SOCKET 前完成可分配的配置复制，接管时只做 noexcept 移动。
    auto adopted_config = config;
    // DNS 可能返回 IPv4/IPv6 多个候选；在统一截止时间内依次尝试非阻塞 connect，
    // 每次等待同时监听 Reactor 唤醒事件，使关闭窗格可以立即终止连接尝试。
    const auto deadline = std::chrono::steady_clock::now() + config.connect_timeout;
    auto addresses = ssh::ResolveSocketAddresses(config.host, config.port, deadline, [&] {
        return cancellation.is_cancelled();
    });
    if (!addresses)
        return addresses.status();
    for (const auto& address : addresses.value()) {
        if (cancellation.is_cancelled()) {
            return CancelledStatus();
        }
        if (std::chrono::steady_clock::now() >= deadline)
            break;
        const SOCKET candidate = socket(address.family, address.socket_type, address.protocol);
        if (candidate == INVALID_SOCKET) {
            continue;
        }
        u_long nonblocking = 1;
        if (ioctlsocket(candidate, FIONBIO, &nonblocking) != 0) {
            closesocket(candidate);
            continue;
        }
        const int connected =
            ::connect(candidate, address.native_address(), address.address_length);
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
                    static_cast<std::uintptr_t>(candidate), true, std::move(adopted_config));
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
    const std::function<bool(const storage::ServerProfile&, const ssh::HostKeyInfo&)>&
        host_key_approval,
    TerminalAuthentication authentication,
    HWND owner,
    bool reconnecting,
    std::function<void(ui::ViewPhase)> notify_state,
    HistoryReadyCallback history_ready,
    std::function<Result<std::shared_ptr<ssh::SshSession>>()> connect_override = {},
    std::function<HWND()> current_owner = {}) {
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
        ui_dispatcher->post([decision,
                             profile,
                             host_key = inspected.value(),
                             host_key_approval,
                             owner,
                             current_owner] {
            bool approved = false;
            try {
                // 连接期间标签可能已迁移；只在实际显示确认时于UI线程解析当前宿主。
                const HWND target = current_owner ? current_owner() : owner;
                if (IsWindow(target) && host_key_approval)
                    approved = host_key_approval(profile, host_key);
            } catch (...) {} // 失败也必须完成决策屏障，不能让网络任务永久等待。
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
        authentication_status = session->authenticate(
            ssh::AgentAuth{authentication.username}, config.io_timeout, [cancellation] {
                return cancellation.is_cancelled();
            });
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

    terminal::TerminalInputDispatch input_dispatch;

    Status final_status = Status::ok();
    while (!cancellation.is_cancelled() && !pane.close_requested.load(std::memory_order_acquire) &&
           !io.eof()) {
        std::optional<std::pair<std::uint32_t, std::uint32_t>> resize;
        (void)input_dispatch.Prepare(*pane.input);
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

        if (!input_dispatch.empty() && !io.write_pending()) {
            // 不替换已交给库重试的缓冲；确认稳定复制后才提交共用调度器的进度。
            const auto chunk = input_dispatch.Next();
            if (auto status = io.Write(chunk); !status) {
                final_status = status;
                break;
            }
            input_dispatch.Commit(chunk.size());
        }

        if (cancellation.is_cancelled() || pane.close_requested.load(std::memory_order_acquire))
            break;
        const bool output_paused = pane.terminal->output_backpressured();
        io.SetOutputPaused(output_paused);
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
        auto wait_duration =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds(30));
        if (progress.next_deadline) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                *progress.next_deadline - std::chrono::steady_clock::now());
            if (remaining <= std::chrono::milliseconds::zero())
                continue;
            wait_duration = (std::min)(wait_duration, remaining);
        }
        if (output_paused && !progress.pinned && !progress.retiring) {
            // 低水位恢复、输入、resize及取消共用Reactor的持久通知队列。等待前再
            // 核对水位；只等通知而不监听持续可读的socket，也不暂停待重试的native。
            // 已入队的粘贴后续片、刚到的输入和未用完预算的短写无需新通知；若在此
            // 睡眠，会把它们错误延迟到下个保活截止时间。
            if (io.write_pending() || !input_dispatch.empty() || !pane.input->empty())
                continue;
            if (pane.terminal->output_backpressured())
                (void)reactor.wait_for_notification(wait_duration, cancellation);
            continue;
        }
        if (progress.made_progress || (!input_dispatch.empty() && !io.write_pending()))
            continue;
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
    std::function<std::shared_ptr<terminal::CommandHistoryService>()> history_provider;
    std::shared_ptr<terminal::CachedPathCompletion> cached_paths;
    std::shared_ptr<CompletionValidationService> completion_validation;
    terminal::CompletionRankingFeedback completion_feedback;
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

    // 补全协调 1/4：绑定当前标签的采集/查询能力；会话重建时撤销上一次的所有代次。
    void ConfigureClientHistory(PaneSession& pane) {
        if (!command_history && history_provider && !pane.history_revoked &&
            !pane.history_context.server_id.empty() &&
            pane.state.load(std::memory_order_acquire) == PaneConnectionState::Connected) {
            try {
                command_history = history_provider();
            } catch (...) {
                // 历史初始化失败不能中断已经连接成功的终端；仅停用本轮补全能力。
                OutputDebugStringW(L"SLink: lazy command history initialization deferred.\n");
            }
        }
        pane.CancelHistoryQuery();
        if (completion_validation)
            completion_validation->Cancel(pane.completion_pane_id);
        pane.history_query_pending = false;
        pane.history_query_snapshot.reset();
        pane.home_query_lifetime.reset();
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
        terminal->EnableClientCompletionWithContext(
            true,
            [this, weak_controller, weak_pane, terminal, generation](
                terminal::SubmittedClientCommand submitted) {
                auto& command = submitted.command;
                if (weak_controller.expired() || weak_pane.expired()) {
                    SecureZeroMemory(command.data(), command.size());
                    return;
                }
                auto* current = Find(*terminal);
                if (current && current->generation == generation && !current->history_revoked &&
                    command_history && command_history->preferences().enabled &&
                    current->state.load(std::memory_order_acquire) ==
                        PaneConnectionState::Connected) {
                    // 入队时和新prompt出现时是两个不同边界：rm执行途中，其他标签可能
                    // 再次验证到旧文件；结束时必须再撤销一次，不能把两次通知合并掉。
                    InvalidateRelatedValidation(current->profile.id, current->terminal);
                    completion_feedback.Accept(completion_feedback.MakeToken(
                        current->history_context, submitted.directory.path, command));
                    (void)command_history->Record(
                        current->history_context, submitted.directory.path, std::move(command));
                }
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
        pane->completion_home.clear();
        ConfigureClientHistory(*pane);
    }

    void QueryHistory(PaneSession& pane) noexcept {
        try {
            QueryHistoryImpl(pane);
        } catch (...) {
            pane.CancelHistoryQuery();
            pane.history_query_pending = false;
            pane.history_query_lifetime.reset();
            ++pane.history_query_serial;
            pane.terminal->ClearCompletionSuggestion();
            OutputDebugStringW(L"SLink: completion query was not accepted.\n");
        }
    }

    void InvalidateRelatedValidation(std::string_view server_id,
                                     ui::TerminalControl* origin = nullptr) {
        if (completion_validation)
            completion_validation->InvalidateResults(server_id);
        for (auto& pane : sessions) {
            if (pane->profile.id != server_id)
                continue;
            // 同服务器的提交仍使路径结果失效，但不能闪掉别的标签已发布的纯命令建议。
            // 历史仍在查询中时尚不知是否含路径，按保守策略撤销；配置/文件事件无origin。
            if (origin && pane->terminal != origin && !pane->history_query_pending &&
                !pane->has_path_suggestions)
                continue;
            ++pane->validation_generation;
            pane->CancelHistoryQuery();
            ++pane->history_query_serial;
            pane->history_query_pending = false;
            pane->history_query_snapshot.reset();
            pane->terminal->ClearCompletionSuggestion();
            pane->has_path_suggestions = false;
        }
    }

    // 补全协调 2/4：统一新旧结果判定。异步查询、显示与接受均须通过同一会话边界。
    bool QueryIsCurrent(PaneSession& pane,
                        std::uint64_t generation,
                        std::uint64_t serial,
                        std::uint64_t history_revision,
                        std::uint64_t validation_generation,
                        const ui::TerminalCompletionSnapshot& expected) {
        if (!command_history || pane.generation != generation ||
            pane.history_query_serial != serial || pane.history_revoked ||
            pane.validation_generation != validation_generation ||
            !command_history->preferences().enabled ||
            command_history->revision() != history_revision ||
            pane.state.load(std::memory_order_acquire) != PaneConnectionState::Connected)
            return false;
        const auto now = pane.terminal->CaptureClientCompletion();
        return now && now->input_revision == expected.input_revision &&
               now->tracker_revision == expected.tracker_revision &&
               now->output_generation == expected.output_generation &&
               now->model_generation == expected.model_generation &&
               now->transport.generation == expected.transport.generation &&
               now->prefix == expected.prefix && now->directory == expected.directory;
    }

    void EnsureCompletionHome(PaneSession& pane) {
        if (!completion_validation || !pane.completion_home.empty() ||
            !pane.home_query_lifetime.expired())
            return;
        // 新Shell/用户上下文已撤销认证home资格时，SFTP仍只能返回原账户home。
        // 不为必然无法用于当前补全的路径额外建连，迟到回调也由tracker资格约束。
        if (!pane.terminal->completion_working_directory().home_context_trusted)
            return;
        const auto generation = pane.generation;
        const std::weak_ptr weak_controller = callback_lifetime;
        const std::weak_ptr weak_pane = pane.lifetime;
        auto* terminal = pane.terminal;
        const auto lease = std::make_shared<int>(0);
        pane.home_query_lifetime = lease;
        (void)completion_validation->Request(
            pane.completion_pane_id,
            {pane.profile, pane.history_context, 0},
            {},
            [this, weak_controller, weak_pane, terminal, generation, lease](auto result) {
                if (weak_controller.expired() || weak_pane.expired())
                    return;
                auto* current = Find(*terminal);
                if (!current || current->generation != generation || current->history_revoked ||
                    !command_history || !command_history->preferences().enabled)
                    return;
                current->home_query_lifetime.reset();
                if (result.status && !result.verified_home.empty() &&
                    result.verified_home.front() == '/') {
                    current->completion_home = std::move(result.verified_home);
                    terminal->SetCompletionVerifiedHomeDirectory(current->completion_home);
                    terminal->RequestCompletionQuery();
                }
            });
    }

    // 补全协调 3/4：发布只读覆盖层；接受时再核对快照，后缀仍走原有终端输入 FIFO。
    void PublishCandidates(PaneSession& pane,
                           std::uint64_t generation,
                           std::uint64_t serial,
                           std::uint64_t revision,
                           std::uint64_t validation_generation,
                           const std::shared_ptr<ui::TerminalCompletionSnapshot>& snapshot,
                           const std::shared_ptr<CompletionCandidateBatch>& batch,
                           const std::vector<bool>& validated,
                           bool final = true,
                           std::chrono::steady_clock::time_point validated_at = {}) {
        if (!QueryIsCurrent(pane, generation, serial, revision, validation_generation, *snapshot)) {
            if (pane.generation == generation && pane.history_query_serial == serial) {
                pane.history_query_pending = false;
                pane.history_query_snapshot.reset();
                pane.terminal->RequestCompletionQuery();
            }
            return;
        }
        if (final) {
            pane.history_query_pending = false;
            pane.history_query_snapshot.reset();
        }
        auto prefix = WideToUtf8(snapshot->prefix);
        SecretTextGuard prefix_guard{prefix};
        const std::weak_ptr weak_controller = callback_lifetime;
        const std::weak_ptr weak_pane = pane.lifetime;
        auto* terminal = pane.terminal;
        std::vector<ui::TerminalControl::CompletionSuggestion> candidates;
        bool has_paths{};
        candidates.reserve(batch->entries.size());
        for (const auto& entry : batch->entries) {
            if (std::ranges::any_of(entry.validation_indices, [&](const auto index) {
                    return index && (*index >= validated.size() || !validated[*index]);
                }))
                continue;
            if (entry.from_cache &&
                (!cached_paths || cached_paths->revision() != batch->cache_revision))
                continue;
            auto suffix = Utf8ToWide(std::string_view(entry.command).substr(prefix.size()));
            SecretWideTextGuard suffix_guard{suffix};
            if (!terminal->CanDisplayCompletionSuggestion(suffix))
                continue;
            auto owned_suffix = std::make_shared<HistoryCandidateSuffix>(suffix);
            const bool path_candidate =
                std::ranges::any_of(entry.validation_indices, [](const auto index) {
                    return index.has_value();
                });
            auto entry_checked_at = std::chrono::steady_clock::time_point::max();
            for (auto i : entry.validation_indices)
                if (i && *i < batch->checked_at.size())
                    entry_checked_at = (std::min)(entry_checked_at, batch->checked_at[*i]);
            if (entry_checked_at == std::chrono::steady_clock::time_point::max())
                entry_checked_at = validated_at;
            const auto expires_at = path_candidate ? entry_checked_at + std::chrono::seconds(2)
                                                   : std::chrono::steady_clock::time_point{};
            has_paths |= path_candidate;
            candidates.emplace_back(
                owned_suffix->text,
                [this,
                 weak_controller,
                 weak_pane,
                 terminal,
                 generation,
                 serial,
                 revision,
                 validation_generation,
                 snapshot,
                 owned_suffix,
                 expires_at,
                 from_cache = entry.from_cache,
                 feedback = entry.feedback,
                 cache_revision = batch->cache_revision](std::uint64_t) {
                    if (weak_controller.expired() || weak_pane.expired() ||
                        (expires_at != std::chrono::steady_clock::time_point{} &&
                         std::chrono::steady_clock::now() >= expires_at))
                        return false;
                    auto* active = Find(*terminal);
                    if (!active || active->generation != generation ||
                        active->history_query_serial != serial || active->history_revoked ||
                        active->validation_generation != validation_generation ||
                        !command_history || !command_history->preferences().enabled ||
                        command_history->revision() != revision ||
                        (from_cache &&
                         (!cached_paths || cached_paths->revision() != cache_revision)) ||
                        active->state.load(std::memory_order_acquire) !=
                            PaneConnectionState::Connected)
                        return false;
                    const bool accepted = terminal->TryAcceptClientCompletion(
                        *snapshot,
                        owned_suffix->text,
                        [input = active->input](std::string_view bytes) {
                            return input->Push(bytes);
                        });
                    if (accepted) {
                        completion_feedback.Accept(feedback);
                        active->task.notify(); // 后缀与紧随的Enter仍走同一FIFO，不等待网络。
                    }
                    return accepted;
                },
                [this,
                 weak_controller,
                 weak_pane,
                 terminal,
                 generation,
                 serial,
                 revision,
                 validation_generation,
                 snapshot,
                 feedback = entry.feedback,
                 from_cache = entry.from_cache,
                 cache_revision = batch->cache_revision](std::uint64_t offered) {
                    if (weak_controller.expired() || weak_pane.expired() ||
                        offered != snapshot->input_revision)
                        return;
                    auto* active = Find(*terminal);
                    // Esc 已清覆盖层并递增输入代次，不能再以 QueryIsCurrent 检查旧代次。
                    // 仍必须核对会话、历史/验证代次及目录，迟到或撤销的建议不记拒绝。
                    if (active && active->generation == generation &&
                        active->history_query_serial == serial && !active->history_revoked &&
                        active->validation_generation == validation_generation &&
                        active->state.load(std::memory_order_acquire) ==
                            PaneConnectionState::Connected &&
                        command_history && command_history->preferences().enabled &&
                        command_history->revision() == revision &&
                        (!from_cache ||
                         (cached_paths && cached_paths->revision() == cache_revision)) &&
                        terminal->completion_working_directory() == snapshot->directory &&
                        terminal->transport_snapshot().generation == snapshot->transport.generation)
                        completion_feedback.Reject(feedback);
                });
            candidates.back().expires_at = expires_at;
        }
        pane.has_path_suggestions = has_paths;
        terminal->SetCompletionSuggestions(
            std::move(candidates), snapshot->input_revision, snapshot->prefix);
    }

    // 逐批补足排序靠前的有效候选。每批5目标、整轮32目标，2秒后不再开启新批次。
    void ContinuePathValidation(PaneSession& pane,
                                std::uint64_t generation,
                                std::uint64_t serial,
                                std::uint64_t revision,
                                std::uint64_t validation_generation,
                                std::shared_ptr<ui::TerminalCompletionSnapshot> snapshot,
                                std::shared_ptr<CompletionCandidateBatch> batch,
                                std::shared_ptr<int> query_lifetime) {
        if (!QueryIsCurrent(pane, generation, serial, revision, validation_generation, *snapshot)) {
            PublishCandidates(pane,
                              generation,
                              serial,
                              revision,
                              validation_generation,
                              snapshot,
                              batch,
                              {},
                              true);
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (batch->deadline == std::chrono::steady_clock::time_point{})
            batch->deadline = now + std::chrono::seconds(2);
        auto indices =
            batch->NextTargets(cached_paths && cached_paths->revision() == batch->cache_revision);
        const bool final = indices.empty() || now >= batch->deadline;
        PublishCandidates(pane,
                          generation,
                          serial,
                          revision,
                          validation_generation,
                          snapshot,
                          batch,
                          batch->Validated(),
                          final,
                          batch->first_checked);
        if (final)
            return;
        std::vector<CompletionValidationTarget> targets;
        for (auto i : indices)
            targets.push_back(batch->targets[i]);
        const std::weak_ptr weak_controller = callback_lifetime;
        const std::weak_ptr weak_pane = pane.lifetime;
        auto* terminal = pane.terminal;
        const bool accepted = completion_validation->Request(
            pane.completion_pane_id,
            {pane.profile, pane.history_context, 0},
            std::move(targets),
            [this,
             weak_controller,
             weak_pane,
             terminal,
             generation,
             serial,
             revision,
             validation_generation,
             snapshot,
             batch,
             query_lifetime,
             indices = std::move(indices)](auto result) {
                if (weak_controller.expired() || weak_pane.expired())
                    return;
                auto* active = Find(*terminal);
                if (!active)
                    return;
                if (!QueryIsCurrent(
                        *active, generation, serial, revision, validation_generation, *snapshot)) {
                    PublishCandidates(*active,
                                      generation,
                                      serial,
                                      revision,
                                      validation_generation,
                                      snapshot,
                                      batch,
                                      {},
                                      true);
                    return;
                }
                active->home_query_lifetime.reset();
                if (result.status && result.valid.size() == indices.size()) {
                    if (batch->first_checked == std::chrono::steady_clock::time_point{})
                        batch->first_checked = result.validated_at;
                    else
                        batch->first_checked =
                            (std::min)(batch->first_checked, result.validated_at);
                    for (std::size_t n = 0; n < indices.size(); ++n) {
                        batch->checked[indices[n]] = result.valid[n] ? 1 : 0;
                        batch->checked_at[indices[n]] = result.validated_at;
                    }
                    if (!result.verified_home.empty() && result.verified_home.front() == '/' &&
                        active->completion_home != result.verified_home) {
                        active->completion_home = std::move(result.verified_home);
                        terminal->SetCompletionVerifiedHomeDirectory(active->completion_home);
                    }
                    ContinuePathValidation(*active,
                                           generation,
                                           serial,
                                           revision,
                                           validation_generation,
                                           snapshot,
                                           batch,
                                           query_lifetime);
                } else {
                    PublishCandidates(*active,
                                      generation,
                                      serial,
                                      revision,
                                      validation_generation,
                                      snapshot,
                                      batch,
                                      batch->Validated(),
                                      true,
                                      batch->first_checked);
                }
            });
        if (!accepted)
            PublishCandidates(pane,
                              generation,
                              serial,
                              revision,
                              validation_generation,
                              snapshot,
                              batch,
                              batch->Validated(),
                              true,
                              batch->first_checked);
    }

    // 补全协调 4/4：合并历史/目录缓存/内置命令，排序去重后执行本轮元数据校验。
    void QueryHistoryImpl(PaneSession& pane) {
        if (!command_history || !command_history->preferences().enabled || pane.history_revoked ||
            pane.history_context.server_id.empty() || pane.input->state().activity_exhausted ||
            pane.state.load(std::memory_order_acquire) != PaneConnectionState::Connected)
            return;
        auto captured = pane.terminal->CaptureClientCompletion();
        if (!captured) {
            pane.CancelHistoryQuery();
            return;
        }
        if (pane.history_query_pending && !pane.history_query_lifetime.expired() &&
            pane.history_query_snapshot &&
            pane.history_query_snapshot->input_revision == captured->input_revision &&
            pane.history_query_snapshot->directory == captured->directory)
            return;
        pane.CancelHistoryQuery();
        auto snapshot = std::make_shared<ui::TerminalCompletionSnapshot>(std::move(*captured));
        auto prefix = WideToUtf8(snapshot->prefix);
        SecretTextGuard prefix_guard{prefix};
        // 只在路径语义确实需要 home 时建元数据连接；普通命令和空提示符不触网。
        // 用虚拟绝对目录做纯语法探测，不执行命令，也不把探测结果用于实际验证。
        if (pane.completion_home.empty() &&
            (!snapshot->directory.usable() || prefix.find('~') != std::string::npos)) {
            auto probe = prefix + "__slink_path_probe__";
            SecretTextGuard wipe_probe{probe};
            const auto paths = terminal::AnalyzeCompletionPathTargets(
                probe,
                {"/", terminal::WorkingDirectoryConfidence::Explicit, 0},
                "/__slink_home_a__");
            const auto alternate = terminal::AnalyzeCompletionPathTargets(
                probe,
                {"/", terminal::WorkingDirectoryConfidence::Explicit, 0},
                "/__slink_home_b__");
            bool needs_home{};
            for (std::size_t index = 0; index < paths.size(); ++index)
                if (paths[index].kind != terminal::CompletionPathKind::Unsupported &&
                    ((paths[index].relative && !snapshot->directory.usable()) ||
                     (index < alternate.size() && paths[index].path != alternate[index].path)))
                    needs_home = true;
            if (needs_home)
                EnsureCompletionHome(pane);
        }
        const auto generation = pane.generation;
        const auto revision = command_history->revision();
        const auto validation_generation = pane.validation_generation;
        const auto serial = ++pane.history_query_serial;
        const std::weak_ptr weak_controller = callback_lifetime;
        const std::weak_ptr weak_pane = pane.lifetime;
        auto* terminal = pane.terminal;
        const auto query_lifetime = std::make_shared<int>(0);
        pane.history_query_lifetime = query_lifetime;
        pane.history_query_snapshot = snapshot;
        pane.history_query_pending = true;
        const auto query_cancel = std::make_shared<std::atomic_bool>(false);
        pane.history_query_cancel = query_cancel;
        const bool queued = command_history->Suggest(
            terminal::HistorySuggestionScope{pane.history_context},
            snapshot->directory.path,
            prefix,
            [this,
             weak_controller,
             weak_pane,
             terminal,
             generation,
             revision,
             serial,
             validation_generation,
             snapshot,
             query_cancel,
             query_lifetime,
             dispatcher = ui_dispatcher](auto result) mutable {
                HistoryResultGuard wipe{result};
                if (weak_controller.expired() || weak_pane.expired() || query_cancel->load())
                    return;
                auto reply = std::make_shared<HistorySuggestionReply>(std::move(result));
                dispatcher->post([this,
                                  weak_controller,
                                  weak_pane,
                                  terminal,
                                  generation,
                                  revision,
                                  serial,
                                  validation_generation,
                                  snapshot,
                                  query_lifetime,
                                  reply]() {
                    if (weak_controller.expired() || weak_pane.expired())
                        return;
                    auto* current = Find(*terminal);
                    if (!current || current->generation != generation ||
                        current->history_query_serial != serial)
                        return;
                    if (!QueryIsCurrent(*current,
                                        generation,
                                        serial,
                                        revision,
                                        validation_generation,
                                        *snapshot)) {
                        current->history_query_pending = false;
                        current->history_query_snapshot.reset();
                        terminal->RequestCompletionQuery();
                        return;
                    }
                    auto prefix = WideToUtf8(snapshot->prefix);
                    SecretTextGuard prefix_guard{prefix};
                    auto batch = std::make_shared<CompletionCandidateBatch>();
                    // 先确定缓存来源，防止重复历史优先入队后丢失末参数的路径语义。
                    std::vector<std::string> cached_candidates;
                    CommandCandidatesGuard wipe_cached{cached_candidates};
                    if (cached_paths) {
                        batch->cache_revision = cached_paths->revision();
                        cached_candidates = cached_paths->Suggest(
                            current->history_context, prefix, snapshot->directory.path, 32);
                        if (batch->cache_revision != cached_paths->revision()) {
                            for (auto& command : cached_candidates)
                                SecureZeroMemory(command.data(), command.size());
                            cached_candidates.clear();
                        }
                    }
                    struct RankedInput {
                        const std::string* command{};
                        bool from_cache{}, from_history{}, same_directory{};
                        std::string_view origin_directory;
                        terminal::CompletionRankingFeedback::Token feedback;
                        std::uint8_t penalty{}, frequency{};
                        std::int64_t last_used{};
                    };
                    std::vector<RankedInput> inputs;
                    inputs.reserve(terminal::CommandHistoryService::kMaximumSuggestionCandidates +
                                   cached_candidates.size() + 5);
                    const auto add_input = [&](const std::string& command,
                                               bool from_cache,
                                               std::string_view origin,
                                               bool from_history = false,
                                               std::uint64_t uses = 1,
                                               std::int64_t last_used = 0) {
                        const bool same_directory =
                            !snapshot->directory.path.empty() && origin == snapshot->directory.path;
                        const auto existing = std::ranges::find_if(inputs, [&](const auto& item) {
                            return *item.command == command;
                        });
                        // 先合并来源，避免重复命令反复散列/转码。缓存来源仍须保留，
                        // 不能因另一目录的同名历史排在前面，就丢掉当前目录的有效候选。
                        if (existing != inputs.end()) {
                            existing->from_cache |= from_cache;
                            if (same_directory && !existing->same_directory) {
                                existing->origin_directory = origin;
                                existing->from_history = from_history;
                            }
                            existing->same_directory |= same_directory;
                            existing->frequency = std::max(
                                existing->frequency, terminal::CompletionFrequencyWeight(uses));
                            existing->last_used = std::max(existing->last_used, last_used);
                            return;
                        }
                        inputs.push_back({&command,
                                          from_cache,
                                          from_history,
                                          same_directory,
                                          origin,
                                          {},
                                          0,
                                          terminal::CompletionFrequencyWeight(uses),
                                          last_used});
                    };
                    if (reply->result)
                        for (const auto& item : reply->result.value())
                            add_input(item.command,
                                      std::ranges::find(cached_candidates, item.command) !=
                                          cached_candidates.end(),
                                      item.cwd,
                                      true,
                                      item.use_count,
                                      item.last_used);
                    for (const auto& item : cached_candidates)
                        add_input(item, true, {});
                    auto builtins = terminal::CompleteBuiltinCommands(prefix, 5);
                    CommandCandidatesGuard wipe_builtins{builtins};
                    for (const auto& item : builtins)
                        add_input(item, false, {});
                    std::vector<std::string_view> ranking_commands;
                    ranking_commands.reserve(inputs.size());
                    for (const auto& item : inputs)
                        ranking_commands.emplace_back(*item.command);
                    const auto feedback = completion_feedback.EvaluateBatch(
                        current->history_context, snapshot->directory.path, ranking_commands);
                    if (feedback.size() == inputs.size())
                        for (std::size_t index = 0; index < inputs.size(); ++index) {
                            inputs[index].feedback = feedback[index].token;
                            inputs[index].penalty = feedback[index].penalty;
                        }
                    // 先对全部来源排序，再分配最多五个元数据目标。否则被拒绝的路径可能
                    // 先耗尽校验预算，导致权重更高的候选根本没有机会参与本轮查询。
                    std::stable_sort(
                        inputs.begin(), inputs.end(), [](const auto& a, const auto& b) {
                            if (a.penalty != b.penalty)
                                return a.penalty < b.penalty;
                            if (a.same_directory != b.same_directory)
                                return a.same_directory;
                            if (a.frequency != b.frequency)
                                return a.frequency > b.frequency;
                            return a.last_used > b.last_used;
                        });
                    // 来源已被各自配额限制；一次预留避免增长时反复分配/搬移命令正文。
                    batch->entries.reserve(inputs.size());
                    std::size_t generic_count{};
                    const auto append = [&](const std::string& candidate,
                                            bool from_cache,
                                            std::string_view origin_directory,
                                            bool from_history,
                                            const terminal::CompletionRankingFeedback::Token&
                                                feedback) {
                        if (!candidate.starts_with(prefix) || candidate.size() <= prefix.size() ||
                            std::ranges::any_of(batch->entries, [&](const auto& item) {
                                return item.command == candidate;
                            }))
                            return;
                        auto suffix = Utf8ToWide(std::string_view(candidate).substr(prefix.size()));
                        SecretWideTextGuard suffix_wipe{suffix};
                        if (!terminal->CanDisplayCompletionSuggestion(suffix))
                            return;
                        const auto paths = terminal::AnalyzeCompletionPathTargets(
                            candidate, snapshot->directory, current->completion_home, from_cache);
                        // 不完整输入（例如尚未闭合的引号）可能无法作前缀语法探测，
                        // 此时由完整历史候选确认确实缺 home，再按需发起引导。
                        if (current->completion_home.empty() &&
                            std::ranges::any_of(paths, [](const auto& path) {
                                return path.kind != terminal::CompletionPathKind::Unsupported &&
                                       path.kind != terminal::CompletionPathKind::None &&
                                       path.path.empty();
                            }))
                            EnsureCompletionHome(*current);
                        if (paths.size() > 5 || std::ranges::any_of(paths, [](const auto& path) {
                                return path.kind == terminal::CompletionPathKind::Unsupported ||
                                       path.path.empty();
                            }))
                            return;
                        std::array<std::optional<std::size_t>, 5> validation_indices{};
                        if (!paths.empty()) {
                            if (from_history && !from_cache &&
                                std::ranges::any_of(paths,
                                                    [](const auto& path) {
                                                        return path.relative;
                                                    }) &&
                                (origin_directory.empty() ||
                                 origin_directory != snapshot->directory.path))
                                return;
                            if (!batch->AddTargets(paths, validation_indices))
                                return;
                        } else if (generic_count >= 5)
                            return;
                        else
                            ++generic_count;
                        auto& entry = batch->entries.emplace_back();
                        entry.command = candidate;
                        entry.from_cache = from_cache;
                        entry.validation_indices = validation_indices;
                        entry.feedback = feedback;
                    };
                    for (const auto& item : inputs)
                        append(*item.command,
                               item.from_cache,
                               item.origin_directory,
                               item.from_history,
                               item.feedback);
                    if (batch->targets.empty() || !completion_validation) {
                        PublishCandidates(*current,
                                          generation,
                                          serial,
                                          revision,
                                          validation_generation,
                                          snapshot,
                                          batch,
                                          {});
                        return;
                    }
                    ContinuePathValidation(*current,
                                           generation,
                                           serial,
                                           revision,
                                           validation_generation,
                                           snapshot,
                                           batch,
                                           query_lifetime);
                });
            },
            terminal::CommandHistoryService::kMaximumSuggestionCandidates,
            query_cancel);
        if (!queued) {
            pane.history_query_pending = false;
            pane.history_query_snapshot.reset();
        }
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
        pane->CancelHistoryQuery();
        pane->history_query_pending = false;
        pane->history_query_snapshot.reset();
        if (completion_validation)
            completion_validation->Cancel(pane->completion_pane_id);
        ++pane->history_query_serial;
        pane->history_context = {};
        pane->terminal->SetCompletionQueryCallback({});
        pane->terminal->SetOutputResumeCallback({});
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
        pane.CancelHistoryQuery();
        pane.terminal->SetCompletionQueryCallback({});
        pane.terminal->ResetClientCompletionSession();
        if (!authentication_provider)
            return;
        const std::weak_ptr<int> authentication_lifetime = callback_lifetime;
        const std::weak_ptr<int> authentication_pane = pane.lifetime;
        auto provider = authentication_provider;
        const auto authentication_profile = pane.profile;
        auto authentication = provider(*pane.terminal, authentication_profile);
        if (authentication_lifetime.expired() || authentication_pane.expired())
            return; // 凭据弹窗的模态消息循环可能已关闭此标签或整个控制器。
        if (!authentication) {
            if (authentication.status().code() != ErrorCode::cancelled)
                FeedStatus(pane.terminal, authentication.status().message(), true);
            pane.state.store(PaneConnectionState::FailedNonRetryable, std::memory_order_release);
            NotifyState(pane, ui::ViewPhase::Error, authentication.status().message());
            return;
        }
        pane.terminal->SetOutputResumeCallback({});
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
            // 闭包只保留Reactor的weak引用，不捕获Pane/Terminal；迟到通知安全失效。
            pane.terminal->SetOutputResumeCallback(reactor->make_waker());
            auto authentication_data =
                std::make_shared<TerminalAuthentication>(std::move(authentication).value());
            auto* pane_pointer = &pane;
            pane.task = pane.reactor->submit(
                [pane_pointer,
                 reactor,
                 profile = pane.profile,
                 known_hosts = known_hosts,
                 dispatcher = ui_dispatcher,
                 approval =
                     [approve = host_key_approval,
                      terminal = pane.terminal,
                      weak_lifetime,
                      weak_pane](const storage::ServerProfile& profile,
                                 const ssh::HostKeyInfo& key) {
                         return !weak_lifetime.expired() && !weak_pane.expired() && approve &&
                                approve(*terminal, profile, key);
                     },
                 current_owner = [terminal = pane.terminal, weak_lifetime, weak_pane]() -> HWND {
                     return weak_lifetime.expired() || weak_pane.expired()
                                ? nullptr
                                : GetAncestor(terminal->hwnd(), GA_ROOT);
                 },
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
                                              std::move(history_ready),
                                              {},
                                              std::move(current_owner));
                },
                [this, weak_lifetime, weak_pane, terminal = pane.terminal, generation](
                    ssh::ReactorTaskResult result) {
                    if (weak_lifetime.expired() || weak_pane.expired()) {
                        return;
                    }
                    OnAttemptComplete(terminal, generation, std::move(result));
                });
        } catch (const std::exception& error) {
            pane.terminal->SetOutputResumeCallback({});
            pane.state.store(PaneConnectionState::FailedNonRetryable, std::memory_order_release);
            NotifyState(pane, ui::ViewPhase::Error, L"无法启动 SSH 网络线程");
            FeedStatus(pane.terminal,
                       L"无法启动 SSH 网络线程：" + Utf8ToWide(error.what() ? error.what() : ""),
                       true);
        }
    }

    bool AdmitInput(PaneSession& pane, const ui::TerminalInputEvent event) {
        if (event.bytes.empty())
            return false;
        const auto state = pane.state.load(std::memory_order_acquire);
        if (state == PaneConnectionState::Closing ||
            state == PaneConnectionState::FailedNonRetryable ||
            (event.origin == ui::TerminalInputOrigin::Protocol &&
             state != PaneConnectionState::Connected))
            return false;
        const bool invalidates_prompt = event.origin == ui::TerminalInputOrigin::User &&
                                        (event.bytes == "\r" || event.bytes == "\n");
        const bool interrupt =
            event.origin == ui::TerminalInputOrigin::User && event.bytes == "\x03";
        if (!(interrupt ? pane.input->PushInterrupt()
                        : pane.input->Push(event.bytes, invalidates_prompt))) {
            pane.terminal->EnableClientCompletion(false);
            FeedStatus(pane.terminal, L"断线输入缓存已达到 1 MiB，后续输入已拒绝。", true);
            return false;
        }
        // 入队成功就是回执边界。先唤醒，后续补全缓存失效即使失败也不能延误中断，
        // 更不能向上报告“未入队”导致调用者重复提交。
        pane.task.notify();
        // 在入队成功边界撤销，不等待rm/mv结束或Shell下一次返回提示符。
        if (event.origin == ui::TerminalInputOrigin::User &&
            (interrupt || event.bytes.find_first_of("\r\n") != std::string_view::npos)) {
            try {
                InvalidateRelatedValidation(pane.profile.id, pane.terminal);
            } catch (...) {
                OutputDebugStringW(
                    L"SLink: input accepted; completion invalidation was deferred.\n");
            }
        }
        if (event.origin == ui::TerminalInputOrigin::User &&
            state == PaneConnectionState::DisconnectedReconnectable) {
            auto expected = PaneConnectionState::DisconnectedReconnectable;
            if (pane.state.compare_exchange_strong(
                    expected, PaneConnectionState::Reconnecting, std::memory_order_acq_rel)) {
                StartAttempt(pane, true);
                return true;
            }
        }
        pane.task.notify();
        return true;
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
            terminal.SetOutputResumeCallback({});
            return;
        }
        terminal.SetInputCallback({});
        terminal.SetResizeCallback({});
        terminal.SetOutputResumeCallback({});
        auto& pane = **it;
        pane.CancelHistoryQuery();
        if (completion_validation)
            completion_validation->Cancel(pane.completion_pane_id);
        pane.state.store(PaneConnectionState::Closing, std::memory_order_release);
        pane.close_requested.store(true, std::memory_order_release);
        {
            core::PerfScope cancel_timing("terminal_close_cancel");
            pane.task.notify();
            pane.task.cancel();
        }
        if (pane.reactor) {
            core::PerfScope join_timing("terminal_close_join");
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
    terminal.SetInputEnqueueCallback(
        [controller = impl_.get(), pane_pointer](const ui::TerminalInputEvent event) {
            return controller->AdmitInput(*pane_pointer, event);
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
    impl_->completion_feedback.Clear();
    impl_->command_history = std::move(history);
    InvalidateCommandSuggestions(true);
}

void TerminalSessionController::SetCommandHistoryServiceProvider(
    std::function<std::shared_ptr<terminal::CommandHistoryService>()> provider) {
    impl_->history_provider = std::move(provider);
    InvalidateCommandSuggestions();
}

void TerminalSessionController::SetCachedPathCompletion(
    std::shared_ptr<terminal::CachedPathCompletion> cache) {
    impl_->cached_paths = std::move(cache);
    InvalidateCommandSuggestions();
}

void TerminalSessionController::SetCompletionValidationService(
    std::shared_ptr<CompletionValidationService> service) {
    if (impl_->completion_validation)
        for (const auto& pane : impl_->sessions)
            impl_->completion_validation->Cancel(pane->completion_pane_id);
    impl_->completion_validation = std::move(service);
    InvalidateCommandSuggestions();
}

void TerminalSessionController::InvalidateCompletionValidation(std::string_view server_id) {
    impl_->completion_feedback.RemoveServer(server_id);
    impl_->InvalidateRelatedValidation(server_id);
    for (auto& pane : impl_->sessions) {
        if (pane->profile.id != server_id)
            continue;
        pane->completion_home.clear();
        pane->home_query_lifetime.reset();
        pane->terminal->SetCompletionVerifiedHomeDirectory({});
        if (impl_->completion_validation)
            impl_->completion_validation->Cancel(pane->completion_pane_id);
    }
}

void TerminalSessionController::InvalidateCommandSuggestions(bool history_changed) {
    if (history_changed || !impl_->command_history ||
        !impl_->command_history->preferences().enabled)
        impl_->completion_feedback.Clear();
    for (auto& pane : impl_->sessions)
        impl_->ConfigureClientHistory(*pane);
}

void TerminalSessionController::RevokeCommandHistory(std::string_view server_id) {
    impl_->completion_feedback.RemoveServer(server_id);
    for (auto& pane : impl_->sessions) {
        if (pane->profile.id != server_id)
            continue;
        pane->history_revoked = true;
        impl_->ConfigureClientHistory(*pane);
    }
}

} // namespace SLink::app
