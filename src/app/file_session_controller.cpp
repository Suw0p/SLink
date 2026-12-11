#include "core/logging.hpp"
// 文件浏览/编辑 SFTP 会话实现：按服务器合并连接请求、维护消费者计数，并保证所有
// libssh2 对象始终在所属 NetworkReactor 上创建、调用和销毁。
#include "app/file_session_controller.hpp"

#include "app/remote_initial_directory.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "ssh/async_dns.hpp"
#include "ssh/session.hpp"
#include "transfer/sftp_endpoint.hpp"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace SLink::app
{
namespace
{

using namespace std::chrono_literals;
constexpr auto tKKeepaliveInterval = 60s;
constexpr auto tKMaintenanceIdleGrace = 3s;

Status CancelledStatus()
{
    return {ErrorCode::cancelled, L"SFTP file session was cancelled."};
}

std::wstring WidenError(std::string_view sText)
{
    if (sText.empty())
    {
        return L"Unknown file-session error.";
    }
    if (sText.size() <= static_cast<std::size_t>((std::numeric_limits<int>::max)()))
    {
        const auto tSize = static_cast<int>(sText.size());
        const int nRequired = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), tSize, nullptr, 0);
        if (nRequired > 0)
        {
            std::wstring sResult(static_cast<std::size_t>(nRequired), L'\0');
            if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), tSize, sResult.data(), nRequired) > 0)
            {
                return sResult;
            }
        }
    }
    return L"File-session operation failed.";
}

class CSensitiveString final
{
public:
    explicit CSensitiveString(const storage::SecureBuffer &tBytes)
    {
        if (!tBytes.empty())
        {
            m_sValue.assign(reinterpret_cast<const char *>(tBytes.bytes().data()), tBytes.bytes().size());
        }
    }

    ~CSensitiveString()
    {
        if (!m_sValue.empty())
        {
            SecureZeroMemory(m_sValue.data(), m_sValue.size());
        }
    }

    CSensitiveString(const CSensitiveString &) = delete;
    CSensitiveString &operator=(const CSensitiveString &) = delete;

    [[nodiscard]] const std::string &Value() const noexcept
    {
        return m_sValue;
    }

private:
    std::string m_sValue;
};

void SecureWipeString(std::string &sValue) noexcept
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
            using Authentication = std::decay_t<decltype(tValue)>;
            if constexpr (std::is_same_v<Authentication, FilePasswordAuthentication>)
            {
                tValue.password.clear();
            }
            else if constexpr (std::is_same_v<Authentication, FilePrivateKeyAuthentication>)
            {
                tValue.public_key.clear();
                tValue.private_key.clear();
                tValue.passphrase.clear();
            }
            else if constexpr (std::is_same_v<Authentication, FileKeyboardInteractiveAuthentication>)
            {
                tValue.respond = {};
            }
        },
        tAuthentication);
}

class CAuthenticationGuard final
{
public:
    explicit CAuthenticationGuard(std::shared_ptr<FileSessionAuthentication> pAuthentication)
        : m_pAuthentication(std::move(pAuthentication))
    {
    }

    ~CAuthenticationGuard()
    {
        if (m_pAuthentication)
        {
            ClearAuthentication(*m_pAuthentication);
        }
    }

private:
    std::shared_ptr<FileSessionAuthentication> m_pAuthentication;
};

bool AuthenticationMatches(storage::AuthenticationKind tKind, const FileSessionAuthentication &tAuthentication) noexcept
{
    switch (tKind)
    {
    case storage::AuthenticationKind::Password:
        return std::holds_alternative<FilePasswordAuthentication>(tAuthentication);
    case storage::AuthenticationKind::PrivateKey:
        return std::holds_alternative<FilePrivateKeyAuthentication>(tAuthentication);
    case storage::AuthenticationKind::OpenSshAgent:
        return std::holds_alternative<FileAgentAuthentication>(tAuthentication);
    case storage::AuthenticationKind::KeyboardInteractive:
        return std::holds_alternative<FileKeyboardInteractiveAuthentication>(tAuthentication);
    }
    return false;
}

Status Authenticate(ssh::SshSession &tSession,
                    const storage::ServerProfile &tProfile,
                    FileSessionAuthentication &tAuthentication,
                    const ssh::CancellationToken &tCancellation)
{
    return std::visit(
        [&tSession, &tProfile, &tCancellation](auto &tValue) -> Status
        {
            using Authentication = std::decay_t<decltype(tValue)>;
            if constexpr (std::is_same_v<Authentication, FilePasswordAuthentication>)
            {
                CSensitiveString tPassword(tValue.password);
                ssh::PasswordAuth tRequest{tProfile.username, tPassword.Value()};
                const auto tStatus = tSession.authenticate(tRequest);
                SecureWipeString(tRequest.password);
                return tStatus;
            }
            else if constexpr (std::is_same_v<Authentication, FilePrivateKeyAuthentication>)
            {
                CSensitiveString tPublicKey(tValue.public_key);
                CSensitiveString tPrivateKey(tValue.private_key);
                CSensitiveString tPassphrase(tValue.passphrase);
                ssh::PrivateKeyAuth tRequest{
                    tProfile.username, tPublicKey.Value(), tPrivateKey.Value(), tPassphrase.Value()};
                const auto tStatus = tSession.authenticate(tRequest);
                SecureWipeString(tRequest.public_key);
                SecureWipeString(tRequest.private_key);
                SecureWipeString(tRequest.passphrase);
                return tStatus;
            }
            else if constexpr (std::is_same_v<Authentication, FileAgentAuthentication>)
            {
                // Agent 的本地命名管道不经过 socket waiter，必须显式传递同一取消标记。
                return tSession.authenticate(ssh::AgentAuth{tProfile.username},
                                             15s,
                                             [tCancellation]
                                             {
                                                 return tCancellation.is_cancelled();
                                             });
            }
            else
            {
                if (!tValue.respond)
                {
                    return {ErrorCode::invalid_argument,
                            L"Keyboard-interactive authentication requires "
                            L"pre-collected responses."};
                }
                return tSession.authenticate(ssh::KeyboardInteractiveAuth{tProfile.username,
                                                                          tValue.respond,
                                                                          [tCancellation]
                                                                          {
                                                                              return tCancellation.is_cancelled();
                                                                          }});
            }
        },
        tAuthentication);
}

Result<std::shared_ptr<ssh::SshSession>> ConnectSession(const ssh::SessionConfig &tConfig,
                                                        ssh::NetworkReactor &tReactor,
                                                        const ssh::CancellationToken &tCancellation)
{
    auto tAdoptedConfig = tConfig;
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
            if (tRemaining > 0ms)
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

    if (tCancellation.is_cancelled())
    {
        return CancelledStatus();
    }
    return Status{ErrorCode::network_error, L"Cannot connect to the SSH server before timeout."};
}

class CSessionGuard final
{
public:
    explicit CSessionGuard(std::shared_ptr<ssh::SshSession> pSession) : session_(std::move(pSession))
    {
    }

    ~CSessionGuard()
    {
        if (session_)
        {
            (void)session_->disconnect();
        }
    }

    void release() noexcept
    {
        session_.reset();
    }

private:
    std::shared_ptr<ssh::SshSession> session_;
};

Status ExceptionStatus() noexcept
{
    try
    {
        throw;
    }
    catch (const ssh::ReactorEndpointError &tError)
    {
        return tError.status();
    }
    catch (const std::exception &tError)
    {
        return {ErrorCode::io_error, WidenError(tError.what() != nullptr ? tError.what() : "")};
    }
    catch (...)
    {
        return {ErrorCode::io_error, L"Unhandled file-session operation error."};
    }
}

// 建连等待不依赖UI完成回调。异常保留预先准备的失败Status，不在清理路径分配正文。
bool DedicatedCancellationRequested(const ssh::OperationCancelled &tCancelled) noexcept
{
    try
    {
        return tCancelled && tCancelled();
    }
    catch (...)
    {
        return true;
    }
}

struct TDedicatedOpenState
{
    std::mutex mutex;
    std::condition_variable changed;
    bool m_bComplete{};
    ssh::ReactorTaskHandle m_tTask;
    Status m_tStatus{ErrorCode::io_error, L"独立 SFTP 连接未完成。"};
    Status Wait(const ssh::OperationCancelled &tCancelled = {})
    {
        std::unique_lock tLock(mutex);
        bool bCancellationRequested{};
        while (!m_bComplete)
        {
            if (!tCancelled)
            {
                changed.wait(tLock,
                             [this]
                             {
                                 return m_bComplete;
                             });
                break;
            }
            tLock.unlock();
            const bool bRequested = DedicatedCancellationRequested(tCancelled);
            if (bRequested && !bCancellationRequested)
            {
                bCancellationRequested = true;
                m_tTask.cancel(); // 同时唤醒 Reactor 的 DNS/socket/认证等待。
            }
            tLock.lock();
            // 只在有专用连接等待者时轮询；取消后仍等任务清理完成再释放认证材料。
            changed.wait_for(tLock,
                             20ms,
                             [this]
                             {
                                 return m_bComplete;
                             });
        }
        if (bCancellationRequested)
        {
            return CancelledStatus();
        }
        return std::move(m_tStatus);
    }
};

