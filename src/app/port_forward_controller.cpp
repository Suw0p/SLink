// 独立 TCP 端口代理实现：每条活动规则拥有监听生命周期和连接转发工作，规则身份由
// 监听地址与端口共同确定，不复用终端 SSH 会话。
#include "app/port_forward_controller.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <list>
#include <thread>
#include <unordered_map>
#include <utility>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace SLink::app
{
namespace
{

constexpr std::size_t nKRelayBufferSize = 32U * 1024U;
constexpr std::size_t nKMaximumConnections = 24;
constexpr auto tKConnectTimeout = std::chrono::seconds(10);

struct TWinsockGuard
{
    bool m_bInitialized{};
    TWinsockGuard()
    {
        WSADATA tData{};
        m_bInitialized = WSAStartup(MAKEWORD(2, 2), &tData) == 0;
    }
    ~TWinsockGuard()
    {
        if (m_bInitialized)
        {
            WSACleanup();
        }
    }
};

struct SocketGuard
{
    SOCKET m_hValue{INVALID_SOCKET};
    SocketGuard() = default;
    explicit SocketGuard(SOCKET hSocket) : m_hValue(hSocket)
    {
    }
    SocketGuard(const SocketGuard &) = delete;
    SocketGuard &operator=(const SocketGuard &) = delete;
    SocketGuard(SocketGuard &&tOther) noexcept : m_hValue(std::exchange(tOther.m_hValue, INVALID_SOCKET))
    {
    }
    SocketGuard &operator=(SocketGuard &&tOther) noexcept
    {
        if (this == &tOther)
        {
            return *this;
        }
        if (m_hValue != INVALID_SOCKET)
        {
            closesocket(m_hValue);
        }
        m_hValue = std::exchange(tOther.m_hValue, INVALID_SOCKET);
        return *this;
    }
    ~SocketGuard()
    {
        if (m_hValue != INVALID_SOCKET)
        {
            closesocket(m_hValue);
        }
    }
};

Result<SocketGuard> CreateListener(const TcpForwardSpec &tSpec)
{
    SocketGuard tListener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (tListener.m_hValue == INVALID_SOCKET)
    {
        return Status{ErrorCode::network_error, L"无法创建本机监听套接字。"};
    }
    u_long tNonblocking = 1;
    if (ioctlsocket(tListener.m_hValue, FIONBIO, &tNonblocking) != 0)
    {
        return Status{ErrorCode::network_error, L"无法启用非阻塞本机监听。"};
    }
    sockaddr_in tAddress{};
    tAddress.sin_family = AF_INET;
    tAddress.sin_port = htons(tSpec.local_port);
    if (InetPtonA(AF_INET, tSpec.bind_address.c_str(), &tAddress.sin_addr) != 1)
    {
        return Status{ErrorCode::invalid_argument, L"本机监听地址无效。"};
    }
    if (bind(tListener.m_hValue, reinterpret_cast<const sockaddr *>(&tAddress), sizeof(tAddress)) != 0 ||
        listen(tListener.m_hValue, SOMAXCONN) != 0)
    {
        return Status{ErrorCode::network_error, L"本机监听地址不可用，端口可能已被占用。"};
    }
    return std::move(tListener);
}

Result<SocketGuard> ConnectTarget(const TcpForwardSpec &tSpec, bool &bConnecting)
{
    SocketGuard tTarget(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (tTarget.m_hValue == INVALID_SOCKET)
    {
        return Status{ErrorCode::network_error, L"无法创建目标连接套接字。"};
    }
    u_long tNonblocking = 1;
    if (ioctlsocket(tTarget.m_hValue, FIONBIO, &tNonblocking) != 0)
    {
        return Status{ErrorCode::network_error, L"无法启用非阻塞目标连接。"};
    }
    sockaddr_in tAddress{};
    tAddress.sin_family = AF_INET;
    tAddress.sin_port = htons(tSpec.target_port);
    if (InetPtonA(AF_INET, tSpec.target_address.c_str(), &tAddress.sin_addr) != 1)
    {
        return Status{ErrorCode::invalid_argument, L"目标服务器 IP 无效。"};
    }
    const int nResult = connect(tTarget.m_hValue, reinterpret_cast<const sockaddr *>(&tAddress), sizeof(tAddress));
    if (nResult == 0)
    {
        bConnecting = false;
        return std::move(tTarget);
    }
    const int nError = WSAGetLastError();
    if (nError != WSAEWOULDBLOCK && nError != WSAEINPROGRESS && nError != WSAEINVAL)
    {
        return Status{ErrorCode::network_error, L"无法连接目标服务器。"};
    }
    bConnecting = true;
    return std::move(tTarget);
}

struct TRelayConnection
{
    SocketGuard m_tClient;
    SocketGuard m_tTarget;
    std::array<std::byte, nKRelayBufferSize> m_arClientToTarget{};
    std::size_t m_nClientToTargetBegin{};
    std::size_t m_nClientToTargetEnd{};
    std::array<std::byte, nKRelayBufferSize> m_arTargetToClient{};
    std::size_t m_nTargetToClientBegin{};
    std::size_t m_nTargetToClientEnd{};
    std::chrono::steady_clock::time_point m_tConnectDeadline;
    bool m_bConnecting{};
    bool m_bClientReadClosed{};
    bool m_bTargetReadClosed{};
    bool m_bClientWriteClosed{};
    bool m_bTargetWriteClosed{};
    bool m_bFailed{};

    TRelayConnection(SocketGuard tAccepted, SocketGuard tDestination, bool bConnectionPending)
        : m_tClient(std::move(tAccepted)), m_tTarget(std::move(tDestination)),
          m_tConnectDeadline(std::chrono::steady_clock::now() + tKConnectTimeout), m_bConnecting(bConnectionPending)
    {
    }
};

Status RunProxy(const TcpForwardSpec &tSpec, std::stop_token tStop, const std::function<void()> &tListening)
{
    TWinsockGuard tWinsock;
    if (!tWinsock.m_bInitialized)
    {
        return {ErrorCode::network_error, L"Windows Socket 初始化失败。"};
    }
    auto tListenerResult = CreateListener(tSpec);
    if (!tListenerResult)
    {
        return tListenerResult.status();
    }
    SocketGuard tListener = std::move(tListenerResult).value();
    if (tListening)
    {
        tListening();
    }

    std::list<TRelayConnection> arConnections;
    while (!tStop.stop_requested())
    {
        fd_set tReads;
        fd_set tWrites;
        fd_set tErrors;
        FD_ZERO(&tReads);
        FD_ZERO(&tWrites);
        FD_ZERO(&tErrors);
        // 满额时不再订阅监听读事件；待有连接释放后再接受积压连接，避免 select 空转。
        if (arConnections.size() < nKMaximumConnections)
        {
            FD_SET(tListener.m_hValue, &tReads);
        }

        for (auto &tConnection : arConnections)
        {
            if (tConnection.m_bConnecting)
            {
                FD_SET(tConnection.m_tTarget.m_hValue, &tWrites);
                FD_SET(tConnection.m_tTarget.m_hValue, &tErrors);
                continue;
            }
            if (!tConnection.m_bClientReadClosed &&
                tConnection.m_nClientToTargetBegin == tConnection.m_nClientToTargetEnd)
            {
                FD_SET(tConnection.m_tClient.m_hValue, &tReads);
            }
            if (!tConnection.m_bTargetReadClosed &&
                tConnection.m_nTargetToClientBegin == tConnection.m_nTargetToClientEnd)
            {
                FD_SET(tConnection.m_tTarget.m_hValue, &tReads);
            }
            if (tConnection.m_nClientToTargetBegin < tConnection.m_nClientToTargetEnd)
            {
                FD_SET(tConnection.m_tTarget.m_hValue, &tWrites);
            }
            if (tConnection.m_nTargetToClientBegin < tConnection.m_nTargetToClientEnd)
            {
                FD_SET(tConnection.m_tClient.m_hValue, &tWrites);
            }
            FD_SET(tConnection.m_tClient.m_hValue, &tErrors);
            FD_SET(tConnection.m_tTarget.m_hValue, &tErrors);
        }

        timeval tTimeout{0, 50'000};
        const int nSelected = select(0, &tReads, &tWrites, &tErrors, &tTimeout);
        if (nSelected == SOCKET_ERROR)
        {
            return {ErrorCode::network_error, L"端口代理的 socket 轮询失败。"};
        }

        if (FD_ISSET(tListener.m_hValue, &tReads))
        {
            while (arConnections.size() < nKMaximumConnections)
            {
                SocketGuard tAccepted(accept(tListener.m_hValue, nullptr, nullptr));
                if (tAccepted.m_hValue == INVALID_SOCKET)
                {
                    break;
                }
                u_long tNonblocking = 1;
                if (ioctlsocket(tAccepted.m_hValue, FIONBIO, &tNonblocking) != 0)
                {
                    continue;
                }
                bool bConnecting = false;
                auto tTarget = ConnectTarget(tSpec, bConnecting);
                if (!tTarget)
                {
                    continue;
                }
                arConnections.emplace_back(std::move(tAccepted), std::move(tTarget).value(), bConnecting);
            }
        }

        const auto tNow = std::chrono::steady_clock::now();
        for (auto &tConnection : arConnections)
        {
            if (FD_ISSET(tConnection.m_tClient.m_hValue, &tErrors) ||
                FD_ISSET(tConnection.m_tTarget.m_hValue, &tErrors))
            {
                tConnection.m_bFailed = true;
                continue;
            }
            if (tConnection.m_bConnecting)
            {
                if (tNow >= tConnection.m_tConnectDeadline)
                {
                    tConnection.m_bFailed = true;
                    continue;
                }
                if (!FD_ISSET(tConnection.m_tTarget.m_hValue, &tWrites))
                {
                    continue;
                }
                int nSocketError = 0;
                int length = sizeof(nSocketError);
                if (getsockopt(tConnection.m_tTarget.m_hValue,
                               SOL_SOCKET,
                               SO_ERROR,
                               reinterpret_cast<char *>(&nSocketError),
                               &length) != 0 ||
                    nSocketError != 0)
                {
                    tConnection.m_bFailed = true;
                    continue;
                }
                tConnection.m_bConnecting = false;
            }

            if (FD_ISSET(tConnection.m_tClient.m_hValue, &tReads))
            {
                const int nReceived = recv(tConnection.m_tClient.m_hValue,
                                           reinterpret_cast<char *>(tConnection.m_arClientToTarget.data()),
                                           static_cast<int>(tConnection.m_arClientToTarget.size()),
                                           0);
                if (nReceived > 0)
                {
                    tConnection.m_nClientToTargetBegin = 0;
                    tConnection.m_nClientToTargetEnd = static_cast<std::size_t>(nReceived);
                }
                else if (nReceived == 0)
                {
                    tConnection.m_bClientReadClosed = true;
                }
                else if (WSAGetLastError() != WSAEWOULDBLOCK)
                {
                    tConnection.m_bFailed = true;
                }
            }
            if (FD_ISSET(tConnection.m_tTarget.m_hValue, &tReads))
            {
                const int nReceived = recv(tConnection.m_tTarget.m_hValue,
                                           reinterpret_cast<char *>(tConnection.m_arTargetToClient.data()),
                                           static_cast<int>(tConnection.m_arTargetToClient.size()),
                                           0);
                if (nReceived > 0)
                {
                    tConnection.m_nTargetToClientBegin = 0;
                    tConnection.m_nTargetToClientEnd = static_cast<std::size_t>(nReceived);
                }
                else if (nReceived == 0)
                {
                    tConnection.m_bTargetReadClosed = true;
                }
                else if (WSAGetLastError() != WSAEWOULDBLOCK)
                {
                    tConnection.m_bFailed = true;
                }
            }
            if (FD_ISSET(tConnection.m_tTarget.m_hValue, &tWrites) &&
                tConnection.m_nClientToTargetBegin < tConnection.m_nClientToTargetEnd)
            {
                const int nSent =
                    send(tConnection.m_tTarget.m_hValue,
                         reinterpret_cast<const char *>(tConnection.m_arClientToTarget.data() +
                                                        tConnection.m_nClientToTargetBegin),
                         static_cast<int>(tConnection.m_nClientToTargetEnd - tConnection.m_nClientToTargetBegin),
                         0);
                if (nSent > 0)
                {
                    tConnection.m_nClientToTargetBegin += static_cast<std::size_t>(nSent);
                }
                else if (nSent < 0 && WSAGetLastError() != WSAEWOULDBLOCK)
                {
                    tConnection.m_bFailed = true;
                }
            }
            if (FD_ISSET(tConnection.m_tClient.m_hValue, &tWrites) &&
                tConnection.m_nTargetToClientBegin < tConnection.m_nTargetToClientEnd)
            {
                const int nSent =
                    send(tConnection.m_tClient.m_hValue,
                         reinterpret_cast<const char *>(tConnection.m_arTargetToClient.data() +
                                                        tConnection.m_nTargetToClientBegin),
                         static_cast<int>(tConnection.m_nTargetToClientEnd - tConnection.m_nTargetToClientBegin),
                         0);
                if (nSent > 0)
                {
                    tConnection.m_nTargetToClientBegin += static_cast<std::size_t>(nSent);
                }
                else if (nSent < 0 && WSAGetLastError() != WSAEWOULDBLOCK)
                {
                    tConnection.m_bFailed = true;
                }
            }

            if (tConnection.m_bClientReadClosed &&
                tConnection.m_nClientToTargetBegin == tConnection.m_nClientToTargetEnd &&
                !tConnection.m_bTargetWriteClosed)
            {
                shutdown(tConnection.m_tTarget.m_hValue, SD_SEND);
                tConnection.m_bTargetWriteClosed = true;
            }
            if (tConnection.m_bTargetReadClosed &&
                tConnection.m_nTargetToClientBegin == tConnection.m_nTargetToClientEnd &&
                !tConnection.m_bClientWriteClosed)
            {
                shutdown(tConnection.m_tClient.m_hValue, SD_SEND);
                tConnection.m_bClientWriteClosed = true;
            }
        }
        arConnections.remove_if(
            [](const TRelayConnection &tConnection)
            {
                const bool bDrained = tConnection.m_nClientToTargetBegin == tConnection.m_nClientToTargetEnd &&
                                      tConnection.m_nTargetToClientBegin == tConnection.m_nTargetToClientEnd;
                return tConnection.m_bFailed ||
                       (bDrained && tConnection.m_bClientReadClosed && tConnection.m_bTargetReadClosed);
            });
    }
    return {ErrorCode::cancelled, L"端口转发已停止。"};
}

} // namespace

struct PortForwardController::Impl
{
    struct Job
    {
        TcpForwardSpec m_tSpec;
        std::jthread m_tWorker;
    };

    std::shared_ptr<ssh::IUiDispatcher> m_pDispatcher;
    std::unordered_map<std::uint16_t, std::unique_ptr<Job>> m_arJobs;

    void Post(UpdateCallback tCallback, PortForwardUpdate tUpdate) const
    {
        if (!m_pDispatcher || !tCallback)
        {
            return;
        }
        m_pDispatcher->post(
            [tCallback = std::move(tCallback), tUpdate = std::move(tUpdate)]() mutable
            {
                tCallback(std::move(tUpdate));
            });
    }

    void Stop(std::uint16_t nPort)
    {
        const auto tFound = m_arJobs.find(nPort);
        if (tFound == m_arJobs.end())
        {
            return;
        }
        tFound->second->m_tWorker.request_stop();
        m_arJobs.erase(tFound); // jthread joins before the job is destroyed.
    }

    void Shutdown() noexcept
    {
        while (!m_arJobs.empty())
        {
            Stop(m_arJobs.begin()->first);
        }
    }
};

PortForwardController::PortForwardController(std::shared_ptr<ssh::IUiDispatcher> pUiDispatcher)
    : m_pImpl(std::make_unique<Impl>())
{
    m_pImpl->m_pDispatcher = std::move(pUiDispatcher);
}

PortForwardController::~PortForwardController()
{
    Shutdown();
}

void PortForwardController::Start(TcpForwardSpec tSpec, UpdateCallback tCallback)
{
    if (tSpec.local_port == 0 || tSpec.target_port == 0 || tSpec.bind_address.empty() || tSpec.target_address.empty() ||
        !tCallback)
    {
        return;
    }
    m_pImpl->Stop(tSpec.local_port);
    tCallback({tSpec, PortForwardState::starting, L"正在启动本机监听..."});

    auto tJob = std::make_unique<Impl::Job>();
    tJob->m_tSpec = tSpec;
    auto *pState = m_pImpl.get();
    tJob->m_tWorker = std::jthread(
        [pState, tSpec, tCallback](std::stop_token tStop) mutable
        {
            const auto tListening = [pState, tSpec, tCallback]
            {
                pState->Post(tCallback,
                             {tSpec,
                              PortForwardState::running,
                              L"SLink.exe (PID " + std::to_wstring(GetCurrentProcessId()) + L")"});
            };
            const Status tResult = RunProxy(tSpec, tStop, tListening);
            if (tResult.code() == ErrorCode::cancelled)
            {
                pState->Post(tCallback, {tSpec, PortForwardState::stopped, {}});
            }
            else if (!tResult)
            {
                pState->Post(tCallback, {tSpec, PortForwardState::failed, tResult.message()});
            }
        });
    m_pImpl->m_arJobs.emplace(tSpec.local_port, std::move(tJob));
}

void PortForwardController::Stop(std::uint16_t nLocalPort)
{
    m_pImpl->Stop(nLocalPort);
}

void PortForwardController::Shutdown() noexcept
{
    if (m_pImpl)
    {
        m_pImpl->Shutdown();
    }
}

} // namespace SLink::app
