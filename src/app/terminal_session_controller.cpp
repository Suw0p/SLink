#include "core/logging.hpp"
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

namespace SLink::app
{
namespace
{

constexpr std::size_t nKMinimumPtyRows = 2;
constexpr std::size_t nKMinimumPtyColumns = 8;
constexpr auto tKKeepaliveInterval = std::chrono::seconds(60);
constexpr std::size_t nKMaximumQueuedInput = 1U * 1024U * 1024U;
std::atomic<std::uint64_t> nNextCompletionPaneId{};

// 对实际传给 SSH 的 string 擦除，不依赖另一个已被复制的中间字符串。
struct SecretTextGuard
{
    std::string &text;
    ~SecretTextGuard()
    {
        if (!text.empty())
        {
            SecureZeroMemory(text.data(), text.size());
        }
    }
};

struct THistoryCandidateSuffix
{
    storage::SensitiveDataLease m_tSensitive;
    std::wstring text;
    explicit THistoryCandidateSuffix(std::wstring_view sValue) : text(sValue)
    {
    }
    ~THistoryCandidateSuffix()
    {
        if (!text.empty())
        {
            SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
        }
    }
};

struct THistorySuggestionReply
{
    storage::SensitiveDataLease m_tSensitive;
    storage::StorageResult<std::vector<terminal::CommandHistoryItem>> m_arResult;
    explicit THistorySuggestionReply(storage::StorageResult<std::vector<terminal::CommandHistoryItem>> arValue)
        : m_arResult(std::move(arValue))
    {
    }
    ~THistorySuggestionReply()
    {
        if (m_arResult)
        {
            for (auto &tItem : m_arResult.value())
            {
                SecureZeroMemory(tItem.command.data(), tItem.command.size());
                SecureZeroMemory(tItem.cwd.data(), tItem.cwd.size());
            }
        }
    }
};

struct THistoryResultGuard
{
    storage::StorageResult<std::vector<terminal::CommandHistoryItem>> &m_arResult;
    ~THistoryResultGuard()
    {
        if (m_arResult)
        {
            for (auto &tItem : m_arResult.value())
            {
                SecureZeroMemory(tItem.command.data(), tItem.command.size());
                SecureZeroMemory(tItem.cwd.data(), tItem.cwd.size());
            }
        }
    }
};

struct TSecretWideTextGuard
{
    std::wstring &text;
    ~TSecretWideTextGuard()
    {
        if (!text.empty())
        {
            SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
        }
    }
};

struct TCommandCandidatesGuard
{
    std::vector<std::string> &m_arCommands;
    ~TCommandCandidatesGuard()
    {
        for (auto &tCommand : m_arCommands)
        {
            if (!tCommand.empty())
            {
                SecureZeroMemory(tCommand.data(), tCommand.size());
            }
        }
    }
};

// 目录候选必须等本轮只读校验通过才能显示；明文跟随请求生命周期擦除。
struct TCompletionCandidateBatch
{
    struct TEntry
    {
        std::string m_sCommand;
        bool m_bFromCache{};
        std::array<std::optional<std::size_t>, 5> m_arValidationIndices{};
        terminal::CompletionRankingFeedback::Token m_tFeedback;
    };
    storage::SensitiveDataLease m_tSensitive;
    std::vector<TEntry> m_arEntries;
    std::vector<CompletionValidationTarget> m_arTargets;
    std::uint64_t m_nCacheRevision{};
    // 全轮最多32个唯一目标，每次仍只提交5个；无效候选不占后续补足名额。
    static constexpr std::size_t nKMaximumTargets = 32;
    static constexpr std::size_t nKMaximumTargetBytes = 5 * 32768;
    std::size_t m_nTargetBytes{};
    std::vector<signed char> m_arChecked;
    std::vector<std::chrono::steady_clock::time_point> m_arCheckedAt;
    std::chrono::steady_clock::time_point m_tFirstChecked{}, m_tDeadline{};
    std::vector<std::size_t> NextTargets(bool bCacheCurrent = true)
    {
        m_arChecked.resize(m_arTargets.size(), -1);
        m_arCheckedAt.resize(m_arTargets.size());
        const auto tNow = std::chrono::steady_clock::now();
        for (std::size_t nI = 0; nI < m_arChecked.size(); ++nI)
        {
            if (m_arChecked[nI] == 1 && m_arCheckedAt[nI] != std::chrono::steady_clock::time_point{} &&
                tNow >= m_arCheckedAt[nI] + std::chrono::seconds(2))
            {
                m_arChecked[nI] = 0; // 慢批次不能让过期项占据前五名，也不反复验证同一目标。
            }
        }
        std::vector<std::size_t> arNext;
        std::size_t nReady{};
        for (const auto &tEntry : m_arEntries)
        {
            if (tEntry.m_bFromCache && !bCacheCurrent)
            {
                continue;
            }
            if (std::ranges::any_of(tEntry.m_arValidationIndices,
                                    [&](auto tI)
                                    {
                                        return tI && m_arChecked[*tI] == 0;
                                    }))
            {
                continue;
            }
            bool bComplete = true;
            for (const auto tI : tEntry.m_arValidationIndices)
            {
                if (tI && m_arChecked[*tI] < 0)
                {
                    bComplete = false;
                    if (std::ranges::find(arNext, *tI) == arNext.end())
                    {
                        arNext.push_back(*tI);
                        if (arNext.size() == 5)
                        {
                            return arNext;
                        }
                    }
                }
            }
            if (bComplete && ++nReady == 5)
            {
                break;
            }
        }
        return arNext;
    }
    std::vector<bool> Validated() const
    {
        std::vector<bool> arValues;
        arValues.reserve(m_arChecked.size());
        for (auto tValue : m_arChecked)
        {
            arValues.push_back(tValue == 1);
        }
        return arValues;
    }
    // 同路径且校验语义相同的候选共用一个本轮结果；配额按唯一目标计算，不跨轮缓存。
    // 配额不足会回滚该候选新增的目标；分配异常由查询入口中止整轮，不继续使用此批次。
    bool AddTargets(std::span<const terminal::CompletionPathCandidate> arPaths,
                    std::array<std::optional<std::size_t>, 5> &arIndices)
    {
        arIndices = {};
        if (arPaths.size() > arIndices.size())
        {
            return false;
        }
        if (m_arTargets.empty())
        {
            m_arTargets.reserve(nKMaximumTargets); // 仅路径查询分配；避免扩容搬移路径明文。
        }
        const auto tPreviousSize = m_arTargets.size();
        for (std::size_t nIndex = 0; nIndex < arPaths.size(); ++nIndex)
        {
            const auto &tPath = arPaths[nIndex];
            const bool bDirectory =
                tPath.kind == terminal::CompletionPathKind::Directory ||
                (tPath.kind == terminal::CompletionPathKind::FileArgument && tPath.path.ends_with('/'));
            CompletionValidationTarget tTarget{tPath.path,
                                               bDirectory ? transfer::FileKind::Directory : transfer::FileKind::Regular,
                                               tPath.kind == terminal::CompletionPathKind::FileArgument,
                                               tPath.requirement};
            const auto tFound = std::find(m_arTargets.begin(), m_arTargets.end(), tTarget);
            if (tFound != m_arTargets.end())
            {
                arIndices[nIndex] = static_cast<std::size_t>(tFound - m_arTargets.begin());
            }
            else if (m_arTargets.size() < nKMaximumTargets &&
                     tTarget.path.size() <= nKMaximumTargetBytes - m_nTargetBytes)
            {
                arIndices[nIndex] = m_arTargets.size();
                m_arTargets.push_back(std::move(tTarget));
                m_nTargetBytes += m_arTargets.back().path.size();
            }
            else
            {
                while (m_arTargets.size() > tPreviousSize)
                {
                    auto &tText = m_arTargets.back().path;
                    m_nTargetBytes -= tText.size();
                    if (!tText.empty())
                    {
                        SecureZeroMemory(tText.data(), tText.size());
                    }
                    m_arTargets.pop_back();
                }
                arIndices = {};
                return false;
            }
        }
        return true;
    }
    ~TCompletionCandidateBatch()
    {
        for (auto &tEntry : m_arEntries)
        {
            if (!tEntry.m_sCommand.empty())
            {
                SecureZeroMemory(tEntry.m_sCommand.data(), tEntry.m_sCommand.size());
            }
        }
        for (auto &tTarget : m_arTargets)
        {
            if (!tTarget.path.empty())
            {
                SecureZeroMemory(tTarget.path.data(), tTarget.path.size());
            }
        }
    }
};

enum class PaneConnectionState
{
    Connecting,
    Connected,
    DisconnectedReconnectable,
    Reconnecting,
    FailedNonRetryable,
    Closing,
};

std::wstring Utf8ToWide(std::string_view sInput)
{
    if (sInput.empty())
    {
        return {};
    }
    const int length =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sInput.data(), static_cast<int>(sInput.size()), nullptr, 0);
    if (length <= 0)
    {
        return std::wstring(sInput.begin(), sInput.end());
    }
    std::wstring sResult(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, sInput.data(), static_cast<int>(sInput.size()), sResult.data(), length);
    return sResult;
}

std::string WideToUtf8(std::wstring_view sInput)
{
    if (sInput.empty())
    {
        return {};
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, sInput.data(), static_cast<int>(sInput.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
    {
        return "Unknown error";
    }
    std::string sResult(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        sInput.data(),
                        static_cast<int>(sInput.size()),
                        sResult.data(),
                        length,
                        nullptr,
                        nullptr);
    return sResult;
}

void FeedStatus(ui::TerminalControl *pTerminal, std::wstring_view sText, bool bError = false)
{
    if (!pTerminal)
    {
        return;
    }
    std::string sLine = bError ? "\r\n\x1b[31m" : "\r\n\x1b[36m";
    sLine += WideToUtf8(sText);
    sLine += "\x1b[0m\r\n";
    pTerminal->FeedUtf8(sLine);
}

struct THostKeyDecision
{
    std::mutex mutex;
    std::condition_variable changed;
    bool m_bReady{};
    bool m_bApproved{};
};

struct PaneSession
{
    PaneSession(ui::TerminalControl *pValue, storage::ServerProfile tServerProfile)
        : m_pTerminal(pValue), m_tProfile(std::move(tServerProfile))
    {
    }

    ui::TerminalControl *m_pTerminal{};
    storage::ServerProfile m_tProfile;
    std::atomic<PaneConnectionState> m_tState{PaneConnectionState::Connecting};
    std::atomic_bool m_bCloseRequested{};
    std::uint64_t m_nGeneration{};
    // 数组下标、窗口地址和连接代次都可能重用；每个标签另有不可复用的弱生命周期。
    std::shared_ptr<int> m_pLifetime{std::make_shared<int>(0)};
    terminal::HistoryContext m_tHistoryContext;
    bool m_bHistoryRevoked{};
    bool m_bHistoryQueryPending{};
    bool m_bHasPathSuggestions{};
    std::shared_ptr<std::atomic_bool> m_pHistoryQueryCancel;
    std::weak_ptr<int> m_pHistoryQueryLifetime;
    std::uint64_t m_nHistoryQuerySerial{};
    const std::uint64_t m_nCompletionPaneId{nNextCompletionPaneId.fetch_add(1, std::memory_order_relaxed) + 1};
    std::uint64_t m_nValidationGeneration{};
    std::string m_sCompletionHome;
    std::weak_ptr<int> m_pHomeQueryLifetime;
    std::shared_ptr<ui::TerminalCompletionSnapshot> m_pHistoryQuerySnapshot;
    std::mutex m_tCommandMutex;
    std::shared_ptr<terminal::TerminalInputQueue> m_pInput{
        std::make_shared<terminal::TerminalInputQueue>(nKMaximumQueuedInput)};
    std::optional<std::pair<std::uint32_t, std::uint32_t>> m_nResize;
    std::unique_ptr<ssh::NetworkReactor> m_pReactor;
    ssh::ReactorTaskHandle m_tTask;

    void CancelHistoryQuery() noexcept
    {
        if (m_pHistoryQueryCancel)
        {
            m_pHistoryQueryCancel->store(true, std::memory_order_release);
        }
        m_pHistoryQueryCancel.reset();
        m_bHistoryQueryPending = false;
        m_pHistoryQuerySnapshot.reset();
    }
    ~PaneSession()
    {
        CancelHistoryQuery();
    }
};

bool IsNonRetryable(const Status &tStatus)
{
    return tStatus.code() == ErrorCode::authentication_failed || tStatus.code() == ErrorCode::host_key_rejected ||
           tStatus.code() == ErrorCode::invalid_argument || tStatus.code() == ErrorCode::not_found;
}

Status CancelledStatus()
{
    return {ErrorCode::cancelled, L"SSH terminal connection was cancelled."};
}

using HistoryReadyCallback = std::function<void(terminal::HistoryContext)>;

Result<std::shared_ptr<ssh::SshSession>> ConnectSession(const ssh::SessionConfig &tConfig,
                                                        ssh::NetworkReactor &tReactor,
                                                        const ssh::CancellationToken &tCancellation)
{
    // 在持有 SOCKET 前完成可分配的配置复制，接管时只做 noexcept 移动。
    auto tAdoptedConfig = tConfig;
    // DNS 可能返回 IPv4/IPv6 多个候选；在统一截止时间内依次尝试非阻塞 connect，
    // 每次等待同时监听 Reactor 唤醒事件，使关闭窗格可以立即终止连接尝试。
    const auto tDeadline = std::chrono::steady_clock::now() + tConfig.connect_timeout;
    auto tAddresses = ssh::ResolveSocketAddresses(tConfig.host,
                                                  tConfig.port,
                                                  tDeadline,
                                                  [&]
                                                  {
                                                      return tCancellation.is_cancelled();
                                                  });
    if (!tAddresses)
    {
        return tAddresses.status();
    }
    for (const auto &tAddress : tAddresses.value())
    {
        if (tCancellation.is_cancelled())
        {
            return CancelledStatus();
        }
        if (std::chrono::steady_clock::now() >= tDeadline)
        {
            break;
        }
        const SOCKET hCandidate = socket(tAddress.family, tAddress.socket_type, tAddress.protocol);
        if (hCandidate == INVALID_SOCKET)
        {
            continue;
        }
        u_long tNonblocking = 1;
        if (ioctlsocket(hCandidate, FIONBIO, &tNonblocking) != 0)
        {
            closesocket(hCandidate);
            continue;
        }
        const int nConnected = ::connect(hCandidate, tAddress.native_address(), tAddress.address_length);
        bool bReady = nConnected == 0;
        if (!bReady && WSAGetLastError() == WSAEWOULDBLOCK)
        {
            const auto tRemaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(tDeadline - std::chrono::steady_clock::now());
            if (tRemaining > std::chrono::milliseconds::zero())
            {
                bReady = tReactor.wait_socket(
                    static_cast<std::uintptr_t>(hCandidate), ssh::WaitDirection::write, tRemaining, tCancellation);
            }
        }
        if (bReady)
        {
            int nSocketError = 0;
            int length = sizeof(nSocketError);
            if (getsockopt(hCandidate, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&nSocketError), &length) == 0 &&
                nSocketError == 0)
            {
                return ssh::SshSession::adopt_connected_socket(
                    static_cast<std::uintptr_t>(hCandidate), true, std::move(tAdoptedConfig));
            }
        }
        closesocket(hCandidate);
        if (std::chrono::steady_clock::now() >= tDeadline)
        {
            break;
        }
    }
    return tCancellation.is_cancelled() ? Result<std::shared_ptr<ssh::SshSession>>(CancelledStatus())
                                        : Result<std::shared_ptr<ssh::SshSession>>(
                                              Status{ErrorCode::network_error, L"在连接超时前无法连接 SSH 服务器。"});
}

Status RunTerminalSession(
    PaneSession &tPane,
    ssh::NetworkReactor &tReactor,
    const ssh::CancellationToken &tCancellation,
    const storage::ServerProfile &tProfile,
    const std::filesystem::path &sKnownHosts,
    const std::shared_ptr<ssh::IUiDispatcher> &pUiDispatcher,
    const std::function<bool(const storage::ServerProfile &, const ssh::HostKeyInfo &)> &bHostKeyApproval,
    TerminalAuthentication tAuthentication,
    HWND hOwner,
    bool bReconnecting,
    std::function<void(ui::ViewPhase)> tNotifyState,
    HistoryReadyCallback tHistoryReady,
    std::function<Result<std::shared_ptr<ssh::SshSession>>()> pConnectOverride = {},
    std::function<HWND()> hCurrentOwner = {})
{
    // 阶段 1：建立 TCP 并推进非阻塞 SSH 握手。会话一经创建即绑定当前任务的取消等待器，
    // 后续所有 libssh2 EAGAIN 都由同一 Reactor 统一等待。
    FeedStatus(tPane.m_pTerminal,
               (bReconnecting ? L"正在重新连接 " : L"正在连接 ") + Utf8ToWide(tProfile.host) + L" ...");

    ssh::SessionConfig tConfig;
    tConfig.host = tProfile.host;
    tConfig.port = tProfile.port;
    // 私有测试接缝只替换TCP创建；生产始终走真实连接，后续鉴权/普通Shell/泵一致。
    auto tConnected = pConnectOverride ? pConnectOverride() : ConnectSession(tConfig, tReactor, tCancellation);
    if (!tConnected)
    {
        FeedStatus(tPane.m_pTerminal, tConnected.status().message(), true);
        return tConnected.status();
    }
    auto tSession = std::move(tConnected).value();
    if (auto tStatus = tReactor.bind_session_waiter(tSession, tCancellation); !tStatus)
    {
        FeedStatus(tPane.m_pTerminal, tStatus.message(), true);
        (void)tSession->disconnect();
        tSession.reset();
        return tStatus;
    }

    // 非阻塞 libssh2 不会替调用方累计 banner/KEX 总超时。每次就绪或收到部分数据
    // 都沿用同一截止时间，防止只接通 TCP 的服务永久占用终端与网络线程。
    const auto tHandshakeDeadline = std::chrono::steady_clock::now() + tSession->config().io_timeout;
    while (!tSession->handshake_complete())
    {
        if (tCancellation.is_cancelled())
        {
            (void)tSession->abandon();
            tSession.reset();
            return CancelledStatus();
        }
        if (std::chrono::steady_clock::now() >= tHandshakeDeadline)
        {
            const Status tTimeout{ErrorCode::network_error, L"SSH 握手超时，未能在截止时间内完成连接。"};
            FeedStatus(tPane.m_pTerminal, tTimeout.message(), true);
            // 截止后直接关闭传输，不再为尚未完成握手的连接等待一次协议disconnect。
            (void)tSession->abandon();
            tSession.reset();
            return tTimeout;
        }
        auto tProgress = tSession->advance_handshake();
        if (!tProgress)
        {
            FeedStatus(tPane.m_pTerminal, tProgress.status().message(), true);
            (void)tSession->abandon();
            tSession.reset();
            return tProgress.status();
        }
        if (tProgress.value().state == ssh::AsyncState::would_block)
        {
            const auto tRemaining =
                std::chrono::ceil<std::chrono::milliseconds>(tHandshakeDeadline - std::chrono::steady_clock::now());
            if (tRemaining <= std::chrono::milliseconds::zero())
            {
                continue;
            }
            (void)tReactor.wait_socket(tSession->native_socket(),
                                       tProgress.value().wait_for,
                                       (std::min)(std::chrono::milliseconds(100), tRemaining),
                                       tCancellation);
        }
    }

    // 阶段 2：在发送凭据前校验主机密钥。密钥变化立即阻断；首次连接把指纹投递给
    // UI 确认，Reactor 只等待决策对象，不直接创建窗口。
    auto tInspected = tSession->inspect_known_host(sKnownHosts);
    if (!tInspected)
    {
        FeedStatus(tPane.m_pTerminal, tInspected.status().message(), true);
        (void)tSession->disconnect();
        tSession.reset();
        return tInspected.status();
    }
    if (tInspected.value().state == ssh::HostKeyState::mismatch)
    {
        const Status tChanged{ErrorCode::host_key_rejected,
                              L"主机密钥已经变化，连接已阻止。\r\n服务器当前报告的 "
                              L"SHA-256 指纹：" +
                                  Utf8ToWide(tInspected.value().sha256_fingerprint) +
                                  L"\r\n请通过可信渠道人工核对 data\\known_hosts。"};
        FeedStatus(tPane.m_pTerminal, tChanged.message(), true);
        (void)tSession->disconnect();
        tSession.reset();
        return tChanged;
    }
    if (tInspected.value().state == ssh::HostKeyState::not_found)
    {
        auto tDecision = std::make_shared<THostKeyDecision>();
        pUiDispatcher->post(
            [tDecision, tProfile, tHostKey = tInspected.value(), bHostKeyApproval, hOwner, hCurrentOwner]
            {
                bool bApproved = false;
                try
                {
                    // 连接期间标签可能已迁移；只在实际显示确认时于UI线程解析当前宿主。
                    const HWND hTarget = hCurrentOwner ? hCurrentOwner() : hOwner;
                    if (IsWindow(hTarget) && bHostKeyApproval)
                    {
                        bApproved = bHostKeyApproval(tProfile, tHostKey);
                    }
                }
                catch (...)
                {
                } // 失败也必须完成决策屏障，不能让网络任务永久等待。
                {
                    std::scoped_lock tLock(tDecision->mutex);
                    tDecision->m_bApproved = bApproved;
                    tDecision->m_bReady = true;
                }
                tDecision->changed.notify_all();
            });

        std::unique_lock tLock(tDecision->mutex);
        while (!tDecision->m_bReady && !tCancellation.is_cancelled())
        {
            tDecision->changed.wait_for(tLock, std::chrono::milliseconds(100));
        }
        const bool bApproved = tDecision->m_bReady && tDecision->m_bApproved;
        tLock.unlock();
        if (!bApproved || tCancellation.is_cancelled())
        {
            const Status tRejected{ErrorCode::host_key_rejected, L"首次连接的主机密钥未获确认，连接已取消。"};
            FeedStatus(tPane.m_pTerminal, tRejected.message(), true);
            (void)tSession->disconnect();
            tSession.reset();
            return tRejected;
        }
        if (auto tStatus = tSession->accept_host_key(sKnownHosts, false); !tStatus)
        {
            FeedStatus(tPane.m_pTerminal, tStatus.message(), true);
            (void)tSession->disconnect();
            tSession.reset();
            return tStatus;
        }
    }

    // 阶段 3：按配置执行单一认证方式。直接填充传给 SSH 的认证对象，避免临时
    // 聚合体再次复制明文；守卫在正常返回或异常展开时都先擦除该对象的秘密字段。
    Status tAuthenticationStatus;
    switch (tAuthentication.mode)
    {
    case TerminalAuthentication::Mode::password:
    {
        const auto tSecretBytes = tAuthentication.secret.bytes();
        ssh::PasswordAuth tRequest;
        SecretTextGuard tGuard{tRequest.password};
        tRequest.username = tAuthentication.username;
        tRequest.password.assign(reinterpret_cast<const char *>(tSecretBytes.data()), tSecretBytes.size());
        tAuthenticationStatus = tSession->authenticate(tRequest);
        break;
    }
    case TerminalAuthentication::Mode::private_key:
    {
        const auto tKeyBytes = tAuthentication.private_key.bytes();
        const auto tPassphraseBytes = tAuthentication.private_key_passphrase.bytes();
        ssh::PrivateKeyAuth request;
        SecretTextGuard key_guard{request.private_key}, passphrase_guard{request.passphrase};
        request.username = tAuthentication.username;
        request.private_key.assign(reinterpret_cast<const char *>(tKeyBytes.data()), tKeyBytes.size());
        request.passphrase.assign(reinterpret_cast<const char *>(tPassphraseBytes.data()), tPassphraseBytes.size());
        tAuthenticationStatus = tSession->authenticate(request);
        break;
    }
    case TerminalAuthentication::Mode::open_ssh_agent:
        tAuthenticationStatus = tSession->authenticate(ssh::AgentAuth{tAuthentication.username},
                                                       tConfig.io_timeout,
                                                       [tCancellation]
                                                       {
                                                           return tCancellation.is_cancelled();
                                                       });
        break;
    case TerminalAuthentication::Mode::keyboard_interactive:
        tAuthenticationStatus =
            tSession->authenticate(ssh::KeyboardInteractiveAuth{tAuthentication.username,
                                                                tAuthentication.keyboard_respond,
                                                                [tCancellation]
                                                                {
                                                                    return tCancellation.is_cancelled();
                                                                }});
        break;
    }
    tAuthentication.secret.clear();
    tAuthentication.private_key.clear();
    tAuthentication.private_key_passphrase.clear();
    tAuthentication.keyboard_respond = {};
    if (!tAuthenticationStatus)
    {
        FeedStatus(tPane.m_pTerminal, tAuthenticationStatus.message(), true);
        (void)tSession->disconnect();
        tSession.reset();
        return tAuthenticationStatus;
    }

    if (auto tStatus = tSession->configure_keepalive(tKKeepaliveInterval, true); !tStatus)
    {
        FeedStatus(tPane.m_pTerminal, tStatus.message(), true);
        (void)tSession->disconnect();
        tSession.reset();
        return tStatus;
    }

    // 历史身份只取已认证账户及已校验主机密钥，不执行远端Shell/目录探测。
    const terminal::HistoryContext tHistoryContext{tProfile.id,
                                                   tProfile.host + ":" + std::to_string(tProfile.port) + "/" +
                                                       tInspected.value().algorithm + "/" +
                                                       tInspected.value().sha256_fingerprint,
                                                   tAuthentication.username,
                                                   "client-posix"};

    // 阶段 4：用 UI 已上报的最新尺寸创建 PTY。
    // 最小行列限制可避免窗口布局瞬间变窄时把 shell 提示符重排成逐字符输出。
    std::uint32_t nInitialRows = 24;
    std::uint32_t nInitialColumns = 80;
    {
        std::scoped_lock tLock(tPane.m_tCommandMutex);
        if (tPane.m_nResize)
        {
            nInitialRows = tPane.m_nResize->first;
            nInitialColumns = tPane.m_nResize->second;
            tPane.m_nResize.reset();
        }
    }
    nInitialRows = std::max<std::uint32_t>(nInitialRows, static_cast<std::uint32_t>(nKMinimumPtyRows));
    nInitialColumns = std::max<std::uint32_t>(nInitialColumns, static_cast<std::uint32_t>(nKMinimumPtyColumns));
    auto tOpened = tSession->open_shell("xterm-256color", nInitialColumns, nInitialRows);
    if (!tOpened)
    {
        FeedStatus(tPane.m_pTerminal, tOpened.status().message(), true);
        (void)tSession->disconnect();
        return tOpened.status();
    }
    auto tChannel = std::move(tOpened).value();
    auto tCreatedBackend = ssh::TerminalSshBackend::Create(tSession);
    if (!tCreatedBackend)
    {
        FeedStatus(tPane.m_pTerminal, tCreatedBackend.status().message(), true);
        tChannel.reset();
        (void)tSession->abandon();
        return tCreatedBackend.status();
    }
    auto tBackend = std::move(tCreatedBackend).value();
    if (auto tStatus = tBackend->AttachPty(1, tChannel); !tStatus)
    {
        FeedStatus(tPane.m_pTerminal, tStatus.message(), true);
        tChannel.reset();
        (void)tBackend->Abandon();
        return tStatus;
    }
    // 普通输入、辅助流、resize 和保活共用唯一发送门；UI 不操作 native。
    ssh::TerminalPtyPump tIo(std::move(tBackend), tSession->config().io_timeout);
    tPane.m_tState.store(PaneConnectionState::Connected, std::memory_order_release);
    tNotifyState(ui::ViewPhase::Ready);
    FeedStatus(tPane.m_pTerminal, bReconnecting ? L"重新连接成功。" : L"连接成功。");
    if (tHistoryReady)
    {
        tHistoryReady(tHistoryContext);
    }

    terminal::TerminalInputDispatch tInputDispatch;

    Status tFinalStatus = Status::ok();
    while (!tCancellation.is_cancelled() && !tPane.m_bCloseRequested.load(std::memory_order_acquire) && !tIo.eof())
    {
        std::optional<std::pair<std::uint32_t, std::uint32_t>> nResize;
        (void)tInputDispatch.Prepare(*tPane.m_pInput);
        {
            std::scoped_lock tLock(tPane.m_tCommandMutex);
            nResize = std::exchange(tPane.m_nResize, std::nullopt);
        }

        if (nResize)
        {
            nResize->first = std::max<std::uint32_t>(nResize->first, static_cast<std::uint32_t>(nKMinimumPtyRows));
            nResize->second = std::max<std::uint32_t>(nResize->second, static_cast<std::uint32_t>(nKMinimumPtyColumns));
            if (auto tStatus = tIo.Resize(nResize->second, nResize->first); !tStatus)
            {
                tFinalStatus = tStatus;
                break;
            }
        }

        if (!tInputDispatch.empty() && !tIo.write_pending())
        {
            // 不替换已交给库重试的缓冲；确认稳定复制后才提交共用调度器的进度。
            const auto tChunk = tInputDispatch.Next();
            if (auto tStatus = tIo.Write(tChunk); !tStatus)
            {
                tFinalStatus = tStatus;
                break;
            }
            tInputDispatch.Commit(tChunk.size());
        }

        if (tCancellation.is_cancelled() || tPane.m_bCloseRequested.load(std::memory_order_acquire))
        {
            break;
        }
        const bool bOutputPaused = tPane.m_pTerminal->output_backpressured();
        tIo.SetOutputPaused(bOutputPaused);
        const auto tProgress = tIo.Pump(std::chrono::steady_clock::now(),
                                        [&](std::string_view sBytes)
                                        {
                                            // Both 4KiB stdout/stderr reads still go only to the
                                            // canvas. Remote OSC/Ready text cannot create history
                                            // capabilities or extra input.
                                            tPane.m_pTerminal->FeedTransportBytes(sBytes);
                                        },
                                        {});
        if (!tIo.status())
        {
            tFinalStatus = tIo.status(); // Preserve the original native Status.
            break;
        }
        if (tCancellation.is_cancelled() || tPane.m_bCloseRequested.load(std::memory_order_acquire) || tIo.eof())
        {
            break;
        }
        auto tWaitDuration = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds(30));
        if (tProgress.next_deadline)
        {
            const auto tRemaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                *tProgress.next_deadline - std::chrono::steady_clock::now());
            if (tRemaining <= std::chrono::milliseconds::zero())
            {
                continue;
            }
            tWaitDuration = (std::min)(tWaitDuration, tRemaining);
        }
        if (bOutputPaused && !tProgress.pinned && !tProgress.retiring)
        {
            // 低水位恢复、输入、resize及取消共用Reactor的持久通知队列。等待前再
            // 核对水位；只等通知而不监听持续可读的socket，也不暂停待重试的native。
            // 已入队的粘贴后续片、刚到的输入和未用完预算的短写无需新通知；若在此
            // 睡眠，会把它们错误延迟到下个保活截止时间。
            if (tIo.write_pending() || !tInputDispatch.empty() || !tPane.m_pInput->empty())
            {
                continue;
            }
            if (tPane.m_pTerminal->output_backpressured())
            {
                (void)tReactor.wait_for_notification(tWaitDuration, tCancellation);
            }
            continue;
        }
        if (tProgress.made_progress || (!tInputDispatch.empty() && !tIo.write_pending()))
        {
            continue;
        }
        // Do not OR idle-read readiness into an exclusive pending write. Only
        // the coordinator's current owner can be serviced after outbound EAGAIN.
        (void)tReactor.wait_socket(tSession->native_socket(), tProgress.wait_for, tWaitDuration, tCancellation, true);
    }

