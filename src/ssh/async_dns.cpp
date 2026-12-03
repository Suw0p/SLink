// Winsock 异步名称解析：用户取消/超时只结束本次查询，不留下自建后台解析线程。
#include "ssh/async_dns.hpp"

#include <windows.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace SLink::ssh {
namespace {

using DnsClock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct DnsSystemApi {
    decltype(&GetAddrInfoExW) start{&GetAddrInfoExW};
    decltype(&GetAddrInfoExCancel) cancel{&GetAddrInfoExCancel};
    decltype(&GetAddrInfoExOverlappedResult) result{&GetAddrInfoExOverlappedResult};
    decltype(&FreeAddrInfoExW) release{&FreeAddrInfoExW};
    decltype(&CreateEventW) create_event{&CreateEventW};
    decltype(&WaitForSingleObject) wait{&WaitForSingleObject};
    decltype(&CloseHandle) close{&CloseHandle};
    decltype(&Sleep) sleep{&Sleep};
    DnsClock::time_point (*now)(){[] {
        return DnsClock::now();
    }};
};

bool DnsCancelled(const std::function<bool()>& cancelled) noexcept {
    if (cancelled) {
        try {
            return cancelled();
        } catch (...) {
            return true;
        }
    }
    return false;
}

Status DnsFailure() {
    return {ErrorCode::network_error, L"无法在连接截止时间内解析 SSH 服务器地址。"};
}

Status DnsCancelledStatus() {
    return {ErrorCode::cancelled, L"SSH 名称解析已取消。"};
}

bool PendingDnsResult(int result) noexcept {
    return result == WSA_IO_PENDING || result == WSA_IO_INCOMPLETE;
}

struct DnsQuery {
    const DnsSystemApi& api;
    std::wstring host, service;
    ADDRINFOEXW hints{};
    PADDRINFOEXW addresses{};
    OVERLAPPED overlapped{};
    HANDLE cancel_handle{};
    bool pending{};

    explicit DnsQuery(const DnsSystemApi& system) : api(system) {}
    DnsQuery(const DnsQuery&) = delete;
    DnsQuery& operator=(const DnsQuery&) = delete;

    ~DnsQuery() {
        // 官方 API 的取消不等于完成。任何异常分支也要先领取完成，不能提前关闭事件或
        // 释放 ppResult/OVERLAPPED。系统内部旧名称提供者可能继续工作，但已不借用本对象。
        CancelAndReap();
        if (addresses)
            api.release(addresses);
        if (overlapped.hEvent)
            (void)api.close(overlapped.hEvent);
    }

