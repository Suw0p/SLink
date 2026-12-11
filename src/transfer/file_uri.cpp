// FileUri 解析、规范化、父子路径运算和稳定序列化实现；本地与 SFTP 路径在这里统一
// 处理分隔符，避免各业务模块自行拼接 URI。
#include "transfer/file_uri.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <vector>

namespace SLink::transfer
{
namespace
{

int HexValue(const char chValue)
{
    if (chValue >= '0' && chValue <= '9')
    {
        return chValue - '0';
    }
    if (chValue >= 'a' && chValue <= 'f')
    {
        return chValue - 'a' + 10;
    }
    if (chValue >= 'A' && chValue <= 'F')
    {
        return chValue - 'A' + 10;
    }
    return -1;
}

std::string PercentDecode(std::string_view sInput)
{
    std::string sResult;
    sResult.reserve(sInput.size());
    for (std::size_t nIndex = 0; nIndex < sInput.size(); ++nIndex)
    {
        if (sInput[nIndex] != '%')
        {
            sResult += sInput[nIndex];
            continue;
        }
        if (nIndex + 2 >= sInput.size())
        {
            throw std::invalid_argument("Incomplete percent escape in file URI");
        }
        const auto tHigh = HexValue(sInput[nIndex + 1]);
        const auto tLow = HexValue(sInput[nIndex + 2]);
        if (tHigh < 0 || tLow < 0)
        {
            throw std::invalid_argument("Invalid percent escape in file URI");
        }
        sResult += static_cast<char>((tHigh << 4) | tLow);
        nIndex += 2;
    }
    return sResult;
}

std::string PercentEncode(std::string_view sInput)
{
    constexpr char chHex[] = "0123456789ABCDEF";
    std::string sResult;
    for (const unsigned char nValue : sInput)
    {
        if (std::isalnum(nValue) || nValue == '/' || nValue == ':' || nValue == '-' || nValue == '_' || nValue == '.' ||
            nValue == '~')
        {
            sResult += static_cast<char>(nValue);
        }
        else
        {
            sResult += '%';
            sResult += chHex[nValue >> 4];
            sResult += chHex[nValue & 0x0f];
        }
    }
    return sResult;
}

std::string NormalizePath(std::string_view sInput, const bool bLocal)
{
    std::string sText(sInput);
    std::replace(sText.begin(), sText.end(), '\\', '/');
    const bool bUnc = bLocal && sText.starts_with("//");

    std::string sDrive;
    std::size_t nBegin = 0;
    if (bLocal && sText.size() >= 2 && std::isalpha(static_cast<unsigned char>(sText[0])) && sText[1] == ':')
    {
        sDrive.assign(sText.begin(), sText.begin() + 2);
        sDrive[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(sDrive[0])));
        nBegin = 2;
    }

    const bool bAbsolute = nBegin < sText.size() && sText[nBegin] == '/';
    while (nBegin < sText.size() && sText[nBegin] == '/')
    {
        ++nBegin;
    }

    std::vector<std::string> arComponents;
    while (nBegin <= sText.size())
    {
        const auto tEnd = sText.find('/', nBegin);
        const auto tPart = sText.substr(nBegin, tEnd == std::string::npos ? std::string::npos : tEnd - nBegin);
        if (!tPart.empty() && tPart != ".")
        {
            if (tPart == "..")
            {
                if (arComponents.size() > (bUnc ? 2U : 0U) && arComponents.back() != "..")
                {
                    arComponents.pop_back();
                }
                else if (!bAbsolute)
                {
                    arComponents.emplace_back(tPart);
                }
            }
            else
            {
                arComponents.emplace_back(tPart);
            }
        }
        if (tEnd == std::string::npos)
        {
            break;
        }
        nBegin = tEnd + 1;
    }

    std::string sResult = bUnc ? "//" : sDrive;
    if (!bUnc && (bAbsolute || !sDrive.empty() || !bLocal))
    {
        sResult += '/';
    }
    for (std::size_t nI = 0; nI < arComponents.size(); ++nI)
    {
        if (!sResult.empty() && sResult.back() != '/')
        {
            sResult += '/';
        }
        sResult += arComponents[nI];
    }
    if (sResult.empty())
    {
        sResult = "/";
    }
    return sResult;
}

void ValidateAuthority(std::string_view sAuthority)
{
    if (sAuthority.empty())
    {
        throw std::invalid_argument("An sftp URI requires a server id");
    }
    if (sAuthority.find_first_of("/\\?#") != std::string_view::npos)
    {
        throw std::invalid_argument("Invalid character in sftp server id");
    }
}

} // namespace

void ValidateFileName(std::string_view sName, const bool bWindowsTarget)
{
    if (sName.empty() || sName == "." || sName == ".." || sName.find_first_of("/\\") != std::string_view::npos ||
        sName.find('\0') != sName.npos)
    {
        throw std::invalid_argument("Directory entry is not a single safe file name");
    }
    if (!bWindowsTarget)
    {
        return;
    }
    if (sName.back() == '.' || sName.back() == ' ' || sName.find_first_of("<>:\"|?*") != sName.npos ||
        std::ranges::any_of(sName,
                            [](const unsigned char nC)
                            {
                                return nC < 32;
                            }))
    {
        throw std::invalid_argument("File name is not supported by Windows");
    }
    std::string sBase(sName.substr(0, sName.find('.')));
    while (!sBase.empty() && (sBase.back() == ' ' || sBase.back() == '.'))
    {
        sBase.pop_back();
    }
    std::ranges::transform(sBase,
                           sBase.begin(),
                           [](const unsigned char nC)
                           {
                               return static_cast<char>(std::toupper(nC));
                           });
    const bool bPort = sBase.starts_with("COM") || sBase.starts_with("LPT");
    if (sBase == "CON" || sBase == "PRN" || sBase == "AUX" || sBase == "NUL" ||
        (bPort && ((sBase.size() == 4 && sBase[3] >= '1' && sBase[3] <= '9') || sBase.substr(3) == "\xC2\xB9" ||
                   sBase.substr(3) == "\xC2\xB2" || sBase.substr(3) == "\xC2\xB3")))
    {
        throw std::invalid_argument("Reserved Windows file name");
    }
}

