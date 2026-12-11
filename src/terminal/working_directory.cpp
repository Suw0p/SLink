#include "terminal/working_directory.hpp"

#include <array>
#include <initializer_list>
#include <utility>
#include <vector>

namespace SLink::terminal
{
namespace
{

void Wipe(std::string &sText) noexcept
{
    volatile char *pData = sText.empty() ? nullptr : sText.data();
    for (std::size_t nI = 0; nI < sText.size(); ++nI)
    {
        pData[nI] = 0;
    }
    sText.clear();
}

bool ValidText(std::string_view sText) noexcept
{
    if (sText.size() > 32768)
    {
        return false;
    }
    for (std::size_t nI = 0; nI < sText.size();)
    {
        const auto first = static_cast<unsigned char>(sText[nI++]);
        if (first < 0x20 || first == 0x7f)
        {
            return false;
        }
        if (first < 0x80)
        {
            continue;
        }
        // 尾字节数量同时决定首字节有效位掩码，集中判定，避免两组连续三目失去对应。
        std::size_t nTail = 0;
        std::uint32_t nLeadMask = 0;
        if (first >= 0xc2 && first <= 0xdf)
        {
            nTail = 1;
            nLeadMask = 0x1fU;
        }
        else if (first >= 0xe0 && first <= 0xef)
        {
            nTail = 2;
            nLeadMask = 0x0fU;
        }
        else if (first >= 0xf0 && first <= 0xf4)
        {
            nTail = 3;
            nLeadMask = 0x07U;
        }
        if (!nTail || nI + nTail > sText.size())
        {
            return false;
        }
        const auto second = static_cast<unsigned char>(sText[nI]);
        if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) || (first == 0xf0 && second < 0x90) ||
            (first == 0xf4 && second >= 0x90))
        {
            return false;
        }
        std::uint32_t nScalar = first & nLeadMask;
        for (std::size_t nN = 0; nN < nTail; ++nN)
        {
            if (const auto tByte = static_cast<unsigned char>(sText[nI++]); (tByte & 0xc0) != 0x80)
            {
                return false;
            }
            else
            {
                nScalar = (nScalar << 6) | (tByte & 0x3f);
            }
        }
        if ((nScalar >= 0x80 && nScalar <= 0x9f) || nScalar == 0x2028 || nScalar == 0x2029 || nScalar == 0x061c ||
            nScalar == 0x200e || nScalar == 0x200f || (nScalar >= 0x202a && nScalar <= 0x202e) ||
            (nScalar >= 0x2066 && nScalar <= 0x2069))
        {
            return false;
        }
    }
    return true;
}

// 功能一：有界的 Shell 字面参数分析。只生成路径校验需求，绝不执行或扩展 Shell 语法。
struct TLiteralWords
{
    // 只需首词、第二词与末词；避免解析长命令时逐参数保留明文副本。
    std::array<std::string, 3> m_arWords;
    std::array<bool, 3> m_arExpandHome{};
    std::array<std::string, 32> m_arArguments;
    std::array<bool, 32> m_arArgumentHome{};
    std::size_t m_nCount{};
    bool m_bValid{true};
    ~TLiteralWords()
    {
        for (auto &tWord : m_arWords)
        {
            Wipe(tWord);
        }
        for (auto &tWord : m_arArguments)
        {
            Wipe(tWord);
        }
    }
    [[nodiscard]] std::size_t Last() const noexcept
    {
        return m_nCount < 3 ? m_nCount - 1 : 2;
    }
};

void ParseWords(std::string_view sCommand, TLiteralWords &tResult, bool bRetainArguments = false)
{
    if (sCommand.size() > 8192 || !ValidText(sCommand))
    {
        tResult.m_bValid = false;
        return;
    }
    std::size_t nOffset = 0;
    while (nOffset < sCommand.size())
    {
        while (nOffset < sCommand.size() && sCommand[nOffset] == ' ')
        {
            ++nOffset;
        }
        if (nOffset == sCommand.size())
        {
            break;
        }
        const auto tIndex = tResult.m_nCount < 2 ? tResult.m_nCount : 2;
        auto &tWord = tResult.m_arWords[tIndex];
        Wipe(tWord);
        // 一次分配，避免拼接转义后的参数时遗留释放前未擦除的增长缓冲区。
        tWord.reserve(sCommand.size());
        tResult.m_arExpandHome[tIndex] = sCommand[nOffset] == '~';
        ++tResult.m_nCount;
        char chQuote = 0;
        while (nOffset < sCommand.size())
        {
            const char chCh = sCommand[nOffset++];
            if (!chQuote && chCh == ' ')
            {
                break;
            }
            if (chQuote == '\'')
            {
                if (chCh == '\'')
                {
                    chQuote = 0;
                }
                else
                {
                    tWord.push_back(chCh);
                }
                continue;
            }
            if (chCh == '\\')
            {
                if (tWord.find('/') == tWord.npos)
                {
                    tResult.m_arExpandHome[tIndex] = false;
                }
                if (nOffset == sCommand.size())
                {
                    tResult.m_bValid = false;
                    return;
                }
                const auto tEscaped = sCommand[nOffset++];
                if (chQuote == '"' && tEscaped != '\\' && tEscaped != '"' && tEscaped != '$' && tEscaped != '`')
                {
                    tWord.push_back('\\');
                }
                tWord.push_back(tEscaped);
                continue;
            }
            if (chCh == '"')
            {
                if (tWord.find('/') == tWord.npos)
                {
                    tResult.m_arExpandHome[tIndex] = false;
                }
                chQuote = chQuote == '"' ? 0 : '"';
                continue;
            }
            if (!chQuote && chCh == '\'')
            {
                if (tWord.find('/') == tWord.npos)
                {
                    tResult.m_arExpandHome[tIndex] = false;
                }
                chQuote = '\'';
                continue;
            }
            if (chCh == '$' || chCh == '`' || chCh == '!' ||
                (!chQuote && (chCh == ';' || chCh == '&' || chCh == '|' || chCh == '<' || chCh == '>' || chCh == '(' ||
                              chCh == ')' || chCh == '{' || chCh == '}' || chCh == '*' || chCh == '?' || chCh == '[' ||
                              chCh == ']' || chCh == '#')))
            {
                tResult.m_bValid = false;
                return;
            }
            tWord.push_back(chCh);
        }
        if (chQuote)
        {
            tResult.m_bValid = false;
            return;
        }
        if (bRetainArguments && tResult.m_nCount <= tResult.m_arArguments.size())
        {
            tResult.m_arArguments[tResult.m_nCount - 1] = tWord;
            tResult.m_arArgumentHome[tResult.m_nCount - 1] = tResult.m_arExpandHome[tIndex];
        }
    }
}

std::string_view Basename(std::string_view sPath) noexcept
{
    while (sPath.size() > 1 && sPath.back() == '/')
    {
        sPath.remove_suffix(1);
    }
    if (sPath == "/")
    {
        return sPath;
    }
    const auto tSlash = sPath.rfind('/');
    return tSlash == sPath.npos ? sPath : sPath.substr(tSlash + 1);
}