    // Also runs on exceptions via TerminalPtyPump's RAII boundary. An unresolved
    // native close retains the whole coordinator/backend rather than freeing a
    // buffer that libssh2 may still borrow or touching the ordinary PTY again.
    const auto tClosed = tIo.Close();
    const bool bClosing = tPane.m_bCloseRequested.load(std::memory_order_acquire);
    if (!tClosed)
    {
        if (tFinalStatus)
        {
            tFinalStatus = tClosed;
        }
        FeedStatus(tPane.m_pTerminal, tFinalStatus.message(), true);
    }
    else if (tCancellation.is_cancelled())
    {
        tFinalStatus = CancelledStatus();
    }
    else if (bClosing)
    {
        tFinalStatus = Status::ok();
    }
    else if (tFinalStatus)
    {
        tFinalStatus = {ErrorCode::network_error, L"远端终端已关闭。"};
        FeedStatus(tPane.m_pTerminal, tFinalStatus.message(), true);
    }
    else
    {
        FeedStatus(tPane.m_pTerminal, tFinalStatus.message(), true);
    }
    tSession.reset();
    return tFinalStatus;
}

} // namespace

// 一个远程终端对应一个 SessionState 和独立 Reactor；本地 CMD 另存于 local_sessions。
// 映射只在 UI 线程修改，网络任务通过弱生命周期标记回传，关闭后到达的输出会被丢弃。
struct TerminalSessionController::Impl
{
    HWND m_hOwner{};
    std::shared_ptr<ssh::IUiDispatcher> m_pUiDispatcher;
    std::filesystem::path m_sKnownHosts;
    AuthenticationProvider m_tAuthenticationProvider;
    HostKeyApproval m_tHostKeyApproval;
    StateCallback m_tStateCallback;
    std::shared_ptr<terminal::CommandHistoryService> m_pCommandHistory;
    std::function<std::shared_ptr<terminal::CommandHistoryService>()> m_pHistoryProvider;
    std::shared_ptr<terminal::CachedPathCompletion> m_pCachedPaths;
    std::shared_ptr<CompletionValidationService> m_pCompletionValidation;
    terminal::CompletionRankingFeedback m_tCompletionFeedback;
    std::shared_ptr<int> m_pCallbackLifetime{std::make_shared<int>(0)};
    std::vector<std::unique_ptr<PaneSession>> m_arSessions;
    std::vector<std::unique_ptr<LocalTerminalSession>> m_arLocalSessions;

