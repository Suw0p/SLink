#include "ssh/terminal_ssh_backend.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace SLink::ssh
{
namespace
{
void Wipe(std::string &sText) noexcept
{
    volatile char *pAt = sText.data();
    for (std::size_t nN = 0; nN < sText.size(); ++nN)
    {
        pAt[nN] = 0;
    }
    sText.clear();
}
bool Read(TerminalIoKind tKind)
{
    return tKind == TerminalIoKind::PtyRead || tKind == TerminalIoKind::AuxiliaryRead;
}
TerminalIoStep NativeFailure(Status tCause = {})
{
    TerminalIoStep tResult{TerminalIoStepState::NativeFailure};
    tResult.cause = std::move(tCause);
    return tResult;
}
TerminalIoStep Rejected()
{
    return {TerminalIoStepState::BusinessFailure, WaitDirection::none, 0, false, true};
}
} // namespace

class TerminalSshBackend::Impl
{
public:
    explicit Impl(std::shared_ptr<SshSession> pValue) : session(std::move(pValue)), m_tOwner(std::this_thread::get_id())
    {
    }
    struct Auxiliary
    {
        std::unique_ptr<AuxiliaryChannel> m_pChannel;
        bool m_bRejected{};
        bool m_tClosed{};
    };
    struct Pending
    {
        TerminalIoOperation m_tView;
        std::string m_sInput, m_tCommand;
        explicit Pending(const TerminalIoOperation &tOperation) : m_tView(tOperation)
        {
            try
            {
                if (!tOperation.input.empty())
                {
                    m_sInput.assign(reinterpret_cast<const char *>(tOperation.input.data()), tOperation.input.size());
                }
                m_tCommand.assign(tOperation.command);
            }
            catch (...)
            {
                Wipe(m_sInput);
                Wipe(m_tCommand);
                throw;
            }
        }
        ~Pending()
        {
            Wipe(m_sInput);
            Wipe(m_tCommand);
        }
        bool Matches(const TerminalIoOperation &tOther) const
        {
            return m_tView.kind == tOther.kind && m_tView.ticket == tOther.ticket &&
                   m_tView.channel == tOther.channel && m_tView.user_tag == tOther.user_tag &&
                   m_tView.input.data() == tOther.input.data() && m_tView.input.size() == tOther.input.size() &&
                   m_tView.output.data() == tOther.output.data() && m_tView.output.size() == tOther.output.size() &&
                   m_tView.command.data() == tOther.command.data() && m_tView.command.size() == tOther.command.size() &&
                   m_tView.columns == tOther.columns && m_tView.rows == tOther.rows &&
                   m_tView.stderr_stream == tOther.stderr_stream &&
                   (tOther.input.empty()
                        ? m_sInput.empty()
                        : std::equal(tOther.input.begin(),
                                     tOther.input.end(),
                                     reinterpret_cast<const std::byte *>(m_sInput.data()),
                                     reinterpret_cast<const std::byte *>(m_sInput.data() + m_sInput.size()))) &&
                   tOther.command == m_tCommand;
        }
    };
    std::shared_ptr<SshSession> session;
    std::thread::id m_tOwner;
    std::map<std::uint64_t, std::unique_ptr<ShellChannel>> m_arPtys;
    std::map<std::uint64_t, Auxiliary> m_arAuxiliaries;
    std::unique_ptr<Pending> m_pPending;
    bool m_bFenced{};

    bool Owner() const
    {
        return m_tOwner == std::this_thread::get_id() && session->is_owner_thread();
    }
    TerminalIoStep Fail(Status tCause = {})
    {
        m_bFenced = true;
        return NativeFailure(std::move(tCause));
    }
    TerminalIoStep Advance(const Result<AsyncProgress> &tResult, bool bNativeBusy = true)
    {
        if (!tResult)
        {
            return NativeFailure(tResult.status());
        }
        if (tResult.value().state == AsyncState::complete)
        {
            return {};
        }
        return {bNativeBusy ? TerminalIoStepState::Blocked : TerminalIoStepState::Yield,
                bNativeBusy ? tResult.value().wait_for : WaitDirection::none};
    }
    TerminalIoStep Io(const Result<ChannelIo> &tResult, bool bReading)
    {
        if (!tResult)
        {
            return NativeFailure(tResult.status());
        }
        const auto tValue = tResult.value();
        if (tValue.transferred || tValue.eof)
        {
            return {TerminalIoStepState::Complete, WaitDirection::none, tValue.transferred, tValue.eof};
        }
        if (tValue.would_block == WaitDirection::none)
        {
            return NativeFailure();
        }
        (void)bReading;
        return {TerminalIoStepState::Blocked, tValue.would_block};
    }
    TerminalIoStep Dispatch(const TerminalIoOperation &tOperation)
    {
        using Kind = TerminalIoKind;
        const auto tPty = m_arPtys.find(tOperation.channel);
        switch (tOperation.kind)
        {
        case Kind::PtyRead:
            if (tPty == m_arPtys.end() || tOperation.output.empty())
            {
                return NativeFailure();
            }
            return Io(tPty->second->read(tOperation.output, tOperation.stderr_stream), true);
        case Kind::PtyWrite:
            if (tPty == m_arPtys.end() || tOperation.input.empty())
            {
                return NativeFailure();
            }
            return Io(tPty->second->write(tOperation.input), false);
        case Kind::Resize:
            if (tPty == m_arPtys.end())
            {
                return NativeFailure();
            }
            return Advance(tPty->second->advance_resize_pty(tOperation.columns, tOperation.rows));
        case Kind::Keepalive:
            if (tOperation.channel != 0)
            {
                return NativeFailure();
            }
            return Advance(session->advance_keepalive());
        case Kind::AuxiliaryOpen:
        {
            auto tFound = m_arAuxiliaries.find(tOperation.channel);
            if (tFound == m_arAuxiliaries.end())
            {
                if (m_arAuxiliaries.size() >= 16)
                {
                    return NativeFailure(); // Coordinator's bounded identity ceiling.
                }
                tFound = m_arAuxiliaries.emplace(tOperation.channel, Auxiliary{}).first;
                auto tCreated = session->create_auxiliary_channel(std::string(tOperation.command));
                if (!tCreated)
                {
                    if (tCreated.status().code() == ErrorCode::invalid_argument ||
                        tCreated.status().code() == ErrorCode::conflict)
                    {
                        tFound->second.m_bRejected = true;
                        return Rejected();
                    }
                    return NativeFailure();
                }
                tFound->second.m_pChannel = std::move(tCreated).value();
            }
            auto &tValue = tFound->second;
            if (tValue.m_tClosed || tValue.m_bRejected || !tValue.m_pChannel)
            {
                return NativeFailure();
            }
            const auto tProgress = tValue.m_pChannel->advance_open();
            if (!tProgress && tValue.m_pChannel->rejected() && !tValue.m_pChannel->busy())
            {
                tValue.m_bRejected = true;
                return Rejected(); // Explicit completed open/exec denial, never a mapped generic
                                   // error.
            }
            return Advance(tProgress, tValue.m_pChannel->busy());
        }
        case Kind::AuxiliaryRead:
        case Kind::AuxiliaryWrite:
        {
            const auto tFound = m_arAuxiliaries.find(tOperation.channel);
            if (tFound == m_arAuxiliaries.end() || !tFound->second.m_pChannel || tFound->second.m_tClosed ||
                tFound->second.m_bRejected)
            {
                return NativeFailure();
            }
            if (tOperation.kind == Kind::AuxiliaryRead)
            {
                if (tOperation.output.empty())
                {
                    return NativeFailure();
                }
                return Io(tFound->second.m_pChannel->read(tOperation.output, tOperation.stderr_stream), true);
            }
            if (tOperation.input.empty())
            {
                return NativeFailure();
            }
            return Io(tFound->second.m_pChannel->write(tOperation.input), false);
        }
        case Kind::AuxiliaryClose:
        {
            const auto tFound = m_arAuxiliaries.find(tOperation.channel);
            if (tFound == m_arAuxiliaries.end())
            {
                return NativeFailure();
            }
            auto &tValue = tFound->second;
            if (tValue.m_tClosed)
            {
                return {};
            }
            if (!tValue.m_pChannel)
            {
                if (!tValue.m_bRejected)
                {
                    return NativeFailure();
                }
                tValue.m_tClosed = true;
                return {}; // Rejected pure create: there never was a raw native channel.
            }
            if (const auto tStatus = tValue.m_pChannel->request_close(); !tStatus)
            {
                return NativeFailure(tStatus);
            }
            const auto tProgress = tValue.m_pChannel->advance_close();
            if (tProgress && tProgress.value().state == AsyncState::complete)
            {
                if (!tValue.m_pChannel->closed() || tValue.m_pChannel->busy())
                {
                    return NativeFailure();
                }
                tValue.m_tClosed = true;
                tValue.m_pChannel.reset(); // Raw was actually freed before wrapper disposal.
                return {};
            }
            return Advance(tProgress, tValue.m_pChannel->busy());
        }
        }
        return NativeFailure();
    }
};

TerminalSshBackend::TerminalSshBackend(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
Result<std::unique_ptr<TerminalSshBackend>> TerminalSshBackend::Create(std::shared_ptr<SshSession> pSession)
{
    if (!pSession || !pSession->is_owner_thread() || !pSession->authenticated() || pSession->native_closed())
    {
        return Status{ErrorCode::invalid_argument, L"Terminal SSH backend requires a live owner-thread Session."};
    }
    return std::unique_ptr<TerminalSshBackend>(new TerminalSshBackend(std::make_unique<Impl>(std::move(pSession))));
}
TerminalSshBackend::~TerminalSshBackend()
{
    // Correct Runtime ownership calls this on its Reactor. Session's own guards
    // refuse off-owner native cleanup rather than entering libssh2 from the UI.
    try
    {
        (void)Abandon();
    }
    catch (...)
    {
    }
}
Status TerminalSshBackend::AttachPty(std::uint64_t nId, std::unique_ptr<ShellChannel> &pChannel)
{
    if (!m_pImpl->Owner() || m_pImpl->m_bFenced || m_pImpl->session->native_closed() || !nId || !pChannel ||
        !pChannel->belongs_to(*m_pImpl->session) || m_pImpl->m_arPtys.size() >= 16 || m_pImpl->m_arPtys.contains(nId))
    {
        return {ErrorCode::invalid_argument, L"Invalid owner or duplicate terminal SSH channel."};
    }
    const auto tInserted = m_pImpl->m_arPtys.try_emplace(nId);
    tInserted.first->second = std::move(pChannel);
    return Status::ok();
}
TerminalIoStep TerminalSshBackend::Step(const TerminalIoOperation &tOperation)
{
    if (!m_pImpl->Owner() || m_pImpl->m_bFenced || !m_pImpl->session->authenticated() ||
        m_pImpl->session->native_closed() || !tOperation.ticket)
    {
        return m_pImpl->Fail();
    }
    if (m_pImpl->m_pPending && !m_pImpl->m_pPending->Matches(tOperation))
    {
        return m_pImpl->Fail();
    }
    std::unique_ptr<Impl::Pending> pCandidate;
    TerminalIoStep tResult;
    try
    {
        if (!m_pImpl->m_pPending)
        {
            pCandidate = std::make_unique<Impl::Pending>(tOperation);
        }
        tResult = m_pImpl->Dispatch(tOperation);
    }
    catch (...)
    {
        if (pCandidate)
        {
            m_pImpl->m_pPending = std::move(pCandidate);
        }
        m_pImpl->m_bFenced = true;
        throw; // Coordinator fences and retains its original operation buffers.
    }
    if (tResult.state == TerminalIoStepState::NativeFailure)
    {
        if (pCandidate)
        {
            m_pImpl->m_pPending = std::move(pCandidate);
        }
        return m_pImpl->Fail(std::move(tResult.cause));
    }
    if (tResult.state == TerminalIoStepState::Blocked &&
        !(Read(tOperation.kind) && tResult.wait_for == WaitDirection::read))
    {
        if (pCandidate)
        {
            m_pImpl->m_pPending = std::move(pCandidate);
        }
    }
    else
    {
        m_pImpl->m_pPending.reset();
    }
    return tResult;
}
Status TerminalSshBackend::Abandon()
{
    if (!m_pImpl->Owner())
    {
        return {ErrorCode::invalid_argument, L"SSH backend finalization requires its owner thread."};
    }
    m_pImpl->m_bFenced = true;
    const auto tStatus = m_pImpl->session->abandon();
    if (!tStatus || !m_pImpl->session->native_closed())
    {
        return tStatus ? Status{ErrorCode::protocol_error, L"SSH backend native close was not confirmed."} : tStatus;
    }
    m_pImpl->m_pPending.reset();
    m_pImpl->m_arAuxiliaries.clear();
    m_pImpl->m_arPtys.clear();
    return Status::ok();
}
bool TerminalSshBackend::NativeClosed() const noexcept
{
    return m_pImpl->session->native_closed();
}
bool TerminalSshBackend::fenced() const noexcept
{
    return m_pImpl->m_bFenced;
}

class TerminalPtyPump::Impl
{
public:
    static constexpr auto tKKeepaliveInterval = std::chrono::seconds(60);
    static TerminalIoCoordinator::Options Options(std::chrono::milliseconds tTimeout)
    {
        TerminalIoCoordinator::Options tOptions;
        tOptions.maximum_requests = 64; // Aux quota leaves 5 ordinary PTY slots.
        tOptions.maximum_chunk_bytes = kMaximumWrite;
        tOptions.native_pending_timeout =
            std::clamp(tTimeout,
                       std::chrono::milliseconds(1),
                       std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::minutes(1)));
        return tOptions;
    }
    static TimePoint Later(TimePoint tNow)
    {
        return tNow > TimePoint::max() - tKKeepaliveInterval ? TimePoint::max() : tNow + tKKeepaliveInterval;
    }
    Impl(std::unique_ptr<ITerminalIoBackend> pValue, std::chrono::milliseconds tTimeout, TimePoint tNow)
        : m_tCoordinator(Options(tTimeout)), m_pBackend(std::move(pValue)), m_tNextKeepalive(Later(tNow))
    {
        if (!m_pBackend)
        {
            throw std::invalid_argument("PTY pump requires an SSH backend");
        }
    }
    // Reverse member destruction is intentional: a successfully finalized
    // backend is disposed before the coordinator's formerly borrowed buffers.
    TerminalIoCoordinator m_tCoordinator;
    std::unique_ptr<ITerminalIoBackend> m_pBackend;
    const std::thread::id m_tOwner{std::this_thread::get_id()};
    std::array<std::uint64_t, 2> m_arReads{};
    std::array<bool, 2> m_arReadEof{};
    struct TAuxiliaryTicket
    {
        std::uint64_t m_nTicket{};
        std::size_t m_nCharge{};
    };
    std::array<TAuxiliaryTicket, 32> m_arAuxiliary;
    std::size_t m_nAuxiliaryBytes{};
    std::uint64_t m_nWrite{};
    std::uint64_t m_tResize{};
    std::uint64_t m_nKeepalive{};
    std::size_t m_nWriteSize{};
    std::optional<std::pair<std::uint32_t, std::uint32_t>> m_nDesiredResize;
    TimePoint m_tNextKeepalive;
    Status m_tFailure;
    bool m_bStopped{};
    bool m_bUsefulProgress{};
    bool m_bInputPaused{};
    bool m_bOutputPaused{};

    bool Owner() const noexcept
    {
        return m_tOwner == std::this_thread::get_id();
    }
    static Status Rejected()
    {
        return {ErrorCode::protocol_error, L"Terminal I/O queue rejected a bounded PTY request."};
    }
    void Add(TerminalIoRequest tRequest, std::uint64_t &nTicket)
    {
        const auto tAccepted = m_tCoordinator.Enqueue(std::move(tRequest));
        if (!tAccepted)
        {
            throw std::runtime_error("PTY scheduling queue rejected a bounded request");
        }
        nTicket = *tAccepted;
    }
    void Schedule(TimePoint tNow)
    {
        for (std::size_t nStream = 0; nStream < m_arReads.size(); ++nStream)
        {
            if (m_bOutputPaused)
            {
                break;
            }
            if (m_arReads[nStream] || m_arReadEof[nStream])
            {
                continue;
            }
            Add({TerminalIoKind::PtyRead, 1, nStream + 1, {}, kReadSize, nStream != 0}, m_arReads[nStream]);
        }
        if (!m_tResize && m_nDesiredResize)
        {
            const auto [columns, rows] = *m_nDesiredResize;
            Add({TerminalIoKind::Resize, 1, 0, {}, kReadSize, false, columns, rows}, m_tResize);
            m_nDesiredResize.reset();
        }
        if (!m_nKeepalive && tNow >= m_tNextKeepalive)
        {
            Add({TerminalIoKind::Keepalive}, m_nKeepalive);
        }
    }
    static bool Auxiliary(TerminalIoKind tKind) noexcept
    {
        return tKind == TerminalIoKind::AuxiliaryOpen || tKind == TerminalIoKind::AuxiliaryRead ||
               tKind == TerminalIoKind::AuxiliaryWrite || tKind == TerminalIoKind::AuxiliaryClose;
    }
    void Receive(TerminalIoCoordinator::Event tEvent,
                 TimePoint tNow,
                 const Output &tOutput,
                 const AuxiliaryEvents &tAuxiliaryEvents)
    {
        using EventKind = TerminalIoCoordinator::EventKind;
        if (tEvent.kind == EventKind::Fenced)
        {
            if (m_tFailure)
            {
                m_tFailure = tEvent.status ? Status{ErrorCode::protocol_error,
                                                    L"Terminal I/O lost its native operation boundary."}
                                           : tEvent.status;
            }
            if (tAuxiliaryEvents)
            {
                tAuxiliaryEvents(std::move(tEvent));
            }
            return;
        }
        if (Auxiliary(tEvent.operation))
        {
            const auto tFound = std::ranges::find(m_arAuxiliary, tEvent.ticket, &TAuxiliaryTicket::m_nTicket);
            if (tFound == m_arAuxiliary.end())
            {
                throw std::logic_error("Auxiliary PTY-pump ticket mismatch");
            }
            const bool bTerminal = tEvent.kind != EventKind::Read || !tEvent.eof;
            m_bUsefulProgress = true;
            if (tAuxiliaryEvents)
            {
                tAuxiliaryEvents(std::move(tEvent));
            }
            // Keep the charge during the callback: reentrant admissions cannot
            // reuse buffers that Coordinator releases only after Emit returns.
            if (bTerminal)
            {
                m_nAuxiliaryBytes -= tFound->m_nCharge;
                *tFound = {};
            }
            return;
        }
        if (tEvent.kind == EventKind::Read && tEvent.operation == TerminalIoKind::PtyRead && tEvent.user_tag >= 1 &&
            tEvent.user_tag <= m_arReads.size())
        {
            const auto tStream = static_cast<std::size_t>(tEvent.user_tag - 1);
            if (m_arReads[tStream] != tEvent.ticket)
            {
                throw std::logic_error("PTY read ticket mismatch");
            }
            if (!tEvent.data.empty() && tOutput)
            {
                tOutput(tEvent.data); // Drain bytes before EOF.
            }
            m_arReads[tStream] = 0;
            m_arReadEof[tStream] = tEvent.eof;
            m_bUsefulProgress = m_bUsefulProgress || !tEvent.data.empty() || tEvent.eof;
            return;
        }
        if (tEvent.kind != EventKind::Completed)
        {
            throw std::logic_error("Unexpected PTY I/O event");
        }
        if (tEvent.operation == TerminalIoKind::PtyWrite && tEvent.ticket == m_nWrite)
        {
            if (tEvent.transferred != m_nWriteSize)
            {
                throw std::logic_error("Incomplete PTY write ticket");
            }
            m_nWrite = 0;
            m_nWriteSize = 0;
        }
        else if (tEvent.operation == TerminalIoKind::Resize && tEvent.ticket == m_tResize)
        {
            m_tResize = 0;
        }
        else if (tEvent.operation == TerminalIoKind::Keepalive && tEvent.ticket == m_nKeepalive)
        {
            m_nKeepalive = 0;
            m_tNextKeepalive = Later(tNow);
        }
        else
        {
            throw std::logic_error("PTY completion ticket mismatch");
        }
        m_bUsefulProgress = true;
    }
};

TerminalPtyPump::TerminalPtyPump(std::unique_ptr<ITerminalIoBackend> pBackend,
                                 std::chrono::milliseconds tTimeout,
                                 TimePoint tNow)
    : m_pImpl(std::make_unique<Impl>(std::move(pBackend), tTimeout, tNow))
{
}
TerminalPtyPump::~TerminalPtyPump()
{
    try
    {
        (void)Close();
    }
    catch (...)
    {
    }
    if (!NativeClosed())
    {
        // An invariant failure must not turn into a dangling native borrow.
        // Retain the entire disconnected boundary, not just its shared Session.
        // The real Session reports a fixed finalization diagnostic; no retry,
        // cross-thread native call, terminate, or false close proof is allowed.
        (void)m_pImpl.release();
    }
}
Status TerminalPtyPump::Write(std::string_view sBytes)
{
    if (!m_pImpl->Owner())
    {
        return {ErrorCode::invalid_argument, L"PTY scheduling requires its Reactor owner."};
    }
    if (m_pImpl->m_bStopped || !m_pImpl->m_tFailure || m_pImpl->m_nWrite || m_pImpl->m_bInputPaused)
    {
        return {ErrorCode::conflict, L"PTY write is unavailable or already pending."};
    }
    if (sBytes.empty() || sBytes.size() > kMaximumWrite)
    {
        return {ErrorCode::invalid_argument, L"PTY write exceeds its bounded chunk."};
    }
    const auto tTicket = m_pImpl->m_tCoordinator.Enqueue({TerminalIoKind::PtyWrite, 1, 0, sBytes});
    if (!tTicket)
    {
        return Impl::Rejected();
    }
    m_pImpl->m_nWrite = *tTicket;
    m_pImpl->m_nWriteSize = sBytes.size();
    return Status::ok();
}
Status TerminalPtyPump::Resize(std::uint32_t nColumns, std::uint32_t nRows)
{
    if (!m_pImpl->Owner())
    {
        return {ErrorCode::invalid_argument, L"PTY scheduling requires its Reactor owner."};
    }
    if (m_pImpl->m_bStopped || !m_pImpl->m_tFailure)
    {
        return {ErrorCode::conflict, L"PTY resize is unavailable."};
    }
    if (!nColumns || !nRows || nColumns > 0x7fffffffU || nRows > 0x7fffffffU)
    {
        return {ErrorCode::invalid_argument, L"Invalid PTY dimensions."};
    }
    m_pImpl->m_nDesiredResize = {nColumns, nRows};
    return Status::ok();
}
std::optional<std::uint64_t> TerminalPtyPump::EnqueueAuxiliary(TerminalIoRequest tRequest)
{
    if (!m_pImpl->Owner() || m_pImpl->m_bStopped || !m_pImpl->m_tFailure || !Impl::Auxiliary(tRequest.kind))
    {
        return {};
    }
    const auto tFree = std::ranges::find(m_pImpl->m_arAuxiliary, std::uint64_t{}, &Impl::TAuxiliaryTicket::m_nTicket);
    const auto tReadBytes = tRequest.kind == TerminalIoKind::AuxiliaryRead ? tRequest.read_size : 0;
    constexpr std::size_t nMaximumAuxiliaryBytes = 128 * 1024;
    if (tFree == m_pImpl->m_arAuxiliary.end() || tRequest.payload.size() > kMaximumWrite || tReadBytes > kMaximumWrite)
    {
        return {};
    }
    const auto tCharge = 128 + tRequest.payload.size() + tReadBytes;
    if (tCharge > nMaximumAuxiliaryBytes - m_pImpl->m_nAuxiliaryBytes)
    {
        return {};
    }
    const auto tTicket = m_pImpl->m_tCoordinator.Enqueue(std::move(tRequest));
    if (!tTicket)
    {
        return {};
    }
    *tFree = {*tTicket, tCharge};
    m_pImpl->m_nAuxiliaryBytes += tCharge;
    return tTicket;
}
bool TerminalPtyPump::Cancel(std::uint64_t nTicket)
{
    if (!m_pImpl->Owner() || m_pImpl->m_bStopped || !nTicket)
    {
        return false;
    }
    const auto tFound = std::ranges::find(m_pImpl->m_arAuxiliary, nTicket, &Impl::TAuxiliaryTicket::m_nTicket);
    return tFound != m_pImpl->m_arAuxiliary.end() && m_pImpl->m_tCoordinator.Cancel(nTicket);
}
Status TerminalPtyPump::SetInputPaused(bool bPaused)
{
    if (!m_pImpl->Owner())
    {
        return {ErrorCode::invalid_argument, L"PTY scheduling requires its Reactor owner."};
    }
    if (m_pImpl->m_bStopped || !m_pImpl->m_tFailure)
    {
        return {ErrorCode::conflict, L"PTY input is unavailable."};
    }
    m_pImpl->m_bInputPaused = bPaused;
    return Status::ok();
}
void TerminalPtyPump::SetOutputPaused(bool bPaused)
{
    if (!m_pImpl->Owner())
    {
        throw std::logic_error("PTY scheduling requires its Reactor owner");
    }
    m_pImpl->m_bOutputPaused = bPaused;
}
TerminalPtyPump::InputState TerminalPtyPump::input_state() const noexcept
{
    return {m_pImpl->m_bInputPaused, m_pImpl->m_nWrite != 0, m_pImpl->m_nWrite == 0};
}
TerminalIoCoordinator::Progress
TerminalPtyPump::Pump(TimePoint tNow, const Output &tOutput, const AuxiliaryEvents &tAuxiliaryEvents)
{
    if (!m_pImpl->Owner())
    {
        throw std::logic_error("PTY Pump requires its Reactor owner");
    }
    TerminalIoCoordinator::Progress tProgress;
    if (m_pImpl->m_bStopped || !m_pImpl->m_tFailure)
    {
        return tProgress;
    }
    m_pImpl->m_bUsefulProgress = false;
    try
    {
        m_pImpl->Schedule(tNow);
        tProgress =
            m_pImpl->m_tCoordinator.Pump(*m_pImpl->m_pBackend,
                                         tNow,
                                         [&](auto tEvent)
                                         {
                                             m_pImpl->Receive(std::move(tEvent), tNow, tOutput, tAuxiliaryEvents);
                                         });
    }
    catch (...)
    {
        if (m_pImpl->m_tFailure)
        {
            m_pImpl->m_tFailure = {ErrorCode::protocol_error,
                                   L"Terminal I/O scheduling failed with unknown native state."};
        }
    }
    if (tProgress.pinned && tProgress.wait_for == WaitDirection::none && m_pImpl->m_tFailure)
    {
        m_pImpl->m_tFailure = {ErrorCode::protocol_error, L"Terminal I/O cannot prove its native wait direction."};
    }
    if (tProgress.fenced && m_pImpl->m_tFailure)
    {
        m_pImpl->m_tFailure = {ErrorCode::protocol_error, L"Terminal I/O lost its native operation boundary."};
    }
    if (!m_pImpl->m_tFailure)
    {
        (void)Close(); // Fence first destroys native state; coordinator stays alive.
        tProgress.fenced = true;
        return tProgress;
    }
    // Empty successful reads are not useful progress and must not spin. Read
    // tickets are rearmed only by the next Pump, never inside their callback.
    tProgress.made_progress =
        m_pImpl->m_bUsefulProgress || tProgress.bytes != 0 || tProgress.yielded || tProgress.calls >= 16;
    if (!tProgress.pinned && tProgress.wait_for == WaitDirection::none)
    {
        tProgress.wait_for = WaitDirection::read;
    }
    if (!m_pImpl->m_nKeepalive && (!tProgress.next_deadline || m_pImpl->m_tNextKeepalive < *tProgress.next_deadline))
    {
        tProgress.next_deadline = m_pImpl->m_tNextKeepalive;
    }
    return tProgress;
}
bool TerminalPtyPump::write_pending() const noexcept
{
    return m_pImpl->m_nWrite != 0;
}
bool TerminalPtyPump::eof() const noexcept
{
    return m_pImpl->m_arReadEof[0] && m_pImpl->m_arReadEof[1];
}
const Status &TerminalPtyPump::status() const noexcept
{
    return m_pImpl->m_tFailure;
}
Status TerminalPtyPump::Close()
{
    if (!m_pImpl->Owner())
    {
        return {ErrorCode::invalid_argument, L"PTY finalization requires its Reactor owner."};
    }
    m_pImpl->m_bStopped = true;
    if (m_pImpl->m_pBackend->NativeClosed())
    {
        return Status::ok();
    }
    Status tResult;
    try
    {
        tResult = m_pImpl->m_pBackend->Abandon();
    }
    catch (...)
    {
        tResult = {ErrorCode::protocol_error, L"PTY native finalization failed with unknown state."};
    }
    if (tResult && !m_pImpl->m_pBackend->NativeClosed())
    {
        tResult = {ErrorCode::protocol_error, L"PTY native finalization was not confirmed."};
    }
    if (!tResult && m_pImpl->m_tFailure)
    {
        m_pImpl->m_tFailure = tResult;
    }
    return tResult;
}
bool TerminalPtyPump::NativeClosed() const noexcept
{
    return m_pImpl->m_pBackend->NativeClosed();
}

} // namespace SLink::ssh