struct TDedicatedOpenSignal
{
    std::shared_ptr<TDedicatedOpenState> state;
    explicit TDedicatedOpenSignal(std::shared_ptr<TDedicatedOpenState> pValue) : state(std::move(pValue))
    {
    }
    ~TDedicatedOpenSignal()
    {
        {
            std::scoped_lock tLock(state->mutex);
            state->m_bComplete = true;
        }
        state->changed.notify_all();
    }
};

std::shared_ptr<TDedicatedOpenState> StartDedicatedOpen(ssh::NetworkReactor &tReactor, ssh::ReactorTask tOperation)
{
    auto tOpened = std::make_shared<TDedicatedOpenState>();
    auto tSignal = std::make_shared<TDedicatedOpenSignal>(tOpened);
    tOpened->m_tTask = tReactor.submit(
        [tOpened, tSignal = std::move(tSignal), tOperation = std::move(tOperation)](
            const ssh::CancellationToken &tCancellation)
        {
            // 屏障归任务闭包所有：正常、异常及排队后取消未执行，均能释放等待者。
            (void)tSignal;
            try
            {
                auto tStatus = tOperation(tCancellation);
                std::scoped_lock tLock(tOpened->mutex);
                tOpened->m_tStatus = std::move(tStatus);
            }
            catch (...)
            {
                core::LogWarn(L"SLink: dedicated SFTP open failed unexpectedly.\n");
            }
            return Status::ok();
        });
    return tOpened;
}

// 保活只提交到已有连接的Reactor；任务闭包承担取消/异常时的回执，不占维护线程等待。
Result<ssh::ReactorTaskHandle> StartDedicatedKeepalive(ssh::NetworkReactor &tReactor,
                                                       ssh::ReactorTask tOperation,
                                                       IDedicatedFileEndpoint::KeepaliveCompletion tCompletion)
{
    if (!tOperation || !tCompletion)
    {
        return Status{ErrorCode::invalid_argument, L"SFTP keepalive 缺少操作或完成回执。"};
    }
    struct TCompletionState final
    {
        IDedicatedFileEndpoint::KeepaliveCompletion m_tCompletion;
        Status m_tCancelled{ErrorCode::cancelled, L"SFTP keepalive 已取消。"};
        Status m_tFailure{ErrorCode::io_error, L"SFTP keepalive 执行失败。"};
        std::atomic_bool m_bArmed{true};
        std::atomic_bool m_tDelivered{};
        void Finish(Status tStatus) noexcept
        {
            if (!m_bArmed.load(std::memory_order_acquire) || m_tDelivered.exchange(true, std::memory_order_acq_rel))
            {
                return;
            }
            try
            {
                m_tCompletion(std::move(tStatus));
            }
            catch (...)
            {
            }
        }
        ~TCompletionState()
        {
            Finish(std::move(m_tCancelled));
        }
    };
    auto tState = std::make_shared<TCompletionState>();
    tState->m_tCompletion = std::move(tCompletion);
    try
    {
        auto tTask = tReactor.submit(
            [tState, tOperation = std::move(tOperation)](const ssh::CancellationToken &tCancellation)
            {
                try
                {
                    tState->Finish(tOperation(tCancellation));
                }
                catch (...)
                {
                    tState->Finish(std::move(tState->m_tFailure));
                }
                return Status::ok();
            });
        return std::move(tTask);
    }
    catch (...)
    {
        tState->m_bArmed.store(false, std::memory_order_release);
        return Status{ErrorCode::io_error, L"无法调度 SFTP keepalive。"};
    }
}

} // namespace

// 每台服务器独占 Reactor，同服务器的浏览/编辑串行，不同服务器不会相互阻塞。mutex 只保护跨线程
// 快照和生命周期标记，真正的 session/endpoint 调用仍只能发生在 Reactor 线程。
struct FileSessionController::Impl
{
    enum class Phase
    {
        connecting,
        ready,
        closing,
    };

    struct TSessionRecord final
    {
        explicit TSessionRecord(storage::ServerProfile tValue,
                                std::shared_ptr<terminal::CachedPathCompletion> pCache = {})
            : m_tProfile(std::move(tValue)), m_pPathCache(std::move(pCache))
        {
        }

        mutable std::mutex mutex;
        storage::ServerProfile m_tProfile;
        Phase m_tPhase{Phase::connecting};
        std::size_t m_nConsumers{1};
        bool m_bCloseRequested{};
        bool m_bKeepalivePending{};
        std::vector<OpenCompletion> m_arCompletions;
        ssh::ReactorTaskHandle m_tConnectTask;
        std::shared_ptr<ssh::NetworkReactor> m_pReactor;

        // session 只能由 NetworkReactor 解引用；赋值和 shared_ptr 快照受 mutex 保护，
        // EndpointFor 与关闭流程因此可以安全延长对象寿命，但不能直接调用 session。
        std::shared_ptr<ssh::SshSession> session;
        std::shared_ptr<ssh::ReactorEndpoint> m_pEndpoint;
        std::optional<ssh::HostKeyInfo> m_tHostKey;
        std::string m_sInitialDirectory;
        std::shared_ptr<terminal::CachedPathCompletion> m_pPathCache;
        terminal::HistoryContext m_tPathIdentity;
        std::uint64_t m_nPathGeneration{};
        bool m_bPathCacheRevoked{};
    };

    struct TControlState final
    {
        mutable std::mutex mutex;
        bool m_bShuttingDown{};
        // 外部所有者保证 Reactor 不会在自身任务释放最后引用时析构；维护线程回收闲置项。
        std::vector<std::shared_ptr<ssh::NetworkReactor>> m_arReactors;
        std::shared_ptr<ssh::IUiDispatcher> m_pDispatcher;
        std::unordered_map<std::string, std::shared_ptr<TSessionRecord>> m_arSessions;
        std::shared_ptr<terminal::CachedPathCompletion> m_pPathCache;
    };

    struct TPreparedPathCache
    {
        std::shared_ptr<terminal::CachedPathCompletion> m_pCache;
        terminal::CachedPathCompletion::PreparedDirectoryPtr m_tSnapshot;
        std::optional<ssh::CancellationToken> m_tCancellation;
    };

    struct TListPayload final
    {
        std::mutex mutex;
        std::vector<transfer::DirectoryEntry> m_arEntries;
        TPreparedPathCache m_tPathCache;
    };

    struct TBarrier final
    {
        std::mutex mutex;
        std::condition_variable changed;
        bool m_bReached{};

        void Signal() noexcept
        {
            try
            {
                {
                    std::scoped_lock tLock(mutex);
                    m_bReached = true;
                }
                changed.notify_all();
            }
            catch (...)
            {
            }
        }

        void wait()
        {
            std::unique_lock tLock(mutex);
            changed.wait(tLock,
                         [this]
                         {
                             return m_bReached;
                         });
        }
    };

    std::shared_ptr<TControlState> state;
    std::filesystem::path m_sKnownHosts;
    std::mutex m_tKeepaliveMutex;
    std::condition_variable m_tKeepaliveChanged;
    bool m_bKeepaliveStopping{};
    bool m_bKeepaliveRunning{};
    std::size_t m_nKeepaliveAdmissions{};
    // 一个执行中的维护者加一个尚在原生TLS收尾的登记，禁止在UI上等待慢线程退出。
    std::array<std::thread, 2> m_arKeepaliveWorkers;

    Impl(std::shared_ptr<ssh::IUiDispatcher> pDispatcher,
         std::filesystem::path sKnownHostsPath,
         std::shared_ptr<terminal::CachedPathCompletion> pPathCache)
        : m_sKnownHosts(std::move(sKnownHostsPath))
    {
        if (!pDispatcher)
        {
            throw std::invalid_argument("FileSessionController requires a UI dispatcher");
        }
        if (m_sKnownHosts.empty() || !m_sKnownHosts.is_absolute())
        {
            throw std::invalid_argument("known_hosts must be an absolute application-data path");
        }
        state = std::make_shared<TControlState>();
        state->m_pDispatcher = std::move(pDispatcher);
        state->m_pPathCache = std::move(pPathCache);
    }

    ~Impl()
    {
        Shutdown();
    }

    bool BeginMaintenanceAdmission()
    {
        std::scoped_lock tLock(m_tKeepaliveMutex);
        if (m_bKeepaliveStopping)
        {
            return false;
        }
        for (auto &tWorker : m_arKeepaliveWorkers)
        {
            if (tWorker.joinable() && tWorker.get_id() != std::this_thread::get_id() &&
                WaitForSingleObject(tWorker.native_handle(), 0) == WAIT_OBJECT_0)
            {
                tWorker.join();
            }
        }
        if (!m_bKeepaliveRunning)
        {
            const auto tSlot = std::ranges::find_if(m_arKeepaliveWorkers,
                                                    [](const auto &tWorker)
                                                    {
                                                        return !tWorker.joinable();
                                                    });
            if (tSlot == m_arKeepaliveWorkers.end())
            {
                return false;
            }
            m_bKeepaliveRunning = true;
            try
            {
                *tSlot = std::thread(
                    [this]
                    {
                        KeepaliveLoop();
                    });
            }
            catch (...)
            {
                m_bKeepaliveRunning = false;
                return false;
            }
        }
        ++m_nKeepaliveAdmissions;
        return true;
    }

