// Winsock 异步名称解析：用户取消/超时只结束本次查询，不留下自建后台解析线程。
#include "ssh/async_dns.hpp"

#include <windows.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace SLink::ssh
{
namespace
{

using DnsClock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct TDnsSystemApi
{
    decltype(&GetAddrInfoExW) m_tStart{&GetAddrInfoExW};
    decltype(&GetAddrInfoExCancel) m_tCancel{&GetAddrInfoExCancel};
    decltype(&GetAddrInfoExOverlappedResult) m_tResult{&GetAddrInfoExOverlappedResult};
    decltype(&FreeAddrInfoExW) m_tRelease{&FreeAddrInfoExW};
    decltype(&CreateEventW) create_event{&CreateEventW};
    decltype(&WaitForSingleObject) m_tWait{&WaitForSingleObject};
    decltype(&CloseHandle) m_tClose{&CloseHandle};
    decltype(&Sleep) m_tSleep{&Sleep};
    DnsClock::time_point (*m_pNow)(){[]
                                     {
                                         return DnsClock::now();
                                     }};
};

bool DnsCancelled(const std::function<bool()> &bCancelled) noexcept
{
    if (bCancelled)
    {
        try
        {
            return bCancelled();
        }
        catch (...)
        {
            return true;
        }
    }
    return false;
}

Status DnsFailure()
{
    return {ErrorCode::network_error, L"无法在连接截止时间内解析 SSH 服务器地址。"};
}

Status DnsCancelledStatus()
{
    return {ErrorCode::cancelled, L"SSH 名称解析已取消。"};
}

bool PendingDnsResult(int nResult) noexcept
{
    return nResult == WSA_IO_PENDING || nResult == WSA_IO_INCOMPLETE;
}

struct TDnsQuery
{
    const TDnsSystemApi &m_tApi;
    std::wstring m_sHost, m_tService;
    ADDRINFOEXW m_tHints{};
    PADDRINFOEXW m_tAddresses{};
    OVERLAPPED m_tOverlapped{};
    HANDLE m_hCancelHandle{};
    bool m_bPending{};

    explicit TDnsQuery(const TDnsSystemApi &tSystem) : m_tApi(tSystem)
    {
    }
    TDnsQuery(const TDnsQuery &) = delete;
    TDnsQuery &operator=(const TDnsQuery &) = delete;

    ~TDnsQuery()
    {
        // 官方 API 的取消不等于完成。任何异常分支也要先领取完成，不能提前关闭事件或
        // 释放 ppResult/OVERLAPPED。系统内部旧名称提供者可能继续工作，但已不借用本对象。
        CancelAndReap();
        if (m_tAddresses)
        {
            m_tApi.m_tRelease(m_tAddresses);
        }
        if (m_tOverlapped.hEvent)
        {
            (void)m_tApi.m_tClose(m_tOverlapped.hEvent);
        }
    }

    void CancelAndReap() noexcept
    {
        if (!m_bPending)
        {
            return;
        }
        // 完成与取消可能竞争；WSA_INVALID_HANDLE 不能被当成已释放上下文的证明。
        if (m_tApi.m_tWait(m_tOverlapped.hEvent, 0) != WAIT_OBJECT_0 && m_hCancelHandle)
        {
            (void)m_tApi.m_tCancel(&m_hCancelHandle);
        }
        for (;;)
        {
            const auto tWaited = m_tApi.m_tWait(m_tOverlapped.hEvent, INFINITE);
            const auto tResult = m_tApi.m_tResult(&m_tOverlapped);
            if (!PendingDnsResult(tResult))
            {
                m_bPending = false;
                return;
            }
            // 有效的自有手动事件通常不会失败；即使等待失败，也不能释放仍 pending 的栈。
            if (tWaited != WAIT_OBJECT_0 || PendingDnsResult(tResult))
            {
                m_tApi.m_tSleep(1);
            }
        }
    }
};

Result<std::vector<ResolvedSocketAddress>> ResolveSocketAddressesWithApi(std::string_view sHost,
                                                                         std::uint16_t nPort,
                                                                         DnsClock::time_point tDeadline,
                                                                         const std::function<bool()> &bCancelled,
                                                                         const TDnsSystemApi &tApi)
{
    if (DnsCancelled(bCancelled))
    {
        return DnsCancelledStatus();
    }
    if (sHost.empty() || sHost.size() > 4096 || nPort == 0 ||
        std::any_of(sHost.begin(),
                    sHost.end(),
                    [](unsigned char nCh)
                    {
                        return nCh < 0x20 || nCh == 0x7f;
                    }))
    {
        return Status{ErrorCode::invalid_argument, L"SSH 主机名或端口无效。"};
    }
    if (tApi.m_pNow() >= tDeadline)
    {
        return DnsFailure();
    }
    const auto tHostLength =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sHost.data(), static_cast<int>(sHost.size()), nullptr, 0);
    if (tHostLength <= 0)
    {
        return Status{ErrorCode::invalid_argument, L"SSH 主机名编码无效。"};
    }
    TDnsQuery tQuery(tApi);
    tQuery.m_sHost.resize(static_cast<std::size_t>(tHostLength));
    if (MultiByteToWideChar(CP_UTF8,
                            MB_ERR_INVALID_CHARS,
                            sHost.data(),
                            static_cast<int>(sHost.size()),
                            tQuery.m_sHost.data(),
                            tHostLength) != tHostLength)
    {
        return Status{ErrorCode::invalid_argument, L"SSH 主机名编码无效。"};
    }
    tQuery.m_tService = std::to_wstring(nPort);
    tQuery.m_tHints.ai_family = AF_UNSPEC;
    tQuery.m_tHints.ai_socktype = SOCK_STREAM;
    tQuery.m_tHints.ai_protocol = IPPROTO_TCP;
    tQuery.m_tHints.ai_flags = AI_NUMERICSERV;
    in6_addr tLiteral{};
    if (InetPtonW(AF_INET, tQuery.m_sHost.c_str(), &tLiteral) == 1 ||
        InetPtonW(AF_INET6, tQuery.m_sHost.c_str(), &tLiteral) == 1)
    {
        tQuery.m_tHints.ai_flags |= AI_NUMERICHOST;
    }
    tQuery.m_tOverlapped.hEvent = tApi.create_event(nullptr, TRUE, FALSE, nullptr);
    if (!tQuery.m_tOverlapped.hEvent)
    {
        return DnsFailure();
    }
    // 使用显式 W API。手动 reset 事件与空 completion routine 的组合由 Winsock 支持，
    // 无 APC/回调线程；超时统一由 absolute deadline + Cancel 控制。
    int nResult = tApi.m_tStart(tQuery.m_sHost.c_str(),
                                tQuery.m_tService.c_str(),
                                NS_DNS,
                                nullptr,
                                &tQuery.m_tHints,
                                &tQuery.m_tAddresses,
                                nullptr,
                                &tQuery.m_tOverlapped,
                                nullptr,
                                &tQuery.m_hCancelHandle);
    tQuery.m_bPending = nResult == WSA_IO_PENDING;
    bool bWaitFailed{};
    while (tQuery.m_bPending)
    {
        const bool bStopped = DnsCancelled(bCancelled);
        if (bStopped || tApi.m_pNow() >= tDeadline)
        {
            tQuery.CancelAndReap();
            return bStopped || DnsCancelled(bCancelled) ? DnsCancelledStatus() : DnsFailure();
        }
        const auto tRemaining = std::chrono::ceil<std::chrono::milliseconds>(tDeadline - tApi.m_pNow());
        if (tRemaining <= 0ms)
        {
            tQuery.CancelAndReap();
            return DnsCancelled(bCancelled) ? DnsCancelledStatus() : DnsFailure();
        }
        const auto tWait = static_cast<DWORD>((std::min)(tRemaining.count(), std::int64_t{50}));
        const auto tWaited = tApi.m_tWait(tQuery.m_tOverlapped.hEvent, tWait);
        if (tWaited == WAIT_TIMEOUT)
        {
            continue;
        }
        if (tWaited != WAIT_OBJECT_0)
        {
            bWaitFailed = true;
            tQuery.CancelAndReap();
            break;
        }
        nResult = tApi.m_tResult(&tQuery.m_tOverlapped);
        tQuery.m_bPending = PendingDnsResult(nResult);
        if (tQuery.m_bPending)
        {
            tApi.m_tSleep(1); // 防御异常 provider 的过早事件，不忙轮询。
        }
    }
    if (DnsCancelled(bCancelled))
    {
        return DnsCancelledStatus();
    }
    if (bWaitFailed || tApi.m_pNow() >= tDeadline || nResult != 0)
    {
        return DnsFailure();
    }
    std::vector<ResolvedSocketAddress> arAddresses;
    for (const auto *pItem = tQuery.m_tAddresses; pItem && arAddresses.size() < 64; pItem = pItem->ai_next)
    {
        if (!pItem->ai_addr || pItem->ai_addrlen > sizeof(sockaddr_storage) ||
            (pItem->ai_family != AF_INET && pItem->ai_family != AF_INET6) ||
            pItem->ai_addrlen < (pItem->ai_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6)) ||
            pItem->ai_addr->sa_family != pItem->ai_family)
        {
            continue;
        }
        ResolvedSocketAddress tAddress;
        tAddress.family = pItem->ai_family;
        tAddress.socket_type = pItem->ai_socktype;
        tAddress.protocol = pItem->ai_protocol;
        tAddress.address_length = static_cast<int>(pItem->ai_addrlen);
        std::memcpy(&tAddress.address, pItem->ai_addr, pItem->ai_addrlen);
        arAddresses.push_back(tAddress);
    }
    if (arAddresses.empty())
    {
        return DnsFailure();
    }
    return arAddresses;
}

} // namespace

Result<std::vector<ResolvedSocketAddress>> ResolveSocketAddresses(std::string_view sHost,
                                                                  std::uint16_t nPort,
                                                                  std::chrono::steady_clock::time_point tDeadline,
                                                                  const std::function<bool()> &bCancelled)
{
    return ResolveSocketAddressesWithApi(sHost, nPort, tDeadline, bCancelled, TDnsSystemApi{});
}

} // namespace SLink::ssh
