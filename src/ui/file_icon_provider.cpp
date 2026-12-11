// Windows Shell 系统图标查询与缓存实现，为本地路径、快捷方式和远端扩展名提供统一图标。
#include "ui/file_icon_provider.hpp"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <shellapi.h>
#include <shlobj_core.h>
#include <string>
#include <unordered_map>

namespace SLink::ui::file_icons
{
namespace
{

constexpr std::size_t nKMaximumCachedFileExtensions = 256;
constexpr std::size_t nKMaximumCachedPaths = 512;

std::unordered_map<std::wstring, int> &ExtensionCache()
{
    static std::unordered_map<std::wstring, int> arCache;
    return arCache;
}

std::unordered_map<std::wstring, int> &PathCache()
{
    static std::unordered_map<std::wstring, int> arCache;
    return arCache;
}

} // namespace

const SystemFileIcons &SharedSystemFileIcons()
{
    static const SystemFileIcons tIcons = []
    {
        SystemFileIcons tResult;
        SHFILEINFOW tShellInfo{};
        tResult.image_list = reinterpret_cast<HIMAGELIST>(
            SHGetFileInfoW(L"folder",
                           FILE_ATTRIBUTE_DIRECTORY,
                           &tShellInfo,
                           sizeof(tShellInfo),
                           SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES));
        tResult.folder = tShellInfo.iIcon;

        SHSTOCKICONINFO tStockFile{sizeof(tStockFile)};
        if (SUCCEEDED(SHGetStockIconInfo(SIID_DOCNOASSOC, SHGSI_SYSICONINDEX | SHGSI_SMALLICON, &tStockFile)))
        {
            tResult.file = tStockFile.iSysImageIndex;
        }
        else
        {
            tShellInfo = {};
            SHGetFileInfoW(L".file",
                           FILE_ATTRIBUTE_NORMAL,
                           &tShellInfo,
                           sizeof(tShellInfo),
                           SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
            tResult.file = tShellInfo.iIcon;
        }
        return tResult;
    }();
    return tIcons;
}

int IconForFileName(const std::wstring_view sName)
{
    const SystemFileIcons &tIcons = SharedSystemFileIcons();
    std::wstring sExtension = std::filesystem::path(sName).extension().wstring();
    std::transform(sExtension.begin(),
                   sExtension.end(),
                   sExtension.begin(),
                   [](const wchar_t chValue)
                   {
                       return static_cast<wchar_t>(std::towlower(chValue));
                   });
    if (sExtension.empty())
    {
        return tIcons.file;
    }

    auto &tCache = ExtensionCache();
    if (const auto tFound = tCache.find(sExtension); tFound != tCache.end())
    {
        return tFound->second;
    }
    if (tCache.size() >= nKMaximumCachedFileExtensions)
    {
        return tIcons.file;
    }

    SHFILEINFOW tShellInfo{};
    const DWORD_PTR tResult = SHGetFileInfoW(sExtension.c_str(),
                                             FILE_ATTRIBUTE_NORMAL,
                                             &tShellInfo,
                                             sizeof(tShellInfo),
                                             SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    const int nIcon = tResult != 0 ? tShellInfo.iIcon : tIcons.file;
    tCache.emplace(std::move(sExtension), nIcon);
    return nIcon;
}

int IconForPath(const std::wstring_view sPath)
{
    const SystemFileIcons &tIcons = SharedSystemFileIcons();
    if (sPath.empty())
    {
        return tIcons.file;
    }

    // FileUri deliberately stores local paths with generic '/' separators.
    // The Windows shell icon resolver does not resolve real .lnk files when
    // given that form (it returns no system-image-list index), so convert at
    // the Shell API boundary while keeping the application URI unchanged.
    auto tNativePath = std::filesystem::path(sPath).make_preferred().wstring();
    std::wstring sKey(tNativePath);
    std::ranges::transform(sKey,
                           sKey.begin(),
                           [](const wchar_t chValue)
                           {
                               return static_cast<wchar_t>(std::towlower(chValue));
                           });
    auto &tCache = PathCache();
    if (const auto tFound = tCache.find(sKey); tFound != tCache.end())
    {
        return tFound->second;
    }

    SHFILEINFOW tShellInfo{};
    const DWORD_PTR tResult = SHGetFileInfoW(tNativePath.c_str(),
                                             0,
                                             &tShellInfo,
                                             sizeof(tShellInfo),
                                             SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_ADDOVERLAYS);
    const int nIcon = tResult != 0 ? tShellInfo.iIcon : tIcons.file;
    if (tCache.size() < nKMaximumCachedPaths)
    {
        tCache.emplace(std::move(sKey), nIcon);
    }
    return nIcon;
}

} // namespace SLink::ui::file_icons
