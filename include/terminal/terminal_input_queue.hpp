#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace SLink::terminal {

// 有界、线程安全的普通 PTY 输入 FIFO；不参与补全或辅助通道的状态同步。
class TerminalInputQueue final {
public:
    struct State {
        std::size_t bytes{}, items{};
        std::uint64_t activity{}, busy_activity{};
    };

    explicit TerminalInputQueue(std::size_t limit = 1024 * 1024);
    ~TerminalInputQueue();
    TerminalInputQueue(const TerminalInputQueue&) = delete;
    TerminalInputQueue& operator=(const TerminalInputQueue&) = delete;

    // 空输入成功但不占容量或推进 activity；超限拒绝不改变任何队列状态。
    [[nodiscard]] bool Push(std::string_view bytes, bool invalidates_prompt = false);
    // output 必须为空；先成功复制，再擦除队列副本并出队。调用者负责擦除 output。
    [[nodiscard]] bool Pop(std::string& output);
    [[nodiscard]] State state() const;
    // 与普通终端输入容量一致，以字节为单位（不是队列项数）。
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] bool empty() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace SLink::terminal
