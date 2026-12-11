#pragma once

#include "core/status.hpp"

#include <winsock2.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

namespace SLink::ssh
{

// 复制后的地址不再借用 Winsock 解析结果；异步查询完成并释放后仍可安全用于连接。
struct ResolvedSocketAddress
{
    int family{};
    int socket_type{};
    int protocol{};
    sockaddr_storage address{};
    int address_length{};

    [[nodiscard]] const sockaddr *native_address() const noexcept
    {
        return reinterpret_cast<const sockaddr *>(&address);
    }
};

// 调用方须已初始化 Winsock。使用 Windows 异步 DNS，无 detached 解析线程。
// deadline 为本轮 DNS/TCP 共用的绝对截止；取消后仍领取完成通知，再释放 OVERLAPPED、
// 输入和系统结果，避免系统解析晚回调触碰已经销毁的栈。取消谓词抛出也按取消处理。
[[nodiscard]] Result<std::vector<ResolvedSocketAddress>>
ResolveSocketAddresses(std::string_view host,
                       std::uint16_t port,
                       std::chrono::steady_clock::time_point deadline,
                       const std::function<bool()> &cancelled = {});

} // namespace SLink::ssh
