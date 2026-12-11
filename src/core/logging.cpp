#include "core/logging.hpp"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>

namespace SLink::core
{
namespace
{
// 无工作线程、无静态析构顺序依赖。线程局部标记避免 sink 的错误诊断递归抢锁。
SRWLOCK g_tLogLock = SRWLOCK_INIT;
FLogSink g_pSink{};
void *g_pContext{};
std::uint64_t g_nIdentity{};
thread_local bool g_bWriting{};
thread_local bool g_bFormatting{};

class CLogLock final
{
public:
    CLogLock(const CLogLock &) = delete;
    CLogLock &operator=(const CLogLock &) = delete;
    CLogLock() noexcept
    {
        AcquireSRWLockExclusive(&g_tLogLock);
    }
    ~CLogLock() noexcept
    {
        ReleaseSRWLockExclusive(&g_tLogLock);
    }
};

class CWriteScope final
{
public:
    CWriteScope(const CWriteScope &) = delete;
    CWriteScope &operator=(const CWriteScope &) = delete;
    CWriteScope() noexcept
    {
        g_bWriting = true;
    }
    ~CWriteScope() noexcept
    {
        g_bWriting = false;
    }
};

std::string_view GetLevelName(ELogLevel eLevel) noexcept
{
    switch (eLevel)
    {
    case ELogLevel::Debug:
        return "DEBUG";
    case ELogLevel::Info:
        return "INFO";
    case ELogLevel::Warning:
        return "WARN";
    case ELogLevel::Error:
        return "ERROR";
    }
    return "UNKNOWN";
}

void WriteDebuggerRecord(std::string_view sRecord) noexcept
{
    const CLogErrorGuard tErrorGuard;
    if (sRecord.empty() || !IsDebuggerPresent())
    {
        return;
    }

    // 常见短记录只用栈空间；长记录完整转换，不能按字节截断中文或丢掉行尾。
    // 这里只能调用实际调试输出后端，不能回调 LogWarn 等公共入口而被重入保护吞掉。
    std::array<wchar_t, 4096> arText{};
    if (!sRecord.empty() && sRecord.size() <= static_cast<std::size_t>((std::numeric_limits<int>::max)()))
    {
        const int nBytes = static_cast<int>(sRecord.size());
        const int nCharacters = MultiByteToWideChar(CP_UTF8, 0, sRecord.data(), nBytes, nullptr, 0);
        if (nCharacters > 0 && nCharacters < static_cast<int>(arText.size()))
        {
            if (MultiByteToWideChar(CP_UTF8, 0, sRecord.data(), nBytes, arText.data(), nCharacters) > 0)
            {
                OutputDebugStringW(arText.data());
                return;
            }
        }
        else if (nCharacters > 0)
        {
            try
            {
                std::wstring sText(static_cast<std::size_t>(nCharacters), L'\0');
                if (MultiByteToWideChar(CP_UTF8, 0, sRecord.data(), nBytes, sText.data(), nCharacters) > 0)
                {
                    OutputDebugStringW(sText.c_str());
                    return;
                }
            }
            catch (...)
            {
                // 分配失败后仅走下面固定缓冲的有界兜底；日志失败不能打断资源回收。
            }
        }
    }

    // 兜底保留记录头部，并为完整 UTF-8 码点、省略标记、换行与 NUL 预留空间。
    constexpr std::wstring_view sTruncated = L"... [truncated]\n";
    const auto nCapacity = arText.size() - sTruncated.size() - 1;
    auto nBytes = (std::min)(sRecord.size(), nCapacity);
    while (nBytes > 0 && nBytes < sRecord.size() && (static_cast<unsigned char>(sRecord[nBytes]) & 0xC0U) == 0x80U)
    {
        --nBytes;
    }
    const int nCharacters =
        nBytes > 0
            ? MultiByteToWideChar(
                  CP_UTF8, 0, sRecord.data(), static_cast<int>(nBytes), arText.data(), static_cast<int>(nCapacity))
            : 0;
    const auto nOffset = nCharacters > 0 ? static_cast<std::size_t>(nCharacters) : 0;
    std::copy(sTruncated.begin(), sTruncated.end(), arText.begin() + nOffset);
    arText[nOffset + sTruncated.size()] = L'\0';
    OutputDebugStringW(arText.data());
}

void EmitRecord(std::string_view sRecord) noexcept
{
    if (g_pSink)
    {
        g_pSink(g_pContext, sRecord);
    }
    WriteDebuggerRecord(sRecord);
}
} // namespace

CLogErrorGuard::CLogErrorGuard() noexcept : m_nLastError(GetLastError()), m_nErrno(errno)
{
}
CLogErrorGuard::~CLogErrorGuard() noexcept
{
    errno = m_nErrno;
    SetLastError(m_nLastError);
}

log_detail::CMessageFormatScope::CMessageFormatScope() noexcept
{
    const CLogErrorGuard tErrorGuard;
    if (g_bWriting || g_bFormatting)
    {
        return;
    }
    const CLogLock tLock;
    if (!g_pSink && !IsDebuggerPresent())
    {
        return;
    }
    g_bFormatting = true;
    m_bEntered = true;
}

log_detail::CMessageFormatScope::~CMessageFormatScope() noexcept
{
    if (m_bEntered)
    {
        g_bFormatting = false;
    }
}

CLogSinkRegistration::CLogSinkRegistration(FLogSink pSink, void *pContext) noexcept
{
    const CLogErrorGuard tErrorGuard;
    if (!pSink || g_bWriting)
    {
        return;
    }
    const CLogLock tLock;
    // 每次注册使用新代次，旧 registration 销毁不能注销后来注册的后端。
    m_nIdentity = ++g_nIdentity;
    g_pSink = pSink;
    g_pContext = pContext;
}
CLogSinkRegistration::~CLogSinkRegistration() noexcept
{
    Reset();
}
CLogSinkRegistration::CLogSinkRegistration(CLogSinkRegistration &&tOther) noexcept
    : m_nIdentity(std::exchange(tOther.m_nIdentity, 0))
{
}
CLogSinkRegistration &CLogSinkRegistration::operator=(CLogSinkRegistration &&tOther) noexcept
{
    if (this != &tOther)
    {
        Reset();
        m_nIdentity = std::exchange(tOther.m_nIdentity, 0);
    }
    return *this;
}
void CLogSinkRegistration::Reset() noexcept
{
    const CLogErrorGuard tErrorGuard;
    const auto nIdentity = std::exchange(m_nIdentity, 0);
    if (!nIdentity)
    {
        return;
    }
    // 注册令牌只撤销自己那一代后端；旧对象析构不能误清掉后来注册的新日志接收者。
    const auto tUnregister = [nIdentity]
    {
        if (nIdentity == g_nIdentity)
        {
            g_pSink = nullptr;
            g_pContext = nullptr;
        }
    };
    if (g_bWriting)
    {
        // 接收者内部注销时当前线程已持日志锁，不再重复获取不可重入的 SRW 锁。
        tUnregister();
        return;
    }
    const CLogLock tLock;
    tUnregister();
}

std::string FormatLogRecord(ELogLevel eLevel, std::string_view sMessage)
{
    const CLogErrorGuard tErrorGuard;
    SYSTEMTIME tNow{};
    GetLocalTime(&tNow);
    auto sRecord = std::format("[{}] {:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} pid={} tid={} ",
                               GetLevelName(eLevel),
                               tNow.wYear,
                               tNow.wMonth,
                               tNow.wDay,
                               tNow.wHour,
                               tNow.wMinute,
                               tNow.wSecond,
                               tNow.wMilliseconds,
                               GetCurrentProcessId(),
                               GetCurrentThreadId());
    while (!sMessage.empty() && (sMessage.back() == '\r' || sMessage.back() == '\n'))
    {
        sMessage.remove_suffix(1);
    }
    for (const char chValue : sMessage)
    {
        switch (chValue)
        {
        case '\r':
            sRecord += "\\r";
            break;
        case '\n':
            sRecord += "\\n";
            break;
        case '\0':
            sRecord += "\\0";
            break;
        default:
            sRecord += chValue;
            break;
        }
    }
    sRecord += '\n';
    return sRecord;
}

void WriteLogMessage(ELogLevel eLevel, std::string_view sMessage) noexcept
{
    const CLogErrorGuard tErrorGuard;
    if (g_bWriting)
    {
        return;
    }
    const CLogLock tLock;
    if (!g_pSink && !IsDebuggerPresent())
    {
        return;
    }
    const CWriteScope tScope;
    try
    {
        EmitRecord(FormatLogRecord(eLevel, sMessage));
    }
    catch (...)
    {
        // OOM 时仍给出有标准头部的完整记录，不能让日志异常打断资源回收。
        SYSTEMTIME tNow{};
        GetLocalTime(&tNow);
        std::array<char, 192> arBuffer{};
        const int nLength = std::snprintf(arBuffer.data(),
                                          arBuffer.size(),
                                          "[ERROR] %04u-%02u-%02u %02u:%02u:%02u.%03u pid=%lu tid=%lu "
                                          "Log allocation failed\n",
                                          tNow.wYear,
                                          tNow.wMonth,
                                          tNow.wDay,
                                          tNow.wHour,
                                          tNow.wMinute,
                                          tNow.wSecond,
                                          tNow.wMilliseconds,
                                          GetCurrentProcessId(),
                                          GetCurrentThreadId());
        if (nLength > 0)
        {
            EmitRecord({arBuffer.data(), (std::min)(static_cast<std::size_t>(nLength), arBuffer.size() - 1)});
        }
    }
}

void WriteLogMessage(ELogLevel eLevel, std::wstring_view sMessage) noexcept
{
    const CLogErrorGuard tErrorGuard;
    if (g_bWriting)
    {
        return;
    }
    {
        const CLogLock tLock;
        // 无后端时不能为一条被丢弃的诊断分配内存：调用方可能正处于 OOM/输入拒绝路径。
        if (!g_pSink && !IsDebuggerPresent())
        {
            return;
        }
    }
    try
    {
        if (sMessage.empty())
        {
            WriteLogMessage(eLevel, std::string_view{});
            return;
        }
        if (sMessage.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
        {
            WriteLogMessage(ELogLevel::Error, "Wide log message exceeds conversion limit");
            return;
        }
        const int nLength = static_cast<int>(sMessage.size());
        const int nBytes = WideCharToMultiByte(CP_UTF8, 0, sMessage.data(), nLength, nullptr, 0, nullptr, nullptr);
        if (nBytes <= 0)
        {
            WriteLogMessage(ELogLevel::Error, "Unable to convert wide log message");
            return;
        }
        std::string sText(static_cast<std::size_t>(nBytes), '\0');
        WideCharToMultiByte(CP_UTF8, 0, sMessage.data(), nLength, sText.data(), nBytes, nullptr, nullptr);
        WriteLogMessage(eLevel, std::string_view(sText));
    }
    catch (...)
    {
        WriteLogMessage(ELogLevel::Error, "Unable to allocate wide log message");
    }
}
} // namespace SLink::core