    PaneSession *Find(ui::TerminalControl &tTerminal) const
    {
        const auto tIt = std::find_if(m_arSessions.begin(),
                                      m_arSessions.end(),
                                      [&tTerminal](const auto &tValue)
                                      {
                                          return tValue->m_pTerminal == &tTerminal;
                                      });
        return tIt == m_arSessions.end() ? nullptr : tIt->get();
    }

    // 补全协调 1/4：绑定当前标签的采集/查询能力；会话重建时撤销上一次的所有代次。
    void ConfigureClientHistory(PaneSession &tPane)
    {
        if (!m_pCommandHistory && m_pHistoryProvider && !tPane.m_bHistoryRevoked &&
            !tPane.m_tHistoryContext.server_id.empty() &&
            tPane.m_tState.load(std::memory_order_acquire) == PaneConnectionState::Connected)
        {
            try
            {
                m_pCommandHistory = m_pHistoryProvider();
            }
            catch (...)
            {
                // 历史初始化失败不能中断已经连接成功的终端；仅停用本轮补全能力。
                core::LogWarn(L"SLink: lazy command history initialization deferred.\n");
            }
        }
        tPane.CancelHistoryQuery();
        if (m_pCompletionValidation)
        {
            m_pCompletionValidation->Cancel(tPane.m_nCompletionPaneId);
        }
        tPane.m_bHistoryQueryPending = false;
        tPane.m_pHistoryQuerySnapshot.reset();
        tPane.m_pHomeQueryLifetime.reset();
        ++tPane.m_nHistoryQuerySerial;
        const bool bEnabled = m_pCommandHistory && m_pCommandHistory->preferences().enabled &&
                              !tPane.m_bHistoryRevoked && !tPane.m_tHistoryContext.server_id.empty() &&
                              tPane.m_tState.load(std::memory_order_acquire) == PaneConnectionState::Connected;
        tPane.m_pTerminal->SetCompletionQueryCallback({});
        if (!bEnabled)
        {
            tPane.m_pTerminal->EnableClientCompletion(false);
            return;
        }
        const auto tGeneration = tPane.m_nGeneration;
        const std::weak_ptr tWeakController = m_pCallbackLifetime;
        const std::weak_ptr tWeakPane = tPane.m_pLifetime;
        auto *pTerminal = tPane.m_pTerminal;
        pTerminal->EnableClientCompletionWithContext(
            true,
            [this, tWeakController, tWeakPane, pTerminal, tGeneration](terminal::SubmittedClientCommand tSubmitted)
            {
                auto &tCommand = tSubmitted.command;
                if (tWeakController.expired() || tWeakPane.expired())
                {
                    SecureZeroMemory(tCommand.data(), tCommand.size());
                    return;
                }
                auto *pCurrent = Find(*pTerminal);
                if (pCurrent && pCurrent->m_nGeneration == tGeneration && !pCurrent->m_bHistoryRevoked &&
                    m_pCommandHistory && m_pCommandHistory->preferences().enabled &&
                    pCurrent->m_tState.load(std::memory_order_acquire) == PaneConnectionState::Connected)
                {
                    // 入队时和新prompt出现时是两个不同边界：rm执行途中，其他标签可能
                    // 再次验证到旧文件；结束时必须再撤销一次，不能把两次通知合并掉。
                    InvalidateRelatedValidation(pCurrent->m_tProfile.id, pCurrent->m_pTerminal);
                    m_tCompletionFeedback.Accept(m_tCompletionFeedback.MakeToken(
                        pCurrent->m_tHistoryContext, tSubmitted.directory.path, tCommand));
                    (void)m_pCommandHistory->Record(
                        pCurrent->m_tHistoryContext, tSubmitted.directory.path, std::move(tCommand));
                }
                if (!tCommand.empty())
                {
                    SecureZeroMemory(tCommand.data(), tCommand.size());
                }
            });
        pTerminal->SetCompletionQueryCallback(
            [this, tWeakController, tWeakPane, pTerminal](std::uint64_t)
            {
                if (!tWeakController.expired() && !tWeakPane.expired())
                {
                    if (auto *pCurrent = Find(*pTerminal))
                    {
                        QueryHistory(*pCurrent);
                    }
                }
            });
    }

