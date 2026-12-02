#include "ssh/terminal_io_coordinator.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace SLink::ssh {
namespace {
void Wipe(std::string& value) noexcept {
    volatile char* at = value.data();
    for (std::size_t i = 0; i < value.size(); ++i)
        at[i] = 0;
    value.clear();
}
void MoveText(std::string& target, std::string& source) noexcept {
    const auto old_size = source.size();
    const auto* old_data = source.data();
    Wipe(target);
    target = std::move(source);
    if (source.data() == old_data) {
        // Restore only a live string's legal writable range; do not touch heap
        // storage that was transferred to target. Match the protocol's SSO wipe.
        if (source.capacity() < old_size)
            std::terminate();
        source.resize(old_size, '\0');
    }
    Wipe(source);
}
bool Read(TerminalIoKind kind) {
    return kind == TerminalIoKind::PtyRead || kind == TerminalIoKind::AuxiliaryRead;
}
bool Write(TerminalIoKind kind) {
    return kind == TerminalIoKind::PtyWrite || kind == TerminalIoKind::AuxiliaryWrite;
}
bool Auxiliary(TerminalIoKind kind) {
    return kind == TerminalIoKind::AuxiliaryOpen || kind == TerminalIoKind::AuxiliaryRead ||
           kind == TerminalIoKind::AuxiliaryWrite || kind == TerminalIoKind::AuxiliaryClose;
}
TerminalIoCoordinator::TimePoint Deadline(TerminalIoCoordinator::TimePoint now,
                                          std::chrono::milliseconds delay) {
    return now > TerminalIoCoordinator::TimePoint::max() - delay
               ? TerminalIoCoordinator::TimePoint::max()
               : now + delay;
}
Status Error(ErrorCode code, const wchar_t* text) {
    return {code, text};
}
} // namespace

TerminalIoRequest::TerminalIoRequest(TerminalIoKind kind_value,
                                     std::uint64_t channel_value,
                                     std::uint64_t tag_value,
                                     std::string_view payload_value,
                                     std::size_t read_size_value,
                                     bool stderr_value,
                                     std::uint32_t columns_value,
                                     std::uint32_t rows_value,
                                     std::chrono::milliseconds timeout_value)
    : kind(kind_value), channel(channel_value), user_tag(tag_value), read_size(read_size_value),
      stderr_stream(stderr_value), columns(columns_value), rows(rows_value),
      timeout(timeout_value) {
    try {
        payload.assign(payload_value);
    } catch (...) {
        Wipe(payload);
        throw;
    }
}
TerminalIoRequest::TerminalIoRequest(const TerminalIoRequest& other)
    : TerminalIoRequest(other.kind,
                        other.channel,
                        other.user_tag,
                        other.payload,
                        other.read_size,
                        other.stderr_stream,
                        other.columns,
                        other.rows,
                        other.timeout) {}
TerminalIoRequest& TerminalIoRequest::operator=(const TerminalIoRequest& other) {
    if (this != &other) {
        TerminalIoRequest replacement(other);
        *this = std::move(replacement);
    }
    return *this;
}
TerminalIoRequest::TerminalIoRequest(TerminalIoRequest&& other) noexcept {
    *this = std::move(other);
}
TerminalIoRequest& TerminalIoRequest::operator=(TerminalIoRequest&& other) noexcept {
    if (this != &other) {
        kind = other.kind;
        channel = other.channel;
        user_tag = other.user_tag;
        read_size = other.read_size;
        stderr_stream = other.stderr_stream;
        columns = other.columns;
        rows = other.rows;
        timeout = other.timeout;
        MoveText(payload, other.payload);
    }
    return *this;
}
TerminalIoRequest::~TerminalIoRequest() {
    Wipe(payload);
}