    void EndMaintenanceAdmission() noexcept
    {
        {
            std::scoped_lock tLock(m_tKeepaliveMutex);
            --m_nKeepaliveAdmissions;
        }
        m_tKeepaliveChanged.notify_all();
    }

    struct TMaintenanceAdmission
    {
        Impl &m_tOwner;
        bool m_bAcquired{};
        explicit TMaintenanceAdmission(Impl &tValue) : m_tOwner(tValue), m_bAcquired(tValue.BeginMaintenanceAdmission())
        {
        }
        ~TMaintenanceAdmission()
        {
            if (m_bAcquired)
            {
                m_tOwner.EndMaintenanceAdmission();
            }
        }
    };

    static void
    PostOpen(const std::shared_ptr<TControlState> &pState, OpenCompletion tCompletion, FileSessionOpenResult tResult)
    {
        if (!tCompletion)
        {
            return;
        }
        const std::weak_ptr<TControlState> pWeak = pState;
        try
        {
            pState->m_pDispatcher->post(
                [pWeak, tCompletion = std::move(tCompletion), tResult = std::move(tResult)]() mutable
                {
                    const auto tLocked = pWeak.lock();
                    if (!tLocked)
                    {
                        return;
                    }
                    {
                        std::scoped_lock tLock(tLocked->mutex);
                        if (tLocked->m_bShuttingDown)
                        {
                            return;
                        }
                    }
                    try
                    {
                        tCompletion(std::move(tResult));
                    }
                    catch (...)
                    {
                    }
                });
        }
        catch (...)
        {
        }
    }

    static void
    PostList(const std::shared_ptr<TControlState> &pState, ListCompletion tCompletion, FileDirectoryListResult tResult)
    {
        if (!tCompletion)
        {
            return;
        }
        const std::weak_ptr<TControlState> pWeak = pState;
        try
        {
            pState->m_pDispatcher->post(
                [pWeak, tCompletion = std::move(tCompletion), tResult = std::move(tResult)]() mutable
                {
                    const auto tLocked = pWeak.lock();
                    if (!tLocked)
                    {
                        return;
                    }
                    {
                        std::scoped_lock tLock(tLocked->mutex);
                        if (tLocked->m_bShuttingDown)
                        {
                            return;
                        }
                    }
                    try
                    {
                        tCompletion(std::move(tResult));
                    }
                    catch (...)
                    {
                    }
                });
        }
        catch (...)
        {
        }
    }

    // 调用方持有 record->mutex；缓存从不反向调用会话，锁序固定为 record -> cache。
    static void EndPathCacheSession(TSessionRecord &tRecord) noexcept
    {
        if (tRecord.m_pPathCache && tRecord.m_nPathGeneration)
        {
            tRecord.m_pPathCache->EndSession(tRecord.m_tPathIdentity, tRecord.m_nPathGeneration);
            tRecord.m_nPathGeneration = 0;
        }
    }

    static TPreparedPathCache PreparePathCache(const std::shared_ptr<TSessionRecord> &pRecord,
                                               const transfer::FileUri &tDirectory,
                                               std::span<const transfer::DirectoryEntry> arEntries,
                                               const ssh::CancellationToken &tCancellation) noexcept
    {
        try
        {
            TPreparedPathCache tResult;
            tResult.m_tCancellation = tCancellation;
            terminal::HistoryContext tIdentity;
            std::uint64_t nGeneration{};
            {
                std::scoped_lock tLock(pRecord->mutex);
                if (pRecord->m_bCloseRequested || pRecord->m_bPathCacheRevoked || pRecord->m_tPhase != Phase::ready ||
                    tCancellation.is_cancelled())
                {
                    return {};
                }
                tIdentity = pRecord->m_tPathIdentity;
                nGeneration = pRecord->m_nPathGeneration;
                tResult.m_pCache = pRecord->m_pPathCache;
            }
            // 与已有 list 处于同一 Reactor 工作任务；只处理元数据，不增加远程请求。
            if (tResult.m_pCache)
            {
                tResult.m_tSnapshot = tResult.m_pCache->PrepareDirectory(tIdentity,
                                                                         nGeneration,
                                                                         tDirectory,
                                                                         arEntries,
                                                                         [&tCancellation]
                                                                         {
                                                                             return tCancellation.is_cancelled();
                                                                         });
            }
            return tResult;
        }
        catch (...)
        {
            return {};
        }
    }

    static void PublishPathCache(const std::shared_ptr<TControlState> &pState,
                                 const std::shared_ptr<TSessionRecord> &pRecord,
                                 TPreparedPathCache tPrepared) noexcept
    {
        if (!tPrepared.m_pCache || !tPrepared.m_tSnapshot ||
            (tPrepared.m_tCancellation && tPrepared.m_tCancellation->is_cancelled()))
        {
            return;
        }
        try
        {
            {
                std::scoped_lock tStateLock(pState->mutex);
                const auto tFound = pState->m_arSessions.find(pRecord->m_tProfile.id);
                if (pState->m_bShuttingDown || tFound == pState->m_arSessions.end() || tFound->second != pRecord)
                {
                    return;
                }
                std::scoped_lock tRecordLock(pRecord->mutex);
                if (pRecord->m_bCloseRequested || pRecord->m_bPathCacheRevoked || pRecord->m_tPhase != Phase::ready ||
                    pRecord->m_pPathCache != tPrepared.m_pCache)
                {
                    return;
                }
            }
            // UI 只检查不可复用的会话代次并短锁提交；排序、筛选和名称复制已在后台完成。
            tPrepared.m_pCache->PublishDirectory(std::move(tPrepared.m_tSnapshot));
        }
        catch (...)
        {
        }
    }

    static void ReleaseRecordOnReactor(const std::shared_ptr<TSessionRecord> &pRecord,
                                       ssh::NetworkReactor &tOwner,
                                       const ssh::CancellationToken &tCancellation) noexcept
    {
        std::shared_ptr<ssh::ReactorEndpoint> pEndpoint;
        std::shared_ptr<ssh::SshSession> pSession;
        {
            std::scoped_lock tLock(pRecord->mutex);
            pRecord->m_tPhase = Phase::closing;
            EndPathCacheSession(*pRecord);
            pEndpoint = std::move(pRecord->m_pEndpoint);
            pSession = std::move(pRecord->session);
            pRecord->m_tHostKey.reset();
        }

        // If this is the last proxy reference, ReactorEndpoint and the wrapped
        // SFTP adapter are destroyed here on their owning thread.
        pEndpoint.reset();
        if (pSession)
        {
            (void)tOwner.bind_session_waiter(pSession, tCancellation);
            (void)pSession->disconnect();
            pSession.reset();
        }
    }

    static void QueueRelease(const std::shared_ptr<ssh::NetworkReactor> &pReactor,
                             const std::shared_ptr<TSessionRecord> &pRecord) noexcept
    {
        if (!pReactor || !pRecord)
        {
            return;
        }
        try
        {
            const auto tIgnored = pReactor->submit(
                [pReactor, pRecord](const ssh::CancellationToken &tCancellation)
                {
                    ReleaseRecordOnReactor(pRecord, *pReactor, tCancellation);
                    return Status::ok();
                });
            (void)tIgnored;
        }
        catch (...)
        {
            // Shutdown owns a final reactor barrier and will retry cleanup for
            // every record still present in its snapshot.
        }
    }

    struct TDedicatedOwner final
    {
        std::shared_ptr<ssh::NetworkReactor> m_pReactor;
        std::shared_ptr<TSessionRecord> m_pRecord;

        ~TDedicatedOwner()
        {
            if (!m_pReactor || !m_pRecord)
            {
                return;
            }
            auto tBarrier = std::make_shared<TBarrier>();
            try
            {
                const auto tTask = m_pReactor->submit(
                    [tLocalReactor = m_pReactor, tLocalRecord = m_pRecord, tBarrier](
                        const ssh::CancellationToken &tCancellation)
                    {
                        ReleaseRecordOnReactor(tLocalRecord, *tLocalReactor, tCancellation);
                        tBarrier->Signal();
                        return Status::ok();
                    });
                (void)tTask;
                tBarrier->wait();
            }
            catch (...)
            {
                // NetworkReactor's shutdown path owns any still-live task
                // objects. No exception may escape a shared_ptr deleter.
            }
            m_pReactor->shutdown();
            m_pRecord.reset();
            m_pReactor.reset();
        }
    };

    struct TDedicatedEndpoint final : transfer::IFileEndpoint, IDedicatedFileEndpoint
    {
        explicit TDedicatedEndpoint(std::shared_ptr<TDedicatedOwner> pValue) : m_pOwner(std::move(pValue))
        {
        }

        std::shared_ptr<ssh::ReactorEndpoint> endpoint() const
        {
            if (!m_pOwner || !m_pOwner->m_pRecord)
            {
                return {};
            }
            std::scoped_lock tLock(m_pOwner->m_pRecord->mutex);
            return m_pOwner->m_pRecord->m_pEndpoint;
        }

