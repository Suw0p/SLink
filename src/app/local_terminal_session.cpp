#include "core/logging.hpp"
// 本机终端实现：创建 ConPTY 与 cmd.exe 作业对象，并通过独立读写线程连接到
// TerminalControl，确保关闭会终止完整子进程树。
#include "app/local_terminal_session.hpp"
#include "core/perf_trace.hpp"
#include "terminal/terminal_input_queue.hpp"

#include "ui/terminal_control.hpp"

#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace SLink::app
{
namespace
{

constexpr std::size_t nKMaximumQueuedInput = 1U * 1024U * 1024U;
constexpr SHORT tKMinimumRows = 2;
constexpr SHORT tKMinimumColumns = 8;

class CUniqueHandle final
{
public:
    CUniqueHandle() = default;
    explicit CUniqueHandle(HANDLE hValue) noexcept : m_hValue(hValue)
    {
    }
    ~CUniqueHandle()
    {
        Reset();
    }

    CUniqueHandle(const CUniqueHandle &) = delete;
    CUniqueHandle &operator=(const CUniqueHandle &) = delete;

    CUniqueHandle(CUniqueHandle &&tOther) noexcept : m_hValue(std::exchange(tOther.m_hValue, nullptr))
    {
    }
    CUniqueHandle &operator=(CUniqueHandle &&tOther) noexcept
    {
        if (this != &tOther)
        {
            Reset(std::exchange(tOther.m_hValue, nullptr));
        }
        return *this;
    }

    [[nodiscard]] HANDLE Get() const noexcept
    {
        return m_hValue;
    }
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return m_hValue && m_hValue != INVALID_HANDLE_VALUE;
    }
    HANDLE release() noexcept
    {
        return std::exchange(m_hValue, nullptr);
    }
    void Reset(HANDLE hValue = nullptr) noexcept
    {
        if (*this)
        {
            CloseHandle(m_hValue);
        }
        m_hValue = hValue;
    }

private:
    HANDLE m_hValue{};
};

std::wstring WindowsError(const DWORD nError)
{
    wchar_t *pMessage = nullptr;
    const DWORD length =
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr,
                       nError,
                       0,
                       reinterpret_cast<LPWSTR>(&pMessage),
                       0,
                       nullptr);
    std::wstring sResult =
        length && pMessage ? std::wstring(pMessage, length) : L"Windows error " + std::to_wstring(nError);
    if (pMessage)
    {
        LocalFree(pMessage);
    }
    while (!sResult.empty() && (sResult.back() == L'\r' || sResult.back() == L'\n'))
    {
        sResult.pop_back();
    }
    return sResult;
}

Status WindowsStatus(std::wstring_view sOperation, const DWORD nError = GetLastError())
{
    return {ErrorCode::io_error, std::wstring(sOperation) + L"：" + WindowsError(nError)};
}

std::wstring CmdPath()
{
    std::array<wchar_t, MAX_PATH> arSystemDirectory{};
    const UINT length = GetSystemDirectoryW(arSystemDirectory.data(), static_cast<UINT>(arSystemDirectory.size()));
    if (length == 0 || length >= arSystemDirectory.size())
    {
        return L"cmd.exe";
    }
    std::wstring sResult(arSystemDirectory.data(), length);
    sResult += L"\\cmd.exe";
    return sResult;
}

std::wstring UserProfileDirectory()
{
    const DWORD nRequired = GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0);
    if (nRequired <= 1)
    {
        return {};
    }
    std::wstring sResult(nRequired, L'\0');
    const DWORD nCopied = GetEnvironmentVariableW(L"USERPROFILE", sResult.data(), nRequired);
    if (nCopied == 0 || nCopied >= nRequired)
    {
        return {};
    }
    sResult.resize(nCopied);
    return sResult;
}

void CancelAndJoinIo(std::jthread &tThread) noexcept
{
    if (tThread.joinable())
    {
        tThread.request_stop();
        // 一次 CancelSynchronousIo 可能早于 ReadFile/WriteFile 的提交；保持管道句柄
        // 有效，并在等待线程退出期间重试取消，直到它不再借用句柄和 I/O 缓冲。
        do
        {
            (void)CancelSynchronousIo(tThread.native_handle());
        } while (WaitForSingleObject(tThread.native_handle(), 20) == WAIT_TIMEOUT);
        tThread.join();
    }
}

} // namespace

