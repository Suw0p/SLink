#include "terminal/working_directory.hpp"

#include <array>
#include <initializer_list>
#include <utility>
#include <vector>

namespace SLink::terminal {
namespace {

void Wipe(std::string& text) noexcept {
    volatile char* data = text.empty() ? nullptr : text.data();
    for (std::size_t i = 0; i < text.size(); ++i)
        data[i] = 0;
    text.clear();
}

bool ValidText(std::string_view text) noexcept {
    if (text.size() > 32768)
        return false;
    for (std::size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        if (first < 0x20 || first == 0x7f)
            return false;
        if (first < 0x80)
            continue;
        const std::size_t tail = first >= 0xc2 && first <= 0xdf   ? 1
                                 : first >= 0xe0 && first <= 0xef ? 2
                                 : first >= 0xf0 && first <= 0xf4 ? 3
                                                                  : 0;
        if (!tail || i + tail > text.size())
            return false;
        const auto second = static_cast<unsigned char>(text[i]);
        if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
            (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
            return false;
        std::uint32_t scalar = first & (tail == 1 ? 0x1fU : tail == 2 ? 0x0fU : 0x07U);
        for (std::size_t n = 0; n < tail; ++n)
            if (const auto byte = static_cast<unsigned char>(text[i++]); (byte & 0xc0) != 0x80)
                return false;
            else
                scalar = (scalar << 6) | (byte & 0x3f);
        if ((scalar >= 0x80 && scalar <= 0x9f) || scalar == 0x2028 || scalar == 0x2029 ||
            scalar == 0x061c || scalar == 0x200e || scalar == 0x200f ||
            (scalar >= 0x202a && scalar <= 0x202e) || (scalar >= 0x2066 && scalar <= 0x2069))
            return false;
    }
    return true;
}

// 功能一：有界的 Shell 字面参数分析。只生成路径校验需求，绝不执行或扩展 Shell 语法。
struct LiteralWords {
    // 只需首词、第二词与末词；避免解析长命令时逐参数保留明文副本。
    std::array<std::string, 3> words;
    std::array<bool, 3> expand_home{};
    std::array<std::string, 32> arguments;
    std::array<bool, 32> argument_home{};
    std::size_t count{};
    bool valid{true};
    ~LiteralWords() {
        for (auto& word : words)
            Wipe(word);
        for (auto& word : arguments)
            Wipe(word);
    }
    [[nodiscard]] std::size_t last() const noexcept {
        return count < 3 ? count - 1 : 2;
    }
};

void ParseWords(std::string_view command, LiteralWords& result, bool retain_arguments = false) {
    if (command.size() > 8192 || !ValidText(command)) {
        result.valid = false;
        return;
    }
    std::size_t offset = 0;
    while (offset < command.size()) {
        while (offset < command.size() && command[offset] == ' ')
            ++offset;
        if (offset == command.size())
            break;
        const auto index = result.count < 2 ? result.count : 2;
        auto& word = result.words[index];
        Wipe(word);
        // 一次分配，避免拼接转义后的参数时遗留释放前未擦除的增长缓冲区。
        word.reserve(command.size());
        result.expand_home[index] = command[offset] == '~';
        ++result.count;
        char quote = 0;
        while (offset < command.size()) {
            const char ch = command[offset++];
            if (!quote && ch == ' ')
                break;
            if (quote == '\'') {
                if (ch == '\'')
                    quote = 0;
                else
                    word.push_back(ch);
                continue;
            }
            if (ch == '\\') {
                if (word.find('/') == word.npos)
                    result.expand_home[index] = false;
                if (offset == command.size()) {
                    result.valid = false;
                    return;
                }
                const auto escaped = command[offset++];
                if (quote == '"' && escaped != '\\' && escaped != '"' && escaped != '$' &&
                    escaped != '`')
                    word.push_back('\\');
                word.push_back(escaped);
                continue;
            }
            if (ch == '"') {
                if (word.find('/') == word.npos)
                    result.expand_home[index] = false;
                quote = quote == '"' ? 0 : '"';
                continue;
            }
            if (!quote && ch == '\'') {
                if (word.find('/') == word.npos)
                    result.expand_home[index] = false;
                quote = '\'';
                continue;
            }
            if (ch == '$' || ch == '`' || ch == '!' ||
                (!quote && (ch == ';' || ch == '&' || ch == '|' || ch == '<' || ch == '>' ||
                            ch == '(' || ch == ')' || ch == '{' || ch == '}' || ch == '*' ||
                            ch == '?' || ch == '[' || ch == ']' || ch == '#'))) {
                result.valid = false;
                return;
            }
            word.push_back(ch);
        }
        if (quote) {
            result.valid = false;
            return;
        }
        if (retain_arguments && result.count <= result.arguments.size()) {
            result.arguments[result.count - 1] = word;
            result.argument_home[result.count - 1] = result.expand_home[index];
        }
    }
}

std::string_view Basename(std::string_view path) noexcept {
    while (path.size() > 1 && path.back() == '/')
        path.remove_suffix(1);
    if (path == "/")
        return path;
    const auto slash = path.rfind('/');
    return slash == path.npos ? path : path.substr(slash + 1);
}

std::optional<std::string> LogicalPath(std::string_view path) {
    if (path.empty() || path.front() != '/' || !ValidText(path))
        return {};
    std::vector<std::string_view> parts;
    for (std::size_t offset = 1; offset <= path.size();) {
        const auto end = path.find('/', offset);
        const auto part =
            path.substr(offset, end == path.npos ? path.size() - offset : end - offset);
        if (part == "..") {
            if (!parts.empty())
                parts.pop_back();
        } else if (!part.empty() && part != ".")
            parts.push_back(part);
        if (end == path.npos)
            break;
        offset = end + 1;
    }
    std::string result;
    result.reserve(path.size());
    for (const auto part : parts) {
        result.push_back('/');
        result.append(part);
    }
    if (result.empty())
        result = "/";
    return result;
}

std::optional<std::string> SymbolicPath(std::string_view path) {
    if ((path != "~" && !path.starts_with("~/")) || !ValidText(path))
        return {};
    std::vector<std::string_view> parts;
    for (std::size_t offset = 2; offset <= path.size();) {
        const auto end = path.find('/', offset);
        const auto part =
            path.substr(offset, end == path.npos ? path.size() - offset : end - offset);
        if (part == "..") {
            // 未知 home 的父目录名不可由 basename 证明，不把 ~/.. 猜成某个绝对路径。
            if (parts.empty())
                return {};
            parts.pop_back();
        } else if (!part.empty() && part != ".")
            parts.push_back(part);
        if (end == path.npos)
            break;
        offset = end + 1;
    }
    std::string result("~");
    result.reserve(path.size());
    for (const auto part : parts) {
        result.push_back('/');
        result.append(part);
    }
    return result;
}

std::optional<std::string>
SymbolicCdTarget(const LiteralWords& words, std::string_view current, std::string_view previous) {
    if (!words.valid || !words.count || words.words[0] != "cd")
        return {};
    if (words.count == 1)
        return std::string("~");
    const auto target = words.count == 2 ? 1U : 2U;
    if (words.count > 3 || (words.count == 3 && words.words[1] != "--"))
        return {};
    const auto& path = words.words[target];
    if (path == "-")
        return previous.empty() ? std::optional<std::string>{} : std::string(previous);
    if (path.empty() || path.front() == '/' ||
        (path.front() == '-' && !(words.count == 3 && words.words[1] == "--")))
        return {};
    if (words.expand_home[target] && path.front() == '~')
        return SymbolicPath(path);
    if (current.empty() || current.size() + 1 + path.size() > 32768)
        return {};
    std::string joined(current);
    joined.push_back('/');
    joined.append(path);
    return SymbolicPath(joined);
}

std::optional<std::string> Resolve(std::string_view path,
                                   const WorkingDirectorySnapshot& directory,
                                   std::string_view home,
                                   bool expand_home) {
    if (path.empty() || !ValidText(path))
        return {};
    if (path.front() == '/')
        return std::string(path);
    if (expand_home && path.front() == '~') {
        if (!directory.home_context_trusted)
            return {};
        if (path.size() > 1 && path[1] != '/')
            return {};
        if (home.empty() || home.front() != '/' || !ValidText(home))
            return {};
        std::string result(home);
        while (result.size() > 1 && result.back() == '/')
            result.pop_back();
        if (path.size() > 1) {
            if (result == "/")
                result.clear();
            result.append(path.substr(1));
        }
        return result;
    }
    if (!directory.usable() || !ValidText(directory.path))
        return {};
    std::string result(directory.path);
    if (result.back() != '/')
        result.push_back('/');
    result.append(path);
    return result;
}

struct DirectoryChange {
    bool unknown_directory{};
    bool unknown_home_context{};
};

DirectoryChange ClassifyDirectoryChange(const LiteralWords& words) noexcept {
    if (!words.valid || !words.count)
        return {!words.valid, !words.valid};
    std::string_view first = words.words[0];
    if (first.find('=') != first.npos)
        return {true, true};
    first = Basename(first);
    bool wrapped{};
    if (first == "command" || first == "builtin") {
        if (words.count < 2)
            return {};
        // 这些 Shell wrapper 可直接调用改变父 Shell cwd 的 builtin；不能将其当成
        // 普通外部程序。带选项/嵌套 wrapper 不在本轮语法范围内，直接撤销推测。
        first = words.words[1];
        wrapped = true;
        if (first == "cd")
            return {true, false}; // 只是不猜wrapper的cwd效果，不等于切换HOME身份。
        if (first == "command" || first == "builtin" || first.starts_with('-'))
            return {true, true};
    }
    if (first.find('=') != first.npos)
        return {true, true};
    first = Basename(first);
    if (first == "sudo" || first == "doas") {
        // 无选项的普通外部命令不会改变父Shell cwd，不让日常sudo ls/cat丢失目录。
        // -s/-i、带用户/复杂wrapper等暂不猜参数角色，等待绝对prompt或被动目录报告。
        if (wrapped || words.count < 2 || words.words[1].starts_with('-'))
            return {true, true};
        first = words.words[1];
    }
    // 先检查赋值，不能在取basename时丢掉HOME=/other里的'='。
    if (first.find('=') != first.npos)
        return {true, true};
    // /bin/bash等绝对路径入口与裸命令相同；新Shell的紧凑prompt可能仍是同一末级名。
    first = Basename(first);
    if (first == "pushd" || first == "popd")
        return {true, false};
    for (const auto command : {"ssh",
                               "su",
                               "sudo",
                               "doas",
                               "login",
                               "exec",
                               "source",
                               ".",
                               "eval",
                               "bash",
                               "sh",
                               "zsh",
                               "ksh",
                               "fish",
                               "csh",
                               "tcsh",
                               "export",
                               "unset"})
        if (first == command)
            return {true, true};
    return {};
}

} // namespace

SubmittedClientCommand::~SubmittedClientCommand() {
    Wipe(command);
    Wipe(directory.path);
}

std::optional<std::string> ResolveCompletionPath(std::string_view path,
                                                 const WorkingDirectorySnapshot& directory,
                                                 std::string_view verified_home) {
    return Resolve(path, directory, verified_home, true);
}

bool IsValidReportedWorkingDirectory(std::string_view path) noexcept {
    if (path.empty() || path.front() != '/' || path.starts_with("//") || !ValidText(path))
        return false;
    while (path.size() > 1 && path.back() == '/')
        path.remove_suffix(1);
    for (std::size_t begin = 1; begin < path.size();) {
        const auto end = path.find('/', begin);
        const auto part = path.substr(begin, end == path.npos ? path.npos : end - begin);
        if (part.empty() || part == "." || part == "..")
            return false; // 不词法改写带符号链接的 '..' 来冒充明确目录。
        if (end == path.npos)
            break;
        begin = end + 1;
    }
    return true;
}

namespace {

CompletionPathCandidate AnalyzeParsedPathCandidate(const LiteralWords& words,
                                                   const WorkingDirectorySnapshot& directory,
                                                   std::string_view verified_home,
                                                   bool known_path_argument) {
    if (!words.valid || !words.count || words.words[0].empty())
        return {CompletionPathKind::Unsupported, {}, false};
    std::size_t target = 0;
    CompletionPathKind kind = CompletionPathKind::None;
    if (words.words[0] == "cd") {
        kind = CompletionPathKind::Directory;
        if (words.count == 1) {
            const auto path = Resolve("~", directory, verified_home, true);
            return {kind, path.value_or(std::string{}), false};
        }
        if (words.count == 2)
            target = 1;
        else if (words.count == 3 && words.words[1] == "--")
            target = 2;
        else
            return {CompletionPathKind::Unsupported, {}, false};
        if (words.words[target] == "-")
            return {kind, {}, true};
        if (!words.words[target].empty() && words.words[target].front() == '-' &&
            !(words.count == 3 && words.words[1] == "--"))
            return {CompletionPathKind::Unsupported, {}, false};
    } else if (known_path_argument && words.count > 1) {
        // 缓存补的是末参数，不是用户已经输入的可执行文件。尤其 /bin/cat ./file
        // 必须校验 ./file，否则仅确认 /bin/cat 存在会放过已经被删除的文件建议。
        target = words.last();
        // 引号和反斜杠不会阻止命令将 '-file' 解释成选项。缓存的字面文件参数必须
        // 使用 ./-file 或绝对路径，不能将存在性验证误当成选项语义验证。
        if (words.words[target].starts_with('-'))
            return {CompletionPathKind::Unsupported, {}, true};
        kind = CompletionPathKind::FileArgument;
    } else if (words.words[0].find('/') != std::string::npos) {
        kind = CompletionPathKind::Executable;
    } else if (words.count > 1) {
        target = words.last();
        const auto& word = words.words[target];
        if (word.starts_with('/') || word.starts_with("./") || word.starts_with("../") ||
            (words.expand_home[target] && word.starts_with("~/")))
            kind = CompletionPathKind::FileArgument;
    }
    if (kind == CompletionPathKind::None)
        return {};
    const auto& path = words.words[target];
    const bool relative = path.empty() || (path.front() != '/' &&
                                           !(words.expand_home[target] && path.front() == '~'));
    return {
        kind,
        Resolve(path, directory, verified_home, words.expand_home[target]).value_or(std::string{}),
        relative};
}

enum class KnownPathCommand {
    None,
    Cat,
    Mkdir,
    Touch,
    Copy,
    Move,
    Grep,
    Head,
    Tail,
    Less,
    WordCount,
    Stat
};

KnownPathCommand KnownCommand(std::string_view word) noexcept {
    if (word.starts_with("/usr/bin/"))
        word.remove_prefix(9);
    else if (word.starts_with("/bin/"))
        word.remove_prefix(5);
    // 按语法家族注册；新增命令必须明确参数角色，不能把任意裸参数猜成路径。
    constexpr std::pair<std::string_view, KnownPathCommand> commands[]{
        {"cat", KnownPathCommand::Cat},
        {"mkdir", KnownPathCommand::Mkdir},
        {"touch", KnownPathCommand::Touch},
        {"cp", KnownPathCommand::Copy},
        {"mv", KnownPathCommand::Move},
        {"grep", KnownPathCommand::Grep},
        {"head", KnownPathCommand::Head},
        {"tail", KnownPathCommand::Tail},
        {"less", KnownPathCommand::Less},
        {"wc", KnownPathCommand::WordCount},
        {"stat", KnownPathCommand::Stat}};
    for (const auto& [name, kind] : commands)
        if (word == name)
            return kind;
    return KnownPathCommand::None;
}

struct LiteralArgument {
    std::string_view text;
    bool expand_home{};
};

std::vector<CompletionPathCandidate> UnsupportedTargets() {
    return {{CompletionPathKind::Unsupported, {}, false}};
}

// wc/stat共享“选项值不是文件、其余操作数必须存在”的家族；仅支持GNU常用字面语法。
std::vector<CompletionPathCandidate>
AnalyzeSimpleReadTargets(const LiteralWords& words,
                         KnownPathCommand command,
                         const WorkingDirectorySnapshot& directory,
                         std::string_view home) {
    std::vector<CompletionPathCandidate> targets;
    if (words.words[0].find('/') != std::string::npos)
        targets.push_back(AnalyzeParsedPathCandidate(words, directory, home, false));
    bool ended{};
    const bool stat = command == KnownPathCommand::Stat;
    for (std::size_t i = 1; i < words.count; ++i) {
        const auto word = words.arguments[i];
        if (!ended && word == "--") {
            ended = true;
            continue;
        }
        if (!ended && word.size() > 1 && word.front() == '-') {
            if (word == "--help" || word == "--version")
                return targets; // 不读取操作数，但显式程序路径仍须存在。
            if (word.starts_with("--")) {
                const auto equal = word.find('=');
                const auto name = word.substr(0, equal);
                const bool takes_value =
                    stat && (name == "--format" || name == "--printf" || name == "--cached");
                if (takes_value) {
                    if (equal == word.npos && ++i == words.count)
                        return UnsupportedTargets();
                } else if (equal != word.npos ||
                           (stat ? (name != "--dereference" && name != "--file-system" &&
                                    name != "--terse")
                                 : (name != "--bytes" && name != "--chars" && name != "--lines" &&
                                    name != "--max-line-length" && name != "--words")))
                    return UnsupportedTargets();
            } else {
                for (std::size_t n = 1; n < word.size(); ++n) {
                    if (stat && word[n] == 'c') {
                        if (n + 1 == word.size() && ++i == words.count)
                            return UnsupportedTargets();
                        break; // -c后余下字节或下一个词均为格式字符串，不校验为文件。
                    }
                    if ((stat ? std::string_view("Lft") : std::string_view("cmlLw"))
                            .find(word[n]) == std::string_view::npos)
                        return UnsupportedTargets();
                }
            }
            continue;
        }
        if (!stat && word == "-")
            continue; // wc的标准输入，不是cwd下的“-”文件。
        if (word.empty() || targets.size() == kMaximumCompletionPathTargets)
            return UnsupportedTargets();
        targets.push_back(
            {CompletionPathKind::FileArgument,
             Resolve(word, directory, home, words.argument_home[i]).value_or(std::string{}),
             word.front() != '/' && !(words.argument_home[i] && word.front() == '~')});
    }
    return targets;
}

// 只读工具也不能把所有参数都当路径：grep 的首个操作数通常是模式，而 -n/-c 等
// 选项的值属于计数。对不在白名单内的 CLI 方言拒绝推测，不退回裸参数历史建议。
std::vector<CompletionPathCandidate>
AnalyzeReadCommandTargets(const LiteralWords& words,
                          KnownPathCommand command,
                          const WorkingDirectorySnapshot& directory,
                          std::string_view home,
                          bool known_path_argument) {
    enum class ValueRole {
        Text,
        Count,
        Pattern,
        PatternFile,
        File
    };
    std::vector<CompletionPathCandidate> targets;
    targets.reserve(kMaximumCompletionPathTargets);
    if (words.words[0].find('/') != std::string::npos)
        targets.push_back(AnalyzeParsedPathCandidate(words, directory, home, false));
    std::vector<LiteralArgument> operands, option_files;
    operands.reserve(words.count);
    bool options_ended = false, explicit_pattern = false, informational = false;
    bool last_argument_is_file = false;
    const auto arg = [&words](std::size_t index) {
        return LiteralArgument{words.arguments[index], words.argument_home[index]};
    };
    const auto listed = [](std::string_view value, std::initializer_list<std::string_view> list) {
        for (const auto item : list)
            if (item == value)
                return true;
        return false;
    };
    for (std::size_t i = 1; i < words.count; ++i) {
        const auto word = arg(i);
        if (!options_ended && word.text == "--") {
            options_ended = true;
            continue;
        }
        if (!options_ended && command == KnownPathCommand::Less && word.text.starts_with('+'))
            return UnsupportedTargets(); // +命令可能执行搜索/交互动作，不能当作文件名。
        if (options_ended || word.text.size() < 2 || word.text.front() != '-') {
            operands.push_back(word);
            if (i + 1 == words.count)
                last_argument_is_file = word.text != "-";
            continue;
        }
        const auto value = [&](ValueRole role, std::string_view attached, bool has_attached) {
            LiteralArgument argument;
            if (has_attached)
                argument = {attached, false};
            else {
                if (i + 1 == words.count)
                    return false;
                argument = arg(++i);
            }
            // 空模式合法；空文件、缺失值以及用下一枚选项充当计数则不是可靠路径语法。
            if (argument.text.empty() && role != ValueRole::Pattern && role != ValueRole::Text)
                return false;
            if (role == ValueRole::Count) {
                auto count = argument.text;
                if ((command == KnownPathCommand::Head || command == KnownPathCommand::Tail) &&
                    !count.empty() && (count.front() == '+' || count.front() == '-'))
                    count.remove_prefix(1);
                const auto digits = count.find_first_not_of("0123456789");
                if (count.empty() || digits == 0)
                    return false;
                if (digits != count.npos &&
                    (command == KnownPathCommand::Grep || !listed(count.substr(digits),
                                                                  {"b",
                                                                   "K",
                                                                   "M",
                                                                   "G",
                                                                   "T",
                                                                   "P",
                                                                   "E",
                                                                   "KB",
                                                                   "MB",
                                                                   "GB",
                                                                   "TB",
                                                                   "PB",
                                                                   "EB",
                                                                   "KiB",
                                                                   "MiB",
                                                                   "GiB",
                                                                   "TiB",
                                                                   "PiB",
                                                                   "EiB"})))
                    return false;
            }
            if (role == ValueRole::Pattern || role == ValueRole::PatternFile)
                explicit_pattern = true;
            if ((role == ValueRole::PatternFile || role == ValueRole::File) && argument.text != "-")
                option_files.push_back(argument);
            if (i + 1 == words.count)
                last_argument_is_file =
                    (role == ValueRole::PatternFile || role == ValueRole::File) &&
                    argument.text != "-";
            return true;
        };
        if (word.text.starts_with("--")) {
            const auto equal = word.text.find('=');
            const auto name =
                word.text.substr(2, equal == word.text.npos ? word.text.npos : equal - 2);
            const bool attached = equal != word.text.npos;
            const auto attached_text = attached ? word.text.substr(equal + 1) : std::string_view{};
            std::optional<ValueRole> role;
            if (name == "help" || name == "version") {
                if (attached)
                    return UnsupportedTargets();
                informational = true;
            } else if (command == KnownPathCommand::Grep) {
                if (name == "regexp")
                    role = ValueRole::Pattern;
                else if (name == "file")
                    role = ValueRole::PatternFile;
                else if (name == "exclude-from")
                    role = ValueRole::File;
                else if (listed(name, {"after-context", "before-context", "context", "max-count"}))
                    role = ValueRole::Count;
                else if (listed(name,
                                {"binary-files",
                                 "devices",
                                 "directories",
                                 "label",
                                 "include",
                                 "exclude",
                                 "exclude-dir",
                                 "group-separator"}))
                    role = ValueRole::Text;
                else if (listed(name, {"color", "colour"})) {
                    if (attached && !listed(attached_text, {"auto", "always", "never"}))
                        return UnsupportedTargets();
                } else if (attached || !listed(name,
                                               {"extended-regexp",
                                                "fixed-strings",
                                                "basic-regexp",
                                                "perl-regexp",
                                                "ignore-case",
                                                "no-ignore-case",
                                                "word-regexp",
                                                "line-regexp",
                                                "invert-match",
                                                "count",
                                                "files-without-match",
                                                "files-with-matches",
                                                "only-matching",
                                                "quiet",
                                                "silent",
                                                "no-messages",
                                                "byte-offset",
                                                "with-filename",
                                                "no-filename",
                                                "line-number",
                                                "null",
                                                "text",
                                                "recursive",
                                                "dereference-recursive",
                                                "binary",
                                                "null-data",
                                                "line-buffered",
                                                "no-group-separator"}))
                    return UnsupportedTargets();
            } else if (command == KnownPathCommand::Head || command == KnownPathCommand::Tail) {
                if (name == "lines" || name == "bytes" ||
                    (command == KnownPathCommand::Tail &&
                     listed(name, {"pid", "max-unchanged-stats"})))
                    role = ValueRole::Count;
                else if (command == KnownPathCommand::Tail && name == "follow") {
                    if (attached && !listed(attached_text, {"name", "descriptor"}))
                        return UnsupportedTargets();
                } else if (attached ||
                           (!listed(name, {"quiet", "silent", "verbose", "zero-terminated"}) &&
                            !(command == KnownPathCommand::Tail && name == "retry")))
                    return UnsupportedTargets();
            } else {
                if (attached || !listed(name,
                                        {"chop-long-lines",
                                         "quit-if-one-screen",
                                         "no-init",
                                         "ignore-case",
                                         "line-numbers"}))
                    return UnsupportedTargets();
            }
            if (role && !value(*role, attached_text, attached))
                return UnsupportedTargets();
        } else {
            for (std::size_t offset = 1; offset < word.text.size(); ++offset) {
                const auto option = word.text[offset];
                std::optional<ValueRole> role;
                std::string_view flags;
                if (command == KnownPathCommand::Grep) {
                    if (option == 'e')
                        role = ValueRole::Pattern;
                    else if (option == 'f')
                        role = ValueRole::PatternFile;
                    else if (std::string_view("ABCDdm").find(option) != std::string_view::npos)
                        role = option == 'D' || option == 'd' ? ValueRole::Text : ValueRole::Count;
                    flags = "EFGPinvwxycoqslLhnHbzIaUrRZu";
                } else if (command == KnownPathCommand::Head || command == KnownPathCommand::Tail) {
                    if (option == 'n' || option == 'c')
                        role = ValueRole::Count;
                    flags = command == KnownPathCommand::Head ? "qvz" : "fFqvz";
                } else {
                    if (option == 'p' || option == 'P')
                        role = ValueRole::Text;
                    flags = "cCeEfFgGiIJmMnNqQrRsSwWX~";
                }
                if (role) {
                    const bool attached = offset + 1 < word.text.size();
                    if (!value(*role,
                               attached ? word.text.substr(offset + 1) : std::string_view{},
                               attached))
                        return UnsupportedTargets();
                    break;
                }
                if (flags.find(option) == flags.npos)
                    return UnsupportedTargets();
            }
        }
    }
    if (informational)
        return known_path_argument ? UnsupportedTargets() : targets;
    std::size_t first_file = 0;
    if (command == KnownPathCommand::Grep && !explicit_pattern)
        first_file = operands.empty() ? 0 : 1; // 默认模式绝不作为需要 stat 的文件。
    if (known_path_argument &&
        (!last_argument_is_file ||
         (command == KnownPathCommand::Grep && !explicit_pattern && operands.size() == 1)))
        return UnsupportedTargets();
    const auto add_file = [&](LiteralArgument operand) {
        if (operand.text == "-")
            return true; // 这些只读工具将 '-' 作为 stdin。
        if (operand.text.empty() || targets.size() == kMaximumCompletionPathTargets)
            return false;
        auto path =
            Resolve(operand.text, directory, home, operand.expand_home).value_or(std::string{});
        const bool relative =
            operand.text.front() != '/' && !(operand.expand_home && operand.text.front() == '~');
        const auto leaf = Basename(operand.text);
        const bool is_directory = operand.text.ends_with('/') || leaf == "." || leaf == "..";
        targets.push_back(
            {is_directory ? CompletionPathKind::Directory : CompletionPathKind::FileArgument,
             std::move(path),
             relative,
             CompletionPathRequirement::Existing});
        return true;
    };
    for (const auto file : option_files)
        if (!add_file(file))
            return UnsupportedTargets();
    for (std::size_t i = first_file; i < operands.size(); ++i)
        if (!add_file(operands[i]))
            return UnsupportedTargets();
    return targets;
}

// 只对白名单中明确支持的选项解释路径角色；未知命令仍走旧的首词/末词规则。
// 这里只识别元数据需求，不宣称别名、函数、不同 CLI 方言或实际执行一定成功。
std::optional<std::vector<CompletionPathCandidate>>
AnalyzeKnownCommandTargets(const LiteralWords& words,
                           const WorkingDirectorySnapshot& directory,
                           std::string_view home,
                           bool known_path_argument) {
    const auto command = KnownCommand(words.words[0]);
    if (command == KnownPathCommand::None)
        return {};
    if (words.count > words.arguments.size())
        return UnsupportedTargets();
    if (command == KnownPathCommand::WordCount || command == KnownPathCommand::Stat)
        return AnalyzeSimpleReadTargets(words, command, directory, home);
    if (command == KnownPathCommand::Grep || command == KnownPathCommand::Head ||
        command == KnownPathCommand::Tail || command == KnownPathCommand::Less)
        return AnalyzeReadCommandTargets(words, command, directory, home, known_path_argument);
    std::vector<CompletionPathCandidate> targets;
    targets.reserve(kMaximumCompletionPathTargets);
    if (words.words[0].find('/') != std::string::npos)
        targets.push_back(AnalyzeParsedPathCandidate(words, directory, home, false));
    std::vector<LiteralArgument> operands;
    operands.reserve(words.count);
    std::optional<LiteralArgument> reference, target_directory;
    bool options_ended = false, parents = false, no_create = false;
    bool no_target_directory = false, informational = false, incomplete = false;
    const auto arg = [&words](std::size_t index) {
        return LiteralArgument{words.arguments[index], words.argument_home[index]};
    };
    const auto listed = [](std::string_view value, std::initializer_list<std::string_view> list) {
        for (const auto item : list)
            if (item == value)
                return true;
        return false;
    };
    for (std::size_t i = 1; i < words.count; ++i) {
        const auto word = arg(i);
        if (!options_ended && word.text == "--") {
            options_ended = true;
            continue;
        }
        if (options_ended || word.text.size() < 2 || word.text.front() != '-') {
            if (word.text.empty())
                return UnsupportedTargets();
            if (word.text == "-" && command == KnownPathCommand::Cat)
                continue; // cat 的 '-' 是 stdin，不是名为 '-' 的文件。
            if (word.text == "-" && command == KnownPathCommand::Touch)
                return UnsupportedTargets(); // touch '-' 操作 stdout 对应文件，不能映射成 cwd/-。
            operands.push_back(word);
            continue;
        }
        const auto value = [&](std::string_view attached,
                               bool has_attached) -> std::optional<LiteralArgument> {
            if (has_attached)
                return attached.empty() ? std::optional<LiteralArgument>{}
                                        : LiteralArgument{attached, false};
            if (i + 1 == words.count) {
                incomplete = true; // 选项补全尚未输入值；不把它误当路径。
                return {};
            }
            const auto next = arg(++i);
            return next.text.empty() ? std::optional<LiteralArgument>{} : next;
        };
        if (word.text.starts_with("--")) {
            const auto equal = word.text.find('=');
            const auto name =
                word.text.substr(2, equal == word.text.npos ? word.text.npos : equal - 2);
            const bool attached = equal != word.text.npos;
            const auto attached_text = attached ? word.text.substr(equal + 1) : std::string_view{};
            if (name == "help" || name == "version") {
                if (attached)
                    return UnsupportedTargets();
                informational = true;
                continue;
            }
            if (command == KnownPathCommand::Cat) {
                if (attached || !listed(name,
                                        {"show-all",
                                         "number-nonblank",
                                         "show-ends",
                                         "number",
                                         "squeeze-blank",
                                         "show-tabs",
                                         "show-nonprinting",
                                         "unbuffered"}))
                    return UnsupportedTargets();
            } else if (command == KnownPathCommand::Mkdir) {
                if (name == "parents" && !attached)
                    parents = true;
                else if (name == "verbose" && !attached) {
                } else if (name == "context") {
                } // 可选值仅允许 =VALUE，不消费下一个目录名。
                else if (name == "mode") {
                    if (!value(attached_text, attached) && !incomplete)
                        return UnsupportedTargets();
                } else
                    return UnsupportedTargets();
            } else if (command == KnownPathCommand::Touch) {
                if (name == "no-create" && !attached)
                    no_create = true;
                else if (name == "no-dereference" && !attached) {
                } else if (name == "reference") {
                    auto resolved = value(attached_text, attached);
                    if (!resolved && !incomplete)
                        return UnsupportedTargets();
                    if (resolved)
                        reference = *resolved;
                } else if (listed(name, {"date", "time"})) {
                    if (!value(attached_text, attached) && !incomplete)
                        return UnsupportedTargets();
                } else
                    return UnsupportedTargets();
            } else {
                if (name == "target-directory") {
                    auto resolved = value(attached_text, attached);
                    if (!resolved && !incomplete)
                        return UnsupportedTargets();
                    if (resolved)
                        target_directory = *resolved;
                } else if (name == "no-target-directory" && !attached)
                    no_target_directory = true;
                else if (name == "parents" && command == KnownPathCommand::Copy && !attached)
                    parents = true;
                else if (listed(name, {"suffix", "sparse", "no-preserve"})) {
                    if (command == KnownPathCommand::Move && name != "suffix")
                        return UnsupportedTargets();
                    if (!value(attached_text, attached) && !incomplete)
                        return UnsupportedTargets();
                } else if (listed(name, {"backup", "update", "context"})) {
                } else if (command == KnownPathCommand::Copy &&
                           listed(name, {"preserve", "reflink"})) {
                } else if (attached ||
                           !listed(name, {"force", "interactive", "no-clobber", "verbose"})) {
                    if (command != KnownPathCommand::Copy || attached ||
                        !listed(name,
                                {"archive",
                                 "recursive",
                                 "no-dereference",
                                 "dereference",
                                 "link",
                                 "symbolic-link",
                                 "one-file-system",
                                 "copy-contents",
                                 "remove-destination",
                                 "attributes-only"}))
                        return UnsupportedTargets();
                }
            }
        } else {
            for (std::size_t offset = 1; offset < word.text.size(); ++offset) {
                const char option = word.text[offset];
                bool takes_value = false, path_value = false;
                if (command == KnownPathCommand::Cat) {
                    if (std::string_view("AbenstuvET").find(option) == std::string_view::npos)
                        return UnsupportedTargets();
                } else if (command == KnownPathCommand::Mkdir) {
                    if (option == 'p')
                        parents = true;
                    else if (option == 'm')
                        takes_value = true;
                    else if (option != 'v' && option != 'Z')
                        return UnsupportedTargets();
                } else if (command == KnownPathCommand::Touch) {
                    if (option == 'c')
                        no_create = true;
                    else if (option == 'r')
                        takes_value = path_value = true;
                    else if (option == 'd' || option == 't')
                        takes_value = true;
                    else if (std::string_view("amh").find(option) == std::string_view::npos)
                        return UnsupportedTargets();
                } else if (option == 't') {
                    takes_value = path_value = true;
                } else if (option == 'T') {
                    no_target_directory = true;
                } else if (option == 'S') {
                    takes_value = true;
                } else {
                    const auto allowed = command == KnownPathCommand::Copy
                                             ? std::string_view("abdfHilLnPprRsuvxZ")
                                             : std::string_view("bfinuvZ");
                    if (allowed.find(option) == allowed.npos)
                        return UnsupportedTargets();
                }
                if (takes_value) {
                    const bool attached = offset + 1 < word.text.size();
                    auto resolved = value(
                        attached ? word.text.substr(offset + 1) : std::string_view{}, attached);
                    if (!resolved && !incomplete)
                        return UnsupportedTargets();
                    if (resolved && path_value) {
                        if (command == KnownPathCommand::Touch)
                            reference = *resolved;
                        else
                            target_directory = *resolved;
                    }
                    break;
                }
            }
        }
        if (incomplete)
            break;
    }
    if (informational)
        return targets;
    const auto add = [&](LiteralArgument word,
                         CompletionPathKind kind,
                         CompletionPathRequirement requirement) {
        if (targets.size() == kMaximumCompletionPathTargets)
            return false;
        const bool relative =
            word.text.front() != '/' && !(word.expand_home && word.text.front() == '~');
        auto path = Resolve(word.text, directory, home, word.expand_home).value_or(std::string{});
        const auto leaf = Basename(word.text);
        if (leaf == "." || leaf == ".." || word.text == "/") {
            kind = CompletionPathKind::Directory;
            requirement = CompletionPathRequirement::Existing;
        } else if (word.text.ends_with('/') && command != KnownPathCommand::Mkdir) {
            kind = CompletionPathKind::Directory;
            requirement = CompletionPathRequirement::Existing;
        }
        targets.push_back({kind, std::move(path), relative, requirement});
        return true;
    };
    if (reference &&
        !add(*reference, CompletionPathKind::FileArgument, CompletionPathRequirement::Existing))
        return UnsupportedTargets();
    if (command == KnownPathCommand::Copy || command == KnownPathCommand::Move) {
        if (no_target_directory && (target_directory || operands.size() > 2 || parents))
            return UnsupportedTargets();
        if (target_directory) {
            for (const auto source : operands)
                if (!add(source,
                         CompletionPathKind::FileArgument,
                         CompletionPathRequirement::Existing))
                    return UnsupportedTargets();
            if (!add(*target_directory,
                     CompletionPathKind::Directory,
                     CompletionPathRequirement::Existing))
                return UnsupportedTargets();
        } else {
            for (std::size_t i = 0; i < operands.size(); ++i) {
                const bool destination = i + 1 == operands.size() && operands.size() > 1;
                const bool directory_destination = destination && (operands.size() > 2 || parents);
                if (!add(operands[i],
                         directory_destination ? CompletionPathKind::Directory
                                               : CompletionPathKind::FileArgument,
                         destination && !directory_destination
                             ? CompletionPathRequirement::ParentDirectory
                             : CompletionPathRequirement::Existing))
                    return UnsupportedTargets();
            }
        }
    } else {
        for (const auto operand : operands) {
            const auto requirement = command == KnownPathCommand::Mkdir
                                         ? (parents ? CompletionPathRequirement::ExistingAncestor
                                                    : CompletionPathRequirement::ParentDirectory)
                                     : command == KnownPathCommand::Touch && !no_create
                                         ? CompletionPathRequirement::ParentDirectory
                                         : CompletionPathRequirement::Existing;
            if (!add(operand,
                     command == KnownPathCommand::Mkdir ? CompletionPathKind::Directory
                                                        : CompletionPathKind::FileArgument,
                     requirement))
                return UnsupportedTargets();
        }
    }
    return targets;
}

} // namespace

CompletionPathCandidate AnalyzeCompletionPathCandidate(std::string_view command,
                                                       const WorkingDirectorySnapshot& directory,
                                                       std::string_view verified_home,
                                                       bool known_path_argument) {
    LiteralWords words;
    ParseWords(command, words);
    return AnalyzeParsedPathCandidate(words, directory, verified_home, known_path_argument);
}

std::vector<CompletionPathCandidate>
AnalyzeCompletionPathTargets(std::string_view command,
                             const WorkingDirectorySnapshot& directory,
                             std::string_view verified_home,
                             bool known_path_argument) {
    LiteralWords words;
    ParseWords(command, words, true);
    if (!words.valid || !words.count || words.words[0].empty())
        return UnsupportedTargets();
    if (auto known =
            AnalyzeKnownCommandTargets(words, directory, verified_home, known_path_argument))
        return std::move(*known);
    auto primary = AnalyzeParsedPathCandidate(words, directory, verified_home, false);
    if (primary.kind == CompletionPathKind::Unsupported ||
        primary.kind == CompletionPathKind::Directory)
        return {std::move(primary)};
    std::vector<CompletionPathCandidate> targets;
    targets.reserve(2);
    if (primary.kind == CompletionPathKind::Executable)
        targets.push_back(std::move(primary));
    if (words.count > 1) {
        const auto index = words.last();
        const auto& last = words.words[index];
        const bool explicit_path = last.starts_with('/') || last.starts_with("./") ||
                                   last.starts_with("../") ||
                                   (words.expand_home[index] && last.starts_with("~/"));
        if (known_path_argument || explicit_path) {
            auto parameter = AnalyzeParsedPathCandidate(words, directory, verified_home, true);
            if (parameter.kind == CompletionPathKind::Unsupported)
                return {std::move(parameter)};
            if (parameter.kind == CompletionPathKind::FileArgument)
                targets.push_back(std::move(parameter));
        }
    }
    return targets;
}

// 功能二：每标签的工作目录状态机。提示符/OSC7/简单 cd 是线索，不借用文件浏览器路径。
WorkingDirectoryTracker::~WorkingDirectoryTracker() {
    Reset();
}

const WorkingDirectorySnapshot& WorkingDirectoryTracker::snapshot() const noexcept {
    return current_;
}

void WorkingDirectoryTracker::Set(std::string path, WorkingDirectoryConfidence confidence) {
    if (path == current_.path && confidence == current_.confidence)
        return;
    Wipe(current_.path);
    current_.path = std::move(path);
    current_.confidence = confidence;
    ++current_.revision;
}

void WorkingDirectoryTracker::SetSymbolic(std::string path) {
    if (path == symbolic_path_)
        return;
    Wipe(symbolic_path_);
    symbolic_path_ = std::move(path);
    ++current_.revision;
}

void WorkingDirectoryTracker::RevokeHomeContext() noexcept {
    if (current_.home_context_trusted) {
        current_.home_context_trusted = false;
        ++current_.revision;
    }
    Wipe(previous_path_);
    Wipe(symbolic_path_);
    Wipe(previous_symbolic_path_);
}

void WorkingDirectoryTracker::SetVerifiedHomeDirectory(std::string_view home) {
    auto logical = LogicalPath(home);
    if (!logical)
        return;
    if (*logical == home_)
        return;
    Wipe(home_);
    home_ = std::move(*logical);
    // 元数据连接可能在初次提示符之后才建立。只重放当前提示符，不重演命令。
    if (current_.home_context_trusted && !symbolic_path_.empty()) {
        auto path = Resolve(symbolic_path_, current_, home_, true);
        if (path)
            if (auto normalized = LogicalPath(*path))
                Set(std::move(*normalized), WorkingDirectoryConfidence::Inferred);
    }
}

bool WorkingDirectoryTracker::ObserveReportedDirectory(std::string_view path) {
    if (!IsValidReportedWorkingDirectory(path))
        return false;
    while (path.size() > 1 && path.back() == '/')
        path.remove_suffix(1);
    if (!reported_fresh_)
        report_origin_ = current_;
    if (current_.path != path) {
        Wipe(previous_path_);
        Wipe(previous_symbolic_path_);
    }
    SetSymbolic({}); // 后续SFTP home迟到不能改写已经上报的完整目录。
    Set(std::string(path), WorkingDirectoryConfidence::Reported);
    reported_fresh_ = true;
    return true;
}

void WorkingDirectoryTracker::ObservePrompt(std::string_view prompt_directory,
                                            std::optional<std::string_view> submitted_command) {
    if (prompt_directory.empty() || !ValidText(prompt_directory)) {
        Invalidate();
        return;
    }
    LiteralWords words;
    if (submitted_command)
        ParseWords(*submitted_command, words);
    const auto change = submitted_command ? ClassifyDirectoryChange(words) : DirectoryChange{};
    if (change.unknown_home_context)
        RevokeHomeContext();
    if (reported_fresh_) {
        // 报告可能位于命令输出与新prompt之间，不能再从已经更新的cwd重演一次cd。
        // 只有后来的完整绝对prompt可覆盖矛盾报告；basename/~简写不覆盖完整报告。
        if (prompt_directory.front() == '/') {
            if (auto explicit_path = LogicalPath(prompt_directory);
                explicit_path && *explicit_path != current_.path)
                Set(std::move(*explicit_path), WorkingDirectoryConfidence::Explicit);
        }
        if (submitted_command && report_origin_.usable() && report_origin_.path != current_.path) {
            if (words.valid && words.count && words.words[0] == "cd" &&
                AnalyzeParsedPathCandidate(words, report_origin_, home_, false).kind ==
                    CompletionPathKind::Directory) {
                Wipe(previous_path_);
                previous_path_ = report_origin_.path;
            }
        }
        Wipe(report_origin_.path);
        reported_fresh_ = false;
        Wipe(prompt_directory_);
        prompt_directory_.assign(prompt_directory);
        return;
    }
    const auto previous = current_;
    const auto old_symbolic = symbolic_path_;
    std::optional<std::string> expected;
    std::optional<std::string> symbolic_expected;
    bool is_cd = false;
    bool invalidate = change.unknown_directory;
    if (submitted_command) {
        if (words.valid && words.count && words.words[0] == "cd") {
            is_cd = true;
            if (words.count == 2 && words.words[1] == "-") {
                if (!previous_path_.empty())
                    expected = previous_path_;
            } else {
                auto candidate =
                    AnalyzeCompletionPathCandidate(*submitted_command, current_, home_);
                if (candidate.kind == CompletionPathKind::Directory && !candidate.path.empty())
                    expected = LogicalPath(candidate.path);
            }
            if (current_.home_context_trusted)
                symbolic_expected =
                    SymbolicCdTarget(words, symbolic_path_, previous_symbolic_path_);
            if (!expected && !symbolic_expected)
                invalidate = true;
        }
    }
    if (invalidate) {
        Invalidate();
    }
    if (!invalidate && !is_cd && current_.confidence == WorkingDirectoryConfidence::Reported &&
        prompt_directory == prompt_directory_)
        return; // 同一简写prompt下的普通命令不会把声明目录降回SFTP home猜测。
    // 普通命令/下一次~prompt不能重新授权旧home；完整cwd只证明当前位置，不证明HOME。
    auto prompt_symbolic = !invalidate && current_.home_context_trusted
                               ? SymbolicPath(prompt_directory)
                               : std::optional<std::string>{};
    if (prompt_symbolic)
        SetSymbolic(*prompt_symbolic);
    // 完整路径优先于命令推测：cd 失败仍可能回到原目录，不能把输入当成功证明。
    auto direct = prompt_directory.front() == '/' ? LogicalPath(prompt_directory)
                  : prompt_symbolic               ? Resolve(*prompt_symbolic, current_, home_, true)
                                                  : std::optional<std::string>{};
    if (direct) {
        if (prompt_directory.front() == '/')
            SetSymbolic({});
        auto normalized = LogicalPath(*direct);
        if (normalized)
            Set(std::move(*normalized),
                prompt_directory.front() == '/' ? WorkingDirectoryConfidence::Explicit
                                                : WorkingDirectoryConfidence::Inferred);
    } else if (prompt_symbolic) {
        Set({}, WorkingDirectoryConfidence::Unknown);
    } else if (is_cd && (expected || symbolic_expected) && !invalidate) {
        const auto prior_name = current_.usable()         ? Basename(current_.path)
                                : !symbolic_path_.empty() ? Basename(symbolic_path_)
                                                          : std::string_view(prompt_directory_);
        const auto target_name = Basename(expected ? *expected : *symbolic_expected);
        const bool same_target = expected ? current_.usable() && *expected == current_.path
                                          : *symbolic_expected == symbolic_path_;
        if (target_name == prompt_directory && (prior_name != prompt_directory || same_target)) {
            if (expected)
                Set(std::move(*expected), WorkingDirectoryConfidence::Inferred);
            else
                Set({}, WorkingDirectoryConfidence::Unknown);
            SetSymbolic(symbolic_expected.value_or(std::string{}));
        } else if (prior_name != prompt_directory || target_name == prompt_directory) {
            // 同末级名无法证明 cd 成功；仍是原目录且目标名不同则保留，覆盖普通失败。
            Invalidate();
        }
    } else if ((!current_.usable() || prompt_directory != prompt_directory_ ||
                Basename(current_.path) != prompt_directory) &&
               (symbolic_path_.empty() || prompt_directory != prompt_directory_ ||
                Basename(symbolic_path_) != prompt_directory)) {
        Invalidate();
    }
    const bool have_destination = current_.usable() || !symbolic_path_.empty();
    if (is_cd && previous.usable() && have_destination && previous.path != current_.path) {
        Wipe(previous_path_);
        previous_path_ = previous.path;
    }
    if (is_cd && !old_symbolic.empty() && have_destination && old_symbolic != symbolic_path_) {
        Wipe(previous_symbolic_path_);
        previous_symbolic_path_ = old_symbolic;
    }
    Wipe(prompt_directory_);
    prompt_directory_.assign(prompt_directory);
}

void WorkingDirectoryTracker::NotifySubmission() noexcept {
    reported_fresh_ = false;
    Wipe(report_origin_.path);
    ++current_.revision;
}

void WorkingDirectoryTracker::Invalidate() noexcept {
    Wipe(current_.path);
    current_.confidence = WorkingDirectoryConfidence::Unknown;
    Wipe(previous_path_);
    Wipe(symbolic_path_);
    Wipe(previous_symbolic_path_);
    Wipe(report_origin_.path);
    reported_fresh_ = false;
    ++current_.revision;
}

void WorkingDirectoryTracker::Reset() noexcept {
    Invalidate();
    Wipe(home_);
    Wipe(prompt_directory_);
    current_.home_context_trusted = true;
}

void WorkingDirectoryTracker::ClearDirectoryContext() noexcept {
    const bool home_context_trusted = current_.home_context_trusted;
    Reset();
    current_.home_context_trusted = home_context_trusted;
}

} // namespace SLink::terminal
