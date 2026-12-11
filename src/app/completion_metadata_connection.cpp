#include "core/logging.hpp"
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

constexpr bool IsExpectedMetadataRejection(int nNativeCode, unsigned long nProtocolCode) noexcept
{
    // 协议状态可能残留自上一次应答，只有本次明确的 SFTP 协议错误才能作业务否定。
    return nNativeCode == LIBSSH2_ERROR_SFTP_PROTOCOL &&
           (nProtocolCode == LIBSSH2_FX_NO_SUCH_FILE || nProtocolCode == LIBSSH2_FX_NO_SUCH_PATH ||
            nProtocolCode == LIBSSH2_FX_PERMISSION_DENIED || nProtocolCode == LIBSSH2_FX_NOT_A_DIRECTORY ||
            nProtocolCode == LIBSSH2_FX_LINK_LOOP);
}

void Wipe(std::string &sValue) noexcept
{
    if (!sValue.empty())
    {
        SecureZeroMemory(sValue.data(), sValue.size());
        sValue.clear();
    }
}

void ClearAuthentication(FileSessionAuthentication &tAuthentication) noexcept
{
    std::visit(
        [](auto &tValue) noexcept
        {
            using T = std::decay_t<decltype(tValue)>;
            if constexpr (std::is_same_v<T, FilePasswordAuthentication>)
            {
                tValue.password.clear();
            }
            else if constexpr (std::is_same_v<T, FilePrivateKeyAuthentication>)
            {
                tValue.public_key.clear();
                tValue.private_key.clear();
                tValue.passphrase.clear();
            }
            else if constexpr (std::is_same_v<T, FileKeyboardInteractiveAuthentication>)
            {
                tValue.respond = {};
            }
        },
        tAuthentication);
}

struct TAuthenticationCleanup
{
    FileSessionAuthentication &m_tAuthentication;
    ~TAuthenticationCleanup()
    {
        ClearAuthentication(m_tAuthentication);
    }
};

void AssignPlain(std::string &sDestination, const storage::SecureBuffer &tBuffer)
{
    // 直接赋值到已受Guard保护的最终对象，避免短密码经move留下SSO临时副本。
    if (tBuffer.empty())
    {
        sDestination.clear();
    }
    else
    {
        sDestination.assign(reinterpret_cast<const char *>(tBuffer.bytes().data()), tBuffer.bytes().size());
    }
}

// 认证材料只在原生连接 owner 上短暂展开；上层调度器不接触任何明文凭据。
Status AuthenticateMetadata(ssh::SshSession &tSession,
                            const storage::ServerProfile &tProfile,
                            FileSessionAuthentication &tAuthentication,
                            std::chrono::milliseconds tTimeout = std::chrono::seconds(15),
                            ssh::OperationCancelled tCancelled = {})
{
    return std::visit(
        [&](auto &tValue) -> Status
        {
            using T = std::decay_t<decltype(tValue)>;
            if constexpr (std::is_same_v<T, FilePasswordAuthentication>)
            {
                ssh::PasswordAuth tRequest;
                struct TGuard
                {
                    ssh::PasswordAuth &m_tValue;
                    ~TGuard()
                    {
                        Wipe(m_tValue.password);
                    }
                } tGuard{tRequest};
                tRequest.username = tProfile.username;
                AssignPlain(tRequest.password, tValue.password);
                return tSession.authenticate(tRequest);
            }
            else if constexpr (std::is_same_v<T, FilePrivateKeyAuthentication>)
            {
                ssh::PrivateKeyAuth tRequest;
                struct TGuard
                {
                    ssh::PrivateKeyAuth &m_tValue;
                    ~TGuard()
                    {
                        Wipe(m_tValue.public_key);
                        Wipe(m_tValue.private_key);
                        Wipe(m_tValue.passphrase);
                    }
                } tGuard{tRequest};
                // 先建立擦除守卫，再逐项分配；后续口令分配失败也会擦除已生成的私钥副本。
                tRequest.username = tProfile.username;
                AssignPlain(tRequest.public_key, tValue.public_key);
                AssignPlain(tRequest.private_key, tValue.private_key);
                AssignPlain(tRequest.passphrase, tValue.passphrase);
                return tSession.authenticate(tRequest);
            }
            else if constexpr (std::is_same_v<T, FileAgentAuthentication>)
            {
                return tSession.authenticate(ssh::AgentAuth{tProfile.username}, tTimeout, tCancelled);
            }
            else
            {
                // 自动补全不消费 OTP，也不会因为键盘交互回调而弹出新认证窗口。
                return {ErrorCode::unsupported, L"补全校验不支持交互式认证。"};
            }
        },
        tAuthentication);
}

