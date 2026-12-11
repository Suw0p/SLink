#pragma once

#include <optional>
#include <string>
#include <utility>

namespace SLink
{

// 核心层统一错误分类。消息用于面向用户或日志的补充说明，业务判断必须依赖 ErrorCode，
// 不应解析消息文本。
enum class ErrorCode
{
    none,
    invalid_argument,
    not_found,
    permission_denied,
    io_error,
    unsupported,
    cancelled,
    conflict,
    authentication_failed,
    host_key_rejected,
    network_error,
    protocol_error,
};

// 默认构造表示成功；状态按值传递，消息拥有自己的存储，不借用临时错误缓冲区。
class Status
{
public:
    Status() = default;
    Status(ErrorCode code, std::wstring message) : m_tCode(code), m_sMessage(std::move(message))
    {
    }

    [[nodiscard]] static Status ok()
    {
        return {};
    }
    [[nodiscard]] bool is_ok() const noexcept
    {
        return m_tCode == ErrorCode::none;
    }
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return is_ok();
    }
    [[nodiscard]] ErrorCode code() const noexcept
    {
        return m_tCode;
    }
    [[nodiscard]] const std::wstring &message() const noexcept
    {
        return m_sMessage;
    }

private:
    ErrorCode m_tCode{ErrorCode::none};
    std::wstring m_sMessage;
};

template <typename T> class Result
{
public:
    // Result 要么持有 T，要么持有失败 Status；调用 value() 前必须检查 bool/has_value。
    Result(T value) : m_tValue(std::move(value))
    {
    }
    Result(Status status) : m_tStatus(std::move(status))
    {
    }

    [[nodiscard]] bool has_value() const noexcept
    {
        return m_tValue.has_value();
    }
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return has_value();
    }
    [[nodiscard]] T &value() &
    {
        return *m_tValue;
    }
    [[nodiscard]] const T &value() const &
    {
        return *m_tValue;
    }
    [[nodiscard]] T &&value() &&
    {
        return std::move(*m_tValue);
    }
    [[nodiscard]] const Status &status() const noexcept
    {
        return m_tStatus;
    }

private:
    std::optional<T> m_tValue;
    Status m_tStatus;
};

} // namespace SLink
