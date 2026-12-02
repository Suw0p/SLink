#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace SLink::terminal {

// 纯本地 POSIX 静态词典。返回以 prefix 开头、至少追加一个字符的完整候选；
// 不执行命令、不读取路径/环境、不补参数值。复杂 Shell 语法保守返回空。
// 识别已有的必需参数、长选项=值及 Git 全局选项上下文，绝不向参数值中追加选项。
// 调用方负责仅为 Linux/Unix 会话启用，并优先采用精确前缀匹配的本地历史。
[[nodiscard]] std::optional<std::string> CompleteBuiltinCommand(std::string_view prefix);
// 与单候选相同的保守语法，按静态优先级返回最多 limit 个候选（硬上限 5）。
[[nodiscard]] std::vector<std::string> CompleteBuiltinCommands(std::string_view prefix,
                                                               std::size_t limit = 5);

} // namespace SLink::terminal