bool ValidPath(std::string_view sPath) noexcept
{
    return !sPath.empty() && sPath.front() == '/' && sPath.size() <= 32768 &&
           std::none_of(sPath.begin(),
                        sPath.end(),
                        [](unsigned char nCh)
                        {
                            return nCh < 0x20 || nCh == 0x7f;
                        });
}

Result<std::shared_ptr<ssh::SshSession>> ConnectMetadataSession(const ssh::SessionConfig &tConfig,
                                                                ssh::NetworkReactor &tReactor,
                                                                const ssh::CancellationToken &tToken,
                                                                const CompletionValidationCancellation &tCancellation)
{
    const auto tStopped = [&]
    {
        return tToken.is_cancelled() || IsCancelled(tCancellation);
    };
    if (tStopped())
    {
        return Cancelled();
    }
    // 在创建任何 socket 前完成可能分配的配置副本；接管句柄的参数求值只做 noexcept move。
    auto tAdoptedConfig = tConfig;
    // DNS 与所有 TCP 候选共用截止时间；解析使用 Win32 异步取消，不遗留自建解析线程。
    const auto tDeadline = Clock::now() + tConfig.connect_timeout;
    auto tAddresses = ssh::ResolveSocketAddresses(tConfig.host, tConfig.port, tDeadline, tStopped);
    if (!tAddresses)
    {
        return tAddresses.status();
    }
    for (const auto &tAddress : tAddresses.value())
    {
        if (tStopped() || Clock::now() >= tDeadline)
        {
            break;
        }
        struct TSocketGuard
        {
            SOCKET m_hSocket{INVALID_SOCKET};
            ~TSocketGuard()
            {
                if (m_hSocket != INVALID_SOCKET)
                {
                    closesocket(m_hSocket);
                }
            }
        } tCandidate{socket(tAddress.family, tAddress.socket_type, tAddress.protocol)};
        if (tCandidate.m_hSocket == INVALID_SOCKET)
        {
            continue;
        }
        u_long tNonblocking = 1;
        if (ioctlsocket(tCandidate.m_hSocket, FIONBIO, &tNonblocking) != 0)
        {
            continue;
        }
        const auto tConnected = ::connect(tCandidate.m_hSocket, tAddress.native_address(), tAddress.address_length);
        bool bReady = tConnected == 0;
        const auto tError = bReady ? 0 : WSAGetLastError();
        if (!bReady && tError != WSAEWOULDBLOCK && tError != WSAEINPROGRESS && tError != WSAEALREADY)
        {
            continue;
        }
        while (!bReady && !tStopped() && Clock::now() < tDeadline)
        {
            const auto tRemaining = std::chrono::ceil<std::chrono::milliseconds>(tDeadline - Clock::now());
            if (tRemaining <= 0ms)
            {
                break;
            }
            bReady = tReactor.wait_socket(static_cast<std::uintptr_t>(tCandidate.m_hSocket),
                                          ssh::WaitDirection::write,
                                          (std::min)(tRemaining, 50ms),
                                          tToken);
        }
        if (tStopped())
        {
            return Cancelled();
        }
        if (!bReady)
        {
            continue;
        }
        int nSocketError{};
        int length = sizeof(nSocketError);
        if (getsockopt(tCandidate.m_hSocket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&nSocketError), &length) !=
                0 ||
            nSocketError != 0)
        {
            continue;
        }
        // adopt_connected_socket 接管成功/失败均负责句柄；本地 guard 不得重复关闭。
        const auto tNativeSocket = std::exchange(tCandidate.m_hSocket, INVALID_SOCKET);
        return ssh::SshSession::adopt_connected_socket(
            static_cast<std::uintptr_t>(tNativeSocket), true, std::move(tAdoptedConfig));
    }
    return tStopped() ? Cancelled() : Status{ErrorCode::network_error, L"补全连接 TCP 建连已超时或失败。"};
}