        bool accepts(const transfer::FileUri &tUri) const noexcept override
        {
            const auto tValue = endpoint();
            return tValue && tValue->accepts(tUri);
        }
        bool available() const noexcept override
        {
            const auto tValue = endpoint();
            return tValue && tValue->available();
        }
        std::vector<transfer::DirectoryEntry> list(const transfer::FileUri &tUri) override
        {
            return endpoint_or_throw()->list(tUri);
        }
        transfer::FileStat stat(const transfer::FileUri &tUri) override
        {
            return endpoint_or_throw()->stat(tUri);
        }
        bool exists(const transfer::FileUri &tUri) override
        {
            return endpoint_or_throw()->exists(tUri);
        }
        std::unique_ptr<transfer::IReadStream> open_read(const transfer::FileUri &tUri,
                                                         const std::uint64_t nOffset) override
        {
            return endpoint_or_throw()->open_read(tUri, nOffset);
        }
        std::unique_ptr<transfer::IWriteStream>
        open_write(const transfer::FileUri &tUri, const std::uint64_t nOffset, const bool bTruncate) override
        {
            return endpoint_or_throw()->open_write(tUri, nOffset, bTruncate);
        }
        void rename(const transfer::FileUri &tFrom, const transfer::FileUri &tTo, const bool bReplace) override
        {
            endpoint_or_throw()->rename(tFrom, tTo, bReplace);
        }
        void remove(const transfer::FileUri &tUri, const bool bRecursive) override
        {
            endpoint_or_throw()->remove(tUri, bRecursive);
        }
        void mkdir(const transfer::FileUri &tUri, const bool bRecursive) override
        {
            endpoint_or_throw()->mkdir(tUri, bRecursive);
        }
        void set_permissions(const transfer::FileUri &tUri, const std::uint32_t nPermissions) override
        {
            endpoint_or_throw()->set_permissions(tUri, nPermissions);
        }

        Result<ssh::ReactorTaskHandle> BeginKeepalive(KeepaliveCompletion tCompletion) override
        {
            if (!tCompletion)
            {
                return Status{ErrorCode::invalid_argument, L"SFTP keepalive 缺少完成回执。"};
            }
            if (!m_pOwner || !m_pOwner->m_pRecord || !m_pOwner->m_pReactor)
            {
                return Status{ErrorCode::not_found, L"传输连接已经关闭。"};
            }
            std::shared_ptr<ssh::SshSession> pSession;
            {
                std::scoped_lock tLock(m_pOwner->m_pRecord->mutex);
                pSession = m_pOwner->m_pRecord->session;
            }
            if (!pSession)
            {
                return Status{ErrorCode::not_found, L"传输 SSH 会话已经关闭。"};
            }
            return StartDedicatedKeepalive(
                *m_pOwner->m_pReactor,
                [tReactor = m_pOwner->m_pReactor, pSession](const ssh::CancellationToken &tCancellation)
                {
                    Status tStatus = tReactor->bind_session_waiter(pSession, tCancellation);
                    if (tStatus)
                    {
                        tStatus = pSession->send_keepalive();
                    }
                    return tStatus;
                },
                std::move(tCompletion));
        }

        std::shared_ptr<ssh::ReactorEndpoint> endpoint_or_throw() const
        {
            auto tValue = endpoint();
            if (!tValue)
            {
                throw std::runtime_error("Dedicated SFTP endpoint is no longer available");
            }
            return tValue;
        }

        std::shared_ptr<TDedicatedOwner> m_pOwner;
    };

    Result<std::shared_ptr<transfer::IFileEndpoint>> OpenDedicated(storage::ServerProfile tProfile,
                                                                   FileSessionAuthentication tAuthentication,
                                                                   const FileHostKeyPolicy tHostKeyPolicy,
                                                                   ssh::OperationCancelled tCancelled)
    {
        tCancelled = [tControllerState = state, tExternal = std::move(tCancelled)]
        {
            if (DedicatedCancellationRequested(tExternal))
            {
                return true;
            }
            std::scoped_lock tLock(tControllerState->mutex);
            return tControllerState->m_bShuttingDown;
        };
        if (DedicatedCancellationRequested(tCancelled))
        {
            ClearAuthentication(tAuthentication);
            return CancelledStatus();
        }
        std::shared_ptr<ssh::IUiDispatcher> pDispatcher;
        {
            std::scoped_lock tLock(state->mutex);
            if (state->m_bShuttingDown)
            {
                ClearAuthentication(tAuthentication);
                return Status{ErrorCode::cancelled, L"SFTP 文件会话控制器正在关闭。"};
            }
            pDispatcher = state->m_pDispatcher;
        }
        if (tProfile.id.empty() || tProfile.host.empty() || tProfile.username.empty() || tProfile.port == 0)
        {
            ClearAuthentication(tAuthentication);
            return Status{ErrorCode::invalid_argument, L"传输连接缺少服务器 ID、主机、端口或用户名。"};
        }

        auto tDedicatedReactor = std::make_shared<ssh::NetworkReactor>(pDispatcher);
        auto tRecord = std::make_shared<TSessionRecord>(std::move(tProfile));
        auto tAuthenticationState = std::make_shared<FileSessionAuthentication>(std::move(tAuthentication));

        std::shared_ptr<TDedicatedOpenState> pOpened;
        try
        {
            pOpened = StartDedicatedOpen(
                *tDedicatedReactor,
                [tRecord, tDedicatedReactor, tAuthenticationState, tKnownHosts = m_sKnownHosts, tHostKeyPolicy](
                    const ssh::CancellationToken &tCancellation)
                {
                    return RunOpen(
                        tRecord, tDedicatedReactor, tCancellation, tKnownHosts, tHostKeyPolicy, tAuthenticationState);
                });
        }
        catch (const std::exception &)
        {
            tDedicatedReactor->shutdown();
            return Status{ErrorCode::io_error, L"无法调度独立 SFTP 连接任务。"};
        }

        Status tStatus = pOpened->Wait(tCancelled);
        if (tStatus && DedicatedCancellationRequested(tCancelled))
        {
            tStatus = CancelledStatus();
        }
        if (!tStatus)
        {
            auto tCleanup = std::make_shared<TDedicatedOwner>();
            tCleanup->m_pReactor = tDedicatedReactor;
            tCleanup->m_pRecord = tRecord;
            tCleanup.reset();
            return tStatus;
        }

        std::shared_ptr<ssh::ReactorEndpoint> pEndpoint;
        {
            std::scoped_lock tLock(tRecord->mutex);
            pEndpoint = tRecord->m_pEndpoint;
        }
        if (!pEndpoint)
        {
            auto tCleanup = std::make_shared<TDedicatedOwner>();
            tCleanup->m_pReactor = tDedicatedReactor;
            tCleanup->m_pRecord = tRecord;
            tCleanup.reset();
            return Status{ErrorCode::io_error, L"独立 SFTP 连接没有创建文件端点。"};
        }

        auto tOwner = std::make_shared<TDedicatedOwner>();
        tOwner->m_pReactor = std::move(tDedicatedReactor);
        tOwner->m_pRecord = std::move(tRecord);
        return std::shared_ptr<transfer::IFileEndpoint>(std::make_shared<TDedicatedEndpoint>(std::move(tOwner)));
    }

    static void FinishKeepalive(const std::weak_ptr<TControlState> &pWeakState,
                                const std::shared_ptr<TSessionRecord> &pRecord,
                                Status tStatus,
                                const std::shared_ptr<ssh::NetworkReactor> &pReactor) noexcept
    {
        const auto tState = pWeakState.lock();
        if (!tState || !pRecord)
        {
            return;
        }
        bool bRelease{};
        {
            std::scoped_lock tStateLock(tState->mutex);
            std::scoped_lock tRecordLock(pRecord->mutex);
            pRecord->m_bKeepalivePending = false;
            if (tState->m_bShuttingDown || tStatus || tStatus.code() == ErrorCode::cancelled)
            {
                return;
            }
            const auto tFound = tState->m_arSessions.find(pRecord->m_tProfile.id);
            if (tFound == tState->m_arSessions.end() || tFound->second != pRecord || pRecord->m_bCloseRequested ||
                pRecord->m_tPhase != Phase::ready)
            {
                return;
            }
            pRecord->m_bCloseRequested = true;
            pRecord->m_tPhase = Phase::closing;
            EndPathCacheSession(*pRecord);
            pRecord->m_nConsumers = 0;
            tState->m_arSessions.erase(tFound);
            bRelease = true;
        }
        if (bRelease)
        {
            QueueRelease(pReactor, pRecord);
        }
    }

