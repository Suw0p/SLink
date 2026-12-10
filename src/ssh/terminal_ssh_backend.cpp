#include "ssh/terminal_ssh_backend.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace SLink::ssh {
namespace {
void Wipe(std::string& text) noexcept {
    volatile char* at = text.data();
    for (std::size_t n = 0; n < text.size(); ++n)
        at[n] = 0;
    text.clear();
}
bool Read(TerminalIoKind kind) {
    return kind == TerminalIoKind::PtyRead || kind == TerminalIoKind::AuxiliaryRead;
}
TerminalIoStep NativeFailure(Status cause = {}) {
    TerminalIoStep result{TerminalIoStepState::NativeFailure};
    result.cause = std::move(cause);
    return result;
}
TerminalIoStep Rejected() {
    return {TerminalIoStepState::BusinessFailure, WaitDirection::none, 0, false, true};
}
} // namespace

class TerminalSshBackend::Impl {
public:
    explicit Impl(std::shared_ptr<SshSession> value)
        : session(std::move(value)), owner(std::this_thread::get_id()) {}
    struct Auxiliary {
        std::unique_ptr<AuxiliaryChannel> channel;
        bool rejected{}, closed{};
    };
    struct Pending {
        TerminalIoOperation view;
        std::string input, command;
        explicit Pending(const TerminalIoOperation& operation) : view(operation) {
            try {
                if (!operation.input.empty())
                    input.assign(reinterpret_cast<const char*>(operation.input.data()),
                                 operation.input.size());
                command.assign(operation.command);
            } catch (...) {
                Wipe(input);
                Wipe(command);
                throw;
            }
        }
        ~Pending() {
            Wipe(input);
            Wipe(command);
        }
        bool Matches(const TerminalIoOperation& other) const {
            return view.kind == other.kind && view.ticket == other.ticket &&
                   view.channel == other.channel && view.user_tag == other.user_tag &&
                   view.input.data() == other.input.data() &&
                   view.input.size() == other.input.size() &&
                   view.output.data() == other.output.data() &&
                   view.output.size() == other.output.size() &&
                   view.command.data() == other.command.data() &&
                   view.command.size() == other.command.size() && view.columns == other.columns &&
                   view.rows == other.rows && view.stderr_stream == other.stderr_stream &&
                   (other.input.empty()
                        ? input.empty()
                        : std::equal(
                              other.input.begin(),
                              other.input.end(),
                              reinterpret_cast<const std::byte*>(input.data()),
                              reinterpret_cast<const std::byte*>(input.data() + input.size()))) &&
                   other.command == command;
        }
    };
    std::shared_ptr<SshSession> session;
    std::thread::id owner;
    std::map<std::uint64_t, std::unique_ptr<ShellChannel>> ptys;
    std::map<std::uint64_t, Auxiliary> auxiliaries;
    std::unique_ptr<Pending> pending;
    bool fenced{};