    void BindClientHistory(ui::TerminalControl &tTerminal, std::uint64_t nGeneration, terminal::HistoryContext tContext)
    {
        auto *pPane = Find(tTerminal);
        if (!pPane || pPane->m_nGeneration != nGeneration ||
            pPane->m_tState.load(std::memory_order_acquire) != PaneConnectionState::Connected)
        {
            return;
        }
        pPane->m_tHistoryContext = std::move(tContext);
        pPane->m_sCompletionHome.clear();
        ConfigureClientHistory(*pPane);
    }

    void QueryHistory(PaneSession &tPane) noexcept
    {
        try
        {
            QueryHistoryImpl(tPane);
        }
        catch (...)
        {
            tPane.CancelHistoryQuery();
            tPane.m_bHistoryQueryPending = false;
            tPane.m_pHistoryQueryLifetime.reset();
            ++tPane.m_nHistoryQuerySerial;
            tPane.m_pTerminal->ClearCompletionSuggestion();
            core::LogWarn(L"SLink: completion query was not accepted.\n");
        }
    }

    void InvalidateRelatedValidation(std::string_view sServerId, ui::TerminalControl *pOrigin = nullptr)
    {
        if (m_pCompletionValidation)
        {
            m_pCompletionValidation->InvalidateResults(sServerId);
        }
        for (auto &tPane : m_arSessions)
        {
            if (tPane->m_tProfile.id != sServerId)
            {
                continue;
            }
            // 同服务器的提交仍使路径结果失效，但不能闪掉别的标签已发布的纯命令建议。
            // 历史仍在查询中时尚不知是否含路径，按保守策略撤销；配置/文件事件无origin。
            if (pOrigin && tPane->m_pTerminal != pOrigin && !tPane->m_bHistoryQueryPending &&
                !tPane->m_bHasPathSuggestions)
            {
                continue;
            }
            ++tPane->m_nValidationGeneration;
            tPane->CancelHistoryQuery();
            ++tPane->m_nHistoryQuerySerial;
            tPane->m_bHistoryQueryPending = false;
            tPane->m_pHistoryQuerySnapshot.reset();
            tPane->m_pTerminal->ClearCompletionSuggestion();
            tPane->m_bHasPathSuggestions = false;
        }
    }

    // 补全协调 2/4：统一新旧结果判定。异步查询、显示与接受均须通过同一会话边界。
    bool QueryIsCurrent(PaneSession &tPane,
                        std::uint64_t nGeneration,
                        std::uint64_t nSerial,
                        std::uint64_t nHistoryRevision,
                        std::uint64_t nValidationGeneration,
                        const ui::TerminalCompletionSnapshot &tExpected)
    {
        if (!m_pCommandHistory || tPane.m_nGeneration != nGeneration || tPane.m_nHistoryQuerySerial != nSerial ||
            tPane.m_bHistoryRevoked || tPane.m_nValidationGeneration != nValidationGeneration ||
            !m_pCommandHistory->preferences().enabled || m_pCommandHistory->revision() != nHistoryRevision ||
            tPane.m_tState.load(std::memory_order_acquire) != PaneConnectionState::Connected)
        {
            return false;
        }
        const auto tNow = tPane.m_pTerminal->CaptureClientCompletion();
        return tNow && tNow->input_revision == tExpected.input_revision &&
               tNow->tracker_revision == tExpected.tracker_revision &&
               tNow->output_generation == tExpected.output_generation &&
               tNow->model_generation == tExpected.model_generation &&
               tNow->transport.generation == tExpected.transport.generation && tNow->prefix == tExpected.prefix &&
               tNow->directory == tExpected.directory;
    }

    void EnsureCompletionHome(PaneSession &tPane)
    {
        if (!m_pCompletionValidation || !tPane.m_sCompletionHome.empty() || !tPane.m_pHomeQueryLifetime.expired())
        {
            return;
        }
        // 新Shell/用户上下文已撤销认证home资格时，SFTP仍只能返回原账户home。
        // 不为必然无法用于当前补全的路径额外建连，迟到回调也由tracker资格约束。
        if (!tPane.m_pTerminal->completion_working_directory().home_context_trusted)
        {
            return;
        }
        const auto tGeneration = tPane.m_nGeneration;
        const std::weak_ptr tWeakController = m_pCallbackLifetime;
        const std::weak_ptr tWeakPane = tPane.m_pLifetime;
        auto *pTerminal = tPane.m_pTerminal;
        const auto tLease = std::make_shared<int>(0);
        tPane.m_pHomeQueryLifetime = tLease;
        (void)m_pCompletionValidation->Request(
            tPane.m_nCompletionPaneId,
            {tPane.m_tProfile, tPane.m_tHistoryContext, 0},
            {},
            [this, tWeakController, tWeakPane, pTerminal, tGeneration, tLease](auto tResult)
            {
                if (tWeakController.expired() || tWeakPane.expired())
                {
                    return;
                }
                auto *pCurrent = Find(*pTerminal);
                if (!pCurrent || pCurrent->m_nGeneration != tGeneration || pCurrent->m_bHistoryRevoked ||
                    !m_pCommandHistory || !m_pCommandHistory->preferences().enabled)
                {
                    return;
                }
                pCurrent->m_pHomeQueryLifetime.reset();
                if (tResult.status && !tResult.verified_home.empty() && tResult.verified_home.front() == '/')
                {
                    pCurrent->m_sCompletionHome = std::move(tResult.verified_home);
                    pTerminal->SetCompletionVerifiedHomeDirectory(pCurrent->m_sCompletionHome);
                    pTerminal->RequestCompletionQuery();
                }
            });
    }

