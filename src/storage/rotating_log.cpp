// 固定 5×4MB 日志轮转实现，文件创建、写入和重命名均限制在 logs 目录内。
#include "storage/rotating_log.h"
#include "core/logging.hpp"

#ifndef _WIN32
#error RotatingLog is a Windows-only implementation
#endif

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <array>
#include <fstream>
#include <mutex>
#include <system_error>

namespace SLink::storage
{
namespace
{

// 保留旧公开枚举，同时保证兼容入口与公共日志模块使用同一套级别编号。
static_assert(static_cast<int>(LogLevel::Debug) == static_cast<int>(core::ELogLevel::Debug));
static_assert(static_cast<int>(LogLevel::Info) == static_cast<int>(core::ELogLevel::Info));
static_assert(static_cast<int>(LogLevel::Warning) == static_cast<int>(core::ELogLevel::Warning));
static_assert(static_cast<int>(LogLevel::Error) == static_cast<int>(core::ELogLevel::Error));

std::filesystem::path ArchivePath(const std::filesystem::path &sActive, std::size_t nIndex)
{
    auto tResult = sActive;
    tResult += L"." + std::to_wstring(nIndex);
    return tResult;
}

StorageStatus RotateFiles(const std::filesystem::path &sActive)
{
    std::error_code tError;
    const auto tOldest = ArchivePath(sActive, RotatingLog::kTotalFileCount - 1);
    std::filesystem::remove(tOldest, tError);
    if (tError)
    {
        return StorageStatus::Error(StorageErrc::io_error, L"Cannot remove oldest log archive");
    }
    for (std::size_t nIndex = RotatingLog::kTotalFileCount - 1; nIndex > 1; --nIndex)
    {
        const auto tSource = ArchivePath(sActive, nIndex - 1);
        const auto tDestination = ArchivePath(sActive, nIndex);
        if (!std::filesystem::exists(tSource, tError))
        {
            if (tError)
            {
                return StorageStatus::Error(StorageErrc::io_error, L"Cannot inspect log archive");
            }
            continue;
        }
        std::filesystem::rename(tSource, tDestination, tError);
        if (tError)
        {
            return StorageStatus::Error(StorageErrc::io_error, L"Cannot rotate log archive");
        }
    }
    if (std::filesystem::exists(sActive, tError))
    {
        if (tError)
        {
            return StorageStatus::Error(StorageErrc::io_error, L"Cannot inspect active log");
        }
        std::filesystem::rename(sActive, ArchivePath(sActive, 1), tError);
        if (tError)
        {
            return StorageStatus::Error(StorageErrc::io_error, L"Cannot rotate active log");
        }
    }
    return StorageStatus::Ok();
}

} // namespace

struct RotatingLog::Impl
{
    std::filesystem::path m_sActive;
    std::ofstream m_tStream;
    std::uint64_t m_nBytes{};
    std::mutex mutex;
};

RotatingLog::RotatingLog(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
RotatingLog::~RotatingLog()
{
    FlushForCleanup();
}
RotatingLog::RotatingLog(RotatingLog &&) noexcept = default;
RotatingLog &RotatingLog::operator=(RotatingLog &&tOther) noexcept
{
    if (this != &tOther)
    {
        FlushForCleanup();
        m_pImpl = std::move(tOther.m_pImpl);
    }
    return *this;
}

StorageResult<std::unique_ptr<RotatingLog>> RotatingLog::Open(const AppPaths &tPaths, std::filesystem::path sFilename)
{
    if (sFilename.empty() || sFilename.is_absolute() || sFilename.has_parent_path() ||
        sFilename.filename() != sFilename || sFilename == L"." || sFilename == L"..")
    {
        return StorageResult<std::unique_ptr<RotatingLog>>::Failure(
            StorageStatus::Error(StorageErrc::invalid_argument, L"Log filename must be a single relative filename"));
    }
    auto tActive = (tPaths.logs_dir() / sFilename).lexically_normal();
    if (!tPaths.ContainsInternalPath(tActive))
    {
        return StorageResult<std::unique_ptr<RotatingLog>>::Failure(
            StorageStatus::Error(StorageErrc::invalid_argument, L"Log path escapes the executable directory"));
    }

    std::error_code tError;
    auto tSize = std::filesystem::exists(tActive, tError) ? std::filesystem::file_size(tActive, tError) : 0;
    if (tError)
    {
        return StorageResult<std::unique_ptr<RotatingLog>>::Failure(
            StorageStatus::Error(StorageErrc::io_error, L"Cannot inspect active log"));
    }
    if (tSize >= kMaximumFileBytes)
    {
        if (tSize > kMaximumFileBytes)
        {
            std::filesystem::resize_file(tActive, kMaximumFileBytes, tError);
            if (tError)
            {
                return StorageResult<std::unique_ptr<RotatingLog>>::Failure(
                    StorageStatus::Error(StorageErrc::io_error, L"Cannot constrain oversized active log"));
            }
        }
        if (auto tStatus = RotateFiles(tActive); !tStatus)
        {
            return StorageResult<std::unique_ptr<RotatingLog>>::Failure(std::move(tStatus));
        }
        tSize = 0;
    }

    auto tImpl = std::make_unique<Impl>();
    tImpl->m_sActive = std::move(tActive);
    tImpl->m_nBytes = tSize;
    tImpl->m_tStream.open(tImpl->m_sActive, std::ios::binary | std::ios::app);
    if (!tImpl->m_tStream)
    {
        return StorageResult<std::unique_ptr<RotatingLog>>::Failure(
            StorageStatus::Error(StorageErrc::io_error, L"Cannot open active log"));
    }
    return StorageResult<std::unique_ptr<RotatingLog>>::Success(
        std::unique_ptr<RotatingLog>(new RotatingLog(std::move(tImpl))));
}

StorageStatus RotatingLog::Write(LogLevel tLevel, std::string_view sMessage)
{
    const core::CLogErrorGuard tErrorGuard;
    return WriteRecord(core::FormatLogRecord(static_cast<core::ELogLevel>(tLevel), sMessage));
}

StorageStatus RotatingLog::WriteRecord(std::string_view sLine)
{
    const core::CLogErrorGuard tErrorGuard;
    if (!m_pImpl)
    {
        return StorageStatus::Error(StorageErrc::io_error, L"Log is closed");
    }
    if (sLine.size() > kMaximumFileBytes)
    {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"Single log entry exceeds 4 MB");
    }

    std::scoped_lock tLock(m_pImpl->mutex);
    if (m_pImpl->m_nBytes + sLine.size() > kMaximumFileBytes)
    {
        m_pImpl->m_tStream.flush();
        m_pImpl->m_tStream.close();
        if (auto tStatus = RotateFiles(m_pImpl->m_sActive); !tStatus)
        {
            return tStatus;
        }
        m_pImpl->m_tStream.open(m_pImpl->m_sActive, std::ios::binary | std::ios::trunc);
        if (!m_pImpl->m_tStream)
        {
            return StorageStatus::Error(StorageErrc::io_error, L"Cannot create rotated active log");
        }
        m_pImpl->m_nBytes = 0;
    }
    m_pImpl->m_tStream.write(sLine.data(), static_cast<std::streamsize>(sLine.size()));
    if (!m_pImpl->m_tStream)
    {
        return StorageStatus::Error(StorageErrc::io_error, L"Cannot write active log");
    }
    m_pImpl->m_nBytes += sLine.size();
    m_pImpl->m_tStream.flush();
    if (!m_pImpl->m_tStream)
    {
        return StorageStatus::Error(StorageErrc::io_error, L"Cannot flush active log");
    }
    return StorageStatus::Ok();
}

StorageStatus RotatingLog::Flush()
{
    const core::CLogErrorGuard tErrorGuard;
    if (!m_pImpl)
    {
        return StorageStatus::Ok();
    }
    std::scoped_lock tLock(m_pImpl->mutex);
    m_pImpl->m_tStream.flush();
    return m_pImpl->m_tStream ? StorageStatus::Ok()
                              : StorageStatus::Error(StorageErrc::io_error, L"Cannot flush active log");
}

void RotatingLog::FlushForCleanup() noexcept
{
    try
    {
        (void)Flush();
    }
    catch (...)
    {
        // 析构和 noexcept 移动赋值只做尽力刷新。磁盘错误后的 Status 消息也可能
        // 因 OOM 分配失败；不能让诊断失败终止程序，更不能递归调用同一个日志后端。
    }
}

#ifdef SLINK_STORAGE_TESTS
void TRotatingLogTestAccess::FailStream(RotatingLog &tLog)
{
    if (tLog.m_pImpl)
    {
        tLog.m_pImpl->m_tStream.setstate(std::ios::badbit);
    }
}
#endif

const std::filesystem::path &RotatingLog::active_path() const noexcept
{
    return m_pImpl->m_sActive;
}

} // namespace SLink::storage
