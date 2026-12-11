#include "ui/transfer_file_rows.hpp"

#include "ui/local_shortcut.hpp"
#include "ui/win32_ui_internal.hpp"

#include <windows.h>
#include <algorithm>
#include <array>
#include <cwchar>
#include <exception>

namespace SLink::ui::detail
{
namespace
{

bool NameLess(const TransferFileRow &tLeft, const TransferFileRow &tRight)
{
    const int nInsensitive = _wcsicmp(tLeft.name.c_str(), tRight.name.c_str());
    return nInsensitive != 0 ? nInsensitive < 0 : tLeft.name < tRight.name;
}

} // namespace

FileMutationSummary
RunFileMutationBatch(transfer::IFileEndpoint &tEndpoint,
                     const std::vector<transfer::FileUri> &arUris,
                     const std::function<void(transfer::IFileEndpoint &, const transfer::FileUri &)> &tOperation,
                     const std::function<bool()> &bCancelled,
                     const std::function<void(const FileMutationSummary &)> &tProgress)
{
    FileMutationSummary tSummary;
    for (const auto &tUri : arUris)
    {
        if (bCancelled && bCancelled())
        {
            tSummary.cancelled = true;
            break;
        }
        try
        {
            tOperation(tEndpoint, tUri);
            ++tSummary.succeeded;
        }
        catch (const std::exception &tError)
        {
            ++tSummary.failed;
            if (tSummary.first_error.empty())
            {
                tSummary.first_error = FromUtf8(tUri.filename()) + L"：" + FromUtf8(tError.what());
            }
        }
        catch (...)
        {
            ++tSummary.failed;
            if (tSummary.first_error.empty())
            {
                tSummary.first_error = FromUtf8(tUri.filename()) + L"：未知错误";
            }
        }
        if (tSummary.first_error.size() > 512)
        {
            tSummary.first_error.resize(512);
        }
        if (tProgress)
        {
            try
            {
                tProgress(tSummary);
            }
            catch (...)
            {
                // 观察者失败不能改变已经完成的文件操作结果。
            }
        }
    }
    return tSummary;
}

std::wstring FromUtf8(const std::string_view sInput)
{
    if (sInput.empty())
    {
        return {};
    }
    const int length =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sInput.data(), static_cast<int>(sInput.size()), nullptr, 0);
    if (length <= 0)
    {
        return std::wstring(sInput.begin(), sInput.end());
    }
    std::wstring sResult(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, sInput.data(), static_cast<int>(sInput.size()), sResult.data(), length);
    return sResult;
}

std::wstring FileTimeText(const std::chrono::system_clock::time_point &tValue)
{
    if (tValue == std::chrono::system_clock::time_point{})
    {
        return L"—";
    }
    const std::time_t tTimestamp = std::chrono::system_clock::to_time_t(tValue);
    std::tm tLocal{};
    if (localtime_s(&tLocal, &tTimestamp) != 0)
    {
        return L"—";
    }
    wchar_t chBuffer[32]{};
    if (wcsftime(chBuffer, std::size(chBuffer), L"%Y-%m-%d %H:%M", &tLocal) == 0)
    {
        return L"—";
    }
    return chBuffer;
}

std::wstring PermissionsText(const std::uint32_t nPermissions)
{
    if (nPermissions == 0)
    {
        return L"—";
    }
    const std::uint32_t nMode = nPermissions & 0777U;
    std::wstring sText(9, L'-');
    static constexpr std::array<wchar_t, 3> arSymbols{L'r', L'w', L'x'};
    for (std::size_t nIndex = 0; nIndex < sText.size(); ++nIndex)
    {
        const std::uint32_t nBit = 1U << (8U - static_cast<unsigned>(nIndex));
        if ((nMode & nBit) != 0)
        {
            sText[nIndex] = arSymbols[nIndex % arSymbols.size()];
        }
    }
    return sText;
}

