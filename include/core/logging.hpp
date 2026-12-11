#pragma once

#include <cerrno>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace SLink::core
{

enum class ELogLevel
{
    Debug,
    Info,
    Warning,
    Error,
};

// 日志不得改变调用方随后用于诊断失败原因的 errno/GetLastError。
// 必须在格式化参数之前构造，而不只在实际写文件时保护错误状态。
class CLogErrorGuard final
{
public:
    CLogErrorGuard() noexcept;
    ~CLogErrorGuard() noexcept;
    CLogErrorGuard(const CLogErrorGuard &) = delete;
    CLogErrorGuard &operator=(const CLogErrorGuard &) = delete;

private:
    // 先保存 Win32 状态，再读取 CRT 的线程局部 errno，不能依赖其首次访问的内部实现。
    std::uint32_t m_nLastError;
    int m_nErrno;
};

// 接收已带头部和换行的 UTF-8 完整记录。回调在公共日志锁内执行，必须同步完成，
// 不得等待其他线程。注册对象销毁后，回调及其非拥有上下文不再被访问。
using FLogSink = void (*)(void *pContext, std::string_view sRecord) noexcept;

class CLogSinkRegistration final
{
public:
    CLogSinkRegistration() noexcept = default;
    CLogSinkRegistration(FLogSink pSink, void *pContext) noexcept;
    ~CLogSinkRegistration() noexcept;
    CLogSinkRegistration(CLogSinkRegistration &&other) noexcept;
    CLogSinkRegistration &operator=(CLogSinkRegistration &&other) noexcept;
    CLogSinkRegistration(const CLogSinkRegistration &) = delete;
    CLogSinkRegistration &operator=(const CLogSinkRegistration &) = delete;
    void Reset() noexcept;

private:
    std::uint64_t m_nIdentity{};
};

// 供现有 RotatingLog::Write 兼容入口使用；业务代码只调用下面三个日志函数。
[[nodiscard]] std::string FormatLogRecord(ELogLevel eLevel, std::string_view sMessage);
void WriteLogMessage(ELogLevel eLevel, std::string_view sMessage) noexcept;
void WriteLogMessage(ELogLevel eLevel, std::wstring_view sMessage) noexcept;

inline void LogInfo(std::string_view sMessage) noexcept
{
    WriteLogMessage(ELogLevel::Info, sMessage);
}
inline void LogWarn(std::string_view sMessage) noexcept
{
    WriteLogMessage(ELogLevel::Warning, sMessage);
}
inline void LogError(std::string_view sMessage) noexcept
{
    WriteLogMessage(ELogLevel::Error, sMessage);
}
inline void LogInfo(std::wstring_view sMessage) noexcept
{
    WriteLogMessage(ELogLevel::Info, sMessage);
}
inline void LogWarn(std::wstring_view sMessage) noexcept
{
    WriteLogMessage(ELogLevel::Warning, sMessage);
}
inline void LogError(std::wstring_view sMessage) noexcept
{
    WriteLogMessage(ELogLevel::Error, sMessage);
}

namespace log_detail
{
// 在调用用户 formatter 前检查日志是否需要输出，并阻止 formatter/sink 的递归格式化。
// 只保护当前线程的格式化阶段；不跨用户 formatter 持有公共日志锁。
class CMessageFormatScope final
{
public:
    CMessageFormatScope() noexcept;
    ~CMessageFormatScope() noexcept;
    CMessageFormatScope(const CMessageFormatScope &) = delete;
    CMessageFormatScope &operator=(const CMessageFormatScope &) = delete;
    explicit operator bool() const noexcept
    {
        return m_bEntered;
    }

private:
    bool m_bEntered{};
};

template <typename... TArgs>
void FormatLogArguments(ELogLevel eLevel, std::format_string<TArgs...> sFormat, TArgs &&...args) noexcept
{
    const CLogErrorGuard tErrorGuard;
    const CMessageFormatScope tFormatScope;
    if (!tFormatScope)
    {
        return;
    }
    try
    {
        WriteLogMessage(eLevel, std::format(sFormat, std::forward<TArgs>(args)...));
    }
    catch (...)
    {
        WriteLogMessage(eLevel, "Unable to format log message");
    }
}

template <typename... TArgs>
void FormatLogArguments(ELogLevel eLevel, std::wformat_string<TArgs...> sFormat, TArgs &&...args) noexcept
{
    const CLogErrorGuard tErrorGuard;
    const CMessageFormatScope tFormatScope;
    if (!tFormatScope)
    {
        return;
    }
    try
    {
        WriteLogMessage(eLevel, std::format(sFormat, std::forward<TArgs>(args)...));
    }
    catch (...)
    {
        WriteLogMessage(eLevel, "Unable to format log message");
    }
}
} // namespace log_detail

template <typename... TArgs>
    requires(sizeof...(TArgs) > 0)
void LogInfo(std::format_string<TArgs...> sFormat, TArgs &&...args) noexcept
{
    log_detail::FormatLogArguments(ELogLevel::Info, sFormat, std::forward<TArgs>(args)...);
}
template <typename... TArgs>
    requires(sizeof...(TArgs) > 0)
void LogWarn(std::format_string<TArgs...> sFormat, TArgs &&...args) noexcept
{
    log_detail::FormatLogArguments(ELogLevel::Warning, sFormat, std::forward<TArgs>(args)...);
}
template <typename... TArgs>
    requires(sizeof...(TArgs) > 0)
void LogError(std::format_string<TArgs...> sFormat, TArgs &&...args) noexcept
{
    log_detail::FormatLogArguments(ELogLevel::Error, sFormat, std::forward<TArgs>(args)...);
}

template <typename... TArgs>
    requires(sizeof...(TArgs) > 0)
void LogInfo(std::wformat_string<TArgs...> sFormat, TArgs &&...args) noexcept
{
    log_detail::FormatLogArguments(ELogLevel::Info, sFormat, std::forward<TArgs>(args)...);
}
template <typename... TArgs>
    requires(sizeof...(TArgs) > 0)
void LogWarn(std::wformat_string<TArgs...> sFormat, TArgs &&...args) noexcept
{
    log_detail::FormatLogArguments(ELogLevel::Warning, sFormat, std::forward<TArgs>(args)...);
}
template <typename... TArgs>
    requires(sizeof...(TArgs) > 0)
void LogError(std::wformat_string<TArgs...> sFormat, TArgs &&...args) noexcept
{
    log_detail::FormatLogArguments(ELogLevel::Error, sFormat, std::forward<TArgs>(args)...);
}

} // namespace SLink::core