    // 补全协调 3/4：发布只读覆盖层；接受时再核对快照，后缀仍走原有终端输入 FIFO。
    void PublishCandidates(PaneSession &tPane,
                           std::uint64_t nGeneration,
                           std::uint64_t nSerial,
                           std::uint64_t nRevision,
                           std::uint64_t nValidationGeneration,
                           const std::shared_ptr<ui::TerminalCompletionSnapshot> &pSnapshot,
                           const std::shared_ptr<TCompletionCandidateBatch> &pBatch,
                           const std::vector<bool> &arValidated,
                           bool bFinal = true,
                           std::chrono::steady_clock::time_point tValidatedAt = {})
    {
        if (!QueryIsCurrent(tPane, nGeneration, nSerial, nRevision, nValidationGeneration, *pSnapshot))
        {
            if (tPane.m_nGeneration == nGeneration && tPane.m_nHistoryQuerySerial == nSerial)
            {
                tPane.m_bHistoryQueryPending = false;
                tPane.m_pHistoryQuerySnapshot.reset();
                tPane.m_pTerminal->RequestCompletionQuery();
            }
            return;
        }
        if (bFinal)
        {
            tPane.m_bHistoryQueryPending = false;
            tPane.m_pHistoryQuerySnapshot.reset();
        }
        auto tPrefix = WideToUtf8(pSnapshot->prefix);
        SecretTextGuard tPrefixGuard{tPrefix};
        const std::weak_ptr tWeakController = m_pCallbackLifetime;
        const std::weak_ptr tWeakPane = tPane.m_pLifetime;
        auto *pTerminal = tPane.m_pTerminal;
        std::vector<ui::TerminalControl::CompletionSuggestion> arCandidates;
        bool bHasPaths{};
        arCandidates.reserve(pBatch->m_arEntries.size());
        for (const auto &tEntry : pBatch->m_arEntries)
        {
            if (std::ranges::any_of(tEntry.m_arValidationIndices,
                                    [&](const auto tIndex)
                                    {
                                        return tIndex && (*tIndex >= arValidated.size() || !arValidated[*tIndex]);
                                    }))
            {
                continue;
            }
            if (tEntry.m_bFromCache && (!m_pCachedPaths || m_pCachedPaths->revision() != pBatch->m_nCacheRevision))
            {
                continue;
            }
            auto tSuffix = Utf8ToWide(std::string_view(tEntry.m_sCommand).substr(tPrefix.size()));
            TSecretWideTextGuard tSuffixGuard{tSuffix};
            if (!pTerminal->CanDisplayCompletionSuggestion(tSuffix))
            {
                continue;
            }
            auto tOwnedSuffix = std::make_shared<THistoryCandidateSuffix>(tSuffix);
            const bool bPathCandidate = std::ranges::any_of(tEntry.m_arValidationIndices,
                                                            [](const auto tIndex)
                                                            {
                                                                return tIndex.has_value();
                                                            });
            auto tEntryCheckedAt = std::chrono::steady_clock::time_point::max();
            for (auto tI : tEntry.m_arValidationIndices)
            {
                if (tI && *tI < pBatch->m_arCheckedAt.size())
                {
                    tEntryCheckedAt = (std::min)(tEntryCheckedAt, pBatch->m_arCheckedAt[*tI]);
                }
            }
            if (tEntryCheckedAt == std::chrono::steady_clock::time_point::max())
            {
                tEntryCheckedAt = tValidatedAt;
            }
            const auto tExpiresAt =
                bPathCandidate ? tEntryCheckedAt + std::chrono::seconds(2) : std::chrono::steady_clock::time_point{};
            bHasPaths |= bPathCandidate;
            arCandidates.emplace_back(
                tOwnedSuffix->text,
                [this,
                 tWeakController,
                 tWeakPane,
                 pTerminal,
                 nGeneration,
                 nSerial,
                 nRevision,
                 nValidationGeneration,
                 pSnapshot,
                 tOwnedSuffix,
                 tExpiresAt,
                 tFromCache = tEntry.m_bFromCache,
                 tFeedback = tEntry.m_tFeedback,
                 tCacheRevision = pBatch->m_nCacheRevision](std::uint64_t)
                {
                    if (tWeakController.expired() || tWeakPane.expired() ||
                        (tExpiresAt != std::chrono::steady_clock::time_point{} &&
                         std::chrono::steady_clock::now() >= tExpiresAt))
                    {
                        return false;
                    }
                    auto *pActive = Find(*pTerminal);
                    if (!pActive || pActive->m_nGeneration != nGeneration ||
                        pActive->m_nHistoryQuerySerial != nSerial || pActive->m_bHistoryRevoked ||
                        pActive->m_nValidationGeneration != nValidationGeneration || !m_pCommandHistory ||
                        !m_pCommandHistory->preferences().enabled || m_pCommandHistory->revision() != nRevision ||
                        (tFromCache && (!m_pCachedPaths || m_pCachedPaths->revision() != tCacheRevision)) ||
                        pActive->m_tState.load(std::memory_order_acquire) != PaneConnectionState::Connected)
                    {
                        return false;
                    }
                    const bool bAccepted =
                        pTerminal->TryAcceptClientCompletion(*pSnapshot,
                                                             tOwnedSuffix->text,
                                                             [tInput = pActive->m_pInput](std::string_view sBytes)
                                                             {
                                                                 return tInput->Push(sBytes);
                                                             });
                    if (bAccepted)
                    {
                        m_tCompletionFeedback.Accept(tFeedback);
                        pActive->m_tTask.notify(); // 后缀与紧随的Enter仍走同一FIFO，不等待网络。
                    }
                    return bAccepted;
                },
                [this,
                 tWeakController,
                 tWeakPane,
                 pTerminal,
                 nGeneration,
                 nSerial,
                 nRevision,
                 nValidationGeneration,
                 pSnapshot,
                 tFeedback = tEntry.m_tFeedback,
                 tFromCache = tEntry.m_bFromCache,
                 tCacheRevision = pBatch->m_nCacheRevision](std::uint64_t nOffered)
                {
                    if (tWeakController.expired() || tWeakPane.expired() || nOffered != pSnapshot->input_revision)
                    {
                        return;
                    }
                    auto *pActive = Find(*pTerminal);
                    // Esc 已清覆盖层并递增输入代次，不能再以 QueryIsCurrent 检查旧代次。
                    // 仍必须核对会话、历史/验证代次及目录，迟到或撤销的建议不记拒绝。
                    if (pActive && pActive->m_nGeneration == nGeneration && pActive->m_nHistoryQuerySerial == nSerial &&
                        !pActive->m_bHistoryRevoked && pActive->m_nValidationGeneration == nValidationGeneration &&
                        pActive->m_tState.load(std::memory_order_acquire) == PaneConnectionState::Connected &&
                        m_pCommandHistory && m_pCommandHistory->preferences().enabled &&
                        m_pCommandHistory->revision() == nRevision &&
                        (!tFromCache || (m_pCachedPaths && m_pCachedPaths->revision() == tCacheRevision)) &&
                        pTerminal->completion_working_directory() == pSnapshot->directory &&
                        pTerminal->transport_snapshot().generation == pSnapshot->transport.generation)
                    {
                        m_tCompletionFeedback.Reject(tFeedback);
                    }
                });
            arCandidates.back().expires_at = tExpiresAt;
        }
        tPane.m_bHasPathSuggestions = bHasPaths;
        pTerminal->SetCompletionSuggestions(std::move(arCandidates), pSnapshot->input_revision, pSnapshot->prefix);
    }

    // 逐批补足排序靠前的有效候选。每批5目标、整轮32目标，2秒后不再开启新批次。
    void ContinuePathValidation(PaneSession &tPane,
                                std::uint64_t nGeneration,
                                std::uint64_t nSerial,
                                std::uint64_t nRevision,
                                std::uint64_t nValidationGeneration,
                                std::shared_ptr<ui::TerminalCompletionSnapshot> pSnapshot,
                                std::shared_ptr<TCompletionCandidateBatch> pBatch,
                                std::shared_ptr<int> pQueryLifetime)
    {
        if (!QueryIsCurrent(tPane, nGeneration, nSerial, nRevision, nValidationGeneration, *pSnapshot))
        {
            PublishCandidates(
                tPane, nGeneration, nSerial, nRevision, nValidationGeneration, pSnapshot, pBatch, {}, true);
            return;
        }
        const auto tNow = std::chrono::steady_clock::now();
        if (pBatch->m_tDeadline == std::chrono::steady_clock::time_point{})
        {
            pBatch->m_tDeadline = tNow + std::chrono::seconds(2);
        }
        auto tIndices = pBatch->NextTargets(m_pCachedPaths && m_pCachedPaths->revision() == pBatch->m_nCacheRevision);
        const bool bFinal = tIndices.empty() || tNow >= pBatch->m_tDeadline;
        PublishCandidates(tPane,
                          nGeneration,
                          nSerial,
                          nRevision,
                          nValidationGeneration,
                          pSnapshot,
                          pBatch,
                          pBatch->Validated(),
                          bFinal,
                          pBatch->m_tFirstChecked);
        if (bFinal)
        {
            return;
        }
        std::vector<CompletionValidationTarget> arTargets;
        for (auto tI : tIndices)
        {
            arTargets.push_back(pBatch->m_arTargets[tI]);
        }
        const std::weak_ptr tWeakController = m_pCallbackLifetime;
        const std::weak_ptr tWeakPane = tPane.m_pLifetime;
        auto *pTerminal = tPane.m_pTerminal;
        const bool bAccepted = m_pCompletionValidation->Request(
            tPane.m_nCompletionPaneId,
            {tPane.m_tProfile, tPane.m_tHistoryContext, 0},
            std::move(arTargets),
            [this,
             tWeakController,
             tWeakPane,
             pTerminal,
             nGeneration,
             nSerial,
             nRevision,
             nValidationGeneration,
             pSnapshot,
             pBatch,
             pQueryLifetime,
             tIndices = std::move(tIndices)](auto tResult)
            {
                if (tWeakController.expired() || tWeakPane.expired())
                {
                    return;
                }
                auto *pActive = Find(*pTerminal);
                if (!pActive)
                {
                    return;
                }
                if (!QueryIsCurrent(*pActive, nGeneration, nSerial, nRevision, nValidationGeneration, *pSnapshot))
                {
                    PublishCandidates(
                        *pActive, nGeneration, nSerial, nRevision, nValidationGeneration, pSnapshot, pBatch, {}, true);
                    return;
                }
                pActive->m_pHomeQueryLifetime.reset();
                if (tResult.status && tResult.valid.size() == tIndices.size())
                {
                    if (pBatch->m_tFirstChecked == std::chrono::steady_clock::time_point{})
                    {
                        pBatch->m_tFirstChecked = tResult.validated_at;
                    }
                    else
                    {
                        pBatch->m_tFirstChecked = (std::min)(pBatch->m_tFirstChecked, tResult.validated_at);
                    }
                    for (std::size_t nN = 0; nN < tIndices.size(); ++nN)
                    {
                        pBatch->m_arChecked[tIndices[nN]] = tResult.valid[nN] ? 1 : 0;
                        pBatch->m_arCheckedAt[tIndices[nN]] = tResult.validated_at;
                    }
                    if (!tResult.verified_home.empty() && tResult.verified_home.front() == '/' &&
                        pActive->m_sCompletionHome != tResult.verified_home)
                    {
                        pActive->m_sCompletionHome = std::move(tResult.verified_home);
                        pTerminal->SetCompletionVerifiedHomeDirectory(pActive->m_sCompletionHome);
                    }
                    ContinuePathValidation(*pActive,
                                           nGeneration,
                                           nSerial,
                                           nRevision,
                                           nValidationGeneration,
                                           pSnapshot,
                                           pBatch,
                                           pQueryLifetime);
                }
                else
                {
                    PublishCandidates(*pActive,
                                      nGeneration,
                                      nSerial,
                                      nRevision,
                                      nValidationGeneration,
                                      pSnapshot,
                                      pBatch,
                                      pBatch->Validated(),
                                      true,
                                      pBatch->m_tFirstChecked);
                }
            });
        if (!bAccepted)
        {
            PublishCandidates(tPane,
                              nGeneration,
                              nSerial,
                              nRevision,
                              nValidationGeneration,
                              pSnapshot,
                              pBatch,
                              pBatch->Validated(),
                              true,
                              pBatch->m_tFirstChecked);
        }
    }

