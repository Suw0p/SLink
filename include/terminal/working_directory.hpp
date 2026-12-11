#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace SLink::terminal
{

enum class WorkingDirectoryConfidence : std::uint8_t
{
    Unknown,
    Inferred,
    Explicit,
    Reported,
};

// 目录只来自终端观察；推测路径不是远端 Shell cwd 的权威证明。revision 还在提交时
// 递增，用于让删除、移动等任意命令之后的旧文件验证结果失效。
struct WorkingDirectorySnapshot
{
    std::string path;
    WorkingDirectoryConfidence confidence{WorkingDirectoryConfidence::Unknown};
    std::uint64_t revision{};
    // SSH认证账户的SFTP home不等于切换用户/新Shell后的HOME。资格在本会话内
    // 只可撤销，Reset新会话才恢复；明确cwd仍可用于相对路径，不恢复旧home展开。
    bool home_context_trusted{true};

    [[nodiscard]] bool usable() const noexcept
    {
        return confidence != WorkingDirectoryConfidence::Unknown && !path.empty() && path.front() == '/';
    }
    bool operator==(const WorkingDirectorySnapshot &) const = default;
};

struct SubmittedClientCommand
{
    std::string command;
    WorkingDirectorySnapshot directory;
    ~SubmittedClientCommand();
};

enum class CompletionPathKind : std::uint8_t
{
    None,
    Executable,
    Directory,
    FileArgument,
    Unsupported,
};

enum class CompletionPathRequirement : std::uint8_t
{
    Existing,
    ParentDirectory,
    ExistingAncestor,
};

inline constexpr std::size_t kMaximumCompletionPathTargets = 5;

struct CompletionPathCandidate
{
    CompletionPathKind kind{CompletionPathKind::None};
    std::string path;
    bool relative{};
    // 创建目标不要求自身已存在，但仍必须保留目录隔离与父目录/祖先校验，不能降为None。
    CompletionPathRequirement requirement{CompletionPathRequirement::Existing};
};

// 只解析字面路径，绝不执行 Shell 展开。无法解析当前目录时仍返回相应 kind 和空 path，
// 调用方必须隐藏候选，而不是将它重新当作普通历史显示。
// known_path_argument 表示候选由文件缓存补出末参数，即便命令首词本身含路径，也必须
// 优先验证这个末参数，而不是仅验证用户已经输入的可执行程序。
[[nodiscard]] CompletionPathCandidate AnalyzeCompletionPathCandidate(std::string_view command,
                                                                     const WorkingDirectorySnapshot &directory,
                                                                     std::string_view verified_home = {},
                                                                     bool known_path_argument = false);
// 白名单 cat/mkdir/touch/cp/mv 识别输入与创建目标；grep/head/tail/less 按参数角色
// 区分文件、搜索模式和选项值（含 -- 及明确支持的选项）。未知命令保留程序首词/
// 显式末参数语义。最多5个目标，必须全部通过验证；超额/不支持的语法返回单个
// Unsupported。泛用命令为空，不猜任意命令的裸参数。
[[nodiscard]] std::vector<CompletionPathCandidate>
AnalyzeCompletionPathTargets(std::string_view command,
                             const WorkingDirectorySnapshot &directory,
                             std::string_view verified_home = {},
                             bool known_path_argument = false);
[[nodiscard]] std::optional<std::string> ResolveCompletionPath(std::string_view path,
                                                               const WorkingDirectorySnapshot &directory,
                                                               std::string_view verified_home = {});
[[nodiscard]] bool IsValidReportedWorkingDirectory(std::string_view path) noexcept;

// 纯客户端目录状态机。只有带真实回显的已提交命令和随后出现的空提示符才能推动 cd
// 推测；basename 本身绝不建立目录。该对象不访问网络，也不记录诊断正文。
class WorkingDirectoryTracker final
{
public:
    ~WorkingDirectoryTracker();
    [[nodiscard]] const WorkingDirectorySnapshot &snapshot() const noexcept;
    void SetVerifiedHomeDirectory(std::string_view home);
    // 被动接受远端声明；不改变连接身份，也不证明命令执行成功。
    bool ObserveReportedDirectory(std::string_view path);
    void ObservePrompt(std::string_view prompt_directory, std::optional<std::string_view> submitted_command = {});
    void NotifySubmission() noexcept;
    void Invalidate() noexcept;
    // 本地开关/错误处理清除目录载荷，但不能冒充新会话恢复已撤销的home身份资格。
    void ClearDirectoryContext() noexcept;
    void Reset() noexcept;

private:
    void Set(std::string path, WorkingDirectoryConfidence confidence);
    void SetSymbolic(std::string path);
    void RevokeHomeContext() noexcept;
    WorkingDirectorySnapshot m_tCurrent;
    std::string m_sHome;
    std::string m_sPromptDirectory;
    std::string m_sPreviousPath;
    // home 尚未取得时，仅保存由真实 ~ 提示符与简单 cd 构成的有界逻辑链。
    std::string m_sSymbolicPath;
    std::string m_sPreviousSymbolicPath;
    bool m_bReportedFresh{};
    WorkingDirectorySnapshot m_tReportOrigin;
};

} // namespace SLink::terminal
