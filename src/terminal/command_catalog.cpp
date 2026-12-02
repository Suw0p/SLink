#include "terminal/command_catalog.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace SLink::terminal {
namespace {
struct Command {
    std::string_view name;
    std::string_view options;
    std::string_view value_options;
    std::string_view attached_value_options{};
    std::string_view bare_options{};
};

// 顺序就是候选优先级；全部数据集中在这里，不依赖远端能力或安装的软件版本。
constexpr std::array<Command, 21> kCommands{{
    {"ls", "-l -a -h -la -lh -lah -R -t -r --all --human-readable --help", ""},
    {"cd", "-L -P", ""},
    {"pwd", "-L -P --help", ""},
    {"cat", "-n -b -s -A --number --show-all --help", ""},
    {"less", "-N -R -S -i -F -X --help", ""},
    {"head", "-n -c -q -v --lines --bytes --help", "-n -c --lines --bytes"},
    {"tail", "-f -n -F -c --follow --lines --bytes --help", "-n -c --lines --bytes", "--follow"},
    {"grep", "-n -i -r -R -v -E -F -w -l -c --ignore-case --recursive --line-number --help", ""},
    {"find",
     "-name -iname -type -maxdepth -mindepth -print -ls --help",
     "-name -iname -type -maxdepth -mindepth"},
    {"du", "-h -s -a -c --human-readable --summarize --max-depth --help", "--max-depth"},
    {"df", "-h -T -i -a --human-readable --print-type --help", ""},
    // BSD 风格 aux 不能补上 '-'：ps -aux 可能改为筛选名为 x 的用户。
    {"ps", "-ef -e -f -u -a --forest --help", "-u", "", "aux ax"},
    {"top", "-b -n -d -u -H --help", "-n -d -u"},
    {"systemctl",
     "--all --failed --no-pager --user --system --type --state --help",
     "--type --state"},
    {"journalctl", "-f -u -b -n -e --no-pager --since --until --help", "-u -n --since --until"},
    {"ssh", "-v -vv -vvv -p -i -L -R -N -T -A -C -o", "-p -i -L -R -o"},
    {"scp", "-r -p -P -i -C -v -q -o", "-P -i -o"},
    {"tar",
     "-xvf -xzf -xJf -cvf -czf -tf -tvf --extract --create --list --verbose --help",
     "-xvf -xzf -xJf -cvf -czf -tf -tvf"},
    {"curl",
     "-I -L -o -O -s -S -v -f --head --location --output --retry --help",
     "-o --output --retry"},
    {"wget",
     "-O -c -q -r -P --continue --quiet --output-document --directory-prefix --help",
     "-O -P --output-document --directory-prefix"},
    {"git", "--help --version -C -c --no-pager", "-C -c"},
}};
constexpr std::array<Command, 13> kGitCommands{{
    {"status",
     "--short --branch --porcelain --untracked-files",
     "",
     "--porcelain --untracked-files"},
    {"log",
     "--oneline --graph --all --decorate --stat --patch --max-count",
     "--max-count",
     "--decorate"},
    {"diff", "--stat --cached --staged --name-only --name-status --check", ""},
    {"show", "--stat --name-only --name-status --pretty", "", "--pretty"},
    {"add", "--all --patch --update --dry-run --verbose", ""},
    {"commit", "--message --amend --no-edit --all --verbose --dry-run", "--message"},
    {"branch", "--all --remote --list --show-current --verbose", ""},
    {"switch", "--create --detach --track", "--create"},
    {"checkout", "--detach --track --ours --theirs --patch", ""},
    {"fetch", "--all --prune --tags --dry-run --verbose", ""},
    {"pull", "--rebase --ff-only --no-rebase --verbose", ""},
    {"push",
     "--dry-run --set-upstream --tags --force-with-lease --verbose",
     "",
     "--force-with-lease"},
    {"restore", "--staged --worktree --source --patch", "--source"},
}};

template <class Consumer> void Words(std::string_view words, Consumer consume) {
    while (!words.empty()) {
        const auto end = words.find(' ');
        consume(words.substr(0, end));
        if (end == words.npos)
            break;
        words.remove_prefix(end + 1);
    }
}
bool Contains(std::string_view words, std::string_view word) {
    bool found = false;
    Words(words, [&](auto item) {
        found |= item == word;
    });
    return found;
}
template <std::size_t N>
const Command* Find(const std::array<Command, N>& commands, std::string_view name) {
    for (const auto& command : commands)
        if (command.name == name)
            return &command;
    return nullptr;
}
std::optional<std::string>
Append(std::string_view prefix, std::string_view current, std::string_view candidate) {
    if (!candidate.starts_with(current) || candidate.size() <= current.size() ||
        prefix.size() + candidate.size() - current.size() > 8 * 1024)
        return {};
    std::string result(prefix);
    result.append(candidate.substr(current.size()));
    return result;
}
bool PreviousValue(const Command& command, std::string_view option, std::string_view value) {
    if (value.empty())
        return false;
    if (value.front() != '-')
        return true;
    // A following option is not a value. GNU head/tail signed counts are the
    // deliberate exception; no values are synthesized or obtained externally.
    if ((command.name != "head" && command.name != "tail") ||
        !Contains("-n -c --lines --bytes", option) || value.size() == 1)
        return false;
    for (const auto ch : value.substr(1))
        if (ch < '0' || ch > '9')
            return false;
    return true;
}
bool ConsumeOption(const Command& command,
                   std::string_view token,
                   std::vector<std::string_view>& seen,
                   std::string_view& value_option) {
    const auto equal = token.find('=');
    const auto name = token.substr(0, equal);
    if (equal != token.npos) {
        if (!name.starts_with("--") || equal + 1 == token.size() ||
            (!Contains(command.value_options, name) &&
             !Contains(command.attached_value_options, name)))
            return false;
    } else {
        if (!Contains(command.options, name) && !Contains(command.bare_options, name))
            return false;
        if (Contains(command.value_options, name))
            value_option = name;
    }
    seen.push_back(name);
    return true;
}
bool Seen(const std::vector<std::string_view>& seen, std::string_view option) {
    for (const auto item : seen)
        if (item == option)
            return true;
    return false;
}
} // namespace

