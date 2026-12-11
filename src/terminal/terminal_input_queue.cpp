#include "terminal/terminal_input_queue.hpp"

#include <windows.h>
#include <algorithm>
#include <deque>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace SLink::terminal
{
namespace
{
void Wipe(std::string &sBytes) noexcept
{
    if (!sBytes.empty())
    {
        SecureZeroMemory(sBytes.data(), sBytes.size());
    }
    sBytes.clear();
}
} // namespace

class TerminalInputQueue::Impl
{
public:
    explicit Impl(std::size_t nMaximum) : m_nLimit(nMaximum)
    {
        if (!m_nLimit)
        {
            throw std::invalid_argument("Terminal input limit must be positive");
        }
    }
    ~Impl()
    {
        for (auto &tQueued : m_arInput)
        {
            Wipe(tQueued);
        }
    }

    mutable std::mutex mutex;
    std::deque<std::string> m_arInput;
    const std::size_t m_nLimit;
    std::size_t m_nBytes{};
    std::uint64_t m_nActivity{};
    std::uint64_t m_nBusyActivity{};
    bool m_bInterrupt{};
    bool m_bExhausted{};
};

TerminalInputQueue::TerminalInputQueue(std::size_t nLimit) : m_pImpl(std::make_unique<Impl>(nLimit))
{
}
TerminalInputQueue::~TerminalInputQueue() = default;

bool TerminalInputQueue::Push(std::string_view sBytes, bool bInvalidatesPrompt)
{
    if (sBytes.empty())
    {
        return true;
    }
    std::lock_guard tLock(m_pImpl->mutex);
    if (sBytes.size() > m_pImpl->m_nLimit || m_pImpl->m_nBytes > m_pImpl->m_nLimit - sBytes.size() ||
        m_pImpl->m_bExhausted || m_pImpl->m_nActivity == std::numeric_limits<std::uint64_t>::max())
    {
        return false;
    }
    // 先完成可能失败的分配，再更新容量和活动代次；拒绝入队不改变既有输入。
    m_pImpl->m_arInput.emplace_back(sBytes);
    m_pImpl->m_nBytes += sBytes.size();
    ++m_pImpl->m_nActivity;
    if (bInvalidatesPrompt)
    {
        m_pImpl->m_nBusyActivity = m_pImpl->m_nActivity;
    }
    return true;
}

bool TerminalInputQueue::PushInterrupt() noexcept
{
    // Ctrl+C 不排在大段粘贴之后：丢弃尚未发送的普通输入，使用独立中断标记。
    std::lock_guard tLock(m_pImpl->mutex);
    for (auto &tBytes : m_pImpl->m_arInput)
    {
        Wipe(tBytes);
    }
    m_pImpl->m_arInput.clear();
    m_pImpl->m_nBytes = 0;
    m_pImpl->m_bInterrupt = true;
    if (m_pImpl->m_nActivity != std::numeric_limits<std::uint64_t>::max())
    {
        ++m_pImpl->m_nActivity;
    }
    else
    {
        m_pImpl->m_bExhausted = true;
    }
    m_pImpl->m_nBusyActivity = m_pImpl->m_nActivity;
    return true;
}

bool TerminalInputQueue::PopInterrupt(std::string &sOutput)
{
    if (!sOutput.empty())
    {
        throw std::invalid_argument("PTY input destination must be empty");
    }
    std::lock_guard tLock(m_pImpl->mutex);
    if (!m_pImpl->m_bInterrupt)
    {
        return false;
    }
    sOutput.assign(1, '\x03');
    m_pImpl->m_bInterrupt = false;
    return true;
}

void TerminalInputQueue::Clear() noexcept
{
    std::lock_guard tLock(m_pImpl->mutex);
    for (auto &tBytes : m_pImpl->m_arInput)
    {
        Wipe(tBytes);
    }
    m_pImpl->m_arInput.clear();
    m_pImpl->m_nBytes = 0;
    m_pImpl->m_bInterrupt = false;
}

bool TerminalInputQueue::Pop(std::string &sOutput)
{
    if (!sOutput.empty())
    {
        throw std::invalid_argument("PTY input destination must be empty");
    }
    std::lock_guard tLock(m_pImpl->mutex);
    if (m_pImpl->m_bInterrupt)
    {
        sOutput.assign(1, '\x03');
        m_pImpl->m_bInterrupt = false;
        return true;
    }
    if (m_pImpl->m_arInput.empty())
    {
        return false;
    }
    // 即使复制需要分配并抛出异常，也不改变 FIFO、容量或活动计数。
    sOutput = m_pImpl->m_arInput.front();
    Wipe(m_pImpl->m_arInput.front());
    m_pImpl->m_arInput.pop_front();
    m_pImpl->m_nBytes -= sOutput.size();
    return true;
}

TerminalInputQueue::State TerminalInputQueue::state() const
{
    std::lock_guard tLock(m_pImpl->mutex);
    return {m_pImpl->m_nBytes + (m_pImpl->m_bInterrupt ? 1U : 0U),
            m_pImpl->m_arInput.size() + (m_pImpl->m_bInterrupt ? 1U : 0U),
            m_pImpl->m_nActivity,
            m_pImpl->m_nBusyActivity,
            m_pImpl->m_bExhausted};
}

std::size_t TerminalInputQueue::size() const
{
    std::lock_guard tLock(m_pImpl->mutex);
    return m_pImpl->m_nBytes + (m_pImpl->m_bInterrupt ? 1U : 0U);
}

bool TerminalInputQueue::empty() const
{
    std::lock_guard tLock(m_pImpl->mutex);
    return m_pImpl->m_arInput.empty() && !m_pImpl->m_bInterrupt;
}

void TerminalInputPasteState::ObserveWrite(const std::string_view sBytes) noexcept
{
    // 只观察已确认写出的字节，并跨短写保存标记偏移；不把待发送数据视作已到达远端。
    constexpr std::string_view sPrefix = "\x1b[20";
    for (const char chByte : sBytes)
    {
        if (m_nMarkerOffset < sPrefix.size() && chByte == sPrefix[m_nMarkerOffset])
        {
            ++m_nMarkerOffset;
        }
        else if (m_nMarkerOffset == sPrefix.size() && (chByte == '0' || chByte == '1'))
        {
            m_bClosingMarker = chByte == '1';
            ++m_nMarkerOffset;
        }
        else if (m_nMarkerOffset == sPrefix.size() + 1 && chByte == '~')
        {
            m_bPasteOpen = !m_bClosingMarker;
            m_nMarkerOffset = 0;
        }
        else
        {
            m_nMarkerOffset = chByte == '\x1b' ? 1 : 0;
        }
    }
}

std::string_view TerminalInputPasteState::InterruptBytes() noexcept
{
    // 这里只提供待发内容。关闭标记也可能短写，必须等ObserveWrite确认完成后
    // 才更新状态，否则连续中断会把尚未完成的粘贴结束标记丢掉。
    return m_bPasteOpen ? std::string_view("\x1b[201~\x03") : std::string_view("\x03");
}

TerminalInputDispatch::~TerminalInputDispatch()
{
    Wipe(m_sPending);
}

bool TerminalInputDispatch::Prepare(TerminalInputQueue &tQueue)
{
    std::string sInterrupt;
    if (tQueue.PopInterrupt(sInterrupt))
    {
        Wipe(m_sPending);
        m_nOffset = 0;
        m_sPending.assign(m_tPaste.InterruptBytes());
    }
    else if (m_sPending.empty() && tQueue.Pop(m_sPending))
    {
        m_nOffset = 0;
        // Pop自身也可能取到刚到达的中断，不能把03当作粘贴正文。
        if (m_sPending == "\x03")
        {
            m_sPending.assign(m_tPaste.InterruptBytes());
        }
    }
    return !m_sPending.empty();
}
std::string_view TerminalInputDispatch::Next() const noexcept
{
    return std::string_view(m_sPending).substr(m_nOffset, (std::min)(std::size_t{1024}, m_sPending.size() - m_nOffset));
}
void TerminalInputDispatch::Commit(std::size_t nBytes)
{
    // 偏移只按底层实际写出数推进；剩余字节在下一轮继续发送，不能重复或跳过。
    if (nBytes > Next().size())
    {
        throw std::invalid_argument("PTY write exceeds offered chunk");
    }
    m_tPaste.ObserveWrite(std::string_view(m_sPending).substr(m_nOffset, nBytes));
    m_nOffset += nBytes;
    if (m_nOffset == m_sPending.size())
    {
        Wipe(m_sPending);
        m_nOffset = 0;
    }
}
bool TerminalInputDispatch::empty() const noexcept
{
    return m_sPending.empty();
}

} // namespace SLink::terminal