    void QueueKeepaliveSweep() noexcept
    try
    {
        const auto tLocalState = state;
        if (!tLocalState)
        {
            return;
        }
        std::vector<std::shared_ptr<TSessionRecord>> arRecords;
        {
            std::scoped_lock tStateLock(tLocalState->mutex);
            if (tLocalState->m_bShuttingDown)
            {
                return;
            }
            arRecords.reserve(tLocalState->m_arSessions.size());
            for (const auto &[id, record] : tLocalState->m_arSessions)
            {
                (void)id;
                arRecords.push_back(record);
            }
        }

        const std::weak_ptr<TControlState> pWeakState = tLocalState;
        for (const auto &tRecord : arRecords)
        {
            const auto tLocalReactor = tRecord->m_pReactor;
            bool bShouldQueue{};
            {
                std::scoped_lock tRecordLock(tRecord->mutex);
                if (tRecord->m_tPhase == Phase::ready && !tRecord->m_bCloseRequested && tRecord->session &&
                    !tRecord->m_bKeepalivePending)
                {
                    tRecord->m_bKeepalivePending = true;
                    bShouldQueue = true;
                }
            }
            if (!bShouldQueue)
            {
                continue;
            }
            try
            {
                const auto tIgnored = tLocalReactor->submit(
                    [tRecord, tLocalReactor](const ssh::CancellationToken &tCancellation)
                    {
                        std::shared_ptr<ssh::SshSession> pSession;
                        {
                            std::scoped_lock tRecordLock(tRecord->mutex);
                            if (tRecord->m_bCloseRequested || tRecord->m_tPhase != Phase::ready || !tRecord->session)
                            {
                                return CancelledStatus();
                            }
                            pSession = tRecord->session;
                        }
                        if (tCancellation.is_cancelled())
                        {
                            return CancelledStatus();
                        }
                        if (auto tStatus = tLocalReactor->bind_session_waiter(pSession, tCancellation); !tStatus)
                        {
                            return tStatus;
                        }
                        return pSession->send_keepalive();
                    },
                    [pWeakState, tRecord, tLocalReactor](ssh::ReactorTaskResult tResult)
                    {
                        FinishKeepalive(pWeakState, tRecord, std::move(tResult.status), tLocalReactor);
                    });
                (void)tIgnored;
            }
            catch (...)
            {
                std::scoped_lock tRecordLock(tRecord->mutex);
                tRecord->m_bKeepalivePending = false;
            }
        }
    }
    catch (...)
    {
    } // 可选保活快照分配失败不得终止维护线程或整个进程。

    void KeepaliveLoop() noexcept
    {
        auto tNextKeepalive = std::chrono::steady_clock::now() + tKKeepaliveInterval;
        auto tLastDemand = std::chrono::steady_clock::now();
        std::unique_lock tLock(m_tKeepaliveMutex);
        while (!m_bKeepaliveStopping)
        {
            {
                std::scoped_lock tStateLock(state->mutex);
                const auto tNow = std::chrono::steady_clock::now();
                if (m_nKeepaliveAdmissions || !state->m_arSessions.empty() || !state->m_arReactors.empty())
                {
                    tLastDemand = tNow;
                }
                else if (tNow - tLastDemand >= tKMaintenanceIdleGrace)
                {
                    m_bKeepaliveRunning = false;
                    return;
                }
            }
            // 准入租约覆盖“维护者已启动、SessionRecord尚未登记”的窗口。短宽限还避免
            // 快速开关文件标签反复创建线程；超时后只留下至多两个小型原生句柄登记。
            m_tKeepaliveChanged.wait_for(tLock, 1s);
            if (m_bKeepaliveStopping)
            {
                break;
            }
            tLock.unlock();
            if (std::chrono::steady_clock::now() >= tNextKeepalive)
            {
                QueueKeepaliveSweep();
                tNextKeepalive = std::chrono::steady_clock::now() + tKKeepaliveInterval;
            }
            // 最后一份端点/任务引用消失后再回收，既不在 UI join，也不在 Reactor 自身析构。
            try
            {
                std::vector<std::shared_ptr<ssh::NetworkReactor>> arIdle;
                {
                    std::scoped_lock tStateLock(state->mutex);
                    arIdle.reserve(state->m_arReactors.size());
                    for (auto tItem = state->m_arReactors.begin(); tItem != state->m_arReactors.end();)
                    {
                        if (tItem->use_count() == 1)
                        {
                            arIdle.push_back(std::move(*tItem));
                            tItem = state->m_arReactors.erase(tItem);
                        }
                        else
                        {
                            ++tItem;
                        }
                    }
                }
                for (const auto &tOwner : arIdle)
                {
                    tOwner->shutdown();
                }
            }
            catch (...)
            {
            }
            tLock.lock();
        }
        m_bKeepaliveRunning = false;
    }

    void StopKeepaliveWorker() noexcept
    {
        std::array<std::thread, 2> arClosing;
        {
            std::scoped_lock tLock(m_tKeepaliveMutex);
            m_bKeepaliveStopping = true;
            for (std::size_t nIndex = 0; nIndex < m_arKeepaliveWorkers.size(); ++nIndex)
            {
                if (m_arKeepaliveWorkers[nIndex].joinable() &&
                    m_arKeepaliveWorkers[nIndex].get_id() != std::this_thread::get_id())
                {
                    arClosing[nIndex] = std::move(m_arKeepaliveWorkers[nIndex]);
                }
            }
        }
        m_tKeepaliveChanged.notify_all();
        for (auto &tWorker : arClosing)
        {
            if (tWorker.joinable())
            {
                tWorker.join();
            }
        }
    }

    // UI 接收建连结果前再次核对记录身份与消费者数；关闭中的窗格不能被迟到成功复活。
    // 端点回收交还原 Reactor，不能让最后一份线程亲和资源在 UI 回调中析构。
    static void FinishOpen(std::weak_ptr<TControlState> pWeakState,
                           const std::shared_ptr<TSessionRecord> &pRecord,
                           Status tStatus,
                           const std::shared_ptr<ssh::NetworkReactor> &pReactor)
    {
        const auto tState = pWeakState.lock();
        if (!tState)
        {
            QueueRelease(pReactor, pRecord);
            return;
        }

        std::vector<OpenCompletion> arCompletions;
        std::shared_ptr<ssh::ReactorEndpoint> pEndpoint;
        std::optional<ssh::HostKeyInfo> tHostKey;
        std::string sInitialDirectory;
        bool bRelease{};
        {
            std::scoped_lock tStateLock(tState->mutex);
            if (tState->m_bShuttingDown)
            {
                return;
            }

            const auto tFound = tState->m_arSessions.find(pRecord->m_tProfile.id);
            std::scoped_lock tRecordLock(pRecord->mutex);
            tHostKey = pRecord->m_tHostKey;
            sInitialDirectory = pRecord->m_sInitialDirectory;
            arCompletions.swap(pRecord->m_arCompletions);
            if (tFound == tState->m_arSessions.end() || tFound->second != pRecord || pRecord->m_bCloseRequested ||
                pRecord->m_nConsumers == 0)
            {
                if (tStatus)
                {
                    tStatus = CancelledStatus();
                }
                if (tFound != tState->m_arSessions.end() && tFound->second == pRecord)
                {
                    tState->m_arSessions.erase(tFound);
                }
                bRelease = pRecord->session != nullptr || pRecord->m_pEndpoint != nullptr;
            }
            else if (tStatus && pRecord->m_pEndpoint)
            {
                pRecord->m_tPhase = Phase::ready;
                pEndpoint = pRecord->m_pEndpoint;
            }
            else
            {
                tState->m_arSessions.erase(tFound);
                pRecord->m_nConsumers = 0;
                bRelease = pRecord->session != nullptr || pRecord->m_pEndpoint != nullptr;
            }
            if (bRelease)
            {
                EndPathCacheSession(*pRecord);
            }
        }

        if (bRelease)
        {
            QueueRelease(pReactor, pRecord);
        }
        for (auto &tCompletion : arCompletions)
        {
            if (!tCompletion)
            {
                continue;
            }
            try
            {
                tCompletion(
                    {tStatus, tStatus ? pEndpoint : nullptr, tHostKey, tStatus ? sInitialDirectory : std::string{}});
            }
            catch (...)
            {
            }
        }
    }

    static Status RunOpen(const std::shared_ptr<TSessionRecord> &pRecord,
                          const std::shared_ptr<ssh::NetworkReactor> &pReactor,
                          const ssh::CancellationToken &tCancellation,
                          const std::filesystem::path &sKnownHosts,
                          FileHostKeyPolicy tHostKeyPolicy,
                          const std::shared_ptr<FileSessionAuthentication> &pAuthentication)
    {
        CAuthenticationGuard tAuthenticationGuard(pAuthentication);
        if (tCancellation.is_cancelled())
        {
            return CancelledStatus();
        }

        ssh::SessionConfig tConfig;
        tConfig.host = pRecord->m_tProfile.host;
        tConfig.port = pRecord->m_tProfile.port;
        auto tConnected = ConnectSession(tConfig, *pReactor, tCancellation);
        if (!tConnected)
        {
            return tConnected.status();
        }
        auto tSession = std::move(tConnected).value();
        CSessionGuard tSessionGuard(tSession);
        if (auto tStatus = pReactor->bind_session_waiter(tSession, tCancellation); !tStatus)
        {
            return tStatus;
        }

        const auto tHandshakeDeadline = std::chrono::steady_clock::now() + tConfig.io_timeout;
        while (!tSession->handshake_complete())
        {
            if (tCancellation.is_cancelled())
            {
                return CancelledStatus();
            }
            if (std::chrono::steady_clock::now() >= tHandshakeDeadline)
            {
                return {ErrorCode::network_error, L"SSH handshake timed out."};
            }
            auto tProgress = tSession->advance_handshake();
            if (!tProgress)
            {
                return tProgress.status();
            }
            if (tProgress.value().state == ssh::AsyncState::would_block)
            {
                const auto tRemaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    tHandshakeDeadline - std::chrono::steady_clock::now());
                (void)pReactor->wait_socket(tSession->native_socket(),
                                            tProgress.value().wait_for,
                                            (std::min)(tRemaining, 100ms),
                                            tCancellation);
            }
        }