    bool Owner() const {
        return owner == std::this_thread::get_id() && session->is_owner_thread();
    }
    TerminalIoStep Fail(Status cause = {}) {
        fenced = true;
        return NativeFailure(std::move(cause));
    }
    TerminalIoStep Advance(const Result<AsyncProgress>& result, bool native_busy = true) {
        if (!result)
            return NativeFailure(result.status());
        if (result.value().state == AsyncState::complete)
            return {};
        return {native_busy ? TerminalIoStepState::Blocked : TerminalIoStepState::Yield,
                native_busy ? result.value().wait_for : WaitDirection::none};
    }
    TerminalIoStep Io(const Result<ChannelIo>& result, bool reading) {
        if (!result)
            return NativeFailure(result.status());
        const auto value = result.value();
        if (value.transferred || value.eof)
            return {
                TerminalIoStepState::Complete, WaitDirection::none, value.transferred, value.eof};
        if (value.would_block == WaitDirection::none)
            return NativeFailure();
        (void)reading;
        return {TerminalIoStepState::Blocked, value.would_block};
    }
    TerminalIoStep Dispatch(const TerminalIoOperation& operation) {
        using Kind = TerminalIoKind;
        const auto pty = ptys.find(operation.channel);
        switch (operation.kind) {
        case Kind::PtyRead:
            if (pty == ptys.end() || operation.output.empty())
                return NativeFailure();
            return Io(pty->second->read(operation.output, operation.stderr_stream), true);
        case Kind::PtyWrite:
            if (pty == ptys.end() || operation.input.empty())
                return NativeFailure();
            return Io(pty->second->write(operation.input), false);
        case Kind::Resize:
            if (pty == ptys.end())
                return NativeFailure();
            return Advance(pty->second->advance_resize_pty(operation.columns, operation.rows));
        case Kind::Keepalive:
            if (operation.channel != 0)
                return NativeFailure();
            return Advance(session->advance_keepalive());
        case Kind::AuxiliaryOpen: {
            auto found = auxiliaries.find(operation.channel);
            if (found == auxiliaries.end()) {
                if (auxiliaries.size() >= 16)
                    return NativeFailure(); // Coordinator's bounded identity ceiling.
                found = auxiliaries.emplace(operation.channel, Auxiliary{}).first;
                auto created = session->create_auxiliary_channel(std::string(operation.command));
                if (!created) {
                    if (created.status().code() == ErrorCode::invalid_argument ||
                        created.status().code() == ErrorCode::conflict) {
                        found->second.rejected = true;
                        return Rejected();
                    }
                    return NativeFailure();
                }
                found->second.channel = std::move(created).value();
            }
            auto& value = found->second;
            if (value.closed || value.rejected || !value.channel)
                return NativeFailure();
            const auto progress = value.channel->advance_open();
            if (!progress && value.channel->rejected() && !value.channel->busy()) {
                value.rejected = true;
                return Rejected(); // Explicit completed open/exec denial, never a mapped generic
                                   // error.
            }
            return Advance(progress, value.channel->busy());
        }
        case Kind::AuxiliaryRead:
        case Kind::AuxiliaryWrite: {
            const auto found = auxiliaries.find(operation.channel);
            if (found == auxiliaries.end() || !found->second.channel || found->second.closed ||
                found->second.rejected)
                return NativeFailure();
            if (operation.kind == Kind::AuxiliaryRead) {
                if (operation.output.empty())
                    return NativeFailure();
                return Io(found->second.channel->read(operation.output, operation.stderr_stream),
                          true);
            }
            if (operation.input.empty())
                return NativeFailure();
            return Io(found->second.channel->write(operation.input), false);
        }
        case Kind::AuxiliaryClose: {
            const auto found = auxiliaries.find(operation.channel);
            if (found == auxiliaries.end())
                return NativeFailure();
            auto& value = found->second;
            if (value.closed)
                return {};
            if (!value.channel) {
                if (!value.rejected)
                    return NativeFailure();
                value.closed = true;
                return {}; // Rejected pure create: there never was a raw native channel.
            }
            if (const auto status = value.channel->request_close(); !status)
                return NativeFailure(status);
            const auto progress = value.channel->advance_close();
            if (progress && progress.value().state == AsyncState::complete) {
                if (!value.channel->closed() || value.channel->busy())
                    return NativeFailure();
                value.closed = true;
                value.channel.reset(); // Raw was actually freed before wrapper disposal.
                return {};
            }
            return Advance(progress, value.channel->busy());
        }
        }
        return NativeFailure();
    }
};