FileUri::FileUri(FileScheme tScheme, std::string sAuthority, std::string sPath)
    : m_tScheme(tScheme), m_sAuthority(std::move(sAuthority)),
      m_sPath(NormalizePath(sPath, tScheme == FileScheme::Local))
{
    if (sPath.find('\0') != std::string::npos)
    {
        throw std::invalid_argument("File path contains a NUL byte");
    }
    if (m_tScheme == FileScheme::Local)
    {
        if (!m_sAuthority.empty())
        {
            throw std::invalid_argument("A local URI cannot have an authority");
        }
    }
    else
    {
        ValidateAuthority(m_sAuthority);
        if (m_sPath.empty() || m_sPath.front() != '/')
        {
            m_sPath.insert(m_sPath.begin(), '/');
        }
    }
}

FileUri FileUri::parse(std::string_view sValue)
{
    constexpr std::string_view sLocalPrefix = "local://";
    constexpr std::string_view sSftpPrefix = "sftp://";
    if (sValue.starts_with(sLocalPrefix))
    {
        auto tPath = sValue.substr(sLocalPrefix.size());
        // local:///E:/dir maps to E:/dir. local:/// maps to the local root.
        if (tPath.size() >= 3 && tPath[0] == '/' && std::isalpha(static_cast<unsigned char>(tPath[1])) &&
            tPath[2] == ':')
        {
            tPath.remove_prefix(1);
        }
        return local(PercentDecode(tPath));
    }
    if (sValue.starts_with(sSftpPrefix))
    {
        auto tRest = sValue.substr(sSftpPrefix.size());
        const auto tSlash = tRest.find('/');
        if (tSlash == std::string_view::npos)
        {
            return sftp(tRest, "/");
        }
        return sftp(tRest.substr(0, tSlash), PercentDecode(tRest.substr(tSlash)));
    }
    throw std::invalid_argument("Unsupported file URI scheme");
}

FileUri FileUri::local(std::string_view sPath)
{
    return FileUri(FileScheme::Local, {}, std::string(sPath));
}

FileUri FileUri::sftp(std::string_view sServerId, std::string_view sPath)
{
    return FileUri(FileScheme::Sftp, std::string(sServerId), std::string(sPath));
}

FileUri FileUri::parent() const
{
    // UNC 的共享根不能退成当前盘符根，也不能通过 .. 越过共享边界。
    if (is_local() && m_sPath.starts_with("//"))
    {
        const auto tShare = m_sPath.find('/', 2);
        if (tShare == std::string::npos || m_sPath.find('/', tShare + 1) == std::string::npos)
        {
            return *this;
        }
    }
    if (m_sPath == "/" || (m_sPath.size() == 3 && m_sPath[1] == ':' && m_sPath[2] == '/'))
    {
        return *this;
    }
    const auto tSlash = m_sPath.find_last_of('/');
    if (tSlash == std::string::npos)
    {
        return with_path("/");
    }
    if (tSlash == 0)
    {
        return with_path("/");
    }
    if (tSlash == 2 && m_sPath[1] == ':')
    {
        return with_path(m_sPath.substr(0, 3));
    }
    return with_path(m_sPath.substr(0, tSlash));
}

FileUri FileUri::joined(std::string_view sChild) const
{
    if (sChild.empty())
    {
        return *this;
    }
    std::string sNext = m_sPath;
    if (sNext.empty() || sNext.back() != '/')
    {
        sNext += '/';
    }
    sNext.append(sChild);
    return with_path(sNext);
}

FileUri FileUri::with_path(std::string_view sPath) const
{
    return FileUri(m_tScheme, m_sAuthority, std::string(sPath));
}

std::string FileUri::filename() const
{
    if (is_local() && m_sPath.starts_with("//") && parent() == *this)
    {
        return {};
    }
    if (m_sPath == "/")
    {
        return {};
    }
    auto tEnd = m_sPath.size();
    while (tEnd > 1 && m_sPath[tEnd - 1] == '/')
    {
        --tEnd;
    }
    const auto tSlash = m_sPath.rfind('/', tEnd - 1);
    return m_sPath.substr(tSlash == std::string::npos ? 0 : tSlash + 1,
                          tEnd - (tSlash == std::string::npos ? 0 : tSlash + 1));
}

std::string FileUri::to_string() const
{
    if (is_sftp())
    {
        return "sftp://" + m_sAuthority + PercentEncode(m_sPath);
    }
    if (m_sPath.size() >= 2 && m_sPath[1] == ':')
    {
        return "local:///" + PercentEncode(m_sPath);
    }
    return "local://" + PercentEncode(m_sPath);
}

} // namespace SLink::transfer