        auto tInspected = tSession->inspect_known_host(sKnownHosts);
        if (!tInspected)
        {
            return tInspected.status();
        }
        {
            std::scoped_lock tLock(pRecord->mutex);
            pRecord->m_tHostKey = tInspected.value();
        }
        if (tInspected.value().state == ssh::HostKeyState::mismatch)
        {
            return {ErrorCode::host_key_rejected,
                    L"The SSH host key changed. The connection was blocked; "
                    L"verify known_hosts through a trusted channel."};
        }
        if (tInspected.value().state == ssh::HostKeyState::not_found)
        {
            if (tHostKeyPolicy != FileHostKeyPolicy::accept_new)
            {
                return {ErrorCode::host_key_rejected,
                        L"The SSH host key is not trusted yet. Confirm the "
                        L"reported fingerprint before connecting."};
            }
            if (auto tStatus = tSession->accept_host_key(sKnownHosts, false); !tStatus)
            {
                return tStatus;
            }
        }

        if (tCancellation.is_cancelled())
        {
            return CancelledStatus();
        }
        if (auto tStatus = Authenticate(*tSession, pRecord->m_tProfile, *pAuthentication, tCancellation); !tStatus)
        {
            return tStatus;
        }
        if (auto tStatus = tSession->configure_keepalive(tKKeepaliveInterval, true); !tStatus)
        {
            return tStatus;
        }
        if (tCancellation.is_cancelled())
        {
            return CancelledStatus();
        }

        auto tAdapter = tSession->create_sftp_adapter(pRecord->m_tProfile.id);
        if (!tAdapter)
        {
            return tAdapter.status();
        }
        auto tSftpAdapter = std::move(tAdapter).value();
        std::string sInitialDirectory;
        std::string sVerifiedHome;
        try
        {
            const std::string sHome = tSftpAdapter->realpath(".");
            if (sHome.empty())
            {
                return {ErrorCode::io_error, L"SFTP 服务器没有返回有效的用户主目录。"};
            }
            sVerifiedHome = sHome;
            if (!pRecord->m_tProfile.initial_directory.empty())
            {
                const std::string sRequested =
                    ResolveConfiguredInitialPath(sHome, pRecord->m_tProfile.initial_directory);
                sInitialDirectory = tSftpAdapter->realpath(sRequested);
                if (tSftpAdapter->stat(sInitialDirectory).kind != transfer::FileKind::Directory)
                {
                    return {ErrorCode::invalid_argument, L"配置的远端初始目录不是文件夹。"};
                }
            }
            else
            {
                sInitialDirectory = sHome;
                if (IsWindowsSftpPath(sHome))
                {
                    for (const auto &tCandidate : WindowsDesktopCandidates(sHome))
                    {
                        try
                        {
                            const std::string sCanonical = tSftpAdapter->realpath(tCandidate);
                            if (tSftpAdapter->stat(sCanonical).kind == transfer::FileKind::Directory)
                            {
                                sInitialDirectory = sCanonical;
                                break;
                            }
                        }
                        catch (...)
                        {
                            // Desktop redirection differs across Windows
                            // installations. Try the next known candidate.
                        }
                    }
                }
            }
        }
        catch (const std::exception &tError)
        {
            return {ErrorCode::io_error,
                    L"无法解析远端初始目录：" + WidenError(tError.what() != nullptr ? tError.what() : "")};
        }
        auto tUnderlying = std::make_shared<transfer::SftpEndpoint>(std::move(tSftpAdapter));

        const std::weak_ptr<ssh::NetworkReactor> pWeakReactor = pReactor;
        const std::weak_ptr<ssh::SshSession> pWeakSession = tSession;
        ssh::ReactorEndpointBinder tBinder =
            [pWeakReactor, pWeakSession](const ssh::CancellationToken &tOperationCancellation)
        {
            const auto tLockedReactor = pWeakReactor.lock();
            const auto tLockedSession = pWeakSession.lock();
            if (!tLockedReactor || !tLockedSession)
            {
                return Status{ErrorCode::not_found, L"The SFTP file session is no longer available."};
            }
            return tLockedReactor->bind_session_waiter(tLockedSession, tOperationCancellation);
        };

