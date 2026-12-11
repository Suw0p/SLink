#pragma once

#include <optional>
#include <string>
#include <utility>

namespace SLink::storage
{

// 存储层独立错误分类，避免 SQLite、Win32、libsodium 等后端错误码泄漏到上层。
enum class StorageErrc
{
    ok = 0,
    invalid_argument,
    not_found,
    io_error,
    corrupt_data,
    unsupported,
    locked,
    authentication_failed,
    already_exists,
    backend_error,
};

struct StorageStatus
{
    StorageErrc code{StorageErrc::ok};
    std::wstring message;

    [[nodiscard]] bool ok() const noexcept
    {
        return code == StorageErrc::ok;
    }
    explicit operator bool() const noexcept
    {
        return ok();
    }

    static StorageStatus Ok()
    {
        return {};
    }
    static StorageStatus Error(StorageErrc error, std::wstring detail)
    {
        return {error, std::move(detail)};
    }
};

template <typename T> class StorageResult
{
public:
    // 成功时同时持有值和 Ok 状态；失败时只持有状态。读取 value 前必须检查 ok/bool。
    static StorageResult Success(T value)
    {
        return StorageResult(std::move(value), StorageStatus::Ok());
    }

    static StorageResult Failure(StorageStatus status)
    {
        return StorageResult(std::nullopt, std::move(status));
    }

    [[nodiscard]] bool ok() const noexcept
    {
        return m_tValue.has_value() && m_tStatus.ok();
    }
    explicit operator bool() const noexcept
    {
        return ok();
    }
    [[nodiscard]] const StorageStatus &status() const noexcept
    {
        return m_tStatus;
    }

    T &value() &
    {
        return m_tValue.value();
    }
    const T &value() const &
    {
        return m_tValue.value();
    }
    T &&value() &&
    {
        return std::move(m_tValue).value();
    }

private:
    StorageResult(T value, StorageStatus status) : m_tValue(std::move(value)), m_tStatus(std::move(status))
    {
    }
    StorageResult(std::nullopt_t, StorageStatus status) : m_tValue(std::nullopt), m_tStatus(std::move(status))
    {
    }

    std::optional<T> m_tValue;
    StorageStatus m_tStatus;
};

} // namespace SLink::storage
