#pragma once

#include "core/status.hpp"
#include "ssh/session.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace SLink::ssh
{

enum class TerminalIoKind
{
    PtyRead,
    PtyWrite,
    AuxiliaryOpen,
    AuxiliaryRead,
    AuxiliaryWrite,
    AuxiliaryClose,
    Resize,
    Keepalive
};

struct TerminalIoRequest
{
    TerminalIoRequest() = default;
    TerminalIoRequest(TerminalIoKind kind,
                      std::uint64_t channel = 0,
                      std::uint64_t user_tag = 0,
                      std::string_view payload = {},
                      std::size_t read_size = 4096,
                      bool stderr_stream = false,
                      std::uint32_t columns = 0,
                      std::uint32_t rows = 0,
                      std::chrono::milliseconds timeout = {});
    TerminalIoRequest(const TerminalIoRequest &other);
    TerminalIoRequest &operator=(const TerminalIoRequest &other);
    TerminalIoRequest(TerminalIoRequest &&other) noexcept;
    TerminalIoRequest &operator=(TerminalIoRequest &&other) noexcept;
    ~TerminalIoRequest();

    TerminalIoKind kind{TerminalIoKind::PtyRead};
    std::uint64_t channel{}; // Nonzero except for session-wide Keepalive.
    std::uint64_t user_tag{};
    std::string payload; // Write bytes, or a generated AuxiliaryOpen command.
    std::size_t read_size{4096};
    bool stderr_stream{};
    std::uint32_t columns{}, rows{};
    std::chrono::milliseconds timeout{}; // Optional logical deadline; idle reads may wait indefinitely.
};

// All spans/parameters are owned by the coordinator and remain at the same
// address and length across a pinned EAGAIN, including across Pump calls.
struct TerminalIoOperation
{
    TerminalIoKind kind;
    std::uint64_t ticket{}, channel{}, user_tag{};
    std::span<const std::byte> input;
    std::span<std::byte> output;
    std::string_view command;
    std::uint32_t columns{}, rows{};
    bool stderr_stream{};
};

enum class TerminalIoStepState
{
    Complete,
    Blocked,
    Yield,
    BusinessFailure,
    NativeFailure
};
struct TerminalIoStep
{
    TerminalIoStepState state{TerminalIoStepState::Complete};
    WaitDirection wait_for{WaitDirection::none};
    std::size_t transferred{};
    bool eof{};
    // BusinessFailure is accepted only for aux operations and only with this
    // explicit proof that the native operation has ended. Other failures fence.
    bool native_operation_finished{};
    // Optional original native error. Only a proven NativeFailure may supply
    // the user-facing cause; malformed/unknown results retain fixed diagnostics.
    Status cause;
};

class ITerminalIoBackend
{
public:
    virtual ~ITerminalIoBackend() = default;
    // One short, nonwaiting edge on the owning Reactor; no callback into Pump.
    // Yield means a multistep open/close advanced but NO native op is pending.
    // Existing blocking resize/keepalive wrappers are NOT suitable adapters.
    // Throws, NativeFailure, malformed results and unknown outcomes all fence.
    virtual TerminalIoStep Step(const TerminalIoOperation &operation) = 0;
    // 运行时 fence 后先作废父 native 会话，再销毁可能仍被借用的请求参数。
    // 纯调度 mock 不必实现；持真实会话的后端必须给出物理关闭证明。
    virtual Status Abandon()
    {
        return {ErrorCode::unsupported, L"后端不支持父会话销毁。"};
    }
    [[nodiscard]] virtual bool NativeClosed() const noexcept
    {
        return false;
    }
};

class TerminalIoCoordinator final
{
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    struct Options
    {
        std::size_t maximum_requests{64};
        std::size_t maximum_queued_bytes{256 * 1024};
        std::size_t maximum_payload_bytes{64 * 1024};
        std::size_t maximum_auxiliary_channels{4};
        std::size_t maximum_calls_per_pump{16};
        std::size_t maximum_bytes_per_pump{64 * 1024};
        std::size_t maximum_chunk_bytes{4096};
        std::chrono::milliseconds native_pending_timeout{3000};
        std::chrono::milliseconds auxiliary_close_timeout{3000};
    };
    enum class EventKind
    {
        Read,
        Completed,
        Cancelled,
        AuxiliaryRetired,
        Fenced
    };
    struct Event
    {
        Event() = default;
        Event(Event &&) noexcept;
        Event &operator=(Event &&) noexcept;
        Event(const Event &) = delete;
        Event &operator=(const Event &) = delete;
        ~Event();
        EventKind kind{EventKind::Fenced};
        TerminalIoKind operation{TerminalIoKind::Keepalive};
        std::uint64_t ticket{}, channel{}, user_tag{};
        std::size_t transferred{};
        bool eof{};
        std::string data;
        Status status;
    };
    struct Progress
    {
        std::size_t calls{}, bytes{}, work_items{};
        // While pinned/retiring, only the exclusive gate owner's wait/deadline
        // is serviceable. Unrelated queued read readiness must not wake a writer.
        WaitDirection wait_for{WaitDirection::none};
        std::optional<TimePoint> next_deadline;
        bool pinned{}, retiring{}, fenced{}, made_progress{}, yielded{};
    };
    using Wake = std::function<void()>;
    using Sink = std::function<void(Event)>;

    TerminalIoCoordinator();
    explicit TerminalIoCoordinator(Options options, Wake wake = {});
    ~TerminalIoCoordinator();
    TerminalIoCoordinator(const TerminalIoCoordinator &) = delete;
    TerminalIoCoordinator &operator=(const TerminalIoCoordinator &) = delete;

    // Multi-producer UI edges: validate/copy/mark only, never invoke the backend.
    // The byte/count bounds include active and pinned requests, not just the deque.
    // Auxiliary identities are bounded for the whole coordinator lifetime;
    // reopening a retired identity requires a new capability/coordinator.
    [[nodiscard]] std::optional<std::uint64_t> Enqueue(TerminalIoRequest request);
    [[nodiscard]] bool Cancel(std::uint64_t ticket);
    [[nodiscard]] bool fenced() const noexcept;
    [[nodiscard]] std::size_t queued_count() const;
    [[nodiscard]] std::size_t queued_bytes() const;

    // Exactly one owning Reactor. Every backend operation sharing a Session
    // (PTY, aux, resize, keepalive) MUST pass here; bypassing it defeats the gate.
    // No sleep/wait/thread. A read-only EAGAIN is deferred until the next Pump;
    // write/unknown read waits and every non-read EAGAIN pin the exact operation.
    // Short writes finish one native edge, then fairly enqueue remaining bytes.
    // Logical writes with the same (kind, channel) retain FIFO ticket order:
    // later writes never interleave bytes with an earlier partial write. Other
    // channels, reads, resize and keepalive remain eligible between short edges.
    // Cancel never retracts sent bytes. ControlChannel remains responsible for
    // whole SLH1 framing/epochs: it must not cancel one queued fragment and then
    // append another frame to a partially emitted frame. Started aux cancellation
    // retires the whole aux channel, not a truncated frame on a reusable stream.
    // A fence retains in-flight buffers: destroy the backend/native Session BEFORE
    // this coordinator after a fence. Destructor performs no native cleanup.
    [[nodiscard]] Progress Pump(ITerminalIoBackend &backend, TimePoint now, const Sink &sink);

private:
    class Impl;
    std::unique_ptr<Impl> m_pImpl;
};

} // namespace SLink::ssh