        // The custom deleter pins NetworkReactor until ReactorEndpoint has
        // marshalled destruction of all thread-affine SFTP objects.
        std::shared_ptr<ssh::ReactorEndpoint> pEndpoint(
            new ssh::ReactorEndpoint(*pReactor, std::move(tUnderlying), std::move(tBinder)),
            [pReactor](ssh::ReactorEndpoint *pValue) noexcept
            {
                delete pValue;
            });
        {
            std::scoped_lock tLock(pRecord->mutex);
            pRecord->session = tSession;
            pRecord->m_pEndpoint = std::move(pEndpoint);
            pRecord->m_sInitialDirectory = std::move(sInitialDirectory);
            if (pRecord->m_pPathCache && !pRecord->m_bCloseRequested && !pRecord->m_bPathCacheRevoked)
            {
                try
                {
                    // 与终端历史使用同一已校验身份；不把名称、分组或浏览器 cwd 当身份。
                    pRecord->m_tPathIdentity = {
                        pRecord->m_tProfile.id,
                        pRecord->m_tProfile.host + ":" + std::to_string(pRecord->m_tProfile.port) + "/" +
                            tInspected.value().algorithm + "/" + tInspected.value().sha256_fingerprint,
                        pRecord->m_tProfile.username,
                        "client-posix"};
                    pRecord->m_nPathGeneration =
                        pRecord->m_pPathCache->BeginSession(pRecord->m_tPathIdentity, std::move(sVerifiedHome));
                }
                catch (...)
                {
                } // 可选缓存失败不能中断文件连接。
            }
        }
        tSessionGuard.release();
        return Status::ok();
    }

    ssh::ReactorTaskHandle AsyncOpen(storage::ServerProfile tProfile,
                                     FileSessionAuthentication tAuthentication,
                                     FileHostKeyPolicy tHostKeyPolicy,
                                     OpenCompletion tCompletion)
    {
        // 第一步先做不接触网络的参数、认证类型和构建能力校验。失败结果也统一经
        // Dispatcher 回到 UI，并在返回前清零调用方传入的认证材料。
        if (!tCompletion)
        {
            ClearAuthentication(tAuthentication);
            return {};
        }
        if (tProfile.id.empty() || tProfile.host.empty() || tProfile.username.empty() || tProfile.port == 0)
        {
            ClearAuthentication(tAuthentication);
            PostOpen(
                state,
                std::move(tCompletion),
                {{ErrorCode::invalid_argument, L"服务器 ID、地址、端口和用户名不能为空。"}, nullptr, std::nullopt});
            return {};
        }
        if (!AuthenticationMatches(tProfile.authentication, tAuthentication))
        {
            ClearAuthentication(tAuthentication);
            PostOpen(state,
                     std::move(tCompletion),
                     {{ErrorCode::invalid_argument, L"认证数据与服务器配置的认证方式不匹配。"}, nullptr, std::nullopt});
            return {};
        }
        if (!ssh::libssh2_enabled())
        {
            ClearAuthentication(tAuthentication);
            PostOpen(
                state,
                std::move(tCompletion),
                {{ErrorCode::unsupported, L"当前构建未包含 libssh2，无法建立 SFTP 连接。"}, nullptr, std::nullopt});
            return {};
        }

        TMaintenanceAdmission tMaintenance(*this);
        if (!tMaintenance.m_bAcquired)
        {
            ClearAuthentication(tAuthentication);
            PostOpen(state,
                     std::move(tCompletion),
                     {{ErrorCode::io_error, L"文件会话后台资源仍在回收，请稍后重试。"}, nullptr, std::nullopt});
            return {};
        }

        std::shared_ptr<TSessionRecord> pRecord;
        std::shared_ptr<ssh::ReactorEndpoint> pReusedEndpoint;
        std::string sReusedInitialDirectory;
        ssh::ReactorTaskHandle tCoalescedTask;
        bool bReused{};
        bool bCoalesced{};
        bool bProfileConflict{};
        {
            // 第二步在控制器锁内按 server-id 决定复用策略：ready 会话增加消费者；
            // connecting 会话合并回调；同 id 但配置不同则拒绝，避免连到错误服务器。
            std::scoped_lock tStateLock(state->mutex);
            if (state->m_bShuttingDown)
            {
                ClearAuthentication(tAuthentication);
                return {};
            }
            const auto tFound = state->m_arSessions.find(tProfile.id);
            if (tFound != state->m_arSessions.end())
            {
                pRecord = tFound->second;
                std::scoped_lock tRecordLock(pRecord->mutex);
                if (!storage::SameConnectionParameters(pRecord->m_tProfile, tProfile))
                {
                    bProfileConflict = true;
                }
                else if (pRecord->m_tPhase == Phase::ready && pRecord->m_pEndpoint)
                {
                    ++pRecord->m_nConsumers;
                    pReusedEndpoint = pRecord->m_pEndpoint;
                    sReusedInitialDirectory = pRecord->m_sInitialDirectory;
                    bReused = true;
                }
                else if (pRecord->m_tPhase == Phase::connecting)
                {
                    ++pRecord->m_nConsumers;
                    pRecord->m_arCompletions.push_back(std::move(tCompletion));
                    tCoalescedTask = pRecord->m_tConnectTask;
                    bCoalesced = true;
                }
                else
                {
                    bProfileConflict = true;
                }
            }
            else
            {
                pRecord = std::make_shared<TSessionRecord>(std::move(tProfile), state->m_pPathCache);
                pRecord->m_pReactor = std::make_shared<ssh::NetworkReactor>(state->m_pDispatcher);
                state->m_arReactors.push_back(pRecord->m_pReactor);
                pRecord->m_arCompletions.push_back(std::move(tCompletion));
                state->m_arSessions.emplace(pRecord->m_tProfile.id, pRecord);
            }
        }

        if (bProfileConflict)
        {
            ClearAuthentication(tAuthentication);
            PostOpen(state,
                     std::move(tCompletion),
                     {{ErrorCode::conflict,
                       L"A different or closing profile already uses this "
                       L"server id."},
                      nullptr,
                      std::nullopt});
            return {};
        }
        if (bReused)
        {
            ClearAuthentication(tAuthentication);
            PostOpen(state,
                     std::move(tCompletion),
                     {Status::ok(), std::move(pReusedEndpoint), std::nullopt, std::move(sReusedInitialDirectory)});
            return {};
        }
        if (bCoalesced)
        {
            ClearAuthentication(tAuthentication);
            return tCoalescedTask;
        }

        // 第三步仅首个调用创建 Reactor 任务。认证对象通过 shared_ptr 延长到任务结束，
        // RunOpen 负责建立 TCP/SSH/SFTP 并清零凭据，FinishOpen 再一次性通知全部合并调用。
        auto tAuthenticationPtr = std::make_shared<FileSessionAuthentication>(std::move(tAuthentication));
        const auto tReactor = pRecord->m_pReactor;
        const std::weak_ptr<TControlState> pWeakState = state;
        try
        {
            auto tTask = tReactor->submit(
                [pRecord,
                 tReactor = tReactor,
                 tKnownHosts = m_sKnownHosts,
                 tHostKeyPolicy,
                 tAuthentication = tAuthenticationPtr](const ssh::CancellationToken &tCancellation) mutable
                {
                    return RunOpen(pRecord, tReactor, tCancellation, tKnownHosts, tHostKeyPolicy, tAuthentication);
                },
                [pWeakState, pRecord, tReactor = tReactor](ssh::ReactorTaskResult tResult)
                {
                    FinishOpen(pWeakState, pRecord, std::move(tResult.status), tReactor);
                });
            {
                std::scoped_lock tLock(pRecord->mutex);
                pRecord->m_tConnectTask = tTask;
            }
            return tTask;
        }
        catch (const std::exception &tError)
        {
            // submit 自身失败时撤销尚未可见的 SessionRecord，并向所有已合并调用发布
            // 同一个失败结果，保证消费者计数不会留下无法关闭的幽灵会话。
            ClearAuthentication(*tAuthenticationPtr);
            {
                std::scoped_lock tStateLock(state->mutex);
                const auto tFound = state->m_arSessions.find(pRecord->m_tProfile.id);
                if (tFound != state->m_arSessions.end() && tFound->second == pRecord)
                {
                    state->m_arSessions.erase(tFound);
                }
            }
            std::vector<OpenCompletion> arCompletions;
            {
                std::scoped_lock tLock(pRecord->mutex);
                arCompletions.swap(pRecord->m_arCompletions);
                pRecord->m_nConsumers = 0;
            }
            const Status tFailure{ErrorCode::io_error, WidenError(tError.what() != nullptr ? tError.what() : "")};
            for (auto &tCallback : arCompletions)
            {
                PostOpen(state, std::move(tCallback), {tFailure, nullptr, std::nullopt});
            }
            return {};
        }
    }

    void Close(std::string_view sServerId)
    {
        if (sServerId.empty())
        {
            return;
        }
        std::shared_ptr<TSessionRecord> pRecord;
        ssh::ReactorTaskHandle tConnectTask;
        bool bRelease{};
        {
            std::scoped_lock tStateLock(state->mutex);
            if (state->m_bShuttingDown)
            {
                return;
            }
            const auto tFound = state->m_arSessions.find(std::string(sServerId));
            if (tFound == state->m_arSessions.end())
            {
                return;
            }
            pRecord = tFound->second;
            std::scoped_lock tRecordLock(pRecord->mutex);
            if (pRecord->m_nConsumers != 0)
            {
                --pRecord->m_nConsumers;
            }
            if (pRecord->m_nConsumers == 0)
            {
                pRecord->m_bCloseRequested = true;
                EndPathCacheSession(*pRecord);
                pRecord->m_arCompletions.clear();
                tConnectTask = pRecord->m_tConnectTask;
                state->m_arSessions.erase(tFound);
                bRelease = true;
            }
        }
        if (bRelease)
        {
            tConnectTask.cancel();
            QueueRelease(pRecord->m_pReactor, pRecord);
        }
    }

    void Invalidate(std::string_view sServerId)
    {
        if (sServerId.empty())
        {
            return;
        }
        std::shared_ptr<TSessionRecord> pRecord;
        ssh::ReactorTaskHandle tConnectTask;
        {
            std::scoped_lock tStateLock(state->mutex);
            if (state->m_bShuttingDown)
            {
                return;
            }
            const auto tFound = state->m_arSessions.find(std::string(sServerId));
            if (tFound == state->m_arSessions.end())
            {
                return;
            }
            pRecord = tFound->second;
            {
                std::scoped_lock tRecordLock(pRecord->mutex);
                pRecord->m_bCloseRequested = true;
                pRecord->m_tPhase = Phase::closing;
                EndPathCacheSession(*pRecord);
                pRecord->m_nConsumers = 0;
                pRecord->m_arCompletions.clear();
                tConnectTask = pRecord->m_tConnectTask;
            }
            // 先从索引中移除，使紧接着的 AsyncOpen 可以创建新会话；
            // 旧句柄的断开工作仍保持在同一 Reactor 队列中有序执行。
            state->m_arSessions.erase(tFound);
        }
        tConnectTask.cancel();
        QueueRelease(pRecord->m_pReactor, pRecord);
    }

    void InvalidateCompletionCache(std::string_view sServerId) noexcept
    {
        try
        {
            // 不分配临时 key，撤销不应因为低内存而跳过尚在认证的连接记录。
            std::scoped_lock tStateLock(state->mutex);
            const auto tFound = std::find_if(state->m_arSessions.begin(),
                                             state->m_arSessions.end(),
                                             [&](const auto &tItem)
                                             {
                                                 return tItem.first == sServerId;
                                             });
            if (tFound == state->m_arSessions.end())
            {
                return;
            }
            std::scoped_lock tRecordLock(tFound->second->mutex);
            tFound->second->m_bPathCacheRevoked = true;
            EndPathCacheSession(*tFound->second);
        }
        catch (...)
        {
        }
    }

    std::shared_ptr<ssh::ReactorEndpoint> EndpointFor(const transfer::FileUri &tUri) const
    {
        if (!tUri.is_sftp())
        {
            return {};
        }
        std::scoped_lock tStateLock(state->mutex);
        if (state->m_bShuttingDown)
        {
            return {};
        }
        const auto tFound = state->m_arSessions.find(tUri.authority());
        if (tFound == state->m_arSessions.end())
        {
            return {};
        }
        std::scoped_lock tRecordLock(tFound->second->mutex);
        if (tFound->second->m_tPhase != Phase::ready || tFound->second->m_bCloseRequested)
        {
            return {};
        }
        return tFound->second->m_pEndpoint;
    }

    ssh::ReactorTaskHandle AsyncList(transfer::FileUri tDirectory, ListCompletion tCompletion)
    {
        if (!tCompletion)
        {
            return {};
        }
        if (!tDirectory.is_sftp())
        {
            PostList(state,
                     std::move(tCompletion),
                     {{ErrorCode::invalid_argument, L"AsyncList requires an sftp:// URI."}, std::move(tDirectory), {}});
            return {};
        }

        std::shared_ptr<TSessionRecord> pRecord;
        std::shared_ptr<ssh::ReactorEndpoint> pEndpoint;
        {
            std::scoped_lock tStateLock(state->mutex);
            if (state->m_bShuttingDown)
            {
                return {};
            }
            const auto tFound = state->m_arSessions.find(tDirectory.authority());
            if (tFound != state->m_arSessions.end())
            {
                pRecord = tFound->second;
                std::scoped_lock tRecordLock(pRecord->mutex);
                if (pRecord->m_tPhase == Phase::ready && !pRecord->m_bCloseRequested)
                {
                    pEndpoint = pRecord->m_pEndpoint;
                }
            }
        }
        if (!pRecord || !pEndpoint)
        {
            PostList(state,
                     std::move(tCompletion),
                     {{ErrorCode::not_found, L"No connected SFTP endpoint exists for this URI."},
                      std::move(tDirectory),
                      {}});
            return {};
        }

        auto tPayload = std::make_shared<TListPayload>();
        const auto tReactor = pRecord->m_pReactor;
        const std::weak_ptr<TControlState> pWeakState = state;
        try
        {
            return tReactor->submit(
                [pRecord, pEndpoint, tDirectory, tPayload, tReactor = tReactor](
                    const ssh::CancellationToken &tCancellation)
                {
                    if (tCancellation.is_cancelled())
                    {
                        return CancelledStatus();
                    }
                    std::shared_ptr<ssh::SshSession> pSession;
                    {
                        std::scoped_lock tLock(pRecord->mutex);
                        if (pRecord->m_bCloseRequested || pRecord->m_tPhase != Phase::ready)
                        {
                            return Status{ErrorCode::not_found, L"The SFTP file session was closed."};
                        }
                        pSession = pRecord->session;
                    }
                    if (!pSession)
                    {
                        return Status{ErrorCode::not_found, L"The SFTP file session is unavailable."};
                    }
                    // Do not interrupt a libssh2 SFTP request after it has
                    // entered its EAGAIN state machine. The reactor still
                    // marks this task cancelled after list() returns, so stale
                    // directory results are discarded without damaging the
                    // shared SFTP channel used by the other panes.
                    if (auto tStatus = tReactor->bind_session_waiter_non_interruptible(pSession); !tStatus)
                    {
                        return tStatus;
                    }
                    try
                    {
                        auto tEntries = pEndpoint->list(tDirectory);
                        auto tPrepared = PreparePathCache(pRecord, tDirectory, tEntries, tCancellation);
                        if (tCancellation.is_cancelled())
                        {
                            return CancelledStatus();
                        }
                        {
                            std::scoped_lock tLock(tPayload->mutex);
                            tPayload->m_arEntries = std::move(tEntries);
                            tPayload->m_tPathCache = std::move(tPrepared);
                        }
                        return Status::ok();
                    }
                    catch (...)
                    {
                        return ExceptionStatus();
                    }
                },
                [pWeakState, pRecord, tCompletion, tDirectory, tPayload](ssh::ReactorTaskResult tResult) mutable
                {
                    const auto tState = pWeakState.lock();
                    if (!tState)
                    {
                        return;
                    }
                    FileDirectoryListResult tListResult;
                    TPreparedPathCache tPrepared;
                    tListResult.status = std::move(tResult.status);
                    tListResult.directory = std::move(tDirectory);
                    if (tListResult.status)
                    {
                        std::scoped_lock tLock(tPayload->mutex);
                        tPrepared = std::move(tPayload->m_tPathCache);
                        if (tPrepared.m_tCancellation && tPrepared.m_tCancellation->is_cancelled())
                        {
                            tListResult.status = CancelledStatus();
                        }
                        else
                        {
                            tListResult.entries = std::move(tPayload->m_arEntries);
                        }
                    }
                    {
                        std::scoped_lock tLock(tState->mutex);
                        if (tState->m_bShuttingDown)
                        {
                            return;
                        }
                    }
                    // 只缓存实际成功、未取消且仍属于当前浏览连接的目录枚举。
                    // 从不为了补全再发 list/stat；代次会拒绝关闭后才到达的结果。
                    if (tListResult.status)
                    {
                        PublishPathCache(tState, pRecord, std::move(tPrepared));
                    }
                    try
                    {
                        tCompletion(std::move(tListResult));
                    }
                    catch (...)
                    {
                    }
                });
        }
        catch (const std::exception &tError)
        {
            PostList(state,
                     std::move(tCompletion),
                     {{ErrorCode::io_error, WidenError(tError.what() != nullptr ? tError.what() : "")},
                      std::move(tDirectory),
                      {}});
            return {};
        }
    }

    std::size_t ConsumerCount(std::string_view sServerId) const noexcept
    {
        try
        {
            std::scoped_lock tStateLock(state->mutex);
            const auto tFound = state->m_arSessions.find(std::string(sServerId));
            if (tFound == state->m_arSessions.end())
            {
                return 0;
            }
            std::scoped_lock tRecordLock(tFound->second->mutex);
            return tFound->second->m_nConsumers;
        }
        catch (...)
        {
            return 0;
        }
    }

    void Shutdown() noexcept
    {
        StopKeepaliveWorker();
        const auto tLocalState = state;
        if (!tLocalState)
        {
            return;
        }

        std::vector<std::shared_ptr<TSessionRecord>> arRecords;
        std::vector<ssh::ReactorTaskHandle> arConnectTasks;
        {
            std::scoped_lock tStateLock(tLocalState->mutex);
            if (tLocalState->m_bShuttingDown)
            {
                return;
            }
            tLocalState->m_bShuttingDown = true;
            arRecords.reserve(tLocalState->m_arSessions.size());
            arConnectTasks.reserve(tLocalState->m_arSessions.size());
            for (auto &[id, record] : tLocalState->m_arSessions)
            {
                (void)id;
                {
                    std::scoped_lock tRecordLock(record->mutex);
                    record->m_bCloseRequested = true;
                    EndPathCacheSession(*record);
                    record->m_nConsumers = 0;
                    record->m_arCompletions.clear();
                    arConnectTasks.push_back(record->m_tConnectTask);
                }
                arRecords.push_back(record);
            }
            tLocalState->m_arSessions.clear();
        }
        for (const auto &tTask : arConnectTasks)
        {
            tTask.cancel();
        }
        for (const auto &tRecord : arRecords)
        {
            QueueRelease(tRecord->m_pReactor, tRecord);
        }
        arRecords.clear();
        // 每台服务器分别排入不持有 Reactor 的屏障。清理在所属线程完成后才 join。
        for (const auto &tOwner : tLocalState->m_arReactors)
        {
            try
            {
                auto tBarrier = std::make_shared<TBarrier>();
                (void)tOwner->submit(
                    [tBarrier](const ssh::CancellationToken &)
                    {
                        tBarrier->Signal();
                        return Status::ok();
                    });
                tBarrier->wait();
                // 不强停仍被端点快照/迟到 UI 回调持有的 Reactor；这些副本的析构
                // 还需封送 SFTP handle 释放。屏障后撤掉控制器所有权即可安全延寿。
            }
            catch (...)
            {
            }
        }
        tLocalState->m_arReactors.clear();
    }
};