std::vector<TransferFileRow> PrepareDirectoryRows(const transfer::FileUri &tLocation,
                                                  std::vector<transfer::DirectoryEntry> arEntries,
                                                  const bool bShowHidden)
{
    std::vector<TransferFileRow> arRows;
    arRows.reserve(std::min<std::size_t>(100000, arEntries.size()) + 1);
    if (tLocation.parent() != tLocation)
    {
        TransferFileRow tParent;
        tParent.name = L"..";
        tParent.status = L"上级目录";
        tParent.directory = true;
        tParent.uri = tLocation.parent();
        arRows.push_back(std::move(tParent));
    }
    for (auto &tEntry : arEntries)
    {
        if (!bShowHidden && transfer::IsHiddenDirectoryEntry(tEntry))
        {
            continue;
        }
        // 行快照有独立显示上限，避免巨大目录一次占满 UI 内存；不限制传输任务扫描。
        if (arRows.size() >= 100000)
        {
            break;
        }
        TransferFileRow tRow;
        tRow.name = FromUtf8(tEntry.name);
        tRow.uri = std::move(tEntry.uri);
        tRow.local_shortcut = tLocation.is_local() && local_shortcut::IsShortcutName(tRow.name);
        tRow.directory = tEntry.stat.kind == transfer::FileKind::Directory;
        switch (tEntry.stat.kind)
        {
        case transfer::FileKind::Directory:
            tRow.status = L"文件夹";
            break;
        case transfer::FileKind::Regular:
            tRow.status = tRow.local_shortcut ? L"快捷方式" : L"文件";
            break;
        case transfer::FileKind::Symlink:
            tRow.status = L"符号链接";
            break;
        case transfer::FileKind::Other:
            tRow.status = L"其他";
            break;
        }
        if (!tRow.directory)
        {
            tRow.size = FormatFileSize(tEntry.stat.size);
        }
        tRow.modified = FileTimeText(tEntry.stat.modified);
        tRow.modified_time = tEntry.stat.modified;
        tRow.permission_bits = tEntry.stat.permissions & 0777U;
        tRow.permissions = PermissionsText(tEntry.stat.permissions);
        tRow.owner = FromUtf8(tEntry.stat.owner);
        arRows.push_back(std::move(tRow));
    }
    // 上级目录是导航入口，不参与普通文件排序，始终固定在首行。
    const std::size_t nSortBegin = !arRows.empty() && arRows.front().name == L".." ? 1 : 0;
    std::stable_sort(arRows.begin() + static_cast<std::ptrdiff_t>(nSortBegin),
                     arRows.end(),
                     [](const TransferFileRow &tLeft, const TransferFileRow &tRight)
                     {
                         if (tLeft.directory != tRight.directory)
                         {
                             return tLeft.directory > tRight.directory;
                         }
                         return _wcsicmp(tLeft.name.c_str(), tRight.name.c_str()) < 0;
                     });
    return arRows;
}

bool SameFileRows(const std::vector<TransferFileRow> &arLeft, const std::vector<TransferFileRow> &arRight)
{
    if (arLeft.size() != arRight.size())
    {
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < arLeft.size(); ++nIndex)
    {
        const auto &tA = arLeft[nIndex];
        const auto &tB = arRight[nIndex];
        if (tA.name != tB.name || tA.status != tB.status || tA.size != tB.size || tA.modified != tB.modified ||
            tA.permissions != tB.permissions || tA.owner != tB.owner || tA.modified_time != tB.modified_time ||
            tA.uri != tB.uri || tA.permission_bits != tB.permission_bits || tA.directory != tB.directory ||
            tA.local_shortcut != tB.local_shortcut || tA.transferable != tB.transferable)
        {
            return false;
        }
    }
    return true;
}

void SortFileRows(std::vector<TransferFileRow> &arRows, const std::size_t nColumn, const bool bAscending)
{
    const std::size_t nSortBegin = !arRows.empty() && arRows.front().name == L".." ? 1 : 0;
    std::stable_sort(arRows.begin() + static_cast<std::ptrdiff_t>(nSortBegin),
                     arRows.end(),
                     [nColumn, bAscending](const TransferFileRow &tLeft, const TransferFileRow &tRight)
                     {
                         // 文件夹始终在前；名称和修改时间的次序由表头控制。
                         if (tLeft.directory != tRight.directory)
                         {
                             return tLeft.directory > tRight.directory;
                         }
                         bool bLess = false;
                         bool bGreater = false;
                         if (nColumn == 3 && tLeft.modified_time != tRight.modified_time)
                         {
                             bLess = tLeft.modified_time < tRight.modified_time;
                             bGreater = tLeft.modified_time > tRight.modified_time;
                         }
                         else
                         {
                             bLess = NameLess(tLeft, tRight);
                             bGreater = NameLess(tRight, tLeft);
                         }
                         return bAscending ? bLess : bGreater;
                     });
}

} // namespace SLink::ui::detail