// 同步门面只供服务后台线程调用；实际 Session、Adapter 始终属于独立 Reactor。
class NativeMetadataConnection final : public ICompletionMetadataConnection
{
public:
    struct TState
    {
        std::mutex mutex;
        std::condition_variable m_tAvailable;
        std::deque<std::function<void(const ssh::CancellationToken &)>> m_arCommands;
        bool m_bStopping{};
        std::shared_ptr<ssh::SshSession> session;
        std::shared_ptr<transfer::ISftpAdapter> m_pAdapter;
        std::string m_sHome;
    };

    NativeMetadataConnection()
        : m_pReactor(std::make_shared<ssh::NetworkReactor>(std::make_shared<ssh::FunctionUiDispatcher>(
              [](std::function<void()>)
              {
              }))),
          state_(std::make_shared<TState>())
    {
    }

    ~NativeMetadataConnection() override
    {
        // 关闭不再临时分配 packaged_task 或向 Reactor 投递；内存紧张时也由原 owner 收尾。
        {
            std::scoped_lock tLock(state_->mutex);
            state_->m_bStopping = true;
        }
        m_tOwnerTask.cancel();
        state_->m_tAvailable.notify_all();
        m_pReactor->shutdown();
    }

    template <typename Function>
    auto Invoke(Function tFunction) -> std::invoke_result_t<Function, const ssh::CancellationToken &>
    {
        using Value = std::invoke_result_t<Function, const ssh::CancellationToken &>;
        auto tWork = std::make_shared<std::packaged_task<Value(const ssh::CancellationToken &)>>(std::move(tFunction));
        auto tResult = tWork->get_future();
        EnsureOwnerTask();
        {
            std::scoped_lock tLock(state_->mutex);
            if (state_->m_bStopping)
            {
                throw std::runtime_error("Completion metadata connection is closed");
            }
            state_->m_arCommands.emplace_back(
                [tWork](const ssh::CancellationToken &tCancellation)
                {
                    (*tWork)(tCancellation);
                });
        }
        state_->m_tAvailable.notify_one();
        // 队列关闭会在 owner 线程销毁未执行任务，future 得到 broken_promise 而不会挂住。
        tWork.reset();
        return tResult.get();
    }

    const std::string &verified_home() const noexcept override
    {
        return state_->m_sHome;
    }

    Status Open(const CompletionValidationIdentity &tIdentity,
                FileSessionAuthentication tAuthentication,
                const std::filesystem::path &sKnownHosts,
                const CompletionValidationCancellation &tCancellation)
    {
        auto tMaterial = std::make_shared<FileSessionAuthentication>(std::move(tAuthentication));
        return Invoke(
            [tState = state_, tReactor = m_pReactor, tIdentity, tMaterial, sKnownHosts, tCancellation](
                const ssh::CancellationToken &tToken) -> Status
            {
                TAuthenticationCleanup tClear{*tMaterial};
                if (tToken.is_cancelled() || IsCancelled(tCancellation))
                {
                    return Cancelled();
                }
                ssh::SessionConfig tConfig;
                tConfig.host = tIdentity.profile.host;
                tConfig.port = tIdentity.profile.port;
                auto tConnected = ConnectMetadataSession(tConfig, *tReactor, tToken, tCancellation);
                if (!tConnected)
                {
                    return tConnected.status();
                }
                tState->session = std::move(tConnected).value();
                const auto tSession = tState->session;
                const auto tDeadline = Clock::now() + tConfig.io_timeout;
                if (auto tBound = InstallWaiter(tSession, tReactor, tToken, tCancellation, tDeadline); !tBound)
                {
                    return tBound;
                }
                while (!tSession->handshake_complete())
                {
                    if (tToken.is_cancelled() || IsCancelled(tCancellation))
                    {
                        return Cancelled();
                    }
                    if (Clock::now() >= tDeadline)
                    {
                        return Status{ErrorCode::network_error, L"补全连接握手超时。"};
                    }
                    auto tProgress = tSession->advance_handshake();
                    if (!tProgress)
                    {
                        return tProgress.status();
                    }
                    if (tProgress.value().state == ssh::AsyncState::would_block)
                    {
                        (void)tReactor->wait_socket(
                            tSession->native_socket(), tProgress.value().wait_for, 50ms, tToken);
                    }
                }
                auto tInspected = tSession->inspect_known_host(sKnownHosts);
                if (!tInspected)
                {
                    return tInspected.status();
                }
                const auto tExpected = tIdentity.profile.host + ':' + std::to_string(tIdentity.profile.port) + '/' +
                                       tInspected.value().algorithm + '/' + tInspected.value().sha256_fingerprint;
                if (tInspected.value().state != ssh::HostKeyState::matched ||
                    tExpected != tIdentity.context.target_identity)
                {
                    return {ErrorCode::host_key_rejected, L"补全连接身份与终端不一致。"};
                }
                if (auto tBound =
                        InstallWaiter(tSession, tReactor, tToken, tCancellation, Clock::now() + tConfig.io_timeout);
                    !tBound)
                {
                    return tBound;
                }
                if (auto tStatus = AuthenticateMetadata(*tSession,
                                                        tIdentity.profile,
                                                        *tMaterial,
                                                        tConfig.io_timeout,
                                                        [tToken, tCancellation]
                                                        {
                                                            return tToken.is_cancelled() || IsCancelled(tCancellation);
                                                        });
                    !tStatus)
                {
                    return tStatus;
                }
                ClearAuthentication(*tMaterial);
                if (tToken.is_cancelled() || IsCancelled(tCancellation))
                {
                    return Cancelled();
                }
                auto tAdapter = tSession->create_sftp_adapter(tIdentity.profile.id);
                if (!tAdapter)
                {
                    return tAdapter.status();
                }
                tState->m_pAdapter = std::move(tAdapter).value();
                try
                {
                    tState->m_sHome = tState->m_pAdapter->realpath(".");
                    if (!ValidPath(tState->m_sHome) ||
                        tState->m_pAdapter->stat(tState->m_sHome).kind != transfer::FileKind::Directory)
                    {
                        return Unavailable();
                    }
                }
                catch (...)
                {
                    return Unavailable();
                }
                return Status::ok();
            });
    }