struct LocalTerminalSession::Impl
{
    explicit Impl(ui::TerminalControl &tValue) : m_pTerminal(&tValue)
    {
    }

    ui::TerminalControl *m_pTerminal{};
    HPCON m_tPseudoConsole{};
    CUniqueHandle m_tInputWrite;
    CUniqueHandle m_tOutputRead;
    CUniqueHandle m_tProcess;
    CUniqueHandle m_tJob;
    std::mutex m_tInputMutex;
    std::condition_variable m_tInputChanged;
    struct TOutputResumeSignal
    {
        std::mutex mutex;
        std::condition_variable changed;

        void Notify()
        {
            // 与reader的predicate检查共用mutex，避免低水位或Stop发生在检查和wait之间。
            std::scoped_lock tLock(mutex);
            changed.notify_all();
        }
    };
    std::shared_ptr<TOutputResumeSignal> m_pOutputResume{std::make_shared<TOutputResumeSignal>()};
    terminal::TerminalInputQueue m_tInputQueue{nKMaximumQueuedInput};
    std::jthread m_tReader;
    std::jthread m_tWriter;
    std::atomic_bool m_bStopping{};
    std::atomic_bool m_bIoFailed{};
#ifdef SLINK_LOCAL_TERMINAL_TESTS
    std::function<void()> m_tBeforeRead;
    std::function<void()> m_tBeforeWrite;
    std::function<void(std::string_view)> m_sAfterWrite;
#endif

    bool QueueInput(const std::string_view sInput, const bool bInterrupt = false)
    {
        if (sInput.empty() || m_bStopping.load(std::memory_order_acquire) ||
            m_bIoFailed.load(std::memory_order_acquire))
        {
            return false;
        }
        {
            std::scoped_lock tLock(m_tInputMutex);
            if (m_bStopping.load(std::memory_order_acquire) || m_bIoFailed.load(std::memory_order_acquire) ||
                !(bInterrupt ? m_tInputQueue.PushInterrupt() : m_tInputQueue.Push(sInput)))
            {
                return false;
            }
        }
        m_tInputChanged.notify_one();
        return true;
    }

    void Resize(const std::size_t nRows, const std::size_t nColumns) const
    {
        if (!m_tPseudoConsole || m_bStopping.load(std::memory_order_acquire))
        {
            return;
        }
        const COORD tSize{static_cast<SHORT>(std::clamp<std::size_t>(nColumns, tKMinimumColumns, 32767)),
                          static_cast<SHORT>(std::clamp<std::size_t>(nRows, tKMinimumRows, 32767))};
        (void)ResizePseudoConsole(m_tPseudoConsole, tSize);
    }

    void ReadOutput(const std::stop_token tStop)
    {
        std::array<char, 64 * 1024> arBuffer{};
        // 停止期间只丢弃输出而不停止排空；旧版 Windows 的 ClosePseudoConsole
        // 会等待输出管道可写。必须等它返回后才能取消/回收 reader。
        while (!tStop.stop_requested())
        {
            {
                std::unique_lock tLock(m_pOutputResume->mutex);
                m_pOutputResume->changed.wait(tLock,
                                              [&]
                                              {
                                                  return tStop.stop_requested() ||
                                                         m_bStopping.load(std::memory_order_acquire) ||
                                                         m_bIoFailed.load(std::memory_order_acquire) || !m_pTerminal ||
                                                         !m_pTerminal->output_backpressured();
                                              });
            }
            if (tStop.stop_requested())
            {
                break;
            }
            DWORD nReceived = 0;
#ifdef SLINK_LOCAL_TERMINAL_TESTS
            if (m_tBeforeRead)
            {
                m_tBeforeRead();
            }
#endif
            if (!ReadFile(
                    m_tOutputRead.Get(), arBuffer.data(), static_cast<DWORD>(arBuffer.size()), &nReceived, nullptr))
            {
                const DWORD nError = GetLastError();
                if (nError == ERROR_BROKEN_PIPE || nError == ERROR_OPERATION_ABORTED ||
                    m_bStopping.load(std::memory_order_acquire))
                {
                    break;
                }
                break;
            }
            if (nReceived == 0)
            {
                break;
            }
            if (!m_bStopping.load(std::memory_order_acquire) && !m_bIoFailed.load(std::memory_order_acquire) &&
                m_pTerminal)
            {
                m_pTerminal->FeedUtf8(std::string_view(arBuffer.data(), nReceived));
            }
        }
        if (!m_bStopping.load(std::memory_order_acquire) && !m_bIoFailed.load(std::memory_order_acquire) && m_pTerminal)
        {
            m_pTerminal->FeedUtf8("\r\n\x1b[36m本机 CMD 已结束。\x1b[0m\r\n");
        }
    }