TerminalSshBackend::TerminalSshBackend(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Result<std::unique_ptr<TerminalSshBackend>>
TerminalSshBackend::Create(std::shared_ptr<SshSession> session) {
    if (!session || !session->is_owner_thread() || !session->authenticated() ||
        session->native_closed())
        return Status{ErrorCode::invalid_argument,
                      L"Terminal SSH backend requires a live owner-thread Session."};
    return std::unique_ptr<TerminalSshBackend>(
        new TerminalSshBackend(std::make_unique<Impl>(std::move(session))));
}
TerminalSshBackend::~TerminalSshBackend() {
    // Correct Runtime ownership calls this on its Reactor. Session's own guards
    // refuse off-owner native cleanup rather than entering libssh2 from the UI.
    try {
        (void)Abandon();
    } catch (...) {}
}
Status TerminalSshBackend::AttachPty(std::uint64_t id, std::unique_ptr<ShellChannel>& channel) {
    if (!impl_->Owner() || impl_->fenced || impl_->session->native_closed() || !id || !channel ||
        !channel->belongs_to(*impl_->session) || impl_->ptys.size() >= 16 ||
        impl_->ptys.contains(id))
        return {ErrorCode::invalid_argument, L"Invalid owner or duplicate terminal SSH channel."};
    const auto inserted = impl_->ptys.try_emplace(id);
    inserted.first->second = std::move(channel);
    return Status::ok();
}
TerminalIoStep TerminalSshBackend::Step(const TerminalIoOperation& operation) {
    if (!impl_->Owner() || impl_->fenced || !impl_->session->authenticated() ||
        impl_->session->native_closed() || !operation.ticket)
        return impl_->Fail();
    if (impl_->pending && !impl_->pending->Matches(operation))
        return impl_->Fail();
    std::unique_ptr<Impl::Pending> candidate;
    TerminalIoStep result;
    try {
        if (!impl_->pending)
            candidate = std::make_unique<Impl::Pending>(operation);
        result = impl_->Dispatch(operation);
    } catch (...) {
        if (candidate)
            impl_->pending = std::move(candidate);
        impl_->fenced = true;
        throw; // Coordinator fences and retains its original operation buffers.
    }
    if (result.state == TerminalIoStepState::NativeFailure) {
        if (candidate)
            impl_->pending = std::move(candidate);
        return impl_->Fail(std::move(result.cause));
    }
    if (result.state == TerminalIoStepState::Blocked &&
        !(Read(operation.kind) && result.wait_for == WaitDirection::read)) {
        if (candidate)
            impl_->pending = std::move(candidate);
    } else {
        impl_->pending.reset();
    }
    return result;
}
Status TerminalSshBackend::Abandon() {
    if (!impl_->Owner())
        return {ErrorCode::invalid_argument,
                L"SSH backend finalization requires its owner thread."};
    impl_->fenced = true;
    const auto status = impl_->session->abandon();
    if (!status || !impl_->session->native_closed())
        return status ? Status{ErrorCode::protocol_error,
                               L"SSH backend native close was not confirmed."}
                      : status;
    impl_->pending.reset();
    impl_->auxiliaries.clear();
    impl_->ptys.clear();
    return Status::ok();
}
bool TerminalSshBackend::NativeClosed() const noexcept {
    return impl_->session->native_closed();
}
bool TerminalSshBackend::fenced() const noexcept {
    return impl_->fenced;
}

class TerminalPtyPump::Impl {
public:
    static constexpr auto kKeepaliveInterval = std::chrono::seconds(60);
    static TerminalIoCoordinator::Options Options(std::chrono::milliseconds timeout) {
        TerminalIoCoordinator::Options options;
        options.maximum_requests = 64; // Aux quota leaves 5 ordinary PTY slots.
        options.maximum_chunk_bytes = kMaximumWrite;
        options.native_pending_timeout = std::clamp(
            timeout,
            std::chrono::milliseconds(1),
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::minutes(1)));
        return options;
    }
    static TimePoint Later(TimePoint now) {
        return now > TimePoint::max() - kKeepaliveInterval ? TimePoint::max()
                                                           : now + kKeepaliveInterval;
    }
    Impl(std::unique_ptr<ITerminalIoBackend> value,
         std::chrono::milliseconds timeout,
         TimePoint now)
        : coordinator(Options(timeout)), backend(std::move(value)), next_keepalive(Later(now)) {
        if (!backend)
            throw std::invalid_argument("PTY pump requires an SSH backend");
    }
    // Reverse member destruction is intentional: a successfully finalized
    // backend is disposed before the coordinator's formerly borrowed buffers.
    TerminalIoCoordinator coordinator;
    std::unique_ptr<ITerminalIoBackend> backend;
    const std::thread::id owner{std::this_thread::get_id()};
    std::array<std::uint64_t, 2> reads{};
    std::array<bool, 2> read_eof{};
    struct AuxiliaryTicket {
        std::uint64_t ticket{};
        std::size_t charge{};
    };
    std::array<AuxiliaryTicket, 32> auxiliary;
    std::size_t auxiliary_bytes{};
    std::uint64_t write{}, resize{}, keepalive{};
    std::size_t write_size{};
    std::optional<std::pair<std::uint32_t, std::uint32_t>> desired_resize;
    TimePoint next_keepalive;
    Status failure;
    bool stopped{}, useful_progress{}, input_paused{};
    bool output_paused{};

    bool Owner() const noexcept {
        return owner == std::this_thread::get_id();
    }
    static Status Rejected() {
        return {ErrorCode::protocol_error, L"Terminal I/O queue rejected a bounded PTY request."};
    }
    void Add(TerminalIoRequest request, std::uint64_t& ticket) {
        const auto accepted = coordinator.Enqueue(std::move(request));
        if (!accepted)
            throw std::runtime_error("PTY scheduling queue rejected a bounded request");
        ticket = *accepted;
    }
    void Schedule(TimePoint now) {
        for (std::size_t stream = 0; stream < reads.size(); ++stream) {
            if (output_paused)
                break;
            if (reads[stream] || read_eof[stream])
                continue;
            Add({TerminalIoKind::PtyRead, 1, stream + 1, {}, kReadSize, stream != 0},
                reads[stream]);
        }
        if (!resize && desired_resize) {
            const auto [columns, rows] = *desired_resize;
            Add({TerminalIoKind::Resize, 1, 0, {}, kReadSize, false, columns, rows}, resize);
            desired_resize.reset();
        }
        if (!keepalive && now >= next_keepalive)
            Add({TerminalIoKind::Keepalive}, keepalive);
    }
    static bool Auxiliary(TerminalIoKind kind) noexcept {
        return kind == TerminalIoKind::AuxiliaryOpen || kind == TerminalIoKind::AuxiliaryRead ||
               kind == TerminalIoKind::AuxiliaryWrite || kind == TerminalIoKind::AuxiliaryClose;
    }
    void Receive(TerminalIoCoordinator::Event event,
                 TimePoint now,
                 const Output& output,
                 const AuxiliaryEvents& auxiliary_events) {
        using EventKind = TerminalIoCoordinator::EventKind;
        if (event.kind == EventKind::Fenced) {
            if (failure)
                failure = event.status ? Status{ErrorCode::protocol_error,
                                                L"Terminal I/O lost its native operation boundary."}
                                       : event.status;
            if (auxiliary_events)
                auxiliary_events(std::move(event));
            return;
        }
        if (Auxiliary(event.operation)) {
            const auto found = std::ranges::find(auxiliary, event.ticket, &AuxiliaryTicket::ticket);
            if (found == auxiliary.end())
                throw std::logic_error("Auxiliary PTY-pump ticket mismatch");
            const bool terminal = event.kind != EventKind::Read || !event.eof;
            useful_progress = true;
            if (auxiliary_events)
                auxiliary_events(std::move(event));
            // Keep the charge during the callback: reentrant admissions cannot
            // reuse buffers that Coordinator releases only after Emit returns.
            if (terminal) {
                auxiliary_bytes -= found->charge;
                *found = {};
            }
            return;
        }
        if (event.kind == EventKind::Read && event.operation == TerminalIoKind::PtyRead &&
            event.user_tag >= 1 && event.user_tag <= reads.size()) {
            const auto stream = static_cast<std::size_t>(event.user_tag - 1);
            if (reads[stream] != event.ticket)
                throw std::logic_error("PTY read ticket mismatch");
            if (!event.data.empty() && output)
                output(event.data); // Drain bytes before EOF.
            reads[stream] = 0;
            read_eof[stream] = event.eof;
            useful_progress = useful_progress || !event.data.empty() || event.eof;
            return;
        }
        if (event.kind != EventKind::Completed)
            throw std::logic_error("Unexpected PTY I/O event");
        if (event.operation == TerminalIoKind::PtyWrite && event.ticket == write) {
            if (event.transferred != write_size)
                throw std::logic_error("Incomplete PTY write ticket");
            write = 0;
            write_size = 0;
        } else if (event.operation == TerminalIoKind::Resize && event.ticket == resize) {
            resize = 0;
        } else if (event.operation == TerminalIoKind::Keepalive && event.ticket == keepalive) {
            keepalive = 0;
            next_keepalive = Later(now);
        } else {
            throw std::logic_error("PTY completion ticket mismatch");
        }
        useful_progress = true;
    }
};

