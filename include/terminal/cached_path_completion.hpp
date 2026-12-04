#pragma once

#include "terminal/command_history.hpp"
#include "transfer/endpoint.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace SLink::terminal {

struct CachedPathCompletionStats {
    std::size_t sessions{}, directories{}, entries{}, payload_bytes{};
};

// 只复用用户已经浏览的 SFTP 目录，不探测终端 cwd、不访问网络、不持久化。
// 身份与历史相同，但 shell 不参与：同一已校验主机密钥和账号才能复用目录快照。
// 文件浏览连接结束即撤销其代次，迟到枚举不能重新填充已关闭连接的缓存。
class CachedPathCompletion final {
public:
    using TimePoint = std::chrono::steady_clock::time_point;
    using Clock = std::function<TimePoint()>;
    using Cancellation = std::function<bool()>;
    using ExpiryCallback = std::function<void(TimePoint)>;
    struct PreparedDirectory;
    using PreparedDirectoryPtr = std::shared_ptr<const PreparedDirectory>;
    static constexpr std::size_t kMaximumSessions = 128;
    static constexpr std::size_t kMaximumDirectories = 128;
    static constexpr std::size_t kMaximumEntries = 8192;
    static constexpr std::size_t kMaximumPayloadBytes = 2 * 1024 * 1024;
    // 页面仍只展示5条；调用方可先取得有界候选池，再过滤失效项并补足可见建议。
    static constexpr std::size_t kMaximumSuggestionCandidates = 32;
    static constexpr auto kLifetime = std::chrono::minutes(5);

    explicit CachedPathCompletion(Clock clock = {});
    ~CachedPathCompletion();
    CachedPathCompletion(const CachedPathCompletion&) = delete;
    CachedPathCompletion& operator=(const CachedPathCompletion&) = delete;

    // verified_home 只能来自已认证 SFTP 的 realpath(".")，不是用户配置或文件页路径。
    // 它是 SFTP 初始 home 快照，不是 Shell 实时 $HOME；建议仅供选择，不是路径权威。
    // 返回 0 表示不支持该路径/身份或缓存不可用；浏览和普通终端不受影响。
    [[nodiscard]] std::uint64_t BeginSession(HistoryContext identity,
                                             std::string verified_home) noexcept;
    void EndSession(const HistoryContext& identity, std::uint64_t generation) noexcept;
    void InvalidateServer(std::string_view server_id) noexcept;
    void Clear() noexcept;
    // 通知只在成功发布目录快照后发出，且不持有缓存锁；宿主用单次计时器调度回收。
    // 取消通知不会撤回已开始的调用，宿主回调仍需使用自身弱生命周期保护。
    void SetExpiryCallback(ExpiryCallback callback);
    void CollectExpired() noexcept;
    [[nodiscard]] std::optional<TimePoint> next_expiry() const noexcept;
    // 枚举线程只构建有界不可变快照；UI 在确认请求仍有效后短锁发布，不再扫描目录。
    [[nodiscard]] PreparedDirectoryPtr
    PrepareDirectory(const HistoryContext& identity,
                     std::uint64_t generation,
                     const transfer::FileUri& directory,
                     std::span<const transfer::DirectoryEntry> entries,
                     const Cancellation& cancelled = {}) const noexcept;
    void PublishDirectory(PreparedDirectoryPtr prepared) noexcept;
    // 单目录可借用全局项数/载荷预算；新快照优先，必要时淘汰旧目录，不固定截断前512项。
    void StoreDirectory(const HistoryContext& identity,
                        std::uint64_t generation,
                        const transfer::FileUri& directory,
                        std::span<const transfer::DirectoryEntry> entries,
                        const Cancellation& cancelled = {}) noexcept;

    // 返回完整 UTF-8 命令，不执行。只支持未引用的绝对路径和 ~/；后者以 SFTP 初始
    // home 为依据，无法跟随 Shell 后续修改 HOME。没有可靠终端 cwd，
    // 因此绝不把文件页当前目录用于相对路径。复杂语法、未缓存/过期目录直接无候选。
    // limit 默认5，上限 kMaximumSuggestionCandidates；不表示最终界面的可见数量。
    [[nodiscard]] std::vector<std::string> Suggest(const HistoryContext& identity,
                                                   std::string_view prefix,
                                                   std::size_t limit = 5) const noexcept;
    // 仅在调用方提供终端自己的完整绝对 cwd 时生成相对路径候选；不读取文件页 cwd。
    // 支持简单字面引号/转义，程序首词路径只返回普通文件，cd 只返回目录。
    // '.'/'..' 只用于寻找可能的缓存，不能证明符号链接下的实际目标；调用方必须再以
    // 原始相对拼写做远端校验，不得把此处的词法查找路径当成真实路径。
    [[nodiscard]] std::vector<std::string> Suggest(const HistoryContext& identity,
                                                   std::string_view prefix,
                                                   std::string_view absolute_cwd,
                                                   std::size_t limit = 5) const noexcept;
    [[nodiscard]] CachedPathCompletionStats stats() const noexcept;
    // 候选展示和接受时都应比较代次，避免浏览连接关闭/过期后接受旧路径建议。
    [[nodiscard]] std::uint64_t revision() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace SLink::terminal