    void WriteInput(const std::stop_token tStop)
    {
        terminal::TerminalInputDispatch tDispatch;
        while (!tStop.stop_requested())
        {
            {
                std::unique_lock tLock(m_tInputMutex);
                m_tInputChanged.wait(tLock,
                                     [&]
                                     {
                                         return tStop.stop_requested() || m_bStopping.load(std::memory_order_acquire) ||
                                                m_bIoFailed.load(std::memory_order_acquire) || !m_tInputQueue.empty();
                                     });
                if (tStop.stop_requested() || m_bStopping.load(std::memory_order_acquire) ||
                    m_bIoFailed.load(std::memory_order_acquire))
                {
                    break;
                }
                if (!tDispatch.Prepare(m_tInputQueue))
                {
                    continue;
                }
            }
            while (!tDispatch.empty() && !tStop.stop_requested() && !m_bStopping.load(std::memory_order_acquire) &&
                   !m_bIoFailed.load(std::memory_order_acquire))
            {
                (void)tDispatch.Prepare(m_tInputQueue);
                const auto tChunk = tDispatch.Next();
                DWORD nWritten = 0;
#ifdef SLINK_LOCAL_TERMINAL_TESTS
                if (m_tBeforeWrite)
                {
                    m_tBeforeWrite();
                }
#endif
                if (!WriteFile(
                        m_tInputWrite.Get(), tChunk.data(), static_cast<DWORD>(tChunk.size()), &nWritten, nullptr) ||
                    nWritten == 0)
                {
                    return;
                }
#ifdef SLINK_LOCAL_TERMINAL_TESTS
                if (m_sAfterWrite)
                {
                    m_sAfterWrite(tChunk.substr(0, nWritten));
                }
#endif
                tDispatch.Commit(nWritten);
            }
        }
    }

    // 工作线程的异常不能终止宿主，也不能从本线程销毁ConPTY或join自己。
    void FailIo() noexcept
    {
        m_bIoFailed.store(true, std::memory_order_release);
        if (m_tJob)
        {
            (void)TerminateJobObject(m_tJob.Get(), 1);
        }
        else if (m_tProcess)
        {
            (void)TerminateProcess(m_tProcess.Get(), 1);
        }
        {
            std::scoped_lock tLock(m_tInputMutex);
            m_tInputQueue.Clear();
        }
        m_tInputChanged.notify_all();
        m_pOutputResume->Notify();
        core::LogWarn(L"SLink: local terminal I/O failed; session stopped safely.\n");
    }

    void DrainFailedOutput(const std::stop_token tStop) noexcept
    {
        // 保持无分配排空直到管道关闭；旧ConPTY的ClosePseudoConsole会等待此读端。
        std::array<char, 4096> arBuffer{};
        DWORD nReceived{};
        while (
            !tStop.stop_requested() &&
            ReadFile(m_tOutputRead.Get(), arBuffer.data(), static_cast<DWORD>(arBuffer.size()), &nReceived, nullptr) &&
            nReceived != 0)
        {
        }
    }

