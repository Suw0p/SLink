#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace SLink::terminal {

enum class WorkingDirectoryConfidence : std::uint8_t {
    Unknown,
    Inferred,
    Explicit,
};

// 目录只来自终端观察；推测路径不是远端 Shell cwd 的权威证明。revision 还在提交时
// 递增，用于让删除、移动等任意命令之后的旧文件验证结果失效。
struct WorkingDirectorySnapshot {
    std::string path;
    WorkingDirectoryConfidence confidence{WorkingDirectoryConfidence::Unknown};
    std::uint64_t revision{};

    [[nodiscard]] bool usable() const noexcept {
        return confidence != WorkingDirectoryConfidence::Unknown && !path.empty() &&
               path.front() == '/';
    }
    bool operator==(const WorkingDirectorySnapshot&) const = default;
};

struct SubmittedClientCommand {
    std::string command;
    WorkingDirectorySnapshot directory;
    ~SubmittedClientCommand();
};

enum class CompletionPathKind : std::uint8_t {
    None,
    Executable,
    Directory,
    FileArgument,
    Unsupported,
};

struct CompletionPathCandidate {
    CompletionPathKind kind{CompletionPathKind::None};
    std::string path;
    bool relative{};
};

// 只解析字面路径，绝不执行 Shell 展开。无法解析当前目录时仍返回相应 kind 和空 path，
// 调用方必须隐藏候选，而不是将它重新当作普通历史显示。
// known_path_argument 表示候选由文件缓存补出末参数，即便命令首词本身含路径，也必须
// 优先验证这个末参数，而不是仅验证用户已经输入的可执行程序。
[[nodiscard]] CompletionPathCandidate
AnalyzeCompletionPathCandidate(std::string_view command,
                               const WorkingDirectorySnapshot& directory,
                               std::string_view verified_home = {},
                               bool known_path_argument = false);
// 最多返回程序首词与末参数两个目标，必须全部通过验证。泛用命令为空；不支持的
// 语法返回单个 Unsupported。避免“只验证程序”或“只验证文件参数”互相绕过。
[[nodiscard]] std::vector<CompletionPathCandidate>
AnalyzeCompletionPathTargets(std::string_view command,
                             const WorkingDirectorySnapshot& directory,
                             std::string_view verified_home = {},
                             bool known_path_argument = false);
[[nodiscard]] std::optional<std::string>
ResolveCompletionPath(std::string_view path,
                      const WorkingDirectorySnapshot& directory,
                      std::string_view verified_home = {});

// 纯客户端目录状态机。只有带真实回显的已提交命令和随后出现的空提示符才能推动 cd
// 推测；basename 本身绝不建立目录。该对象不访问网络，也不记录诊断正文。
class WorkingDirectoryTracker final {
public:
    ~WorkingDirectoryTracker();
    [[nodiscard]] const WorkingDirectorySnapshot& snapshot() const noexcept;
    void SetVerifiedHomeDirectory(std::string_view home);
    void ObservePrompt(std::string_view prompt_directory,
                       std::optional<std::string_view> submitted_command = {});
    void NotifySubmission() noexcept;
    void Invalidate() noexcept;
    void Reset() noexcept;

private:
    void Set(std::string path, WorkingDirectoryConfidence confidence);
    void SetSymbolic(std::string path);
    WorkingDirectorySnapshot current_;
    std::string home_;
    std::string prompt_directory_;
    std::string previous_path_;
    // home 尚未取得时，仅保存由真实 ~ 提示符与简单 cd 构成的有界逻辑链。
    std::string symbolic_path_;
    std::string previous_symbolic_path_;
    bool home_anchor_allowed_{true};
};

} // namespace SLink::terminal
