#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace SLink::terminal
{

// 有界、线程安全的普通 PTY 输入 FIFO；不参与补全或辅助通道的状态同步。
class TerminalInputQueue final
{
public:
    struct State
    {
        std::size_t bytes{}, items{};
        std::uint64_t activity{}, busy_activity{};
        bool activity_exhausted{};
    };

    explicit TerminalInputQueue(std::size_t limit = 1024 * 1024);
    ~TerminalInputQueue();
    TerminalInputQueue(const TerminalInputQueue &) = delete;
    TerminalInputQueue &operator=(const TerminalInputQueue &) = delete;

    // 空输入成功但不占容量或推进 activity；超限拒绝不改变任何队列状态。
    [[nodiscard]] bool Push(std::string_view bytes, bool invalidates_prompt = false);
    // 用户中断独占一个无分配槽，清除尚未出队的普通输入；重复请求合并，满队列仍可用。
    [[nodiscard]] bool PushInterrupt() noexcept;
    [[nodiscard]] bool PopInterrupt(std::string &output);
    void Clear() noexcept;
    // output 必须为空；先成功复制，再擦除队列副本并出队。调用者负责擦除 output。
    [[nodiscard]] bool Pop(std::string &output);
    [[nodiscard]] State state() const;
    // 以字节为单位（不是项数）；普通输入最多limit，另保留固定1字节中断槽。
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] bool empty() const;

private:
    class Impl;
    std::unique_ptr<Impl> m_pImpl;
};

// 仅跟踪已提交写片中的括号粘贴边界；中断时先结束粘贴，再发送03，防止当作正文。
class TerminalInputPasteState final
{
public:
    void ObserveWrite(std::string_view bytes) noexcept;
    [[nodiscard]] std::string_view InterruptBytes() noexcept;

private:
    unsigned m_nMarkerOffset{};
    bool m_bClosingMarker{};
    bool m_bPasteOpen{};
};

// SSH/CMD共用的输入分片与中断收尾。不执行I/O；调用方确认写入（或稳定复制）后提交。
class TerminalInputDispatch final
{
public:
    ~TerminalInputDispatch();
    TerminalInputDispatch() = default;
    TerminalInputDispatch(const TerminalInputDispatch &) = delete;
    TerminalInputDispatch &operator=(const TerminalInputDispatch &) = delete;
    bool Prepare(TerminalInputQueue &queue);
    [[nodiscard]] std::string_view Next() const noexcept;
    void Commit(std::size_t bytes);
    [[nodiscard]] bool empty() const noexcept;

private:
    std::string m_sPending;
    std::size_t m_nOffset{};
    TerminalInputPasteState m_tPaste;
};

} // namespace SLink::terminal
