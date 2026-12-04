#pragma once

#include "storage/storage_status.h"
#include "storage/vault.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SLink::terminal {

// 分区只由连接身份组成；显示名、分组、标签下标和编码不参与，防止改名丢历史或串标签。
struct HistoryContext {
    std::string server_id;
    std::string target_identity;
    std::string username;
    std::string shell{"client-posix"};
    bool operator==(const HistoryContext&) const = default;
};

// 客户端不探测远端 Shell；client-posix 范围只额外读取同一可信连接身份的旧 Bash
// 分区，不迁移或改写旧密文。其他 primary.shell 仍保持精确范围。
// 不提供默认构造，避免与现有 List({}, ...)/Clear({}, ...) 的“全部”产生歧义。
struct HistorySuggestionScope {
    explicit HistorySuggestionScope(HistoryContext context) : primary(std::move(context)) {}
    HistoryContext primary;
};

struct CommandHistoryItem {
    std::string id;
    HistoryContext context;
    std::string cwd;
    std::string command;
    std::int64_t last_used{}; // Unix 毫秒。
    std::uint64_t use_count{1};
    bool persistent{true};
};

struct CommandHistoryPreferences {
    bool enabled{true};
    bool persist{true};
};

struct CommandHistoryFilter {
    std::string server_id; // 空字符串表示不限；可按三个字段组合筛选。
    std::string username;
    std::string shell;
};
struct CommandHistoryPage {
    std::vector<CommandHistoryItem> items;
    std::size_t total{};
};

// 完成回调在唯一历史工作线程执行。调用方必须通过 UI dispatcher 投递且校验窗格代次，
// 不得在回调中直接访问 HWND；worker/TLS调用Shutdown仅请求停止，真正join由所有者线程完成。
// Windows DLL_THREAD_DETACH 中不能阻塞或调用可能创建线程的复杂API；该限制同样适用于TLS析构。
// 服务本身须由所有者线程销毁，不能在其自己的回调或TLS析构中销毁最后一个引用。
// 异步方法返回 true 表示已接收并会回调（若提供 done）；false 表示队列已满/停止，
// 没有回调，UI 必须自行结束 loading。已接收的过期查询回调失败但绝不附带旧正文。
// 查询文本载荷自行管理擦除，排队拒绝、拥挤降级及消费者异常也不会跳过释放。
class CommandHistoryService final {
public:
    using StatusCallback = std::function<void(storage::StorageStatus)>;
    using ItemsCallback =
        std::function<void(storage::StorageResult<std::vector<CommandHistoryItem>>)>;
    using PageCallback = std::function<void(storage::StorageResult<CommandHistoryPage>)>;
    using KeyPersistence =
        std::function<storage::StorageStatus(std::string, std::span<const std::byte>)>;
    // 调用方按标签持有并取消自己的请求；令牌仅从 false 改为 true、不复用，
    // 请求之间互相独立，不影响管理查询或采集队列。
    using SuggestionCancellation = std::shared_ptr<const std::atomic_bool>;
    static constexpr std::string_view kVaultKeyName = "terminal-history-v1";
    static constexpr std::size_t kMaximumCommandBytes = 8 * 1024;
    static constexpr std::size_t kMaximumContextItems = 2000;
    static constexpr std::size_t kMaximumItems = 20000;
    static constexpr std::size_t kMaximumCacheBytes = 8 * 1024 * 1024;
    // 有界超取供UI按宽度/编码筛选；实际展示仍限制5项。
    static constexpr std::size_t kMaximumSuggestionCandidates = 32;

    // 仅打开独立历史库，获取一次专用密钥后不再持有 Vault 引用。密钥缺失且库已有记录
    // 时安全失败，绝不换一个新密钥覆盖旧记录。实例由应用级 shared_ptr 共用。
    // persist_key 只在创建/轮换历史密钥时调用；回调宿主须活到 Shutdown 完成。
    // 打开不启动线程；首次入队按需启动，空闲5秒且无待写/清理任务时回收线程与pager缓存。
    // 退场不丢弃运行期密文，后续请求可重新启动；真正销毁只发生在Shutdown。
    static storage::StorageResult<std::shared_ptr<CommandHistoryService>>
    Open(const std::filesystem::path& path, storage::Vault& vault, KeyPersistence persist_key = {});
    ~CommandHistoryService();
    CommandHistoryService(const CommandHistoryService&) = delete;
    CommandHistoryService& operator=(const CommandHistoryService&) = delete;

