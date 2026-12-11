// Unix/Windows SFTP 初始目录规范化实现，包含远端 Windows Desktop 候选路径生成。
#include "app/remote_initial_directory.hpp"

#include <algorithm>
#include <cctype>

namespace SLink::app
{
namespace
{

std::string Slashes(std::string_view sValue)
{
    std::string sResult(sValue);
    std::replace(sResult.begin(), sResult.end(), '\\', '/');
    return sResult;
}

std::string Join(std::string_view sBase, std::string_view sChild)
{
    std::string sResult = Slashes(sBase);
    std::string sSuffix = Slashes(sChild);
    while (!sSuffix.empty() && sSuffix.front() == '/')
    {
        sSuffix.erase(sSuffix.begin());
    }
    if (!sResult.empty() && sResult.back() != '/')
    {
        sResult.push_back('/');
    }
    sResult += sSuffix;
    return sResult;
}

bool HasDrivePrefix(std::string_view sPath) noexcept
{
    if (!sPath.empty() && sPath.front() == '/')
    {
        sPath.remove_prefix(1);
    }
    return sPath.size() >= 2 && std::isalpha(static_cast<unsigned char>(sPath[0])) != 0 && sPath[1] == ':';
}

} // namespace

bool IsWindowsSftpPath(const std::string_view sPath) noexcept
{
    return HasDrivePrefix(sPath);
}

std::string ResolveConfiguredInitialPath(const std::string_view sHome, const std::string_view sConfigured)
{
    std::string sPath = Slashes(sConfigured);
    if (sPath.empty() || sPath == "~")
    {
        return Slashes(sHome);
    }
    // 仅展开明确的主目录前缀；不交给远端 Shell，避免环境展开和命令解释副作用。
    if (sPath.starts_with("~/"))
    {
        return Join(sHome, std::string_view(sPath).substr(2));
    }
    if (sPath.front() == '/' || HasDrivePrefix(sPath))
    {
        return sPath;
    }
    return Join(sHome, sPath);
}

std::vector<std::string> WindowsDesktopCandidates(const std::string_view sHome)
{
    // 这里只给出按优先级排列的候选；是否存在及能否访问由文件会话逐项校验。
    // “桌面”以 UTF-8 字节写出，避免源文件编译字符集改变远端路径。
    return {
        Join(sHome, "Desktop"),
        Join(sHome, "OneDrive/Desktop"),
        Join(sHome, "\xE6\xA1\x8C\xE9\x9D\xA2"),
        Join(sHome, "OneDrive/\xE6\xA1\x8C\xE9\x9D\xA2"),
    };
}

} // namespace SLink::app
