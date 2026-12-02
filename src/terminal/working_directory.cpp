#include "terminal/working_directory.hpp"

#include <array>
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
        for (std::size_t n = 0; n < tail; ++n)
            if ((static_cast<unsigned char>(text[i++]) & 0xc0) != 0x80)
                return false;
    }
    return true;
}

struct LiteralWords {
    // 只需首词、第二词与末词；避免解析长命令时逐参数保留明文副本。
    std::array<std::string, 3> words;
    std::array<bool, 3> expand_home{};
    std::size_t count{};
    bool valid{true};
    ~LiteralWords() {
        for (auto& word : words)
            Wipe(word);
    }
    [[nodiscard]] std::size_t last() const noexcept {
        return count < 3 ? count - 1 : 2;
    }
};

void ParseWords(std::string_view command, LiteralWords& result) {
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

bool ChangesUnknownDirectory(const LiteralWords& words) noexcept {
    if (!words.valid || !words.count)
        return !words.valid;
    std::string_view first = words.words[0];
    if (first == "command" || first == "builtin") {
        if (words.count < 2)
            return false;
        // 这些 Shell wrapper 可直接调用改变父 Shell cwd 的 builtin；不能将其当成
        // 普通外部程序。带选项/嵌套 wrapper 不在本轮语法范围内，直接撤销推测。
        first = words.words[1];
        if (first == "cd" || first == "command" || first == "builtin" || first.starts_with('-'))
            return true;
    }
    for (const auto command : {"pushd",
                               "popd",
                               "ssh",
                               "su",
                               "exec",
                               "source",
                               ".",
                               "eval",
                               "bash",
                               "sh",
                               "zsh",
                               "ksh",
                               "export",
                               "unset"})
        if (first == command)
            return true;
    // 前导赋值可能改变 HOME/CDPATH，也可能通过函数/包装器改变目录。
    return first.find('=') != first.npos;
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
    ParseWords(command, words);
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

void WorkingDirectoryTracker::SetVerifiedHomeDirectory(std::string_view home) {
    auto logical = LogicalPath(home);
    if (!logical)
        return;
    if (*logical == home_)
        return;
    Wipe(home_);
    home_ = std::move(*logical);
    // 元数据连接可能在初次提示符之后才建立。只重放当前提示符，不重演命令。
    if (home_anchor_allowed_ && !symbolic_path_.empty()) {
        auto path = Resolve(symbolic_path_, current_, home_, true);
        if (path)
            if (auto normalized = LogicalPath(*path))
                Set(std::move(*normalized), WorkingDirectoryConfidence::Inferred);
    }
}

void WorkingDirectoryTracker::ObservePrompt(std::string_view prompt_directory,
                                            std::optional<std::string_view> submitted_command) {
    if (prompt_directory.empty() || !ValidText(prompt_directory)) {
        Invalidate();
        return;
    }
    const auto previous = current_;
    const auto old_symbolic = symbolic_path_;
    std::optional<std::string> expected;
    std::optional<std::string> symbolic_expected;
    bool is_cd = false;
    bool invalidate = false;
    if (submitted_command) {
        LiteralWords words;
        ParseWords(*submitted_command, words);
        invalidate = ChangesUnknownDirectory(words);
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
            symbolic_expected = SymbolicCdTarget(words, symbolic_path_, previous_symbolic_path_);
            if (!expected && !symbolic_expected)
                invalidate = true;
        }
    }
    if (invalidate)
        Invalidate();
    home_anchor_allowed_ = !invalidate;
    auto prompt_symbolic =
        !invalidate ? SymbolicPath(prompt_directory) : std::optional<std::string>{};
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
    ++current_.revision;
}

void WorkingDirectoryTracker::Invalidate() noexcept {
    Wipe(current_.path);
    current_.confidence = WorkingDirectoryConfidence::Unknown;
    Wipe(previous_path_);
    Wipe(symbolic_path_);
    Wipe(previous_symbolic_path_);
    ++current_.revision;
}

void WorkingDirectoryTracker::Reset() noexcept {
    Invalidate();
    Wipe(home_);
    Wipe(prompt_directory_);
    home_anchor_allowed_ = true;
}

} // namespace SLink::terminal