    void SetPreferences(CommandHistoryPreferences preferences);
    CommandHistoryPreferences preferences() const;
    // 调用方只提交本地保守跟踪器确认的完整单行；不代表远端执行成功。
    // 前导空白、控制字符、多行、非法 UTF-8 和超限输入被跳过，不过滤参数内容。
    // 单条字面 ls/pwd/clear 和简单 cd 导航不再新增；已有记录仍保留在管理列表中。
    bool
    Record(HistoryContext context, std::string cwd, std::string command, StatusCallback done = {});
    // 建议按同目录、已有执行计数的有界频率桶、最近使用排序；仅查询/接受建议不增加计数。
    // 旧库中的基础浏览/导航命令也不推荐，但不自动删除记录或影响目录跟踪。
    // 已接收的取消请求仍回调一次失败；排队和逐行扫描均检查令牌，不仅丢弃 UI 结果。
    bool Suggest(HistoryContext context,
                 std::string cwd,
                 std::string prefix,
                 ItemsCallback done,
                 std::size_t limit = 1,
                 SuggestionCancellation cancellation = {});
    bool Suggest(HistorySuggestionScope scope,
                 std::string cwd,
                 std::string prefix,
                 ItemsCallback done,
                 std::size_t limit = 1,
                 SuggestionCancellation cancellation = {});
    bool List(std::optional<HistoryContext> context,
              std::string search,
              ItemsCallback done,
              std::size_t limit = 100);
    bool List(HistorySuggestionScope scope,
              std::string search,
              ItemsCallback done,
              std::size_t limit = 100);
    // 管理窗口使用分页接口；最多每页 100 条，过滤/计数在工作线程逐行解密，不整库留明文。
    bool ListPage(CommandHistoryFilter filter,
                  std::string search,
                  std::size_t offset,
                  std::size_t limit,
                  PageCallback done);
    storage::StorageStatus status() const;
    // UI 投递的查询结果在真正显示前再次比较此代次，避免清空后迟到结果重新出现。
    std::uint64_t revision() const;
    bool Delete(std::vector<std::string> ids, StatusCallback done = {});
    // 空 context 清空全部；clear 会在入口同步提升代次，丢弃尚未提交的旧采集/查询。
    bool Clear(std::optional<HistoryContext> context = {}, StatusCallback done = {});
    // 与 scoped Suggest/List 完全相同的范围；两个分区的采集屏障一起生效。
    bool Clear(HistorySuggestionScope scope, StatusCallback done = {});
    // 拒绝排队时也会阻止该配置旧终端新增历史；false 的清理请求须由调用方重试。
    bool RemoveServer(std::string server_id, StatusCallback done = {});
    // 启动时传入当前完整配置 ID 集合；按加密索引清理上次未能删除的孤儿分区。
    bool PruneServers(std::vector<std::string> valid_server_ids, StatusCallback done = {});
    bool Flush(StatusCallback done = {});
    void Shutdown();
    static bool IsRecordable(std::string_view command) noexcept;

private:
    bool SuggestContexts(std::vector<HistoryContext> contexts,
                         const std::string& cwd,
                         const std::string& prefix,
                         ItemsCallback done,
                         std::size_t limit,
                         SuggestionCancellation cancellation);
    bool ListContexts(std::vector<HistoryContext> contexts,
                      const std::string& search,
                      ItemsCallback done,
                      std::size_t limit);
    bool ClearContexts(std::optional<std::vector<HistoryContext>> contexts, StatusCallback done);
    struct Impl;
    explicit CommandHistoryService(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
} // namespace SLink::terminal
