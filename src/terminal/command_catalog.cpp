#include "terminal/command_catalog.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace SLink::terminal
{
namespace
{
struct TCommand
{
    std::string_view m_sName;
    std::string_view m_sOptions;
    std::string_view m_sValueOptions;
    std::string_view m_sAttachedValueOptions{};
    std::string_view m_sBareOptions{};
};

// 顺序就是候选优先级；全部数据集中在这里，不依赖远端能力或安装的软件版本。
constexpr std::array<TCommand, 21> arKCommands{{
    {"ls", "-l -a -h -la -lh -lah -R -t -r --all --human-readable --help", ""},
    {"cd", "-L -P", ""},
    {"pwd", "-L -P --help", ""},
    {"cat", "-n -b -s -A --number --show-all --help", ""},
    {"less", "-N -R -S -i -F -X --help", ""},
    {"head", "-n -c -q -v --lines --bytes --help", "-n -c --lines --bytes"},
    {"tail", "-f -n -F -c --follow --lines --bytes --help", "-n -c --lines --bytes", "--follow"},
    {"grep", "-n -i -r -R -v -E -F -w -l -c --ignore-case --recursive --line-number --help", ""},
    {"find", "-name -iname -type -maxdepth -mindepth -print -ls --help", "-name -iname -type -maxdepth -mindepth"},
    {"du", "-h -s -a -c --human-readable --summarize --max-depth --help", "--max-depth"},
    {"df", "-h -T -i -a --human-readable --print-type --help", ""},
    // BSD 风格 aux 不能补上 '-'：ps -aux 可能改为筛选名为 x 的用户。
    {"ps", "-ef -e -f -u -a --forest --help", "-u", "", "aux ax"},
    {"top", "-b -n -d -u -H --help", "-n -d -u"},
    {"systemctl", "--all --failed --no-pager --user --system --type --state --help", "--type --state"},
    {"journalctl", "-f -u -b -n -e --no-pager --since --until --help", "-u -n --since --until"},
    {"ssh", "-v -vv -vvv -p -i -L -R -N -T -A -C -o", "-p -i -L -R -o"},
    {"scp", "-r -p -P -i -C -v -q -o", "-P -i -o"},
    {"tar",
     "-xvf -xzf -xJf -cvf -czf -tf -tvf --extract --create --list --verbose --help",
     "-xvf -xzf -xJf -cvf -czf -tf -tvf"},
    {"curl", "-I -L -o -O -s -S -v -f --head --location --output --retry --help", "-o --output --retry"},
    {"wget",
     "-O -c -q -r -P --continue --quiet --output-document --directory-prefix --help",
     "-O -P --output-document --directory-prefix"},
    {"git", "--help --version -C -c --no-pager", "-C -c"},
}};
constexpr std::array<TCommand, 13> arKGitCommands{{
    {"status", "--short --branch --porcelain --untracked-files", "", "--porcelain --untracked-files"},
    {"log", "--oneline --graph --all --decorate --stat --patch --max-count", "--max-count", "--decorate"},
    {"diff", "--stat --cached --staged --name-only --name-status --check", ""},
    {"show", "--stat --name-only --name-status --pretty", "", "--pretty"},
    {"add", "--all --patch --update --dry-run --verbose", ""},
    {"commit", "--message --amend --no-edit --all --verbose --dry-run", "--message"},
    {"branch", "--all --remote --list --show-current --verbose", ""},
    {"switch", "--create --detach --track", "--create"},
    {"checkout", "--detach --track --ours --theirs --patch", ""},
    {"fetch", "--all --prune --tags --dry-run --verbose", ""},
    {"pull", "--rebase --ff-only --no-rebase --verbose", ""},
    {"push", "--dry-run --set-upstream --tags --force-with-lease --verbose", "", "--force-with-lease"},
    {"restore", "--staged --worktree --source --patch", "--source"},
}};

template <class Consumer> void Words(std::string_view sWords, Consumer tConsume)
{
    while (!sWords.empty())
    {
        const auto tEnd = sWords.find(' ');
        tConsume(sWords.substr(0, tEnd));
        if (tEnd == sWords.npos)
        {
            break;
        }
        sWords.remove_prefix(tEnd + 1);
    }
}
bool Contains(std::string_view sWords, std::string_view sWord)
{
    bool bFound = false;
    Words(sWords,
          [&](auto tItem)
          {
              bFound |= tItem == sWord;
          });
    return bFound;
}
template <std::size_t N> const TCommand *Find(const std::array<TCommand, N> &arCommands, std::string_view sName)
{
    for (const auto &tCommand : arCommands)
    {
        if (tCommand.m_sName == sName)
        {
            return &tCommand;
        }
    }
    return nullptr;
}
std::optional<std::string> Append(std::string_view sPrefix, std::string_view sCurrent, std::string_view sCandidate)
{
    if (!sCandidate.starts_with(sCurrent) || sCandidate.size() <= sCurrent.size() ||
        sPrefix.size() + sCandidate.size() - sCurrent.size() > 8 * 1024)
    {
        return {};
    }
    std::string sResult(sPrefix);
    sResult.append(sCandidate.substr(sCurrent.size()));
    return sResult;
}
bool PreviousValue(const TCommand &tCommand, std::string_view sOption, std::string_view sValue)
{
    if (sValue.empty())
    {
        return false;
    }
    if (sValue.front() != '-')
    {
        return true;
    }
    // A following option is not a value. GNU head/tail signed counts are the
    // deliberate exception; no values are synthesized or obtained externally.
    if ((tCommand.m_sName != "head" && tCommand.m_sName != "tail") || !Contains("-n -c --lines --bytes", sOption) ||
        sValue.size() == 1)
    {
        return false;
    }
    for (const auto tCh : sValue.substr(1))
    {
        if (tCh < '0' || tCh > '9')
        {
            return false;
        }
    }
    return true;
}
bool ConsumeOption(const TCommand &tCommand,
                   std::string_view sToken,
                   std::vector<std::string_view> &arSeen,
                   std::string_view &sValueOption)
{
    const auto tEqual = sToken.find('=');
    const auto tName = sToken.substr(0, tEqual);
    if (tEqual != sToken.npos)
    {
        if (!tName.starts_with("--") || tEqual + 1 == sToken.size() ||
            (!Contains(tCommand.m_sValueOptions, tName) && !Contains(tCommand.m_sAttachedValueOptions, tName)))
        {
            return false;
        }
    }
    else
    {
        if (!Contains(tCommand.m_sOptions, tName) && !Contains(tCommand.m_sBareOptions, tName))
        {
            return false;
        }
        if (Contains(tCommand.m_sValueOptions, tName))
        {
            sValueOption = tName;
        }
    }
    arSeen.push_back(tName);
    return true;
}
bool Seen(const std::vector<std::string_view> &arSeen, std::string_view sOption)
{
    for (const auto tItem : arSeen)
    {
        if (tItem == sOption)
        {
            return true;
        }
    }
    return false;
}
} // namespace

std::vector<std::string> CompleteBuiltinCommands(std::string_view sPrefix, std::size_t nLimit)
{
    nLimit = (std::min)(nLimit, std::size_t{5});
    if (!nLimit || sPrefix.empty() || sPrefix.size() > 8 * 1024 || sPrefix.front() == ' ')
    {
        return {};
    }
    // 即使配对的引号也不做 Shell 解析；历史匹配不受这一静态词典限制。
    constexpr std::string_view sUnsupported = "\"'`$\\|&;<>()[{}]*?!#~";
    for (const unsigned char nByte : sPrefix)
    {
        if (nByte < 0x20 || nByte >= 0x7f || sUnsupported.find(static_cast<char>(nByte)) != sUnsupported.npos)
        {
            return {};
        }
    }

    std::vector<std::string_view> arPrevious;
    std::size_t nStart = 0;
    while (true)
    {
        const auto tEnd = sPrefix.find(' ', nStart);
        if (tEnd == sPrefix.npos)
        {
            break;
        }
        if (tEnd != nStart)
        {
            arPrevious.push_back(sPrefix.substr(nStart, tEnd - nStart));
        }
        nStart = tEnd + 1;
    }
    const auto tCurrent = sPrefix.substr(nStart);
    if (arPrevious.empty())
    {
        std::vector<std::string> arResults;
        for (const auto &tCommand : arKCommands)
        {
            if (auto tResult = Append(sPrefix, tCurrent, tCommand.m_sName))
            {
                arResults.push_back(std::move(*tResult));
                if (arResults.size() == nLimit)
                {
                    break;
                }
            }
        }
        return arResults;
    }
    const auto *pCommand = Find(arKCommands, arPrevious.front());
    if (!pCommand)
    {
        return {};
    }
    std::size_t nArgument = 1;
    std::vector<std::string_view> arSeen;
    std::string_view sValueOption;
    if (pCommand->m_sName == "git")
    {
        const auto *pGlobal = pCommand;
        while (nArgument < arPrevious.size())
        {
            const auto tToken = arPrevious[nArgument++];
            if (!sValueOption.empty())
            {
                if (!PreviousValue(*pGlobal, sValueOption, tToken))
                {
                    return {};
                }
                sValueOption = {};
            }
            else if (tToken.front() != '-')
            {
                pCommand = Find(arKGitCommands, tToken);
                if (!pCommand)
                {
                    return {};
                }
                arSeen.clear();
                break;
            }
            else if (!ConsumeOption(*pGlobal, tToken, arSeen, sValueOption))
            {
                return {};
            }
        }
        if (!sValueOption.empty())
        {
            return {};
        }
        if (pCommand == pGlobal && (tCurrent.empty() || tCurrent.front() != '-'))
        {
            std::vector<std::string> arResults;
            for (const auto &tSubcommand : arKGitCommands)
            {
                if (auto tResult = Append(sPrefix, tCurrent, tSubcommand.m_sName))
                {
                    arResults.push_back(std::move(*tResult));
                    if (arResults.size() == nLimit)
                    {
                        break;
                    }
                }
            }
            return arResults;
        }
    }
    for (; nArgument < arPrevious.size(); ++nArgument)
    {
        const auto tToken = arPrevious[nArgument];
        if (!sValueOption.empty())
        {
            if (!PreviousValue(*pCommand, sValueOption, tToken))
            {
                return {};
            }
            sValueOption = {};
            continue;
        }
        if (!ConsumeOption(*pCommand, tToken, arSeen, sValueOption))
        {
            return {}; // 参数、路径、-- 后正文均不猜测。
        }
    }
    if (!sValueOption.empty())
    {
        return {};
    }
    const bool bBare = !tCurrent.empty() && tCurrent.front() != '-';
    if (bBare && pCommand->m_sBareOptions.empty())
    {
        return {};
    }
    std::vector<std::string> arResults;
    Words(bBare ? pCommand->m_sBareOptions : pCommand->m_sOptions,
          [&](auto tOption)
          {
              if (arResults.size() < nLimit && !Seen(arSeen, tOption))
              {
                  if (auto tResult = Append(sPrefix, tCurrent, tOption))
                  {
                      arResults.push_back(std::move(*tResult));
                  }
              }
          });
    return arResults;
}

std::optional<std::string> CompleteBuiltinCommand(std::string_view sPrefix)
{
    auto tResults = CompleteBuiltinCommands(sPrefix, 1);
    if (tResults.empty())
    {
        return {};
    }
    return std::move(tResults.front());
}

} // namespace SLink::terminal
