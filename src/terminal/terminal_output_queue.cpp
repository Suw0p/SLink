#include "terminal/terminal_output_queue.hpp"

#include <algorithm>
#include <utility>

namespace SLink::terminal
{

TerminalOutputQueue::FlowUpdate TerminalOutputQueue::UpdatePressure() noexcept
{
    // 高低水位形成滞回区，避免队列在阈值附近频繁暂停/唤醒网络读取。
    const bool bBefore = m_bPressure;
    if (m_tClosed || m_nBytes <= kLowWater)
    {
        m_bPressure = false;
    }
    else if (m_nBytes >= kHighWater)
    {
        m_bPressure = true;
    }
    return {bBefore && !m_bPressure ? m_tResume : Resume{}, m_tPressureTrace.Observe(m_bPressure), m_nBytes};
}

void TerminalOutputQueue::Publish(const FlowUpdate &tUpdate) noexcept
{
    // 调用方先释放队列锁，再记录诊断和唤醒生产者；回调允许重入查询队列。
    core::RecordTerminalQueuePeak(tUpdate.bytes);
    tUpdate.pressure.Publish();
    Notify(tUpdate.resume);
}

void TerminalOutputQueue::Notify(const Resume &tCallback) noexcept
{
    if (tCallback)
    {
        try
        {
            (*tCallback)();
        }
        catch (...)
        {
        }
    }
}

TerminalOutputQueue::Admission TerminalOutputQueue::Push(Kind tKind, std::string_view sBytes)
{
    if (sBytes.empty())
    {
        return {};
    }
    std::unique_lock tLock(mutex_);
    if (m_tClosed)
    {
        return {};
    }
    const bool bNotify = !m_bNotificationPending;
    ++m_nOutputGeneration;
    try
    {
        if (sBytes.size() > kMaximumBytes)
        {
            m_arItems.clear();
            m_nBytes = 0;
            sBytes.remove_prefix(sBytes.size() - kMaximumBytes);
            m_bOverflow = true;
        }
        // 合并同类同编码的小块以限制分配次数；每块仍有上限，供 UI 分批解析。
        constexpr std::size_t nBlockBytes = 32U * 1024U;
        while (!sBytes.empty())
        {
            const auto tEncoding = m_tEncoding.load(std::memory_order_relaxed);
            const bool bMerge = !m_arItems.empty() && m_arItems.back().kind == tKind &&
                                m_arItems.back().encoding == tEncoding && m_arItems.back().bytes.size() < nBlockBytes;
            const auto tCount =
                (std::min)(sBytes.size(), bMerge ? nBlockBytes - m_arItems.back().bytes.size() : nBlockBytes);
            while (!m_arItems.empty() &&
                   (m_nBytes + tCount > kMaximumBytes || (!bMerge && m_arItems.size() >= kMaximumBlocks)))
            {
                m_nBytes -= m_arItems.front().bytes.size() - m_arItems.front().offset;
                m_arItems.pop_front();
                m_bOverflow = true;
            }
            if (bMerge && !m_arItems.empty())
            {
                m_arItems.back().bytes.append(sBytes.data(), tCount);
            }
            else
            {
                m_arItems.push_back({tKind, tEncoding, std::string(sBytes.substr(0, tCount))});
            }
            m_nBytes += tCount;
            sBytes.remove_prefix(tCount);
        }
        m_bNotificationPending = true;
        const auto tResume = UpdatePressure();
        tLock.unlock();
        Publish(tResume);
        return {true, bNotify};
    }
    catch (...)
    {
        // 部分块已提交时不能伪装成完整字节流；保持有界并要求调用者重新通知UI。
        m_arItems.clear();
        m_nBytes = 0;
        m_bOverflow = true;
        m_bNotificationPending = false;
        const auto tResume = UpdatePressure();
        tLock.unlock();
        Publish(tResume);
        throw;
    }
}

TerminalOutputQueue::Admission TerminalOutputQueue::ChangeEncoding(TerminalEncoding tEncoding, bool bEnqueueEvent)
{
    std::unique_lock tLock(mutex_);
    if (m_tClosed || m_tEncoding.load(std::memory_order_relaxed) == tEncoding)
    {
        return {};
    }
    // 先分配控制事件，再发布新编码；失败不能更改随后字节的编码快照。
    if (bEnqueueEvent)
    {
        m_arItems.push_back({Kind::encoding_switch, tEncoding, {}});
    }
    m_tEncoding.store(tEncoding, std::memory_order_release);
    ++m_nTransportGeneration;
    if (!bEnqueueEvent)
    {
        return {true, false};
    }
    while (m_arItems.size() > kMaximumBlocks)
    {
        m_nBytes -= m_arItems.front().bytes.size() - m_arItems.front().offset;
        m_arItems.pop_front();
        m_bOverflow = true;
    }
    const bool bNotify = !m_bNotificationPending;
    m_bNotificationPending = true;
    const auto tResume = UpdatePressure();
    tLock.unlock();
    Publish(tResume);
    return {true, bNotify};
}

bool TerminalOutputQueue::Take(Item &tItem, bool &bOverflow)
{
    FlowUpdate tResume;
    bool bHasItem{};
    {
        std::scoped_lock tLock(mutex_);
        m_bNotificationPending = true;
        bHasItem = !m_arItems.empty();
        if (bHasItem)
        {
            auto &tFront = m_arItems.front();
            const auto tAvailable = tFront.bytes.size() - tFront.offset;
            const auto tCount = (std::min)(tAvailable, kParseBytes);
            if (tCount == tAvailable)
            {
                tItem = std::move(tFront);
                m_arItems.pop_front();
            }
            else
            {
                tItem.kind = tFront.kind;
                tItem.encoding = tFront.encoding;
                tItem.bytes.assign(tFront.bytes.data() + tFront.offset, tCount);
                tItem.offset = 0;
                tFront.offset += tCount;
            }
            m_nBytes -= tCount;
        }
        bOverflow = std::exchange(m_bOverflow, false);
        tResume = UpdatePressure();
    }
    Publish(tResume);
    return bHasItem;
}

bool TerminalOutputQueue::Finish()
{
    // 与生产者共用同一把锁交接通知责任，避免“UI 判空后新输出入队”丢失唤醒。
    std::scoped_lock tLock(mutex_);
    return m_bNotificationPending = !m_arItems.empty() || m_bOverflow;
}

void TerminalOutputQueue::NotificationFailed() noexcept
{
    FlowUpdate tResume;
    {
        std::scoped_lock tLock(mutex_);
        if (m_tClosed)
        {
            return;
        }
        m_arItems.clear();
        m_nBytes = 0;
        m_bOverflow = true;
        m_bNotificationPending = false;
        tResume = UpdatePressure();
    }
    Publish(tResume);
}

void TerminalOutputQueue::Shutdown() noexcept
{
    FlowUpdate tResume;
    {
        std::scoped_lock tLock(mutex_);
        m_tClosed = true;
        m_arItems.clear();
        m_nBytes = 0;
        m_bOverflow = m_bNotificationPending = false;
        tResume = UpdatePressure();
        tResume.resume = std::move(m_tResume);
    }
    Publish(tResume);
}

void TerminalOutputQueue::SetResumeCallback(std::function<void()> tCallback)
{
    Resume tNext = tCallback ? std::make_shared<const std::function<void()>>(std::move(tCallback)) : Resume{};
    Resume previous, notify;
    {
        std::scoped_lock tLock(mutex_);
        previous = std::exchange(m_tResume, std::move(tNext));
        if (!m_bPressure || m_tClosed)
        {
            notify = m_tResume;
        }
    }
    Notify(notify);
}

bool TerminalOutputQueue::backpressured() const
{
    std::scoped_lock tLock(mutex_);
    return m_bPressure;
}
bool TerminalOutputQueue::pending() const
{
    std::scoped_lock tLock(mutex_);
    return !m_arItems.empty() || m_bOverflow;
}
TerminalOutputQueue::Statistics TerminalOutputQueue::statistics() const
{
    std::scoped_lock tLock(mutex_);
    Statistics tResult{m_nBytes, m_arItems.size()};
    for (const auto &tItem : m_arItems)
    {
        tResult.capacity_bytes += tItem.bytes.capacity();
    }
    return tResult;
}
TerminalOutputQueue::Snapshot TerminalOutputQueue::snapshot() const
{
    std::scoped_lock tLock(mutex_);
    return {m_tEncoding.load(std::memory_order_relaxed),
            m_nTransportGeneration,
            m_nOutputGeneration,
            !m_arItems.empty() || m_bOverflow};
}
TerminalEncoding TerminalOutputQueue::encoding() const noexcept
{
    return m_tEncoding.load(std::memory_order_acquire);
}
bool TerminalOutputQueue::TryEnqueueInput(const Snapshot &tExpected, const std::function<bool()> &bEnqueue)
{
    // 检查与提交在同一临界区完成，防止补全基于过期提示符发出输入。
    // bEnqueue 在锁内执行，必须短小且不能回调本输出队列。
    std::scoped_lock tLock(mutex_);
    return !m_tClosed && m_arItems.empty() && !m_bOverflow && m_nOutputGeneration == tExpected.output_generation &&
           m_nTransportGeneration == tExpected.transport_generation && bEnqueue();
}

} // namespace SLink::terminal