    Result<std::vector<bool>> Validate(std::span<const CompletionValidationTarget> arTargets,
                                       const Clock::time_point tDeadline,
                                       const CompletionValidationCancellation &tCancellation) override
    {
        // 本门面也可被直接调用；非法目标必须在排队/网络调用之前拒绝，不污染健康连接。
        if (std::ranges::any_of(arTargets,
                                [](const auto &tTarget)
                                {
                                    return !tTarget.valid();
                                }))
        {
            return Status{ErrorCode::invalid_argument, L"补全校验目标无效。"};
        }
        std::vector<CompletionValidationTarget> arCopy(arTargets.begin(), arTargets.end());
        return Invoke(
            [tState = state_, tReactor = m_pReactor, tTargets = std::move(arCopy), tDeadline, tCancellation](
                const ssh::CancellationToken &tToken) -> Result<std::vector<bool>>
            {
                if (!tState->session || !tState->m_pAdapter)
                {
                    return Unavailable();
                }
                const auto tSession = tState->session;
                const auto tInterrupted = [&]
                {
                    return tToken.is_cancelled() || IsCancelled(tCancellation) || Clock::now() >= tDeadline;
                };
                if (auto tBound = InstallWaiter(tSession, tReactor, tToken, tCancellation, tDeadline); !tBound)
                {
                    return tBound;
                }
                std::vector<bool> arValid(tTargets.size(), false);
                for (std::size_t nIndex = 0; nIndex < tTargets.size(); ++nIndex)
                {
                    if (tInterrupted())
                    {
                        (void)tSession->abandon();
                        return IsCancelled(tCancellation) ? Cancelled() : Unavailable();
                    }
                    try
                    {
                        const auto &tTarget = tTargets[nIndex];
                        using Requirement = terminal::CompletionPathRequirement;
                        if (tTarget.requirement != Requirement::Existing)
                        {
                            // 创建目标只读取元数据。先 lstat 区分“确实缺失”与悬空链接，
                            // 不能因为 realpath 的失败便把已有坏链接误判为可创建目录。
                            std::string sCandidate = tTarget.path;
                            while (sCandidate.size() > 1 && sCandidate.back() == '/')
                            {
                                sCandidate.pop_back();
                            }
                            bool bCheckingTarget = true;
                            for (unsigned nDepth = 0; nDepth < 64; ++nDepth)
                            {
                                if (tInterrupted())
                                {
                                    (void)tSession->abandon();
                                    return IsCancelled(tCancellation) ? Cancelled() : Unavailable();
                                }
                                bool bMissing = false;
                                try
                                {
                                    (void)tState->m_pAdapter->stat(sCandidate);
                                }
                                catch (const transfer::SftpOperationError &tError)
                                {
                                    bMissing = tError.native_code() == LIBSSH2_ERROR_SFTP_PROTOCOL &&
                                               (tError.protocol_code() == LIBSSH2_FX_NO_SUCH_FILE ||
                                                tError.protocol_code() == LIBSSH2_FX_NO_SUCH_PATH);
                                    if (!bMissing)
                                    {
                                        throw;
                                    }
                                }
                                if (!bMissing)
                                {
                                    const auto tResolved = tState->m_pAdapter->realpath(sCandidate);
                                    if (!ValidPath(tResolved))
                                    {
                                        break;
                                    }
                                    const auto tKind = tState->m_pAdapter->stat(tResolved).kind;
                                    arValid[nIndex] = bCheckingTarget ? tKind == tTarget.expected_kind ||
                                                                            (tTarget.allow_directory &&
                                                                             tKind == transfer::FileKind::Directory)
                                                                      : tKind == transfer::FileKind::Directory;
                                    break;
                                }
                                if ((!bCheckingTarget && tTarget.requirement == Requirement::ParentDirectory) ||
                                    sCandidate == "/")
                                {
                                    break;
                                }
                                const auto tSlash = sCandidate.rfind('/');
                                if (tSlash == std::string::npos)
                                {
                                    break;
                                }
                                sCandidate.resize(tSlash == 0 ? 1 : tSlash);
                                while (sCandidate.size() > 1 && sCandidate.back() == '/')
                                {
                                    sCandidate.pop_back();
                                }
                                bCheckingTarget = false;
                            }
                            continue;
                        }
                        // realpath 跟随符号链接，避免把链接自身或 /proc 目录误当成可执行文件。
                        const auto tResolved = tState->m_pAdapter->realpath(tTarget.path);
                        if (!ValidPath(tResolved))
                        {
                            continue;
                        }
                        if (tInterrupted())
                        {
                            (void)tSession->abandon();
                            return IsCancelled(tCancellation) ? Cancelled() : Unavailable();
                        }
                        const auto tKind = tState->m_pAdapter->stat(tResolved).kind;
                        arValid[nIndex] = tKind == tTarget.expected_kind ||
                                          (tTarget.expected_kind == transfer::FileKind::Regular &&
                                           tTarget.allow_directory && tKind == transfer::FileKind::Directory);
                    }
                    catch (const transfer::SftpOperationError &tError)
                    {
                        if (!tInterrupted() &&
                            IsExpectedMetadataRejection(tError.native_code(), tError.protocol_code()))
                        {
                            arValid[nIndex] = false;
                            continue;
                        }
                        // 网络/协议损坏及取消绝不能伪装成“文件不存在”，否则坏连接会被池复用。
                        (void)tSession->abandon();
                        return tToken.is_cancelled() || IsCancelled(tCancellation) ? Cancelled() : Unavailable();
                    }
                    catch (...)
                    {
                        (void)tSession->abandon();
                        return tToken.is_cancelled() || IsCancelled(tCancellation) ? Cancelled() : Unavailable();
                    }
                }
                if (tInterrupted())
                {
                    (void)tSession->abandon();
                    return IsCancelled(tCancellation) ? Cancelled() : Unavailable();
                }
                return arValid;
            });
    }

private:
    friend struct TNativeMetadataConnectionTestAccess;