std::optional<std::string> LogicalPath(std::string_view sPath)
{
    if (sPath.empty() || sPath.front() != '/' || !ValidText(sPath))
    {
        return {};
    }
    std::vector<std::string_view> arParts;
    for (std::size_t nOffset = 1; nOffset <= sPath.size();)
    {
        const auto tEnd = sPath.find('/', nOffset);
        const auto tPart = sPath.substr(nOffset, tEnd == sPath.npos ? sPath.size() - nOffset : tEnd - nOffset);
        if (tPart == "..")
        {
            if (!arParts.empty())
            {
                arParts.pop_back();
            }
        }
        else if (!tPart.empty() && tPart != ".")
        {
            arParts.push_back(tPart);
        }
        if (tEnd == sPath.npos)
        {
            break;
        }
        nOffset = tEnd + 1;
    }
    std::string sResult;
    sResult.reserve(sPath.size());
    for (const auto tPart : arParts)
    {
        sResult.push_back('/');
        sResult.append(tPart);
    }
    if (sResult.empty())
    {
        sResult = "/";
    }
    return sResult;
}

std::optional<std::string> SymbolicPath(std::string_view sPath)
{
    if ((sPath != "~" && !sPath.starts_with("~/")) || !ValidText(sPath))
    {
        return {};
    }
    std::vector<std::string_view> arParts;
    for (std::size_t nOffset = 2; nOffset <= sPath.size();)
    {
        const auto tEnd = sPath.find('/', nOffset);
        const auto tPart = sPath.substr(nOffset, tEnd == sPath.npos ? sPath.size() - nOffset : tEnd - nOffset);
        if (tPart == "..")
        {
            // 未知 home 的父目录名不可由 basename 证明，不把 ~/.. 猜成某个绝对路径。
            if (arParts.empty())
            {
                return {};
            }
            arParts.pop_back();
        }
        else if (!tPart.empty() && tPart != ".")
        {
            arParts.push_back(tPart);
        }
        if (tEnd == sPath.npos)
        {
            break;
        }
        nOffset = tEnd + 1;
    }
    std::string sResult("~");
    sResult.reserve(sPath.size());
    for (const auto tPart : arParts)
    {
        sResult.push_back('/');
        sResult.append(tPart);
    }
    return sResult;
}

std::optional<std::string>
SymbolicCdTarget(const TLiteralWords &tWords, std::string_view sCurrent, std::string_view sPrevious)
{
    if (!tWords.m_bValid || !tWords.m_nCount || tWords.m_arWords[0] != "cd")
    {
        return {};
    }
    if (tWords.m_nCount == 1)
    {
        return std::string("~");
    }
    const auto tTarget = tWords.m_nCount == 2 ? 1U : 2U;
    if (tWords.m_nCount > 3 || (tWords.m_nCount == 3 && tWords.m_arWords[1] != "--"))
    {
        return {};
    }
    const auto &tPath = tWords.m_arWords[tTarget];
    if (tPath == "-")
    {
        return sPrevious.empty() ? std::optional<std::string>{} : std::string(sPrevious);
    }
    if (tPath.empty() || tPath.front() == '/' ||
        (tPath.front() == '-' && !(tWords.m_nCount == 3 && tWords.m_arWords[1] == "--")))
    {
        return {};
    }
    if (tWords.m_arExpandHome[tTarget] && tPath.front() == '~')
    {
        return SymbolicPath(tPath);
    }
    if (sCurrent.empty() || sCurrent.size() + 1 + tPath.size() > 32768)
    {
        return {};
    }
    std::string sJoined(sCurrent);
    sJoined.push_back('/');
    sJoined.append(tPath);
    return SymbolicPath(sJoined);
}

std::optional<std::string>
Resolve(std::string_view sPath, const WorkingDirectorySnapshot &tDirectory, std::string_view sHome, bool bExpandHome)
{
    if (sPath.empty() || !ValidText(sPath))
    {
        return {};
    }
    if (sPath.front() == '/')
    {
        return std::string(sPath);
    }
    if (bExpandHome && sPath.front() == '~')
    {
        if (!tDirectory.home_context_trusted)
        {
            return {};
        }
        if (sPath.size() > 1 && sPath[1] != '/')
        {
            return {};
        }
        if (sHome.empty() || sHome.front() != '/' || !ValidText(sHome))
        {
            return {};
        }
        std::string sResult(sHome);
        while (sResult.size() > 1 && sResult.back() == '/')
        {
            sResult.pop_back();
        }
        if (sPath.size() > 1)
        {
            if (sResult == "/")
            {
                sResult.clear();
            }
            sResult.append(sPath.substr(1));
        }
        return sResult;
    }
    if (!tDirectory.usable() || !ValidText(tDirectory.path))
    {
        return {};
    }
    std::string sResult(tDirectory.path);
    if (sResult.back() != '/')
    {
        sResult.push_back('/');
    }
    sResult.append(sPath);
    return sResult;
}

struct TDirectoryChange
{
    bool m_bUnknownDirectory{};
    bool m_bUnknownHomeContext{};
};

