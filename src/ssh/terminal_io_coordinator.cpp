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

namespace SLink::ssh
{
namespace
{
void Wipe(std::string &sValue) noexcept
{
    volatile char *pAt = sValue.data();
    for (std::size_t nI = 0; nI < sValue.size(); ++nI)
    {
        pAt[nI] = 0;
    }
    sValue.clear();
}
void MoveText(std::string &sTarget, std::string &sSource) noexcept
{
    const auto tOldSize = sSource.size();
    const auto *pOldData = sSource.data();
    Wipe(sTarget);
    sTarget = std::move(sSource);
    if (sSource.data() == pOldData)
    {
        // Restore only a live string's legal writable range; do not touch heap
        // storage that was transferred to target. Match the protocol's SSO wipe.
        if (sSource.capacity() < tOldSize)
        {
            std::terminate();
        }
        sSource.resize(tOldSize, '\0');
    }
    Wipe(sSource);
}
bool Read(TerminalIoKind tKind)
{
    return tKind == TerminalIoKind::PtyRead || tKind == TerminalIoKind::AuxiliaryRead;
}
bool Write(TerminalIoKind tKind)
{
    return tKind == TerminalIoKind::PtyWrite || tKind == TerminalIoKind::AuxiliaryWrite;
}
bool Auxiliary(TerminalIoKind tKind)
{
    return tKind == TerminalIoKind::AuxiliaryOpen || tKind == TerminalIoKind::AuxiliaryRead ||
           tKind == TerminalIoKind::AuxiliaryWrite || tKind == TerminalIoKind::AuxiliaryClose;
}
TerminalIoCoordinator::TimePoint Deadline(TerminalIoCoordinator::TimePoint tNow, std::chrono::milliseconds tDelay)
{
    return tNow > TerminalIoCoordinator::TimePoint::max() - tDelay ? TerminalIoCoordinator::TimePoint::max()
                                                                   : tNow + tDelay;
}
Status Error(ErrorCode tCode, const wchar_t *pText)
{
    return {tCode, pText};
}
} // namespace

TerminalIoRequest::TerminalIoRequest(TerminalIoKind tKindValue,
                                     std::uint64_t nChannelValue,
                                     std::uint64_t nTagValue,
                                     std::string_view sPayloadValue,
                                     std::size_t nReadSizeValue,
                                     bool bStderrValue,
                                     std::uint32_t nColumnsValue,
                                     std::uint32_t nRowsValue,
                                     std::chrono::milliseconds tTimeoutValue)
    : kind(tKindValue), channel(nChannelValue), user_tag(nTagValue), read_size(nReadSizeValue),
      stderr_stream(bStderrValue), columns(nColumnsValue), rows(nRowsValue), timeout(tTimeoutValue)
{
    try
    {
        payload.assign(sPayloadValue);
    }
    catch (...)
    {
        Wipe(payload);
        throw;
    }
}
TerminalIoRequest::TerminalIoRequest(const TerminalIoRequest &tOther)
    : TerminalIoRequest(tOther.kind,
                        tOther.channel,
                        tOther.user_tag,
                        tOther.payload,
                        tOther.read_size,
                        tOther.stderr_stream,
                        tOther.columns,
                        tOther.rows,
                        tOther.timeout)
{
}
TerminalIoRequest &TerminalIoRequest::operator=(const TerminalIoRequest &tOther)
{
    if (this != &tOther)
    {
        TerminalIoRequest tReplacement(tOther);
        *this = std::move(tReplacement);
    }
    return *this;
}
TerminalIoRequest::TerminalIoRequest(TerminalIoRequest &&tOther) noexcept
{
    *this = std::move(tOther);
}
TerminalIoRequest &TerminalIoRequest::operator=(TerminalIoRequest &&tOther) noexcept
{
    if (this != &tOther)
    {
        kind = tOther.kind;
        channel = tOther.channel;
        user_tag = tOther.user_tag;
        read_size = tOther.read_size;
        stderr_stream = tOther.stderr_stream;
        columns = tOther.columns;
        rows = tOther.rows;
        timeout = tOther.timeout;
        MoveText(payload, tOther.payload);
    }
    return *this;
}
TerminalIoRequest::~TerminalIoRequest()
{
    Wipe(payload);
}

TerminalIoCoordinator::Event::Event(Event &&tOther) noexcept
{
    *this = std::move(tOther);
}
TerminalIoCoordinator::Event &TerminalIoCoordinator::Event::operator=(Event &&tOther) noexcept
{
    if (this != &tOther)
    {
        kind = tOther.kind;
        operation = tOther.operation;
        ticket = tOther.ticket;
        channel = tOther.channel;
        user_tag = tOther.user_tag;
        transferred = tOther.transferred;
        eof = tOther.eof;
        MoveText(data, tOther.data);
        status = std::move(tOther.status);
    }
    return *this;
}
TerminalIoCoordinator::Event::~Event()
{
    Wipe(data);
}

class TerminalIoCoordinator::Impl
{
public:
    struct TTask
    {
        TerminalIoRequest m_tRequest;
        std::uint64_t m_nTicket{};
        std::uint64_t m_nEligibleRound{};
        std::size_t m_nCharge{};
        std::size_t m_tOffset{};
        std::size_t m_tWindow{};
        std::vector<std::byte> m_arReadBuffer;
        std::atomic_bool m_bCancelled{};
        bool m_bStarted{};
        WaitDirection m_tLastWait{WaitDirection::none};
        std::optional<TimePoint> m_tDeadline, m_tPinDeadline;
        ~TTask()
        {
            volatile std::byte *pAt = m_arReadBuffer.data();
            for (std::size_t nI = 0; nI < m_arReadBuffer.size(); ++nI)
            {
                pAt[nI] = std::byte{};
            }
        }
    };
    struct AuxiliaryState
    {
        bool m_bOpened{};
        bool m_tClosing{};
        bool m_tClosed{};
    };
    explicit Impl(Options tValue, Wake tNotify) : m_tOptions(tValue), m_tWake(std::move(tNotify))
    {
        if (!m_tOptions.maximum_requests || m_tOptions.maximum_requests > 1024 || !m_tOptions.maximum_queued_bytes ||
            m_tOptions.maximum_queued_bytes > 4 * 1024 * 1024 || !m_tOptions.maximum_payload_bytes ||
            m_tOptions.maximum_payload_bytes > 64 * 1024 || !m_tOptions.maximum_auxiliary_channels ||
            m_tOptions.maximum_auxiliary_channels > 16 || !m_tOptions.maximum_calls_per_pump ||
            m_tOptions.maximum_calls_per_pump > 128 || !m_tOptions.maximum_bytes_per_pump ||
            m_tOptions.maximum_bytes_per_pump > 4 * 1024 * 1024 || !m_tOptions.maximum_chunk_bytes ||
            m_tOptions.maximum_chunk_bytes > 64 * 1024 ||
            m_tOptions.maximum_chunk_bytes > m_tOptions.maximum_bytes_per_pump ||
            m_tOptions.native_pending_timeout <= std::chrono::milliseconds::zero() ||
            m_tOptions.native_pending_timeout > std::chrono::minutes(1) ||
            m_tOptions.auxiliary_close_timeout <= std::chrono::milliseconds::zero() ||
            m_tOptions.auxiliary_close_timeout > std::chrono::minutes(1))
        {
            throw std::invalid_argument("Invalid terminal I/O coordinator limits");
        }
    }
    Options m_tOptions;
    Wake m_tWake;
    mutable std::mutex mutex;
    std::deque<std::shared_ptr<TTask>> m_arQueue;
    std::map<std::uint64_t, std::shared_ptr<TTask>> m_arTasks;
    // Bounded identities are not automatically recycled after retirement.
    std::map<std::uint64_t, AuxiliaryState> m_arAuxiliaries;
    std::size_t m_nBytes{};
    std::uint64_t m_nNextTicket{};
    std::uint64_t m_nRound{};
    std::atomic_bool m_bFenced{};
    std::shared_ptr<TTask> m_pPinned, m_tRecovery, m_tRecoveryCause;
    Status m_tRecoveryStatus;
    std::thread::id m_tOwner;
    std::atomic_flag m_tPumping = ATOMIC_FLAG_INIT;