    // 补全协调 4/4：合并历史/目录缓存/内置命令，排序去重后执行本轮元数据校验。
    void QueryHistoryImpl(PaneSession &tPane)
    {
        if (!m_pCommandHistory || !m_pCommandHistory->preferences().enabled || tPane.m_bHistoryRevoked ||
            tPane.m_tHistoryContext.server_id.empty() || tPane.m_pInput->state().activity_exhausted ||
            tPane.m_tState.load(std::memory_order_acquire) != PaneConnectionState::Connected)
        {
            return;
        }
        auto tCaptured = tPane.m_pTerminal->CaptureClientCompletion();
        if (!tCaptured)
        {
            tPane.CancelHistoryQuery();
            return;
        }
        if (tPane.m_bHistoryQueryPending && !tPane.m_pHistoryQueryLifetime.expired() && tPane.m_pHistoryQuerySnapshot &&
            tPane.m_pHistoryQuerySnapshot->input_revision == tCaptured->input_revision &&
            tPane.m_pHistoryQuerySnapshot->directory == tCaptured->directory)
        {
            return;
        }
        tPane.CancelHistoryQuery();
        auto tSnapshot = std::make_shared<ui::TerminalCompletionSnapshot>(std::move(*tCaptured));
        auto tPrefix = WideToUtf8(tSnapshot->prefix);
        SecretTextGuard tPrefixGuard{tPrefix};
        // 只在路径语义确实需要 home 时建元数据连接；普通命令和空提示符不触网。
        // 用虚拟绝对目录做纯语法探测，不执行命令，也不把探测结果用于实际验证。
        if (tPane.m_sCompletionHome.empty() &&
            (!tSnapshot->directory.usable() || tPrefix.find('~') != std::string::npos))
        {
            auto tProbe = tPrefix + "__slink_path_probe__";
            SecretTextGuard tWipeProbe{tProbe};
            const auto tPaths = terminal::AnalyzeCompletionPathTargets(
                tProbe, {"/", terminal::WorkingDirectoryConfidence::Explicit, 0}, "/__slink_home_a__");
            const auto tAlternate = terminal::AnalyzeCompletionPathTargets(
                tProbe, {"/", terminal::WorkingDirectoryConfidence::Explicit, 0}, "/__slink_home_b__");
            bool bNeedsHome{};
            for (std::size_t nIndex = 0; nIndex < tPaths.size(); ++nIndex)
            {
                if (tPaths[nIndex].kind != terminal::CompletionPathKind::Unsupported &&
                    ((tPaths[nIndex].relative && !tSnapshot->directory.usable()) ||
                     (nIndex < tAlternate.size() && tPaths[nIndex].path != tAlternate[nIndex].path)))
                {
                    bNeedsHome = true;
                }
            }
            if (bNeedsHome)
            {
                EnsureCompletionHome(tPane);
            }
        }
        const auto tGeneration = tPane.m_nGeneration;
        const auto tRevision = m_pCommandHistory->revision();
        const auto tValidationGeneration = tPane.m_nValidationGeneration;
        const auto tSerial = ++tPane.m_nHistoryQuerySerial;
        const std::weak_ptr tWeakController = m_pCallbackLifetime;
        const std::weak_ptr tWeakPane = tPane.m_pLifetime;
        auto *pTerminal = tPane.m_pTerminal;
        const auto tQueryLifetime = std::make_shared<int>(0);
        tPane.m_pHistoryQueryLifetime = tQueryLifetime;
        tPane.m_pHistoryQuerySnapshot = tSnapshot;
        tPane.m_bHistoryQueryPending = true;
        const auto tQueryCancel = std::make_shared<std::atomic_bool>(false);
        tPane.m_pHistoryQueryCancel = tQueryCancel;
        const bool bQueued = m_pCommandHistory->Suggest(
            terminal::HistorySuggestionScope{tPane.m_tHistoryContext},
            tSnapshot->directory.path,
            tPrefix,
            [this,
             tWeakController,
             tWeakPane,
             pTerminal,
             tGeneration,
             tRevision,
             tSerial,
             tValidationGeneration,
             tSnapshot,
             tQueryCancel,
             tQueryLifetime,
             tDispatcher = m_pUiDispatcher](auto tResult) mutable
            {
                THistoryResultGuard tWipe{tResult};
                if (tWeakController.expired() || tWeakPane.expired() || tQueryCancel->load())
                {
                    return;
                }
                auto tReply = std::make_shared<THistorySuggestionReply>(std::move(tResult));
                tDispatcher->post(
                    [this,
                     tWeakController,
                     tWeakPane,
                     pTerminal,
                     tGeneration,
                     tRevision,
                     tSerial,
                     tValidationGeneration,
                     tSnapshot,
                     tQueryLifetime,
                     tReply]()
                    {
                        if (tWeakController.expired() || tWeakPane.expired())
                        {
                            return;
                        }
                        auto *pCurrent = Find(*pTerminal);
                        if (!pCurrent || pCurrent->m_nGeneration != tGeneration ||
                            pCurrent->m_nHistoryQuerySerial != tSerial)
                        {
                            return;
                        }
                        if (!QueryIsCurrent(
                                *pCurrent, tGeneration, tSerial, tRevision, tValidationGeneration, *tSnapshot))
                        {
                            pCurrent->m_bHistoryQueryPending = false;
                            pCurrent->m_pHistoryQuerySnapshot.reset();
                            pTerminal->RequestCompletionQuery();
                            return;
                        }
                        auto tPrefix = WideToUtf8(tSnapshot->prefix);
                        SecretTextGuard tPrefixGuard{tPrefix};
                        auto tBatch = std::make_shared<TCompletionCandidateBatch>();
                        // 先确定缓存来源，防止重复历史优先入队后丢失末参数的路径语义。
                        std::vector<std::string> arCachedCandidates;
                        TCommandCandidatesGuard tWipeCached{arCachedCandidates};
                        if (m_pCachedPaths)
                        {
                            tBatch->m_nCacheRevision = m_pCachedPaths->revision();
                            arCachedCandidates = m_pCachedPaths->Suggest(
                                pCurrent->m_tHistoryContext, tPrefix, tSnapshot->directory.path, 32);
                            if (tBatch->m_nCacheRevision != m_pCachedPaths->revision())
                            {
                                for (auto &tCommand : arCachedCandidates)
                                {
                                    SecureZeroMemory(tCommand.data(), tCommand.size());
                                }
                                arCachedCandidates.clear();
                            }
                        }
                        struct RankedInput
                        {
                            const std::string *m_pCommand{};
                            bool m_bFromCache{};
                            bool m_bFromHistory{};
                            bool m_bSameDirectory{};
                            std::string_view m_sOriginDirectory;
                            terminal::CompletionRankingFeedback::Token m_tFeedback;
                            std::uint8_t m_nPenalty{};
                            std::uint8_t m_nFrequency{};
                            std::int64_t m_nLastUsed{};
                        };
                        std::vector<RankedInput> arInputs;
                        arInputs.reserve(terminal::CommandHistoryService::kMaximumSuggestionCandidates +
                                         arCachedCandidates.size() + 5);
                        const auto tAddInput = [&](const std::string &sCommand,
                                                   bool bFromCache,
                                                   std::string_view sOrigin,
                                                   bool bFromHistory = false,
                                                   std::uint64_t nUses = 1,
                                                   std::int64_t nLastUsed = 0)
                        {
                            const bool bSameDirectory =
                                !tSnapshot->directory.path.empty() && sOrigin == tSnapshot->directory.path;
                            const auto tExisting = std::ranges::find_if(arInputs,
                                                                        [&](const auto &tItem)
                                                                        {
                                                                            return *tItem.m_pCommand == sCommand;
                                                                        });
                            // 先合并来源，避免重复命令反复散列/转码。缓存来源仍须保留，
                            // 不能因另一目录的同名历史排在前面，就丢掉当前目录的有效候选。
                            if (tExisting != arInputs.end())
                            {
                                tExisting->m_bFromCache |= bFromCache;
                                if (bSameDirectory && !tExisting->m_bSameDirectory)
                                {
                                    tExisting->m_sOriginDirectory = sOrigin;
                                    tExisting->m_bFromHistory = bFromHistory;
                                }
                                tExisting->m_bSameDirectory |= bSameDirectory;
                                tExisting->m_nFrequency =
                                    std::max(tExisting->m_nFrequency, terminal::CompletionFrequencyWeight(nUses));
                                tExisting->m_nLastUsed = std::max(tExisting->m_nLastUsed, nLastUsed);
                                return;
                            }
                            arInputs.push_back({&sCommand,
                                                bFromCache,
                                                bFromHistory,
                                                bSameDirectory,
                                                sOrigin,
                                                {},
                                                0,
                                                terminal::CompletionFrequencyWeight(nUses),
                                                nLastUsed});
                        };
                        if (tReply->m_arResult)
                        {
                            for (const auto &tItem : tReply->m_arResult.value())
                            {
                                tAddInput(tItem.command,
                                          std::ranges::find(arCachedCandidates, tItem.command) !=
                                              arCachedCandidates.end(),
                                          tItem.cwd,
                                          true,
                                          tItem.use_count,
                                          tItem.last_used);
                            }
                        }
                        for (const auto &tItem : arCachedCandidates)
                        {
                            tAddInput(tItem, true, {});
                        }
                        auto tBuiltins = terminal::CompleteBuiltinCommands(tPrefix, 5);
                        TCommandCandidatesGuard tWipeBuiltins{tBuiltins};
                        for (const auto &tItem : tBuiltins)
                        {
                            tAddInput(tItem, false, {});
                        }
                        std::vector<std::string_view> arRankingCommands;
                        arRankingCommands.reserve(arInputs.size());
                        for (const auto &tItem : arInputs)
                        {
                            arRankingCommands.emplace_back(*tItem.m_pCommand);
                        }
                        const auto tFeedback = m_tCompletionFeedback.EvaluateBatch(
                            pCurrent->m_tHistoryContext, tSnapshot->directory.path, arRankingCommands);
                        if (tFeedback.size() == arInputs.size())
                        {
                            for (std::size_t nIndex = 0; nIndex < arInputs.size(); ++nIndex)
                            {
                                arInputs[nIndex].m_tFeedback = tFeedback[nIndex].token;
                                arInputs[nIndex].m_nPenalty = tFeedback[nIndex].penalty;
                            }
                        }
                        // 先对全部来源排序，再分配最多五个元数据目标。否则被拒绝的路径可能
                        // 先耗尽校验预算，导致权重更高的候选根本没有机会参与本轮查询。
                        std::stable_sort(arInputs.begin(),
                                         arInputs.end(),
                                         [](const auto &tA, const auto &tB)
                                         {
                                             if (tA.m_nPenalty != tB.m_nPenalty)
                                             {
                                                 return tA.m_nPenalty < tB.m_nPenalty;
                                             }
                                             if (tA.m_bSameDirectory != tB.m_bSameDirectory)
                                             {
                                                 return tA.m_bSameDirectory;
                                             }
                                             if (tA.m_nFrequency != tB.m_nFrequency)
                                             {
                                                 return tA.m_nFrequency > tB.m_nFrequency;
                                             }
                                             return tA.m_nLastUsed > tB.m_nLastUsed;
                                         });
                        // 来源已被各自配额限制；一次预留避免增长时反复分配/搬移命令正文。
                        tBatch->m_arEntries.reserve(arInputs.size());
                        std::size_t nGenericCount{};
                        const auto tAppend = [&](const std::string &sCandidate,
                                                 bool bFromCache,
                                                 std::string_view sOriginDirectory,
                                                 bool bFromHistory,
                                                 const terminal::CompletionRankingFeedback::Token &tFeedback)
                        {
                            if (!sCandidate.starts_with(tPrefix) || sCandidate.size() <= tPrefix.size() ||
                                std::ranges::any_of(tBatch->m_arEntries,
                                                    [&](const auto &tItem)
                                                    {
                                                        return tItem.m_sCommand == sCandidate;
                                                    }))
                            {
                                return;
                            }
                            auto tSuffix = Utf8ToWide(std::string_view(sCandidate).substr(tPrefix.size()));
                            TSecretWideTextGuard tSuffixWipe{tSuffix};
                            if (!pTerminal->CanDisplayCompletionSuggestion(tSuffix))
                            {
                                return;
                            }
                            const auto tPaths = terminal::AnalyzeCompletionPathTargets(
                                sCandidate, tSnapshot->directory, pCurrent->m_sCompletionHome, bFromCache);
                            // 不完整输入（例如尚未闭合的引号）可能无法作前缀语法探测，
                            // 此时由完整历史候选确认确实缺 home，再按需发起引导。
                            if (pCurrent->m_sCompletionHome.empty() &&
                                std::ranges::any_of(tPaths,
                                                    [](const auto &tPath)
                                                    {
                                                        return tPath.kind !=
                                                                   terminal::CompletionPathKind::Unsupported &&
                                                               tPath.kind != terminal::CompletionPathKind::None &&
                                                               tPath.path.empty();
                                                    }))
                            {
                                EnsureCompletionHome(*pCurrent);
                            }
                            if (tPaths.size() > 5 ||
                                std::ranges::any_of(tPaths,
                                                    [](const auto &tPath)
                                                    {
                                                        return tPath.kind ==
                                                                   terminal::CompletionPathKind::Unsupported ||
                                                               tPath.path.empty();
                                                    }))
                            {
                                return;
                            }
                            std::array<std::optional<std::size_t>, 5> arValidationIndices{};
                            if (!tPaths.empty())
                            {
                                if (bFromHistory && !bFromCache &&
                                    std::ranges::any_of(tPaths,
                                                        [](const auto &tPath)
                                                        {
                                                            return tPath.relative;
                                                        }) &&
                                    (sOriginDirectory.empty() || sOriginDirectory != tSnapshot->directory.path))
                                {
                                    return;
                                }
                                if (!tBatch->AddTargets(tPaths, arValidationIndices))
                                {
                                    return;
                                }
                            }
                            else if (nGenericCount >= 5)
                            {
                                return;
                            }
                            else
                            {
                                ++nGenericCount;
                            }
                            auto &tEntry = tBatch->m_arEntries.emplace_back();
                            tEntry.m_sCommand = sCandidate;
                            tEntry.m_bFromCache = bFromCache;
                            tEntry.m_arValidationIndices = arValidationIndices;
                            tEntry.m_tFeedback = tFeedback;
                        };
                        for (const auto &tItem : arInputs)
                        {
                            tAppend(*tItem.m_pCommand,
                                    tItem.m_bFromCache,
                                    tItem.m_sOriginDirectory,
                                    tItem.m_bFromHistory,
                                    tItem.m_tFeedback);
                        }
                        if (tBatch->m_arTargets.empty() || !m_pCompletionValidation)
                        {
                            PublishCandidates(*pCurrent,
                                              tGeneration,
                                              tSerial,
                                              tRevision,
                                              tValidationGeneration,
                                              tSnapshot,
                                              tBatch,
                                              {});
                            return;
                        }
                        ContinuePathValidation(*pCurrent,
                                               tGeneration,
                                               tSerial,
                                               tRevision,
                                               tValidationGeneration,
                                               tSnapshot,
                                               tBatch,
                                               tQueryLifetime);
                    });
            },
            terminal::CommandHistoryService::kMaximumSuggestionCandidates,
            tQueryCancel);
        if (!bQueued)
        {
            tPane.m_bHistoryQueryPending = false;
            tPane.m_pHistoryQuerySnapshot.reset();
        }
    }

