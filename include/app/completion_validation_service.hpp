#pragma once

#include "app/file_session_controller.hpp"
#include "terminal/command_history.hpp"
#include "terminal/working_directory.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace SLink::app
{

struct CompletionValidationIdentity
{
    storage::ServerProfile profile;
    terminal::HistoryContext context;
    std::uint64_t configuration_generation{};
    // 调度入口与原生连接工厂共用同一身份约束，避免两条入口的校验逐渐分叉。
    [[nodiscard]] bool valid() const noexcept;
};

struct CompletionValidationTarget
{
    std::string path;
    transfer::FileKind expected_kind{transfer::FileKind::Regular};
    // 普通路径参数可指向文件或目录；程序首词保持默认 false，不能把目录当可执行程序。
    bool allow_directory{};
    // 新建目标不能按“必须存在”过滤；只读检查父目录/最近的已有目录，不创建文件。
    terminal::CompletionPathRequirement requirement{terminal::CompletionPathRequirement::Existing};
    bool operator==(const CompletionValidationTarget &) const = default;
    [[nodiscard]] bool valid() const noexcept;
};

struct CompletionValidationResult
{
    Status status;
    std::string verified_home;
    std::vector<bool> valid;
    std::uint64_t request_id{};
    std::chrono::steady_clock::time_point validated_at{};
};

using CompletionValidationCancellation = std::shared_ptr<const std::atomic_bool>;

// 专用只读能力，不向补全调用方暴露读正文、写文件或执行命令的接口。
class ICompletionMetadataConnection
{
public:
    virtual ~ICompletionMetadataConnection() = default;
    [[nodiscard]] virtual const std::string &verified_home() const noexcept = 0;
    [[nodiscard]] virtual Result<std::vector<bool>> Validate(std::span<const CompletionValidationTarget> targets,
                                                             std::chrono::steady_clock::time_point deadline,
                                                             const CompletionValidationCancellation &cancellation) = 0;
};

// 工厂运行在后台。材料必须预先以非交互方式获取；这里绝不确认主机密钥或弹出认证框。
[[nodiscard]] Result<std::unique_ptr<ICompletionMetadataConnection>>
OpenCompletionMetadataConnection(CompletionValidationIdentity identity,
                                 FileSessionAuthentication authentication,
                                 std::filesystem::path known_hosts,
                                 const CompletionValidationCancellation &cancellation);

class CompletionValidationService final
{
public:
    using Factory = std::function<Result<std::unique_ptr<ICompletionMetadataConnection>>(
        const CompletionValidationIdentity &, const CompletionValidationCancellation &)>;
    using Completion = std::function<void(CompletionValidationResult)>;
    struct Options
    {
        std::size_t maximum_connections{4};
        std::chrono::milliseconds idle_timeout{60'000};
        std::chrono::milliseconds failure_cooldown{30'000};
        std::chrono::milliseconds query_timeout{1'000};
        // 内部资源策略，不对应界面设置；最后一个worker须先完成连接物理回收才退出。
        // 所有标签取消且无活动/排队/退役资源时立即退出，不受此空闲宽限限制。
        std::chrono::milliseconds worker_idle_timeout{60'000};
    };

    CompletionValidationService(std::shared_ptr<ssh::IUiDispatcher> dispatcher, Factory factory);
    CompletionValidationService(std::shared_ptr<ssh::IUiDispatcher> dispatcher, Factory factory, Options options);
    ~CompletionValidationService();
    CompletionValidationService(const CompletionValidationService &) = delete;
    CompletionValidationService &operator=(const CompletionValidationService &) = delete;

    // 同一 pane 只保留最新请求；空 targets 也可建立连接并返回 SFTP 主目录快照。
    // 原生线程仍在收尾且占满容量时立即拒绝，不等待TLS、不保留本次身份/回调；
    // 调用方可在后续输入时重试，不能把false当成已经接受的后台工作。
    [[nodiscard]] bool Request(std::uint64_t pane_id,
                               CompletionValidationIdentity identity,
                               std::vector<CompletionValidationTarget> targets,
                               Completion completion);
    void Cancel(std::uint64_t pane_id) noexcept;
    // 文件可能变化时仅撤销结果，不中断半途SFTP操作或重新认证。
    void InvalidateResults(std::string_view server_id) noexcept;
    void InvalidateServer(std::string_view server_id) noexcept;
    // 首个外部调用完成join；并发/重入调用只请求停止，析构仍等待完整关闭完成。
    // 服务须由所有者线程销毁，不能在它自己的Completion捕获析构中销毁服务本身。
    void Shutdown() noexcept;

private:
    friend struct CompletionValidationServiceTestAccess;
    struct Diagnostics
    {
        std::size_t running_workers{}, registered_threads{}, connections{}, retiring{};
        std::size_t pending_requests{}, clients{}, latest_requests{};
        std::size_t native_finished_threads{};
        std::size_t cached_results{};
    };
    [[nodiscard]] Diagnostics DiagnosticsForTests() const;
    struct Impl;
    std::unique_ptr<Impl> m_pImpl;
};

} // namespace SLink::app
