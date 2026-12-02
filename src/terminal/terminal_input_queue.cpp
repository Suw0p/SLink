#include "terminal/terminal_input_queue.hpp"

#include <windows.h>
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
};

TerminalInputQueue::TerminalInputQueue(std::size_t limit) : impl_(std::make_unique<Impl>(limit)) {}
TerminalInputQueue::~TerminalInputQueue() = default;

bool TerminalInputQueue::Push(std::string_view bytes, bool invalidates_prompt) {
    if (bytes.empty())
        return true;
    std::lock_guard lock(impl_->mutex);
    if (bytes.size() > impl_->limit || impl_->bytes > impl_->limit - bytes.size() ||
        impl_->activity == std::numeric_limits<std::uint64_t>::max())
        return false;
    impl_->input.emplace_back(bytes);
    impl_->bytes += bytes.size();
    ++impl_->activity;
    if (invalidates_prompt)
        impl_->busy_activity = impl_->activity;
    return true;
}

bool TerminalInputQueue::Pop(std::string& output) {
    if (!output.empty())
        throw std::invalid_argument("PTY input destination must be empty");
    std::lock_guard lock(impl_->mutex);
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
    return {impl_->bytes, impl_->input.size(), impl_->activity, impl_->busy_activity};
}

std::size_t TerminalInputQueue::size() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->bytes;
}

bool TerminalInputQueue::empty() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->input.empty();
}

} // namespace SLink::terminal
