#include "terminal/terminal_output_queue.hpp"

#include <algorithm>
#include <utility>

namespace SLink::terminal {

TerminalOutputQueue::FlowUpdate TerminalOutputQueue::UpdatePressure() noexcept {
    const bool before = pressure_;
    if (closed_ || bytes_ <= kLowWater)
        pressure_ = false;
    else if (bytes_ >= kHighWater)
        pressure_ = true;
    return {before && !pressure_ ? resume_ : Resume{}, pressure_trace_.Observe(pressure_), bytes_};
}

void TerminalOutputQueue::Publish(const FlowUpdate& update) noexcept {
    core::RecordTerminalQueuePeak(update.bytes);
    update.pressure.Publish();
    Notify(update.resume);
}

void TerminalOutputQueue::Notify(const Resume& callback) noexcept {
    if (callback)
        try {
            (*callback)();
        } catch (...) {}
}

TerminalOutputQueue::Admission TerminalOutputQueue::Push(Kind kind, std::string_view bytes) {
    if (bytes.empty())
        return {};
    std::unique_lock lock(mutex_);
    if (closed_)
        return {};
    const bool notify = !notification_pending_;
    ++output_generation_;
    try {
        if (bytes.size() > kMaximumBytes) {
            items_.clear();
            bytes_ = 0;
            bytes.remove_prefix(bytes.size() - kMaximumBytes);
            overflow_ = true;
        }
        constexpr std::size_t block_bytes = 32U * 1024U;
        while (!bytes.empty()) {
            const auto encoding = encoding_.load(std::memory_order_relaxed);
            const bool merge = !items_.empty() && items_.back().kind == kind &&
                               items_.back().encoding == encoding &&
                               items_.back().bytes.size() < block_bytes;
            const auto count = (std::min)(
                bytes.size(), merge ? block_bytes - items_.back().bytes.size() : block_bytes);
            while (!items_.empty() && (bytes_ + count > kMaximumBytes ||
                                       (!merge && items_.size() >= kMaximumBlocks))) {
                bytes_ -= items_.front().bytes.size() - items_.front().offset;
                items_.pop_front();
                overflow_ = true;
            }
            if (merge && !items_.empty())
                items_.back().bytes.append(bytes.data(), count);
            else
                items_.push_back({kind, encoding, std::string(bytes.substr(0, count))});
            bytes_ += count;
            bytes.remove_prefix(count);
        }
        notification_pending_ = true;
        const auto resume = UpdatePressure();
        lock.unlock();
        Publish(resume);
        return {true, notify};
    } catch (...) {
        // 部分块已提交时不能伪装成完整字节流；保持有界并要求调用者重新通知UI。
        items_.clear();
        bytes_ = 0;
        overflow_ = true;
        notification_pending_ = false;
        const auto resume = UpdatePressure();
        lock.unlock();
        Publish(resume);
        throw;
    }
}

TerminalOutputQueue::Admission TerminalOutputQueue::ChangeEncoding(TerminalEncoding encoding,
                                                                   bool enqueue_event) {
    std::unique_lock lock(mutex_);
    if (closed_ || encoding_.load(std::memory_order_relaxed) == encoding)
        return {};
    // 先分配控制事件，再发布新编码；失败不能更改随后字节的编码快照。
    if (enqueue_event)
        items_.push_back({Kind::encoding_switch, encoding, {}});
    encoding_.store(encoding, std::memory_order_release);
    ++transport_generation_;
    if (!enqueue_event)
        return {true, false};
    while (items_.size() > kMaximumBlocks) {
        bytes_ -= items_.front().bytes.size() - items_.front().offset;
        items_.pop_front();
        overflow_ = true;
    }
    const bool notify = !notification_pending_;
    notification_pending_ = true;
    const auto resume = UpdatePressure();
    lock.unlock();
    Publish(resume);
    return {true, notify};
}

bool TerminalOutputQueue::Take(Item& item, bool& overflow) {
    FlowUpdate resume;
    bool has_item{};
    {
        std::scoped_lock lock(mutex_);
        notification_pending_ = true;
        has_item = !items_.empty();
        if (has_item) {
            auto& front = items_.front();
            const auto available = front.bytes.size() - front.offset;
            const auto count = (std::min)(available, kParseBytes);
            if (count == available) {
                item = std::move(front);
                items_.pop_front();
            } else {
                item.kind = front.kind;
                item.encoding = front.encoding;
                item.bytes.assign(front.bytes.data() + front.offset, count);
                item.offset = 0;
                front.offset += count;
            }
            bytes_ -= count;
        }
        overflow = std::exchange(overflow_, false);
        resume = UpdatePressure();
    }
    Publish(resume);
    return has_item;
}

bool TerminalOutputQueue::Finish() {
    std::scoped_lock lock(mutex_);
    return notification_pending_ = !items_.empty() || overflow_;
}

void TerminalOutputQueue::NotificationFailed() noexcept {
    FlowUpdate resume;
    {
        std::scoped_lock lock(mutex_);
        if (closed_)
            return;
        items_.clear();
        bytes_ = 0;
        overflow_ = true;
        notification_pending_ = false;
        resume = UpdatePressure();
    }
    Publish(resume);
}

void TerminalOutputQueue::Shutdown() noexcept {
    FlowUpdate resume;
    {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        items_.clear();
        bytes_ = 0;
        overflow_ = notification_pending_ = false;
        resume = UpdatePressure();
        resume.resume = std::move(resume_);
    }
    Publish(resume);
}

void TerminalOutputQueue::SetResumeCallback(std::function<void()> callback) {
    Resume next =
        callback ? std::make_shared<const std::function<void()>>(std::move(callback)) : Resume{};
    Resume previous, notify;
    {
        std::scoped_lock lock(mutex_);
        previous = std::exchange(resume_, std::move(next));
        if (!pressure_ || closed_)
            notify = resume_;
    }
    Notify(notify);
}

bool TerminalOutputQueue::backpressured() const {
    std::scoped_lock lock(mutex_);
    return pressure_;
}
bool TerminalOutputQueue::pending() const {
    std::scoped_lock lock(mutex_);
    return !items_.empty() || overflow_;
}
TerminalOutputQueue::Statistics TerminalOutputQueue::statistics() const {
    std::scoped_lock lock(mutex_);
    Statistics result{bytes_, items_.size()};
    for (const auto& item : items_)
        result.capacity_bytes += item.bytes.capacity();
    return result;
}
TerminalOutputQueue::Snapshot TerminalOutputQueue::snapshot() const {
    std::scoped_lock lock(mutex_);
    return {encoding_.load(std::memory_order_relaxed),
            transport_generation_,
            output_generation_,
            !items_.empty() || overflow_};
}
TerminalEncoding TerminalOutputQueue::encoding() const noexcept {
    return encoding_.load(std::memory_order_acquire);
}
bool TerminalOutputQueue::TryEnqueueInput(const Snapshot& expected,
                                          const std::function<bool()>& enqueue) {
    std::scoped_lock lock(mutex_);
    return !closed_ && items_.empty() && !overflow_ &&
           output_generation_ == expected.output_generation &&
           transport_generation_ == expected.transport_generation && enqueue();
}

} // namespace SLink::terminal