TerminalIoCoordinator::Event::Event(Event&& other) noexcept {
    *this = std::move(other);
}
TerminalIoCoordinator::Event& TerminalIoCoordinator::Event::operator=(Event&& other) noexcept {
    if (this != &other) {
        kind = other.kind;
        operation = other.operation;
        ticket = other.ticket;
        channel = other.channel;
        user_tag = other.user_tag;
        transferred = other.transferred;
        eof = other.eof;
        MoveText(data, other.data);
        status = std::move(other.status);
    }
    return *this;
}
TerminalIoCoordinator::Event::~Event() {
    Wipe(data);
}

class TerminalIoCoordinator::Impl {
public:
    struct Task {
        TerminalIoRequest request;
        std::uint64_t ticket{}, eligible_round{};
        std::size_t charge{}, offset{}, window{};
        std::vector<std::byte> read_buffer;
        std::atomic_bool cancelled{};
        bool started{};
        WaitDirection last_wait{WaitDirection::none};
        std::optional<TimePoint> deadline, pin_deadline;
        ~Task() {
            volatile std::byte* at = read_buffer.data();
            for (std::size_t i = 0; i < read_buffer.size(); ++i)
                at[i] = std::byte{};
        }
    };
    struct AuxiliaryState {
        bool opened{}, closing{}, closed{};
    };
    explicit Impl(Options value, Wake notify) : options(value), wake(std::move(notify)) {
        if (!options.maximum_requests || options.maximum_requests > 1024 ||
            !options.maximum_queued_bytes || options.maximum_queued_bytes > 4 * 1024 * 1024 ||
            !options.maximum_payload_bytes || options.maximum_payload_bytes > 64 * 1024 ||
            !options.maximum_auxiliary_channels || options.maximum_auxiliary_channels > 16 ||
            !options.maximum_calls_per_pump || options.maximum_calls_per_pump > 128 ||
            !options.maximum_bytes_per_pump || options.maximum_bytes_per_pump > 4 * 1024 * 1024 ||
            !options.maximum_chunk_bytes || options.maximum_chunk_bytes > 64 * 1024 ||
            options.maximum_chunk_bytes > options.maximum_bytes_per_pump ||
            options.native_pending_timeout <= std::chrono::milliseconds::zero() ||
            options.native_pending_timeout > std::chrono::minutes(1) ||
            options.auxiliary_close_timeout <= std::chrono::milliseconds::zero() ||
            options.auxiliary_close_timeout > std::chrono::minutes(1))
            throw std::invalid_argument("Invalid terminal I/O coordinator limits");
    }
    Options options;
    Wake wake;
    mutable std::mutex mutex;
    std::deque<std::shared_ptr<Task>> queue;
    std::map<std::uint64_t, std::shared_ptr<Task>> tasks;
    // Bounded identities are not automatically recycled after retirement.
    std::map<std::uint64_t, AuxiliaryState> auxiliaries;
    std::size_t bytes{};
    std::uint64_t next_ticket{}, round{};
    std::atomic_bool fenced{};
    std::shared_ptr<Task> pinned, recovery, recovery_cause;
    Status recovery_status;
    std::thread::id owner;
    std::atomic_flag pumping = ATOMIC_FLAG_INIT;