std::vector<std::string> CompleteBuiltinCommands(std::string_view prefix, std::size_t limit) {
    limit = (std::min)(limit, std::size_t{5});
    if (!limit || prefix.empty() || prefix.size() > 8 * 1024 || prefix.front() == ' ')
        return {};
    // 即使配对的引号也不做 Shell 解析；历史匹配不受这一静态词典限制。
    constexpr std::string_view unsupported = "\"'`$\\|&;<>()[{}]*?!#~";
    for (const unsigned char byte : prefix)
        if (byte < 0x20 || byte >= 0x7f ||
            unsupported.find(static_cast<char>(byte)) != unsupported.npos)
            return {};

    std::vector<std::string_view> previous;
    std::size_t start = 0;
    while (true) {
        const auto end = prefix.find(' ', start);
        if (end == prefix.npos)
            break;
        if (end != start)
            previous.push_back(prefix.substr(start, end - start));
        start = end + 1;
    }
    const auto current = prefix.substr(start);
    if (previous.empty()) {
        std::vector<std::string> results;
        for (const auto& command : kCommands)
            if (auto result = Append(prefix, current, command.name)) {
                results.push_back(std::move(*result));
                if (results.size() == limit)
                    break;
            }
        return results;
    }
    const auto* command = Find(kCommands, previous.front());
    if (!command)
        return {};
    std::size_t argument = 1;
    std::vector<std::string_view> seen;
    std::string_view value_option;
    if (command->name == "git") {
        const auto* global = command;
        while (argument < previous.size()) {
            const auto token = previous[argument++];
            if (!value_option.empty()) {
                if (!PreviousValue(*global, value_option, token))
                    return {};
                value_option = {};
            } else if (token.front() != '-') {
                command = Find(kGitCommands, token);
                if (!command)
                    return {};
                seen.clear();
                break;
            } else if (!ConsumeOption(*global, token, seen, value_option)) {
                return {};
            }
        }
        if (!value_option.empty())
            return {};
        if (command == global && (current.empty() || current.front() != '-')) {
            std::vector<std::string> results;
            for (const auto& subcommand : kGitCommands)
                if (auto result = Append(prefix, current, subcommand.name)) {
                    results.push_back(std::move(*result));
                    if (results.size() == limit)
                        break;
                }
            return results;
        }
    }
    for (; argument < previous.size(); ++argument) {
        const auto token = previous[argument];
        if (!value_option.empty()) {
            if (!PreviousValue(*command, value_option, token))
                return {};
            value_option = {};
            continue;
        }
        if (!ConsumeOption(*command, token, seen, value_option))
            return {}; // 参数、路径、-- 后正文均不猜测。
    }
    if (!value_option.empty())
        return {};
    const bool bare = !current.empty() && current.front() != '-';
    if (bare && command->bare_options.empty())
        return {};
    std::vector<std::string> results;
    Words(bare ? command->bare_options : command->options, [&](auto option) {
        if (results.size() < limit && !Seen(seen, option))
            if (auto result = Append(prefix, current, option))
                results.push_back(std::move(*result));
    });
    return results;
}

std::optional<std::string> CompleteBuiltinCommand(std::string_view prefix) {
    auto results = CompleteBuiltinCommands(prefix, 1);
    if (results.empty())
        return {};
    return std::move(results.front());
}

} // namespace SLink::terminal
