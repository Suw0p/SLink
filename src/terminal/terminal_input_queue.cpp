#include "terminal/terminal_input_queue.hpp"

#include <windows.h>
#include <algorithm>
#include <deque>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace SLink::terminal {
namespace {
void Wipe(std::string& bytes) noexcept {
    if (!bytes.empty())
        SecureZeroMemory(bytes.data(), bytes.size());
    bytes.clear();
}
} // namespace

class TerminalInputQueue::Impl {
public:
    explicit Impl(std::size_t maximum) : limit(maximum) {
        if (!limit)
            throw std::invalid_argument("Terminal input limit must be positive");
    }
    ~Impl() {
        for (auto& queued : input)
            Wipe(queued);
    }

    mutable std::mutex mutex;
    std::deque<std::string> input;
    const std::size_t limit;
    std::size_t bytes{};
    std::uint64_t activity{}, busy_activity{};
    bool interrupt{}, exhausted{};
};

TerminalInputQueue::TerminalInputQueue(std::size_t limit) : impl_(std::make_unique<Impl>(limit)) {}
TerminalInputQueue::~TerminalInputQueue() = default;

bool TerminalInputQueue::Push(std::string_view bytes, bool invalidates_prompt) {
    if (bytes.empty())
        return true;
    std::lock_guard lock(impl_->mutex);
    if (bytes.size() > impl_->limit || impl_->bytes > impl_->limit - bytes.size() ||
        impl_->exhausted || impl_->activity == std::numeric_limits<std::uint64_t>::max())
        return false;
    impl_->input.emplace_back(bytes);
    impl_->bytes += bytes.size();
    ++impl_->activity;
    if (invalidates_prompt)
        impl_->busy_activity = impl_->activity;
    return true;
}

bool TerminalInputQueue::PushInterrupt() noexcept {
    std::lock_guard lock(impl_->mutex);
    for (auto& bytes : impl_->input)
        Wipe(bytes);
    impl_->input.clear();
    impl_->bytes = 0;
    impl_->interrupt = true;
    if (impl_->activity != std::numeric_limits<std::uint64_t>::max())
        ++impl_->activity;
    else
        impl_->exhausted = true;
    impl_->busy_activity = impl_->activity;
    return true;
}

bool TerminalInputQueue::PopInterrupt(std::string& output) {
    if (!output.empty())
        throw std::invalid_argument("PTY input destination must be empty");
    std::lock_guard lock(impl_->mutex);
    if (!impl_->interrupt)
        return false;
    output.assign(1, '\x03');
    impl_->interrupt = false;
    return true;
}

void TerminalInputQueue::Clear() noexcept {
    std::lock_guard lock(impl_->mutex);
    for (auto& bytes : impl_->input)
        Wipe(bytes);
    impl_->input.clear();
    impl_->bytes = 0;
    impl_->interrupt = false;
}

bool TerminalInputQueue::Pop(std::string& output) {
    if (!output.empty())
        throw std::invalid_argument("PTY input destination must be empty");
    std::lock_guard lock(impl_->mutex);
    if (impl_->interrupt) {
        output.assign(1, '\x03');
        impl_->interrupt = false;
        return true;
    }
    if (impl_->input.empty())
        return false;
    // 即使复制需要分配并抛出异常，也不改变 FIFO、容量或活动计数。
    output = impl_->input.front();
    Wipe(impl_->input.front());
    impl_->input.pop_front();
    impl_->bytes -= output.size();
    return true;
}

TerminalInputQueue::State TerminalInputQueue::state() const {
    std::lock_guard lock(impl_->mutex);
    return {impl_->bytes + (impl_->interrupt ? 1U : 0U),
            impl_->input.size() + (impl_->interrupt ? 1U : 0U),
            impl_->activity,
            impl_->busy_activity,
            impl_->exhausted};
}

std::size_t TerminalInputQueue::size() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->bytes + (impl_->interrupt ? 1U : 0U);
}

bool TerminalInputQueue::empty() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->input.empty() && !impl_->interrupt;
}

void TerminalInputPasteState::ObserveWrite(const std::string_view bytes) noexcept {
    constexpr std::string_view prefix = "\x1b[20";
    for (const char byte : bytes) {
        if (marker_offset_ < prefix.size() && byte == prefix[marker_offset_]) {
            ++marker_offset_;
        } else if (marker_offset_ == prefix.size() && (byte == '0' || byte == '1')) {
            closing_marker_ = byte == '1';
            ++marker_offset_;
        } else if (marker_offset_ == prefix.size() + 1 && byte == '~') {
            paste_open_ = !closing_marker_;
            marker_offset_ = 0;
        } else {
            marker_offset_ = byte == '\x1b' ? 1 : 0;
        }
    }
}

std::string_view TerminalInputPasteState::InterruptBytes() noexcept {
    // 这里只提供待发内容。关闭标记也可能短写，必须等ObserveWrite确认完成后
    // 才更新状态，否则连续中断会把尚未完成的粘贴结束标记丢掉。
    return paste_open_ ? std::string_view("\x1b[201~\x03") : std::string_view("\x03");
}

TerminalInputDispatch::~TerminalInputDispatch() {
    Wipe(pending_);
}

bool TerminalInputDispatch::Prepare(TerminalInputQueue& queue) {
    std::string interrupt;
    if (queue.PopInterrupt(interrupt)) {
        Wipe(pending_);
        offset_ = 0;
        pending_.assign(paste_.InterruptBytes());
    } else if (pending_.empty() && queue.Pop(pending_)) {
        offset_ = 0;
        // Pop自身也可能取到刚到达的中断，不能把03当作粘贴正文。
        if (pending_ == "\x03")
            pending_.assign(paste_.InterruptBytes());
    }
    return !pending_.empty();
}
std::string_view TerminalInputDispatch::Next() const noexcept {
    return std::string_view(pending_).substr(
        offset_, (std::min)(std::size_t{1024}, pending_.size() - offset_));
}
void TerminalInputDispatch::Commit(std::size_t bytes) {
    if (bytes > Next().size())
        throw std::invalid_argument("PTY write exceeds offered chunk");
    paste_.ObserveWrite(std::string_view(pending_).substr(offset_, bytes));
    offset_ += bytes;
    if (offset_ == pending_.size()) {
        Wipe(pending_);
        offset_ = 0;
    }
}
bool TerminalInputDispatch::empty() const noexcept {
    return pending_.empty();
}

} // namespace SLink::terminal