    void Notify() noexcept {
        try {
            if (wake)
                wake();
        } catch (...) {}
    }
    void Emit(Event event, const Sink& sink) {
        if (sink)
            sink(std::move(event));
    }
    Event MakeEvent(const Task& task, EventKind kind, Status status = {}) {
        Event event;
        event.kind = kind;
        event.operation = task.request.kind;
        event.ticket = task.ticket;
        event.channel = task.request.channel;
        event.user_tag = task.request.user_tag;
        event.transferred = task.offset;
        event.status = std::move(status);
        return event;
    }
    void Release(const std::shared_ptr<Task>& task) {
        std::lock_guard lock(mutex);
        if (tasks.erase(task->ticket))
            bytes -= task->charge;
    }
    void Requeue(const std::shared_ptr<Task>& task) {
        std::lock_guard lock(mutex);
        queue.push_back(task);
    }
    std::shared_ptr<Task> Take() {
        std::lock_guard lock(mutex);
        const auto count = queue.size();
        for (std::size_t i = 0; i < count; ++i) {
            auto task = std::move(queue.front());
            queue.pop_front();
            bool eligible = task->eligible_round <= round;
            if (Auxiliary(task->request.kind)) {
                const auto& state = auxiliaries.at(task->request.channel);
                if ((Read(task->request.kind) || Write(task->request.kind)) && !state.opened &&
                    !state.closed && !task->cancelled.load())
                    eligible = false;
            }
            if (eligible && Write(task->request.kind)) {
                // A native short write ends only that edge, not the logical
                // byte-stream message. Fairness must not splice a later frame
                // into its remainder. The bounded task map is in ticket order.
                for (const auto& [ticket, earlier] : tasks) {
                    if (ticket >= task->ticket) break;
                    if (earlier->request.kind == task->request.kind &&
                        earlier->request.channel == task->request.channel) {
                        eligible = false;
                        break;
                    }
                }
            }
            if (eligible)
                return task;
            queue.push_back(std::move(task));
        }
        return {};
    }
    bool ClosedAuxiliary(const Task& task) {
        if (!Auxiliary(task.request.kind))
            return false;
        std::lock_guard lock(mutex);
        return auxiliaries.at(task.request.channel).closed;
    }
    void AbandonUnstartedOpen(const Task& task) {
        std::lock_guard lock(mutex);
        auto& state = auxiliaries.at(task.request.channel);
        state.closed = true;
        for (const auto& row : tasks)
            if (Auxiliary(row.second->request.kind) &&
                row.second->request.channel == task.request.channel)
                row.second->cancelled.store(true);
    }
    void
    Fence(const std::shared_ptr<Task>& current, const Sink& sink, const wchar_t* message,
          const Status* cause = nullptr) noexcept {
        if (fenced.exchange(true))
            return;
        // Never free parameters possibly borrowed by an interrupted native op.
        if (current)
            pinned = current;
        {
            std::lock_guard lock(mutex);
            queue.clear();
            for (auto it = tasks.begin(); it != tasks.end();) {
                if (it->second == pinned || it->second == recovery_cause) {
                    ++it;
                    continue;
                }
                bytes -= it->second->charge;
                it = tasks.erase(it);
            }
        }
        try {
            Event event = current ? MakeEvent(*current, EventKind::Fenced) : Event{};
            event.status = cause && !*cause ? *cause : Error(ErrorCode::protocol_error, message);
            Emit(std::move(event), sink);
        } catch (...) {}
    }
    void Retire(const std::shared_ptr<Task>& cause, TimePoint now, Status status) {
        if (cause->request.kind == TerminalIoKind::AuxiliaryClose)
            throw std::logic_error("Cannot recursively retire auxiliary close");
        auto close = std::make_shared<Task>();
        close->request.kind = TerminalIoKind::AuxiliaryClose;
        close->request.channel = cause->request.channel;
        close->request.user_tag = cause->request.user_tag;
        close->ticket = cause->ticket;
        close->deadline = Deadline(now, options.auxiliary_close_timeout);
        {
            std::lock_guard lock(mutex);
            auxiliaries.at(cause->request.channel).closing = true;
            for (const auto& row : tasks)
                if (Auxiliary(row.second->request.kind) &&
                    row.second->request.channel == cause->request.channel && row.second != cause)
                    row.second->cancelled.store(true);
        }
        recovery = std::move(close);
        recovery_cause = cause;
        recovery_status = std::move(status);
        pinned.reset();
    }
    TerminalIoOperation View(Task& task) {
        TerminalIoOperation operation{
            task.request.kind, task.ticket, task.request.channel, task.request.user_tag};
        if (Write(task.request.kind))
            operation.input =
                std::as_bytes(std::span(task.request.payload.data() + task.offset, task.window));
        if (Read(task.request.kind))
            operation.output = std::span(task.read_buffer).first(task.window);
        if (task.request.kind == TerminalIoKind::AuxiliaryOpen)
            operation.command = task.request.payload;
        operation.columns = task.request.columns;
        operation.rows = task.request.rows;
        operation.stderr_stream = task.request.stderr_stream;
        return operation;
    }
    bool Valid(const Task& task, const TerminalIoStep& step) const {
        if (static_cast<unsigned>(step.state) >
                static_cast<unsigned>(TerminalIoStepState::NativeFailure) ||
            static_cast<unsigned>(step.wait_for) > 3)
            return false;
        if (step.state != TerminalIoStepState::Complete)
            return step.transferred == 0 && !step.eof &&
                   ((step.state != TerminalIoStepState::Yield &&
                     step.state != TerminalIoStepState::BusinessFailure) ||
                    step.wait_for == WaitDirection::none);
        if (Read(task.request.kind))
            return step.transferred <= task.window;
        if (Write(task.request.kind))
            return step.transferred > 0 && step.transferred <= task.window && !step.eof;
        return step.transferred == 0 && !step.eof;
    }
};