TerminalPtyPump::TerminalPtyPump(std::unique_ptr<ITerminalIoBackend> backend,
                                 std::chrono::milliseconds timeout,
                                 TimePoint now)
    : impl_(std::make_unique<Impl>(std::move(backend), timeout, now)) {}
TerminalPtyPump::~TerminalPtyPump() {
    try {
        (void)Close();
    } catch (...) {}
    if (!NativeClosed()) {
        // An invariant failure must not turn into a dangling native borrow.
        // Retain the entire disconnected boundary, not just its shared Session.
        // The real Session reports a fixed finalization diagnostic; no retry,
        // cross-thread native call, terminate, or false close proof is allowed.
        (void)impl_.release();
    }
}
Status TerminalPtyPump::Write(std::string_view bytes) {
    if (!impl_->Owner())
        return {ErrorCode::invalid_argument, L"PTY scheduling requires its Reactor owner."};
    if (impl_->stopped || !impl_->failure || impl_->write || impl_->input_paused)
        return {ErrorCode::conflict, L"PTY write is unavailable or already pending."};
    if (bytes.empty() || bytes.size() > kMaximumWrite)
        return {ErrorCode::invalid_argument, L"PTY write exceeds its bounded chunk."};
    const auto ticket = impl_->coordinator.Enqueue({TerminalIoKind::PtyWrite, 1, 0, bytes});
    if (!ticket)
        return Impl::Rejected();
    impl_->write = *ticket;
    impl_->write_size = bytes.size();
    return Status::ok();
}
Status TerminalPtyPump::Resize(std::uint32_t columns, std::uint32_t rows) {
    if (!impl_->Owner())
        return {ErrorCode::invalid_argument, L"PTY scheduling requires its Reactor owner."};
    if (impl_->stopped || !impl_->failure)
        return {ErrorCode::conflict, L"PTY resize is unavailable."};
    if (!columns || !rows || columns > 0x7fffffffU || rows > 0x7fffffffU)
        return {ErrorCode::invalid_argument, L"Invalid PTY dimensions."};
    impl_->desired_resize = {columns, rows};
    return Status::ok();
}
std::optional<std::uint64_t> TerminalPtyPump::EnqueueAuxiliary(TerminalIoRequest request) {
    if (!impl_->Owner() || impl_->stopped || !impl_->failure || !Impl::Auxiliary(request.kind))
        return {};
    const auto free =
        std::ranges::find(impl_->auxiliary, std::uint64_t{}, &Impl::AuxiliaryTicket::ticket);
    const auto read_bytes = request.kind == TerminalIoKind::AuxiliaryRead ? request.read_size : 0;
    constexpr std::size_t maximum_auxiliary_bytes = 128 * 1024;
    if (free == impl_->auxiliary.end() || request.payload.size() > kMaximumWrite ||
        read_bytes > kMaximumWrite)
        return {};
    const auto charge = 128 + request.payload.size() + read_bytes;
    if (charge > maximum_auxiliary_bytes - impl_->auxiliary_bytes)
        return {};
    const auto ticket = impl_->coordinator.Enqueue(std::move(request));
    if (!ticket)
        return {};
    *free = {*ticket, charge};
    impl_->auxiliary_bytes += charge;
    return ticket;
}
bool TerminalPtyPump::Cancel(std::uint64_t ticket) {
    if (!impl_->Owner() || impl_->stopped || !ticket)
        return false;
    const auto found = std::ranges::find(impl_->auxiliary, ticket, &Impl::AuxiliaryTicket::ticket);
    return found != impl_->auxiliary.end() && impl_->coordinator.Cancel(ticket);
}
Status TerminalPtyPump::SetInputPaused(bool paused) {
    if (!impl_->Owner())
        return {ErrorCode::invalid_argument, L"PTY scheduling requires its Reactor owner."};
    if (impl_->stopped || !impl_->failure)
        return {ErrorCode::conflict, L"PTY input is unavailable."};
    impl_->input_paused = paused;
    return Status::ok();
}
void TerminalPtyPump::SetOutputPaused(bool paused) {
    if (!impl_->Owner())
        throw std::logic_error("PTY scheduling requires its Reactor owner");
    impl_->output_paused = paused;
}
TerminalPtyPump::InputState TerminalPtyPump::input_state() const noexcept {
    return {impl_->input_paused, impl_->write != 0, impl_->write == 0};
}
TerminalIoCoordinator::Progress TerminalPtyPump::Pump(TimePoint now,
                                                      const Output& output,
                                                      const AuxiliaryEvents& auxiliary_events) {
    if (!impl_->Owner())
        throw std::logic_error("PTY Pump requires its Reactor owner");
    TerminalIoCoordinator::Progress progress;
    if (impl_->stopped || !impl_->failure)
        return progress;
    impl_->useful_progress = false;
    try {
        impl_->Schedule(now);
        progress = impl_->coordinator.Pump(*impl_->backend, now, [&](auto event) {
            impl_->Receive(std::move(event), now, output, auxiliary_events);
        });
    } catch (...) {
        if (impl_->failure)
            impl_->failure = {ErrorCode::protocol_error,
                              L"Terminal I/O scheduling failed with unknown native state."};
    }
    if (progress.pinned && progress.wait_for == WaitDirection::none && impl_->failure)
        impl_->failure = {ErrorCode::protocol_error,
                          L"Terminal I/O cannot prove its native wait direction."};
    if (progress.fenced && impl_->failure)
        impl_->failure = {ErrorCode::protocol_error,
                          L"Terminal I/O lost its native operation boundary."};
    if (!impl_->failure) {
        (void)Close(); // Fence first destroys native state; coordinator stays alive.
        progress.fenced = true;
        return progress;
    }
    // Empty successful reads are not useful progress and must not spin. Read
    // tickets are rearmed only by the next Pump, never inside their callback.
    progress.made_progress =
        impl_->useful_progress || progress.bytes != 0 || progress.yielded || progress.calls >= 16;
    if (!progress.pinned && progress.wait_for == WaitDirection::none)
        progress.wait_for = WaitDirection::read;
    if (!impl_->keepalive &&
        (!progress.next_deadline || impl_->next_keepalive < *progress.next_deadline))
        progress.next_deadline = impl_->next_keepalive;
    return progress;
}
bool TerminalPtyPump::write_pending() const noexcept {
    return impl_->write != 0;
}
bool TerminalPtyPump::eof() const noexcept {
    return impl_->read_eof[0] && impl_->read_eof[1];
}
const Status& TerminalPtyPump::status() const noexcept {
    return impl_->failure;
}
Status TerminalPtyPump::Close() {
    if (!impl_->Owner())
        return {ErrorCode::invalid_argument, L"PTY finalization requires its Reactor owner."};
    impl_->stopped = true;
    if (impl_->backend->NativeClosed())
        return Status::ok();
    Status result;
    try {
        result = impl_->backend->Abandon();
    } catch (...) {
        result = {ErrorCode::protocol_error, L"PTY native finalization failed with unknown state."};
    }
    if (result && !impl_->backend->NativeClosed())
        result = {ErrorCode::protocol_error, L"PTY native finalization was not confirmed."};
    if (!result && impl_->failure)
        impl_->failure = result;
    return result;
}
bool TerminalPtyPump::NativeClosed() const noexcept {
    return impl_->backend->NativeClosed();
}

} // namespace SLink::ssh
