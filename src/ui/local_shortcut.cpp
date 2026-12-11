// .lnk 显示名、Shell Link 目标解析和“此电脑”虚拟入口识别实现。
#include "ui/local_shortcut.hpp"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cwctype>
#include <filesystem>
#include <shlobj_core.h>
#include <shobjidl_core.h>
#include <wrl/client.h>

namespace SLink::ui::local_shortcut
{
namespace
{

bool IsThisPcShellTarget(std::wstring_view sText)
{
    std::wstring sNormalized(sText);
    std::ranges::transform(sNormalized,
                           sNormalized.begin(),
                           [](const wchar_t chCharacter)
                           {
                               return static_cast<wchar_t>(std::towlower(chCharacter));
                           });
    return sNormalized.find(L"20d04fe0-3aea-1069-a2d8-08002b30309d") != std::wstring::npos ||
           sNormalized.find(L"shell:mycomputerfolder") != std::wstring::npos ||
           sNormalized.find(L"mycomputerfolder") != std::wstring::npos || sNormalized == L"此电脑" ||
           sNormalized == L"计算机" || sNormalized == L"this pc" || sNormalized == L"computer";
}

} // namespace

bool IsShortcutName(const std::wstring_view sName)
{
    return sName.size() > 4 && _wcsicmp(std::wstring(sName.substr(sName.size() - 4)).c_str(), L".lnk") == 0;
}

std::wstring DisplayName(const std::wstring_view sName)
{
    return IsShortcutName(sName) ? std::wstring(sName.substr(0, sName.size() - 4)) : std::wstring(sName);
}

Target Resolve(const std::wstring &sShortcutPath)
{
    if (!IsShortcutName(sShortcutPath))
    {
        return {};
    }

    const auto tNativeShortcutPath = std::filesystem::path(sShortcutPath).make_preferred().wstring();

    Microsoft::WRL::ComPtr<IShellLinkW> tLink;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(tLink.GetAddressOf()))))
    {
        return {};
    }
    Microsoft::WRL::ComPtr<IPersistFile> tPersistentFile;
    if (FAILED(tLink.As(&tPersistentFile)) || FAILED(tPersistentFile->Load(tNativeShortcutPath.c_str(), STGM_READ)))
    {
        return {};
    }

    // explorer.exe 的“此电脑”快捷方式可能把虚拟目标放在参数中，先识别该情形。
    std::array<wchar_t, 32768> arArguments{};
    if (SUCCEEDED(tLink->GetArguments(arArguments.data(), static_cast<int>(arArguments.size()))) &&
        IsThisPcShellTarget(arArguments.data()))
    {
        return {TargetKind::this_pc, {}};
    }

    std::array<wchar_t, 32768> arTargetPath{};
    WIN32_FIND_DATAW tTargetData{};
    if (SUCCEEDED(tLink->GetPath(arTargetPath.data(), static_cast<int>(arTargetPath.size()), &tTargetData, 0)) &&
        arTargetPath.front() != L'\0')
    {
        if (IsThisPcShellTarget(arTargetPath.data()))
        {
            return {TargetKind::this_pc, {}};
        }
        const DWORD nAttributes = GetFileAttributesW(arTargetPath.data());
        if (nAttributes != INVALID_FILE_ATTRIBUTES)
        {
            return {(nAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? TargetKind::directory : TargetKind::file,
                    std::filesystem::path(arTargetPath.data()).lexically_normal().generic_wstring()};
        }
    }

    // Shell 虚拟项未必有磁盘路径；最后尝试 PIDL，系统分配的对象均用 CoTaskMemFree 归还。
    PIDLIST_ABSOLUTE tTargetId = nullptr;
    if (SUCCEEDED(tLink->GetIDList(&tTargetId)) && tTargetId)
    {
        PWSTR tParsingName = nullptr;
        const HRESULT tNameResult = SHGetNameFromIDList(tTargetId, SIGDN_DESKTOPABSOLUTEPARSING, &tParsingName);
        CoTaskMemFree(tTargetId);
        if (SUCCEEDED(tNameResult) && tParsingName)
        {
            const bool bIsThisPc = IsThisPcShellTarget(tParsingName);
            CoTaskMemFree(tParsingName);
            if (bIsThisPc)
            {
                return {TargetKind::this_pc, {}};
            }
        }
        else if (tParsingName)
        {
            CoTaskMemFree(tParsingName);
        }
    }
    return {};
}

} // namespace SLink::ui::local_shortcut
