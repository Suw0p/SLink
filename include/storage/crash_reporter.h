#pragma once

#include "storage/app_paths.h"
#include "storage/storage_status.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace SLink::storage {

// 密码查看或复制期间宁可不生成应用自己的转储，避免线程栈/寄存器副本泄密。
// 同一线程创建、销毁，可嵌套；只影响 SLink 的 CrashReporter，不宣称能阻止管理员或
// 外部调试器抓取内存。
class SensitiveOperationScope final {
public:
    SensitiveOperationScope() noexcept;
    ~SensitiveOperationScope();
    SensitiveOperationScope(const SensitiveOperationScope&) = delete;
    SensitiveOperationScope& operator=(const SensitiveOperationScope&) = delete;
    [[nodiscard]] static bool Active() noexcept;
};

// 跨线程敏感载荷的生存期标记。构造边界与转储互斥，但不跨线程持有 SRW 锁，也不修改
// 当前线程的 Scope 嵌套深度；可在工作线程创建、UI 线程销毁。载荷必须先清零，再释放
// 最后一个 lease。只抑制应用自己的转储，不阻止外部调试器读取进程。
class SensitiveDataLease final {
public:
    SensitiveDataLease() noexcept;
    ~SensitiveDataLease();
    SensitiveDataLease(const SensitiveDataLease&) = delete;
    SensitiveDataLease& operator=(const SensitiveDataLease&) = delete;
};

struct CrashTimestamp {
    std::uint16_t year{};
    std::uint16_t month{};
    std::uint16_t day{};
    std::uint16_t hour{};
    std::uint16_t minute{};
    std::uint16_t second{};
    std::uint16_t millisecond{};
};

// 安装进程级未处理异常过滤器，只向 AppPaths 指定的便携 logs/crash 写入 minidump；
// 不回退到 TEMP、AppData、注册表或其他位置。崩溃路径验证失败时宁可不生成文件。
class CrashReporter final {
public:
    CrashReporter() = delete;

    // 对同一便携目录重复安装是幂等的；已经生效时拒绝切换到另一个目录。
    static StorageStatus Install(const AppPaths& paths);
    static void Uninstall() noexcept;

    [[nodiscard]] static bool IsInstalled() noexcept;

    // 纯函数辅助接口用于确定性边界测试；生产环境也通过同一逻辑构造 dump 路径。
    [[nodiscard]] static std::wstring BuildDumpFileName(const CrashTimestamp& timestamp,
                                                        std::uint32_t process_id,
                                                        std::uint32_t sequence);
    [[nodiscard]] static std::filesystem::path BuildDumpPath(const AppPaths& paths,
                                                             const CrashTimestamp& timestamp,
                                                             std::uint32_t process_id,
                                                             std::uint32_t sequence);
    [[nodiscard]] static bool IsAllowedDumpPath(const AppPaths& paths,
                                                const std::filesystem::path& candidate);
};

} // namespace SLink::storage