    void NotifyState(PaneSession &tPane, const ui::ViewPhase tPhase, std::wstring sMessage = {})
    {
        if (m_tStateCallback)
        {
            m_tStateCallback(*tPane.m_pTerminal, {tPhase, std::move(sMessage), ui::ViewRecoveryAction::None});
        }
    }

    void
    OnAttemptComplete(ui::TerminalControl *pTerminal, const std::uint64_t nGeneration, ssh::ReactorTaskResult tResult)
    {
        if (!pTerminal)
        {
            return;
        }
        auto *pPane = Find(*pTerminal);
        if (!pPane || pPane->m_nGeneration != nGeneration ||
            pPane->m_tState.load(std::memory_order_acquire) == PaneConnectionState::Closing)
        {
            return;
        }
        pPane->CancelHistoryQuery();
        pPane->m_bHistoryQueryPending = false;
        pPane->m_pHistoryQuerySnapshot.reset();
        if (m_pCompletionValidation)
        {
            m_pCompletionValidation->Cancel(pPane->m_nCompletionPaneId);
        }
        ++pPane->m_nHistoryQuerySerial;
        pPane->m_tHistoryContext = {};
        pPane->m_pTerminal->SetCompletionQueryCallback({});
        pPane->m_pTerminal->SetOutputResumeCallback({});
        pPane->m_pTerminal->EnableClientCompletion(false);
        if (tResult.cancelled)
        {
            return;
        }
        pPane->m_tState.store(IsNonRetryable(tResult.status) ? PaneConnectionState::FailedNonRetryable
                                                             : PaneConnectionState::DisconnectedReconnectable,
                              std::memory_order_release);
        NotifyState(*pPane,
                    IsNonRetryable(tResult.status) ? ui::ViewPhase::Error : ui::ViewPhase::Disconnected,
                    tResult.status.message());
    }

    void StartAttempt(PaneSession &tPane, const bool bReconnecting)
    {
        tPane.CancelHistoryQuery();
        tPane.m_pTerminal->SetCompletionQueryCallback({});
        tPane.m_pTerminal->ResetClientCompletionSession();
        if (!m_tAuthenticationProvider)
        {
            return;
        }
        const std::weak_ptr<int> pAuthenticationLifetime = m_pCallbackLifetime;
        const std::weak_ptr<int> pAuthenticationPane = tPane.m_pLifetime;
        auto tProvider = m_tAuthenticationProvider;
        const auto tAuthenticationProfile = tPane.m_tProfile;
        auto tAuthentication = tProvider(*tPane.m_pTerminal, tAuthenticationProfile);
        if (pAuthenticationLifetime.expired() || pAuthenticationPane.expired())
        {
            return; // 凭据弹窗的模态消息循环可能已关闭此标签或整个控制器。
        }
        if (!tAuthentication)
        {
            if (tAuthentication.status().code() != ErrorCode::cancelled)
            {
                FeedStatus(tPane.m_pTerminal, tAuthentication.status().message(), true);
            }
            tPane.m_tState.store(PaneConnectionState::FailedNonRetryable, std::memory_order_release);
            NotifyState(tPane, ui::ViewPhase::Error, tAuthentication.status().message());
            return;
        }
        tPane.m_pTerminal->SetOutputResumeCallback({});
        if (tPane.m_pReactor)
        {
            tPane.m_pReactor->shutdown();
            tPane.m_pReactor.reset();
        }
        tPane.m_tHistoryContext = {};
        tPane.m_bHistoryQueryPending = false;
        ++tPane.m_nHistoryQuerySerial;
        tPane.m_pTerminal->EnableClientCompletion(false);
        tPane.m_bCloseRequested.store(false, std::memory_order_release);
        tPane.m_tState.store(bReconnecting ? PaneConnectionState::Reconnecting : PaneConnectionState::Connecting,
                             std::memory_order_release);
        const std::uint64_t nGeneration = ++tPane.m_nGeneration;
        NotifyState(tPane, ui::ViewPhase::Connecting);
        const std::weak_ptr<int> pWeakLifetime = m_pCallbackLifetime;
        const std::weak_ptr<int> pWeakPane = tPane.m_pLifetime;
        auto tNotifyState =
            [this, pWeakLifetime, pWeakPane, tTerminal = tPane.m_pTerminal, nGeneration](const ui::ViewPhase tPhase)
        {
            m_pUiDispatcher->post(
                [this, pWeakLifetime, pWeakPane, tTerminal, nGeneration, tPhase]
                {
                    if (pWeakLifetime.expired() || pWeakPane.expired())
                    {
                        return;
                    }
                    if (auto *pCurrent = Find(*tTerminal); pCurrent && pCurrent->m_nGeneration == nGeneration)
                    {
                        NotifyState(*pCurrent, tPhase);
                    }
                });
        };
        HistoryReadyCallback tHistoryReady =
            [this, pWeakLifetime, pWeakPane, tTerminal = tPane.m_pTerminal, nGeneration, tDispatcher = m_pUiDispatcher](
                terminal::HistoryContext tContext)
        {
            tDispatcher->post(
                [this, pWeakLifetime, pWeakPane, tTerminal, nGeneration, tContext = std::move(tContext)]() mutable
                {
                    if (!pWeakLifetime.expired() && !pWeakPane.expired())
                    {
                        BindClientHistory(*tTerminal, nGeneration, std::move(tContext));
                    }
                });
        };
        try
        {
            tPane.m_pReactor = std::make_unique<ssh::NetworkReactor>(m_pUiDispatcher);
            auto *pReactor = tPane.m_pReactor.get();
            // 闭包只保留Reactor的weak引用，不捕获Pane/Terminal；迟到通知安全失效。
            tPane.m_pTerminal->SetOutputResumeCallback(pReactor->make_waker());
            auto tAuthenticationData = std::make_shared<TerminalAuthentication>(std::move(tAuthentication).value());
            auto *pPanePointer = &tPane;
            tPane.m_tTask = tPane.m_pReactor->submit(
                [pPanePointer,
                 pReactor,
                 tProfile = tPane.m_tProfile,
                 tKnownHosts = m_sKnownHosts,
                 tDispatcher = m_pUiDispatcher,
                 tApproval =
                     [tApprove = m_tHostKeyApproval, tTerminal = tPane.m_pTerminal, pWeakLifetime, pWeakPane](
                         const storage::ServerProfile &tProfile, const ssh::HostKeyInfo &tKey)
                 {
                     return !pWeakLifetime.expired() && !pWeakPane.expired() && tApprove &&
                            tApprove(*tTerminal, tProfile, tKey);
                 },
                 tCurrentOwner = [tTerminal = tPane.m_pTerminal, pWeakLifetime, pWeakPane]() -> HWND
                 {
                     return pWeakLifetime.expired() || pWeakPane.expired() ? nullptr
                                                                           : GetAncestor(tTerminal->hwnd(), GA_ROOT);
                 },
                 tAuthentication = std::move(tAuthenticationData),
                 tOwner = m_hOwner,
                 bReconnecting,
                 tHistoryReady = std::move(tHistoryReady),
                 tNotifyState = std::move(tNotifyState)](const ssh::CancellationToken &tCancellation) mutable
                {
                    return RunTerminalSession(*pPanePointer,
                                              *pReactor,
                                              tCancellation,
                                              tProfile,
                                              tKnownHosts,
                                              tDispatcher,
                                              tApproval,
                                              std::move(*tAuthentication),
                                              tOwner,
                                              bReconnecting,
                                              tNotifyState,
                                              std::move(tHistoryReady),
                                              {},
                                              std::move(tCurrentOwner));
                },
                [this, pWeakLifetime, pWeakPane, tTerminal = tPane.m_pTerminal, nGeneration](
                    ssh::ReactorTaskResult tResult)
                {
                    if (pWeakLifetime.expired() || pWeakPane.expired())
                    {
                        return;
                    }
                    OnAttemptComplete(tTerminal, nGeneration, std::move(tResult));
                });
        }
        catch (const std::exception &tError)
        {
            tPane.m_pTerminal->SetOutputResumeCallback({});
            tPane.m_tState.store(PaneConnectionState::FailedNonRetryable, std::memory_order_release);
            NotifyState(tPane, ui::ViewPhase::Error, L"无法启动 SSH 网络线程");
            FeedStatus(
                tPane.m_pTerminal, L"无法启动 SSH 网络线程：" + Utf8ToWide(tError.what() ? tError.what() : ""), true);
        }
    }