TerminalIoCoordinator::TerminalIoCoordinator() : TerminalIoCoordinator(Options{}) {}
TerminalIoCoordinator::TerminalIoCoordinator(Options options, Wake wake)
    : impl_(std::make_unique<Impl>(options, std::move(wake))) {}
TerminalIoCoordinator::~TerminalIoCoordinator() = default;

std::optional<std::uint64_t> TerminalIoCoordinator::Enqueue(TerminalIoRequest request) {
    const auto kind = request.kind;
    const bool valid_kind =
        static_cast<unsigned>(kind) <= static_cast<unsigned>(TerminalIoKind::Keepalive);
    const bool valid =
        valid_kind &&
        (kind == TerminalIoKind::Keepalive ? request.channel == 0 : request.channel > 0) &&
        request.timeout >= std::chrono::milliseconds::zero() &&
        request.timeout <= std::chrono::minutes(1) &&
        request.payload.size() <= impl_->options.maximum_payload_bytes &&
        ((Write(kind) || kind == TerminalIoKind::AuxiliaryOpen) ? !request.payload.empty()
                                                                : request.payload.empty()) &&
        (kind != TerminalIoKind::AuxiliaryOpen ||
         request.payload.find('\0') == std::string::npos) &&
        (!Read(kind) ||
         (request.read_size > 0 && request.read_size <= impl_->options.maximum_chunk_bytes)) &&
        (Read(kind) || !request.stderr_stream) &&
        (kind != TerminalIoKind::Resize ||
         (request.columns > 0 && request.rows > 0 && request.columns <= 0x7fffffffU &&
          request.rows <= 0x7fffffffU));
    if (!valid) {
        Wipe(request.payload);
        return {};
    }
    auto task = std::make_shared<Impl::Task>();
    task->request = std::move(request);
    if (Read(kind))
        task->read_buffer.resize(task->request.read_size);
    task->charge = 128 + task->request.payload.size() + task->read_buffer.size();
    std::uint64_t ticket{};
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->fenced.load() || impl_->tasks.size() >= impl_->options.maximum_requests ||
            task->charge > impl_->options.maximum_queued_bytes -
                               std::min(impl_->bytes, impl_->options.maximum_queued_bytes) ||
            impl_->next_ticket == std::numeric_limits<std::uint64_t>::max())
            return {};
        bool inserted_auxiliary{}, marked_closing{};
        if (Auxiliary(kind)) {
            const auto found = impl_->auxiliaries.find(task->request.channel);
            if (kind == TerminalIoKind::AuxiliaryOpen) {
                if (found != impl_->auxiliaries.end() ||
                    impl_->auxiliaries.size() >= impl_->options.maximum_auxiliary_channels)
                    return {};
                impl_->auxiliaries.emplace(task->request.channel, Impl::AuxiliaryState{});
                inserted_auxiliary = true;
            } else {
                if (found == impl_->auxiliaries.end() || found->second.closed ||
                    found->second.closing)
                    return {};
                if (kind == TerminalIoKind::AuxiliaryClose) {
                    found->second.closing = true;
                    marked_closing = true;
                }
            }
        }
        ticket = task->ticket = ++impl_->next_ticket;
        try {
            impl_->tasks.emplace(ticket, task);
            impl_->queue.push_back(task);
        } catch (...) {
            impl_->tasks.erase(ticket);
            if (inserted_auxiliary)
                impl_->auxiliaries.erase(task->request.channel);
            else if (marked_closing)
                impl_->auxiliaries.at(task->request.channel).closing = false;
            throw;
        }
        impl_->bytes += task->charge;
    }
    impl_->Notify();
    return ticket;
}
bool TerminalIoCoordinator::Cancel(std::uint64_t ticket) {
    {
        std::lock_guard lock(impl_->mutex);
        const auto found = impl_->tasks.find(ticket);
        if (found == impl_->tasks.end() || impl_->fenced.load())
            return false;
        found->second->cancelled.store(true);
    }
    impl_->Notify();
    return true;
}
bool TerminalIoCoordinator::fenced() const noexcept {
    return impl_->fenced.load();
}
std::size_t TerminalIoCoordinator::queued_count() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->tasks.size();
}
std::size_t TerminalIoCoordinator::queued_bytes() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->bytes;
}

