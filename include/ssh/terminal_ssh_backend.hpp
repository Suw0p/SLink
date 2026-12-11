#pragma once

#include "ssh/session.hpp"
#include "ssh/terminal_io_coordinator.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

namespace SLink::ssh
{

// Actual short-edge adapter for one Session. Construct, attach, Step, Abandon and
// destroy on that Session's Reactor. It owns attached PTYs and auxiliary handles;
// UI receives only coordinator DTOs/events, never these live native objects.
// All Session I/O after setup must pass through the SAME TerminalIoCoordinator.
// In particular, ordinary resize/keepalive wrappers must not bypass its send gate.
class TerminalSshBackend final : public ITerminalIoBackend
{
public:
    [[nodiscard]] static Result<std::unique_ptr<TerminalSshBackend>> Create(std::shared_ptr<SshSession> session);
    ~TerminalSshBackend() override;
    TerminalSshBackend(const TerminalSshBackend &) = delete;
    TerminalSshBackend &operator=(const TerminalSshBackend &) = delete;

    // Takes an already-started PTY without network I/O. Maximum 16 PTY handles.
    // On failure channel stays with the caller; no hidden native destructor runs.
    [[nodiscard]] Status AttachPty(std::uint64_t id, std::unique_ptr<ShellChannel> &channel);
    TerminalIoStep Step(const TerminalIoOperation &operation) override;

    // Required after a coordinator fence, BEFORE its borrowed buffers are freed.
    // This explicitly destroys native state even if outside Session refs remain.
    // On failure NativeClosed stays false; do not release the fenced coordinator
    // or resume ordinary PTY access. Destruction is best-effort, not this proof.
    [[nodiscard]] Status Abandon() override;
    [[nodiscard]] bool NativeClosed() const noexcept override;
    [[nodiscard]] bool fenced() const noexcept;

private:
    class Impl;
    explicit TerminalSshBackend(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_pImpl;
};

// Reactor-only ordinary PTY scheduler. No helper/auxiliary capability is created.
// UI must keep using its own bounded input/latest-resize queue; only its Reactor
// drains that queue into Write/Resize and calls Pump. No method waits or sleeps.
// Owns one backend+coordinator boundary, including exceptional finalization.
class TerminalPtyPump final
{
public:
    using Clock = TerminalIoCoordinator::Clock;
    using TimePoint = TerminalIoCoordinator::TimePoint;
    using Output = std::function<void(std::string_view)>;
    using AuxiliaryEvents = TerminalIoCoordinator::Sink;
    static constexpr std::size_t kMaximumWrite = 64 * 1024;
    static constexpr std::size_t kReadSize = 4096;
    struct InputState
    {
        bool paused{}, prior_write_pending{}, drained{};
    };

    explicit TerminalPtyPump(std::unique_ptr<ITerminalIoBackend> backend,
                             std::chrono::milliseconds native_timeout,
                             TimePoint now = Clock::now());
    ~TerminalPtyPump();
    TerminalPtyPump(const TerminalPtyPump &) = delete;
    TerminalPtyPump &operator=(const TerminalPtyPump &) = delete;

    // At most one logical write. The caller must not enqueue a following chunk
    // until write_pending()==false; coordinator short writes preserve its order.
    [[nodiscard]] Status Write(std::string_view bytes);
    // One active immutable resize plus one replaceable latest desired size.
    [[nodiscard]] Status Resize(std::uint32_t columns, std::uint32_t rows);
    // Reuses this very same coordinator/send gate. Auxiliary requests have a
    // separate 32-ticket/128KiB quota so they cannot consume ordinary PTY slots.
    // Cancel preserves Coordinator's whole-channel retirement/framing contract;
    // a caller must not cancel one partially sent frame then append a new one.
    [[nodiscard]] std::optional<std::uint64_t> EnqueueAuxiliary(TerminalIoRequest request);
    [[nodiscard]] bool Cancel(std::uint64_t auxiliary_ticket);
    [[nodiscard]] TerminalIoCoordinator::Progress
    Pump(TimePoint now, const Output &output, const AuxiliaryEvents &auxiliary_events = {});
    // Stops only NEW admissions. Previously enqueued PTY bytes still drain.
    // drained covers this coordinator, not the caller's external UI input queue;
    // callers must account for their own pre-barrier ingress before accepting A.
    [[nodiscard]] Status SetInputPaused(bool paused);
    // 仅停止新读请求；已提交的native操作仍按原有顺序完成。
    void SetOutputPaused(bool paused);
    [[nodiscard]] InputState input_state() const noexcept;
    [[nodiscard]] bool write_pending() const noexcept;
    [[nodiscard]] bool eof() const noexcept;
    [[nodiscard]] const Status &status() const noexcept;
    // Always abandon before borrowed coordinator buffers are destroyed. A failed
    // final boundary is retained intact by the destructor, never falsely closed.
    [[nodiscard]] Status Close();
    [[nodiscard]] bool NativeClosed() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> m_pImpl;
};

} // namespace SLink::ssh