    Status Start()
    {
        SECURITY_ATTRIBUTES tSecurity{};
        tSecurity.nLength = sizeof(tSecurity);
        tSecurity.bInheritHandle = FALSE;
        CUniqueHandle tInputRead;
        CUniqueHandle tOutputWrite;
        HANDLE hRawInputRead = nullptr;
        HANDLE hRawInputWrite = nullptr;
        if (!CreatePipe(&hRawInputRead, &hRawInputWrite, &tSecurity, 0))
        {
            return WindowsStatus(L"无法创建 ConPTY 输入管道");
        }
        tInputRead.Reset(hRawInputRead);
        m_tInputWrite.Reset(hRawInputWrite);
        HANDLE hRawOutputRead = nullptr;
        HANDLE hRawOutputWrite = nullptr;
        if (!CreatePipe(&hRawOutputRead, &hRawOutputWrite, &tSecurity, 0))
        {
            return WindowsStatus(L"无法创建 ConPTY 输出管道");
        }
        m_tOutputRead.Reset(hRawOutputRead);
        tOutputWrite.Reset(hRawOutputWrite);

        const COORD tSize{
            static_cast<SHORT>(
                std::clamp<std::size_t>(m_pTerminal ? m_pTerminal->columns() : 80, tKMinimumColumns, 32767)),
            static_cast<SHORT>(std::clamp<std::size_t>(m_pTerminal ? m_pTerminal->rows() : 24, tKMinimumRows, 32767))};
        const HRESULT tConsoleResult =
            CreatePseudoConsole(tSize, tInputRead.Get(), tOutputWrite.Get(), 0, &m_tPseudoConsole);
        if (FAILED(tConsoleResult))
        {
            return {ErrorCode::unsupported,
                    L"无法创建 Windows ConPTY，错误代码：" +
                        std::to_wstring(static_cast<unsigned long>(tConsoleResult))};
        }
        tInputRead.Reset();
        tOutputWrite.Reset();

        SIZE_T tAttributeBytes = 0;
        (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &tAttributeBytes);
        std::vector<std::byte> arAttributes(tAttributeBytes);
        auto *pAttributeList = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(arAttributes.data());
        if (!InitializeProcThreadAttributeList(pAttributeList, 1, 0, &tAttributeBytes))
        {
            return WindowsStatus(L"无法初始化 ConPTY 进程属性");
        }
        struct TAttributeGuard final
        {
            PPROC_THREAD_ATTRIBUTE_LIST m_tValue{};
            ~TAttributeGuard()
            {
                if (m_tValue)
                {
                    DeleteProcThreadAttributeList(m_tValue);
                }
            }
        } tAttributeGuard{pAttributeList};
        if (!UpdateProcThreadAttribute(pAttributeList,
                                       0,
                                       PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                       m_tPseudoConsole,
                                       sizeof(m_tPseudoConsole),
                                       nullptr,
                                       nullptr))
        {
            return WindowsStatus(L"无法绑定 ConPTY 进程属性");
        }

        STARTUPINFOEXW tStartup{};
        tStartup.StartupInfo.cb = sizeof(tStartup);
        // 不继承宿主的重定向标准管道；三个空句柄由ConPTY提供，收发只经过伪控制台。
        // 否则从测试器/命令行重定向启动时，cmd可能把内容写进父进程stdout而非画布。
        tStartup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        tStartup.lpAttributeList = pAttributeList;
        PROCESS_INFORMATION tProcessInfo{};
        const std::wstring sExecutable = CmdPath();
        std::wstring sCommandLine = L"\"" + sExecutable + L"\"";
        const std::wstring sWorkingDirectory = UserProfileDirectory();
        if (!CreateProcessW(sExecutable.c_str(),
                            sCommandLine.data(),
                            nullptr,
                            nullptr,
                            FALSE,
                            EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                            nullptr,
                            sWorkingDirectory.empty() ? nullptr : sWorkingDirectory.c_str(),
                            &tStartup.StartupInfo,
                            &tProcessInfo))
        {
            return WindowsStatus(L"无法启动 cmd.exe");
        }
        CUniqueHandle tThread(tProcessInfo.hThread);
        m_tProcess.Reset(tProcessInfo.hProcess);

        m_tJob.Reset(CreateJobObjectW(nullptr, nullptr));
        if (m_tJob)
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION tLimits{};
            tLimits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(m_tJob.Get(), JobObjectExtendedLimitInformation, &tLimits, sizeof(tLimits)) ||
                !AssignProcessToJobObject(m_tJob.Get(), m_tProcess.Get()))
            {
                m_tJob.Reset();
            }
        }

        m_pTerminal->SetInputEnqueueCallback(
            [this](const ui::TerminalInputEvent tEvent)
            {
                return QueueInput(tEvent.bytes,
                                  tEvent.origin == ui::TerminalInputOrigin::User && tEvent.bytes == "\x03");
            });
        m_pTerminal->SetResizeCallback(
            [this](const std::size_t nRows, const std::size_t nColumns)
            {
                Resize(nRows, nColumns);
            });
        const std::weak_ptr<TOutputResumeSignal> pWeakOutputResume = m_pOutputResume;
        m_pTerminal->SetOutputResumeCallback(
            [pWeakOutputResume]
            {
                if (const auto tSignal = pWeakOutputResume.lock())
                {
                    tSignal->Notify();
                }
            });
        m_tReader = std::jthread(
            [this](const std::stop_token tStop)
            {
                try
                {
                    ReadOutput(tStop);
                }
                catch (...)
                {
                    FailIo();
                    DrainFailedOutput(tStop);
                }
            });
        m_tWriter = std::jthread(
            [this](const std::stop_token tStop)
            {
                try
                {
                    WriteInput(tStop);
                }
                catch (...)
                {
                    FailIo();
                }
            });
        return Status::ok();
    }

    void Stop() noexcept
    {
        core::PerfScope tTotal("terminal_disconnect");
        if (m_bStopping.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        if (m_pTerminal)
        {
            m_pTerminal->SetInputCallback({});
            m_pTerminal->SetResizeCallback({});
            m_pTerminal->SetOutputResumeCallback({});
        }
        m_pOutputResume->Notify(); // 停止须绕过背压排空ConPTY，不能等待UI处理剩余输出。
        {
            std::scoped_lock tLock(m_tInputMutex);
            m_tInputQueue.Clear();
        }
        m_tInputChanged.notify_all();
        if (m_tJob)
        {
            (void)TerminateJobObject(m_tJob.Get(), 0);
        }
        else if (m_tProcess)
        {
            (void)TerminateProcess(m_tProcess.Get(), 0);
        }
        {
            core::PerfScope tTiming("terminal_close_cancel");
            CancelAndJoinIo(m_tWriter);
        }
        m_tInputWrite.Reset();
        // 启动中途失败时可能尚无 reader；此时主动关闭输出端即可避免 ConPTY 等待排空。
        if (!m_tReader.joinable())
        {
            m_tOutputRead.Reset();
        }
        if (m_tPseudoConsole)
        {
            core::PerfScope tTiming("terminal_close_native");
            ClosePseudoConsole(m_tPseudoConsole);
            m_tPseudoConsole = nullptr;
        }
        {
            core::PerfScope tTiming("terminal_close_join");
            CancelAndJoinIo(m_tReader);
        }
        m_tOutputRead.Reset();
        m_tProcess.Reset();
        m_tJob.Reset();
        m_pTerminal = nullptr;
    }
};