    void CancelAndReap() noexcept {
        if (!pending)
            return;
        // 完成与取消可能竞争；WSA_INVALID_HANDLE 不能被当成已释放上下文的证明。
        if (api.wait(overlapped.hEvent, 0) != WAIT_OBJECT_0 && cancel_handle)
            (void)api.cancel(&cancel_handle);
        for (;;) {
            const auto waited = api.wait(overlapped.hEvent, INFINITE);
            const auto result = api.result(&overlapped);
            if (!PendingDnsResult(result)) {
                pending = false;
                return;
            }
            // 有效的自有手动事件通常不会失败；即使等待失败，也不能释放仍 pending 的栈。
            if (waited != WAIT_OBJECT_0 || PendingDnsResult(result))
                api.sleep(1);
        }
    }
};

Result<std::vector<ResolvedSocketAddress>>
ResolveSocketAddressesWithApi(std::string_view host,
                              std::uint16_t port,
                              DnsClock::time_point deadline,
                              const std::function<bool()>& cancelled,
                              const DnsSystemApi& api) {
    if (DnsCancelled(cancelled))
        return DnsCancelledStatus();
    if (host.empty() || host.size() > 4096 || port == 0 ||
        std::any_of(host.begin(), host.end(), [](unsigned char ch) {
            return ch < 0x20 || ch == 0x7f;
        }))
        return Status{ErrorCode::invalid_argument, L"SSH 主机名或端口无效。"};
    if (api.now() >= deadline)
        return DnsFailure();
    const auto host_length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, host.data(), static_cast<int>(host.size()), nullptr, 0);
    if (host_length <= 0)
        return Status{ErrorCode::invalid_argument, L"SSH 主机名编码无效。"};
    DnsQuery query(api);
    query.host.resize(static_cast<std::size_t>(host_length));
    if (MultiByteToWideChar(CP_UTF8,
                            MB_ERR_INVALID_CHARS,
                            host.data(),
                            static_cast<int>(host.size()),
                            query.host.data(),
                            host_length) != host_length)
        return Status{ErrorCode::invalid_argument, L"SSH 主机名编码无效。"};
    query.service = std::to_wstring(port);
    query.hints.ai_family = AF_UNSPEC;
    query.hints.ai_socktype = SOCK_STREAM;
    query.hints.ai_protocol = IPPROTO_TCP;
    query.hints.ai_flags = AI_NUMERICSERV;
    in6_addr literal{};
    if (InetPtonW(AF_INET, query.host.c_str(), &literal) == 1 ||
        InetPtonW(AF_INET6, query.host.c_str(), &literal) == 1)
        query.hints.ai_flags |= AI_NUMERICHOST;
    query.overlapped.hEvent = api.create_event(nullptr, TRUE, FALSE, nullptr);
    if (!query.overlapped.hEvent)
        return DnsFailure();
    // 使用显式 W API。手动 reset 事件与空 completion routine 的组合由 Winsock 支持，
    // 无 APC/回调线程；超时统一由 absolute deadline + Cancel 控制。
    int result = api.start(query.host.c_str(),
                           query.service.c_str(),
                           NS_DNS,
                           nullptr,
                           &query.hints,
                           &query.addresses,
                           nullptr,
                           &query.overlapped,
                           nullptr,
                           &query.cancel_handle);
    query.pending = result == WSA_IO_PENDING;
    bool wait_failed{};
    while (query.pending) {
        const bool stopped = DnsCancelled(cancelled);
        if (stopped || api.now() >= deadline) {
            query.CancelAndReap();
            return stopped || DnsCancelled(cancelled) ? DnsCancelledStatus() : DnsFailure();
        }
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - api.now());
        if (remaining <= 0ms) {
            query.CancelAndReap();
            return DnsCancelled(cancelled) ? DnsCancelledStatus() : DnsFailure();
        }
        const auto wait = static_cast<DWORD>((std::min)(remaining.count(), std::int64_t{50}));
        const auto waited = api.wait(query.overlapped.hEvent, wait);
        if (waited == WAIT_TIMEOUT)
            continue;
        if (waited != WAIT_OBJECT_0) {
            wait_failed = true;
            query.CancelAndReap();
            break;
        }
        result = api.result(&query.overlapped);
        query.pending = PendingDnsResult(result);
        if (query.pending)
            api.sleep(1); // 防御异常 provider 的过早事件，不忙轮询。
    }
    if (DnsCancelled(cancelled))
        return DnsCancelledStatus();
    if (wait_failed || api.now() >= deadline || result != 0)
        return DnsFailure();
    std::vector<ResolvedSocketAddress> addresses;
    for (const auto* item = query.addresses; item && addresses.size() < 64; item = item->ai_next) {
        if (!item->ai_addr || item->ai_addrlen > sizeof(sockaddr_storage) ||
            (item->ai_family != AF_INET && item->ai_family != AF_INET6) ||
            item->ai_addrlen <
                (item->ai_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6)) ||
            item->ai_addr->sa_family != item->ai_family)
            continue;
        ResolvedSocketAddress address;
        address.family = item->ai_family;
        address.socket_type = item->ai_socktype;
        address.protocol = item->ai_protocol;
        address.address_length = static_cast<int>(item->ai_addrlen);
        std::memcpy(&address.address, item->ai_addr, item->ai_addrlen);
        addresses.push_back(address);
    }
    if (addresses.empty())
        return DnsFailure();
    return addresses;
}

} // namespace

Result<std::vector<ResolvedSocketAddress>>
ResolveSocketAddresses(std::string_view host,
                       std::uint16_t port,
                       std::chrono::steady_clock::time_point deadline,
                       const std::function<bool()>& cancelled) {
    return ResolveSocketAddressesWithApi(host, port, deadline, cancelled, DnsSystemApi{});
}

} // namespace SLink::ssh