    bool AdmitInput(PaneSession &tPane, const ui::TerminalInputEvent tEvent)
    {
        if (tEvent.bytes.empty())
        {
            return false;
        }
        const auto tState = tPane.m_tState.load(std::memory_order_acquire);
        if (tState == PaneConnectionState::Closing || tState == PaneConnectionState::FailedNonRetryable ||
            (tEvent.origin == ui::TerminalInputOrigin::Protocol && tState != PaneConnectionState::Connected))
        {
            return false;
        }
        const bool bInvalidatesPrompt =
            tEvent.origin == ui::TerminalInputOrigin::User && (tEvent.bytes == "\r" || tEvent.bytes == "\n");
        const bool bInterrupt = tEvent.origin == ui::TerminalInputOrigin::User && tEvent.bytes == "\x03";
        if (!(bInterrupt ? tPane.m_pInput->PushInterrupt() : tPane.m_pInput->Push(tEvent.bytes, bInvalidatesPrompt)))
        {
            tPane.m_pTerminal->EnableClientCompletion(false);
            FeedStatus(tPane.m_pTerminal, L"断线输入缓存已达到 1 MiB，后续输入已拒绝。", true);
            return false;
        }
        // 入队成功就是回执边界。先唤醒，后续补全缓存失效即使失败也不能延误中断，
        // 更不能向上报告“未入队”导致调用者重复提交。
        tPane.m_tTask.notify();
        // 在入队成功边界撤销，不等待rm/mv结束或Shell下一次返回提示符。
        if (tEvent.origin == ui::TerminalInputOrigin::User &&
            (bInterrupt || tEvent.bytes.find_first_of("\r\n") != std::string_view::npos))
        {
            try
            {
                InvalidateRelatedValidation(tPane.m_tProfile.id, tPane.m_pTerminal);
            }
            catch (...)
            {
                core::LogWarn(L"SLink: input accepted; completion invalidation was deferred.\n");
            }
        }
        if (tEvent.origin == ui::TerminalInputOrigin::User && tState == PaneConnectionState::DisconnectedReconnectable)
        {
            auto tExpected = PaneConnectionState::DisconnectedReconnectable;
            if (tPane.m_tState.compare_exchange_strong(
                    tExpected, PaneConnectionState::Reconnecting, std::memory_order_acq_rel))
            {
                StartAttempt(tPane, true);
                return true;
            }
        }
        tPane.m_tTask.notify();
        return true;
    }

    void Disconnect(ui::TerminalControl &tTerminal)
    {
        core::PerfScope tTiming("terminal_disconnect");
        tTerminal.SetTransportEncodingCallback({});
        tTerminal.EnableClientCompletion(false);
        tTerminal.SetCompletionQueryCallback({});
        const auto tLocal = std::find_if(m_arLocalSessions.begin(),
                                         m_arLocalSessions.end(),
                                         [&tTerminal](const auto &tValue)
                                         {
                                             return tValue->terminal() == &tTerminal;
                                         });
        if (tLocal != m_arLocalSessions.end())
        {
            (*tLocal)->Stop();
            m_arLocalSessions.erase(tLocal);
        }
        const auto tIt = std::find_if(m_arSessions.begin(),
                                      m_arSessions.end(),
                                      [&tTerminal](const auto &tValue)
                                      {
                                          return tValue->m_pTerminal == &tTerminal;
                                      });
        if (tIt == m_arSessions.end())
        {
            tTerminal.SetInputCallback({});
            tTerminal.SetResizeCallback({});
            tTerminal.SetOutputResumeCallback({});
            return;
        }
        tTerminal.SetInputCallback({});
        tTerminal.SetResizeCallback({});
        tTerminal.SetOutputResumeCallback({});
        auto &tPane = **tIt;
        tPane.CancelHistoryQuery();
        if (m_pCompletionValidation)
        {
            m_pCompletionValidation->Cancel(tPane.m_nCompletionPaneId);
        }
        tPane.m_tState.store(PaneConnectionState::Closing, std::memory_order_release);
        tPane.m_bCloseRequested.store(true, std::memory_order_release);
        {
            core::PerfScope tCancelTiming("terminal_close_cancel");
            tPane.m_tTask.notify();
            tPane.m_tTask.cancel();
        }
        if (tPane.m_pReactor)
        {
            core::PerfScope tJoinTiming("terminal_close_join");
            tPane.m_pReactor->shutdown();
        }
        m_arSessions.erase(tIt);
    }

    void Shutdown()
    {
        m_pCallbackLifetime.reset();
        while (!m_arLocalSessions.empty())
        {
            auto tSession = std::move(m_arLocalSessions.back());
            m_arLocalSessions.pop_back();
            tSession->Stop();
        }
        while (!m_arSessions.empty())
        {
            Disconnect(*m_arSessions.back()->m_pTerminal);
        }
    }
};

TerminalSessionController::TerminalSessionController(HWND hOwner,
                                                     std::shared_ptr<ssh::IUiDispatcher> pUiDispatcher,
                                                     std::filesystem::path sKnownHosts,
                                                     AuthenticationProvider tAuthenticationProvider,
                                                     HostKeyApproval tHostKeyApproval)
    : m_pImpl(std::make_unique<Impl>())
{
    m_pImpl->m_hOwner = hOwner;
    m_pImpl->m_pUiDispatcher = std::move(pUiDispatcher);
    m_pImpl->m_sKnownHosts = std::move(sKnownHosts);
    m_pImpl->m_tAuthenticationProvider = std::move(tAuthenticationProvider);
    m_pImpl->m_tHostKeyApproval = std::move(tHostKeyApproval);
}

TerminalSessionController::~TerminalSessionController()
{
    Shutdown();
}

void TerminalSessionController::Connect(ui::TerminalControl &tTerminal, const storage::ServerProfile &tProfile)
{
    m_pImpl->Disconnect(tTerminal);
    if (!ssh::libssh2_enabled())
    {
        FeedStatus(&tTerminal, L"此构建未启用 libssh2，无法建立真实 SSH 连接。", true);
        if (m_pImpl->m_tStateCallback)
        {
            m_pImpl->m_tStateCallback(tTerminal, {ui::ViewPhase::Error, L"未启用 SSH", ui::ViewRecoveryAction::None});
        }
        return;
    }
    if (!m_pImpl->m_tAuthenticationProvider)
    {
        FeedStatus(&tTerminal, L"没有可用的安全认证提供器。", true);
        if (m_pImpl->m_tStateCallback)
        {
            m_pImpl->m_tStateCallback(tTerminal, {ui::ViewPhase::Error, L"无认证提供器", ui::ViewRecoveryAction::None});
        }
        return;
    }
    auto tPane = std::make_unique<PaneSession>(&tTerminal, tProfile);
    auto *pPanePointer = tPane.get();
    tTerminal.SetInputEnqueueCallback(
        [tController = m_pImpl.get(), pPanePointer](const ui::TerminalInputEvent tEvent)
        {
            return tController->AdmitInput(*pPanePointer, tEvent);
        });
    tTerminal.SetResizeCallback(
        [pPanePointer](std::size_t nRows, std::size_t nColumns)
        {
            {
                std::scoped_lock tLock(pPanePointer->m_tCommandMutex);
                pPanePointer->m_nResize = {
                    static_cast<std::uint32_t>(std::clamp<std::size_t>(nRows, nKMinimumPtyRows, 4096)),
                    static_cast<std::uint32_t>(std::clamp<std::size_t>(nColumns, nKMinimumPtyColumns, 4096))};
            }
            pPanePointer->m_tTask.notify();
        });
    {
        std::scoped_lock tLock(pPanePointer->m_tCommandMutex);
        pPanePointer->m_nResize = {
            static_cast<std::uint32_t>(std::clamp<std::size_t>(tTerminal.rows(), nKMinimumPtyRows, 4096)),
            static_cast<std::uint32_t>(std::clamp<std::size_t>(tTerminal.columns(), nKMinimumPtyColumns, 4096))};
    }

    m_pImpl->m_arSessions.push_back(std::move(tPane));
    m_pImpl->StartAttempt(*pPanePointer, false);
}

void TerminalSessionController::ConnectLocalCmd(ui::TerminalControl &tTerminal)
{
    m_pImpl->Disconnect(tTerminal);
    auto tSession = std::make_unique<LocalTerminalSession>(tTerminal);
    if (const Status tStatus = tSession->Start(); !tStatus)
    {
        FeedStatus(&tTerminal, tStatus.message(), true);
        if (m_pImpl->m_tStateCallback)
        {
            m_pImpl->m_tStateCallback(tTerminal,
                                      {ui::ViewPhase::Error, tStatus.message(), ui::ViewRecoveryAction::None});
        }
        return;
    }
    m_pImpl->m_arLocalSessions.push_back(std::move(tSession));
    if (m_pImpl->m_tStateCallback)
    {
        m_pImpl->m_tStateCallback(tTerminal, {ui::ViewPhase::Ready, {}, ui::ViewRecoveryAction::None});
    }
}

void TerminalSessionController::Disconnect(ui::TerminalControl &tTerminal)
{
    m_pImpl->Disconnect(tTerminal);
}

void TerminalSessionController::Shutdown()
{
    if (m_pImpl)
    {
        m_pImpl->Shutdown();
    }
}

void TerminalSessionController::SetStateCallback(StateCallback tCallback)
{
    m_pImpl->m_tStateCallback = std::move(tCallback);
}

void TerminalSessionController::SetCommandHistoryService(std::shared_ptr<terminal::CommandHistoryService> pHistory)
{
    m_pImpl->m_tCompletionFeedback.Clear();
    m_pImpl->m_pCommandHistory = std::move(pHistory);
    InvalidateCommandSuggestions(true);
}

void TerminalSessionController::SetCommandHistoryServiceProvider(
    std::function<std::shared_ptr<terminal::CommandHistoryService>()> pProvider)
{
    m_pImpl->m_pHistoryProvider = std::move(pProvider);
    InvalidateCommandSuggestions();
}

void TerminalSessionController::SetCachedPathCompletion(std::shared_ptr<terminal::CachedPathCompletion> pCache)
{
    m_pImpl->m_pCachedPaths = std::move(pCache);
    InvalidateCommandSuggestions();
}

void TerminalSessionController::SetCompletionValidationService(std::shared_ptr<CompletionValidationService> pService)
{
    if (m_pImpl->m_pCompletionValidation)
    {
        for (const auto &tPane : m_pImpl->m_arSessions)
        {
            m_pImpl->m_pCompletionValidation->Cancel(tPane->m_nCompletionPaneId);
        }
    }
    m_pImpl->m_pCompletionValidation = std::move(pService);
    InvalidateCommandSuggestions();
}

void TerminalSessionController::InvalidateCompletionValidation(std::string_view sServerId)
{
    m_pImpl->m_tCompletionFeedback.RemoveServer(sServerId);
    m_pImpl->InvalidateRelatedValidation(sServerId);
    for (auto &tPane : m_pImpl->m_arSessions)
    {
        if (tPane->m_tProfile.id != sServerId)
        {
            continue;
        }
        tPane->m_sCompletionHome.clear();
        tPane->m_pHomeQueryLifetime.reset();
        tPane->m_pTerminal->SetCompletionVerifiedHomeDirectory({});
        if (m_pImpl->m_pCompletionValidation)
        {
            m_pImpl->m_pCompletionValidation->Cancel(tPane->m_nCompletionPaneId);
        }
    }
}

void TerminalSessionController::InvalidateCommandSuggestions(bool bHistoryChanged)
{
    if (bHistoryChanged || !m_pImpl->m_pCommandHistory || !m_pImpl->m_pCommandHistory->preferences().enabled)
    {
        m_pImpl->m_tCompletionFeedback.Clear();
    }
    for (auto &tPane : m_pImpl->m_arSessions)
    {
        m_pImpl->ConfigureClientHistory(*tPane);
    }
}

void TerminalSessionController::RevokeCommandHistory(std::string_view sServerId)
{
    m_pImpl->m_tCompletionFeedback.RemoveServer(sServerId);
    for (auto &tPane : m_pImpl->m_arSessions)
    {
        if (tPane->m_tProfile.id != sServerId)
        {
            continue;
        }
        tPane->m_bHistoryRevoked = true;
        m_pImpl->ConfigureClientHistory(*tPane);
    }
}

} // namespace SLink::app