TDirectoryChange ClassifyDirectoryChange(const TLiteralWords &tWords) noexcept
{
    if (!tWords.m_bValid || !tWords.m_nCount)
    {
        return {!tWords.m_bValid, !tWords.m_bValid};
    }
    std::string_view sFirst = tWords.m_arWords[0];
    if (sFirst.find('=') != sFirst.npos)
    {
        return {true, true};
    }
    sFirst = Basename(sFirst);
    bool bWrapped{};
    if (sFirst == "command" || sFirst == "builtin")
    {
        if (tWords.m_nCount < 2)
        {
            return {};
        }
        // 这些 Shell wrapper 可直接调用改变父 Shell cwd 的 builtin；不能将其当成
        // 普通外部程序。带选项/嵌套 wrapper 不在本轮语法范围内，直接撤销推测。
        sFirst = tWords.m_arWords[1];
        bWrapped = true;
        if (sFirst == "cd")
        {
            return {true, false}; // 只是不猜wrapper的cwd效果，不等于切换HOME身份。
        }
        if (sFirst == "command" || sFirst == "builtin" || sFirst.starts_with('-'))
        {
            return {true, true};
        }
    }
    if (sFirst.find('=') != sFirst.npos)
    {
        return {true, true};
    }
    sFirst = Basename(sFirst);
    if (sFirst == "sudo" || sFirst == "doas")
    {
        // 无选项的普通外部命令不会改变父Shell cwd，不让日常sudo ls/cat丢失目录。
        // -s/-i、带用户/复杂wrapper等暂不猜参数角色，等待绝对prompt或被动目录报告。
        if (bWrapped || tWords.m_nCount < 2 || tWords.m_arWords[1].starts_with('-'))
        {
            return {true, true};
        }
        sFirst = tWords.m_arWords[1];
    }
    // 先检查赋值，不能在取basename时丢掉HOME=/other里的'='。
    if (sFirst.find('=') != sFirst.npos)
    {
        return {true, true};
    }
    // /bin/bash等绝对路径入口与裸命令相同；新Shell的紧凑prompt可能仍是同一末级名。
    sFirst = Basename(sFirst);
    if (sFirst == "pushd" || sFirst == "popd")
    {
        return {true, false};
    }
    for (const auto tCommand : {"ssh",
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
    {
        if (sFirst == tCommand)
        {
            return {true, true};
        }
    }
    return {};
}

} // namespace

SubmittedClientCommand::~SubmittedClientCommand()
{
    Wipe(command);
    Wipe(directory.path);
}

std::optional<std::string> ResolveCompletionPath(std::string_view sPath,
                                                 const WorkingDirectorySnapshot &tDirectory,
                                                 std::string_view sVerifiedHome)
{
    return Resolve(sPath, tDirectory, sVerifiedHome, true);
}

bool IsValidReportedWorkingDirectory(std::string_view sPath) noexcept
{
    if (sPath.empty() || sPath.front() != '/' || sPath.starts_with("//") || !ValidText(sPath))
    {
        return false;
    }
    while (sPath.size() > 1 && sPath.back() == '/')
    {
        sPath.remove_suffix(1);
    }
    for (std::size_t nBegin = 1; nBegin < sPath.size();)
    {
        const auto tEnd = sPath.find('/', nBegin);
        const auto tPart = sPath.substr(nBegin, tEnd == sPath.npos ? sPath.npos : tEnd - nBegin);
        if (tPart.empty() || tPart == "." || tPart == "..")
        {
            return false; // 不词法改写带符号链接的 '..' 来冒充明确目录。
        }
        if (tEnd == sPath.npos)
        {
            break;
        }
        nBegin = tEnd + 1;
    }
    return true;
}

namespace
{

CompletionPathCandidate AnalyzeParsedPathCandidate(const TLiteralWords &tWords,
                                                   const WorkingDirectorySnapshot &tDirectory,
                                                   std::string_view sVerifiedHome,
                                                   bool bKnownPathArgument)
{
    if (!tWords.m_bValid || !tWords.m_nCount || tWords.m_arWords[0].empty())
    {
        return {CompletionPathKind::Unsupported, {}, false};
    }
    std::size_t nTarget = 0;
    CompletionPathKind tKind = CompletionPathKind::None;
    if (tWords.m_arWords[0] == "cd")
    {
        tKind = CompletionPathKind::Directory;
        if (tWords.m_nCount == 1)
        {
            const auto tPath = Resolve("~", tDirectory, sVerifiedHome, true);
            return {tKind, tPath.value_or(std::string{}), false};
        }
        if (tWords.m_nCount == 2)
        {
            nTarget = 1;
        }
        else if (tWords.m_nCount == 3 && tWords.m_arWords[1] == "--")
        {
            nTarget = 2;
        }
        else
        {
            return {CompletionPathKind::Unsupported, {}, false};
        }
        if (tWords.m_arWords[nTarget] == "-")
        {
            return {tKind, {}, true};
        }
        if (!tWords.m_arWords[nTarget].empty() && tWords.m_arWords[nTarget].front() == '-' &&
            !(tWords.m_nCount == 3 && tWords.m_arWords[1] == "--"))
        {
            return {CompletionPathKind::Unsupported, {}, false};
        }
    }
    else if (bKnownPathArgument && tWords.m_nCount > 1)
    {
        // 缓存补的是末参数，不是用户已经输入的可执行文件。尤其 /bin/cat ./file
        // 必须校验 ./file，否则仅确认 /bin/cat 存在会放过已经被删除的文件建议。
        nTarget = tWords.Last();
        // 引号和反斜杠不会阻止命令将 '-file' 解释成选项。缓存的字面文件参数必须
        // 使用 ./-file 或绝对路径，不能将存在性验证误当成选项语义验证。
        if (tWords.m_arWords[nTarget].starts_with('-'))
        {
            return {CompletionPathKind::Unsupported, {}, true};
        }
        tKind = CompletionPathKind::FileArgument;
    }
    else if (tWords.m_arWords[0].find('/') != std::string::npos)
    {
        tKind = CompletionPathKind::Executable;
    }
    else if (tWords.m_nCount > 1)
    {
        nTarget = tWords.Last();
        const auto &tWord = tWords.m_arWords[nTarget];
        if (tWord.starts_with('/') || tWord.starts_with("./") || tWord.starts_with("../") ||
            (tWords.m_arExpandHome[nTarget] && tWord.starts_with("~/")))
        {
            tKind = CompletionPathKind::FileArgument;
        }
    }
    if (tKind == CompletionPathKind::None)
    {
        return {};
    }
    const auto &tPath = tWords.m_arWords[nTarget];
    const bool bRelative =
        tPath.empty() || (tPath.front() != '/' && !(tWords.m_arExpandHome[nTarget] && tPath.front() == '~'));
    return {tKind,
            Resolve(tPath, tDirectory, sVerifiedHome, tWords.m_arExpandHome[nTarget]).value_or(std::string{}),
            bRelative};
}

enum class KnownPathCommand
{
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

KnownPathCommand KnownCommand(std::string_view sWord) noexcept
{
    if (sWord.starts_with("/usr/bin/"))
    {
        sWord.remove_prefix(9);
    }
    else if (sWord.starts_with("/bin/"))
    {
        sWord.remove_prefix(5);
    }
    // 按语法家族注册；新增命令必须明确参数角色，不能把任意裸参数猜成路径。
    constexpr std::pair<std::string_view, KnownPathCommand> sCommands[]{{"cat", KnownPathCommand::Cat},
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
    for (const auto &[name, kind] : sCommands)
    {
        if (sWord == name)
        {
            return kind;
        }
    }
    return KnownPathCommand::None;
}

struct LiteralArgument
{
    std::string_view text;
    bool m_bExpandHome{};
};

std::vector<CompletionPathCandidate> UnsupportedTargets()
{
    return {{CompletionPathKind::Unsupported, {}, false}};
}

// wc/stat共享“选项值不是文件、其余操作数必须存在”的家族；仅支持GNU常用字面语法。
std::vector<CompletionPathCandidate> AnalyzeSimpleReadTargets(const TLiteralWords &tWords,
                                                              KnownPathCommand tCommand,
                                                              const WorkingDirectorySnapshot &tDirectory,
                                                              std::string_view sHome)
{
    std::vector<CompletionPathCandidate> arTargets;
    if (tWords.m_arWords[0].find('/') != std::string::npos)
    {
        arTargets.push_back(AnalyzeParsedPathCandidate(tWords, tDirectory, sHome, false));
    }
    bool bEnded{};
    const bool bStat = tCommand == KnownPathCommand::Stat;
    for (std::size_t nI = 1; nI < tWords.m_nCount; ++nI)
    {
        const auto tWord = tWords.m_arArguments[nI];
        if (!bEnded && tWord == "--")
        {
            bEnded = true;
            continue;
        }
        if (!bEnded && tWord.size() > 1 && tWord.front() == '-')
        {
            if (tWord == "--help" || tWord == "--version")
            {
                return arTargets; // 不读取操作数，但显式程序路径仍须存在。
            }
            if (tWord.starts_with("--"))
            {
                const auto tEqual = tWord.find('=');
                const auto tName = tWord.substr(0, tEqual);
                const bool bTakesValue = bStat && (tName == "--format" || tName == "--printf" || tName == "--cached");
                if (bTakesValue)
                {
                    if (tEqual == tWord.npos && ++nI == tWords.m_nCount)
                    {
                        return UnsupportedTargets();
                    }
                }
                else if (tEqual != tWord.npos ||
                         (bStat ? (tName != "--dereference" && tName != "--file-system" && tName != "--terse")
                                : (tName != "--bytes" && tName != "--chars" && tName != "--lines" &&
                                   tName != "--max-line-length" && tName != "--words")))
                {
                    return UnsupportedTargets();
                }
            }
            else
            {
                for (std::size_t nN = 1; nN < tWord.size(); ++nN)
                {
                    if (bStat && tWord[nN] == 'c')
                    {
                        if (nN + 1 == tWord.size() && ++nI == tWords.m_nCount)
                        {
                            return UnsupportedTargets();
                        }
                        break; // -c后余下字节或下一个词均为格式字符串，不校验为文件。
                    }
                    if ((bStat ? std::string_view("Lft") : std::string_view("cmlLw")).find(tWord[nN]) ==
                        std::string_view::npos)
                    {
                        return UnsupportedTargets();
                    }
                }
            }
            continue;
        }
        if (!bStat && tWord == "-")
        {
            continue; // wc的标准输入，不是cwd下的“-”文件。
        }
        if (tWord.empty() || arTargets.size() == kMaximumCompletionPathTargets)
        {
            return UnsupportedTargets();
        }
        arTargets.push_back({CompletionPathKind::FileArgument,
                             Resolve(tWord, tDirectory, sHome, tWords.m_arArgumentHome[nI]).value_or(std::string{}),
                             tWord.front() != '/' && !(tWords.m_arArgumentHome[nI] && tWord.front() == '~')});
    }
    return arTargets;
}

// 只读工具也不能把所有参数都当路径：grep 的首个操作数通常是模式，而 -n/-c 等
// 选项的值属于计数。对不在白名单内的 CLI 方言拒绝推测，不退回裸参数历史建议。
std::vector<CompletionPathCandidate> AnalyzeReadCommandTargets(const TLiteralWords &tWords,
                                                               KnownPathCommand tCommand,
                                                               const WorkingDirectorySnapshot &tDirectory,
                                                               std::string_view sHome,
                                                               bool bKnownPathArgument)
{
    enum class ValueRole
    {
        Text,
        Count,
        Pattern,
        PatternFile,
        File
    };
    std::vector<CompletionPathCandidate> arTargets;
    arTargets.reserve(kMaximumCompletionPathTargets);
    if (tWords.m_arWords[0].find('/') != std::string::npos)
    {
        arTargets.push_back(AnalyzeParsedPathCandidate(tWords, tDirectory, sHome, false));
    }
    std::vector<LiteralArgument> operands, option_files;
    operands.reserve(tWords.m_nCount);
    bool options_ended = false, explicit_pattern = false, informational = false;
    bool bLastArgumentIsFile = false;
    const auto tArg = [&tWords](std::size_t nIndex)
    {
        return LiteralArgument{tWords.m_arArguments[nIndex], tWords.m_arArgumentHome[nIndex]};
    };
    const auto tListed = [](std::string_view sValue, std::initializer_list<std::string_view> sList)
    {
        for (const auto tItem : sList)
        {
            if (tItem == sValue)
            {
                return true;
            }
        }
        return false;
    };
    for (std::size_t nI = 1; nI < tWords.m_nCount; ++nI)
    {
        const auto tWord = tArg(nI);
        if (!options_ended && tWord.text == "--")
        {
            options_ended = true;
            continue;
        }
        if (!options_ended && tCommand == KnownPathCommand::Less && tWord.text.starts_with('+'))
        {
            return UnsupportedTargets(); // +命令可能执行搜索/交互动作，不能当作文件名。
        }
        if (options_ended || tWord.text.size() < 2 || tWord.text.front() != '-')
        {
            operands.push_back(tWord);
            if (nI + 1 == tWords.m_nCount)
            {
                bLastArgumentIsFile = tWord.text != "-";
            }
            continue;
        }
        const auto tValue = [&](ValueRole tRole, std::string_view sAttached, bool bHasAttached)
        {
            LiteralArgument tArgument;
            if (bHasAttached)
            {
                tArgument = {sAttached, false};
            }
            else
            {
                if (nI + 1 == tWords.m_nCount)
                {
                    return false;
                }
                tArgument = tArg(++nI);
            }
            // 空模式合法；空文件、缺失值以及用下一枚选项充当计数则不是可靠路径语法。
            if (tArgument.text.empty() && tRole != ValueRole::Pattern && tRole != ValueRole::Text)
            {
                return false;
            }
            if (tRole == ValueRole::Count)
            {
                auto tCount = tArgument.text;
                if ((tCommand == KnownPathCommand::Head || tCommand == KnownPathCommand::Tail) && !tCount.empty() &&
                    (tCount.front() == '+' || tCount.front() == '-'))
                {
                    tCount.remove_prefix(1);
                }
                const auto tDigits = tCount.find_first_not_of("0123456789");
                if (tCount.empty() || tDigits == 0)
                {
                    return false;
                }
                if (tDigits != tCount.npos && (tCommand == KnownPathCommand::Grep || !tListed(tCount.substr(tDigits),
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
                {
                    return false;
                }
            }
            if (tRole == ValueRole::Pattern || tRole == ValueRole::PatternFile)
            {
                explicit_pattern = true;
            }
            if ((tRole == ValueRole::PatternFile || tRole == ValueRole::File) && tArgument.text != "-")
            {
                option_files.push_back(tArgument);
            }
            if (nI + 1 == tWords.m_nCount)
            {
                bLastArgumentIsFile =
                    (tRole == ValueRole::PatternFile || tRole == ValueRole::File) && tArgument.text != "-";
            }
            return true;
        };
        if (tWord.text.starts_with("--"))
        {
            const auto tEqual = tWord.text.find('=');
            const auto tName = tWord.text.substr(2, tEqual == tWord.text.npos ? tWord.text.npos : tEqual - 2);
            const bool bAttached = tEqual != tWord.text.npos;
            const auto tAttachedText = bAttached ? tWord.text.substr(tEqual + 1) : std::string_view{};
            std::optional<ValueRole> tRole;
            if (tName == "help" || tName == "version")
            {
                if (bAttached)
                {
                    return UnsupportedTargets();
                }
                informational = true;
            }
            else if (tCommand == KnownPathCommand::Grep)
            {
                if (tName == "regexp")
                {
                    tRole = ValueRole::Pattern;
                }
                else if (tName == "file")
                {
                    tRole = ValueRole::PatternFile;
                }
                else if (tName == "exclude-from")
                {
                    tRole = ValueRole::File;
                }
                else if (tListed(tName, {"after-context", "before-context", "context", "max-count"}))
                {
                    tRole = ValueRole::Count;
                }
                else if (tListed(tName,
                                 {"binary-files",
                                  "devices",
                                  "directories",
                                  "label",
                                  "include",
                                  "exclude",
                                  "exclude-dir",
                                  "group-separator"}))
                {
                    tRole = ValueRole::Text;
                }
                else if (tListed(tName, {"color", "colour"}))
                {
                    if (bAttached && !tListed(tAttachedText, {"auto", "always", "never"}))
                    {
                        return UnsupportedTargets();
                    }
                }
                else if (bAttached || !tListed(tName,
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
                {
                    return UnsupportedTargets();
                }
            }
            else if (tCommand == KnownPathCommand::Head || tCommand == KnownPathCommand::Tail)
            {
                if (tName == "lines" || tName == "bytes" ||
                    (tCommand == KnownPathCommand::Tail && tListed(tName, {"pid", "max-unchanged-stats"})))
                {
                    tRole = ValueRole::Count;
                }
                else if (tCommand == KnownPathCommand::Tail && tName == "follow")
                {
                    if (bAttached && !tListed(tAttachedText, {"name", "descriptor"}))
                    {
                        return UnsupportedTargets();
                    }
                }
                else if (bAttached || (!tListed(tName, {"quiet", "silent", "verbose", "zero-terminated"}) &&
                                       !(tCommand == KnownPathCommand::Tail && tName == "retry")))
                {
                    return UnsupportedTargets();
                }
            }
            else
            {
                if (bAttached ||
                    !tListed(tName,
                             {"chop-long-lines", "quit-if-one-screen", "no-init", "ignore-case", "line-numbers"}))
                {
                    return UnsupportedTargets();
                }
            }
            if (tRole && !tValue(*tRole, tAttachedText, bAttached))
            {
                return UnsupportedTargets();
            }
        }
        else
        {
            for (std::size_t nOffset = 1; nOffset < tWord.text.size(); ++nOffset)
            {
                const auto tOption = tWord.text[nOffset];
                std::optional<ValueRole> tRole;
                std::string_view sFlags;
                if (tCommand == KnownPathCommand::Grep)
                {
                    if (tOption == 'e')
                    {
                        tRole = ValueRole::Pattern;
                    }
                    else if (tOption == 'f')
                    {
                        tRole = ValueRole::PatternFile;
                    }
                    else if (std::string_view("ABCDdm").find(tOption) != std::string_view::npos)
                    {
                        tRole = tOption == 'D' || tOption == 'd' ? ValueRole::Text : ValueRole::Count;
                    }
                    sFlags = "EFGPinvwxycoqslLhnHbzIaUrRZu";
                }
                else if (tCommand == KnownPathCommand::Head || tCommand == KnownPathCommand::Tail)
                {
                    if (tOption == 'n' || tOption == 'c')
                    {
                        tRole = ValueRole::Count;
                    }
                    sFlags = tCommand == KnownPathCommand::Head ? "qvz" : "fFqvz";
                }
                else
                {
                    if (tOption == 'p' || tOption == 'P')
                    {
                        tRole = ValueRole::Text;
                    }
                    sFlags = "cCeEfFgGiIJmMnNqQrRsSwWX~";
                }
                if (tRole)
                {
                    const bool bAttached = nOffset + 1 < tWord.text.size();
                    if (!tValue(*tRole, bAttached ? tWord.text.substr(nOffset + 1) : std::string_view{}, bAttached))
                    {
                        return UnsupportedTargets();
                    }
                    break;
                }
                if (sFlags.find(tOption) == sFlags.npos)
                {
                    return UnsupportedTargets();
                }
            }
        }
    }
    if (informational)
    {
        return bKnownPathArgument ? UnsupportedTargets() : arTargets;
    }
    std::size_t nFirstFile = 0;
    if (tCommand == KnownPathCommand::Grep && !explicit_pattern)
    {
        nFirstFile = operands.empty() ? 0 : 1; // 默认模式绝不作为需要 stat 的文件。
    }
    if (bKnownPathArgument &&
        (!bLastArgumentIsFile || (tCommand == KnownPathCommand::Grep && !explicit_pattern && operands.size() == 1)))
    {
        return UnsupportedTargets();
    }
    const auto tAddFile = [&](LiteralArgument tOperand)
    {
        if (tOperand.text == "-")
        {
            return true; // 这些只读工具将 '-' 作为 stdin。
        }
        if (tOperand.text.empty() || arTargets.size() == kMaximumCompletionPathTargets)
        {
            return false;
        }
        auto tPath = Resolve(tOperand.text, tDirectory, sHome, tOperand.m_bExpandHome).value_or(std::string{});
        const bool bRelative =
            tOperand.text.front() != '/' && !(tOperand.m_bExpandHome && tOperand.text.front() == '~');
        const auto tLeaf = Basename(tOperand.text);
        const bool bIsDirectory = tOperand.text.ends_with('/') || tLeaf == "." || tLeaf == "..";
        arTargets.push_back({bIsDirectory ? CompletionPathKind::Directory : CompletionPathKind::FileArgument,
                             std::move(tPath),
                             bRelative,
                             CompletionPathRequirement::Existing});
        return true;
    };
    for (const auto tFile : option_files)
    {
        if (!tAddFile(tFile))
        {
            return UnsupportedTargets();
        }
    }
    for (std::size_t nI = nFirstFile; nI < operands.size(); ++nI)
    {
        if (!tAddFile(operands[nI]))
        {
            return UnsupportedTargets();
        }
    }
    return arTargets;
}

// 只对白名单中明确支持的选项解释路径角色；未知命令仍走旧的首词/末词规则。
// 这里只识别元数据需求，不宣称别名、函数、不同 CLI 方言或实际执行一定成功。
std::optional<std::vector<CompletionPathCandidate>>
AnalyzeKnownCommandTargets(const TLiteralWords &tWords,
                           const WorkingDirectorySnapshot &tDirectory,
                           std::string_view sHome,
                           bool bKnownPathArgument)
{
    const auto tCommand = KnownCommand(tWords.m_arWords[0]);
    if (tCommand == KnownPathCommand::None)
    {
        return {};
    }
    if (tWords.m_nCount > tWords.m_arArguments.size())
    {
        return UnsupportedTargets();
    }
    if (tCommand == KnownPathCommand::WordCount || tCommand == KnownPathCommand::Stat)
    {
        return AnalyzeSimpleReadTargets(tWords, tCommand, tDirectory, sHome);
    }
    if (tCommand == KnownPathCommand::Grep || tCommand == KnownPathCommand::Head ||
        tCommand == KnownPathCommand::Tail || tCommand == KnownPathCommand::Less)
    {
        return AnalyzeReadCommandTargets(tWords, tCommand, tDirectory, sHome, bKnownPathArgument);
    }
    std::vector<CompletionPathCandidate> arTargets;
    arTargets.reserve(kMaximumCompletionPathTargets);
    if (tWords.m_arWords[0].find('/') != std::string::npos)
    {
        arTargets.push_back(AnalyzeParsedPathCandidate(tWords, tDirectory, sHome, false));
    }
    std::vector<LiteralArgument> arOperands;
    arOperands.reserve(tWords.m_nCount);
    std::optional<LiteralArgument> reference, target_directory;
    bool options_ended = false, parents = false, no_create = false;
    bool no_target_directory = false, informational = false, incomplete = false;
    const auto tArg = [&tWords](std::size_t nIndex)
    {
        return LiteralArgument{tWords.m_arArguments[nIndex], tWords.m_arArgumentHome[nIndex]};
    };
    const auto tListed = [](std::string_view sValue, std::initializer_list<std::string_view> sList)
    {
        for (const auto tItem : sList)
        {
            if (tItem == sValue)
            {
                return true;
            }
        }
        return false;
    };
    for (std::size_t nI = 1; nI < tWords.m_nCount; ++nI)
    {
        const auto tWord = tArg(nI);
        if (!options_ended && tWord.text == "--")
        {
            options_ended = true;
            continue;
        }
        if (options_ended || tWord.text.size() < 2 || tWord.text.front() != '-')
        {
            if (tWord.text.empty())
            {
                return UnsupportedTargets();
            }
            if (tWord.text == "-" && tCommand == KnownPathCommand::Cat)
            {
                continue; // cat 的 '-' 是 stdin，不是名为 '-' 的文件。
            }
            if (tWord.text == "-" && tCommand == KnownPathCommand::Touch)
            {
                return UnsupportedTargets(); // touch '-' 操作 stdout 对应文件，不能映射成 cwd/-。
            }
            arOperands.push_back(tWord);
            continue;
        }
        const auto tValue = [&](std::string_view sAttached, bool bHasAttached) -> std::optional<LiteralArgument>
        {
            if (bHasAttached)
            {
                return sAttached.empty() ? std::optional<LiteralArgument>{} : LiteralArgument{sAttached, false};
            }
            if (nI + 1 == tWords.m_nCount)
            {
                incomplete = true; // 选项补全尚未输入值；不把它误当路径。
                return {};
            }
            const auto tNext = tArg(++nI);
            return tNext.text.empty() ? std::optional<LiteralArgument>{} : tNext;
        };
        if (tWord.text.starts_with("--"))
        {
            const auto tEqual = tWord.text.find('=');
            const auto tName = tWord.text.substr(2, tEqual == tWord.text.npos ? tWord.text.npos : tEqual - 2);
            const bool bAttached = tEqual != tWord.text.npos;
            const auto tAttachedText = bAttached ? tWord.text.substr(tEqual + 1) : std::string_view{};
            if (tName == "help" || tName == "version")
            {
                if (bAttached)
                {
                    return UnsupportedTargets();
                }
                informational = true;
                continue;
            }
            if (tCommand == KnownPathCommand::Cat)
            {
                if (bAttached || !tListed(tName,
                                          {"show-all",
                                           "number-nonblank",
                                           "show-ends",
                                           "number",
                                           "squeeze-blank",
                                           "show-tabs",
                                           "show-nonprinting",
                                           "unbuffered"}))
                {
                    return UnsupportedTargets();
                }
            }
            else if (tCommand == KnownPathCommand::Mkdir)
            {
                if (tName == "parents" && !bAttached)
                {
                    parents = true;
                }
                else if (tName == "verbose" && !bAttached)
                {
                }
                else if (tName == "context")
                {
                } // 可选值仅允许 =VALUE，不消费下一个目录名。
                else if (tName == "mode")
                {
                    if (!tValue(tAttachedText, bAttached) && !incomplete)
                    {
                        return UnsupportedTargets();
                    }
                }
                else
                {
                    return UnsupportedTargets();
                }
            }
            else if (tCommand == KnownPathCommand::Touch)
            {
                if (tName == "no-create" && !bAttached)
                {
                    no_create = true;
                }
                else if (tName == "no-dereference" && !bAttached)
                {
                }
                else if (tName == "reference")
                {
                    auto tResolved = tValue(tAttachedText, bAttached);
                    if (!tResolved && !incomplete)
                    {
                        return UnsupportedTargets();
                    }
                    if (tResolved)
                    {
                        reference = *tResolved;
                    }
                }
                else if (tListed(tName, {"date", "time"}))
                {
                    if (!tValue(tAttachedText, bAttached) && !incomplete)
                    {
                        return UnsupportedTargets();
                    }
                }
                else
                {
                    return UnsupportedTargets();
                }
            }
            else
            {
                if (tName == "target-directory")
                {
                    auto tResolved = tValue(tAttachedText, bAttached);
                    if (!tResolved && !incomplete)
                    {
                        return UnsupportedTargets();
                    }
                    if (tResolved)
                    {
                        target_directory = *tResolved;
                    }
                }
                else if (tName == "no-target-directory" && !bAttached)
                {
                    no_target_directory = true;
                }
                else if (tName == "parents" && tCommand == KnownPathCommand::Copy && !bAttached)
                {
                    parents = true;
                }
                else if (tListed(tName, {"suffix", "sparse", "no-preserve"}))
                {
                    if (tCommand == KnownPathCommand::Move && tName != "suffix")
                    {
                        return UnsupportedTargets();
                    }
                    if (!tValue(tAttachedText, bAttached) && !incomplete)
                    {
                        return UnsupportedTargets();
                    }
                }
                else if (tListed(tName, {"backup", "update", "context"}))
                {
                }
                else if (tCommand == KnownPathCommand::Copy && tListed(tName, {"preserve", "reflink"}))
                {
                }
                else if (bAttached || !tListed(tName, {"force", "interactive", "no-clobber", "verbose"}))
                {
                    if (tCommand != KnownPathCommand::Copy || bAttached ||
                        !tListed(tName,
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
                    {
                        return UnsupportedTargets();
                    }
                }
            }
        }
        else
        {
            for (std::size_t nOffset = 1; nOffset < tWord.text.size(); ++nOffset)
            {
                const char chOption = tWord.text[nOffset];
                bool takes_value = false, path_value = false;
                if (tCommand == KnownPathCommand::Cat)
                {
                    if (std::string_view("AbenstuvET").find(chOption) == std::string_view::npos)
                    {
                        return UnsupportedTargets();
                    }
                }
                else if (tCommand == KnownPathCommand::Mkdir)
                {
                    if (chOption == 'p')
                    {
                        parents = true;
                    }
                    else if (chOption == 'm')
                    {
                        takes_value = true;
                    }
                    else if (chOption != 'v' && chOption != 'Z')
                    {
                        return UnsupportedTargets();
                    }
                }
                else if (tCommand == KnownPathCommand::Touch)
                {
                    if (chOption == 'c')
                    {
                        no_create = true;
                    }
                    else if (chOption == 'r')
                    {
                        takes_value = path_value = true;
                    }
                    else if (chOption == 'd' || chOption == 't')
                    {
                        takes_value = true;
                    }
                    else if (std::string_view("amh").find(chOption) == std::string_view::npos)
                    {
                        return UnsupportedTargets();
                    }
                }
                else if (chOption == 't')
                {
                    takes_value = path_value = true;
                }
                else if (chOption == 'T')
                {
                    no_target_directory = true;
                }
                else if (chOption == 'S')
                {
                    takes_value = true;
                }
                else
                {
                    const auto tAllowed = tCommand == KnownPathCommand::Copy ? std::string_view("abdfHilLnPprRsuvxZ")
                                                                             : std::string_view("bfinuvZ");
                    if (tAllowed.find(chOption) == tAllowed.npos)
                    {
                        return UnsupportedTargets();
                    }
                }
                if (takes_value)
                {
                    const bool bAttached = nOffset + 1 < tWord.text.size();
                    auto tResolved = tValue(bAttached ? tWord.text.substr(nOffset + 1) : std::string_view{}, bAttached);
                    if (!tResolved && !incomplete)
                    {
                        return UnsupportedTargets();
                    }
                    if (tResolved && path_value)
                    {
                        if (tCommand == KnownPathCommand::Touch)
                        {
                            reference = *tResolved;
                        }
                        else
                        {
                            target_directory = *tResolved;
                        }
                    }
                    break;
                }
            }
        }
        if (incomplete)
        {
            break;
        }
    }
    if (informational)
    {
        return arTargets;
    }
    const auto tAdd = [&](LiteralArgument tWord, CompletionPathKind tKind, CompletionPathRequirement tRequirement)
    {
        if (arTargets.size() == kMaximumCompletionPathTargets)
        {
            return false;
        }
        const bool bRelative = tWord.text.front() != '/' && !(tWord.m_bExpandHome && tWord.text.front() == '~');
        auto tPath = Resolve(tWord.text, tDirectory, sHome, tWord.m_bExpandHome).value_or(std::string{});
        const auto tLeaf = Basename(tWord.text);
        if (tLeaf == "." || tLeaf == ".." || tWord.text == "/")
        {
            tKind = CompletionPathKind::Directory;
            tRequirement = CompletionPathRequirement::Existing;
        }
        else if (tWord.text.ends_with('/') && tCommand != KnownPathCommand::Mkdir)
        {
            tKind = CompletionPathKind::Directory;
            tRequirement = CompletionPathRequirement::Existing;
        }
        arTargets.push_back({tKind, std::move(tPath), bRelative, tRequirement});
        return true;
    };
    if (reference && !tAdd(*reference, CompletionPathKind::FileArgument, CompletionPathRequirement::Existing))
    {
        return UnsupportedTargets();
    }
    if (tCommand == KnownPathCommand::Copy || tCommand == KnownPathCommand::Move)
    {
        if (no_target_directory && (target_directory || arOperands.size() > 2 || parents))
        {
            return UnsupportedTargets();
        }
        if (target_directory)
        {
            for (const auto tSource : arOperands)
            {
                if (!tAdd(tSource, CompletionPathKind::FileArgument, CompletionPathRequirement::Existing))
                {
                    return UnsupportedTargets();
                }
            }
            if (!tAdd(*target_directory, CompletionPathKind::Directory, CompletionPathRequirement::Existing))
            {
                return UnsupportedTargets();
            }
        }
        else
        {
            for (std::size_t nI = 0; nI < arOperands.size(); ++nI)
            {
                const bool bDestination = nI + 1 == arOperands.size() && arOperands.size() > 1;
                const bool bDirectoryDestination = bDestination && (arOperands.size() > 2 || parents);
                if (!tAdd(arOperands[nI],
                          bDirectoryDestination ? CompletionPathKind::Directory : CompletionPathKind::FileArgument,
                          bDestination && !bDirectoryDestination ? CompletionPathRequirement::ParentDirectory
                                                                 : CompletionPathRequirement::Existing))
                {
                    return UnsupportedTargets();
                }
            }
        }
    }
    else
    {
        for (const auto tOperand : arOperands)
        {
            const auto tRequirement =
                tCommand == KnownPathCommand::Mkdir ? (parents ? CompletionPathRequirement::ExistingAncestor
                                                               : CompletionPathRequirement::ParentDirectory)
                : tCommand == KnownPathCommand::Touch && !no_create ? CompletionPathRequirement::ParentDirectory
                                                                    : CompletionPathRequirement::Existing;
            if (!tAdd(tOperand,
                      tCommand == KnownPathCommand::Mkdir ? CompletionPathKind::Directory
                                                          : CompletionPathKind::FileArgument,
                      tRequirement))
            {
                return UnsupportedTargets();
            }
        }
    }
    return arTargets;
}

} // namespace

CompletionPathCandidate AnalyzeCompletionPathCandidate(std::string_view sCommand,
                                                       const WorkingDirectorySnapshot &tDirectory,
                                                       std::string_view sVerifiedHome,
                                                       bool bKnownPathArgument)
{
    TLiteralWords tWords;
    ParseWords(sCommand, tWords);
    return AnalyzeParsedPathCandidate(tWords, tDirectory, sVerifiedHome, bKnownPathArgument);
}

std::vector<CompletionPathCandidate> AnalyzeCompletionPathTargets(std::string_view sCommand,
                                                                  const WorkingDirectorySnapshot &tDirectory,
                                                                  std::string_view sVerifiedHome,
                                                                  bool bKnownPathArgument)
{
    TLiteralWords tWords;
    ParseWords(sCommand, tWords, true);
    if (!tWords.m_bValid || !tWords.m_nCount || tWords.m_arWords[0].empty())
    {
        return UnsupportedTargets();
    }
    if (auto tKnown = AnalyzeKnownCommandTargets(tWords, tDirectory, sVerifiedHome, bKnownPathArgument))
    {
        return std::move(*tKnown);
    }
    auto tPrimary = AnalyzeParsedPathCandidate(tWords, tDirectory, sVerifiedHome, false);
    if (tPrimary.kind == CompletionPathKind::Unsupported || tPrimary.kind == CompletionPathKind::Directory)
    {
        return {std::move(tPrimary)};
    }
    std::vector<CompletionPathCandidate> arTargets;
    arTargets.reserve(2);
    if (tPrimary.kind == CompletionPathKind::Executable)
    {
        arTargets.push_back(std::move(tPrimary));
    }
    if (tWords.m_nCount > 1)
    {
        const auto tIndex = tWords.Last();
        const auto &tLast = tWords.m_arWords[tIndex];
        const bool bExplicitPath = tLast.starts_with('/') || tLast.starts_with("./") || tLast.starts_with("../") ||
                                   (tWords.m_arExpandHome[tIndex] && tLast.starts_with("~/"));
        if (bKnownPathArgument || bExplicitPath)
        {
            auto tParameter = AnalyzeParsedPathCandidate(tWords, tDirectory, sVerifiedHome, true);
            if (tParameter.kind == CompletionPathKind::Unsupported)
            {
                return {std::move(tParameter)};
            }
            if (tParameter.kind == CompletionPathKind::FileArgument)
            {
                arTargets.push_back(std::move(tParameter));
            }
        }
    }
    return arTargets;
}

// 功能二：每标签的工作目录状态机。提示符/OSC7/简单 cd 是线索，不借用文件浏览器路径。
WorkingDirectoryTracker::~WorkingDirectoryTracker()
{
    Reset();
}

const WorkingDirectorySnapshot &WorkingDirectoryTracker::snapshot() const noexcept
{
    return m_tCurrent;
}

void WorkingDirectoryTracker::Set(std::string sPath, WorkingDirectoryConfidence tConfidence)
{
    if (sPath == m_tCurrent.path && tConfidence == m_tCurrent.confidence)
    {
        return;
    }
    Wipe(m_tCurrent.path);
    m_tCurrent.path = std::move(sPath);
    m_tCurrent.confidence = tConfidence;
    ++m_tCurrent.revision;
}

void WorkingDirectoryTracker::SetSymbolic(std::string sPath)
{
    if (sPath == m_sSymbolicPath)
    {
        return;
    }
    Wipe(m_sSymbolicPath);
    m_sSymbolicPath = std::move(sPath);
    ++m_tCurrent.revision;
}

void WorkingDirectoryTracker::RevokeHomeContext() noexcept
{
    if (m_tCurrent.home_context_trusted)
    {
        m_tCurrent.home_context_trusted = false;
        ++m_tCurrent.revision;
    }
    Wipe(m_sPreviousPath);
    Wipe(m_sSymbolicPath);
    Wipe(m_sPreviousSymbolicPath);
}

void WorkingDirectoryTracker::SetVerifiedHomeDirectory(std::string_view sHome)
{
    auto tLogical = LogicalPath(sHome);
    if (!tLogical)
    {
        return;
    }
    if (*tLogical == m_sHome)
    {
        return;
    }
    Wipe(m_sHome);
    m_sHome = std::move(*tLogical);
    // 元数据连接可能在初次提示符之后才建立。只重放当前提示符，不重演命令。
    if (m_tCurrent.home_context_trusted && !m_sSymbolicPath.empty())
    {
        auto tPath = Resolve(m_sSymbolicPath, m_tCurrent, m_sHome, true);
        if (tPath)
        {
            if (auto tNormalized = LogicalPath(*tPath))
            {
                Set(std::move(*tNormalized), WorkingDirectoryConfidence::Inferred);
            }
        }
    }
}

bool WorkingDirectoryTracker::ObserveReportedDirectory(std::string_view sPath)
{
    if (!IsValidReportedWorkingDirectory(sPath))
    {
        return false;
    }
    while (sPath.size() > 1 && sPath.back() == '/')
    {
        sPath.remove_suffix(1);
    }
    if (!m_bReportedFresh)
    {
        m_tReportOrigin = m_tCurrent;
    }
    if (m_tCurrent.path != sPath)
    {
        Wipe(m_sPreviousPath);
        Wipe(m_sPreviousSymbolicPath);
    }
    SetSymbolic({}); // 后续SFTP home迟到不能改写已经上报的完整目录。
    Set(std::string(sPath), WorkingDirectoryConfidence::Reported);
    m_bReportedFresh = true;
    return true;
}

void WorkingDirectoryTracker::ObservePrompt(std::string_view sPromptDirectory,
                                            std::optional<std::string_view> sSubmittedCommand)
{
    if (sPromptDirectory.empty() || !ValidText(sPromptDirectory))
    {
        Invalidate();
        return;
    }
    TLiteralWords tWords;
    if (sSubmittedCommand)
    {
        ParseWords(*sSubmittedCommand, tWords);
    }
    const auto tChange = sSubmittedCommand ? ClassifyDirectoryChange(tWords) : TDirectoryChange{};
    if (tChange.m_bUnknownHomeContext)
    {
        RevokeHomeContext();
    }
    if (m_bReportedFresh)
    {
        // 报告可能位于命令输出与新prompt之间，不能再从已经更新的cwd重演一次cd。
        // 只有后来的完整绝对prompt可覆盖矛盾报告；basename/~简写不覆盖完整报告。
        if (sPromptDirectory.front() == '/')
        {
            if (auto tExplicitPath = LogicalPath(sPromptDirectory); tExplicitPath && *tExplicitPath != m_tCurrent.path)
            {
                Set(std::move(*tExplicitPath), WorkingDirectoryConfidence::Explicit);
            }
        }
        if (sSubmittedCommand && m_tReportOrigin.usable() && m_tReportOrigin.path != m_tCurrent.path)
        {
            if (tWords.m_bValid && tWords.m_nCount && tWords.m_arWords[0] == "cd" &&
                AnalyzeParsedPathCandidate(tWords, m_tReportOrigin, m_sHome, false).kind ==
                    CompletionPathKind::Directory)
            {
                Wipe(m_sPreviousPath);
                m_sPreviousPath = m_tReportOrigin.path;
            }
        }
        Wipe(m_tReportOrigin.path);
        m_bReportedFresh = false;
        Wipe(m_sPromptDirectory);
        m_sPromptDirectory.assign(sPromptDirectory);
        return;
    }
    const auto tPrevious = m_tCurrent;
    const auto tOldSymbolic = m_sSymbolicPath;
    std::optional<std::string> sExpected;
    std::optional<std::string> sSymbolicExpected;
    bool bIsCd = false;
    bool bInvalidate = tChange.m_bUnknownDirectory;
    if (sSubmittedCommand)
    {
        if (tWords.m_bValid && tWords.m_nCount && tWords.m_arWords[0] == "cd")
        {
            bIsCd = true;
            if (tWords.m_nCount == 2 && tWords.m_arWords[1] == "-")
            {
                if (!m_sPreviousPath.empty())
                {
                    sExpected = m_sPreviousPath;
                }
            }
            else
            {
                auto tCandidate = AnalyzeCompletionPathCandidate(*sSubmittedCommand, m_tCurrent, m_sHome);
                if (tCandidate.kind == CompletionPathKind::Directory && !tCandidate.path.empty())
                {
                    sExpected = LogicalPath(tCandidate.path);
                }
            }
            if (m_tCurrent.home_context_trusted)
            {
                sSymbolicExpected = SymbolicCdTarget(tWords, m_sSymbolicPath, m_sPreviousSymbolicPath);
            }
            if (!sExpected && !sSymbolicExpected)
            {
                bInvalidate = true;
            }
        }
    }
    if (bInvalidate)
    {
        Invalidate();
    }
    if (!bInvalidate && !bIsCd && m_tCurrent.confidence == WorkingDirectoryConfidence::Reported &&
        sPromptDirectory == m_sPromptDirectory)
    {
        return; // 同一简写prompt下的普通命令不会把声明目录降回SFTP home猜测。
    }
    // 普通命令/下一次~prompt不能重新授权旧home；完整cwd只证明当前位置，不证明HOME。
    auto tPromptSymbolic =
        !bInvalidate && m_tCurrent.home_context_trusted ? SymbolicPath(sPromptDirectory) : std::optional<std::string>{};
    if (tPromptSymbolic)
    {
        SetSymbolic(*tPromptSymbolic);
    }
    // 完整路径优先于命令推测：cd 失败仍可能回到原目录，不能把输入当成功证明。
    auto tDirect = sPromptDirectory.front() == '/' ? LogicalPath(sPromptDirectory)
                   : tPromptSymbolic               ? Resolve(*tPromptSymbolic, m_tCurrent, m_sHome, true)
                                                   : std::optional<std::string>{};
    if (tDirect)
    {
        if (sPromptDirectory.front() == '/')
        {
            SetSymbolic({});
        }
        auto tNormalized = LogicalPath(*tDirect);
        if (tNormalized)
        {
            Set(std::move(*tNormalized),
                sPromptDirectory.front() == '/' ? WorkingDirectoryConfidence::Explicit
                                                : WorkingDirectoryConfidence::Inferred);
        }
    }
    else if (tPromptSymbolic)
    {
        Set({}, WorkingDirectoryConfidence::Unknown);
    }
    else if (bIsCd && (sExpected || sSymbolicExpected) && !bInvalidate)
    {
        const auto tPriorName = m_tCurrent.usable()        ? Basename(m_tCurrent.path)
                                : !m_sSymbolicPath.empty() ? Basename(m_sSymbolicPath)
                                                           : std::string_view(m_sPromptDirectory);
        const auto tTargetName = Basename(sExpected ? *sExpected : *sSymbolicExpected);
        const bool bSameTarget =
            sExpected ? m_tCurrent.usable() && *sExpected == m_tCurrent.path : *sSymbolicExpected == m_sSymbolicPath;
        if (tTargetName == sPromptDirectory && (tPriorName != sPromptDirectory || bSameTarget))
        {
            if (sExpected)
            {
                Set(std::move(*sExpected), WorkingDirectoryConfidence::Inferred);
            }
            else
            {
                Set({}, WorkingDirectoryConfidence::Unknown);
            }
            SetSymbolic(sSymbolicExpected.value_or(std::string{}));
        }
        else if (tPriorName != sPromptDirectory || tTargetName == sPromptDirectory)
        {
            // 同末级名无法证明 cd 成功；仍是原目录且目标名不同则保留，覆盖普通失败。
            Invalidate();
        }
    }
    else if ((!m_tCurrent.usable() || sPromptDirectory != m_sPromptDirectory ||
              Basename(m_tCurrent.path) != sPromptDirectory) &&
             (m_sSymbolicPath.empty() || sPromptDirectory != m_sPromptDirectory ||
              Basename(m_sSymbolicPath) != sPromptDirectory))
    {
        Invalidate();
    }
    const bool bHaveDestination = m_tCurrent.usable() || !m_sSymbolicPath.empty();
    if (bIsCd && tPrevious.usable() && bHaveDestination && tPrevious.path != m_tCurrent.path)
    {
        Wipe(m_sPreviousPath);
        m_sPreviousPath = tPrevious.path;
    }
    if (bIsCd && !tOldSymbolic.empty() && bHaveDestination && tOldSymbolic != m_sSymbolicPath)
    {
        Wipe(m_sPreviousSymbolicPath);
        m_sPreviousSymbolicPath = tOldSymbolic;
    }
    Wipe(m_sPromptDirectory);
    m_sPromptDirectory.assign(sPromptDirectory);
}

void WorkingDirectoryTracker::NotifySubmission() noexcept
{
    m_bReportedFresh = false;
    Wipe(m_tReportOrigin.path);
    ++m_tCurrent.revision;
}

void WorkingDirectoryTracker::Invalidate() noexcept
{
    Wipe(m_tCurrent.path);
    m_tCurrent.confidence = WorkingDirectoryConfidence::Unknown;
    Wipe(m_sPreviousPath);
    Wipe(m_sSymbolicPath);
    Wipe(m_sPreviousSymbolicPath);
    Wipe(m_tReportOrigin.path);
    m_bReportedFresh = false;
    ++m_tCurrent.revision;
}

void WorkingDirectoryTracker::Reset() noexcept
{
    Invalidate();
    Wipe(m_sHome);
    Wipe(m_sPromptDirectory);
    m_tCurrent.home_context_trusted = true;
}

void WorkingDirectoryTracker::ClearDirectoryContext() noexcept
{
    const bool bHomeContextTrusted = m_tCurrent.home_context_trusted;
    Reset();
    m_tCurrent.home_context_trusted = bHomeContextTrusted;
}

} // namespace SLink::terminal
