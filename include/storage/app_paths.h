#pragma once

#include "storage/storage_status.h"

#include <filesystem>

namespace SLink::storage
{

// 所有应用内部路径都从可执行文件所在目录推导。禁止回退到 AppData、注册表、当前
// 工作目录或 TEMP；程序目录不可写时应拒绝启动，确保便携数据不会污染其他目录。
class AppPaths
{
public:
    static StorageResult<AppPaths> InitializeForCurrentExecutable();

    // 供便携启动器和确定性测试使用。传入值必须是绝对 EXE 文件名，但文件可不存在。
    static StorageResult<AppPaths> InitializeFromExecutablePath(const std::filesystem::path &executable_path);

    [[nodiscard]] const std::filesystem::path &executable_path() const noexcept
    {
        return m_sExecutablePath;
    }
    [[nodiscard]] const std::filesystem::path &application_dir() const noexcept
    {
        return m_sApplicationDir;
    }
    [[nodiscard]] const std::filesystem::path &data_dir() const noexcept
    {
        return m_sDataDir;
    }
    [[nodiscard]] const std::filesystem::path &cache_dir() const noexcept
    {
        return m_sCacheDir;
    }
    [[nodiscard]] const std::filesystem::path &editor_cache_dir() const noexcept
    {
        return m_sEditorCacheDir;
    }
    [[nodiscard]] const std::filesystem::path &logs_dir() const noexcept
    {
        return m_sLogsDir;
    }
    [[nodiscard]] const std::filesystem::path &crash_dir() const noexcept
    {
        return m_sCrashDir;
    }
    [[nodiscard]] std::filesystem::path state_database() const
    {
        return m_sDataDir / L"state.db";
    }
    [[nodiscard]] std::filesystem::path vault_database() const
    {
        return m_sDataDir / L"vault.db";
    }
    [[nodiscard]] std::filesystem::path terminal_history_database() const
    {
        return m_sDataDir / L"terminal_history.db";
    }
    [[nodiscard]] std::filesystem::path known_hosts() const
    {
        return m_sDataDir / L"known_hosts";
    }

    // 解析已存在的父目录和重解析点，确认内部路径最终仍位于 EXE 目录之下，防止通过
    // 符号链接或 ".." 把缓存、日志和数据库写到应用目录之外。
    [[nodiscard]] bool ContainsInternalPath(const std::filesystem::path &path) const;

private:
    std::filesystem::path m_sExecutablePath;
    std::filesystem::path m_sApplicationDir;
    std::filesystem::path m_sDataDir;
    std::filesystem::path m_sCacheDir;
    std::filesystem::path m_sEditorCacheDir;
    std::filesystem::path m_sLogsDir;
    std::filesystem::path m_sCrashDir;
};

} // namespace SLink::storage