    void EnsureOwnerTask()
    {
        if (m_tOwnerTask.valid())
        {
            return;
        }
        m_tOwnerTask = m_pReactor->submit(
            [tState = state_](const ssh::CancellationToken &tToken)
            {
                struct TOwnerCleanup
                {
                    TState &m_tState;
                    ~TOwnerCleanup()
                    {
                        // 父会话先物理销毁，SFTP wrapper 析构就不会重入半途协议状态。
                        if (m_tState.session)
                        {
                            try
                            {
                                (void)m_tState.session->abandon();
                            }
                            catch (...)
                            {
                                core::LogWarn(L"SLink: completion native finalization failed.\n");
                            }
                        }
                        m_tState.m_pAdapter.reset();
                        m_tState.session.reset();
                        Wipe(m_tState.m_sHome);
                    }
                } tCleanup{*tState};
                for (;;)
                {
                    std::function<void(const ssh::CancellationToken &)> tCommand;
                    {
                        std::unique_lock tLock(tState->mutex);
                        tState->m_tAvailable.wait(tLock,
                                                  [&]
                                                  {
                                                      return tState->m_bStopping || tToken.is_cancelled() ||
                                                             !tState->m_arCommands.empty();
                                                  });
                        if (tState->m_bStopping || tToken.is_cancelled())
                        {
                            tState->m_arCommands.clear();
                            break;
                        }
                        tCommand = std::move(tState->m_arCommands.front());
                        tState->m_arCommands.pop_front();
                    }
                    tCommand(tToken); // packaged_task 自行保存异常，不跨 owner 生命周期任务传播。
                }
                return Status::ok();
            });
    }