    void Notify() noexcept
    {
        try
        {
            if (m_tWake)
            {
                m_tWake();
            }
        }
        catch (...)
        {
        }
    }
    void Emit(Event tEvent, const Sink &tSink)
    {
        if (tSink)
        {
            tSink(std::move(tEvent));
        }
    }
    Event MakeEvent(const TTask &tTask, EventKind tKind, Status tStatus = {})
    {
        Event tEvent;
        tEvent.kind = tKind;
        tEvent.operation = tTask.m_tRequest.kind;
        tEvent.ticket = tTask.m_nTicket;
        tEvent.channel = tTask.m_tRequest.channel;
        tEvent.user_tag = tTask.m_tRequest.user_tag;
        tEvent.transferred = tTask.m_tOffset;
        tEvent.status = std::move(tStatus);
        return tEvent;
    }
    void Release(const std::shared_ptr<TTask> &pTask)
    {
        std::lock_guard tLock(mutex);
        if (m_arTasks.erase(pTask->m_nTicket))
        {
            m_nBytes -= pTask->m_nCharge;
        }
    }
    void Requeue(const std::shared_ptr<TTask> &pTask)
    {
        std::lock_guard tLock(mutex);
        m_arQueue.push_back(pTask);
    }
    std::shared_ptr<TTask> Take()
    {
        std::lock_guard tLock(mutex);
        const auto tCount = m_arQueue.size();
        for (std::size_t nI = 0; nI < tCount; ++nI)
        {
            auto tTask = std::move(m_arQueue.front());
            m_arQueue.pop_front();
            bool bEligible = tTask->m_nEligibleRound <= m_nRound;
            if (Auxiliary(tTask->m_tRequest.kind))
            {
                const auto &tState = m_arAuxiliaries.at(tTask->m_tRequest.channel);
                if ((Read(tTask->m_tRequest.kind) || Write(tTask->m_tRequest.kind)) && !tState.m_bOpened &&
                    !tState.m_tClosed && !tTask->m_bCancelled.load())
                {
                    bEligible = false;
                }
            }
            if (bEligible && Write(tTask->m_tRequest.kind))
            {
                // A native short write ends only that edge, not the logical
                // byte-stream message. Fairness must not splice a later frame
                // into its remainder. The bounded task map is in ticket order.
                for (const auto &[ticket, earlier] : m_arTasks)
                {
                    if (ticket >= tTask->m_nTicket)
                    {
                        break;
                    }
                    if (earlier->m_tRequest.kind == tTask->m_tRequest.kind &&
                        earlier->m_tRequest.channel == tTask->m_tRequest.channel)
                    {
                        bEligible = false;
                        break;
                    }
                }
            }
            if (bEligible)
            {
                return tTask;
            }
            m_arQueue.push_back(std::move(tTask));
        }
        return {};
    }
    bool ClosedAuxiliary(const TTask &tTask)
    {
        if (!Auxiliary(tTask.m_tRequest.kind))
        {
            return false;
        }
        std::lock_guard tLock(mutex);
        return m_arAuxiliaries.at(tTask.m_tRequest.channel).m_tClosed;
    }
    void AbandonUnstartedOpen(const TTask &tTask)
    {
        std::lock_guard tLock(mutex);
        auto &tState = m_arAuxiliaries.at(tTask.m_tRequest.channel);
        tState.m_tClosed = true;
        for (const auto &tRow : m_arTasks)
        {
            if (Auxiliary(tRow.second->m_tRequest.kind) && tRow.second->m_tRequest.channel == tTask.m_tRequest.channel)
            {
                tRow.second->m_bCancelled.store(true);
            }
        }
    }
    void Fence(const std::shared_ptr<TTask> &pCurrent,
               const Sink &tSink,
               const wchar_t *pMessage,
               const Status *pCause = nullptr) noexcept
    {
        if (m_bFenced.exchange(true))
        {
            return;
        }
        // Never free parameters possibly borrowed by an interrupted native op.
        if (pCurrent)
        {
            m_pPinned = pCurrent;
        }
        {
            std::lock_guard tLock(mutex);
            m_arQueue.clear();
            for (auto tIt = m_arTasks.begin(); tIt != m_arTasks.end();)
            {
                if (tIt->second == m_pPinned || tIt->second == m_tRecoveryCause)
                {
                    ++tIt;
                    continue;
                }
                m_nBytes -= tIt->second->m_nCharge;
                tIt = m_arTasks.erase(tIt);
            }
        }
        try
        {
            Event tEvent = pCurrent ? MakeEvent(*pCurrent, EventKind::Fenced) : Event{};
            tEvent.status = pCause && !*pCause ? *pCause : Error(ErrorCode::protocol_error, pMessage);
            Emit(std::move(tEvent), tSink);
        }
        catch (...)
        {
        }
    }
    void Retire(const std::shared_ptr<TTask> &pCause, TimePoint tNow, Status tStatus)
    {
        if (pCause->m_tRequest.kind == TerminalIoKind::AuxiliaryClose)
        {
            throw std::logic_error("Cannot recursively retire auxiliary close");
        }
        auto tClose = std::make_shared<TTask>();
        tClose->m_tRequest.kind = TerminalIoKind::AuxiliaryClose;
        tClose->m_tRequest.channel = pCause->m_tRequest.channel;
        tClose->m_tRequest.user_tag = pCause->m_tRequest.user_tag;
        tClose->m_nTicket = pCause->m_nTicket;
        tClose->m_tDeadline = Deadline(tNow, m_tOptions.auxiliary_close_timeout);
        {
            std::lock_guard tLock(mutex);
            m_arAuxiliaries.at(pCause->m_tRequest.channel).m_tClosing = true;
            for (const auto &tRow : m_arTasks)
            {
                if (Auxiliary(tRow.second->m_tRequest.kind) &&
                    tRow.second->m_tRequest.channel == pCause->m_tRequest.channel && tRow.second != pCause)
                {
                    tRow.second->m_bCancelled.store(true);
                }
            }
        }
        m_tRecovery = std::move(tClose);
        m_tRecoveryCause = pCause;
        m_tRecoveryStatus = std::move(tStatus);
        m_pPinned.reset();
    }
    TerminalIoOperation View(TTask &tTask)
    {
        TerminalIoOperation tOperation{
            tTask.m_tRequest.kind, tTask.m_nTicket, tTask.m_tRequest.channel, tTask.m_tRequest.user_tag};
        if (Write(tTask.m_tRequest.kind))
        {
            tOperation.input =
                std::as_bytes(std::span(tTask.m_tRequest.payload.data() + tTask.m_tOffset, tTask.m_tWindow));
        }
        if (Read(tTask.m_tRequest.kind))
        {
            tOperation.output = std::span(tTask.m_arReadBuffer).first(tTask.m_tWindow);
        }
        if (tTask.m_tRequest.kind == TerminalIoKind::AuxiliaryOpen)
        {
            tOperation.command = tTask.m_tRequest.payload;
        }
        tOperation.columns = tTask.m_tRequest.columns;
        tOperation.rows = tTask.m_tRequest.rows;
        tOperation.stderr_stream = tTask.m_tRequest.stderr_stream;
        return tOperation;
    }
    bool Valid(const TTask &tTask, const TerminalIoStep &tStep) const
    {
        if (static_cast<unsigned>(tStep.state) > static_cast<unsigned>(TerminalIoStepState::NativeFailure) ||
            static_cast<unsigned>(tStep.wait_for) > 3)
        {
            return false;
        }
        if (tStep.state != TerminalIoStepState::Complete)
        {
            return tStep.transferred == 0 && !tStep.eof &&
                   ((tStep.state != TerminalIoStepState::Yield &&
                     tStep.state != TerminalIoStepState::BusinessFailure) ||
                    tStep.wait_for == WaitDirection::none);
        }
        if (Read(tTask.m_tRequest.kind))
        {
            return tStep.transferred <= tTask.m_tWindow;
        }
        if (Write(tTask.m_tRequest.kind))
        {
            return tStep.transferred > 0 && tStep.transferred <= tTask.m_tWindow && !tStep.eof;
        }
        return tStep.transferred == 0 && !tStep.eof;
    }
};

TerminalIoCoordinator::TerminalIoCoordinator() : TerminalIoCoordinator(Options{})
{
}
TerminalIoCoordinator::TerminalIoCoordinator(Options tOptions, Wake tWake)
    : m_pImpl(std::make_unique<Impl>(tOptions, std::move(tWake)))
{
}
TerminalIoCoordinator::~TerminalIoCoordinator() = default;

std::optional<std::uint64_t> TerminalIoCoordinator::Enqueue(TerminalIoRequest tRequest)
{
    const auto tKind = tRequest.kind;
    const bool bValidKind = static_cast<unsigned>(tKind) <= static_cast<unsigned>(TerminalIoKind::Keepalive);
    const bool bValid =
        bValidKind && (tKind == TerminalIoKind::Keepalive ? tRequest.channel == 0 : tRequest.channel > 0) &&
        tRequest.timeout >= std::chrono::milliseconds::zero() && tRequest.timeout <= std::chrono::minutes(1) &&
        tRequest.payload.size() <= m_pImpl->m_tOptions.maximum_payload_bytes &&
        ((Write(tKind) || tKind == TerminalIoKind::AuxiliaryOpen) ? !tRequest.payload.empty()
                                                                  : tRequest.payload.empty()) &&
        (tKind != TerminalIoKind::AuxiliaryOpen || tRequest.payload.find('\0') == std::string::npos) &&
        (!Read(tKind) || (tRequest.read_size > 0 && tRequest.read_size <= m_pImpl->m_tOptions.maximum_chunk_bytes)) &&
        (Read(tKind) || !tRequest.stderr_stream) &&
        (tKind != TerminalIoKind::Resize || (tRequest.columns > 0 && tRequest.rows > 0 &&
                                             tRequest.columns <= 0x7fffffffU && tRequest.rows <= 0x7fffffffU));
    if (!bValid)
    {
        Wipe(tRequest.payload);
        return {};
    }
    auto tTask = std::make_shared<Impl::TTask>();
    tTask->m_tRequest = std::move(tRequest);
    if (Read(tKind))
    {
        tTask->m_arReadBuffer.resize(tTask->m_tRequest.read_size);
    }
    tTask->m_nCharge = 128 + tTask->m_tRequest.payload.size() + tTask->m_arReadBuffer.size();
    std::uint64_t nTicket{};
    {
        std::lock_guard tLock(m_pImpl->mutex);
        if (m_pImpl->m_bFenced.load() || m_pImpl->m_arTasks.size() >= m_pImpl->m_tOptions.maximum_requests ||
            tTask->m_nCharge > m_pImpl->m_tOptions.maximum_queued_bytes -
                                   std::min(m_pImpl->m_nBytes, m_pImpl->m_tOptions.maximum_queued_bytes) ||
            m_pImpl->m_nNextTicket == std::numeric_limits<std::uint64_t>::max())
        {
            return {};
        }
        bool inserted_auxiliary{}, marked_closing{};
        if (Auxiliary(tKind))
        {
            const auto tFound = m_pImpl->m_arAuxiliaries.find(tTask->m_tRequest.channel);
            if (tKind == TerminalIoKind::AuxiliaryOpen)
            {
                if (tFound != m_pImpl->m_arAuxiliaries.end() ||
                    m_pImpl->m_arAuxiliaries.size() >= m_pImpl->m_tOptions.maximum_auxiliary_channels)
                {
                    return {};
                }
                m_pImpl->m_arAuxiliaries.emplace(tTask->m_tRequest.channel, Impl::AuxiliaryState{});
                inserted_auxiliary = true;
            }
            else
            {
                if (tFound == m_pImpl->m_arAuxiliaries.end() || tFound->second.m_tClosed || tFound->second.m_tClosing)
                {
                    return {};
                }
                if (tKind == TerminalIoKind::AuxiliaryClose)
                {
                    tFound->second.m_tClosing = true;
                    marked_closing = true;
                }
            }
        }
        nTicket = tTask->m_nTicket = ++m_pImpl->m_nNextTicket;
        try
        {
            m_pImpl->m_arTasks.emplace(nTicket, tTask);
            m_pImpl->m_arQueue.push_back(tTask);
        }
        catch (...)
        {
            m_pImpl->m_arTasks.erase(nTicket);
            if (inserted_auxiliary)
            {
                m_pImpl->m_arAuxiliaries.erase(tTask->m_tRequest.channel);
            }
            else if (marked_closing)
            {
                m_pImpl->m_arAuxiliaries.at(tTask->m_tRequest.channel).m_tClosing = false;
            }
            throw;
        }
        m_pImpl->m_nBytes += tTask->m_nCharge;
    }
    m_pImpl->Notify();
    return nTicket;
}
bool TerminalIoCoordinator::Cancel(std::uint64_t nTicket)
{
    {
        std::lock_guard tLock(m_pImpl->mutex);
        const auto tFound = m_pImpl->m_arTasks.find(nTicket);
        if (tFound == m_pImpl->m_arTasks.end() || m_pImpl->m_bFenced.load())
        {
            return false;
        }
        tFound->second->m_bCancelled.store(true);
    }
    m_pImpl->Notify();
    return true;
}
bool TerminalIoCoordinator::fenced() const noexcept
{
    return m_pImpl->m_bFenced.load();
}
std::size_t TerminalIoCoordinator::queued_count() const
{
    std::lock_guard tLock(m_pImpl->mutex);
    return m_pImpl->m_arTasks.size();
}
std::size_t TerminalIoCoordinator::queued_bytes() const
{
    std::lock_guard tLock(m_pImpl->mutex);
    return m_pImpl->m_nBytes;
}

TerminalIoCoordinator::Progress
TerminalIoCoordinator::Pump(ITerminalIoBackend &tBackend, TimePoint tNow, const Sink &tSink)
{
    if (m_pImpl->m_tPumping.test_and_set(std::memory_order_acquire))
    {
        throw std::logic_error("Terminal I/O Pump requires one non-reentrant Reactor owner");
    }
    struct TReset
    {
        std::atomic_flag &m_tValue;
        ~TReset()
        {
            m_tValue.clear(std::memory_order_release);
        }
    } tReset{m_pImpl->m_tPumping};
    if (m_pImpl->m_tOwner != std::thread::id{} && m_pImpl->m_tOwner != std::this_thread::get_id())
    {
        throw std::logic_error("Terminal I/O Pump requires one non-reentrant Reactor owner");
    }
    m_pImpl->m_tOwner = std::this_thread::get_id();
    Progress tProgress;
    std::shared_ptr<Impl::TTask> pCurrent;
    try
    {
        if (++m_pImpl->m_nRound == 0)
        {
            m_pImpl->Fence({}, tSink, L"Terminal I/O scheduling epoch exhausted.");
        }
        while (!m_pImpl->m_bFenced.load() && tProgress.work_items < m_pImpl->m_tOptions.maximum_calls_per_pump &&
               tProgress.bytes < m_pImpl->m_tOptions.maximum_bytes_per_pump)
        {
            pCurrent = m_pImpl->m_tRecovery ? m_pImpl->m_tRecovery
                       : m_pImpl->m_pPinned ? m_pImpl->m_pPinned
                                            : m_pImpl->Take();
            if (!pCurrent)
            {
                break;
            }
            ++tProgress.work_items;
            const bool bRecovering = pCurrent == m_pImpl->m_tRecovery;
            const bool bWasPinned = pCurrent == m_pImpl->m_pPinned;
            const bool bExpired = (pCurrent->m_tDeadline && tNow >= *pCurrent->m_tDeadline) ||
                                  (pCurrent->m_tPinDeadline && tNow >= *pCurrent->m_tPinDeadline);
            if (bExpired)
            {
                if (bWasPinned || bRecovering || pCurrent->m_tRequest.kind == TerminalIoKind::AuxiliaryClose)
                {
                    m_pImpl->Fence(
                        pCurrent, tSink, L"Native I/O or auxiliary close deadline left an unresolved operation.");
                    break;
                }
                if (Auxiliary(pCurrent->m_tRequest.kind) && pCurrent->m_bStarted)
                {
                    m_pImpl->Retire(pCurrent, tNow, Error(ErrorCode::network_error, L"Auxiliary operation timed out."));
                }
                else
                {
                    m_pImpl->Emit(m_pImpl->MakeEvent(*pCurrent,
                                                     EventKind::Cancelled,
                                                     Error(ErrorCode::cancelled, L"Queued I/O deadline expired.")),
                                  tSink);
                    m_pImpl->Release(pCurrent);
                }
                continue;
            }
            const bool bAuxClosed = m_pImpl->ClosedAuxiliary(*pCurrent);
            if (!bRecovering && !bWasPinned &&
                ((pCurrent->m_bCancelled.load() && pCurrent->m_tRequest.kind != TerminalIoKind::AuxiliaryClose) ||
                 bAuxClosed))
            {
                if (Auxiliary(pCurrent->m_tRequest.kind) && pCurrent->m_bStarted &&
                    pCurrent->m_tRequest.kind != TerminalIoKind::AuxiliaryClose && !bAuxClosed)
                {
                    m_pImpl->Retire(pCurrent, tNow, Error(ErrorCode::cancelled, L"Auxiliary I/O was cancelled."));
                }
                else
                {
                    if (pCurrent->m_tRequest.kind == TerminalIoKind::AuxiliaryOpen && !pCurrent->m_bStarted &&
                        !bAuxClosed)
                    {
                        m_pImpl->AbandonUnstartedOpen(*pCurrent);
                    }
                    m_pImpl->Emit(m_pImpl->MakeEvent(*pCurrent,
                                                     EventKind::Cancelled,
                                                     Error(ErrorCode::cancelled, L"Queued I/O was cancelled.")),
                                  tSink);
                    m_pImpl->Release(pCurrent);
                }
                continue;
            }
            if (!pCurrent->m_bStarted)
            {
                pCurrent->m_bStarted = true;
                if (pCurrent->m_tRequest.timeout.count())
                {
                    pCurrent->m_tDeadline = Deadline(tNow, pCurrent->m_tRequest.timeout);
                }
                if (pCurrent->m_tRequest.kind == TerminalIoKind::AuxiliaryClose)
                {
                    const auto tCloseDeadline = Deadline(tNow, m_pImpl->m_tOptions.auxiliary_close_timeout);
                    if (!pCurrent->m_tDeadline || tCloseDeadline < *pCurrent->m_tDeadline)
                    {
                        pCurrent->m_tDeadline = tCloseDeadline;
                    }
                }
            }
            if (!pCurrent->m_tWindow && (Read(pCurrent->m_tRequest.kind) || Write(pCurrent->m_tRequest.kind)))
            {
                const auto tSize = Read(pCurrent->m_tRequest.kind)
                                       ? pCurrent->m_arReadBuffer.size()
                                       : pCurrent->m_tRequest.payload.size() - pCurrent->m_tOffset;
                pCurrent->m_tWindow = std::min({tSize,
                                                m_pImpl->m_tOptions.maximum_chunk_bytes,
                                                m_pImpl->m_tOptions.maximum_bytes_per_pump - tProgress.bytes});
            }
            ++tProgress.calls;
            const auto tStep = tBackend.Step(m_pImpl->View(*pCurrent));
            if (!m_pImpl->Valid(*pCurrent, tStep))
            {
                m_pImpl->Fence(pCurrent, tSink, L"Backend returned an unprovable terminal I/O result.");
                break;
            }
            tProgress.bytes += tStep.transferred;
            tProgress.wait_for = tProgress.wait_for | tStep.wait_for;
            if (tStep.state == TerminalIoStepState::NativeFailure ||
                (tStep.state == TerminalIoStepState::BusinessFailure &&
                 (!tStep.native_operation_finished || !Auxiliary(pCurrent->m_tRequest.kind) ||
                  pCurrent->m_tRequest.kind == TerminalIoKind::AuxiliaryClose)))
            {
                m_pImpl->Fence(pCurrent,
                               tSink,
                               L"Native failure or unknown pending state fenced shared SSH.",
                               tStep.state == TerminalIoStepState::NativeFailure ? &tStep.cause : nullptr);
                break;
            }
            if (tStep.state == TerminalIoStepState::BusinessFailure)
            {
                m_pImpl->Retire(pCurrent, tNow, Error(ErrorCode::protocol_error, L"Auxiliary feature failed."));
                tProgress.made_progress = true;
                continue;
            }
            if (tStep.state == TerminalIoStepState::Blocked)
            {
                pCurrent->m_tLastWait = tStep.wait_for;
                if (Read(pCurrent->m_tRequest.kind) && tStep.wait_for == WaitDirection::read)
                {
                    m_pImpl->m_pPinned.reset();
                    pCurrent->m_tPinDeadline.reset();
                    pCurrent->m_nEligibleRound = m_pImpl->m_nRound + 1;
                    m_pImpl->Requeue(pCurrent);
                }
                else
                {
                    m_pImpl->m_pPinned = pCurrent;
                    if (!pCurrent->m_tPinDeadline)
                    {
                        pCurrent->m_tPinDeadline = Deadline(tNow, m_pImpl->m_tOptions.native_pending_timeout);
                    }
                }
                // A blocked native operation is never retried in a tight loop.
                if (m_pImpl->m_pPinned || bRecovering)
                {
                    break;
                }
                continue;
            }
            m_pImpl->m_pPinned.reset();
            pCurrent->m_tPinDeadline.reset();
            pCurrent->m_tLastWait = WaitDirection::none;
            tProgress.made_progress = true;
            if (tStep.state == TerminalIoStepState::Yield)
            {
                tProgress.yielded = true;
                if (!bRecovering)
                {
                    pCurrent->m_nEligibleRound = m_pImpl->m_nRound + 1;
                    m_pImpl->Requeue(pCurrent);
                }
                continue;
            }
            if (bRecovering)
            {
                {
                    std::lock_guard tLock(m_pImpl->mutex);
                    auto &tState = m_pImpl->m_arAuxiliaries.at(pCurrent->m_tRequest.channel);
                    tState.m_bOpened = false;
                    tState.m_tClosed = true;
                }
                auto tCause = m_pImpl->m_tRecoveryCause;
                auto tEvent = m_pImpl->MakeEvent(*tCause, EventKind::AuxiliaryRetired, m_pImpl->m_tRecoveryStatus);
                m_pImpl->m_tRecovery.reset();
                m_pImpl->m_tRecoveryCause.reset();
                m_pImpl->Emit(std::move(tEvent), tSink);
                m_pImpl->Release(tCause);
                continue;
            }
            if (pCurrent->m_tRequest.kind == TerminalIoKind::AuxiliaryOpen ||
                pCurrent->m_tRequest.kind == TerminalIoKind::AuxiliaryClose)
            {
                std::lock_guard tLock(m_pImpl->mutex);
                auto &tState = m_pImpl->m_arAuxiliaries.at(pCurrent->m_tRequest.channel);
                tState.m_bOpened = pCurrent->m_tRequest.kind == TerminalIoKind::AuxiliaryOpen;
                tState.m_tClosed = !tState.m_bOpened;
            }
            if (Write(pCurrent->m_tRequest.kind))
            {
                pCurrent->m_tOffset += tStep.transferred;
                pCurrent->m_tWindow = 0;
                if (!pCurrent->m_bCancelled.load() && pCurrent->m_tOffset != pCurrent->m_tRequest.payload.size())
                {
                    m_pImpl->Requeue(pCurrent);
                    continue;
                }
            }
            if (pCurrent->m_bCancelled.load() && Auxiliary(pCurrent->m_tRequest.kind) &&
                pCurrent->m_tRequest.kind != TerminalIoKind::AuxiliaryClose)
            {
                m_pImpl->Retire(pCurrent, tNow, Error(ErrorCode::cancelled, L"Auxiliary I/O was cancelled."));
                continue;
            }
            auto tEvent = m_pImpl->MakeEvent(*pCurrent,
                                             pCurrent->m_bCancelled.load()     ? EventKind::Cancelled
                                             : Read(pCurrent->m_tRequest.kind) ? EventKind::Read
                                                                               : EventKind::Completed);
            if (pCurrent->m_bCancelled.load())
            {
                tEvent.status = Error(ErrorCode::cancelled, L"I/O cancellation completed after its native operation.");
            }
            if (Read(pCurrent->m_tRequest.kind) && !pCurrent->m_bCancelled.load())
            {
                tEvent.data.assign(reinterpret_cast<const char *>(pCurrent->m_arReadBuffer.data()), tStep.transferred);
                tEvent.transferred = tStep.transferred;
                tEvent.eof = tStep.eof;
            }
            m_pImpl->Emit(std::move(tEvent), tSink);
            if (pCurrent->m_tRequest.kind == TerminalIoKind::AuxiliaryRead && tStep.eof)
            {
                m_pImpl->Retire(pCurrent, tNow, Error(ErrorCode::network_error, L"Auxiliary stream reached EOF."));
            }
            else
            {
                m_pImpl->Release(pCurrent);
            }
        }
    }
    catch (...)
    {
        m_pImpl->Fence(pCurrent, tSink, L"Terminal I/O backend or event delivery failed with unknown state.");
    }
    const auto tGateOwner = m_pImpl->m_pPinned ? m_pImpl->m_pPinned : m_pImpl->m_tRecovery;
    tProgress.wait_for = WaitDirection::none;
    {
        std::lock_guard tLock(m_pImpl->mutex);
        for (const auto &tRow : m_pImpl->m_arTasks)
        {
            if (tRow.second == m_pImpl->m_tRecoveryCause)
            {
                continue;
            }
            if (tGateOwner && tRow.second != tGateOwner)
            {
                continue;
            }
            const auto &tTask = *tRow.second;
            for (const auto tDeadline : {tTask.m_tDeadline, tTask.m_tPinDeadline})
            {
                if (tDeadline && (!tProgress.next_deadline || *tDeadline < *tProgress.next_deadline))
                {
                    tProgress.next_deadline = tDeadline;
                }
            }
            if (!tGateOwner)
            {
                tProgress.wait_for = tProgress.wait_for | tTask.m_tLastWait;
            }
        }
    }
    if (tGateOwner)
    {
        tProgress.wait_for = tGateOwner->m_tLastWait;
        for (const auto tDeadline : {tGateOwner->m_tDeadline, tGateOwner->m_tPinDeadline})
        {
            if (tDeadline && (!tProgress.next_deadline || *tDeadline < *tProgress.next_deadline))
            {
                tProgress.next_deadline = tDeadline;
            }
        }
    }
    tProgress.pinned = static_cast<bool>(m_pImpl->m_pPinned);
    tProgress.retiring = static_cast<bool>(m_pImpl->m_tRecovery);
    tProgress.fenced = m_pImpl->m_bFenced.load();
    return tProgress;
}

} // namespace SLink::ssh