LocalTerminalSession::LocalTerminalSession(ui::TerminalControl &tTerminal) : m_pImpl(std::make_unique<Impl>(tTerminal))
{
}

LocalTerminalSession::~LocalTerminalSession()
{
    Stop();
}

Status LocalTerminalSession::Start()
{
    return m_pImpl->Start();
}

void LocalTerminalSession::Stop() noexcept
{
    if (m_pImpl)
    {
        m_pImpl->Stop();
    }
}

ui::TerminalControl *LocalTerminalSession::terminal() const noexcept
{
    return m_pImpl ? m_pImpl->m_pTerminal : nullptr;
}

#ifdef SLINK_LOCAL_TERMINAL_TESTS
void LocalTerminalSessionTestAccess::BeforeRead(LocalTerminalSession &tSession, std::function<void()> tCallback)
{
    tSession.m_pImpl->m_tBeforeRead = std::move(tCallback);
}
void LocalTerminalSessionTestAccess::BeforeWrite(LocalTerminalSession &tSession, std::function<void()> tCallback)
{
    tSession.m_pImpl->m_tBeforeWrite = std::move(tCallback);
}
void LocalTerminalSessionTestAccess::AfterWrite(LocalTerminalSession &tSession,
                                                std::function<void(std::string_view)> sCallback)
{
    tSession.m_pImpl->m_sAfterWrite = std::move(sCallback);
}
bool LocalTerminalSessionTestAccess::Stopping(const LocalTerminalSession &tSession)
{
    return tSession.m_pImpl->m_bStopping.load(std::memory_order_acquire);
}
bool LocalTerminalSessionTestAccess::Failed(const LocalTerminalSession &tSession)
{
    return tSession.m_pImpl->m_bIoFailed.load(std::memory_order_acquire);
}
bool LocalTerminalSessionTestAccess::ReadPipeOpen(const LocalTerminalSession &tSession)
{
    return bool(tSession.m_pImpl->m_tOutputRead);
}
bool LocalTerminalSessionTestAccess::WritePipeOpen(const LocalTerminalSession &tSession)
{
    return bool(tSession.m_pImpl->m_tInputWrite);
}
bool LocalTerminalSessionTestAccess::QueueInput(LocalTerminalSession &tSession,
                                                std::string_view sInput,
                                                bool bInterrupt)
{
    return tSession.m_pImpl->QueueInput(sInput, bInterrupt);
}
#endif

} // namespace SLink::app