    static Status InstallWaiter(const std::shared_ptr<ssh::SshSession> &pSession,
                                const std::shared_ptr<ssh::NetworkReactor> &pReactor,
                                const ssh::CancellationToken &tToken,
                                CompletionValidationCancellation tCancellation,
                                const Clock::time_point tDeadline)
    {
        const std::weak_ptr tWeakSession = pSession;
        const std::weak_ptr tWeakReactor = pReactor;
        return pSession->set_socket_waiter(
            [tWeakSession, tWeakReactor, tToken, tCancellation = std::move(tCancellation), tDeadline](
                ssh::WaitDirection tDirection, std::chrono::milliseconds tTimeout)
            {
                const auto tActiveSession = tWeakSession.lock();
                const auto tActiveReactor = tWeakReactor.lock();
                if (!tActiveSession || !tActiveReactor)
                {
                    return false;
                }
                const auto tWaitEnd = (std::min)(tDeadline, Clock::now() + tTimeout);
                while (!tToken.is_cancelled() && !IsCancelled(tCancellation))
                {
                    const auto tNow = Clock::now();
                    if (tNow >= tWaitEnd)
                    {
                        return false;
                    }
                    const auto tRemaining = std::chrono::ceil<std::chrono::milliseconds>(tWaitEnd - tNow);
                    if (tActiveReactor->wait_socket(
                            tActiveSession->native_socket(), tDirection, (std::min)(tRemaining, 50ms), tToken))
                    {
                        return true;
                    }
                }
                return false;
            });
    }

    std::shared_ptr<ssh::NetworkReactor> m_pReactor;
    std::shared_ptr<TState> state_;
    ssh::ReactorTaskHandle m_tOwnerTask;
};

} // namespace

bool CompletionValidationIdentity::valid() const noexcept
{
    return !profile.id.empty() && !profile.host.empty() && profile.port != 0 && !profile.username.empty() &&
           context.server_id == profile.id && context.username == profile.username &&
           !context.target_identity.empty() && context.target_identity.size() <= 4096;
}

bool CompletionValidationTarget::valid() const noexcept
{
    using Requirement = terminal::CompletionPathRequirement;
    return ValidPath(path) &&
           (expected_kind == transfer::FileKind::Regular || expected_kind == transfer::FileKind::Directory) &&
           (requirement == Requirement::Existing || requirement == Requirement::ParentDirectory ||
            requirement == Requirement::ExistingAncestor);
}

Result<std::unique_ptr<ICompletionMetadataConnection>>
OpenCompletionMetadataConnection(CompletionValidationIdentity tIdentity,
                                 FileSessionAuthentication tAuthentication,
                                 std::filesystem::path sKnownHosts,
                                 const CompletionValidationCancellation &tCancellation)
{
    TAuthenticationCleanup tCleanup{tAuthentication};
    if (!tIdentity.valid() || sKnownHosts.empty() || !sKnownHosts.is_absolute())
    {
        return Status{ErrorCode::invalid_argument, L"补全连接缺少可信身份。"};
    }
    if (IsCancelled(tCancellation))
    {
        return Cancelled();
    }
    try
    {
        auto tConnection = std::make_unique<NativeMetadataConnection>();
        auto tStatus = tConnection->Open(tIdentity, std::move(tAuthentication), sKnownHosts, tCancellation);
        if (!tStatus)
        {
            return tStatus;
        }
        return std::unique_ptr<ICompletionMetadataConnection>(std::move(tConnection));
    }
    catch (...)
    {
        return Unavailable();
    }
}

} // namespace SLink::app