FileSessionController::FileSessionController(std::shared_ptr<ssh::IUiDispatcher> pUiDispatcher,
                                             std::filesystem::path sKnownHosts,
                                             std::shared_ptr<terminal::CachedPathCompletion> pCache)
    : m_pImpl(std::make_unique<Impl>(std::move(pUiDispatcher), std::move(sKnownHosts), std::move(pCache)))
{
}

FileSessionController::~FileSessionController() = default;

ssh::ReactorTaskHandle FileSessionController::AsyncOpen(storage::ServerProfile tProfile,
                                                        FileSessionAuthentication tAuthentication,
                                                        FileHostKeyPolicy tHostKeyPolicy,
                                                        OpenCompletion tCompletion)
{
    return m_pImpl->AsyncOpen(std::move(tProfile), std::move(tAuthentication), tHostKeyPolicy, std::move(tCompletion));
}

void FileSessionController::Close(std::string_view sServerId)
{
    m_pImpl->Close(sServerId);
}

void FileSessionController::Invalidate(std::string_view sServerId)
{
    m_pImpl->Invalidate(sServerId);
}

void FileSessionController::InvalidateCompletionCache(std::string_view sServerId) noexcept
{
    m_pImpl->InvalidateCompletionCache(sServerId);
}

std::shared_ptr<ssh::ReactorEndpoint> FileSessionController::EndpointFor(const transfer::FileUri &tUri) const
{
    return m_pImpl->EndpointFor(tUri);
}

Result<std::shared_ptr<transfer::IFileEndpoint>>
FileSessionController::OpenDedicated(storage::ServerProfile tProfile,
                                     FileSessionAuthentication tAuthentication,
                                     const FileHostKeyPolicy tHostKeyPolicy,
                                     ssh::OperationCancelled tCancelled)
{
    return m_pImpl->OpenDedicated(
        std::move(tProfile), std::move(tAuthentication), tHostKeyPolicy, std::move(tCancelled));
}

ssh::ReactorTaskHandle FileSessionController::AsyncList(transfer::FileUri tDirectory, ListCompletion tCompletion)
{
    return m_pImpl->AsyncList(std::move(tDirectory), std::move(tCompletion));
}

std::size_t FileSessionController::consumer_count(std::string_view sServerId) const noexcept
{
    return m_pImpl->ConsumerCount(sServerId);
}

void FileSessionController::Shutdown() noexcept
{
    if (m_pImpl)
    {
        m_pImpl->Shutdown();
    }
}

} // namespace SLink::app