TerminalIoCoordinator::Progress
TerminalIoCoordinator::Pump(ITerminalIoBackend& backend, TimePoint now, const Sink& sink) {
    if (impl_->pumping.test_and_set(std::memory_order_acquire))
        throw std::logic_error("Terminal I/O Pump requires one non-reentrant Reactor owner");
    struct Reset {
        std::atomic_flag& value;
        ~Reset() {
            value.clear(std::memory_order_release);
        }
    } reset{impl_->pumping};
    if (impl_->owner != std::thread::id{} && impl_->owner != std::this_thread::get_id())
        throw std::logic_error("Terminal I/O Pump requires one non-reentrant Reactor owner");
    impl_->owner = std::this_thread::get_id();
    Progress progress;
    std::shared_ptr<Impl::Task> current;
    try {
        if (++impl_->round == 0)
            impl_->Fence({}, sink, L"Terminal I/O scheduling epoch exhausted.");
        while (!impl_->fenced.load() &&
               progress.work_items < impl_->options.maximum_calls_per_pump &&
               progress.bytes < impl_->options.maximum_bytes_per_pump) {
            current = impl_->recovery ? impl_->recovery
                      : impl_->pinned ? impl_->pinned
                                      : impl_->Take();
            if (!current)
                break;
            ++progress.work_items;
            const bool recovering = current == impl_->recovery;
            const bool was_pinned = current == impl_->pinned;
            const bool expired = (current->deadline && now >= *current->deadline) ||
                                 (current->pin_deadline && now >= *current->pin_deadline);
            if (expired) {
                if (was_pinned || recovering ||
                    current->request.kind == TerminalIoKind::AuxiliaryClose) {
                    impl_->Fence(
                        current,
                        sink,
                        L"Native I/O or auxiliary close deadline left an unresolved operation.");
                    break;
                }
                if (Auxiliary(current->request.kind) && current->started) {
                    impl_->Retire(
                        current,
                        now,
                        Error(ErrorCode::network_error, L"Auxiliary operation timed out."));
                } else {
                    impl_->Emit(impl_->MakeEvent(
                                    *current,
                                    EventKind::Cancelled,
                                    Error(ErrorCode::cancelled, L"Queued I/O deadline expired.")),
                                sink);
                    impl_->Release(current);
                }
                continue;
            }
            const bool aux_closed = impl_->ClosedAuxiliary(*current);
            if (!recovering && !was_pinned &&
                ((current->cancelled.load() &&
                  current->request.kind != TerminalIoKind::AuxiliaryClose) ||
                 aux_closed)) {
                if (Auxiliary(current->request.kind) && current->started &&
                    current->request.kind != TerminalIoKind::AuxiliaryClose && !aux_closed) {
                    impl_->Retire(
                        current, now, Error(ErrorCode::cancelled, L"Auxiliary I/O was cancelled."));
                } else {
                    if (current->request.kind == TerminalIoKind::AuxiliaryOpen &&
                        !current->started && !aux_closed)
                        impl_->AbandonUnstartedOpen(*current);
                    impl_->Emit(
                        impl_->MakeEvent(*current,
                                         EventKind::Cancelled,
                                         Error(ErrorCode::cancelled, L"Queued I/O was cancelled.")),
                        sink);
                    impl_->Release(current);
                }
                continue;
            }
            if (!current->started) {
                current->started = true;
                if (current->request.timeout.count())
                    current->deadline = Deadline(now, current->request.timeout);
                if (current->request.kind == TerminalIoKind::AuxiliaryClose) {
                    const auto close_deadline =
                        Deadline(now, impl_->options.auxiliary_close_timeout);
                    if (!current->deadline || close_deadline < *current->deadline)
                        current->deadline = close_deadline;
                }
            }
            if (!current->window && (Read(current->request.kind) || Write(current->request.kind))) {
                const auto size = Read(current->request.kind)
                                      ? current->read_buffer.size()
                                      : current->request.payload.size() - current->offset;
                current->window =
                    std::min({size,
                              impl_->options.maximum_chunk_bytes,
                              impl_->options.maximum_bytes_per_pump - progress.bytes});
            }
            ++progress.calls;
            const auto step = backend.Step(impl_->View(*current));
            if (!impl_->Valid(*current, step)) {
                impl_->Fence(current, sink, L"Backend returned an unprovable terminal I/O result.");
                break;
            }
            progress.bytes += step.transferred;
            progress.wait_for = progress.wait_for | step.wait_for;
            if (step.state == TerminalIoStepState::NativeFailure ||
                (step.state == TerminalIoStepState::BusinessFailure &&
                 (!step.native_operation_finished || !Auxiliary(current->request.kind) ||
                  current->request.kind == TerminalIoKind::AuxiliaryClose))) {
                impl_->Fence(
                    current, sink, L"Native failure or unknown pending state fenced shared SSH.",
                    step.state == TerminalIoStepState::NativeFailure ? &step.cause : nullptr);
                break;
            }
            if (step.state == TerminalIoStepState::BusinessFailure) {
                impl_->Retire(
                    current, now, Error(ErrorCode::protocol_error, L"Auxiliary feature failed."));
                progress.made_progress = true;
                continue;
            }
            if (step.state == TerminalIoStepState::Blocked) {
                current->last_wait = step.wait_for;
                if (Read(current->request.kind) && step.wait_for == WaitDirection::read) {
                    impl_->pinned.reset();
                    current->pin_deadline.reset();
                    current->eligible_round = impl_->round + 1;
                    impl_->Requeue(current);
                } else {
                    impl_->pinned = current;
                    if (!current->pin_deadline)
                        current->pin_deadline =
                            Deadline(now, impl_->options.native_pending_timeout);
                }
                // A blocked native operation is never retried in a tight loop.
                if (impl_->pinned || recovering)
                    break;
                continue;
            }
            impl_->pinned.reset();
            current->pin_deadline.reset();
            current->last_wait = WaitDirection::none;
            progress.made_progress = true;
            if (step.state == TerminalIoStepState::Yield) {
                progress.yielded = true;
                if (!recovering) {
                    current->eligible_round = impl_->round + 1;
                    impl_->Requeue(current);
                }
                continue;
            }
            if (recovering) {
                {
                    std::lock_guard lock(impl_->mutex);
                    auto& state = impl_->auxiliaries.at(current->request.channel);
                    state.opened = false;
                    state.closed = true;
                }
                auto cause = impl_->recovery_cause;
                auto event =
                    impl_->MakeEvent(*cause, EventKind::AuxiliaryRetired, impl_->recovery_status);
                impl_->recovery.reset();
                impl_->recovery_cause.reset();
                impl_->Emit(std::move(event), sink);
                impl_->Release(cause);
                continue;
            }
            if (current->request.kind == TerminalIoKind::AuxiliaryOpen ||
                current->request.kind == TerminalIoKind::AuxiliaryClose) {
                std::lock_guard lock(impl_->mutex);
                auto& state = impl_->auxiliaries.at(current->request.channel);
                state.opened = current->request.kind == TerminalIoKind::AuxiliaryOpen;
                state.closed = !state.opened;
            }
            if (Write(current->request.kind)) {
                current->offset += step.transferred;
                current->window = 0;
                if (!current->cancelled.load() &&
                    current->offset != current->request.payload.size()) {
                    impl_->Requeue(current);
                    continue;
                }
            }
            if (current->cancelled.load() && Auxiliary(current->request.kind) &&
                current->request.kind != TerminalIoKind::AuxiliaryClose) {
                impl_->Retire(
                    current, now, Error(ErrorCode::cancelled, L"Auxiliary I/O was cancelled."));
                continue;
            }
            auto event = impl_->MakeEvent(*current,
                                          current->cancelled.load()     ? EventKind::Cancelled
                                          : Read(current->request.kind) ? EventKind::Read
                                                                        : EventKind::Completed);
            if (current->cancelled.load())
                event.status = Error(ErrorCode::cancelled,
                                     L"I/O cancellation completed after its native operation.");
            if (Read(current->request.kind) && !current->cancelled.load()) {
                event.data.assign(reinterpret_cast<const char*>(current->read_buffer.data()),
                                  step.transferred);
                event.transferred = step.transferred;
                event.eof = step.eof;
            }
            impl_->Emit(std::move(event), sink);
            if (current->request.kind == TerminalIoKind::AuxiliaryRead && step.eof) {
                impl_->Retire(current,
                              now,
                              Error(ErrorCode::network_error, L"Auxiliary stream reached EOF."));
            } else {
                impl_->Release(current);
            }
        }
    } catch (...) {
        impl_->Fence(
            current, sink, L"Terminal I/O backend or event delivery failed with unknown state.");
    }
    const auto gate_owner = impl_->pinned ? impl_->pinned : impl_->recovery;
    progress.wait_for = WaitDirection::none;
    {
        std::lock_guard lock(impl_->mutex);
        for (const auto& row : impl_->tasks) {
            if (row.second == impl_->recovery_cause)
                continue;
            if (gate_owner && row.second != gate_owner)
                continue;
            const auto& task = *row.second;
            for (const auto deadline : {task.deadline, task.pin_deadline})
                if (deadline && (!progress.next_deadline || *deadline < *progress.next_deadline))
                    progress.next_deadline = deadline;
            if (!gate_owner)
                progress.wait_for = progress.wait_for | task.last_wait;
        }
    }
    if (gate_owner) {
        progress.wait_for = gate_owner->last_wait;
        for (const auto deadline : {gate_owner->deadline, gate_owner->pin_deadline})
            if (deadline && (!progress.next_deadline || *deadline < *progress.next_deadline))
                progress.next_deadline = deadline;
    }
    progress.pinned = static_cast<bool>(impl_->pinned);
    progress.retiring = static_cast<bool>(impl_->recovery);
    progress.fenced = impl_->fenced.load();
    return progress;
}

} // namespace SLink::ssh
