#pragma once

#include "core/perf_trace.hpp"
#include "terminal/terminal_session_codec.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace SLink::terminal
{

// 只管理有界字节、编码事件及水位；不持有窗口，不调用模型、网络或绘制。
// 编码快照与入队共用一个锁，防止切换事件越过已收到的数据。
class TerminalOutputQueue final
{
public:
    enum class Kind
    {
        utf8,
        transport,
        encoding_switch
    };
    struct Item
    {
        Kind kind{Kind::utf8};
        TerminalEncoding encoding{TerminalEncoding::Utf8};
        std::string bytes;
        std::size_t offset{};
    };
    struct Snapshot
    {
        TerminalEncoding encoding{};
        std::uint64_t transport_generation{}, output_generation{};
        bool pending{};
    };
    struct Statistics
    {
        std::size_t bytes{}, blocks{}, capacity_bytes{};
    };
    // accepted 只表示接收成功；notify 表示调用方需要承担本轮 UI 唤醒责任。
    struct Admission
    {
        bool accepted{}, notify{};
    };
    static constexpr std::size_t kMaximumBytes = 2U * 1024U * 1024U;
    static constexpr std::size_t kMaximumBlocks = 256;
    static constexpr std::size_t kParseBytes = 1024;
    static constexpr std::size_t kHighWater = 512U * 1024U;
    static constexpr std::size_t kLowWater = 128U * 1024U;

    Admission Push(Kind kind, std::string_view bytes);
    Admission ChangeEncoding(TerminalEncoding encoding, bool enqueue_event = true);
    // 一次最多提取 kParseBytes；字节块可拆分，但编码事件仍保持相对顺序。
    bool Take(Item &item, bool &overflow);
    bool Finish();
    void NotificationFailed() noexcept;
    void Shutdown() noexcept;
    // 注册/解绑只由UI调用；回调在锁外执行，只允许唤醒，不做I/O或重入窗口。
    void SetResumeCallback(std::function<void()> callback);
    [[nodiscard]] bool backpressured() const;
    [[nodiscard]] bool pending() const;
    [[nodiscard]] Statistics statistics() const;
    [[nodiscard]] Snapshot snapshot() const;
    [[nodiscard]] TerminalEncoding encoding() const noexcept;
    // enqueue只复制到输入FIFO，不唤醒、不重入。与输出代次核对保持同一临界区。
    bool TryEnqueueInput(const Snapshot &expected, const std::function<bool()> &enqueue);

private:
    using Resume = std::shared_ptr<const std::function<void()>>;
    struct FlowUpdate
    {
        Resume resume;
        core::PressureSample pressure;
        std::size_t bytes{};
    };
    FlowUpdate UpdatePressure() noexcept;
    static void Publish(const FlowUpdate &update) noexcept;
    static void Notify(const Resume &callback) noexcept;
    mutable std::mutex mutex_;
    std::deque<Item> m_arItems;
    std::atomic<TerminalEncoding> m_tEncoding{TerminalEncoding::Utf8};
    std::size_t m_nBytes{};
    std::uint64_t m_nTransportGeneration{};
    std::uint64_t m_nOutputGeneration{};
    bool m_bOverflow{};
    bool m_bNotificationPending{};
    bool m_bPressure{};
    bool m_tClosed{};
    Resume m_tResume;
    core::PerfPressure m_tPressureTrace;
};

} // namespace SLink::terminal
