#include "core/logging.hpp"
// 文件传输页面实现：动态标签/左右分屏、虚拟目录表、拖放操作、上下文菜单、异步枚举、
// 冲突交互和可展开的传输队列详情。
#include "core/perf_trace.hpp"
#include "file_clipboard.hpp"
#include "ui/transfer_page.hpp"

#include "transfer/local_endpoint.hpp"
#include "ui/background_executor.hpp"
#include "ui/file_icon_provider.hpp"
#include "ui/file_operation_dialogs.hpp"
#include "ui/local_shortcut.hpp"
#include "ui/retained_ui.hpp"
#include "ui/shell_file_drag.hpp"
#include "ui/table_control.hpp"
#include "ui/transfer_conflict_dialog.hpp"
#include "ui/transfer_file_rows.hpp"
#include "ui/transfer_page_surface.hpp"
#include "ui/transfer_pane_history.hpp"
#include "ui/transfer_queue_model.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <numeric>
#include <shellapi.h>
#include <shlobj_core.h>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <windowsx.h>

#pragma comment(lib, "Shell32.lib")

namespace SLink::ui
{
namespace
{

#ifndef WM_DPICHANGED_AFTERPARENT
#define WM_DPICHANGED_AFTERPARENT 0x02E3
#endif

constexpr wchar_t chKTransferPageClass[] = L"SLink.TransferPage";
constexpr wchar_t chKTransferPaneClass[] = L"SLink.TransferPane";
constexpr wchar_t chKTransferPathFrameClass[] = L"SLink.TransferPathFrame";
constexpr wchar_t chKResizeGuideClass[] = L"SLink.TransferResizeGuide";

constexpr int nKQueueListId = 3101;
constexpr int nKQueuePauseId = 3102;
constexpr int nKQueueResumeId = 3103;
constexpr int nKQueueCancelId = 3104;
constexpr int nKQueueRetryId = 3105;
constexpr int nKQueueClearId = 3114;
constexpr int nKConcurrencyEditId = 3117;
constexpr int nKResizeGuideId = 3118;
constexpr int nKInlineNameEditId = 3119;
constexpr COLORREF tKResizeGuideTransparentColor = RGB(1, 2, 3);
constexpr int nKPaneListBaseId = 3200;
constexpr int nKPaneHiddenBaseId = 3300;
constexpr int nKPaneTabBaseId = detail::kTransferPaneTabBaseId;
constexpr int nKPaneTabCloseBaseId = detail::kTransferPaneTabCloseBaseId;

constexpr UINT_PTR tKQueueTimerId = 1;
constexpr UINT_PTR tKLayoutTimerId = 2;
constexpr UINT_PTR tKTabMotionTimerId = 3;
constexpr UINT_PTR tKDetailCacheTimerId = 4;
constexpr ULONGLONG tKDetailCacheReuseMs = 2000;
constexpr std::size_t nKIdleDetailCacheBytes = 8U * 1024U * 1024U;
constexpr UINT nKLayoutIntervalMs = 16;
constexpr ULONGLONG tKTabMotionDurationMs = 120;
constexpr UINT nKDirectoryResultMessage = WM_APP + 120;
constexpr UINT nKClosePaneMessage = WM_APP + 121;
constexpr UINT nKRefreshPaneMessage = WM_APP + 122;
constexpr UINT nKMutationResultMessage = WM_APP + 123;
constexpr UINT nKCommitInlineEditMessage = WM_APP + 124;
constexpr UINT nKQueueChangedMessage = WM_APP + 125;
constexpr std::size_t nKMaximumPendingMutations = 32;
constexpr UINT nKContextRefresh = 4201;
constexpr UINT nKContextCopy = 4202;
constexpr UINT nKContextPaste = 4203;
constexpr UINT nKContextRemoteEdit = 4204;
constexpr UINT nKContextCut = 4205;
constexpr UINT nKContextDelete = 4206;
constexpr UINT nKContextRename = 4207;
constexpr UINT nKContextPermissions = 4208;
constexpr UINT nKContextCreateFile = 4209;
constexpr UINT nKContextCreateDirectory = 4210;
constexpr UINT nKContextTransferBase = 4300;
constexpr UINT nKContextMoveBase = 4400;
constexpr UINT nKQueueContextPause = 4601;
constexpr UINT nKQueueContextResume = 4602;
constexpr UINT nKQueueContextCancel = 4603;
constexpr UINT nKQueueContextRetry = 4604;
constexpr UINT nKQueueContextClear = 4605;

bool ClientAnimationsEnabled() noexcept
{
    BOOL bEnabled = TRUE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &bEnabled, 0) == FALSE || bEnabled != FALSE;
}

enum class SplitDropZone
{
    none,
    left,
    right,
    center,
};

LRESULT CALLBACK ResizeGuideWindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    if (nMessage == WM_ERASEBKGND)
    {
        return 1;
    }
    if (nMessage == WM_PAINT)
    {
        PAINTSTRUCT tPaint{};
        const HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tRect{};
        GetClientRect(hWindow, &tRect);
        const HBRUSH hTransparent = CreateSolidBrush(tKResizeGuideTransparentColor);
        FillRect(hDc, &tRect, hTransparent);
        DeleteObject(hTransparent);
        const HBRUSH hDash = CreateSolidBrush(detail::kMutedTextColor);
        const bool bVertical = (tRect.right - tRect.left) <= (tRect.bottom - tRect.top);
        const int nDashSize = std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
        const int nStep = nDashSize + std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
        if (bVertical)
        {
            for (int nY = tRect.top; nY < tRect.bottom; nY += nStep)
            {
                RECT tMark{tRect.left, nY, tRect.right, std::min<LONG>(nY + nDashSize, tRect.bottom)};
                FillRect(hDc, &tMark, hDash);
            }
        }
        else
        {
            for (int nX = tRect.left; nX < tRect.right; nX += nStep)
            {
                RECT tMark{nX, tRect.top, std::min<LONG>(nX + nDashSize, tRect.right), tRect.bottom};
                FillRect(hDc, &tMark, hDash);
            }
        }
        DeleteObject(hDash);
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

bool RegisterResizeGuideClass(HINSTANCE instance)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.lpfnWndProc = &ResizeGuideWindowProc;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_SIZEWE);
    tWc.lpszClassName = chKResizeGuideClass;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

using detail::FromUtf8;
using detail::PermissionsText;

std::string ToUtf8(const std::wstring_view sInput)
{
    if (sInput.empty())
    {
        return {};
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, sInput.data(), static_cast<int>(sInput.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
    {
        std::string sFallback;
        sFallback.reserve(sInput.size());
        for (const wchar_t chValue : sInput)
        {
            sFallback.push_back(chValue >= 0 && chValue <= 0x7f ? static_cast<char>(chValue) : '?');
        }
        return sFallback;
    }
    std::string sResult(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        sInput.data(),
                        static_cast<int>(sInput.size()),
                        sResult.data(),
                        length,
                        nullptr,
                        nullptr);
    return sResult;
}

std::wstring ExceptionText(const std::exception &tError)
{
    const char *pText = tError.what();
    return pText ? FromUtf8(pText) : L"未知错误";
}

void ApplyPermissions(transfer::IFileEndpoint &tEndpoint,
                      const transfer::FileUri &tRoot,
                      const std::uint32_t nPermissions,
                      const bool bRecursive)
{
    if (!bRecursive)
    {
        tEndpoint.set_permissions(tRoot, nPermissions);
        return;
    }

    std::vector<transfer::FileUri> arPending{tRoot};
    std::vector<transfer::FileUri> arOrdered;
    std::unordered_set<std::string> arVisited;
    while (!arPending.empty())
    {
        transfer::FileUri tCurrent = std::move(arPending.back());
        arPending.pop_back();
        if (!arVisited.insert(tCurrent.to_string()).second)
        {
            continue;
        }
        const transfer::FileStat tStat = tEndpoint.stat(tCurrent);
        arOrdered.push_back(tCurrent);
        if (tStat.kind != transfer::FileKind::Directory)
        {
            continue;
        }
        for (auto &tEntry : tEndpoint.list(tCurrent))
        {
            if (tEntry.name == "." || tEntry.name == "..")
            {
                continue;
            }
            arPending.push_back(std::move(tEntry.uri));
        }
    }

    // Apply directory permissions after their children. Removing execute/read
    // bits from a directory must not prevent the remaining traversal.
    for (auto tItem = arOrdered.rbegin(); tItem != arOrdered.rend(); ++tItem)
    {
        tEndpoint.set_permissions(*tItem, nPermissions);
    }
}

std::wstring PathText(const transfer::FileUri &tUri)
{
    if (tUri.is_local() && tUri.path() == "/")
    {
        return L"此电脑";
    }
    return FromUtf8(tUri.path());
}

transfer::FileUri DesktopLocation()
{
    PWSTR tDesktop = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &tDesktop)) && tDesktop && *tDesktop)
    {
        const std::wstring sPath(tDesktop);
        CoTaskMemFree(tDesktop);
        return transfer::FileUri::local(ToUtf8(sPath));
    }
    if (tDesktop)
    {
        CoTaskMemFree(tDesktop);
    }
    return transfer::FileUri::local("/");
}

std::wstring TransferStateText(const transfer::TransferState tState)
{
    switch (tState)
    {
    case transfer::TransferState::Queued:
        return L"等待";
    case transfer::TransferState::Running:
        return L"传输中";
    case transfer::TransferState::Paused:
        return L"已暂停";
    case transfer::TransferState::Completed:
        return L"已完成";
    case transfer::TransferState::Failed:
        return L"失败";
    case transfer::TransferState::Cancelled:
        return L"已取消";
    }
    return L"未知";
}

std::wstring PercentageText(const std::uint64_t nTransferred, const std::uint64_t nTotal)
{
    if (nTotal == 0)
    {
        return L"0%";
    }
    return std::to_wstring(std::min<std::uint64_t>(100, nTransferred * 100 / nTotal)) + L"%";
}

std::wstring TransferredSizeText(const std::uint64_t nTransferred, const std::uint64_t nTotal)
{
    if (nTotal == 0)
    {
        return nTransferred == 0 ? L"—" : detail::FormatFileSize(nTransferred);
    }
    return detail::FormatFileSize(nTransferred) + L" / " + detail::FormatFileSize(nTotal);
}

std::string SafeServerId(const std::wstring_view sDisplayName)
{
    std::string sResult = ToUtf8(sDisplayName);
    if (sResult.empty())
    {
        sResult = "remote";
    }
    std::replace_if(
        sResult.begin(),
        sResult.end(),
        [](const char chValue)
        {
            return chValue == '/' || chValue == '\\' || chValue == '?' || chValue == '#';
        },
        '_');
    return sResult;
}

ATOM RegisterPageClass(HINSTANCE instance, WNDPROC tProc)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.style = CS_HREDRAW | CS_VREDRAW;
    tWc.lpfnWndProc = tProc;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWc.hbrBackground = CreateSolidBrush(detail::kWindowColor);
    tWc.lpszClassName = chKTransferPageClass;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom ? tAtom : static_cast<ATOM>(GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
}

LRESULT CALLBACK PaneWindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    switch (nMessage)
    {
    case WM_COMMAND:
    case WM_NOTIFY:
    case WM_DRAWITEM:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
        return SendMessageW(GetParent(hWindow), nMessage, nWparam, nLparam);
    case WM_ERASEBKGND:
        detail::PaintDarkControl(hWindow, reinterpret_cast<HDC>(nWparam));
        return 1;
    default:
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
}

bool RegisterPaneClass(HINSTANCE instance)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.style = CS_HREDRAW | CS_VREDRAW;
    tWc.lpfnWndProc = &PaneWindowProc;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWc.hbrBackground = CreateSolidBrush(detail::kPanelColor);
    tWc.lpszClassName = chKTransferPaneClass;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

LRESULT CALLBACK PathFrameWindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    switch (nMessage)
    {
    case WM_COMMAND:
    case WM_NOTIFY:
        return SendMessageW(GetParent(hWindow), nMessage, nWparam, nLparam);
    case WM_CTLCOLOREDIT:
    {
        const HDC hDc = reinterpret_cast<HDC>(nWparam);
        SetTextColor(hDc, detail::kTextColor);
        SetBkColor(hDc, detail::kPanelAltColor);
        return reinterpret_cast<LRESULT>(detail::PanelAltThemeBrush());
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT tPaint{};
        const HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tRect{};
        GetClientRect(hWindow, &tRect);
        const UINT nDpi = detail::WindowDpi(hWindow);
        const int nDiameter = detail::ScaleForDpi(7, nDpi);
        const HBRUSH hFill = CreateSolidBrush(detail::kPanelAltColor);
        const HPEN hBorder = CreatePen(PS_SOLID, std::max(1, detail::ScaleForDpi(1, nDpi)), detail::kBorderColor);
        const HGDIOBJ hOldBrush = SelectObject(hDc, hFill);
        const HGDIOBJ hOldPen = SelectObject(hDc, hBorder);
        RoundRect(hDc, tRect.left, tRect.top, tRect.right, tRect.bottom, nDiameter, nDiameter);
        SelectObject(hDc, hOldPen);
        SelectObject(hDc, hOldBrush);
        DeleteObject(hBorder);
        DeleteObject(hFill);
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    default:
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
}

bool RegisterPathFrameClass(HINSTANCE instance)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.style = CS_HREDRAW | CS_VREDRAW;
    tWc.lpfnWndProc = &PathFrameWindowProc;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
    tWc.hbrBackground = nullptr;
    tWc.lpszClassName = chKTransferPathFrameClass;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

} // namespace

namespace detail
{
namespace
{
struct TFileClipboardScope final
{
    const TFileClipboardApi &m_tApi;
    bool m_bOpened{};
    TFileClipboardScope(HWND hOwner, const TFileClipboardApi &tValue)
        : m_tApi(tValue), m_bOpened(m_tApi.m_tOpen(hOwner) != FALSE)
    {
    }
    TFileClipboardScope(const TFileClipboardScope &) = delete;
    TFileClipboardScope &operator=(const TFileClipboardScope &) = delete;
    ~TFileClipboardScope()
    {
        if (m_bOpened)
        {
            m_tApi.m_tClose();
        }
    }
};
struct TFileClipboardMemory final
{
    const TFileClipboardApi &m_tApi;
    HGLOBAL m_hHandle{};
    TFileClipboardMemory(const TFileClipboardApi &tValue, HGLOBAL hMemory) : m_tApi(tValue), m_hHandle(hMemory)
    {
    }
    TFileClipboardMemory(const TFileClipboardMemory &) = delete;
    TFileClipboardMemory &operator=(const TFileClipboardMemory &) = delete;
    ~TFileClipboardMemory()
    {
        if (m_hHandle)
        {
            m_tApi.m_tFree(m_hHandle);
        }
    }
};
struct TFileClipboardLock final
{
    const TFileClipboardApi &m_tApi;
    HGLOBAL m_hHandle;
    void *data;
    TFileClipboardLock(HGLOBAL hValue, const TFileClipboardApi &tFunctions)
        : m_tApi(tFunctions), m_hHandle(hValue), data(m_tApi.m_tLock(m_hHandle))
    {
    }
    TFileClipboardLock(const TFileClipboardLock &) = delete;
    TFileClipboardLock &operator=(const TFileClipboardLock &) = delete;
    ~TFileClipboardLock()
    {
        if (data)
        {
            m_tApi.m_tUnlock(m_hHandle);
        }
    }
};
} // namespace

bool CopyFilePathsToClipboard(HWND hOwner,
                              std::span<const std::wstring> arPaths,
                              const TFileClipboardApi &tApi) noexcept
{
    try
    {
        if (arPaths.empty())
        {
            return false;
        }
        std::size_t nCharacters = 1;
        constexpr auto tMaximum = ((std::numeric_limits<SIZE_T>::max)() - sizeof(DROPFILES)) / sizeof(wchar_t);
        for (const auto &tPath : arPaths)
        {
            if (nCharacters >= tMaximum || tPath.size() > tMaximum - nCharacters - 1)
            {
                return false;
            }
            nCharacters += tPath.size() + 1;
        }
        // 先准备完整数据再打开剪贴板，分配/解码失败不清空原有内容。
        TFileClipboardMemory tMemory{tApi, tApi.m_tAllocate(GHND, sizeof(DROPFILES) + nCharacters * sizeof(wchar_t))};
        if (!tMemory.m_hHandle)
        {
            return false;
        }
        {
            TFileClipboardLock tLocked(tMemory.m_hHandle, tApi);
            if (!tLocked.data)
            {
                return false;
            }
            auto *pDrop = static_cast<DROPFILES *>(tLocked.data);
            pDrop->pFiles = sizeof(DROPFILES);
            pDrop->fWide = TRUE;
            auto *pOutput = reinterpret_cast<wchar_t *>(static_cast<std::byte *>(tLocked.data) + sizeof(DROPFILES));
            for (const auto &tPath : arPaths)
            {
                pOutput = std::copy(tPath.begin(), tPath.end(), pOutput);
                *pOutput++ = L'\0';
            }
            *pOutput = L'\0';
        }
        TFileClipboardScope tClipboard(hOwner, tApi);
        if (!tClipboard.m_bOpened || !tApi.m_tEmpty() || !tApi.m_tSet(CF_HDROP, tMemory.m_hHandle))
        {
            return false;
        }
        tMemory.m_hHandle = nullptr; // 仅 SetClipboardData 成功后，所有权才归系统。
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::vector<transfer::FileUri> ReadClipboardFilePaths(HWND hOwner, const TFileClipboardApi &tApi)
{
    std::vector<transfer::FileUri> arResult;
    if (!tApi.m_tAvailable(CF_HDROP))
    {
        return arResult;
    }
    TFileClipboardScope tClipboard(hOwner, tApi);
    if (!tClipboard.m_bOpened)
    {
        return arResult;
    }
    const auto tDrop = static_cast<HDROP>(tApi.m_tGet(CF_HDROP));
    if (tDrop)
    {
        const UINT nCount = tApi.m_tQuery(tDrop, 0xFFFFFFFFU, nullptr, 0);
        for (UINT nIndex = 0; nIndex < nCount; ++nIndex)
        {
            const UINT length = tApi.m_tQuery(tDrop, nIndex, nullptr, 0);
            std::wstring sPath(static_cast<std::size_t>(length) + 1, L'\0');
            const UINT nCopied = tApi.m_tQuery(tDrop, nIndex, sPath.data(), length + 1);
            if (nCopied != length)
            {
                throw std::runtime_error("Clipboard file path changed while reading");
            }
            sPath.resize(length);
            arResult.push_back(transfer::FileUri::local(ToUtf8(sPath)));
        }
    }
    return arResult; // 转换/分配抛异常同样先 CloseClipboard；剪贴板数据本身不归此函数释放。
}
} // namespace detail

// 页面核心状态集中在一个 UI 线程对象中。Pane::load_generation 用于丢弃路径切换前
// 返回的过期异步枚举结果；AsyncLifetime 让析构等待已投递任务越过安全边界，避免
// 后台线程向已销毁 HWND 发送消息。目录行只保存快照，端点操作从不在绘制回调中执行。
struct TransferPage::Impl
{
    enum class ResizeMode
    {
        none,
        pane,
        queue,
    };

    enum class InlineEditMode
    {
        none,
        rename,
        create_file,
        create_directory,
    };

    using FileRow = detail::TransferFileRow;

    struct Pane
    {
        TransferPaneId m_tId{};
        bool m_bLocal{};
        bool m_bShowingThisPc{};
        bool m_bLoading{};
        ViewState m_tViewState;
        std::uint64_t m_nLoadGeneration{};
        // worker只能读取独立原子代次，不能触碰UI线程的Pane/rows。
        std::shared_ptr<std::atomic_uint64_t> m_pLoadEpoch{std::make_shared<std::atomic_uint64_t>(0)};
        // 导航不取消用户已确认的文件操作；仅重绑定、关闭或断线使剩余批次失效。
        std::shared_ptr<std::atomic_uint64_t> m_pMutationEpoch{std::make_shared<std::atomic_uint64_t>(0)};
        std::uint64_t NextLoadGeneration()
        {
            const auto tGeneration = ++m_nLoadGeneration;
            m_pLoadEpoch->store(tGeneration, std::memory_order_release);
            return tGeneration;
        }
        void InvalidateDirectoryLoad()
        {
            NextLoadGeneration();
            m_bLoading = false;
        }
        std::wstring m_sTitle;
        transfer::FileUri m_tLocation;
        std::shared_ptr<transfer::IFileEndpoint> m_pEndpoint;
        bool m_bEndpointDisabled{}; // 释放提交失败时仍保留引用，但不能继续用于浏览或文件操作。
        HWND m_hContainer{};
        HWND m_hTitleControl{};
        HWND m_hUpButton{};
        HWND m_hPathFrame{};
        HWND m_hPathControl{};
        HWND m_hHiddenCheckbox{};
        HWND m_hRefreshButton{};
        HWND m_hCloseButton{};
        HWND m_hList{};
        std::vector<FileRow> m_arRows;
        detail::TransferPaneHistory m_tHistory;
        bool m_bShowHidden{};
        std::size_t m_nSortColumn{};
        bool m_bSortAscending{true};
        std::array<int, 6> m_arColumnWidths{{-1, -1, -1, -1, -1, -1}};
        SIZE m_tPathFrameRegion{};
        SIZE m_tPathEditRegion{};
    };

    struct TabInsertionTarget
    {
        std::size_t m_nSlot{};
        unsigned m_nGroup{};
        float m_fX{};
        float m_fTop{};
        float m_fBottom{};
    };

    struct TMutationResult;
    struct DirectoryResult;
    struct TDirectoryDelivery
    {
        TransferPaneId m_tPaneId{};
        std::uint64_t m_nGeneration{};
        std::unique_ptr<DirectoryResult> m_pResult;
    };
    struct TAsyncLifetime
    {
        std::mutex mutex;
        detail::BackgroundActivity m_tActivity;
        bool m_bAlive{true};
        HWND m_hWindow{};
        bool m_bQueueVisible{};
        bool m_bQueueUpdatePending{};
        // 执行前占用结果槽，不能在文件已改动后才申请投递所需内存。
        std::array<std::shared_ptr<TMutationResult>, nKMaximumPendingMutations> m_arMutations;
        bool m_bMutationNotificationPending{};
        // UI发起枚举时预登记，每个Pane仅一槽；worker投递失败不丢失目录完成状态。
        std::vector<TDirectoryDelivery> m_arDirectories;
        bool m_bDirectoryNotificationPending{};
    };

    struct DirectoryResult
    {
        TransferPaneId m_tPaneId{};
        std::uint64_t m_nGeneration{};
        transfer::FileUri m_tLocation;
        std::vector<FileRow> m_arRows;
        std::wstring m_sError;
    };

    struct TMutationResult
    {
        std::uint64_t m_nBatchId{};
        TransferPaneId m_tPaneId{};
        std::uint64_t m_nBindingGeneration{};
        transfer::FileUri m_tLocation;
        detail::FileMutationSummary m_tSummary;
        std::wstring m_sSuccess;
        std::atomic_bool m_bReady{};
        std::size_t m_nTotal{};
        std::atomic_size_t m_nCompleted{};
        std::atomic_size_t m_tFailed{};
        std::atomic_bool m_bCancelRequested{};
        // 仅UI线程使用，普通提示不会清除批次身份；数值不变时也不抢回瞬态提示。
        std::size_t m_nShownCompleted{};
        std::size_t m_nShownFailed{};
        bool m_bShownCancelRequested{};
        bool m_bUnexpectedFailure{};
    };

    struct TQueueDetailCache
    {
        // TransferManager 提供增量 revision；页面合并变化而不是每 100ms 重建大目录树。
        std::uint64_t m_nRevision{};
        std::vector<transfer::TransferItemProgress> m_arItems;
        std::unordered_map<transfer::TransferItemId, std::size_t> m_arIndexes;
        ULONGLONG m_tIdleDeadline{};
        std::size_t m_nRetainedBytes{};
    };

    struct TQueueDetailUpdate
    {
        bool m_bTopologyChanged{};
        std::vector<transfer::TransferItemId> m_arChangedItems;
    };

    struct QueueSpeedSample
    {
        std::uint64_t m_nBytes{};
        double m_fBytesPerSecond{};
        std::chrono::steady_clock::time_point m_tSampledAt{};
    };

    using QueueRow = detail::TransferQueueRow;

    HINSTANCE m_hInstance{};
    HWND m_hHwnd{};
    detail::UiSurface m_tSurface;
    HWND m_hQueueList{};
    bool m_bQueueTimerPending{};
    ULONGLONG m_tQueueRefreshDeadline{};
    HWND m_hConcurrencyEdit{};
    HWND m_hInlineNameEdit{};
    HWND m_hResizeGuide{};
    HFONT m_hFont{};
    HFONT m_hFileNameFont{};
    HFONT m_hTitleFont{};
    HFONT m_hPathFont{};
    HIMAGELIST m_tFileIcons{};
    int m_nFolderIcon{};
    int m_nFileIcon{};
    std::vector<Pane> m_arPanes;
    std::vector<transfer::TransferJob> m_arQueueJobs;
    std::uint64_t m_nQueueJobsRevision{};
    std::unordered_map<transfer::TransferId, std::size_t> m_arQueueJobIndexes;
    std::unordered_set<transfer::TransferId> m_arQueueActiveJobs;
    std::vector<QueueRow> m_arQueueRows;
    std::unordered_map<transfer::TransferId, std::size_t> m_arQueueJobRows;
    std::unordered_map<transfer::TransferId, std::unordered_map<transfer::TransferItemId, std::size_t>>
        m_tQueueVisibleItemRows;
    std::unordered_map<transfer::TransferId, std::unordered_set<transfer::TransferItemId>> m_arQueueRunningVisibleItems;
    bool m_bQueueLayoutDirty{true};
    std::unordered_map<transfer::TransferId, TQueueDetailCache> m_arQueueDetails;
    std::unordered_set<transfer::TransferId> m_arExpandedQueueJobs;
    std::unordered_set<std::string> m_arExpandedQueueItems;
    std::unordered_set<transfer::TransferId> m_arObservedTerminalJobs;
    std::unordered_map<transfer::TransferId, QueueSpeedSample> m_arQueueJobSpeeds;
    std::unordered_map<transfer::TransferId, std::unordered_map<transfer::TransferItemId, QueueSpeedSample>>
        m_tQueueItemSpeeds;
    std::vector<transfer::FileUri> m_arClipboardUris;
    DWORD m_nClipboardSequence{};
    bool m_bClipboardMove{};
    std::vector<transfer::FileUri> m_arDragUris;
    std::vector<transfer::FileUri> m_arDragDirectoryUris;
    std::optional<transfer::FileUri> m_tDragTargetBase;
    std::optional<TransferPaneId> m_tDragTargetPaneId;
    int m_nDragTargetRow{-1};
    bool m_bDragDropAllowed{};
    std::vector<TransferServerOption> m_arServerOptions;
    TransferPaneId m_tNextId{2};
    TransferPaneId m_tActivePaneId{1};
    bool m_bShellDragActive{};
    ResizeMode m_tResizeMode{ResizeMode::none};
    std::size_t m_nResizeIndex{};
    POINT m_tResizeOrigin{};
    int m_nResizeQueueStart{};
    int m_nQueueHeightOverride{};
    int m_nQueueSplitterY{};
    int m_nResizePreviewPosition{-1};
    RECT m_tConcurrencyFrame{};
    SIZE m_tConcurrencyEditRegion{};
    std::vector<float> m_arPaneWeights;
    std::vector<float> m_arResizeStartWeights;
    std::vector<RECT> m_arPaneRects;
    std::vector<unsigned> m_arPaneGroups;
    std::array<std::size_t, 2> m_arGroupActive{0, 0};
    std::size_t m_nActivePaneIndex{};
    TransferPaneId m_tAnimatedTabId{};
    bool m_bTabMotionEnabled{ClientAnimationsEnabled()};
    bool m_bTabMotionActive{};
    ULONGLONG m_tTabMotionStart{};
    float m_fTabMotionProgress{1.0F};
    bool m_bSplitActive{};
    bool m_bTabDragArmed{};
    bool m_bTabDragging{};
    TransferPaneId m_tDraggedPaneId{};
    POINT m_tTabDragOrigin{};
    detail::TabDragVisual m_tTabDragVisual;
    std::array<int, 6> m_arDragSurfaceGeometry{};
    SplitDropZone m_tVisibleDropZone{SplitDropZone::none};
    std::optional<std::size_t> m_nVisibleDropPane;
    std::optional<TabInsertionTarget> m_tVisibleTabInsertion;
    SIZE m_tPendingLayoutSize{};
    bool m_bLayoutTimerPending{};
    int m_nConcurrencyValue{3};
    bool m_bUpdatingConcurrencyEdit{};
    DWORD m_nLastHistoryInputTick{};
    bool m_bLastHistoryInputForward{};
    bool m_bLastHistoryInputWasAppCommand{};
    bool m_bClosingInlineEdit{};
    InlineEditMode m_tInlineEditMode{InlineEditMode::none};
    TransferPaneId m_tInlineEditPaneId{};
    std::size_t m_nInlineEditRow{};
    transfer::FileUri m_tInlineEditSource;
    std::wstring m_sInlineEditOriginal;
    std::shared_ptr<transfer::TransferManager> m_pTransferManager;
    AsyncDirectoryList m_tAsyncDirectoryList;
    RemoteEditCallback m_tRemoteEditCallback;
    PaneClosedCallback m_tPaneClosedCallback;
    PaneNavigatedCallback m_tPaneNavigatedCallback;
    OpenRemoteSessionCallback m_tOpenRemoteSessionCallback;
    StatusCallback m_tStatusCallback;
    std::wstring m_sLastStatus;
    std::uint64_t m_nActiveMutationId{};
    std::uint64_t m_nNextMutationId{1};
    TransferPaneId m_tActiveMutationPane{};
    bool m_bDestroying{};
    PaneActionCallback m_tPaneActionCallback;
    std::shared_ptr<TAsyncLifetime> m_pAsyncLifetime{std::make_shared<TAsyncLifetime>()};
    detail::BackgroundExecutor m_tBackgroundExecutor;
    detail::ShellFileDrag m_tShellDrag;

    static LRESULT CALLBACK InlineNameEditSubclass(
        HWND hControl, UINT nMessage, WPARAM nWparam, LPARAM nLparam, UINT_PTR tSubclassId, DWORD_PTR tReference)
    {
        auto *pSelf = reinterpret_cast<Impl *>(tReference);
        if (!pSelf)
        {
            return DefSubclassProc(hControl, nMessage, nWparam, nLparam);
        }
        if (nMessage == WM_GETDLGCODE)
        {
            return DefSubclassProc(hControl, nMessage, nWparam, nLparam) | DLGC_WANTALLKEYS;
        }
        if (nMessage == WM_KEYDOWN)
        {
            if (nWparam == VK_RETURN)
            {
                pSelf->CommitInlineEdit();
                return 0;
            }
            if (nWparam == VK_ESCAPE)
            {
                pSelf->CancelInlineEdit();
                return 0;
            }
        }
        if (nMessage == WM_KILLFOCUS && !pSelf->m_bClosingInlineEdit)
        {
            // 默认窗口过程仍在处理焦点切换时不能销毁 EDIT。旧的同步提交不仅会
            // 形成重入，还可能让底层表格在用户选择文字前抢走焦点。
            PostMessageW(pSelf->m_hHwnd, nKCommitInlineEditMessage, reinterpret_cast<WPARAM>(hControl), 0);
        }
        if (nMessage == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hControl, &InlineNameEditSubclass, tSubclassId);
        }
        return DefSubclassProc(hControl, nMessage, nWparam, nLparam);
    }

    static LRESULT CALLBACK WindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        auto *pSelf = reinterpret_cast<Impl *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            const auto *pCreate = reinterpret_cast<CREATESTRUCTW *>(nLparam);
            pSelf = static_cast<Impl *>(pCreate->lpCreateParams);
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
            pSelf->m_hHwnd = hWindow;
            {
                std::scoped_lock tLock(pSelf->m_pAsyncLifetime->mutex);
                pSelf->m_pAsyncLifetime->m_bAlive = true;
                pSelf->m_pAsyncLifetime->m_hWindow = hWindow;
            }
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }

        switch (nMessage)
        {
        case WM_GETDLGCODE:
            if (pSelf->m_bTabDragArmed || pSelf->m_bTabDragging)
            {
                return DLGC_WANTALLKEYS;
            }
            break;
        case WM_KEYDOWN:
            if (pSelf->m_bTabDragArmed || pSelf->m_bTabDragging)
            {
                if (nWparam == VK_ESCAPE)
                {
                    pSelf->CancelTabDrag(true);
                }
                return 0;
            }
            break;
        case WM_CHAR:
        case WM_SYSCHAR:
            if (pSelf->m_bTabDragArmed || pSelf->m_bTabDragging)
            {
                return 0;
            }
            break;
        case WM_SIZE:
            pSelf->CancelInlineEdit();
            pSelf->ScheduleLayout(LOWORD(nLparam), HIWORD(nLparam));
            return 0;
        case WM_DPICHANGED_AFTERPARENT:
        {
            pSelf->CancelInlineEdit();
            pSelf->m_tSurface.DpiChanged();
            pSelf->CommitLayoutNow();
            return 0;
        }
        case WM_TIMER:
            if (nWparam == tKDetailCacheTimerId)
            {
                pSelf->PruneDetailCaches();
                return 0;
            }
            if (nWparam == tKQueueTimerId)
            {
                if (pSelf->m_bQueueTimerPending && GetTickCount64() >= pSelf->m_tQueueRefreshDeadline)
                {
                    pSelf->CancelQueueRefresh();
                    pSelf->RefreshQueue();
                }
                return 0;
            }
            if (nWparam == tKLayoutTimerId)
            {
                pSelf->CommitScheduledLayout();
                return 0;
            }
            if (nWparam == tKTabMotionTimerId)
            {
                pSelf->TickTabMotion();
                return 0;
            }
            break;
        case nKQueueChangedMessage:
        {
            pSelf->ScheduleQueueRefresh();
            return 0;
        }
        case WM_SETTINGCHANGE:
            pSelf->m_bTabMotionEnabled = ClientAnimationsEnabled();
            if (!pSelf->m_bTabMotionEnabled)
            {
                pSelf->m_bTabMotionActive = false;
                pSelf->m_fTabMotionProgress = 1.0F;
                KillTimer(hWindow, tKTabMotionTimerId);
                pSelf->UpdateTabAccent();
                pSelf->InvalidateTabStrip();
            }
            break;
        case WM_COMMAND:
            if (pSelf->OnCommand(LOWORD(nWparam), HIWORD(nWparam), reinterpret_cast<HWND>(nLparam)))
            {
                return 0;
            }
            break;
        case WM_NOTIFY:
            return pSelf->OnNotify(*reinterpret_cast<const NMHDR *>(nLparam), nLparam);
        case WM_MOUSEMOVE:
            if (pSelf->m_tResizeMode != ResizeMode::none)
            {
                pSelf->UpdateResize({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
                return 0;
            }
            pSelf->HandlePointerMove({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}, nWparam);
            return 0;
        case WM_MOUSELEAVE:
            pSelf->m_tSurface.PointerLeave();
            return 0;
        case WM_LBUTTONDOWN:
            if (pSelf->BeginResize({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                return 0;
            }
            if (pSelf->HandlePointerDown({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                return 0;
            }
            break;
        case WM_LBUTTONUP:
            if (pSelf->m_tResizeMode != ResizeMode::none)
            {
                pSelf->EndResize();
                return 0;
            }
            pSelf->HandlePointerUp({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            return 0;
        case WM_CANCELMODE:
            pSelf->CancelTabDrag(true);
            return 0;
        case WM_CAPTURECHANGED:
            if (pSelf->m_tResizeMode != ResizeMode::none)
            {
                ShowWindow(pSelf->m_hResizeGuide, SW_HIDE);
                if (pSelf->m_tResizeMode == ResizeMode::pane && pSelf->m_arResizeStartWeights.size() == 2)
                {
                    pSelf->m_arPaneWeights = pSelf->m_arResizeStartWeights;
                }
                else if (pSelf->m_tResizeMode == ResizeMode::queue)
                {
                    pSelf->m_nQueueHeightOverride = pSelf->m_nResizeQueueStart;
                }
            }
            pSelf->m_nResizePreviewPosition = -1;
            pSelf->m_tResizeMode = ResizeMode::none;
            pSelf->m_arResizeStartWeights.clear();
            pSelf->CancelTabDrag(true);
            pSelf->m_tSurface.CancelPointer();
            return 0;
        case WM_SETCURSOR:
            if (pSelf->SetResizeCursor())
            {
                return TRUE;
            }
            if (pSelf->m_bTabDragging)
            {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return TRUE;
            }
            if (pSelf->m_tSurface.hovered_id() != 0)
            {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case nKDirectoryResultMessage:
            pSelf->DrainDirectoryResults();
            return 0;
        case nKMutationResultMessage:
            pSelf->DrainMutationResults();
            return 0;
        case nKCommitInlineEditMessage:
            // 同时核对投递时的 HWND，避免旧编辑框的延迟失焦消息误关新编辑框。
            if (pSelf->m_hInlineNameEdit == reinterpret_cast<HWND>(nWparam) && GetFocus() != pSelf->m_hInlineNameEdit)
            {
                pSelf->CommitInlineEdit();
            }
            return 0;
        case nKClosePaneMessage:
            pSelf->RemovePane(static_cast<TransferPaneId>(nWparam));
            return 0;
        case nKRefreshPaneMessage:
            pSelf->RefreshPaneNow(static_cast<TransferPaneId>(nWparam));
            return 0;
        case WM_CTLCOLORSTATIC:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            SetTextColor(hDc, detail::kTextColor);
            SetBkColor(hDc, detail::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        }
        case WM_DRAWITEM:
        {
            const auto *pDraw = reinterpret_cast<const DRAWITEMSTRUCT *>(nLparam);
            if (pDraw && pDraw->CtlID == nKResizeGuideId && pDraw->hDC)
            {
                const HBRUSH hBackground = CreateSolidBrush(tKResizeGuideTransparentColor);
                FillRect(pDraw->hDC, &pDraw->rcItem, hBackground);
                DeleteObject(hBackground);
                const HBRUSH hDash = CreateSolidBrush(detail::kMutedTextColor);
                const bool bVertical =
                    (pDraw->rcItem.right - pDraw->rcItem.left) <= (pDraw->rcItem.bottom - pDraw->rcItem.top);
                const int nDashSize = std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
                const int nStep = nDashSize + std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
                if (bVertical)
                {
                    for (int nY = pDraw->rcItem.top; nY < pDraw->rcItem.bottom; nY += nStep)
                    {
                        RECT tMark{pDraw->rcItem.left,
                                   nY,
                                   pDraw->rcItem.right,
                                   std::min<LONG>(nY + nDashSize, pDraw->rcItem.bottom)};
                        FillRect(pDraw->hDC, &tMark, hDash);
                    }
                }
                else
                {
                    for (int nX = pDraw->rcItem.left; nX < pDraw->rcItem.right; nX += nStep)
                    {
                        RECT tMark{nX,
                                   pDraw->rcItem.top,
                                   std::min<LONG>(nX + nDashSize, pDraw->rcItem.right),
                                   pDraw->rcItem.bottom};
                        FillRect(pDraw->hDC, &tMark, hDash);
                    }
                }
                DeleteObject(hDash);
                return TRUE;
            }
            const bool bHiddenCheckbox =
                pDraw && std::ranges::any_of(pSelf->m_arPanes,
                                             [pDraw](const Pane &tPane)
                                             {
                                                 return tPane.m_hHiddenCheckbox == pDraw->hwndItem;
                                             });
            if (pDraw && detail::DrawSelfDrawnButton(*pDraw, false, bHiddenCheckbox))
            {
                return TRUE;
            }
            break;
        }
        case WM_CTLCOLOREDIT:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            SetTextColor(hDc, detail::kTextColor);
            const HWND hControl = reinterpret_cast<HWND>(nLparam);
            const COLORREF tBackground =
                hControl == pSelf->m_hConcurrencyEdit ? detail::kPanelAltColor : detail::kPanelColor;
            SetBkColor(hDc, tBackground);
            return reinterpret_cast<LRESULT>(hControl == pSelf->m_hConcurrencyEdit ? detail::PanelAltThemeBrush()
                                                                                   : detail::PanelThemeBrush());
        }
        case WM_CTLCOLORLISTBOX:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            SetTextColor(hDc, detail::kTextColor);
            SetBkColor(hDc, detail::kPanelAltColor);
            return reinterpret_cast<LRESULT>(detail::PanelAltThemeBrush());
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
        {
            const std::weak_ptr<TAsyncLifetime> lifetime = pSelf->m_pAsyncLifetime;
            pSelf->m_tSurface.Paint(detail::UiColor(detail::kWindowColor));
            pSelf->ScheduleQueueRefresh(); // PostMessage配额不足时，由更新区兜底唤醒。
            const auto tAlive = lifetime.lock();
            if (!tAlive)
            {
                return 0;
            }
            {
                std::scoped_lock tLock(tAlive->mutex);
                if (!tAlive->m_bAlive || !tAlive->m_hWindow)
                {
                    return 0;
                }
            }
            pSelf->DrainDirectoryResults();
            {
                std::scoped_lock tLock(tAlive->mutex);
                if (!tAlive->m_bAlive || !tAlive->m_hWindow)
                {
                    return 0;
                }
            }
            pSelf->DrainMutationResults();
            return 0;
        }
        case WM_NCDESTROY:
            pSelf->OnWindowDestroyed(hWindow);
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
            pSelf->m_hHwnd = nullptr;
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        default:
            break;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    static LRESULT CALLBACK ControlSubclassProc(
        HWND hControl, UINT nMessage, WPARAM nWparam, LPARAM nLparam, UINT_PTR tSubclassId, DWORD_PTR tReferenceData)
    {
        auto *pSelf = reinterpret_cast<Impl *>(tReferenceData);
        if (!pSelf)
        {
            return DefSubclassProc(hControl, nMessage, nWparam, nLparam);
        }

        if (nMessage == WM_XBUTTONDOWN && (tSubclassId == 1 || tSubclassId == 2))
        {
            Pane *pPane = tSubclassId == 1 ? pSelf->FindPaneByList(hControl) : pSelf->FindPaneByPath(hControl);
            if (pPane)
            {
                const WORD nButton = GET_XBUTTON_WPARAM(nWparam);
                if (nButton == XBUTTON1 || nButton == XBUTTON2)
                {
                    const bool bForward = nButton == XBUTTON2;
                    if (pSelf->AcceptHistoryInput(bForward, false))
                    {
                        pSelf->NavigateHistory(*pPane, bForward);
                    }
                    return TRUE;
                }
            }
        }
        if (nMessage == WM_APPCOMMAND && (tSubclassId == 1 || tSubclassId == 2))
        {
            const int nCommand = GET_APPCOMMAND_LPARAM(nLparam);
            if (nCommand == APPCOMMAND_BROWSER_BACKWARD || nCommand == APPCOMMAND_BROWSER_FORWARD)
            {
                Pane *pPane = tSubclassId == 1 ? pSelf->FindPaneByList(hControl) : pSelf->FindPaneByPath(hControl);
                if (pPane)
                {
                    const bool bForward = nCommand == APPCOMMAND_BROWSER_FORWARD;
                    if (pSelf->AcceptHistoryInput(bForward, true))
                    {
                        pSelf->NavigateHistory(*pPane, bForward);
                    }
                    return TRUE;
                }
            }
        }

        if (tSubclassId == 1)
        {
            if (nMessage == WM_SETFOCUS)
            {
                if (Pane *pPane = pSelf->FindPaneByList(hControl))
                {
                    pSelf->m_tActivePaneId = pPane->m_tId;
                    const auto tIterator = std::find_if(pSelf->m_arPanes.begin(),
                                                        pSelf->m_arPanes.end(),
                                                        [pPane](const Pane &tCandidate)
                                                        {
                                                            return tCandidate.m_tId == pPane->m_tId;
                                                        });
                    if (tIterator != pSelf->m_arPanes.end())
                    {
                        pSelf->m_nActivePaneIndex = static_cast<std::size_t>(tIterator - pSelf->m_arPanes.begin());
                        pSelf->m_arGroupActive[pSelf->GroupOf(pSelf->m_nActivePaneIndex)] = pSelf->m_nActivePaneIndex;
                    }
                }
            }
            else if (nMessage == WM_KEYDOWN)
            {
                if (Pane *pPane = pSelf->FindPaneByList(hControl))
                {
                    const bool bControlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    if (bControlDown && (nWparam == 'C' || nWparam == 'c'))
                    {
                        pSelf->CopySelection(*pPane);
                        return 0;
                    }
                    if (bControlDown && (nWparam == 'X' || nWparam == 'x'))
                    {
                        pSelf->CutSelection(*pPane);
                        return 0;
                    }
                    if (bControlDown && (nWparam == 'V' || nWparam == 'v'))
                    {
                        pSelf->PasteInto(*pPane);
                        return 0;
                    }
                    if (nWparam == VK_F4)
                    {
                        pSelf->OpenSelectedRemoteFile(*pPane);
                        return 0;
                    }
                    if (nWparam == VK_F2)
                    {
                        pSelf->RenameSelected(*pPane);
                        return 0;
                    }
                    if (nWparam == VK_F5)
                    {
                        pSelf->RequestList(*pPane, pPane->m_tLocation);
                        return 0;
                    }
                    if (nWparam == VK_BACK)
                    {
                        pSelf->NavigateParent(*pPane);
                        return 0;
                    }
                    if (nWparam == VK_RETURN)
                    {
                        pSelf->OpenSelectedDirectory(*pPane);
                        return 0;
                    }
                }
            }
            else if (nMessage == WM_DROPFILES)
            {
                if (Pane *pPane = pSelf->FindPaneByList(hControl))
                {
                    pSelf->AcceptDroppedFiles(*pPane, reinterpret_cast<HDROP>(nWparam));
                    return 0;
                }
            }
            else if (nMessage == WM_NCDESTROY)
            {
                pSelf->m_tShellDrag.UnregisterTarget(hControl);
                DragAcceptFiles(hControl, FALSE);
                RemoveWindowSubclass(hControl, &ControlSubclassProc, 1);
            }
        }
        else if (tSubclassId == 2)
        {
            if (nMessage == WM_GETDLGCODE)
            {
                return DefSubclassProc(hControl, nMessage, nWparam, nLparam) | DLGC_WANTALLKEYS;
            }
            if (nMessage == WM_KEYDOWN && nWparam == VK_RETURN)
            {
                if (Pane *pPane = pSelf->FindPaneByPath(hControl))
                {
                    pSelf->NavigateFromPathControl(*pPane);
                    return 0;
                }
            }
            else if (nMessage == WM_NCDESTROY)
            {
                RemoveWindowSubclass(hControl, &ControlSubclassProc, 2);
            }
        }
        else if (tSubclassId == 3)
        {
            if (nMessage == WM_NCDESTROY)
            {
                RemoveWindowSubclass(hControl, &ControlSubclassProc, 3);
                return DefSubclassProc(hControl, nMessage, nWparam, nLparam);
            }
            if (nMessage == WM_LBUTTONDOWN || nMessage == WM_LBUTTONUP)
            {
                TVHITTESTINFO tHit{};
                tHit.pt = {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
                TreeView_HitTest(hControl, &tHit);
                constexpr UINT nItemFlags =
                    TVHT_ONITEMICON | TVHT_ONITEMLABEL | TVHT_ONITEMSTATEICON | TVHT_ONITEMRIGHT;
                if (tHit.hItem && (tHit.flags & TVHT_ONITEMRIGHT) != 0)
                {
                    TreeView_SelectItem(hControl, tHit.hItem);
                }
                const bool bBlank = !tHit.hItem || (tHit.flags & nItemFlags) == 0;
                const LRESULT nResult = DefSubclassProc(hControl, nMessage, nWparam, nLparam);
                if (bBlank)
                {
                    TreeView_SelectItem(hControl, nullptr);
                }
                return nResult;
            }
        }
        else if (tSubclassId == 4)
        {
            if (nMessage == WM_LBUTTONDOWN)
            {
                SetCapture(hControl);
                return 0;
            }
            if (nMessage == WM_LBUTTONUP)
            {
                if (GetCapture() == hControl)
                {
                    ReleaseCapture();
                }
                POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
                RECT tClient{};
                GetClientRect(hControl, &tClient);
                if (PtInRect(&tClient, tPoint))
                {
                    for (const Pane &tPane : pSelf->m_arPanes)
                    {
                        if (tPane.m_hRefreshButton == hControl)
                        {
                            PostMessageW(pSelf->m_hHwnd, nKRefreshPaneMessage, static_cast<WPARAM>(tPane.m_tId), 0);
                            break;
                        }
                    }
                }
                return 0;
            }
            if (nMessage == WM_SETCURSOR)
            {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            if (nMessage == WM_NCDESTROY)
            {
                if (GetCapture() == hControl)
                {
                    ReleaseCapture();
                }
                RemoveWindowSubclass(hControl, &ControlSubclassProc, 4);
            }
        }
        else if (tSubclassId == 5)
        {
            if (nMessage == WM_GETDLGCODE)
            {
                return DefSubclassProc(hControl, nMessage, nWparam, nLparam) | DLGC_WANTALLKEYS;
            }
            if (nMessage == WM_KEYDOWN && nWparam == VK_RETURN)
            {
                pSelf->CommitConcurrencyEdit(true);
                SetFocus(pSelf->m_hQueueList);
                return 0;
            }
            if (nMessage == WM_NCDESTROY)
            {
                RemoveWindowSubclass(hControl, &ControlSubclassProc, 5);
            }
        }
        return DefSubclassProc(hControl, nMessage, nWparam, nLparam);
    }

    bool AcceptHistoryInput(const bool bForward, const bool bAppCommand) noexcept
    {
        constexpr DWORD nKDuplicateMessageWindowMs = 250;
        const DWORD nNow = GetTickCount();
        const bool bDuplicate = m_nLastHistoryInputTick != 0 && bForward == m_bLastHistoryInputForward &&
                                bAppCommand != m_bLastHistoryInputWasAppCommand &&
                                nNow - m_nLastHistoryInputTick <= nKDuplicateMessageWindowMs;
        if (bDuplicate)
        {
            return false;
        }
        m_nLastHistoryInputTick = nNow;
        m_bLastHistoryInputForward = bForward;
        m_bLastHistoryInputWasAppCommand = bAppCommand;
        return true;
    }

    void OnWindowDestroyed(HWND hWindow)
    {
        m_bDestroying = true;
        m_tTabDragVisual.Destroy();
        const HWND hGuide = std::exchange(m_hResizeGuide, nullptr);
        if (hGuide && IsWindow(hGuide))
        {
            DestroyWindow(hGuide);
        }
        m_tShellDrag.Shutdown();
        KillTimer(hWindow, tKQueueTimerId);
        KillTimer(hWindow, tKDetailCacheTimerId);
        m_bQueueTimerPending = false;
        KillTimer(hWindow, tKLayoutTimerId);
        KillTimer(hWindow, tKTabMotionTimerId);
        m_bLayoutTimerPending = false;
        for (auto &tPane : m_arPanes)
        {
            tPane.InvalidateDirectoryLoad();
            (void)ReleasePaneEndpoint(tPane);
        }
        std::array<std::shared_ptr<TMutationResult>, nKMaximumPendingMutations> arDiscarded;
        std::vector<TDirectoryDelivery> arDiscardedDirectories;
        {
            std::unique_lock tLock(m_pAsyncLifetime->mutex);
            m_pAsyncLifetime->m_bAlive = false;
            m_pAsyncLifetime->m_hWindow = nullptr;
            m_pAsyncLifetime->m_bQueueVisible = false;
            m_pAsyncLifetime->m_bQueueUpdatePending = false;
            m_pAsyncLifetime->m_bMutationNotificationPending = false;
            m_pAsyncLifetime->m_bDirectoryNotificationPending = false;
            arDiscarded.swap(m_pAsyncLifetime->m_arMutations);
            arDiscardedDirectories.swap(m_pAsyncLifetime->m_arDirectories);
        }
        arDiscarded = {}; // 锁外释放页面持有的结果，运行中的worker仍持有自己的槽。
        arDiscardedDirectories.clear();
        m_pAsyncLifetime->m_tActivity.WaitForIdle();
        MSG tPending{};
        while (PeekMessageW(&tPending, hWindow, nKDirectoryResultMessage, nKDirectoryResultMessage, PM_REMOVE))
        {
            // 消息仅用于唤醒，结果由预登记槽持有。
        }
        while (PeekMessageW(&tPending, hWindow, nKMutationResultMessage, nKMutationResultMessage, PM_REMOVE))
        {
        }
    }

    Pane *FindPane(const TransferPaneId tId)
    {
        const auto tIt = std::find_if(m_arPanes.begin(),
                                      m_arPanes.end(),
                                      [tId](const Pane &tPane)
                                      {
                                          return tPane.m_tId == tId;
                                      });
        return tIt == m_arPanes.end() ? nullptr : &*tIt;
    }

    bool ReleasePaneEndpoint(Pane &tPane) noexcept
    {
        tPane.m_pMutationEpoch->fetch_add(1, std::memory_order_release);
        CancelMutationStatus(tPane.m_tId);
        tPane.m_bEndpointDisabled = true;
        if (!tPane.m_pEndpoint)
        {
            return true;
        }
        if (tPane.m_pEndpoint->try_release_async(tPane.m_pEndpoint))
        {
            return true;
        }
        core::LogWarn(L"SLink: endpoint retirement deferred; owner queue is unavailable.\n");
        return false;
    }

    const Pane *FindPane(const TransferPaneId tId) const
    {
        const auto tIt = std::find_if(m_arPanes.begin(),
                                      m_arPanes.end(),
                                      [tId](const Pane &tPane)
                                      {
                                          return tPane.m_tId == tId;
                                      });
        return tIt == m_arPanes.end() ? nullptr : &*tIt;
    }

    std::optional<std::size_t> TabIndexForId(TransferPaneId tId) const noexcept
    {
        if (tId == 0)
        {
            return std::nullopt;
        }
        const auto tFound = std::ranges::find(m_arPanes, tId, &Pane::m_tId);
        return tFound == m_arPanes.end()
                   ? std::nullopt
                   : std::optional<std::size_t>(static_cast<std::size_t>(tFound - m_arPanes.begin()));
    }

    unsigned GroupOf(const std::size_t nIndex) const noexcept
    {
        return m_bSplitActive && nIndex < m_arPaneGroups.size() ? std::min(m_arPaneGroups[nIndex], 1U) : 0U;
    }

    std::vector<std::size_t> TabsInGroup(const unsigned nGroup) const
    {
        std::vector<std::size_t> arResult;
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            if (GroupOf(nIndex) == nGroup)
            {
                arResult.push_back(nIndex);
            }
        }
        return arResult;
    }

    std::optional<std::size_t> FirstTabInGroup(const unsigned nGroup) const noexcept
    {
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            if (GroupOf(nIndex) == nGroup)
            {
                return nIndex;
            }
        }
        return std::nullopt;
    }

    std::size_t ActiveTabInGroup(const unsigned nGroup) const noexcept
    {
        const std::size_t nCandidate = m_arGroupActive[std::min(nGroup, 1U)];
        if (nCandidate < m_arPanes.size() && GroupOf(nCandidate) == nGroup)
        {
            return nCandidate;
        }
        return FirstTabInGroup(nGroup).value_or(0);
    }

    void NormalizeGroups()
    {
        m_arPaneGroups.resize(m_arPanes.size(), 0U);
        if (m_arPanes.empty())
        {
            m_bSplitActive = false;
            m_nActivePaneIndex = 0;
            m_arGroupActive = {0, 0};
            m_arPaneWeights.assign(1, 1.0F);
            return;
        }
        m_nActivePaneIndex = std::min(m_nActivePaneIndex, m_arPanes.size() - 1);
        if (!m_bSplitActive || m_arPanes.size() < 2)
        {
            m_bSplitActive = false;
            std::fill(m_arPaneGroups.begin(), m_arPaneGroups.end(), 0U);
            m_arGroupActive[0] = m_nActivePaneIndex;
            m_arGroupActive[1] = 0;
            m_arPaneWeights.assign(1, 1.0F);
            m_tActivePaneId = m_arPanes[m_nActivePaneIndex].m_tId;
            return;
        }
        for (unsigned &nGroup : m_arPaneGroups)
        {
            nGroup = std::min(nGroup, 1U);
        }
        const auto tLeft = FirstTabInGroup(0);
        const auto tRight = FirstTabInGroup(1);
        if (!tLeft || !tRight)
        {
            m_bSplitActive = false;
            std::fill(m_arPaneGroups.begin(), m_arPaneGroups.end(), 0U);
            m_arGroupActive[0] = m_nActivePaneIndex;
            m_arGroupActive[1] = 0;
            m_arPaneWeights.assign(1, 1.0F);
            m_tActivePaneId = m_arPanes[m_nActivePaneIndex].m_tId;
            return;
        }
        for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
        {
            if (m_arGroupActive[nGroup] >= m_arPanes.size() || GroupOf(m_arGroupActive[nGroup]) != nGroup)
            {
                m_arGroupActive[nGroup] = nGroup == 0 ? *tLeft : *tRight;
            }
        }
        if (m_arPaneWeights.size() != 2)
        {
            m_arPaneWeights.assign(2, 1.0F);
        }
        m_tActivePaneId = m_arPanes[m_nActivePaneIndex].m_tId;
    }

    void FocusPaneIndex(const std::size_t nIndex)
    {
        if (nIndex >= m_arPanes.size())
        {
            return;
        }
        m_nActivePaneIndex = nIndex;
        m_tActivePaneId = m_arPanes[nIndex].m_tId;
        m_arGroupActive[GroupOf(nIndex)] = nIndex;
        Relayout();
        SetFocus(m_arPanes[nIndex].m_hList);
    }

    Pane *FindPaneByList(const HWND hList)
    {
        const auto tIt = std::find_if(m_arPanes.begin(),
                                      m_arPanes.end(),
                                      [hList](const Pane &tPane)
                                      {
                                          return tPane.m_hList == hList;
                                      });
        return tIt == m_arPanes.end() ? nullptr : &*tIt;
    }

    Pane *FindPaneByPath(const HWND hPath)
    {
        const auto tIt = std::find_if(m_arPanes.begin(),
                                      m_arPanes.end(),
                                      [hPath](const Pane &tPane)
                                      {
                                          return tPane.m_hPathControl == hPath;
                                      });
        return tIt == m_arPanes.end() ? nullptr : &*tIt;
    }

    Pane *FindPaneAtScreenPoint(const POINT tPoint)
    {
        HWND hCandidate = WindowFromPoint(tPoint);
        for (Pane &tPane : m_arPanes)
        {
            if (hCandidate == tPane.m_hList || hCandidate == tPane.m_hContainer ||
                IsChild(tPane.m_hContainer, hCandidate))
            {
                return &tPane;
            }
        }
        return nullptr;
    }

    void
    SaveStatus(const std::wstring_view sMessage, const std::uint64_t nBatchId = 0, const TransferPaneId tPaneId = 0)
    {
        m_sLastStatus.assign(sMessage.substr(0, 512));
        if (nBatchId != 0)
        {
            m_nActiveMutationId = nBatchId;
            m_tActiveMutationPane = tPaneId;
        }
        if (!m_hHwnd || m_bDestroying || m_arDragSurfaceGeometry[0] <= 0)
        {
            return;
        }
        BuildSurface(m_arDragSurfaceGeometry[0],
                     m_arDragSurfaceGeometry[1],
                     m_arDragSurfaceGeometry[2],
                     m_arDragSurfaceGeometry[3],
                     m_arDragSurfaceGeometry[4],
                     m_arDragSurfaceGeometry[5]);
        const RECT tStatus{m_arDragSurfaceGeometry[1],
                           m_arDragSurfaceGeometry[2],
                           m_arDragSurfaceGeometry[4],
                           m_arDragSurfaceGeometry[2] + m_arDragSurfaceGeometry[3]};
        InvalidateRect(m_hHwnd, &tStatus, FALSE);
    }

    void Report(std::wstring sMessage)
    {
        const auto tCallback = m_tStatusCallback;
        SaveStatus(sMessage);
        if (tCallback)
        {
            tCallback(std::move(sMessage));
        }
    }

    void CancelMutationStatus(const TransferPaneId tPaneId) noexcept
    {
        if (!m_nActiveMutationId || m_tActiveMutationPane != tPaneId)
        {
            return;
        }
        // 取消不调用外部回调，端点归还路径不可被同步重入销毁。
        m_nActiveMutationId = 0;
        m_tActiveMutationPane = 0;
        try
        {
            SaveStatus(L"文件操作已取消，已开始的单项操作将在后台收尾");
        }
        catch (...)
        {
            m_sLastStatus.clear();
        }
    }

    int ElementAt(const POINT tPoint) const noexcept
    {
        for (auto tIterator = m_tSurface.elements().rbegin(); tIterator != m_tSurface.elements().rend(); ++tIterator)
        {
            const detail::UiElement &tElement = *tIterator;
            if (tElement.id != 0 && tElement.visible && tElement.enabled && tPoint.x >= tElement.bounds.left &&
                tPoint.x < tElement.bounds.right && tPoint.y >= tElement.bounds.top &&
                tPoint.y < tElement.bounds.bottom)
            {
                return tElement.id;
            }
        }
        return 0;
    }

    std::optional<std::size_t> PaneAt(const POINT tPoint) const noexcept
    {
        if (m_arPanes.empty() || m_arPaneRects.size() != m_arPanes.size())
        {
            return std::nullopt;
        }
        const unsigned nGroups = m_bSplitActive ? 2U : 1U;
        for (unsigned nGroup = 0; nGroup < nGroups; ++nGroup)
        {
            const std::size_t nIndex =
                m_bSplitActive ? ActiveTabInGroup(nGroup) : std::min(m_nActivePaneIndex, m_arPanes.size() - 1);
            if (nIndex < m_arPaneRects.size() && PtInRect(&m_arPaneRects[nIndex], tPoint))
            {
                return nIndex;
            }
        }
        return std::nullopt;
    }

    std::optional<std::size_t> TabStripAt(const POINT tPoint) const noexcept
    {
        if (m_arPanes.empty() || m_arPaneRects.size() != m_arPanes.size())
        {
            return std::nullopt;
        }
        const int nTabHeight = detail::ScaleForDpi(34, detail::WindowDpi(m_hHwnd));
        const unsigned nGroups = m_bSplitActive ? 2U : 1U;
        for (unsigned nGroup = 0; nGroup < nGroups; ++nGroup)
        {
            const std::size_t nIndex =
                m_bSplitActive ? ActiveTabInGroup(nGroup) : std::min(m_nActivePaneIndex, m_arPanes.size() - 1);
            if (nIndex >= m_arPaneRects.size())
            {
                continue;
            }
            RECT tStrip = m_arPaneRects[nIndex];
            tStrip.top = std::max<LONG>(0, tStrip.top - detail::ScaleForDpi(8, detail::WindowDpi(m_hHwnd)));
            tStrip.bottom =
                std::min(tStrip.bottom,
                         m_arPaneRects[nIndex].top + nTabHeight + detail::ScaleForDpi(12, detail::WindowDpi(m_hHwnd)));
            if (PtInRect(&tStrip, tPoint))
            {
                return nIndex;
            }
        }
        return std::nullopt;
    }

    static bool SameInsertion(const std::optional<TabInsertionTarget> &tLeft,
                              const std::optional<TabInsertionTarget> &tRight) noexcept
    {
        if (tLeft.has_value() != tRight.has_value())
        {
            return false;
        }
        return !tLeft || (tLeft->m_nSlot == tRight->m_nSlot && tLeft->m_nGroup == tRight->m_nGroup &&
                          tLeft->m_fX == tRight->m_fX && tLeft->m_fTop == tRight->m_fTop &&
                          tLeft->m_fBottom == tRight->m_fBottom);
    }

    static std::size_t DestinationForSlot(const std::size_t nSource, const std::size_t nSlot) noexcept
    {
        return nSlot > nSource ? nSlot - 1 : nSlot;
    }

    std::optional<TabInsertionTarget> TabInsertionAt(const POINT tPoint, const std::size_t nSource) const
    {
        const auto tStrip = TabStripAt(tPoint);
        if (!tStrip || nSource >= m_arPanes.size())
        {
            return std::nullopt;
        }

        std::vector<const detail::UiElement *> arTabs;
        for (const auto &tElement : m_tSurface.elements())
        {
            if (tElement.role != detail::UiRole::file_tab || tElement.id < nKPaneTabBaseId ||
                tElement.id >= nKPaneTabBaseId + static_cast<int>(m_arPanes.size()))
            {
                continue;
            }
            const std::size_t nIndex = static_cast<std::size_t>(tElement.id - nKPaneTabBaseId);
            if (GroupOf(nIndex) == GroupOf(*tStrip))
            {
                arTabs.push_back(&tElement);
            }
        }
        if (arTabs.empty())
        {
            return std::nullopt;
        }
        std::ranges::sort(arTabs,
                          {},
                          [](const detail::UiElement *pElement)
                          {
                              return pElement->bounds.left;
                          });

        TabInsertionTarget tTarget{};
        tTarget.m_nGroup = GroupOf(*tStrip);
        const detail::UiElement *pEdge = arTabs.back();
        tTarget.m_nSlot = static_cast<std::size_t>(pEdge->id - nKPaneTabBaseId) + 1;
        tTarget.m_fX = pEdge->bounds.right;
        tTarget.m_fTop = pEdge->bounds.top;
        tTarget.m_fBottom = pEdge->bounds.bottom;
        for (const detail::UiElement *pTab : arTabs)
        {
            const float fMidpoint = (pTab->bounds.left + pTab->bounds.right) / 2.0F;
            if (static_cast<float>(tPoint.x) < fMidpoint)
            {
                tTarget.m_nSlot = static_cast<std::size_t>(pTab->id - nKPaneTabBaseId);
                tTarget.m_fX = pTab->bounds.left;
                tTarget.m_fTop = pTab->bounds.top;
                tTarget.m_fBottom = pTab->bounds.bottom;
                break;
            }
        }
        if (tTarget.m_nGroup == GroupOf(nSource) && DestinationForSlot(nSource, tTarget.m_nSlot) == nSource)
        {
            return std::nullopt;
        }
        return tTarget;
    }

    SplitDropZone DropZoneAt(const POINT tPoint, const int nSourceTab = -1) const noexcept
    {
        const auto tSource = nSourceTab >= 0 ? std::optional<std::size_t>(nSourceTab) : TabIndexForId(m_tDraggedPaneId);
        if (const auto tStrip = TabStripAt(tPoint))
        {
            return m_bSplitActive && tSource && GroupOf(*tStrip) != GroupOf(*tSource) ? SplitDropZone::center
                                                                                      : SplitDropZone::none;
        }
        const auto tTarget = PaneAt(tPoint);
        if (!tTarget)
        {
            return SplitDropZone::none;
        }
        if (m_bSplitActive)
        {
            return tSource && GroupOf(*tTarget) != GroupOf(*tSource) ? SplitDropZone::center : SplitDropZone::none;
        }
        const auto &tRect = m_arPaneRects[*tTarget];
        // 与终端保持一致：标签栏附近排序，内容区左右两侧用于分屏。
        // 中央窄缝仍可取消，不要求用户拖到窗口外缘才能触发。
        const LONG nMidpoint = tRect.left + (tRect.right - tRect.left) / 2;
        const int nCenterGap = std::min(detail::ScaleForDpi(12, detail::WindowDpi(m_hHwnd)),
                                        std::max(1, static_cast<int>((tRect.right - tRect.left) / 20)));
        if (tPoint.x < nMidpoint - nCenterGap)
        {
            return SplitDropZone::left;
        }
        if (tPoint.x >= nMidpoint + nCenterGap)
        {
            return SplitDropZone::right;
        }
        return SplitDropZone::none;
    }

    RECT DropZoneRect() const noexcept
    {
        if (!m_nVisibleDropPane || *m_nVisibleDropPane >= m_arPaneRects.size())
        {
            return {};
        }
        RECT tRect = m_arPaneRects[*m_nVisibleDropPane];
        const UINT dpi = detail::WindowDpi(m_hHwnd);
        const int inset = detail::ScaleForDpi(5, dpi), line = std::max(1, detail::ScaleForDpi(2, dpi));
        tRect.bottom = std::min(tRect.bottom, tRect.top + detail::ScaleForDpi(34, dpi));
        if (m_tVisibleDropZone == SplitDropZone::left)
        {
            return {tRect.left + inset, tRect.top + inset, tRect.left + inset + line, tRect.bottom - inset};
        }
        if (m_tVisibleDropZone == SplitDropZone::right)
        {
            return {tRect.right - inset - line, tRect.top + inset, tRect.right - inset, tRect.bottom - inset};
        }
        if (m_tVisibleDropZone == SplitDropZone::center)
        {
            return {tRect.left + inset, tRect.bottom - line, tRect.right - inset, tRect.bottom};
        }
        return {};
    }

    void HandleTabDrop(const std::size_t nIndex, const POINT tPoint)
    {
        if (nIndex >= m_arPanes.size() || m_arPanes.size() < 2)
        {
            return;
        }
        if (const auto tInsertion = TabInsertionAt(tPoint, nIndex))
        {
            ReorderTab(nIndex, tInsertion->m_nSlot, tInsertion->m_nGroup);
            return;
        }
        const SplitDropZone tZone = DropZoneAt(tPoint, static_cast<int>(nIndex));
        if (tZone == SplitDropZone::none)
        {
            return;
        }
        if (tZone == SplitDropZone::center)
        {
            auto tTarget = TabStripAt(tPoint);
            if (!tTarget)
            {
                tTarget = PaneAt(tPoint);
            }
            if (m_bSplitActive && tTarget && GroupOf(*tTarget) != GroupOf(nIndex))
            {
                m_arPaneGroups[nIndex] = GroupOf(*tTarget);
                m_nActivePaneIndex = nIndex;
                m_arGroupActive[GroupOf(nIndex)] = nIndex;
                NormalizeGroups();
                FocusPaneIndex(nIndex);
            }
            return;
        }
        if (!m_bSplitActive)
        {
            m_arPaneGroups.assign(m_arPanes.size(), 0U);
            const unsigned nDraggedGroup = tZone == SplitDropZone::left ? 0U : 1U;
            const unsigned nRemainingGroup = 1U - nDraggedGroup;
            std::fill(m_arPaneGroups.begin(), m_arPaneGroups.end(), nRemainingGroup);
            m_arPaneGroups[nIndex] = nDraggedGroup;
            m_bSplitActive = true;
            m_arPaneWeights.assign(2, 1.0F);
        }
        else
        {
            const unsigned nTargetGroup = tZone == SplitDropZone::left ? 0U : 1U;
            if (GroupOf(nIndex) == nTargetGroup)
            {
                return;
            }
            m_arPaneGroups[nIndex] = nTargetGroup;
        }
        m_nActivePaneIndex = nIndex;
        m_arGroupActive[GroupOf(nIndex)] = nIndex;
        NormalizeGroups();
        FocusPaneIndex(nIndex);
    }

    template <typename Value>
    static void MoveItem(std::vector<Value> &arValues, const std::size_t nSource, const std::size_t nDestination)
    {
        if (nSource == nDestination || nSource >= arValues.size() || nDestination >= arValues.size())
        {
            return;
        }
        if (nSource < nDestination)
        {
            std::rotate(arValues.begin() + static_cast<std::ptrdiff_t>(nSource),
                        arValues.begin() + static_cast<std::ptrdiff_t>(nSource + 1),
                        arValues.begin() + static_cast<std::ptrdiff_t>(nDestination + 1));
        }
        else
        {
            std::rotate(arValues.begin() + static_cast<std::ptrdiff_t>(nDestination),
                        arValues.begin() + static_cast<std::ptrdiff_t>(nSource),
                        arValues.begin() + static_cast<std::ptrdiff_t>(nSource + 1));
        }
    }

    void ReorderTab(const std::size_t nSource,
                    const std::size_t nSlot,
                    const std::optional<unsigned> nTargetGroup = std::nullopt)
    {
        if (nSource >= m_arPanes.size() || nSlot > m_arPanes.size())
        {
            return;
        }
        const std::size_t nDestination = DestinationForSlot(nSource, nSlot);
        if ((nDestination == nSource && (!nTargetGroup || *nTargetGroup == GroupOf(nSource))) ||
            nDestination >= m_arPanes.size())
        {
            return;
        }

        std::array<TransferPaneId, 2> arSelectedByGroup{};
        for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
        {
            const std::size_t nSelected = ActiveTabInGroup(nGroup);
            if (nSelected < m_arPanes.size() && GroupOf(nSelected) == nGroup)
            {
                arSelectedByGroup[nGroup] = m_arPanes[nSelected].m_tId;
            }
        }
        const TransferPaneId tMovedId = m_arPanes[nSource].m_tId;
        if (nTargetGroup)
        {
            m_arPaneGroups[nSource] = *nTargetGroup;
        }
        MoveItem(m_arPanes, nSource, nDestination);
        MoveItem(m_arPaneGroups, nSource, nDestination);

        const auto tIndexOf = [&](const TransferPaneId tId)
        {
            const auto tFound = std::ranges::find(m_arPanes, tId, &Pane::m_tId);
            return tFound == m_arPanes.end() ? m_arPanes.size()
                                             : static_cast<std::size_t>(std::distance(m_arPanes.begin(), tFound));
        };
        for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
        {
            m_arGroupActive[nGroup] = tIndexOf(arSelectedByGroup[nGroup]);
        }
        m_nActivePaneIndex = tIndexOf(tMovedId);
        if (m_nActivePaneIndex >= m_arPanes.size())
        {
            return;
        }
        m_tActivePaneId = tMovedId;
        m_arGroupActive[GroupOf(m_nActivePaneIndex)] = m_nActivePaneIndex;
        NormalizeGroups();
        Relayout();
        SetFocus(m_arPanes[m_nActivePaneIndex].m_hList);
    }

    bool HandlePointerDown(const POINT tPoint)
    {
        const int nId = ElementAt(tPoint);
        if (nId >= nKPaneTabBaseId && nId < nKPaneTabBaseId + static_cast<int>(m_arPanes.size()))
        {
            const auto tIndex = static_cast<std::size_t>(nId - nKPaneTabBaseId);
            m_tDraggedPaneId = m_arPanes[tIndex].m_tId;
            FocusPaneIndex(tIndex);
            m_tTabDragOrigin = tPoint;
            m_bTabDragArmed = true;
            m_bTabDragging = false;
        }
        const bool bCaptured = m_tSurface.PointerDown(tPoint);
        if (m_bTabDragArmed)
        {
            SetFocus(m_hHwnd);
        }
        return bCaptured;
    }

    void HandlePointerMove(const POINT tPoint, const WPARAM nKeyState)
    {
        if (!m_bTabDragging)
        {
            m_tSurface.PointerMove(tPoint);
        }
        if (!m_bTabDragArmed || (nKeyState & MK_LBUTTON) == 0)
        {
            return;
        }
        const auto tSource = TabIndexForId(m_tDraggedPaneId);
        if (!tSource)
        {
            CancelTabDrag(true);
            return;
        }
        if (!m_bTabDragging &&
            (std::abs(tPoint.x - m_tTabDragOrigin.x) >= detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd)) ||
             std::abs(tPoint.y - m_tTabDragOrigin.y) >= detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd))))
        {
            m_bTabDragging = true;
            for (const auto &tElement : m_tSurface.elements())
            {
                if (tElement.id == nKPaneTabBaseId + static_cast<int>(*tSource) &&
                    tElement.role == detail::UiRole::file_tab)
                {
                    m_tTabDragVisual.Begin(m_hHwnd,
                                           L"SLink.TransferTabDragPreview",
                                           m_arPanes[*tSource].m_sTitle,
                                           m_arPanes[*tSource].m_bLocal ? detail::UiIcon::folder
                                                                        : detail::UiIcon::server,
                                           tElement.bounds,
                                           m_tTabDragOrigin,
                                           tPoint);
                    break;
                }
            }
        }
        if (!m_bTabDragging)
        {
            return;
        }
        m_tTabDragVisual.Move(tPoint);
        const auto tNextInsertion = TabInsertionAt(tPoint, *tSource);
        const SplitDropZone tNext = tNextInsertion ? SplitDropZone::none : DropZoneAt(tPoint);
        const auto tNextPane = tNextInsertion ? std::nullopt : PaneAt(tPoint);
        if (tNext != m_tVisibleDropZone || tNextPane != m_nVisibleDropPane ||
            !SameInsertion(tNextInsertion, m_tVisibleTabInsertion))
        {
            m_tVisibleDropZone = tNext;
            m_nVisibleDropPane = tNextPane;
            m_tVisibleTabInsertion = tNextInsertion;
            RefreshDragHints();
        }
    }

    void CancelTabDrag(bool bRestoreFocus = false)
    {
        const bool bHadDrag = m_bTabDragArmed || m_bTabDragging;
        const bool bRedraw =
            m_bTabDragging || m_tVisibleTabInsertion.has_value() || m_tVisibleDropZone != SplitDropZone::none;
        m_bTabDragArmed = false;
        m_bTabDragging = false;
        m_tDraggedPaneId = 0;
        m_tVisibleDropZone = SplitDropZone::none;
        m_nVisibleDropPane.reset();
        m_tVisibleTabInsertion.reset();
        m_tTabDragVisual.Hide();
        m_tSurface.CancelPointer();
        if (bRedraw)
        {
            RefreshDragHints();
        }
        if (bRestoreFocus && bHadDrag && GetFocus() == m_hHwnd && m_nActivePaneIndex < m_arPanes.size())
        {
            SetFocus(m_arPanes[m_nActivePaneIndex].m_hList);
        }
    }

    void RefreshDragHints()
    {
        BuildSurface(m_arDragSurfaceGeometry[0],
                     m_arDragSurfaceGeometry[1],
                     m_arDragSurfaceGeometry[2],
                     m_arDragSurfaceGeometry[3],
                     m_arDragSurfaceGeometry[4],
                     m_arDragSurfaceGeometry[5]);
        InvalidateTabStrip();
    }

    void HandlePointerUp(const POINT tPoint)
    {
        const bool bDragged = m_bTabDragging;
        const auto tTab = m_tDraggedPaneId;
        const auto tClicked = m_tSurface.PointerUp(tPoint);
        if (bDragged)
        {
            if (const auto tSource = TabIndexForId(tTab))
            {
                HandleTabDrop(*tSource, tPoint);
            }
            CancelTabDrag(true);
            return;
        }
        CancelTabDrag(true);
        if (tClicked)
        {
            OnCommand(*tClicked, BN_CLICKED, nullptr);
        }
    }

    std::pair<ResizeMode, std::size_t> ResizeHandleAt(POINT tPoint) const noexcept
    {
        const int nHit = detail::ScaleForDpi(5, detail::WindowDpi(m_hHwnd));
        if (m_nQueueSplitterY > 0 && tPoint.x >= 0 && std::abs(tPoint.y - m_nQueueSplitterY) <= nHit)
        {
            return {ResizeMode::queue, 0};
        }
        if (m_bSplitActive)
        {
            const auto tLeft = FirstTabInGroup(0);
            if (tLeft && *tLeft < m_arPaneRects.size())
            {
                const RECT &tPane = m_arPaneRects[*tLeft];
                if (std::abs(tPoint.x - tPane.right) <= nHit && tPoint.y >= tPane.top && tPoint.y <= tPane.bottom)
                {
                    return {ResizeMode::pane, 0};
                }
            }
        }
        return {ResizeMode::none, 0};
    }

    bool BeginResize(POINT tPoint)
    {
        if (m_bShellDragActive)
        {
            return false;
        }
        const auto [mode, index] = ResizeHandleAt(tPoint);
        if (mode == ResizeMode::none)
        {
            return false;
        }
        m_tResizeMode = mode;
        m_nResizeIndex = index;
        m_tResizeOrigin = tPoint;
        m_nResizeQueueStart = m_nQueueHeightOverride;
        m_arResizeStartWeights.clear();
        if (mode == ResizeMode::pane)
        {
            m_arResizeStartWeights.reserve(2);
            for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
            {
                const std::size_t nSelected = ActiveTabInGroup(nGroup);
                if (nSelected < m_arPaneRects.size())
                {
                    const RECT &tPane = m_arPaneRects[nSelected];
                    m_arResizeStartWeights.push_back(static_cast<float>(tPane.right - tPane.left));
                }
            }
            const auto tLeft = FirstTabInGroup(0);
            if (tLeft && *tLeft < m_arPaneRects.size())
            {
                m_nResizePreviewPosition = m_arPaneRects[*tLeft].right;
            }
        }
        else if (mode == ResizeMode::queue)
        {
            m_nResizePreviewPosition = m_nQueueSplitterY;
        }
        SetCapture(m_hHwnd);
        SetResizeCursor();
        ToggleResizeGuide();
        return true;
    }

    void ToggleResizeGuide() const
    {
        if (!m_hResizeGuide)
        {
            return;
        }
        if (m_tResizeMode == ResizeMode::none || m_nResizePreviewPosition < 0)
        {
            ShowWindow(m_hResizeGuide, SW_HIDE);
            return;
        }
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const int nThickness = std::max(1, detail::ScaleForDpi(2, detail::WindowDpi(m_hHwnd)));
        int nX{};
        int nY{};
        int nWidth{};
        int nHeight{};
        if (m_tResizeMode == ResizeMode::pane)
        {
            const auto tLeft = FirstTabInGroup(0);
            if (!tLeft || *tLeft >= m_arPaneRects.size())
            {
                return;
            }
            nX = m_nResizePreviewPosition - nThickness / 2;
            nY = m_arPaneRects[*tLeft].top;
            nWidth = nThickness;
            nHeight = std::max(1L, m_arPaneRects[*tLeft].bottom - m_arPaneRects[*tLeft].top);
        }
        else
        {
            nX = 0;
            nY = m_nResizePreviewPosition - nThickness / 2;
            nWidth = std::max(1L, tClient.right);
            nHeight = nThickness;
        }
        POINT tOrigin{nX, nY};
        ClientToScreen(m_hHwnd, &tOrigin);
        SetWindowPos(
            m_hResizeGuide, HWND_TOPMOST, tOrigin.x, tOrigin.y, nWidth, nHeight, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(m_hResizeGuide, nullptr, FALSE);
        UpdateWindow(m_hResizeGuide);
    }

    void UpdateResize(POINT tPoint)
    {
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const int nMinimum = detail::ScaleForDpi(110, detail::WindowDpi(m_hHwnd));
        if (m_tResizeMode == ResizeMode::queue)
        {
            m_nQueueHeightOverride = std::clamp(
                m_nResizeQueueStart - static_cast<int>(tPoint.y - m_tResizeOrigin.y),
                nMinimum,
                std::max(nMinimum,
                         static_cast<int>(tClient.bottom) - detail::ScaleForDpi(180, detail::WindowDpi(m_hHwnd))));
            const int nPad = detail::ScaleForDpi(8, detail::WindowDpi(m_hHwnd));
            const int nGap = detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd));
            const int nNextPreview = static_cast<int>(tClient.bottom) - m_nQueueHeightOverride - nPad - nGap / 2;
            if (nNextPreview != m_nResizePreviewPosition)
            {
                m_nResizePreviewPosition = nNextPreview;
                ToggleResizeGuide();
            }
        }
        else if (m_tResizeMode == ResizeMode::pane && m_nResizeIndex + 1 < m_arResizeStartWeights.size())
        {
            const float fCombined = m_arResizeStartWeights[m_nResizeIndex] + m_arResizeStartWeights[m_nResizeIndex + 1];
            const float fFirst =
                std::clamp(m_arResizeStartWeights[m_nResizeIndex] + static_cast<float>(tPoint.x - m_tResizeOrigin.x),
                           static_cast<float>(nMinimum),
                           std::max(static_cast<float>(nMinimum), fCombined - nMinimum));
            m_arPaneWeights = m_arResizeStartWeights;
            m_arPaneWeights[m_nResizeIndex] = fFirst;
            m_arPaneWeights[m_nResizeIndex + 1] = fCombined - fFirst;
            const auto tLeft = FirstTabInGroup(0);
            if (tLeft && *tLeft < m_arPaneRects.size())
            {
                const int nNextPreview = m_arPaneRects[*tLeft].left + static_cast<int>(std::lround(fFirst));
                if (nNextPreview != m_nResizePreviewPosition)
                {
                    m_nResizePreviewPosition = nNextPreview;
                    ToggleResizeGuide();
                }
            }
        }
    }

    void EndResize()
    {
        ShowWindow(m_hResizeGuide, SW_HIDE);
        m_nResizePreviewPosition = -1;
        m_tResizeMode = ResizeMode::none;
        CommitLayoutNow();
        m_arResizeStartWeights.clear();
        if (GetCapture() == m_hHwnd)
        {
            ReleaseCapture();
        }
    }

    bool SetResizeCursor() const
    {
        POINT tPoint{};
        GetCursorPos(&tPoint);
        ScreenToClient(m_hHwnd, &tPoint);
        const auto [mode, index] = ResizeHandleAt(tPoint);
        (void)index;
        if (m_tResizeMode == ResizeMode::pane || mode == ResizeMode::pane)
        {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return true;
        }
        if (m_tResizeMode == ResizeMode::queue || mode == ResizeMode::queue)
        {
            SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
            return true;
        }
        return false;
    }

    bool OnCommand(const int nId, const int nNotification, const HWND hSender)
    {
        if (nId == detail::kFileMutationCancelId && nNotification == BN_CLICKED)
        {
            return CancelFileOperations();
        }
        if (nId == nKConcurrencyEditId)
        {
            if (nNotification == EN_CHANGE)
            {
                CommitConcurrencyEdit(false);
                return true;
            }
            if (nNotification == EN_KILLFOCUS)
            {
                CommitConcurrencyEdit(true);
                return true;
            }
        }
        if (nNotification == BN_CLICKED)
        {
            if (nId >= nKPaneTabCloseBaseId && nId < nKPaneTabCloseBaseId + static_cast<int>(m_arPanes.size()))
            {
                const std::size_t nIndex = static_cast<std::size_t>(nId - nKPaneTabCloseBaseId);
                if (!m_arPanes[nIndex].m_bLocal)
                {
                    PostMessageW(m_hHwnd, nKClosePaneMessage, static_cast<WPARAM>(m_arPanes[nIndex].m_tId), 0);
                }
                return true;
            }
            if (nId >= nKPaneTabBaseId && nId < nKPaneTabBaseId + static_cast<int>(m_arPanes.size()))
            {
                const std::size_t nIndex = static_cast<std::size_t>(nId - nKPaneTabBaseId);
                FocusPaneIndex(nIndex);
                return true;
            }
            for (Pane &tPane : m_arPanes)
            {
                if (tPane.m_hUpButton && hSender == tPane.m_hUpButton)
                {
                    NavigateParent(tPane);
                    return true;
                }
                if (hSender == tPane.m_hHiddenCheckbox)
                {
                    tPane.m_bShowHidden = !tPane.m_bShowHidden;
                    detail::SetSelfDrawnCheckboxChecked(tPane.m_hHiddenCheckbox, tPane.m_bShowHidden);

                    // 正在返回的旧目录结果仍按切换前的筛选状态构建。递增 generation
                    // 使旧结果失效，并立即以新状态重新枚举；应用层的远程加载器也会
                    // 取消同一窗格上一次尚未完成的 Reactor 任务。
                    tPane.m_bLoading = false;
                    tPane.NextLoadGeneration();
                    RequestList(tPane, tPane.m_tLocation);
                    return true;
                }
                if (hSender == tPane.m_hRefreshButton)
                {
                    if (tPane.m_tViewState.action != ViewRecoveryAction::None)
                    {
                        if (m_tPaneActionCallback)
                        {
                            m_tPaneActionCallback(tPane.m_tId, tPane.m_tViewState.action);
                        }
                    }
                    else
                    {
                        PostMessageW(m_hHwnd, nKRefreshPaneMessage, static_cast<WPARAM>(tPane.m_tId), 0);
                    }
                    return true;
                }
            }
            const auto tPane = std::find_if(m_arPanes.begin(),
                                            m_arPanes.end(),
                                            [hSender](const Pane &tItem)
                                            {
                                                return tItem.m_hCloseButton == hSender;
                                            });
            if (tPane != m_arPanes.end() && !tPane->m_bLocal)
            {
                PostMessageW(m_hHwnd, nKClosePaneMessage, static_cast<WPARAM>(tPane->m_tId), 0);
                return true;
            }
            if (nId == nKQueueClearId && m_pTransferManager)
            {
                try
                {
                    const std::size_t nRemoved = m_pTransferManager->clear_terminal();
                    m_arObservedTerminalJobs.clear();
                    RefreshQueue();
                    Report(nRemoved == 0 ? L"没有可清空的传输记录"
                                         : L"已清空 " + std::to_wstring(nRemoved) + L" 条传输记录");
                }
                catch (const std::exception &tError)
                {
                    Report(ExceptionText(tError));
                }
                return true;
            }
            const auto tSelected = SelectedQueueId();
            if (!tSelected || !m_pTransferManager)
            {
                if (nId >= nKQueuePauseId && nId <= nKQueueRetryId)
                {
                    Report(L"请先在队列中选择一个任务");
                    return true;
                }
            }
            else
            {
                try
                {
                    if (nId == nKQueuePauseId)
                    {
                        m_pTransferManager->pause(*tSelected);
                    }
                    else if (nId == nKQueueResumeId)
                    {
                        m_pTransferManager->resume(*tSelected);
                    }
                    else if (nId == nKQueueCancelId)
                    {
                        m_pTransferManager->cancel(*tSelected);
                    }
                    else if (nId == nKQueueRetryId)
                    {
                        m_pTransferManager->retry(*tSelected);
                    }
                    else
                    {
                        return false;
                    }
                    RefreshQueue();
                    return true;
                }
                catch (const std::exception &tError)
                {
                    Report(ExceptionText(tError));
                    return true;
                }
            }
        }
        return false;
    }

    LRESULT OnNotify(const NMHDR &tHeader, const LPARAM nPayload)
    {
        if (tHeader.hwndFrom == m_hQueueList)
        {
            if (tHeader.code == NM_DBLCLK)
            {
                const auto *pClick = reinterpret_cast<const NMITEMACTIVATE *>(nPayload);
                const int nVisibleRow = pClick ? pClick->iItem : table::SelectedRow(m_hQueueList);
                if (nVisibleRow >= 0 && ToggleQueueExpansion(static_cast<std::size_t>(nVisibleRow)))
                {
                    return 0;
                }
                if (nVisibleRow >= 0 && static_cast<std::size_t>(nVisibleRow) < m_arQueueRows.size() &&
                    !m_arQueueRows[static_cast<std::size_t>(nVisibleRow)].is_job())
                {
                    return 0;
                }
                const auto tSelected = SelectedQueueId();
                if (tSelected && m_pTransferManager)
                {
                    try
                    {
                        const auto tJob = m_pTransferManager->get(*tSelected);
                        if (tJob && tJob->state == transfer::TransferState::Paused)
                        {
                            m_pTransferManager->resume(*tSelected);
                        }
                        else if (tJob && tJob->state == transfer::TransferState::Running)
                        {
                            m_pTransferManager->pause(*tSelected);
                        }
                    }
                    catch (const std::exception &tError)
                    {
                        Report(ExceptionText(tError));
                    }
                }
            }
            if (tHeader.code == NM_RCLICK)
            {
                const auto *pClick = reinterpret_cast<const NMITEMACTIVATE *>(nPayload);
                if (pClick->iItem >= 0 && !table::IsRowSelected(m_hQueueList, pClick->iItem))
                {
                    table::SelectRow(m_hQueueList, pClick->iItem);
                }
                ShowQueueContextMenu();
            }
            return 0;
        }

        Pane *pPane = FindPaneByList(tHeader.hwndFrom);
        if (!pPane)
        {
            return 0;
        }
        if (tHeader.code == LVN_ITEMCHANGED)
        {
            return 0;
        }
        if (tHeader.code == NM_DBLCLK)
        {
            OpenSelectedDirectory(*pPane);
            return 0;
        }
        if (tHeader.code == LVN_BEGINDRAG)
        {
            BeginInternalDrag(*pPane);
            return 0;
        }
        if (tHeader.code == NM_RCLICK)
        {
            const auto *pClick = reinterpret_cast<const NMITEMACTIVATE *>(nPayload);
            if (pClick->iItem >= 0 && !table::IsRowSelected(pPane->m_hList, pClick->iItem))
            {
                table::SelectRow(pPane->m_hList, pClick->iItem);
            }
            m_tActivePaneId = pPane->m_tId;
            ShowPaneContextMenu(*pPane);
            return 0;
        }
        if (tHeader.code == NM_SETFOCUS)
        {
            m_tActivePaneId = pPane->m_tId;
        }
        return 0;
    }

    int FileIconFor(const FileRow &tRow)
    {
        if (tRow.directory)
        {
            return m_nFolderIcon;
        }
        if (tRow.local_shortcut && tRow.uri.is_local())
        {
            return SLink::ui::file_icons::IconForPath(FromUtf8(tRow.uri.path()));
        }
        return SLink::ui::file_icons::IconForFileName(tRow.name);
    }

    std::wstring
    PaneCellText(const TransferPaneId tPaneId, const std::size_t nRowIndex, const std::size_t nColumn) const
    {
        const Pane *pPane = FindPane(tPaneId);
        if (!pPane || nRowIndex >= pPane->m_arRows.size())
        {
            return {};
        }
        const FileRow &tRow = pPane->m_arRows[nRowIndex];
        const std::wstring *pText = &tRow.name;
        std::wstring sDisplayName;
        if (nColumn == 0 && tRow.local_shortcut && tRow.name.size() > 4)
        {
            sDisplayName = local_shortcut::DisplayName(tRow.name);
            pText = &sDisplayName;
        }
        switch (nColumn)
        {
        case 1:
            pText = &tRow.status;
            break;
        case 2:
            pText = &tRow.size;
            break;
        case 3:
            pText = &tRow.modified;
            break;
        case 4:
            pText = &tRow.permissions;
            break;
        case 5:
            pText = &tRow.owner;
            break;
        default:
            break;
        }
        return *pText;
    }

    static std::string QueueItemKey(const transfer::TransferId tJobId, const transfer::TransferItemId tItemId)
    {
        return detail::TransferQueueItemKey(tJobId, tItemId);
    }

    const transfer::TransferItemProgress *QueueItem(const QueueRow &tRow) const
    {
        if (tRow.is_job() || tRow.job_index >= m_arQueueJobs.size())
        {
            return nullptr;
        }
        const auto tCache = m_arQueueDetails.find(m_arQueueJobs[tRow.job_index].id);
        if (tCache == m_arQueueDetails.end())
        {
            return nullptr;
        }
        const auto tItem = tCache->second.m_arIndexes.find(tRow.item_id);
        return tItem == tCache->second.m_arIndexes.end() ? nullptr : &tCache->second.m_arItems[tItem->second];
    }

    std::wstring ServerDisplayName(const std::string_view sId) const
    {
        const auto tFound = std::ranges::find(m_arServerOptions, sId, &TransferServerOption::id);
        return tFound == m_arServerOptions.end() ? FromUtf8(sId) : tFound->label;
    }

    std::wstring DisplayEndpoint(const transfer::FileUri &tUri) const
    {
        if (tUri.is_local())
        {
            return FromUtf8(tUri.path());
        }
        return ServerDisplayName(tUri.authority()) + L":" + FromUtf8(tUri.path());
    }

    struct TQueueEndpoints
    {
        transfer::FileUri m_tLocalSide;
        transfer::FileUri m_tRemoteSide;
        std::wstring m_sDirection;
    };

    TQueueEndpoints ArrangeEndpoints(const transfer::FileUri &tSource, const transfer::FileUri &tTarget) const
    {
        if (tSource.is_local() && tTarget.is_sftp())
        {
            return {tSource, tTarget, L"→"};
        }
        if (tSource.is_sftp() && tTarget.is_local())
        {
            return {tTarget, tSource, L"←"};
        }
        return {tSource, tTarget, L"→"};
    }

    std::wstring QueueCellText(const std::size_t nRow, const std::size_t nColumn) const
    {
        if (nRow >= m_arQueueRows.size() || m_arQueueRows[nRow].job_index >= m_arQueueJobs.size())
        {
            return {};
        }
        const QueueRow &tVisible = m_arQueueRows[nRow];
        const transfer::TransferJob &tJob = m_arQueueJobs[tVisible.job_index];
        const transfer::TransferItemProgress *pItem = QueueItem(tVisible);
        const transfer::FileUri tSource = pItem ? pItem->source : tJob.spec.source;
        const transfer::FileUri tTarget =
            pItem ? pItem->target
                  : (tJob.effective_target.filename().empty() ? tJob.spec.target : tJob.effective_target);
        const std::uint64_t nTransferred = pItem ? pItem->bytes_transferred : tJob.bytes_transferred;
        const std::uint64_t nTotal = pItem ? pItem->bytes_total : tJob.bytes_total;
        transfer::TransferState tState = pItem ? pItem->state : tJob.state;
        if (pItem && tState == transfer::TransferState::Running && tJob.state != transfer::TransferState::Running)
        {
            tState = tJob.state;
        }
        const TQueueEndpoints tEndpoints = ArrangeEndpoints(tSource, tTarget);
        switch (nColumn)
        {
        case 0:
        {
            const std::string sName = tSource.filename();
            return sName.empty() ? FromUtf8(tSource.path()) : FromUtf8(sName);
        }
        case 1:
        {
            std::wstring sText;
            if (!pItem && tJob.source_is_directory && tState == transfer::TransferState::Running)
            {
                if (!tJob.discovery_complete)
                {
                    sText = L"扫描中 · 已发现 " + std::to_wstring(tJob.file_count) + L" 个文件";
                }
                else
                {
                    sText = L"传输中 · 已完成 " + std::to_wstring(tJob.completed_file_count) + L"/" +
                            std::to_wstring(tJob.file_count);
                }
            }
            else
            {
                sText = TransferStateText(tState);
            }
            const std::string &sError = pItem ? pItem->error : tJob.error;
            if (!sError.empty())
            {
                sText += L" · " + FromUtf8(sError);
            }
            return sText;
        }
        case 2:
            return PercentageText(nTransferred, nTotal);
        case 3:
            return TransferredSizeText(nTransferred, nTotal);
        case 4:
            return QueueSpeedText(tVisible, tState);
        case 5:
            return DisplayEndpoint(tEndpoints.m_tLocalSide);
        case 6:
            return tEndpoints.m_sDirection;
        case 7:
            return DisplayEndpoint(tEndpoints.m_tRemoteSide);
        default:
            return {};
        }
    }

    int QueueIcon(const std::size_t nRow) const
    {
        if (nRow >= m_arQueueRows.size() || m_arQueueRows[nRow].job_index >= m_arQueueJobs.size())
        {
            return -1;
        }
        const QueueRow &tVisible = m_arQueueRows[nRow];
        const auto *pItem = QueueItem(tVisible);
        const auto &tJob = m_arQueueJobs[tVisible.job_index];
        const bool bDirectory = pItem ? pItem->directory : tJob.source_is_directory;
        if (bDirectory)
        {
            return m_nFolderIcon;
        }
        const std::string sName = (pItem ? pItem->source : tJob.spec.source).filename();
        return SLink::ui::file_icons::IconForFileName(FromUtf8(sName));
    }

    std::optional<table::TreeCell> QueueTreeCell(const std::size_t nRow) const
    {
        if (nRow >= m_arQueueRows.size())
        {
            return std::nullopt;
        }
        const auto &tVisible = m_arQueueRows[nRow];
        return table::TreeCell{
            tVisible.depth, tVisible.expandable, tVisible.expanded, tVisible.last_sibling, tVisible.ancestor_lines};
    }

    std::optional<unsigned> QueueProgress(const std::size_t nRow, const std::size_t nColumn) const
    {
        if (nColumn != 2 || nRow >= m_arQueueRows.size() || m_arQueueRows[nRow].job_index >= m_arQueueJobs.size())
        {
            return std::nullopt;
        }
        const QueueRow &tVisible = m_arQueueRows[nRow];
        const auto *pItem = QueueItem(tVisible);
        const auto &tJob = m_arQueueJobs[tVisible.job_index];
        const std::uint64_t nTransferred = pItem ? pItem->bytes_transferred : tJob.bytes_transferred;
        const std::uint64_t nTotal = pItem ? pItem->bytes_total : tJob.bytes_total;
        return nTotal == 0 ? 0U : static_cast<unsigned>(std::min<std::uint64_t>(100, nTransferred * 100 / nTotal));
    }

    static void UpdateSpeedSample(QueueSpeedSample &tSample,
                                  const std::uint64_t nBytes,
                                  const transfer::TransferState tState,
                                  const std::chrono::steady_clock::time_point tNow)
    {
        if (tSample.m_tSampledAt == std::chrono::steady_clock::time_point{} || nBytes < tSample.m_nBytes)
        {
            tSample = {nBytes, 0.0, tNow};
            return;
        }
        const double fSeconds = std::chrono::duration<double>(tNow - tSample.m_tSampledAt).count();
        if (fSeconds < 0.1)
        {
            return;
        }
        const std::uint64_t nDelta = nBytes - tSample.m_nBytes;
        if (nDelta != 0 || tState == transfer::TransferState::Running)
        {
            const double fInstant = static_cast<double>(nDelta) / fSeconds;
            tSample.m_fBytesPerSecond =
                tSample.m_fBytesPerSecond <= 0.0 ? fInstant : tSample.m_fBytesPerSecond * 0.60 + fInstant * 0.40;
        }
        tSample.m_nBytes = nBytes;
        tSample.m_tSampledAt = tNow;
    }

    void UpdateQueueSpeeds(const std::unordered_set<transfer::TransferId> &arIds)
    {
        const auto tNow = std::chrono::steady_clock::now();
        for (const auto tId : arIds)
        {
            const auto tFound = m_arQueueJobIndexes.find(tId);
            if (tFound == m_arQueueJobIndexes.end())
            {
                continue;
            }
            const auto &tJob = m_arQueueJobs[tFound->second];
            UpdateSpeedSample(m_arQueueJobSpeeds[tJob.id], tJob.bytes_transferred, tJob.state, tNow);
            const auto tDetail = m_arQueueDetails.find(tJob.id);
            const auto tRunning = m_arQueueRunningVisibleItems.find(tJob.id);
            if (tDetail == m_arQueueDetails.end() || tRunning == m_arQueueRunningVisibleItems.end())
            {
                continue;
            }
            for (const auto tItemId : tRunning->second)
            {
                const auto tIndex = tDetail->second.m_arIndexes.find(tItemId);
                if (tIndex == tDetail->second.m_arIndexes.end())
                {
                    continue;
                }
                const auto &tItem = tDetail->second.m_arItems[tIndex->second];
                UpdateSpeedSample(m_tQueueItemSpeeds[tJob.id][tItem.id], tItem.bytes_transferred, tItem.state, tNow);
            }
        }
    }

    std::wstring QueueSpeedText(const QueueRow &tRow, const transfer::TransferState tState) const
    {
        if (tState != transfer::TransferState::Running)
        {
            return L"—";
        }
        const QueueSpeedSample *pSample{};
        if (tRow.job_index >= m_arQueueJobs.size())
        {
            return L"—";
        }
        const auto &tJob = m_arQueueJobs[tRow.job_index];
        if (tRow.is_job())
        {
            const auto tFound = m_arQueueJobSpeeds.find(tJob.id);
            if (tFound != m_arQueueJobSpeeds.end())
            {
                pSample = &tFound->second;
            }
        }
        else
        {
            const auto tJobSamples = m_tQueueItemSpeeds.find(tJob.id);
            if (tJobSamples != m_tQueueItemSpeeds.end())
            {
                const auto tFound = tJobSamples->second.find(tRow.item_id);
                if (tFound != tJobSamples->second.end())
                {
                    pSample = &tFound->second;
                }
            }
        }
        if (!pSample || pSample->m_fBytesPerSecond < 1.0)
        {
            return L"0 B/s";
        }
        const double fBounded =
            (std::min)(pSample->m_fBytesPerSecond, static_cast<double>((std::numeric_limits<std::uint64_t>::max)()));
        return detail::FormatFileSize(static_cast<std::uint64_t>(fBounded)) + L"/s";
    }

    std::optional<transfer::TransferId> SelectedQueueId() const
    {
        if (!m_hQueueList)
        {
            return std::nullopt;
        }
        const int nSelected = table::SelectedRow(m_hQueueList);
        if (nSelected < 0 || static_cast<std::size_t>(nSelected) >= m_arQueueRows.size())
        {
            return std::nullopt;
        }
        const QueueRow &tRow = m_arQueueRows[static_cast<std::size_t>(nSelected)];
        return tRow.job_index < m_arQueueJobs.size()
                   ? std::optional<transfer::TransferId>(m_arQueueJobs[tRow.job_index].id)
                   : std::nullopt;
    }

    void ShowQueueContextMenu()
    {
        HMENU hMenu = CreatePopupMenu();
        if (!hMenu)
        {
            return;
        }

        const auto tSelected = SelectedQueueId();
        std::optional<transfer::TransferJob> tJob;
        if (tSelected && m_pTransferManager)
        {
            try
            {
                tJob = m_pTransferManager->get(*tSelected);
            }
            catch (const std::exception &tError)
            {
                Report(ExceptionText(tError));
            }
        }
        const auto tEnabled = [](const bool bValue)
        {
            return bValue ? MF_ENABLED : MF_GRAYED;
        };
        const bool bUnfinished = tJob && tJob->state != transfer::TransferState::Completed &&
                                 tJob->state != transfer::TransferState::Failed &&
                                 tJob->state != transfer::TransferState::Cancelled;
        AppendMenuW(hMenu,
                    MF_STRING | tEnabled(tJob && tJob->state == transfer::TransferState::Running),
                    nKQueueContextPause,
                    L"暂停");
        AppendMenuW(hMenu,
                    MF_STRING | tEnabled(tJob && tJob->state == transfer::TransferState::Paused),
                    nKQueueContextResume,
                    L"恢复");
        AppendMenuW(hMenu, MF_STRING | tEnabled(bUnfinished), nKQueueContextCancel, L"取消任务");
        AppendMenuW(hMenu,
                    MF_STRING | tEnabled(tJob && (tJob->state == transfer::TransferState::Failed ||
                                                  tJob->state == transfer::TransferState::Cancelled)),
                    nKQueueContextRetry,
                    L"重试");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING | tEnabled(m_pTransferManager != nullptr), nKQueueContextClear, L"清空已结束记录");

        POINT tPoint{};
        GetCursorPos(&tPoint);
        const UINT nCommand =
            TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, tPoint.x, tPoint.y, 0, m_hHwnd, nullptr);
        DestroyMenu(hMenu);
        if (!nCommand || !m_pTransferManager)
        {
            return;
        }
        try
        {
            if (nCommand == nKQueueContextClear)
            {
                const std::size_t nRemoved = m_pTransferManager->clear_terminal();
                m_arObservedTerminalJobs.clear();
                Report(nRemoved == 0 ? L"没有可清空的传输记录"
                                     : L"已清空 " + std::to_wstring(nRemoved) + L" 条传输记录");
            }
            else if (tSelected)
            {
                if (nCommand == nKQueueContextPause)
                {
                    m_pTransferManager->pause(*tSelected);
                }
                else if (nCommand == nKQueueContextResume)
                {
                    m_pTransferManager->resume(*tSelected);
                }
                else if (nCommand == nKQueueContextCancel)
                {
                    m_pTransferManager->cancel(*tSelected);
                }
                else if (nCommand == nKQueueContextRetry)
                {
                    m_pTransferManager->retry(*tSelected);
                }
            }
            RefreshQueue();
        }
        catch (const std::exception &tError)
        {
            Report(ExceptionText(tError));
        }
    }

    void SyncConcurrencyEdit()
    {
        if (!m_hConcurrencyEdit)
        {
            return;
        }
        m_bUpdatingConcurrencyEdit = true;
        SetWindowTextW(m_hConcurrencyEdit, std::to_wstring(m_nConcurrencyValue).c_str());
        m_bUpdatingConcurrencyEdit = false;
    }

    void CommitConcurrencyEdit(const bool bRestoreInvalid)
    {
        if (!m_hConcurrencyEdit || m_bUpdatingConcurrencyEdit)
        {
            return;
        }
        wchar_t chText[3]{};
        GetWindowTextW(m_hConcurrencyEdit, chText, 3);
        const bool bValid = chText[0] >= L'1' && chText[0] <= L'8' && chText[1] == L'\0';
        if (!bValid)
        {
            if (bRestoreInvalid)
            {
                SyncConcurrencyEdit();
            }
            return;
        }
        const int nValue = chText[0] - L'0';
        if (nValue == m_nConcurrencyValue)
        {
            return;
        }
        try
        {
            if (m_pTransferManager)
            {
                m_pTransferManager->set_concurrency(static_cast<std::size_t>(nValue));
            }
            m_nConcurrencyValue = nValue;
        }
        catch (const std::exception &tError)
        {
            SyncConcurrencyEdit();
            Report(ExceptionText(tError));
        }
    }

    std::vector<transfer::FileUri> SelectedUris(const Pane &tPane) const
    {
        std::vector<transfer::FileUri> arResult;
        for (const int nIndex : table::SelectedRows(tPane.m_hList))
        {
            if (static_cast<std::size_t>(nIndex) >= tPane.m_arRows.size())
            {
                continue;
            }
            const FileRow &tRow = tPane.m_arRows[nIndex];
            if (tRow.transferable)
            {
                arResult.push_back(tRow.uri);
            }
        }
        return arResult;
    }

    FileRow *SelectedRow(Pane &tPane)
    {
        const int nSelected = table::SelectedRow(tPane.m_hList);
        if (nSelected < 0 || static_cast<std::size_t>(nSelected) >= tPane.m_arRows.size())
        {
            return nullptr;
        }
        return &tPane.m_arRows[nSelected];
    }

    transfer::FileUri DropBase(Pane &tPane, const POINT tScreenPoint)
    {
        POINT tPoint = tScreenPoint;
        ScreenToClient(tPane.m_hList, &tPoint);
        const int nIndex = table::HitTest(tPane.m_hList, tPoint);
        if (nIndex >= 0 && static_cast<std::size_t>(nIndex) < tPane.m_arRows.size())
        {
            const FileRow &tRow = tPane.m_arRows[nIndex];
            if (tRow.directory && tRow.transferable)
            {
                return tRow.uri;
            }
        }
        return tPane.m_tLocation;
    }

    [[nodiscard]] bool IsInternalDropAllowed(const transfer::FileUri &tTarget) const
    {
        if (m_arDragUris.empty())
        {
            return false;
        }
        for (const auto &tSource : m_arDragUris)
        {
            if (tSource == tTarget || tSource.parent() == tTarget)
            {
                return false;
            }
        }
        for (const auto &tDirectory : m_arDragDirectoryUris)
        {
            if (tDirectory.scheme() != tTarget.scheme() || tDirectory.authority() != tTarget.authority())
            {
                continue;
            }
            std::string sPrefix = tDirectory.path();
            if (sPrefix.empty() || sPrefix.back() != '/')
            {
                sPrefix.push_back('/');
            }
            if (tTarget.path().starts_with(sPrefix))
            {
                return false;
            }
        }
        return true;
    }

    void ClearInternalDragTarget()
    {
        if (m_tDragTargetPaneId && m_nDragTargetRow >= 0)
        {
            if (Pane *pPane = FindPane(*m_tDragTargetPaneId))
            {
                table::SetDropTargetRow(pPane->m_hList, -1);
            }
        }
        m_tDragTargetBase.reset();
        m_tDragTargetPaneId.reset();
        m_nDragTargetRow = -1;
        m_bDragDropAllowed = false;
    }

    void UpdateInternalDragTarget(const POINT tScreenPoint)
    {
        Pane *pTarget = FindPaneAtScreenPoint(tScreenPoint);
        std::optional<transfer::FileUri> tNextBase;
        std::optional<TransferPaneId> tNextPaneId;
        int nNextRow = -1;
        bool bNextAllowed = false;

        if (pTarget && !m_arDragUris.empty())
        {
            POINT tPoint = tScreenPoint;
            ScreenToClient(pTarget->m_hList, &tPoint);
            const int nIndex = table::HitTest(pTarget->m_hList, tPoint);
            transfer::FileUri tBase = pTarget->m_tLocation;
            if (nIndex >= 0 && static_cast<std::size_t>(nIndex) < pTarget->m_arRows.size())
            {
                const FileRow &tRow = pTarget->m_arRows[static_cast<std::size_t>(nIndex)];
                if (tRow.directory && tRow.transferable)
                {
                    tBase = tRow.uri;
                    nNextRow = nIndex;
                }
            }
            bNextAllowed = IsInternalDropAllowed(tBase);
            if (bNextAllowed)
            {
                tNextBase = std::move(tBase);
                tNextPaneId = pTarget->m_tId;
            }
        }

        const bool bTargetChanged = m_tDragTargetPaneId != tNextPaneId || m_nDragTargetRow != nNextRow;
        if (bTargetChanged && m_tDragTargetPaneId && m_nDragTargetRow >= 0)
        {
            if (Pane *pPrevious = FindPane(*m_tDragTargetPaneId))
            {
                table::SetDropTargetRow(pPrevious->m_hList, -1);
            }
        }
        m_tDragTargetBase = std::move(tNextBase);
        m_tDragTargetPaneId = tNextPaneId;
        m_nDragTargetRow = bNextAllowed ? nNextRow : -1;
        m_bDragDropAllowed = bNextAllowed;
        if (bTargetChanged && bNextAllowed && nNextRow >= 0)
        {
            table::SetDropTargetRow(pTarget->m_hList, nNextRow);
        }
        SetCursor(LoadCursorW(nullptr, m_bDragDropAllowed ? IDC_ARROW : IDC_NO));
    }

    void BeginInternalDrag(Pane &tPane)
    {
        m_arDragUris = SelectedUris(tPane);
        if (m_arDragUris.empty())
        {
            return;
        }
        m_arDragDirectoryUris.clear();
        for (const int nIndex : table::SelectedRows(tPane.m_hList))
        {
            if (nIndex >= 0 && static_cast<std::size_t>(nIndex) < tPane.m_arRows.size() &&
                tPane.m_arRows[static_cast<std::size_t>(nIndex)].directory &&
                tPane.m_arRows[static_cast<std::size_t>(nIndex)].transferable)
            {
                m_arDragDirectoryUris.push_back(tPane.m_arRows[static_cast<std::size_t>(nIndex)].uri);
            }
        }
        m_tActivePaneId = tPane.m_tId;
        // OLE 拖放循环同时服务桌面/Explorer 和本程序窗格；不再独占鼠标捕获。
        // 数据对象保存源快照，异步下载不依赖 Pane 或其 HWND。
        m_bShellDragActive = true;
        const auto tResult = m_tShellDrag.Run({m_arDragUris, m_arDragDirectoryUris});
        m_bShellDragActive = false;
        CancelInternalDrag();
        if (FAILED(tResult))
        {
            Report(L"无法拖出文件，请检查文件名、连接状态或系统资源");
        }
    }

    void CancelInternalDrag()
    {
        ClearInternalDragTarget();
        m_arDragUris.clear();
        m_arDragDirectoryUris.clear();
    }

    void CompleteInternalDrag(const POINT tScreenPoint)
    {
        UpdateInternalDragTarget(tScreenPoint);
        const std::vector<transfer::FileUri> arSources = m_arDragUris;
        const auto tTargetBase = m_tDragTargetBase;
        ClearInternalDragTarget();
        m_arDragUris.clear();
        m_arDragDirectoryUris.clear();
        if (!tTargetBase || arSources.empty())
        {
            return;
        }
        Enqueue(arSources, *tTargetBase);
    }

    void CopySelection(Pane &tPane)
    {
        m_arClipboardUris = SelectedUris(tPane);
        m_bClipboardMove = false;
        if (m_arClipboardUris.empty())
        {
            Report(L"没有可复制的文件");
            return;
        }

        const bool bAllLocal = std::all_of(m_arClipboardUris.begin(),
                                           m_arClipboardUris.end(),
                                           [](const transfer::FileUri &tUri)
                                           {
                                               return tUri.is_local();
                                           });
        if (bAllLocal)
        {
            bool bCopied{};
            try
            {
                std::vector<std::wstring> arPaths;
                arPaths.reserve(m_arClipboardUris.size());
                for (const auto &tUri : m_arClipboardUris)
                {
                    arPaths.push_back(FromUtf8(tUri.path()));
                }
                bCopied = detail::CopyFilePathsToClipboard(m_hHwnd, arPaths);
            }
            catch (...)
            {
            }
            if (!bCopied)
            {
                m_arClipboardUris.clear();
                Report(L"无法复制文件到剪贴板，请重试。");
                return;
            }
        }
        m_nClipboardSequence = GetClipboardSequenceNumber();
        Report(L"已复制 " + std::to_wstring(m_arClipboardUris.size()) + L" 个项目");
    }

    void CutSelection(Pane &tPane)
    {
        CopySelection(tPane);
        if (!m_arClipboardUris.empty())
        {
            m_bClipboardMove = true;
            Report(L"已剪切 " + std::to_wstring(m_arClipboardUris.size()) + L" 个项目");
        }
    }

    std::vector<transfer::FileUri> ClipboardSources()
    {
        if (!m_arClipboardUris.empty() && GetClipboardSequenceNumber() == m_nClipboardSequence)
        {
            return m_arClipboardUris;
        }
        m_arClipboardUris.clear();
        m_bClipboardMove = false;
        return detail::ReadClipboardFilePaths(m_hHwnd);
    }

    void PasteInto(Pane &tPane)
    {
        const bool bMove =
            m_bClipboardMove && !m_arClipboardUris.empty() && GetClipboardSequenceNumber() == m_nClipboardSequence;
        const auto tSources = ClipboardSources();
        if (tSources.empty())
        {
            Report(L"剪贴板中没有可传输的文件");
            return;
        }
        Enqueue(tSources, tPane.m_tLocation, bMove);
        if (bMove)
        {
            m_arClipboardUris.clear();
            m_bClipboardMove = false;
        }
    }

    void AcceptDroppedFiles(Pane &tPane, const HDROP hDrop)
    {
        std::vector<transfer::FileUri> arSources;
        const UINT nCount = DragQueryFileW(hDrop, 0xFFFFFFFFU, nullptr, 0);
        for (UINT nIndex = 0; nIndex < nCount; ++nIndex)
        {
            const UINT length = DragQueryFileW(hDrop, nIndex, nullptr, 0);
            std::wstring sPath(static_cast<std::size_t>(length) + 1, L'\0');
            DragQueryFileW(hDrop, nIndex, sPath.data(), length + 1);
            sPath.resize(length);
            arSources.push_back(transfer::FileUri::local(ToUtf8(sPath)));
        }
        POINT tPoint{};
        DragQueryPoint(hDrop, &tPoint);
        ClientToScreen(tPane.m_hList, &tPoint);
        DragFinish(hDrop);
        if (!arSources.empty())
        {
            Enqueue(arSources, DropBase(tPane, tPoint));
        }
    }

    bool VisibleTargetExists(const transfer::FileUri &tDirectory, const std::string_view sFilename) const
    {
        const std::wstring sName = FromUtf8(sFilename);
        for (const Pane &tPane : m_arPanes)
        {
            if (tPane.m_tLocation != tDirectory)
            {
                continue;
            }
            return std::any_of(tPane.m_arRows.begin(),
                               tPane.m_arRows.end(),
                               [&](const FileRow &tRow)
                               {
                                   if (tRow.name == L"..")
                                   {
                                       return false;
                                   }
                                   return tPane.m_bLocal ? _wcsicmp(tRow.name.c_str(), sName.c_str()) == 0
                                                         : tRow.name == sName;
                               });
        }
        return false;
    }

    void Enqueue(const std::vector<transfer::FileUri> &arSources,
                 const transfer::FileUri &tTargetDirectory,
                 const bool bMove = false)
    {
        if (!m_pTransferManager)
        {
            Report(L"传输管理器尚未绑定");
            return;
        }
        std::size_t nCount = 0;
        std::optional<TransferConflictChoice> tBatchChoice;
        for (const transfer::FileUri &tSource : arSources)
        {
            const std::string sName = tSource.filename();
            if (sName.empty())
            {
                continue;
            }
            const transfer::FileUri tTarget = tTargetDirectory.joined(sName);
            if (tTarget == tSource)
            {
                Report(L"源与目标路径相同，已跳过");
                continue;
            }
            TransferConflictChoice tChoice;
            if (VisibleTargetExists(tTargetDirectory, sName))
            {
                if (tBatchChoice)
                {
                    tChoice = *tBatchChoice;
                }
                else
                {
                    const auto tSelected = ShowTransferConflictDialog(
                        m_hHwnd, tSource, tTarget, DisplayEndpoint(tSource), DisplayEndpoint(tTarget));
                    if (!tSelected)
                    {
                        break;
                    }
                    tChoice = *tSelected;
                    if (tChoice.apply_all)
                    {
                        tBatchChoice = tChoice;
                    }
                }
            }
            try
            {
                transfer::TransferSpec tSpec;
                tSpec.source = tSource;
                tSpec.target = tTarget;
                tSpec.conflict = tChoice.policy;
                tSpec.move = bMove;
                tSpec.verify_sha256 = tChoice.verify_sha256;
                (void)m_pTransferManager->enqueue(std::move(tSpec));
                ++nCount;
            }
            catch (const std::exception &tError)
            {
                Report(ExceptionText(tError));
            }
        }
        if (nCount != 0)
        {
            Report(L"已加入 " + std::to_wstring(nCount) + L" 个传输任务");
            RefreshQueue();
        }
    }

    void ShowPaneContextMenu(Pane &tPane)
    {
        const std::vector<transfer::FileUri> arSelected = SelectedUris(tPane);
        HMENU hMenu = CreatePopupMenu();
        HMENU hTargets = CreatePopupMenu();
        HMENU hMoveTargets = CreatePopupMenu();
        HMENU hCreateMenu = CreatePopupMenu();
        if (!hMenu || !hTargets || !hMoveTargets || !hCreateMenu)
        {
            if (hMenu)
            {
                DestroyMenu(hMenu);
            }
            if (hTargets)
            {
                DestroyMenu(hTargets);
            }
            if (hMoveTargets)
            {
                DestroyMenu(hMoveTargets);
            }
            if (hCreateMenu)
            {
                DestroyMenu(hCreateMenu);
            }
            return;
        }

        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            const Pane &tTarget = m_arPanes[nIndex];
            std::wstring sLabel = tTarget.m_sTitle + L"  [" + PathText(tTarget.m_tLocation) + L"]";
            AppendMenuW(hTargets, MF_STRING, nKContextTransferBase + static_cast<UINT>(nIndex), sLabel.c_str());
            AppendMenuW(hMoveTargets, MF_STRING, nKContextMoveBase + static_cast<UINT>(nIndex), sLabel.c_str());
        }
        AppendMenuW(hMenu,
                    MF_POPUP | (arSelected.empty() || !m_pTransferManager ? MF_GRAYED : MF_ENABLED),
                    reinterpret_cast<UINT_PTR>(hTargets),
                    L"传输到");
        AppendMenuW(hMenu,
                    MF_POPUP | (arSelected.empty() || !m_pTransferManager ? MF_GRAYED : MF_ENABLED),
                    reinterpret_cast<UINT_PTR>(hMoveTargets),
                    L"移动到");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING, nKContextRefresh, L"刷新\tF5");
        AppendMenuW(hMenu, MF_STRING | (arSelected.empty() ? MF_GRAYED : MF_ENABLED), nKContextCopy, L"复制\tCtrl+C");
        AppendMenuW(hMenu, MF_STRING | (arSelected.empty() ? MF_GRAYED : MF_ENABLED), nKContextCut, L"剪切\tCtrl+X");
        AppendMenuW(hMenu,
                    MF_STRING |
                        ((!m_pTransferManager || (m_arClipboardUris.empty() && !IsClipboardFormatAvailable(CF_HDROP)))
                             ? MF_GRAYED
                             : MF_ENABLED),
                    nKContextPaste,
                    L"粘贴\tCtrl+V");
        const bool bCanCreate = tPane.m_pEndpoint && !tPane.m_bEndpointDisabled && !tPane.m_bShowingThisPc &&
                                (!tPane.m_bLocal || tPane.m_tLocation.path() != "/");
        AppendMenuW(hCreateMenu, MF_STRING, nKContextCreateDirectory, L"新建文件夹");
        AppendMenuW(hCreateMenu, MF_STRING, nKContextCreateFile, L"新建文件");
        AppendMenuW(
            hMenu, MF_POPUP | (bCanCreate ? MF_ENABLED : MF_GRAYED), reinterpret_cast<UINT_PTR>(hCreateMenu), L"新建");
        FileRow *pSelectedRow = SelectedRow(tPane);
        const bool bCanChangeItem =
            arSelected.size() == 1 && pSelectedRow && pSelectedRow->transferable && pSelectedRow->name != L"..";
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING | (bCanChangeItem ? MF_ENABLED : MF_GRAYED), nKContextRename, L"重命名\tF2");
        AppendMenuW(hMenu, MF_STRING | (bCanChangeItem ? MF_ENABLED : MF_GRAYED), nKContextPermissions, L"修改权限…");
        AppendMenuW(hMenu, MF_STRING | (arSelected.empty() ? MF_GRAYED : MF_ENABLED), nKContextDelete, L"删除\tDelete");

        bool bCanEdit = false;
        if (FileRow *pRow = pSelectedRow)
        {
            bCanEdit = !pRow->directory && pRow->transferable && pRow->uri.is_sftp() &&
                       static_cast<bool>(m_tRemoteEditCallback);
        }
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING | (bCanEdit ? MF_ENABLED : MF_GRAYED), nKContextRemoteEdit, L"远程编辑\tF4");

        POINT tPoint{};
        GetCursorPos(&tPoint);
        const UINT nCommand =
            TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, tPoint.x, tPoint.y, 0, m_hHwnd, nullptr);
        if (nCommand == nKContextRefresh)
        {
            RequestList(tPane, tPane.m_tLocation);
        }
        else if (nCommand == nKContextCopy)
        {
            CopySelection(tPane);
        }
        else if (nCommand == nKContextCut)
        {
            CutSelection(tPane);
        }
        else if (nCommand == nKContextPaste)
        {
            PasteInto(tPane);
        }
        else if (nCommand == nKContextDelete)
        {
            const std::wstring sPrompt = L"确定删除选中的 " + std::to_wstring(arSelected.size()) +
                                         L" 个项目吗？\n目录将递归删除，此操作无法撤销。";
            if (!arSelected.empty() &&
                ::SLink::ui::ShowMessageDialog(
                    m_hHwnd, sPrompt.c_str(), L"确认删除", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES)
            {
                RunMutation(
                    tPane,
                    arSelected,
                    [](transfer::IFileEndpoint &tEndpoint, const transfer::FileUri &tUri)
                    {
                        tEndpoint.remove(tUri, true);
                    },
                    L"已删除 " + std::to_wstring(arSelected.size()) + L" 个项目");
            }
        }
        else if (nCommand == nKContextRemoteEdit)
        {
            OpenSelectedRemoteFile(tPane);
        }
        else if (nCommand == nKContextRename)
        {
            RenameSelected(tPane);
        }
        else if (nCommand == nKContextPermissions)
        {
            ChangeSelectedPermissions(tPane);
        }
        else if (nCommand == nKContextCreateDirectory)
        {
            BeginCreate(tPane, true);
        }
        else if (nCommand == nKContextCreateFile)
        {
            BeginCreate(tPane, false);
        }
        else if (nCommand >= nKContextTransferBase && nCommand < nKContextTransferBase + m_arPanes.size())
        {
            const std::size_t nTargetIndex = nCommand - nKContextTransferBase;
            Enqueue(arSelected, m_arPanes[nTargetIndex].m_tLocation);
        }
        else if (nCommand >= nKContextMoveBase && nCommand < nKContextMoveBase + m_arPanes.size())
        {
            const std::size_t nTargetIndex = nCommand - nKContextMoveBase;
            Enqueue(arSelected, m_arPanes[nTargetIndex].m_tLocation, true);
        }
        DestroyMenu(hMenu);
    }

    std::wstring ValidateInlineName(const std::wstring_view sValue, const bool bLocalPath) const
    {
        if (sValue.empty())
        {
            return L"名称不能为空";
        }
        if (sValue == L"." || sValue == L"..")
        {
            return L"不能使用此名称";
        }
        if (sValue.find_first_of(L"/\\") != std::wstring_view::npos)
        {
            return L"名称不能包含 / 或 \\";
        }
        if (bLocalPath)
        {
            if (sValue.find_first_of(L"<>:\"|?*") != std::wstring_view::npos)
            {
                return L"本地名称包含 Windows 不允许的字符";
            }
            if (sValue.back() == L'.' || sValue.back() == L' ')
            {
                return L"本地名称不能以句点或空格结尾";
            }
        }
        return {};
    }

    std::wstring InlineEditText() const
    {
        if (!m_hInlineNameEdit)
        {
            return {};
        }
        const int length = GetWindowTextLengthW(m_hInlineNameEdit);
        std::wstring sValue(static_cast<std::size_t>(std::max(0, length)) + 1, L'\0');
        if (length > 0)
        {
            GetWindowTextW(m_hInlineNameEdit, sValue.data(), length + 1);
        }
        sValue.resize(static_cast<std::size_t>(std::max(0, length)));
        return sValue;
    }

    void CloseInlineEditWindow()
    {
        if (!m_hInlineNameEdit)
        {
            return;
        }
        m_bClosingInlineEdit = true;
        HWND hEdit = std::exchange(m_hInlineNameEdit, nullptr);
        RemoveWindowSubclass(hEdit, &InlineNameEditSubclass, nKInlineNameEditId);
        DestroyWindow(hEdit);
        m_bClosingInlineEdit = false;
    }

    void RemoveProvisionalRow(const TransferPaneId tPaneId, const std::size_t nRowIndex)
    {
        Pane *pPane = FindPane(tPaneId);
        if (!pPane || nRowIndex >= pPane->m_arRows.size())
        {
            return;
        }
        pPane->m_arRows.erase(pPane->m_arRows.begin() + static_cast<std::ptrdiff_t>(nRowIndex));
        table::SetRowCount(pPane->m_hList, pPane->m_arRows.size());
        table::ClearSelection(pPane->m_hList);
        table::Refresh(pPane->m_hList);
    }

    void CancelInlineEdit()
    {
        if (!m_hInlineNameEdit && m_tInlineEditMode == InlineEditMode::none)
        {
            return;
        }
        const InlineEditMode tMode = m_tInlineEditMode;
        const TransferPaneId tPaneId = m_tInlineEditPaneId;
        const std::size_t nRow = m_nInlineEditRow;
        m_tInlineEditMode = InlineEditMode::none;
        CloseInlineEditWindow();
        if (tMode == InlineEditMode::create_file || tMode == InlineEditMode::create_directory)
        {
            RemoveProvisionalRow(tPaneId, nRow);
        }
        m_sInlineEditOriginal.clear();
    }

    bool BeginInlineEdit(Pane &tPane,
                         const std::size_t nRowIndex,
                         const InlineEditMode tMode,
                         const transfer::FileUri &tSource,
                         const std::wstring_view sInitialName)
    {
        CancelInlineEdit();
        if (nRowIndex >= tPane.m_arRows.size())
        {
            return false;
        }

        // TableControl 会为文件拖动和框选捕获鼠标。F2 或右键重命名可能在捕获
        // 状态尚未完全结束时触发，因此创建行内 EDIT 前先释放表格捕获。
        if (GetCapture() == tPane.m_hList)
        {
            ReleaseCapture();
        }
        table::SelectRow(tPane.m_hList, static_cast<int>(nRowIndex));
        table::EnsureCellVisible(tPane.m_hList, nRowIndex, 0);
        const auto tCell = table::CellTextRect(tPane.m_hList, nRowIndex, 0);
        if (!tCell)
        {
            return false;
        }
        RECT tEditRect = *tCell;
        MapWindowPoints(tPane.m_hList, tPane.m_hContainer, reinterpret_cast<POINT *>(&tEditRect), 2);
        const int nInset = detail::ScaleForDpi(1, detail::WindowDpi(m_hHwnd));
        InflateRect(&tEditRect, nInset, -nInset);
        if (tEditRect.right - tEditRect.left < detail::ScaleForDpi(60, detail::WindowDpi(m_hHwnd)))
        {
            return false;
        }
        m_hInlineNameEdit =
            CreateWindowExW(0,
                            L"EDIT",
                            std::wstring(sInitialName).c_str(),
                            WS_CHILD | WS_TABSTOP | WS_BORDER | WS_CLIPSIBLINGS | ES_AUTOHSCROLL | ES_NOHIDESEL,
                            tEditRect.left,
                            tEditRect.top,
                            tEditRect.right - tEditRect.left,
                            tEditRect.bottom - tEditRect.top,
                            tPane.m_hContainer,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKInlineNameEditId)),
                            m_hInstance,
                            nullptr);
        if (!m_hInlineNameEdit)
        {
            return false;
        }
        m_tInlineEditMode = tMode;
        m_tInlineEditPaneId = tPane.m_tId;
        m_nInlineEditRow = nRowIndex;
        m_tInlineEditSource = tSource;
        m_sInlineEditOriginal.assign(sInitialName);
        detail::ApplySelfDrawnTheme(m_hInlineNameEdit);
        detail::SetControlFont(m_hInlineNameEdit, m_hFont);
        SetWindowSubclass(
            m_hInlineNameEdit, &InlineNameEditSubclass, nKInlineNameEditId, reinterpret_cast<DWORD_PTR>(this));
        SetWindowPos(
            m_hInlineNameEdit, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        const std::size_t nDot =
            tMode == InlineEditMode::rename ? m_sInlineEditOriginal.find_last_of(L'.') : std::wstring::npos;
        const LPARAM nSelectionEnd =
            nDot != std::wstring::npos && nDot != 0 ? static_cast<LPARAM>(nDot) : static_cast<LPARAM>(-1);
        SetFocus(m_hInlineNameEdit);
        // WM_SETFOCUS 可能调整插入光标，因此获得焦点后再按资源管理器方式选中
        // 文件基本名，保证选区可见且可以继续用鼠标调整。
        SendMessageW(m_hInlineNameEdit, EM_SETSEL, 0, nSelectionEnd);
        // 控件在完成主题、字体和选区初始化后才显示。此处同步刷新一次客户区和
        // 非客户区，避免选区要等到下一次鼠标移动才出现在屏幕上。
        RedrawWindow(m_hInlineNameEdit, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_UPDATENOW);
        return true;
    }

    void CommitInlineEdit()
    {
        if (!m_hInlineNameEdit || m_tInlineEditMode == InlineEditMode::none)
        {
            return;
        }
        Pane *pPane = FindPane(m_tInlineEditPaneId);
        if (!pPane)
        {
            CancelInlineEdit();
            return;
        }
        std::wstring sName = InlineEditText();
        const std::wstring sError = ValidateInlineName(sName, pPane->m_bLocal);
        if (!sError.empty())
        {
            Report(sError);
            MessageBeep(MB_ICONWARNING);
            SetFocus(m_hInlineNameEdit);
            SendMessageW(m_hInlineNameEdit, EM_SETSEL, 0, -1);
            return;
        }

        const InlineEditMode tMode = m_tInlineEditMode;
        const TransferPaneId tPaneId = m_tInlineEditPaneId;
        const std::size_t nRow = m_nInlineEditRow;
        const transfer::FileUri tSource = m_tInlineEditSource;
        if (tMode == InlineEditMode::rename && sName == m_sInlineEditOriginal)
        {
            CancelInlineEdit();
            return;
        }

        transfer::FileUri tTarget;
        try
        {
            tTarget = tMode == InlineEditMode::rename ? tSource.parent().joined(ToUtf8(sName))
                                                      : pPane->m_tLocation.joined(ToUtf8(sName));
        }
        catch (const std::exception &tException)
        {
            Report(ExceptionText(tException));
            return;
        }

        m_tInlineEditMode = InlineEditMode::none;
        CloseInlineEditWindow();
        if (tMode == InlineEditMode::create_file || tMode == InlineEditMode::create_directory)
        {
            RemoveProvisionalRow(tPaneId, nRow);
        }
        m_sInlineEditOriginal.clear();
        pPane = FindPane(tPaneId);
        if (!pPane)
        {
            return;
        }

        if (tMode == InlineEditMode::rename)
        {
            RunMutation(
                *pPane,
                {tSource},
                [tTarget](transfer::IFileEndpoint &tEndpoint, const transfer::FileUri &tFrom)
                {
                    tEndpoint.rename(tFrom, tTarget, false);
                },
                L"已重命名为 " + sName);
        }
        else if (tMode == InlineEditMode::create_directory)
        {
            RunMutation(
                *pPane,
                {tTarget},
                [](transfer::IFileEndpoint &tEndpoint, const transfer::FileUri &tUri)
                {
                    tEndpoint.mkdir(tUri, false);
                },
                L"已新建文件夹 " + sName);
        }
        else
        {
            RunMutation(
                *pPane,
                {tTarget},
                [](transfer::IFileEndpoint &tEndpoint, const transfer::FileUri &tUri)
                {
                    if (tEndpoint.exists(tUri))
                    {
                        throw std::runtime_error("Create file target already exists");
                    }
                    auto tOutput = tEndpoint.open_write(tUri, 0, true);
                    tOutput->flush();
                },
                L"已新建文件 " + sName);
        }
    }

    void RenameSelected(Pane &tPane)
    {
        const int nRowIndex = table::SelectedRow(tPane.m_hList);
        const FileRow *pSelected = SelectedRow(tPane);
        if (nRowIndex < 0 || !pSelected || !pSelected->transferable || pSelected->name == L"..")
        {
            Report(L"请选择一个要重命名的文件或文件夹");
            return;
        }
        const FileRow tRow = *pSelected;
        BeginInlineEdit(tPane, static_cast<std::size_t>(nRowIndex), InlineEditMode::rename, tRow.uri, tRow.name);
    }

    std::wstring UniqueNewName(const Pane &tPane, const std::wstring_view sBase) const
    {
        const auto tExists = [&tPane](const std::wstring_view sCandidate)
        {
            return std::ranges::any_of(tPane.m_arRows,
                                       [sCandidate, &tPane](const FileRow &tRow)
                                       {
                                           return tPane.m_bLocal ? _wcsicmp(tRow.name.c_str(),
                                                                            std::wstring(sCandidate).c_str()) == 0
                                                                 : tRow.name == sCandidate;
                                       });
        };
        if (!tExists(sBase))
        {
            return std::wstring(sBase);
        }
        for (unsigned nSuffix = 2; nSuffix < 10000; ++nSuffix)
        {
            std::wstring sCandidate = std::wstring(sBase) + L" (" + std::to_wstring(nSuffix) + L")";
            if (!tExists(sCandidate))
            {
                return sCandidate;
            }
        }
        return std::wstring(sBase) + L"-" + std::to_wstring(GetTickCount64());
    }

    void BeginCreate(Pane &tPane, const bool bDirectory)
    {
        CancelInlineEdit();
        if (!tPane.m_pEndpoint || tPane.m_bEndpointDisabled || tPane.m_bShowingThisPc ||
            (tPane.m_bLocal && tPane.m_tLocation.path() == "/"))
        {
            Report(L"当前目录不能新建项目");
            return;
        }
        const std::wstring sName = UniqueNewName(tPane, bDirectory ? L"新建文件夹" : L"新建文件");
        FileRow tProvisional;
        tProvisional.name = sName;
        tProvisional.status = bDirectory ? L"文件夹" : L"文件";
        tProvisional.directory = bDirectory;
        tProvisional.transferable = false;
        tProvisional.uri = tPane.m_tLocation.joined(ToUtf8(sName));
        const std::size_t nRow = tPane.m_arRows.size();
        tPane.m_arRows.push_back(std::move(tProvisional));
        table::SetRowCount(tPane.m_hList, tPane.m_arRows.size());
        table::Refresh(tPane.m_hList);
        if (!BeginInlineEdit(tPane,
                             nRow,
                             bDirectory ? InlineEditMode::create_directory : InlineEditMode::create_file,
                             tPane.m_arRows[nRow].uri,
                             sName))
        {
            RemoveProvisionalRow(tPane.m_tId, nRow);
        }
    }

    void ChangeSelectedPermissions(Pane &tPane)
    {
        const FileRow *pSelected = SelectedRow(tPane);
        if (!pSelected || !pSelected->transferable || pSelected->name == L"..")
        {
            Report(L"请选择一个文件或文件夹");
            return;
        }
        const FileRow tRow = *pSelected;
        const auto tChoice = ShowPermissionDialog(m_hHwnd, tRow.name, tRow.permission_bits, tRow.directory);
        if (!tChoice)
        {
            return;
        }
        const std::uint32_t nMode = tChoice->permissions;
        const bool bRecursive = tChoice->recursive;
        RunMutation(
            tPane,
            {tRow.uri},
            [nMode, bRecursive](transfer::IFileEndpoint &tEndpoint, const transfer::FileUri &tUri)
            {
                ApplyPermissions(tEndpoint, tUri, nMode, bRecursive);
            },
            L"权限已修改为 " + PermissionsText(nMode));
    }

    void OpenSelectedRemoteFile(Pane &tPane)
    {
        FileRow *pRow = SelectedRow(tPane);
        if (!pRow || pRow->directory || !pRow->transferable || !pRow->uri.is_sftp())
        {
            Report(L"请选择一个远程文件");
            return;
        }
        if (!m_tRemoteEditCallback)
        {
            Report(L"远程编辑器尚未绑定");
            return;
        }
        m_tRemoteEditCallback(pRow->uri);
    }

    void OpenSelectedDirectory(Pane &tPane)
    {
        FileRow *pRow = SelectedRow(tPane);
        if (pRow && !pRow->transferable && tPane.m_tViewState.action != ViewRecoveryAction::None)
        {
            if (m_tPaneActionCallback)
            {
                m_tPaneActionCallback(tPane.m_tId, tPane.m_tViewState.action);
            }
            return;
        }
        if (pRow && pRow->directory && pRow->transferable)
        {
            RequestList(tPane, pRow->uri);
            return;
        }
        if (!pRow || !pRow->local_shortcut || !pRow->transferable || !tPane.m_bLocal || !pRow->uri.is_local())
        {
            return;
        }

        const local_shortcut::Target tTarget = local_shortcut::Resolve(FromUtf8(pRow->uri.path()));
        if (tTarget.kind == local_shortcut::TargetKind::this_pc)
        {
            RequestList(tPane, transfer::FileUri::local("/"));
        }
        else if (tTarget.kind == local_shortcut::TargetKind::directory)
        {
            RequestList(tPane, transfer::FileUri::local(ToUtf8(tTarget.path)));
        }
        else
        {
            Report(L"该快捷方式的目标不是可进入的文件夹");
        }
    }

    void NavigateParent(Pane &tPane)
    {
        if (tPane.m_bShowingThisPc)
        {
            return;
        }
        RequestList(tPane, tPane.m_tLocation.parent());
    }

    void NavigateFromPathControl(Pane &tPane)
    {
        const int length = GetWindowTextLengthW(tPane.m_hPathControl);
        std::wstring sText(static_cast<std::size_t>(std::max(0, length)) + 1, L'\0');
        GetWindowTextW(tPane.m_hPathControl, sText.data(), length + 1);
        sText.resize(static_cast<std::size_t>(std::max(0, length)));
        try
        {
            if (tPane.m_bLocal)
            {
                if (sText.empty() || sText == L"此电脑")
                {
                    RequestList(tPane, transfer::FileUri::local("/"));
                }
                else
                {
                    RequestList(tPane, transfer::FileUri::local(ToUtf8(sText)));
                }
            }
            else
            {
                RequestList(tPane, tPane.m_tLocation.with_path(ToUtf8(sText.empty() ? L"/" : sText)));
            }
        }
        catch (const std::exception &tError)
        {
            Report(ExceptionText(tError));
            SetWindowTextW(tPane.m_hPathControl, PathText(tPane.m_tLocation).c_str());
        }
    }

    void InitializeColumns(const HWND hList) const
    {
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const std::array arColumns{
            table::Column{L"名称", detail::ScaleForDpi(220, nDpi), detail::ScaleForDpi(180, nDpi)},
            table::Column{L"状态", detail::ScaleForDpi(100, nDpi), detail::ScaleForDpi(78, nDpi)},
            table::Column{L"大小", detail::ScaleForDpi(88, nDpi), detail::ScaleForDpi(72, nDpi)},
            table::Column{L"修改时间", detail::ScaleForDpi(132, nDpi), detail::ScaleForDpi(112, nDpi)},
            table::Column{L"权限", detail::ScaleForDpi(92, nDpi), detail::ScaleForDpi(80, nDpi)},
            table::Column{L"所有者", detail::ScaleForDpi(110, nDpi), detail::ScaleForDpi(90, nDpi)}};
        table::SetColumns(hList, arColumns);
    }

    Pane MakePane(const TransferPaneId tId, const bool bLocal, std::wstring sTitle, transfer::FileUri tLocation)
    {
        Pane tPane;
        tPane.m_tId = tId;
        tPane.m_bLocal = bLocal;
        tPane.m_sTitle = std::move(sTitle);
        tPane.m_tLocation = std::move(tLocation);
        tPane.m_tHistory.Reset(tPane.m_tLocation);
        tPane.m_hContainer = CreateWindowExW(WS_EX_CONTROLPARENT,
                                             chKTransferPaneClass,
                                             L"",
                                             WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                                             0,
                                             0,
                                             0,
                                             0,
                                             m_hHwnd,
                                             nullptr,
                                             m_hInstance,
                                             nullptr);
        tPane.m_hTitleControl = CreateWindowExW(0,
                                                L"STATIC",
                                                tPane.m_sTitle.c_str(),
                                                WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                                0,
                                                0,
                                                0,
                                                0,
                                                tPane.m_hContainer,
                                                nullptr,
                                                m_hInstance,
                                                nullptr);
        tPane.m_hPathFrame = CreateWindowExW(0,
                                             chKTransferPathFrameClass,
                                             L"",
                                             WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                                             0,
                                             0,
                                             0,
                                             0,
                                             tPane.m_hContainer,
                                             nullptr,
                                             m_hInstance,
                                             nullptr);
        tPane.m_hPathControl = CreateWindowExW(0,
                                               L"EDIT",
                                               PathText(tPane.m_tLocation).c_str(),
                                               WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                               0,
                                               0,
                                               0,
                                               0,
                                               tPane.m_hPathFrame,
                                               nullptr,
                                               m_hInstance,
                                               nullptr);
        SendMessageW(tPane.m_hPathControl,
                     EM_SETMARGINS,
                     EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd)),
                                detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd))));
        tPane.m_hRefreshButton = CreateWindowExW(0,
                                                 L"STATIC",
                                                 detail::kRefreshGlyph,
                                                 WS_CHILD | WS_VISIBLE | SS_NOTIFY | SS_CENTER | SS_CENTERIMAGE,
                                                 0,
                                                 0,
                                                 0,
                                                 0,
                                                 tPane.m_hContainer,
                                                 nullptr,
                                                 m_hInstance,
                                                 nullptr);
        tPane.m_hHiddenCheckbox =
            CreateWindowExW(0,
                            L"BUTTON",
                            L"显示隐藏文件",
                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                            0,
                            0,
                            0,
                            0,
                            tPane.m_hContainer,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKPaneHiddenBaseId + m_arPanes.size())),
                            m_hInstance,
                            nullptr);
        detail::SetSelfDrawnCheckboxChecked(tPane.m_hHiddenCheckbox, tPane.m_bShowHidden);
        if (!bLocal)
        {
            tPane.m_hCloseButton = CreateWindowExW(0,
                                                   L"BUTTON",
                                                   L"×",
                                                   WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                                   0,
                                                   0,
                                                   0,
                                                   0,
                                                   tPane.m_hContainer,
                                                   nullptr,
                                                   m_hInstance,
                                                   nullptr);
        }
        // 行内重命名 EDIT 会与文件表格短暂重叠。WS_CLIPSIBLINGS 保证表格随后
        // 处理选择高亮或滚动重绘时，不会覆盖位于其上方的输入框。
        tPane.m_hList = table::Create(m_hInstance,
                                      tPane.m_hContainer,
                                      nKPaneListBaseId + static_cast<int>(m_arPanes.size()),
                                      false,
                                      WS_CLIPSIBLINGS);
        table::SetMarqueeSelection(tPane.m_hList, true);
        if (m_tFileIcons)
        {
            table::SetImageList(tPane.m_hList, m_tFileIcons);
        }
        InitializeColumns(tPane.m_hList);
        table::SetColumnFont(tPane.m_hList, 0, m_hFileNameFont);
        table::SetTextProvider(tPane.m_hList,
                               [this, tId](const std::size_t nRow, const std::size_t nColumn)
                               {
                                   return PaneCellText(tId, nRow, nColumn);
                               });
        table::SetImageProvider(tPane.m_hList,
                                [this, tId](const std::size_t nRow)
                                {
                                    Pane *pCurrent = FindPane(tId);
                                    return pCurrent && nRow < pCurrent->m_arRows.size()
                                               ? FileIconFor(pCurrent->m_arRows[nRow])
                                               : -1;
                                });
        table::SetHeaderClickHandler(tPane.m_hList,
                                     [this, tId](const std::size_t nColumn)
                                     {
                                         if (nColumn != 0 && nColumn != 3)
                                         {
                                             return;
                                         }
                                         Pane *pCurrent = FindPane(tId);
                                         if (!pCurrent)
                                         {
                                             return;
                                         }
                                         if (pCurrent->m_nSortColumn == nColumn)
                                         {
                                             pCurrent->m_bSortAscending = !pCurrent->m_bSortAscending;
                                         }
                                         else
                                         {
                                             pCurrent->m_nSortColumn = nColumn;
                                             // Newest files first is the useful initial direction for
                                             // modification time; names initially use A-to-Z.
                                             pCurrent->m_bSortAscending = nColumn == 0;
                                         }
                                         SortPaneRows(*pCurrent, true);
                                     });
        table::SetSortIndicator(tPane.m_hList, tPane.m_nSortColumn, tPane.m_bSortAscending);
        SetWindowSubclass(tPane.m_hList, &ControlSubclassProc, 1, reinterpret_cast<DWORD_PTR>(this));
        SetWindowSubclass(tPane.m_hPathControl, &ControlSubclassProc, 2, reinterpret_cast<DWORD_PTR>(this));
        SetWindowSubclass(tPane.m_hRefreshButton, &ControlSubclassProc, 4, reinterpret_cast<DWORD_PTR>(this));
        const auto tPaneId = tPane.m_tId;
        const auto tReceiveDrop =
            [this, tPaneId](const detail::ShellFileSelection &tSelection, POINT tPoint, bool bDrop)
        {
            if (!FindPane(tPaneId))
            {
                return false;
            }
            m_arDragUris = tSelection.sources;
            m_arDragDirectoryUris = tSelection.directories;
            UpdateInternalDragTarget(tPoint);
            const bool bAllowed = m_bDragDropAllowed && m_tDragTargetPaneId == tPaneId;
            if (bDrop && bAllowed)
            {
                CompleteInternalDrag(tPoint);
            }
            return bAllowed;
        };
        const auto tLeaveDrop = [this]
        {
            ClearInternalDragTarget();
        };
        const HRESULT tDropRegistered = m_tShellDrag.RegisterTarget(tPane.m_hList, tReceiveDrop, tLeaveDrop);
        (void)m_tShellDrag.RegisterTarget(tPane.m_hContainer, tReceiveDrop, tLeaveDrop);
        // OLE 未初始化时保留原有系统文件拖入兼容路径。
        DragAcceptFiles(tPane.m_hList, FAILED(tDropRegistered));
        for (HWND hControl : {tPane.m_hContainer,
                              tPane.m_hTitleControl,
                              tPane.m_hUpButton,
                              tPane.m_hPathFrame,
                              tPane.m_hPathControl,
                              tPane.m_hHiddenCheckbox,
                              tPane.m_hRefreshButton,
                              tPane.m_hCloseButton})
        {
            if (hControl)
            {
                detail::ApplySelfDrawnTheme(hControl);
                detail::SetControlFont(hControl, m_hFont);
            }
        }
        detail::SetControlFont(tPane.m_hList, m_hFont);
        table::ApplyTheme(tPane.m_hList);
        detail::SetControlFont(tPane.m_hTitleControl, m_hTitleFont);
        detail::SetControlFont(tPane.m_hPathControl, m_hPathFont);
        ShowWindow(tPane.m_hTitleControl, SW_HIDE);
        if (tPane.m_hCloseButton)
        {
            ShowWindow(tPane.m_hCloseButton, SW_HIDE);
        }
        return tPane;
    }

    struct TFileUriHash
    {
        std::size_t operator()(const transfer::FileUri &tUri) const noexcept
        {
            const auto tPath = std::hash<std::string_view>{}(tUri.path());
            const auto tAuthority = std::hash<std::string_view>{}(tUri.authority());
            return tPath ^ (tAuthority << 1) ^ static_cast<std::size_t>(tUri.scheme());
        }
    };

    struct TRowsView
    {
        std::unordered_set<transfer::FileUri, TFileUriHash> m_arSelected;
        std::optional<transfer::FileUri> m_tTopUri;
        table::ViewportPosition m_tViewport;
    };

    TRowsView CaptureRowsView(const Pane &tPane) const
    {
        TRowsView tView;
        tView.m_tViewport = table::GetViewportPosition(tPane.m_hList);
        if (tView.m_tViewport.top_row < tPane.m_arRows.size() && tPane.m_arRows[tView.m_tViewport.top_row].transferable)
        {
            tView.m_tTopUri = tPane.m_arRows[tView.m_tViewport.top_row].uri;
        }
        for (const int nRow : table::SelectedRows(tPane.m_hList))
        {
            if (nRow >= 0 && static_cast<std::size_t>(nRow) < tPane.m_arRows.size() &&
                tPane.m_arRows[nRow].transferable)
            {
                tView.m_arSelected.insert(tPane.m_arRows[nRow].uri);
            }
        }
        return tView;
    }

    void RestoreRowsView(Pane &tPane, TRowsView tView)
    {
        if (tView.m_arSelected.empty() && !tView.m_tTopUri)
        {
            table::SetSelectedRows(tPane.m_hList, {}, false);
            table::SetViewportPosition(tPane.m_hList, tView.m_tViewport);
            return;
        }
        std::vector<int> arSelected;
        for (std::size_t nIndex = 0; nIndex < tPane.m_arRows.size(); ++nIndex)
        {
            const auto &tRow = tPane.m_arRows[nIndex];
            if (!tRow.transferable)
            {
                continue;
            }
            if (tView.m_tTopUri && tRow.uri == *tView.m_tTopUri)
            {
                tView.m_tViewport.top_row = nIndex;
            }
            if (tView.m_arSelected.contains(tRow.uri))
            {
                arSelected.push_back(static_cast<int>(nIndex));
            }
        }
        table::SetSelectedRows(tPane.m_hList, arSelected, false);
        table::SetViewportPosition(tPane.m_hList, tView.m_tViewport);
    }

    void SetRows(Pane &tPane, std::vector<FileRow> arRows, const bool bPreserveView = false)
    {
        if (m_hInlineNameEdit && m_tInlineEditPaneId == tPane.m_tId)
        {
            CancelInlineEdit();
        }
        auto tView = bPreserveView ? CaptureRowsView(tPane) : TRowsView{};
        // 排序可能申请临时缓冲，必须在修改当前模型和冻结绘制前完成。
        detail::SortFileRows(arRows, tPane.m_nSortColumn, tPane.m_bSortAscending);
        const HWND hList = tPane.m_hList;
        const auto tPreviousCount = tPane.m_arRows.size();
        std::vector<FileRow> arRetired = std::move(tPane.m_arRows);
        tPane.m_arRows = std::move(arRows);
        try
        {
            table::ScopedRedraw tRedraw(hList);
            table::SetSortIndicator(hList, tPane.m_nSortColumn, tPane.m_bSortAscending);
            if (tPane.m_arRows.size() != tPreviousCount)
            {
                table::SetRowCount(hList, tPane.m_arRows.size());
            }
            try
            {
                RestoreRowsView(tPane, std::move(tView));
            }
            catch (...)
            {
                // 选区恢复分配失败时宁可清空，不能保留指向其他文件的旧行号。
                table::SetSelectedRows(hList, {}, false);
                throw;
            }
        }
        catch (...)
        {
            ReleaseRowsAsync(std::move(arRetired));
            throw;
        }
        ReleaseRowsAsync(std::move(arRetired));
    }

    void ReleaseRowsAsync(std::vector<FileRow> arRows)
    {
        if (arRows.size() < 256)
        {
            return;
        }
        try
        {
            (void)m_tBackgroundExecutor.Submit(
                [tRows = std::move(arRows)]() mutable
                {
                    std::vector<FileRow>().swap(tRows);
                });
        }
        catch (...)
        {
            // Falling back to destruction on this thread is safe.
        }
    }

    void PopulateThisPc(Pane &tPane)
    {
        tPane.m_bLoading = false;
        tPane.m_bShowingThisPc = true;
        tPane.m_tLocation = transfer::FileUri::local("/");
        SetWindowTextW(tPane.m_hPathControl, L"此电脑");
        std::vector<FileRow> arRows;
        wchar_t chDrives[512]{};
        const DWORD length = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(chDrives)), chDrives);
        const wchar_t *pDrive = chDrives;
        while (pDrive < chDrives + length && *pDrive)
        {
            FileRow tRow;
            tRow.name = pDrive;
            tRow.status = L"本地磁盘";
            tRow.directory = true;
            tRow.uri = transfer::FileUri::local(ToUtf8(pDrive));
            arRows.push_back(std::move(tRow));
            pDrive += wcslen(pDrive) + 1;
        }
        SetRows(tPane, std::move(arRows));
        if (m_tPaneNavigatedCallback)
        {
            m_tPaneNavigatedCallback(tPane.m_tId, tPane.m_tLocation);
        }
    }

    void PopulateUnboundRemote(Pane &tPane)
    {
        FileRow tRow;
        tRow.name = tPane.m_tViewState.message.empty() ? L"等待 SFTP 文件会话" : tPane.m_tViewState.message;
        tRow.status = tPane.m_tViewState.action == ViewRecoveryAction::Retry
                          ? L"双击重试"
                          : (tPane.m_tViewState.action == ViewRecoveryAction::ManageServer ? L"双击管理" : L"未连接");
        tRow.transferable = false;
        SetRows(tPane, {std::move(tRow)});
    }

    void ShowLoading(Pane &tPane)
    {
        tPane.m_tViewState = {ViewPhase::Loading, L"正在加载目录…", ViewRecoveryAction::None};
        FileRow tRow;
        tRow.name = L"正在加载目录…";
        tRow.status = L"读取中";
        tRow.transferable = false;
        SetRows(tPane, {std::move(tRow)});
    }

    void SortPaneRows(Pane &tPane, const bool bPreserveSelection)
    {
        auto tView = bPreserveSelection ? CaptureRowsView(tPane) : TRowsView{};

        detail::SortFileRows(tPane.m_arRows, tPane.m_nSortColumn, tPane.m_bSortAscending);

        table::SetSortIndicator(tPane.m_hList, tPane.m_nSortColumn, tPane.m_bSortAscending);
        if (!bPreserveSelection)
        {
            return;
        }
        RestoreRowsView(tPane, std::move(tView));
        table::Refresh(tPane.m_hList);
    }

    static void PostDirectoryResult(const std::weak_ptr<TAsyncLifetime> &pWeak,
                                    std::unique_ptr<DirectoryResult> pResult)
    {
        const auto tLifetime = pWeak.lock();
        if (!tLifetime)
        {
            return;
        }
        std::unique_ptr<DirectoryResult> pRetired;
        {
            std::scoped_lock tLock(tLifetime->mutex);
            if (!tLifetime->m_bAlive || !tLifetime->m_hWindow)
            {
                return;
            }
            const auto tSlot =
                std::ranges::find(tLifetime->m_arDirectories, pResult->m_tPaneId, &TDirectoryDelivery::m_tPaneId);
            if (tSlot == tLifetime->m_arDirectories.end() || tSlot->m_nGeneration != pResult->m_nGeneration)
            {
                return;
            }
            pRetired = std::move(tSlot->m_pResult);
            tSlot->m_pResult = std::move(pResult);
            if (tLifetime->m_bDirectoryNotificationPending)
            {
                return;
            }
            tLifetime->m_bDirectoryNotificationPending = true;
            if (!PostMessageW(tLifetime->m_hWindow, nKDirectoryResultMessage, 0, 0))
            {
                InvalidateRect(tLifetime->m_hWindow, nullptr, FALSE);
            }
        }
    }

    void RegisterDirectoryLoad(TransferPaneId tPaneId, std::uint64_t nGeneration)
    {
        std::unique_ptr<DirectoryResult> pRetired;
        {
            std::scoped_lock tLock(m_pAsyncLifetime->mutex);
            const auto tSlot =
                std::ranges::find(m_pAsyncLifetime->m_arDirectories, tPaneId, &TDirectoryDelivery::m_tPaneId);
            if (tSlot == m_pAsyncLifetime->m_arDirectories.end())
            {
                m_pAsyncLifetime->m_arDirectories.push_back({tPaneId, nGeneration, {}});
            }
            else
            {
                pRetired = std::move(tSlot->m_pResult);
                tSlot->m_nGeneration = nGeneration;
            }
        }
        if (pRetired)
        {
            ReleaseRowsAsync(std::move(pRetired->m_arRows));
        }
    }

    void DropDirectoryLoad(TransferPaneId tPaneId)
    {
        std::unique_ptr<DirectoryResult> pRetired;
        {
            std::scoped_lock tLock(m_pAsyncLifetime->mutex);
            const auto tSlot =
                std::ranges::find(m_pAsyncLifetime->m_arDirectories, tPaneId, &TDirectoryDelivery::m_tPaneId);
            if (tSlot != m_pAsyncLifetime->m_arDirectories.end())
            {
                pRetired = std::move(tSlot->m_pResult);
                m_pAsyncLifetime->m_arDirectories.erase(tSlot);
            }
        }
        if (pRetired)
        {
            ReleaseRowsAsync(std::move(pRetired->m_arRows));
        }
    }

    void DrainDirectoryResults()
    {
        const std::weak_ptr<TAsyncLifetime> pWeak = m_pAsyncLifetime;
        for (;;)
        {
            const auto tLifetime = pWeak.lock();
            if (!tLifetime)
            {
                return;
            }
            std::unique_ptr<DirectoryResult> pResult;
            {
                std::scoped_lock tLock(tLifetime->mutex);
                if (!tLifetime->m_bAlive || !tLifetime->m_hWindow)
                {
                    return;
                }
                const auto tSlot = std::ranges::find_if(tLifetime->m_arDirectories,
                                                        [](const auto &tDelivery)
                                                        {
                                                            return tDelivery.m_pResult != nullptr;
                                                        });
                if (tSlot == tLifetime->m_arDirectories.end())
                {
                    tLifetime->m_bDirectoryNotificationPending = false;
                    return;
                }
                pResult = std::move(tSlot->m_pResult);
            }
            ApplyDirectoryResult(std::move(pResult));
            // 上面的页面通知可以销毁Page；下轮只先验证独立生命周期，不能直接读this。
        }
    }

    static void PostMutationResult(const std::weak_ptr<TAsyncLifetime> &pWeak,
                                   const std::shared_ptr<TMutationResult> &pResult,
                                   bool bCompleted = true)
    {
        // summary的全部写入完成后才公开ready；UI只在acquire成功后读取结果。
        if (bCompleted)
        {
            pResult->m_bReady.store(true, std::memory_order_release);
        }
        const auto tLifetime = pWeak.lock();
        if (!tLifetime)
        {
            return;
        }
        std::scoped_lock tLock(tLifetime->mutex);
        if (!tLifetime->m_bAlive || !tLifetime->m_hWindow)
        {
            return;
        }
        if (tLifetime->m_bMutationNotificationPending)
        {
            return;
        }
        tLifetime->m_bMutationNotificationPending = true;
        // 消息只有唤醒作用。配额不足时结果仍由预登记槽持有，WM_PAINT会再次消费。
        if (!PostMessageW(tLifetime->m_hWindow, nKMutationResultMessage, 0, 0))
        {
            InvalidateRect(tLifetime->m_hWindow, nullptr, FALSE);
        }
    }

    bool RegisterMutation(const std::shared_ptr<TMutationResult> &pResult)
    {
        std::scoped_lock tLock(m_pAsyncLifetime->mutex);
        if (!m_pAsyncLifetime->m_bAlive)
        {
            return false;
        }
        const auto tFree = std::ranges::find_if(m_pAsyncLifetime->m_arMutations,
                                                [](const auto &tSlot)
                                                {
                                                    return !tSlot;
                                                });
        if (tFree == m_pAsyncLifetime->m_arMutations.end())
        {
            return false;
        }
        *tFree = pResult;
        return true;
    }

    void WithdrawMutation(const std::shared_ptr<TMutationResult> &pResult,
                          const std::uint64_t nPreviousId,
                          const TransferPaneId tPreviousPane)
    {
        if (!pResult)
        {
            return;
        }
        std::shared_ptr<TMutationResult> pDiscarded;
        {
            std::scoped_lock tLock(m_pAsyncLifetime->mutex);
            const auto tFound = std::ranges::find(m_pAsyncLifetime->m_arMutations, pResult);
            if (tFound != m_pAsyncLifetime->m_arMutations.end())
            {
                pDiscarded = std::move(*tFound);
            }
        }
        if (m_nActiveMutationId == pResult->m_nBatchId)
        {
            m_nActiveMutationId = nPreviousId;
            m_tActiveMutationPane = tPreviousPane;
        }
    }

    void DrainMutationResults()
    {
        std::array<std::shared_ptr<TMutationResult>, nKMaximumPendingMutations> arReady;
        std::shared_ptr<TMutationResult> pProgress;
        const std::weak_ptr<TAsyncLifetime> pWeak = m_pAsyncLifetime;
        {
            std::scoped_lock tLock(m_pAsyncLifetime->mutex);
            m_pAsyncLifetime->m_bMutationNotificationPending = false;
            for (std::size_t nIndex = 0; nIndex < arReady.size(); ++nIndex)
            {
                auto &tResult = m_pAsyncLifetime->m_arMutations[nIndex];
                if (tResult && tResult->m_bReady.load(std::memory_order_acquire))
                {
                    arReady[nIndex] = std::move(tResult);
                }
                else if (tResult && tResult->m_nBatchId == m_nActiveMutationId)
                {
                    pProgress = tResult;
                }
            }
        }
        if (pProgress)
        {
            const auto *pPane = FindPane(pProgress->m_tPaneId);
            if (pPane && pPane->m_pMutationEpoch->load(std::memory_order_acquire) == pProgress->m_nBindingGeneration)
            {
                const auto tDone = pProgress->m_nCompleted.load(std::memory_order_acquire);
                const auto tFailed = (std::min)(tDone, pProgress->m_tFailed.load(std::memory_order_acquire));
                const auto tCancelRequested = pProgress->m_bCancelRequested.load(std::memory_order_acquire);
                // WM_PAINT也负责补偿消息配额不足；数值不变时不能再次失效，形成绘制循环。
                const bool bChanged = tDone != pProgress->m_nShownCompleted || tFailed != pProgress->m_nShownFailed ||
                                      tCancelRequested != pProgress->m_bShownCancelRequested;
                if (bChanged)
                {
                    const auto tMessage = tCancelRequested ? L"正在取消，等待当前项目结束… " : L"正在处理 ";
                    const auto tText = std::wstring(tMessage) + std::to_wstring(tDone) + L"/" +
                                       std::to_wstring(pProgress->m_nTotal) + L" 项，失败 " + std::to_wstring(tFailed) +
                                       L" 项";
                    pProgress->m_nShownCompleted = tDone;
                    pProgress->m_nShownFailed = tFailed;
                    pProgress->m_bShownCancelRequested = tCancelRequested;
                    SaveStatus(tText, pProgress->m_nBatchId, pProgress->m_tPaneId);
                }
            }
        }
        for (auto &tResult : arReady)
        {
            if (!tResult)
            {
                continue;
            }
            const auto tLifetime = pWeak.lock();
            if (!tLifetime)
            {
                return;
            }
            {
                std::scoped_lock tLock(tLifetime->mutex);
                if (!tLifetime->m_bAlive || !tLifetime->m_hWindow)
                {
                    return;
                }
            }
            // 槽已从共享区取出；Paint/通知重入也不能重复应用同一结果。
            ApplyMutationResult(std::move(tResult));
        }
    }

    bool CancelFileOperations()
    {
        std::shared_ptr<TMutationResult> pResult;
        {
            std::scoped_lock tLock(m_pAsyncLifetime->mutex);
            for (const auto &tSlot : m_pAsyncLifetime->m_arMutations)
            {
                if (tSlot && tSlot->m_nBatchId == m_nActiveMutationId &&
                    !tSlot->m_bReady.load(std::memory_order_acquire))
                {
                    pResult = tSlot;
                    pResult->m_bCancelRequested.store(true, std::memory_order_release);
                    break;
                }
            }
        }
        if (!pResult)
        {
            return false;
        }
        PostMutationResult(m_pAsyncLifetime, pResult, false);
        return true;
    }

    bool HasCancellableMutation() const
    {
        if (m_nActiveMutationId == 0)
        {
            return false;
        }
        std::scoped_lock tLock(m_pAsyncLifetime->mutex);
        for (const auto &tSlot : m_pAsyncLifetime->m_arMutations)
        {
            if (tSlot && tSlot->m_nBatchId == m_nActiveMutationId && !tSlot->m_bReady.load(std::memory_order_acquire) &&
                !tSlot->m_bCancelRequested.load(std::memory_order_acquire))
            {
                return true;
            }
        }
        return false;
    }

    static std::shared_ptr<void> BeginAsyncWork(const std::weak_ptr<TAsyncLifetime> &pWeak) noexcept
    {
        try
        {
            const auto tLifetime = pWeak.lock();
            if (!tLifetime)
            {
                return {};
            }
            std::scoped_lock tLock(tLifetime->mutex);
            if (!tLifetime->m_bAlive)
            {
                return {};
            }
            return tLifetime->m_tActivity.Track();
        }
        catch (...)
        {
            return {};
        }
    }

    void RunMutation(Pane &tPane,
                     std::vector<transfer::FileUri> arUris,
                     std::function<void(transfer::IFileEndpoint &, const transfer::FileUri &)> tOperation,
                     std::wstring sSuccess)
    {
        if (!tPane.m_pEndpoint || tPane.m_bEndpointDisabled || arUris.empty())
        {
            Report(L"没有可操作的文件");
            return;
        }
        const auto tEndpoint = tPane.m_pEndpoint;
        const auto tEpoch = tPane.m_pMutationEpoch;
        const auto tBindingGeneration = tEpoch->load(std::memory_order_acquire);
        const auto tLocation = tPane.m_tLocation;
        const auto tTotal = arUris.size();
        const TransferPaneId tPaneId = tPane.m_tId;
        const std::weak_ptr<TAsyncLifetime> pWeak = m_pAsyncLifetime;
        const auto tWork = BeginAsyncWork(pWeak);
        if (!tWork)
        {
            return;
        }
        std::shared_ptr<TMutationResult> pResult;
        const auto tPreviousMutationId = m_nActiveMutationId;
        const auto tPreviousMutationPane = m_tActiveMutationPane;
        try
        {
            pResult = std::make_shared<TMutationResult>();
            pResult->m_nBatchId = m_nNextMutationId++;
            pResult->m_tPaneId = tPaneId;
            pResult->m_nBindingGeneration = tBindingGeneration;
            pResult->m_tLocation = tLocation;
            pResult->m_sSuccess.assign(sSuccess.substr(0, 512));
            pResult->m_nTotal = tTotal;
            if (!RegisterMutation(pResult))
            {
                Report(L"等待中的文件操作较多，请完成后重试");
                return;
            }
            // 状态构造/布局可分配内存，必须在工作入队前完成；入队后不能撤回结果槽。
            SaveStatus(L"正在处理 0/" + std::to_wstring(tTotal) + L" 项…", pResult->m_nBatchId, tPaneId);
            const bool bSubmitted = m_tBackgroundExecutor.Submit(
                [pWeak,
                 tWork,
                 tEndpoint,
                 tEpoch,
                 tBindingGeneration,
                 pResult,
                 tUris = std::move(arUris),
                 tOperation = std::move(tOperation)]() mutable
                {
                    core::PerfScope tTiming("transfer_mutation");
                    auto tLastProgress = std::chrono::steady_clock::now();
                    try
                    {
                        pResult->m_tSummary = detail::RunFileMutationBatch(
                            *tEndpoint,
                            tUris,
                            tOperation,
                            [&]
                            {
                                return pResult->m_bCancelRequested.load(std::memory_order_acquire) ||
                                       tEpoch->load(std::memory_order_acquire) != tBindingGeneration;
                            },
                            [&](const detail::FileMutationSummary &tSummary)
                            {
                                pResult->m_tFailed.store(tSummary.failed, std::memory_order_release);
                                pResult->m_nCompleted.store(tSummary.succeeded + tSummary.failed,
                                                            std::memory_order_release);
                                const auto tNow = std::chrono::steady_clock::now();
                                if (tNow - tLastProgress >= std::chrono::milliseconds(100))
                                {
                                    tLastProgress = tNow;
                                    PostMutationResult(pWeak, pResult, false);
                                }
                            });
                    }
                    catch (...)
                    {
                        // OOM等不能让已执行文件操作的槽永远停在未完成状态。
                        pResult->m_bUnexpectedFailure = true;
                    }
                    PostMutationResult(pWeak, pResult);
                });
            if (!bSubmitted)
            {
                WithdrawMutation(pResult, tPreviousMutationId, tPreviousMutationPane);
                Report(L"文件操作后台执行器已停止");
            }
        }
        catch (const std::exception &tError)
        {
            WithdrawMutation(pResult, tPreviousMutationId, tPreviousMutationPane);
            Report(ExceptionText(tError));
        }
        catch (...)
        {
            WithdrawMutation(pResult, tPreviousMutationId, tPreviousMutationPane);
            Report(L"无法启动文件操作任务");
        }
    }

    void NavigateHistory(Pane &tPane, const bool bForward)
    {
        tPane.m_tHistory.Navigate(bForward,
                                  [this, &tPane](const transfer::FileUri &tTarget)
                                  {
                                      return RequestList(tPane, tTarget);
                                  });
    }

    bool RequestList(Pane &tPane, transfer::FileUri tLocation)
    {
        // 步骤 1：处理无需 I/O 的特殊入口，并校验端点/URI 匹配关系。重复刷新同一正在
        // 加载的目录直接复用当前请求，避免连续点击刷新造成任务排队。
        if (!m_hHwnd)
        {
            return false;
        }
        if (tPane.m_bLoading && tPane.m_tLocation == tLocation && !tPane.m_bEndpointDisabled)
        {
            return true;
        }
        if (tPane.m_bLocal && tLocation.is_local() && tLocation.path() == "/")
        {
            tPane.m_tHistory.Record(tPane.m_tLocation, tLocation);
            tPane.NextLoadGeneration();
            PopulateThisPc(tPane);
            return true;
        }
        if (!tPane.m_pEndpoint || tPane.m_bEndpointDisabled)
        {
            PopulateUnboundRemote(tPane);
            Report(L"该面板尚未绑定文件端点");
            return false;
        }
        if (!tPane.m_pEndpoint->accepts(tLocation))
        {
            Report(L"文件端点与目标路径不匹配");
            return false;
        }

        // 步骤 2：先更新路径显示和 generation，再启动异步枚举。旧请求即使稍后完成，
        // 应用结果时也会因 generation 不匹配被丢弃。
        const bool bLocationChanged = tPane.m_tLocation != tLocation;
        tPane.m_tHistory.Record(tPane.m_tLocation, tLocation);
        tPane.m_tLocation = tLocation;
        tPane.m_bShowingThisPc = false;
        tPane.m_bLoading = true;
        tPane.m_tViewState = {ViewPhase::Loading, L"正在加载目录…", ViewRecoveryAction::None};
        const std::uint64_t nGeneration = tPane.NextLoadGeneration();
        const auto tEpoch = tPane.m_pLoadEpoch;
        try
        {
            RegisterDirectoryLoad(tPane.m_tId, nGeneration);
        }
        catch (...)
        {
            tPane.m_bLoading = false;
            Report(L"无法登记目录加载任务");
            return false;
        }
        SetWindowTextW(tPane.m_hPathControl, PathText(tLocation).c_str());
        if (tPane.m_arRows.empty() || bLocationChanged)
        {
            ShowLoading(tPane);
        }

        const TransferPaneId tPaneId = tPane.m_tId;
        const bool bShowHidden = tPane.m_bShowHidden;
        const auto tEndpoint = tPane.m_pEndpoint;
        const std::weak_ptr<TAsyncLifetime> pWeak = m_pAsyncLifetime;
        // 步骤 3：枚举完成后仍不直接修改 HWND；先在共享后台池整理、排序和转换行快照，
        // 再通过窗口消息交回 UI，避免十万项目录处理卡住绘制。
        DirectoryListCompletion tCompletion =
            [this, pWeak, tEpoch, tPaneId, nGeneration, tLocation, bShowHidden](
                std::vector<transfer::DirectoryEntry> arEntries, std::wstring sError) mutable
        {
            if (tEpoch->load(std::memory_order_acquire) != nGeneration)
            {
                return;
            }
            const auto tWork = BeginAsyncWork(pWeak);
            if (!tWork)
            {
                return;
            }
            try
            {
                const bool bSubmitted =
                    m_tBackgroundExecutor.SubmitLatest("directory-" + std::to_string(tPaneId),
                                                       [pWeak,
                                                        tEpoch,
                                                        tWork,
                                                        tPaneId,
                                                        nGeneration,
                                                        tLocation,
                                                        bShowHidden,
                                                        tEntries = std::move(arEntries),
                                                        tError = std::move(sError)]() mutable
                                                       {
                                                           if (tEpoch->load(std::memory_order_acquire) != nGeneration)
                                                           {
                                                               return;
                                                           }
                                                           auto tResult = std::make_unique<DirectoryResult>();
                                                           tResult->m_tPaneId = tPaneId;
                                                           tResult->m_nGeneration = nGeneration;
                                                           tResult->m_tLocation = tLocation;
                                                           tResult->m_sError = std::move(tError);
                                                           if (tResult->m_sError.empty())
                                                           {
                                                               try
                                                               {
                                                                   tResult->m_arRows = detail::PrepareDirectoryRows(
                                                                       tLocation, std::move(tEntries), bShowHidden);
                                                               }
                                                               catch (const std::exception &tPrepareError)
                                                               {
                                                                   tResult->m_sError = ExceptionText(tPrepareError);
                                                               }
                                                               catch (...)
                                                               {
                                                                   tResult->m_sError = L"整理目录结果时发生未知错误";
                                                               }
                                                           }
                                                           PostDirectoryResult(pWeak, std::move(tResult));
                                                       });
                (void)bSubmitted;
            }
            catch (const std::exception &tThreadError)
            {
                auto tResult = std::make_unique<DirectoryResult>();
                tResult->m_tPaneId = tPaneId;
                tResult->m_nGeneration = nGeneration;
                tResult->m_tLocation = tLocation;
                tResult->m_sError = ExceptionText(tThreadError);
                PostDirectoryResult(pWeak, std::move(tResult));
            }
            catch (...)
            {
                auto tResult = std::make_unique<DirectoryResult>();
                tResult->m_tPaneId = tPaneId;
                tResult->m_nGeneration = nGeneration;
                tResult->m_tLocation = tLocation;
                tResult->m_sError = L"无法启动目录结果处理任务";
                PostDirectoryResult(pWeak, std::move(tResult));
            }
        };

        // 步骤 4：SFTP 必须交给应用安装的 Reactor 异步枚举器；本地目录才允许使用页面
        // 工作池直接调用 endpoint->list，确保 libssh2 句柄不会逃离所属线程。
        if (m_tAsyncDirectoryList && tLocation.is_sftp())
        {
            try
            {
                m_tAsyncDirectoryList(tPaneId, tEndpoint, tLocation, tCompletion);
            }
            catch (const std::exception &tError)
            {
                tCompletion({}, ExceptionText(tError));
            }
            catch (...)
            {
                tCompletion({}, L"目录加载调度失败");
            }
            return true;
        }

        if (tLocation.is_sftp())
        {
            tCompletion({}, L"SFTP 目录需要绑定 NetworkReactor 异步目录加载器");
            return false;
        }

        const auto tWork = BeginAsyncWork(pWeak);
        if (!tWork)
        {
            tPane.m_bLoading = false;
            return false;
        }
        try
        {
            const bool bSubmitted = m_tBackgroundExecutor.SubmitLatest(
                "directory-" + std::to_string(tPaneId),
                [pWeak, tEndpoint, tEpoch, tPaneId, nGeneration, tLocation, bShowHidden, tWork]() mutable
                {
                    if (tEpoch->load(std::memory_order_acquire) != nGeneration)
                    {
                        return;
                    }
                    auto tResult = std::make_unique<DirectoryResult>();
                    tResult->m_tPaneId = tPaneId;
                    tResult->m_nGeneration = nGeneration;
                    tResult->m_tLocation = tLocation;
                    try
                    {
                        auto tEntries = tEndpoint->list(tLocation);
                        if (tEpoch->load(std::memory_order_acquire) != nGeneration)
                        {
                            return;
                        }
                        tResult->m_arRows = detail::PrepareDirectoryRows(tLocation, std::move(tEntries), bShowHidden);
                    }
                    catch (const std::exception &tError)
                    {
                        tResult->m_sError = ExceptionText(tError);
                    }
                    catch (...)
                    {
                        tResult->m_sError = L"读取目录时发生未知错误";
                    }
                    PostDirectoryResult(pWeak, std::move(tResult));
                });
            if (!bSubmitted)
            {
                tPane.m_bLoading = false;
                Report(L"目录后台执行器已停止");
                return false;
            }
        }
        catch (...)
        {
            tPane.m_bLoading = false;
            Report(L"无法启动本地目录加载任务");
            return false;
        }
        return true;
    }

    void RefreshPaneNow(const TransferPaneId tPaneId)
    {
        Pane *pPane = FindPane(tPaneId);
        if (!pPane || pPane->m_bLoading)
        {
            return;
        }
        RequestList(*pPane, pPane->m_tLocation);
    }

    void ApplyDirectoryResult(std::unique_ptr<DirectoryResult> pResult)
    {
        if (!pResult)
        {
            return;
        }
        Pane *pPane = FindPane(pResult->m_tPaneId);
        if (!pPane || pResult->m_nGeneration != pPane->m_nLoadGeneration)
        {
            ReleaseRowsAsync(std::move(pResult->m_arRows));
            return;
        }
        pPane->m_bLoading = false;
        if (!pResult->m_sError.empty())
        {
            pPane->m_tViewState = {ViewPhase::Error, pResult->m_sError, ViewRecoveryAction::Retry};
            FileRow tError;
            tError.name = pResult->m_sError;
            tError.status = L"双击重试";
            tError.transferable = false;
            SetRows(*pPane, {std::move(tError)});
            return;
        }

        const bool bEmptyDirectory =
            pResult->m_arRows.empty() || (pResult->m_arRows.size() == 1 && pResult->m_arRows.front().name == L"..");
        pPane->m_tViewState = {bEmptyDirectory ? ViewPhase::Empty : ViewPhase::Ready,
                               bEmptyDirectory ? L"文件夹为空" : L"",
                               ViewRecoveryAction::None};
        if (bEmptyDirectory)
        {
            FileRow tEmpty;
            tEmpty.name = L"文件夹为空";
            tEmpty.transferable = false;
            pResult->m_arRows.push_back(std::move(tEmpty));
        }

        const bool bSameRows = detail::SameFileRows(pPane->m_arRows, pResult->m_arRows);
        if (!bSameRows)
        {
            SetRows(*pPane, std::move(pResult->m_arRows), true);
        }
        if (m_tPaneNavigatedCallback)
        {
            m_tPaneNavigatedCallback(pPane->m_tId, pPane->m_tLocation);
        }
    }

    void ApplyMutationResult(std::shared_ptr<TMutationResult> pResult)
    {
        if (!pResult)
        {
            return;
        }
        Pane *pPane = FindPane(pResult->m_tPaneId);
        if (!pPane || pPane->m_pMutationEpoch->load(std::memory_order_acquire) != pResult->m_nBindingGeneration)
        {
            if (m_nActiveMutationId == pResult->m_nBatchId)
            {
                m_nActiveMutationId = 0;
                m_tActiveMutationPane = 0;
                SaveStatus(L"文件操作已取消");
            }
            return;
        }
        const auto &tSummary = pResult->m_tSummary;
        std::wstring sMessage;
        if (pResult->m_bUnexpectedFailure)
        {
            sMessage = L"文件操作未能正常结束，请刷新检查实际结果";
        }
        else if (tSummary.cancelled)
        {
            sMessage = L"文件操作已取消：成功 " + std::to_wstring(tSummary.succeeded) + L" 项，失败 " +
                       std::to_wstring(tSummary.failed) + L" 项；已完成的操作不会撤销";
        }
        else if (tSummary.failed != 0)
        {
            sMessage = L"文件操作完成：成功 " + std::to_wstring(tSummary.succeeded) + L" 项，失败 " +
                       std::to_wstring(tSummary.failed) + L" 项；" + tSummary.first_error;
        }
        else if (!pResult->m_sSuccess.empty())
        {
            sMessage = pResult->m_sSuccess;
        }
        // 外部状态回调可以关闭/重绑定窗格，甚至销毁整个Page。只在本路径复制回调，
        // 返回后先验证独立生命周期，再重新找Pane，绝不沿用回调前的裸指针。
        const std::weak_ptr<TAsyncLifetime> pWeak = m_pAsyncLifetime;
        const auto tCallback = m_tStatusCallback;
        const bool bOwnsStatus = m_nActiveMutationId == pResult->m_nBatchId;
        if (bOwnsStatus)
        {
            m_nActiveMutationId = 0;
            m_tActiveMutationPane = 0;
        }
        if (bOwnsStatus && !sMessage.empty())
        {
            SaveStatus(sMessage);
        }
        if (bOwnsStatus && tCallback && !sMessage.empty())
        {
            tCallback(std::move(sMessage));
        }
        const auto tLifetime = pWeak.lock();
        if (!tLifetime)
        {
            return;
        }
        {
            std::scoped_lock tLock(tLifetime->mutex);
            if (!tLifetime->m_bAlive || !tLifetime->m_hWindow)
            {
                return;
            }
        }
        pPane = FindPane(pResult->m_tPaneId);
        if (!pPane || pPane->m_pMutationEpoch->load(std::memory_order_acquire) != pResult->m_nBindingGeneration)
        {
            return;
        }
        if (pPane->m_tLocation == pResult->m_tLocation)
        {
            // 即使部分失败也须刷新；先使正在读取的旧快照失效，避免其覆盖操作后的目录。
            pPane->InvalidateDirectoryLoad();
            RequestList(*pPane, pPane->m_tLocation);
        }
    }

    TransferPaneId AppendRemote(std::wstring sTitle,
                                std::string sServerId,
                                std::string sPath,
                                std::shared_ptr<transfer::IFileEndpoint> pEndpoint)
    {
        CancelTabDrag(true);
        const TransferPaneId tId = m_tNextId++;
        transfer::FileUri tLocation =
            transfer::FileUri::sftp(std::move(sServerId), sPath.empty() ? "/" : std::move(sPath));
        m_arPanes.push_back(MakePane(tId, false, std::move(sTitle), tLocation));
        const std::size_t nAdded = m_arPanes.size() - 1;
        const unsigned nTargetGroup =
            m_bSplitActive && m_nActivePaneIndex < m_arPaneGroups.size() ? GroupOf(m_nActivePaneIndex) : 0U;
        m_arPaneGroups.push_back(nTargetGroup);
        m_nActivePaneIndex = nAdded;
        m_tActivePaneId = tId;
        m_arGroupActive[nTargetGroup] = nAdded;
        m_arPanes.back().m_pEndpoint = std::move(pEndpoint);
        if (m_arPanes.back().m_pEndpoint)
        {
            RequestList(m_arPanes.back(), tLocation);
        }
        else
        {
            PopulateUnboundRemote(m_arPanes.back());
        }
        NormalizeGroups();
        Relayout();
        return tId;
    }

    TransferPaneId AppendLocal(std::wstring sTitle)
    {
        CancelTabDrag(true);
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            if (!m_arPanes[nIndex].m_bLocal)
            {
                continue;
            }
            const transfer::FileUri tDesktop = DesktopLocation();
            RequestList(m_arPanes[nIndex], tDesktop);
            FocusPaneIndex(nIndex);
            return m_arPanes[nIndex].m_tId;
        }
        const TransferPaneId tId = m_tNextId++;
        const transfer::FileUri tDesktop = DesktopLocation();
        m_arPanes.push_back(MakePane(tId, true, std::move(sTitle), tDesktop));
        const std::size_t nAdded = m_arPanes.size() - 1;
        const unsigned nTargetGroup =
            m_bSplitActive && m_nActivePaneIndex < m_arPaneGroups.size() ? GroupOf(m_nActivePaneIndex) : 0U;
        m_arPaneGroups.push_back(nTargetGroup);
        m_nActivePaneIndex = nAdded;
        m_tActivePaneId = tId;
        m_arGroupActive[nTargetGroup] = nAdded;
        m_arPanes.back().m_pEndpoint = std::make_shared<transfer::LocalEndpoint>();
        if (tDesktop.path() == "/")
        {
            PopulateThisPc(m_arPanes.back());
        }
        else
        {
            RequestList(m_arPanes.back(), tDesktop);
        }
        NormalizeGroups();
        Relayout();
        return tId;
    }

    bool RemovePane(const TransferPaneId tId)
    {
        const bool bRestoreFocus = GetFocus() == m_hHwnd;
        CancelTabDrag(true);
        if (m_hInlineNameEdit && m_tInlineEditPaneId == tId)
        {
            CancelInlineEdit();
        }
        const auto tIt = std::find_if(m_arPanes.begin(),
                                      m_arPanes.end(),
                                      [tId](const Pane &tPane)
                                      {
                                          return tPane.m_tId == tId;
                                      });
        if (tIt == m_arPanes.end() || tIt->m_bLocal)
        {
            return false;
        }
        if (!ReleasePaneEndpoint(*tIt))
        {
            Report(L"文件端点暂时无法释放，请稍后重试关闭");
            return false;
        }
        const std::size_t nIndex = static_cast<std::size_t>(tIt - m_arPanes.begin());
        const bool bWasSplit = m_bSplitActive;
        const unsigned nClosingGroup = GroupOf(nIndex);
        const TransferPaneId tPreviousActiveId = m_tActivePaneId;
        DropDirectoryLoad(tId);
        DestroyWindow(tIt->m_hContainer);
        tIt->InvalidateDirectoryLoad();
        m_arPanes.erase(tIt);
        if (nIndex < m_arPaneGroups.size())
        {
            m_arPaneGroups.erase(m_arPaneGroups.begin() + static_cast<std::ptrdiff_t>(nIndex));
        }
        for (std::size_t &nSelected : m_arGroupActive)
        {
            if (nSelected == nIndex)
            {
                nSelected = m_arPanes.size();
            }
            else if (nSelected > nIndex)
            {
                --nSelected;
            }
        }
        if (m_arPanes.empty())
        {
            m_nActivePaneIndex = 0;
            m_tActivePaneId = 0;
            NormalizeGroups();
            Relayout();
            if (m_tPaneClosedCallback)
            {
                m_tPaneClosedCallback(tId);
            }
            return true;
        }
        const auto tPrevious = std::find_if(m_arPanes.begin(),
                                            m_arPanes.end(),
                                            [tPreviousActiveId](const Pane &tPane)
                                            {
                                                return tPane.m_tId == tPreviousActiveId;
                                            });
        if (tPrevious != m_arPanes.end())
        {
            m_nActivePaneIndex = static_cast<std::size_t>(tPrevious - m_arPanes.begin());
        }
        else if (bWasSplit)
        {
            const auto tSameGroup = FirstTabInGroup(nClosingGroup);
            const unsigned nSurvivingGroup = tSameGroup ? nClosingGroup : 1U - nClosingGroup;
            const std::size_t nSelected = m_arGroupActive[nSurvivingGroup];
            m_nActivePaneIndex = nSelected < m_arPanes.size() && GroupOf(nSelected) == nSurvivingGroup
                                     ? nSelected
                                     : FirstTabInGroup(nSurvivingGroup).value_or(0);
        }
        else
        {
            m_nActivePaneIndex = std::min(nIndex, m_arPanes.size() - 1);
        }
        NormalizeGroups();
        Relayout();
        if (bRestoreFocus && m_nActivePaneIndex < m_arPanes.size())
        {
            SetFocus(m_arPanes[m_nActivePaneIndex].m_hList);
        }
        if (m_tPaneClosedCallback)
        {
            m_tPaneClosedCallback(tId);
        }
        return true;
    }

    static std::size_t DetailCacheBytes(const TQueueDetailCache &tCache) noexcept
    {
        std::size_t nBytes =
            tCache.m_arItems.capacity() * sizeof(transfer::TransferItemProgress) +
            tCache.m_arIndexes.bucket_count() * sizeof(void *) +
            tCache.m_arIndexes.size() * (sizeof(transfer::TransferItemId) + sizeof(std::size_t) + 2 * sizeof(void *));
        for (const auto &tItem : tCache.m_arItems)
        {
            nBytes += tItem.source.path().capacity() + tItem.source.authority().capacity() +
                      tItem.target.path().capacity() + tItem.target.authority().capacity() + tItem.error.capacity();
        }
        return nBytes;
    }

    // 保留短时间折叠/切页复用，之后只清UI副本，Manager中的任务记录仍完整。
    void PruneDetailCaches()
    {
        KillTimer(m_hHwnd, tKDetailCacheTimerId);
        const auto tNow = GetTickCount64();
        std::size_t nRetained{};
        const auto tDiscard = [&](const auto &tEntry)
        {
            m_tQueueItemSpeeds.erase(tEntry.first);
            m_arQueueRunningVisibleItems.erase(tEntry.first);
            m_tQueueVisibleItemRows.erase(tEntry.first);
            m_bQueueLayoutDirty = true;
        };
        for (auto tIt = m_arQueueDetails.begin(); tIt != m_arQueueDetails.end();)
        {
            if (tIt->second.m_tIdleDeadline && tIt->second.m_tIdleDeadline <= tNow)
            {
                tDiscard(*tIt);
                tIt = m_arQueueDetails.erase(tIt);
            }
            else
            {
                if (tIt->second.m_tIdleDeadline)
                {
                    nRetained += tIt->second.m_nRetainedBytes;
                }
                ++tIt;
            }
        }
        while (nRetained > nKIdleDetailCacheBytes)
        {
            auto tOldest = m_arQueueDetails.end();
            for (auto tIt = m_arQueueDetails.begin(); tIt != m_arQueueDetails.end(); ++tIt)
            {
                if (tIt->second.m_tIdleDeadline && (tOldest == m_arQueueDetails.end() ||
                                                    tIt->second.m_tIdleDeadline < tOldest->second.m_tIdleDeadline))
                {
                    tOldest = tIt;
                }
            }
            if (tOldest == m_arQueueDetails.end())
            {
                break;
            }
            nRetained -= tOldest->second.m_nRetainedBytes;
            tDiscard(*tOldest);
            m_arQueueDetails.erase(tOldest);
        }
        ULONGLONG tNext = (std::numeric_limits<ULONGLONG>::max)();
        for (const auto &[id, cache] : m_arQueueDetails)
        {
            (void)id;
            if (cache.m_tIdleDeadline)
            {
                tNext = std::min(tNext, cache.m_tIdleDeadline);
            }
        }
        if (tNext != (std::numeric_limits<ULONGLONG>::max)() &&
            !SetTimer(
                m_hHwnd,
                tKDetailCacheTimerId,
                static_cast<UINT>(std::clamp<ULONGLONG>(tNext > tNow ? tNext - tNow : 1, 1, tKDetailCacheReuseMs)),
                nullptr))
        {
            // 定时器资源不足时直接回收闲置副本，不能因此永远保留到程序退出。
            for (auto tIt = m_arQueueDetails.begin(); tIt != m_arQueueDetails.end();)
            {
                if (tIt->second.m_tIdleDeadline)
                {
                    tDiscard(*tIt);
                    tIt = m_arQueueDetails.erase(tIt);
                }
                else
                {
                    ++tIt;
                }
            }
        }
    }

    void MarkDetailCacheIdle(TQueueDetailCache &tCache) noexcept
    {
        if (tCache.m_tIdleDeadline)
        {
            return;
        }
        tCache.m_tIdleDeadline = GetTickCount64() + tKDetailCacheReuseMs;
        tCache.m_nRetainedBytes = DetailCacheBytes(tCache);
    }

    TQueueDetailUpdate UpdateQueueDetail(const transfer::TransferJob &tJob)
    {
        TQueueDetailUpdate tUpdate;
        if (!m_pTransferManager || !m_arExpandedQueueJobs.contains(tJob.id) || !tJob.source_is_directory)
        {
            return tUpdate;
        }
        TQueueDetailCache &tCache = m_arQueueDetails[tJob.id];
        tCache.m_tIdleDeadline = 0;
        auto tSnapshot = m_pTransferManager->details(tJob.id, tCache.m_nRevision);
        if (tSnapshot.reset)
        {
            // 先完成可能失败的索引分配，再提交整个替换；OOM不能推进revision后留下半棵树。
            decltype(tCache.m_arIndexes) tIndexes;
            tIndexes.reserve(tSnapshot.items.size());
            for (std::size_t nIndex = 0; nIndex < tSnapshot.items.size(); ++nIndex)
            {
                tIndexes.emplace(tSnapshot.items[nIndex].id, nIndex);
            }
            tUpdate.m_bTopologyChanged = true;
            tCache.m_arItems = std::move(tSnapshot.items);
            tCache.m_arIndexes = std::move(tIndexes);
            tCache.m_nRevision = tSnapshot.revision;
            auto &tSpeeds = m_tQueueItemSpeeds[tJob.id];
            std::erase_if(tSpeeds,
                          [&tCache](const auto &tSample)
                          {
                              return !tCache.m_arIndexes.contains(tSample.first);
                          });
            return tUpdate;
        }
        tUpdate.m_arChangedItems.reserve(tSnapshot.items.size());
        for (auto &tItem : tSnapshot.items)
        {
            tUpdate.m_arChangedItems.push_back(tItem.id);
            const auto tFound = tCache.m_arIndexes.find(tItem.id);
            if (tFound == tCache.m_arIndexes.end())
            {
                tUpdate.m_bTopologyChanged = true;
                tCache.m_arIndexes[tItem.id] = tCache.m_arItems.size();
                tCache.m_arItems.push_back(std::move(tItem));
            }
            else
            {
                const auto &tPrevious = tCache.m_arItems[tFound->second];
                if (tPrevious.parent_id != tItem.parent_id || tPrevious.directory != tItem.directory)
                {
                    tUpdate.m_bTopologyChanged = true;
                }
                tCache.m_arItems[tFound->second] = std::move(tItem);
            }
        }
        tCache.m_nRevision = tSnapshot.revision;
        return tUpdate;
    }

    void BuildQueueRows()
    {
        auto tTree = detail::BuildTransferQueueTree(
            m_arQueueJobs,
            [this](transfer::TransferId tJobId) -> std::span<const transfer::TransferItemProgress>
            {
                const auto tFound = m_arQueueDetails.find(tJobId);
                return tFound == m_arQueueDetails.end()
                           ? std::span<const transfer::TransferItemProgress>{}
                           : std::span<const transfer::TransferItemProgress>(tFound->second.m_arItems);
            },
            m_arExpandedQueueJobs,
            m_arExpandedQueueItems);
        m_arQueueRows = std::move(tTree.rows);
        m_arQueueJobRows = std::move(tTree.job_rows);
        m_tQueueVisibleItemRows = std::move(tTree.visible_item_rows);
        m_arQueueRunningVisibleItems = std::move(tTree.running_visible_items);
    }

    bool ToggleQueueExpansion(const std::size_t nVisibleRow)
    {
        if (nVisibleRow >= m_arQueueRows.size())
        {
            return false;
        }
        const QueueRow tRow = m_arQueueRows[nVisibleRow];
        if (tRow.job_index >= m_arQueueJobs.size())
        {
            return false;
        }
        const auto &tJob = m_arQueueJobs[tRow.job_index];
        if (tRow.is_job())
        {
            if (!tJob.source_is_directory)
            {
                return false;
            }
            if (!m_arExpandedQueueJobs.erase(tJob.id))
            {
                m_arExpandedQueueJobs.insert(tJob.id);
            }
            else if (const auto tCache = m_arQueueDetails.find(tJob.id); tCache != m_arQueueDetails.end())
            {
                MarkDetailCacheIdle(tCache->second);
                PruneDetailCaches();
            }
        }
        else
        {
            const auto *pItem = QueueItem(tRow);
            if (!pItem || !pItem->directory)
            {
                return false;
            }
            const std::string sKey = QueueItemKey(tJob.id, tRow.item_id);
            if (!m_arExpandedQueueItems.erase(sKey))
            {
                m_arExpandedQueueItems.insert(sKey);
            }
        }
        m_bQueueLayoutDirty = true;
        RefreshQueue();
        return true;
    }

    void ScheduleQueueRefresh(bool bRefreshOnTimerFailure = true)
    {
        bool bPending{};
        {
            std::scoped_lock tLock(m_pAsyncLifetime->mutex);
            bPending = m_pAsyncLifetime->m_bQueueVisible && m_pAsyncLifetime->m_bQueueUpdatePending;
        }
        if (!bPending || m_bQueueTimerPending)
        {
            return;
        }
        m_tQueueRefreshDeadline = GetTickCount64() + 250;
        m_bQueueTimerPending = SetTimer(m_hHwnd, tKQueueTimerId, 250, nullptr) != 0;
        if (!m_bQueueTimerPending)
        {
            CancelQueueRefresh();
            if (bRefreshOnTimerFailure)
            {
                RefreshQueue();
            }
        }
    }

    void CancelQueueRefresh()
    {
        KillTimer(m_hHwnd, tKQueueTimerId);
        m_bQueueTimerPending = false;
        std::scoped_lock tLock(m_pAsyncLifetime->mutex);
        m_pAsyncLifetime->m_bQueueUpdatePending = false;
    }

    void RefreshQueue()
    {
        core::PerfScope tTiming("transfer_queue_refresh");
        if (!m_hQueueList)
        {
            return;
        }
        if (!m_pTransferManager)
        {
            m_arQueueJobs.clear();
            m_nQueueJobsRevision = 0;
            m_arQueueJobIndexes.clear();
            m_arQueueActiveJobs.clear();
            m_arQueueRows.clear();
            m_arQueueDetails.clear();
            m_arQueueJobRows.clear();
            m_tQueueVisibleItemRows.clear();
            m_arQueueRunningVisibleItems.clear();
            if (table::RowCount(m_hQueueList) != 0)
            {
                table::SetRowCount(m_hQueueList, 0);
            }
            m_bQueueLayoutDirty = true;
            return;
        }
        transfer::TransferJobSnapshot tSnapshot;
        try
        {
            tSnapshot = m_pTransferManager->job_snapshot(m_nQueueJobsRevision);
        }
        catch (const std::exception &tError)
        {
            Report(ExceptionText(tError));
            return;
        }
        bool bStructureChanged = m_bQueueLayoutDirty || tSnapshot.reset;
        std::unordered_set<transfer::TransferId> arTouched = m_arQueueActiveJobs;
        if (tSnapshot.reset)
        {
            m_arQueueJobs = std::move(tSnapshot.items);
            m_arQueueJobIndexes.clear();
            m_arQueueActiveJobs.clear();
            for (std::size_t nI = 0; nI < m_arQueueJobs.size(); ++nI)
            {
                const auto &tJob = m_arQueueJobs[nI];
                m_arQueueJobIndexes.emplace(tJob.id, nI);
                arTouched.insert(tJob.id);
                if (tJob.state == transfer::TransferState::Running)
                {
                    m_arQueueActiveJobs.insert(tJob.id);
                }
            }
            const auto tRemoved = [this](const auto &tItem)
            {
                return !m_arQueueJobIndexes.contains(tItem.first);
            };
            std::erase_if(m_arQueueDetails, tRemoved);
            std::erase_if(m_arQueueJobSpeeds, tRemoved);
            std::erase_if(m_tQueueItemSpeeds, tRemoved);
            std::erase_if(m_arQueueRunningVisibleItems, tRemoved);
            std::erase_if(m_arExpandedQueueJobs,
                          [this](const auto tId)
                          {
                              return !m_arQueueJobIndexes.contains(tId);
                          });
            std::erase_if(m_arExpandedQueueItems,
                          [this](const std::string &sKey)
                          {
                              const auto tColon = sKey.find(':');
                              transfer::TransferId tJob{};
                              if (tColon == std::string::npos)
                              {
                                  return true;
                              }
                              const auto tResult = std::from_chars(sKey.data(), sKey.data() + tColon, tJob);
                              return tResult.ec != std::errc{} || tResult.ptr != sKey.data() + tColon ||
                                     !m_arQueueJobIndexes.contains(tJob);
                          });
            std::erase_if(m_arObservedTerminalJobs,
                          [this](const auto tId)
                          {
                              return !m_arQueueJobIndexes.contains(tId);
                          });
        }
        else
        {
            for (auto &tJob : tSnapshot.items)
            {
                const auto tFound = m_arQueueJobIndexes.find(tJob.id);
                if (tFound == m_arQueueJobIndexes.end())
                {
                    m_nQueueJobsRevision = 0;
                    return;
                }
                auto &tPrevious = m_arQueueJobs[tFound->second];
                bStructureChanged |= tPrevious.source_is_directory != tJob.source_is_directory;
                arTouched.insert(tJob.id);
                if (tJob.state == transfer::TransferState::Running)
                {
                    m_arQueueActiveJobs.insert(tJob.id);
                }
                else
                {
                    m_arQueueActiveJobs.erase(tJob.id);
                }
                tPrevious = std::move(tJob);
            }
        }
        m_nQueueJobsRevision = tSnapshot.revision;
        std::vector<std::pair<transfer::TransferId, transfer::TransferItemId>> arChangedItems;
        bool bDetailsVisible{};
        {
            std::scoped_lock tLock(m_pAsyncLifetime->mutex);
            bDetailsVisible = m_pAsyncLifetime->m_bQueueVisible;
        }
        bool bNewlyIdle{};
        for (auto &[id, cache] : m_arQueueDetails)
        {
            const auto tJob = m_arQueueJobIndexes.find(id);
            if (!cache.m_tIdleDeadline &&
                (!bDetailsVisible || !m_arExpandedQueueJobs.contains(id) || tJob == m_arQueueJobIndexes.end() ||
                 !m_arQueueJobs[tJob->second].source_is_directory))
            {
                MarkDetailCacheIdle(cache);
                bNewlyIdle = true;
            }
        }
        if (bNewlyIdle)
        {
            PruneDetailCaches();
        }
        // 只有展开的父任务需要查询子项；未变化的历史任务不参与定时复制/扫描。
        for (const auto tJobId : m_arExpandedQueueJobs)
        {
            // 隐藏页的模型同步不能将冷缓存重新变热，保留切页前的一次到期时间。
            if (!bDetailsVisible)
            {
                break;
            }
            const auto tFound = m_arQueueJobIndexes.find(tJobId);
            if (tFound == m_arQueueJobIndexes.end())
            {
                continue;
            }
            const auto &tJob = m_arQueueJobs[tFound->second];
            try
            {
                auto tUpdate = UpdateQueueDetail(tJob);
                bStructureChanged |= tUpdate.m_bTopologyChanged;
                if (tUpdate.m_bTopologyChanged || !tUpdate.m_arChangedItems.empty())
                {
                    arTouched.insert(tJob.id);
                }
                for (const auto tId : tUpdate.m_arChangedItems)
                {
                    arChangedItems.emplace_back(tJob.id, tId);
                }
            }
            catch (const std::exception &)
            {
                // A terminal entry can be cleared between job_snapshot() and the
                // detail query. The next timer tick rebuilds the view.
                if (const auto tCache = m_arQueueDetails.find(tJob.id); tCache != m_arQueueDetails.end())
                {
                    tCache->second.m_nRevision = 0;
                }
                bStructureChanged = true;
            }
        }
        if (bStructureChanged)
        {
            BuildQueueRows();
            m_bQueueLayoutDirty = false;
        }
        else
        {
            for (const auto [job_id, item_id] : arChangedItems)
            {
                const auto tVisible = m_tQueueVisibleItemRows.find(job_id);
                const auto tDetails = m_arQueueDetails.find(job_id);
                if (tVisible == m_tQueueVisibleItemRows.end() || !tVisible->second.contains(item_id) ||
                    tDetails == m_arQueueDetails.end())
                {
                    continue;
                }
                const auto tIndex = tDetails->second.m_arIndexes.find(item_id);
                if (tIndex != tDetails->second.m_arIndexes.end() &&
                    tDetails->second.m_arItems[tIndex->second].state == transfer::TransferState::Running)
                {
                    m_arQueueRunningVisibleItems[job_id].insert(item_id);
                }
                else
                {
                    m_arQueueRunningVisibleItems[job_id].erase(item_id);
                    m_tQueueItemSpeeds[job_id].erase(item_id);
                }
            }
        }
        UpdateQueueSpeeds(arTouched);
        if (bStructureChanged)
        {
            if (table::RowCount(m_hQueueList) != m_arQueueRows.size())
            {
                table::SetRowCount(m_hQueueList, m_arQueueRows.size());
            }
            else
            {
                table::Refresh(m_hQueueList);
            }
        }
        else
        {
            std::vector<std::size_t> arDirtyRows;
            arDirtyRows.reserve(arTouched.size() + arChangedItems.size() + 8);
            for (const auto tId : arTouched)
            {
                if (const auto tFound = m_arQueueJobRows.find(tId); tFound != m_arQueueJobRows.end())
                {
                    arDirtyRows.push_back(tFound->second);
                }
                if (const auto tRunning = m_arQueueRunningVisibleItems.find(tId);
                    tRunning != m_arQueueRunningVisibleItems.end())
                {
                    const auto tVisible = m_tQueueVisibleItemRows.find(tId);
                    if (tVisible != m_tQueueVisibleItemRows.end())
                    {
                        for (const auto tItemId : tRunning->second)
                        {
                            if (const auto tRow = tVisible->second.find(tItemId); tRow != tVisible->second.end())
                            {
                                arDirtyRows.push_back(tRow->second);
                            }
                        }
                    }
                }
            }
            for (const auto [job_id, item_id] : arChangedItems)
            {
                const auto tJobRows = m_tQueueVisibleItemRows.find(job_id);
                if (tJobRows == m_tQueueVisibleItemRows.end())
                {
                    continue;
                }
                if (const auto tFound = tJobRows->second.find(item_id); tFound != tJobRows->second.end())
                {
                    arDirtyRows.push_back(tFound->second);
                }
            }
            table::RefreshRows(m_hQueueList, arDirtyRows);
        }

        for (const auto tId : arTouched)
        {
            const auto tFound = m_arQueueJobIndexes.find(tId);
            if (tFound == m_arQueueJobIndexes.end())
            {
                continue;
            }
            const auto &tJob = m_arQueueJobs[tFound->second];
            const bool bTerminal = tJob.state == transfer::TransferState::Completed ||
                                   tJob.state == transfer::TransferState::Failed ||
                                   tJob.state == transfer::TransferState::Cancelled;
            if (!bTerminal)
            {
                m_arObservedTerminalJobs.erase(tJob.id);
                continue;
            }
            const bool bFirstObservation = m_arObservedTerminalJobs.insert(tJob.id).second;
            if (!bFirstObservation || tJob.state != transfer::TransferState::Completed)
            {
                continue;
            }
            const transfer::FileUri tTarget =
                tJob.effective_target.filename().empty() ? tJob.spec.target : tJob.effective_target;
            for (Pane &tPane : m_arPanes)
            {
                if (!tPane.m_bLoading && tPane.m_tLocation == tTarget.parent())
                {
                    RequestList(tPane, tPane.m_tLocation);
                }
            }
        }
        // 运行期间仍需刷新按时间衰减的速度；终态/暂停后停止，不能把旧速度常驻。
        // 从RefreshQueue内部启动时不递归兜底，避免SetTimer持续失败导致栈溢出。
        if (!m_arQueueActiveJobs.empty())
        {
            {
                std::scoped_lock tLock(m_pAsyncLifetime->mutex);
                if (m_pAsyncLifetime->m_bQueueVisible)
                {
                    m_pAsyncLifetime->m_bQueueUpdatePending = true;
                }
            }
            ScheduleQueueRefresh(false);
        }
    }

    void Relayout()
    {
        if (!m_hHwnd)
        {
            return;
        }
        CommitLayoutNow();
    }

    void ScheduleLayout(const int nWidth, const int nHeight)
    {
        m_tPendingLayoutSize = {nWidth, nHeight};
        if (m_bLayoutTimerPending)
        {
            return;
        }
        if (SetTimer(m_hHwnd, tKLayoutTimerId, nKLayoutIntervalMs, nullptr) != 0)
        {
            m_bLayoutTimerPending = true;
            return;
        }
        m_tSurface.Resize(nWidth, nHeight);
        Layout(nWidth, nHeight);
    }

    void CommitScheduledLayout()
    {
        KillTimer(m_hHwnd, tKLayoutTimerId);
        m_bLayoutTimerPending = false;
        m_tSurface.Resize(m_tPendingLayoutSize.cx, m_tPendingLayoutSize.cy);
        Layout(m_tPendingLayoutSize.cx, m_tPendingLayoutSize.cy);
    }

    void CommitLayoutNow()
    {
        if (m_bLayoutTimerPending)
        {
            KillTimer(m_hHwnd, tKLayoutTimerId);
            m_bLayoutTimerPending = false;
        }
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        m_tPendingLayoutSize = {tRect.right, tRect.bottom};
        m_tSurface.Resize(tRect.right, tRect.bottom);
        Layout(tRect.right, tRect.bottom);
    }

    void LayoutPane(Pane &tPane, const int nWidth, const int nHeight) const
    {
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nPad = detail::ScaleForDpi(10, nDpi);
        const int nPathY = detail::ScaleForDpi(5, nDpi);
        const int nInnerGap = detail::ScaleForDpi(6, nDpi);
        const int nPathHeight = detail::ScaleForDpi(22, nDpi);
        const int nRefreshSize = nPathHeight;
        const int nRefreshX = std::max(nPad, nWidth - nPad - nRefreshSize);
        MoveWindow(tPane.m_hRefreshButton, nRefreshX, nPathY, nRefreshSize, nRefreshSize, FALSE);
        const int nHiddenWidth = detail::ScaleForDpi(116, nDpi);
        const int nHiddenX = std::max(nPad, nRefreshX - nInnerGap - nHiddenWidth);
        MoveWindow(tPane.m_hHiddenCheckbox, nHiddenX, nPathY, nHiddenWidth, nPathHeight, FALSE);
        const int nPathX = nPad;
        const int nPathWidth = std::max(0, nHiddenX - nInnerGap - nPathX);
        const int nBorder = std::max(1, detail::ScaleForDpi(1, nDpi));
        MoveWindow(tPane.m_hPathFrame, nPathX, nPathY, nPathWidth, nPathHeight, FALSE);
        if (tPane.m_tPathFrameRegion.cx != nPathWidth || tPane.m_tPathFrameRegion.cy != nPathHeight)
        {
            detail::SetRoundedControlRegion(tPane.m_hPathFrame, nPathWidth, nPathHeight, detail::ScaleForDpi(7, nDpi));
            tPane.m_tPathFrameRegion = {nPathWidth, nPathHeight};
        }
        const int nEditWidth = std::max(1, nPathWidth - nBorder * 2);
        const int nEditHeight = std::max(1, nPathHeight - nBorder * 2);
        MoveWindow(tPane.m_hPathControl, nBorder, nBorder, nEditWidth, nEditHeight, FALSE);
        if (tPane.m_tPathEditRegion.cx != nEditWidth || tPane.m_tPathEditRegion.cy != nEditHeight)
        {
            detail::SetRoundedControlRegion(
                tPane.m_hPathControl, nEditWidth, nEditHeight, detail::ScaleForDpi(5, nDpi));
            tPane.m_tPathEditRegion = {nEditWidth, nEditHeight};
        }
        const int nListY = nPathY + nPathHeight + nInnerGap;
        MoveWindow(
            tPane.m_hList, nPad, nListY, std::max(0, nWidth - nPad * 2), std::max(0, nHeight - nListY - nPad), FALSE);

        // The header can still report its previous width while the pane is
        // being resized. Base the columns on the list client instead so the
        // visible columns always consume the complete row and no trailing
        // empty column divider remains.
        RECT tListClient{};
        GetClientRect(tPane.m_hList, &tListClient);
        const int nListWidth = std::max(1, static_cast<int>(tListClient.right));
        // Keep every column present.  Columns shrink together until their
        // minimum readable widths are reached; below that point their total
        // width deliberately exceeds the client area so the ListView exposes
        // horizontal scrolling instead of hiding or overlapping headers.
        const std::array<int, 6> arMinimumWidths = {detail::ScaleForDpi(180, nDpi),
                                                    detail::ScaleForDpi(78, nDpi),
                                                    detail::ScaleForDpi(72, nDpi),
                                                    detail::ScaleForDpi(112, nDpi),
                                                    detail::ScaleForDpi(80, nDpi),
                                                    detail::ScaleForDpi(90, nDpi)};
        const std::array<int, 6> arPreferredWidths = {
            std::clamp(nListWidth * 43 / 100, detail::ScaleForDpi(220, nDpi), detail::ScaleForDpi(520, nDpi)),
            detail::ScaleForDpi(110, nDpi),
            detail::ScaleForDpi(88, nDpi),
            detail::ScaleForDpi(132, nDpi),
            detail::ScaleForDpi(92, nDpi),
            detail::ScaleForDpi(110, nDpi)};
        std::array<int, 6> arDesiredWidths = arMinimumWidths;
        const int nMinimumTotal = std::accumulate(arMinimumWidths.begin(), arMinimumWidths.end(), 0);
        const int nPreferredTotal = std::accumulate(arPreferredWidths.begin(), arPreferredWidths.end(), 0);
        if (nListWidth > nMinimumTotal)
        {
            const int nAvailableGrowth = nListWidth - nMinimumTotal;
            const int nPreferredGrowth = nPreferredTotal - nMinimumTotal;
            if (nPreferredGrowth > 0)
            {
                const double fRatio =
                    std::min(1.0, static_cast<double>(nAvailableGrowth) / static_cast<double>(nPreferredGrowth));
                for (std::size_t nColumn = 0; nColumn < arDesiredWidths.size(); ++nColumn)
                {
                    const int nGrowth = arPreferredWidths[nColumn] - arMinimumWidths[nColumn];
                    arDesiredWidths[nColumn] += static_cast<int>(std::lround(nGrowth * fRatio));
                }
            }
            const int nUsedWidth = std::accumulate(arDesiredWidths.begin(), arDesiredWidths.end(), 0);
            // The final owner column absorbs rounding and any room beyond the
            // preferred layout, keeping the row flush with the pane edge.
            arDesiredWidths.back() += std::max(0, nListWidth - nUsedWidth);
        }
        if (tPane.m_arColumnWidths != arDesiredWidths)
        {
            table::SetColumnWidths(tPane.m_hList, arDesiredWidths);
            tPane.m_arColumnWidths = arDesiredWidths;
        }
    }

    void BuildSurface(const int nWidth,
                      const int nContentLeft,
                      const int nQueueY,
                      const int nQueueToolbarHeight,
                      const int nConcurrencyLabelX,
                      const int nConcurrencyLabelWidth)
    {
        // 拖动仅重建标签提示，不再移动或重绘文件列表等子窗口。
        m_arDragSurfaceGeometry = {
            nWidth, nContentLeft, nQueueY, nQueueToolbarHeight, nConcurrencyLabelX, nConcurrencyLabelWidth};
        detail::TransferSurfaceLayout tLayout;
        tLayout.dpi = detail::WindowDpi(m_hHwnd);
        tLayout.width = nWidth;
        tLayout.content_left = nContentLeft;
        tLayout.queue_y = nQueueY;
        tLayout.queue_toolbar_height = nQueueToolbarHeight;
        tLayout.status_text = m_sLastStatus;
        tLayout.mutation_cancellable = HasCancellableMutation();
        tLayout.queue_splitter_y = m_nQueueSplitterY;
        tLayout.concurrency_label_x = nConcurrencyLabelX;
        tLayout.concurrency_label_width = nConcurrencyLabelWidth;
        tLayout.concurrency_frame = m_tConcurrencyFrame;
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        tLayout.client_bottom = tClient.bottom;
        tLayout.tabs.reserve(m_arPanes.size());
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            const Pane &tPane = m_arPanes[nIndex];
            tLayout.tabs.push_back({tPane.m_sTitle,
                                    tPane.m_tViewState.phase,
                                    tPane.m_bLocal,
                                    nIndex == ActiveTabInGroup(GroupOf(nIndex))});
        }
        if (!m_arPanes.empty() && m_arPaneRects.size() == m_arPanes.size())
        {
            if (m_bSplitActive)
            {
                for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
                {
                    auto tTabs = TabsInGroup(nGroup);
                    if (!tTabs.empty())
                    {
                        tLayout.groups.push_back({m_arPaneRects[tTabs.front()], std::move(tTabs)});
                    }
                }
            }
            else
            {
                std::vector<std::size_t> arTabs(m_arPanes.size());
                std::iota(arTabs.begin(), arTabs.end(), std::size_t{0});
                const std::size_t nSelected = std::min(m_nActivePaneIndex, m_arPanes.size() - 1);
                tLayout.groups.push_back({m_arPaneRects[nSelected], std::move(arTabs)});
            }
        }
        if (m_bSplitActive)
        {
            const auto tLeft = FirstTabInGroup(0);
            if (tLeft && *tLeft < m_arPaneRects.size())
            {
                tLayout.split_separator = m_arPaneRects[*tLeft];
            }
        }
        if (m_tVisibleDropZone != SplitDropZone::none)
        {
            tLayout.drop_zone = DropZoneRect();
        }
        if (m_tVisibleTabInsertion)
        {
            tLayout.insertion = detail::TransferTabInsertion{
                m_tVisibleTabInsertion->m_fX, m_tVisibleTabInsertion->m_fTop, m_tVisibleTabInsertion->m_fBottom};
        }
        detail::BuildTransferPageSurface(m_tSurface, tLayout);
        StartTabMotionIfNeeded();
    }

    void InvalidateTabStrip() const
    {
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const RECT tStrip{0, 0, tClient.right, detail::ScaleForDpi(35, detail::WindowDpi(m_hHwnd))};
        InvalidateRect(m_hHwnd, &tStrip, FALSE);
    }

    void UpdateTabAccent()
    {
        if (m_arPanes.empty() || m_nActivePaneIndex >= m_arPanes.size())
        {
            m_tSurface.SetOverlayAccent(std::nullopt);
            return;
        }
        const int nTabId = nKPaneTabBaseId + static_cast<int>(m_nActivePaneIndex);
        for (const auto &tElement : m_tSurface.elements())
        {
            if (tElement.id != nTabId || tElement.role != detail::UiRole::file_tab)
            {
                continue;
            }
            const float fScale = static_cast<float>(detail::WindowDpi(m_hHwnd)) / 96.0F;
            const float fHalfWidth = 14.0F * fScale * m_fTabMotionProgress;
            const float fCenter = (tElement.bounds.left + tElement.bounds.right) / 2.0F;
            m_tSurface.SetOverlayAccent(detail::UiRect(fCenter - fHalfWidth,
                                                       tElement.bounds.bottom - 2.0F * fScale,
                                                       fCenter + fHalfWidth,
                                                       tElement.bounds.bottom));
            return;
        }
        m_tSurface.SetOverlayAccent(std::nullopt);
    }

    void StartTabMotionIfNeeded()
    {
        const TransferPaneId tCurrent =
            m_arPanes.empty() || m_nActivePaneIndex >= m_arPanes.size() ? 0 : m_arPanes[m_nActivePaneIndex].m_tId;
        if (m_tAnimatedTabId != tCurrent)
        {
            m_tAnimatedTabId = tCurrent;
            m_tTabMotionStart = GetTickCount64();
            m_bTabMotionActive = tCurrent != 0 && m_bTabMotionEnabled &&
                                 SetTimer(m_hHwnd, tKTabMotionTimerId, nKLayoutIntervalMs, nullptr) != 0;
            m_fTabMotionProgress = m_bTabMotionActive ? 0.0F : 1.0F;
            if (!m_bTabMotionActive)
            {
                KillTimer(m_hHwnd, tKTabMotionTimerId);
            }
        }
        UpdateTabAccent();
    }

    void TickTabMotion()
    {
        if (!m_bTabMotionActive)
        {
            KillTimer(m_hHwnd, tKTabMotionTimerId);
            return;
        }
        const float fFraction = std::min(
            1.0F, static_cast<float>(GetTickCount64() - m_tTabMotionStart) / static_cast<float>(tKTabMotionDurationMs));
        m_fTabMotionProgress = 1.0F - (1.0F - fFraction) * (1.0F - fFraction);
        m_bTabMotionActive = fFraction < 1.0F;
        if (!m_bTabMotionActive)
        {
            KillTimer(m_hHwnd, tKTabMotionTimerId);
        }
        UpdateTabAccent();
        InvalidateTabStrip();
    }

    void Layout(const int nWidth, const int nHeight)
    {
        if (!m_hQueueList || nWidth <= 0 || nHeight <= 0)
        {
            return;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nPad = detail::ScaleForDpi(8, nDpi);
        const int nGap = detail::ScaleForDpi(6, nDpi);
        if (m_nQueueHeightOverride == 0)
        {
            m_nQueueHeightOverride = detail::ScaleForDpi(190, nDpi);
        }
        const int nQueueHeight =
            std::clamp(m_nQueueHeightOverride,
                       detail::ScaleForDpi(110, nDpi),
                       std::max(detail::ScaleForDpi(110, nDpi), nHeight - detail::ScaleForDpi(190, nDpi)));
        m_nQueueHeightOverride = nQueueHeight;
        const int nQueueToolbarHeight = detail::ScaleForDpi(32, nDpi);
        const int nPaneTabHeight = detail::ScaleForDpi(34, nDpi);
        const int nPaneLeft = 0;
        const int nPaneAreaHeight = std::max(1, nHeight - nQueueHeight - nGap - nPad);

        const int nPanesY = 0;
        NormalizeGroups();
        m_arPaneRects.assign(m_arPanes.size(), RECT{});
        const RECT tContent{nPaneLeft, nPanesY, std::max(nPaneLeft + 1, nWidth - nPad), nPanesY + nPaneAreaHeight};
        const auto tPlacePane = [&](const std::size_t nIndex, const RECT &tTarget)
        {
            if (nIndex >= m_arPanes.size())
            {
                return;
            }
            Pane &tPane = m_arPanes[nIndex];
            const int nPaneWidth = std::max(1L, tTarget.right - tTarget.left);
            const int nPaneHeight = std::max(1L, tTarget.bottom - tTarget.top - nPaneTabHeight + 1);
            MoveWindow(
                tPane.m_hContainer, tTarget.left, tTarget.top + nPaneTabHeight - 1, nPaneWidth, nPaneHeight, FALSE);
            LayoutPane(tPane, nPaneWidth, nPaneHeight);
            if (IsWindowVisible(tPane.m_hContainer) == FALSE)
            {
                ShowWindow(tPane.m_hContainer, SW_SHOW);
            }
        };
        if (m_arPanes.empty())
        {
            m_bSplitActive = false;
        }
        else if (!m_bSplitActive)
        {
            const std::size_t nSelected = std::min(m_nActivePaneIndex, m_arPanes.size() - 1);
            for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
            {
                const bool bVisible = nIndex == nSelected;
                if (!bVisible && IsWindowVisible(m_arPanes[nIndex].m_hContainer) != FALSE)
                {
                    ShowWindow(m_arPanes[nIndex].m_hContainer, SW_HIDE);
                }
            }
            m_arPaneRects[nSelected] = tContent;
            tPlacePane(nSelected, tContent);
        }
        else
        {
            if (m_arPaneWeights.size() != 2)
            {
                m_arPaneWeights.assign(2, 1.0F);
            }
            const int nAvailable = std::max(2L, tContent.right - tContent.left - nGap);
            const float fLeftWeight = std::max(0.01F, m_arPaneWeights[0]);
            const float fRightWeight = std::max(0.01F, m_arPaneWeights[1]);
            const int nLeftWidth = std::clamp(static_cast<int>(nAvailable * fLeftWeight / (fLeftWeight + fRightWeight)),
                                              1,
                                              std::max(1, nAvailable - 1));
            const std::array<RECT, 2> arGroups{{
                {tContent.left, tContent.top, tContent.left + nLeftWidth, tContent.bottom},
                {tContent.left + nLeftWidth + nGap, tContent.top, tContent.right, tContent.bottom},
            }};
            const std::array<std::size_t, 2> arSelected{ActiveTabInGroup(0), ActiveTabInGroup(1)};
            for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
            {
                for (const std::size_t nIndex : TabsInGroup(nGroup))
                {
                    m_arPaneRects[nIndex] = arGroups[nGroup];
                    if (nIndex != arSelected[nGroup] && IsWindowVisible(m_arPanes[nIndex].m_hContainer) != FALSE)
                    {
                        ShowWindow(m_arPanes[nIndex].m_hContainer, SW_HIDE);
                    }
                }
                tPlacePane(arSelected[nGroup], arGroups[nGroup]);
            }
        }

        const int nQueueY = nPanesY + nPaneAreaHeight + nGap;
        m_nQueueSplitterY = nQueueY - nGap / 2;
        const int nComboWidth = detail::ScaleForDpi(50, nDpi);
        const int nComboHeight = detail::ScaleForDpi(24, nDpi);
        const int nLabelWidth = detail::ScaleForDpi(42, nDpi);
        int nControlX = nWidth - nPad;
        nControlX -= nComboWidth;
        const int nComboY = nQueueY + std::max(0, (nQueueToolbarHeight - nComboHeight) / 2);
        m_tConcurrencyFrame = {nControlX, nComboY, nControlX + nComboWidth, nComboY + nComboHeight};
        const int nEditInset = std::max(1, detail::ScaleForDpi(1, nDpi));
        const int nEditWidth = std::max(0, nComboWidth - nEditInset * 2);
        const int nEditHeight = std::max(0, nComboHeight - nEditInset * 2);
        MoveWindow(m_hConcurrencyEdit,
                   m_tConcurrencyFrame.left + nEditInset,
                   m_tConcurrencyFrame.top + nEditInset,
                   nEditWidth,
                   nEditHeight,
                   FALSE);
        if (m_tConcurrencyEditRegion.cx != nEditWidth || m_tConcurrencyEditRegion.cy != nEditHeight)
        {
            detail::SetRoundedControlRegion(m_hConcurrencyEdit, nEditWidth, nEditHeight, detail::ScaleForDpi(5, nDpi));
            m_tConcurrencyEditRegion = {nEditWidth, nEditHeight};
        }
        nControlX -= nLabelWidth;
        const int nConcurrencyLabelX = nControlX;
        MoveWindow(m_hQueueList,
                   nPaneLeft + 1,
                   nQueueY + nQueueToolbarHeight + 1,
                   std::max(0, nWidth - nPaneLeft - nPad - 1),
                   std::max(0, nHeight - nQueueY - nQueueToolbarHeight - nPad - 2),
                   FALSE);
        RECT tQueueClient{};
        GetClientRect(m_hQueueList, &tQueueClient);
        const int nQueueWidth = std::max(1, static_cast<int>(tQueueClient.right - tQueueClient.left));
        std::array<int, 8> arQueueWidths{detail::ScaleForDpi(160, nDpi),
                                         detail::ScaleForDpi(90, nDpi),
                                         detail::ScaleForDpi(90, nDpi),
                                         detail::ScaleForDpi(120, nDpi),
                                         detail::ScaleForDpi(90, nDpi),
                                         detail::ScaleForDpi(190, nDpi),
                                         detail::ScaleForDpi(40, nDpi),
                                         detail::ScaleForDpi(190, nDpi)};
        const int nQueueMinimum = std::accumulate(arQueueWidths.begin(), arQueueWidths.end(), 0);
        if (nQueueWidth >= nQueueMinimum)
        {
            static constexpr std::array<int, 8> arGrowthWeights{18, 9, 9, 11, 8, 21, 3, 21};
            const int nGrowth = nQueueWidth - nQueueMinimum;
            int nDistributed = 0;
            for (std::size_t nColumn = 0; nColumn + 1 < arQueueWidths.size(); ++nColumn)
            {
                const int nAddition = nGrowth * arGrowthWeights[nColumn] / 100;
                arQueueWidths[nColumn] += nAddition;
                nDistributed += nAddition;
            }
            arQueueWidths.back() += nGrowth - nDistributed;
        }
        table::SetColumnWidths(m_hQueueList, arQueueWidths);
        BuildSurface(nWidth, nPaneLeft, nQueueY, nQueueToolbarHeight, nConcurrencyLabelX, nLabelWidth);
        RedrawWindow(m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
    }
};

TransferPage::TransferPage() : m_pImpl(std::make_unique<Impl>())
{
}

TransferPage::~TransferPage()
{
    m_pImpl->m_tShellDrag.Shutdown();
    if (m_pImpl->m_hHwnd)
    {
        DestroyWindow(m_pImpl->m_hHwnd);
    }
    DeleteObject(m_pImpl->m_hFont);
    DeleteObject(m_pImpl->m_hFileNameFont);
    DeleteObject(m_pImpl->m_hTitleFont);
    DeleteObject(m_pImpl->m_hPathFont);
}

bool TransferPage::Create(HWND hParent, HINSTANCE instance)
{
    m_pImpl->m_hInstance = instance;
    if (!RegisterPageClass(instance, &Impl::WindowProc) || !RegisterPaneClass(instance) ||
        !RegisterPathFrameClass(instance) || !RegisterResizeGuideClass(instance))
    {
        return false;
    }
    m_pImpl->m_hHwnd = CreateWindowExW(0,
                                       chKTransferPageClass,
                                       L"",
                                       WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                       0,
                                       0,
                                       0,
                                       0,
                                       hParent,
                                       nullptr,
                                       instance,
                                       m_pImpl.get());
    if (!m_pImpl->m_hHwnd)
    {
        return false;
    }
    if (!m_pImpl->m_tSurface.Initialize(m_pImpl->m_hHwnd))
    {
        return false;
    }

    const UINT nDpi = detail::WindowDpi(hParent);
    m_pImpl->m_hFont = detail::CreateUiFont(nDpi, 9);
    m_pImpl->m_hFileNameFont = detail::CreateUiFont(nDpi, 10);
    m_pImpl->m_hTitleFont = detail::CreateUiFont(nDpi, 10, true);
    m_pImpl->m_hPathFont = detail::CreateUiFont(nDpi, 10);
    const file_icons::SystemFileIcons &tSystemIcons = file_icons::SharedSystemFileIcons();
    m_pImpl->m_tFileIcons = tSystemIcons.image_list;
    m_pImpl->m_nFolderIcon = tSystemIcons.folder;
    m_pImpl->m_nFileIcon = tSystemIcons.file;
    m_pImpl->m_hResizeGuide = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                              chKResizeGuideClass,
                                              L"",
                                              WS_POPUP,
                                              0,
                                              0,
                                              0,
                                              0,
                                              m_pImpl->m_hHwnd,
                                              nullptr,
                                              instance,
                                              nullptr);
    if (m_pImpl->m_hResizeGuide)
    {
        SetLayeredWindowAttributes(m_pImpl->m_hResizeGuide, tKResizeGuideTransparentColor, 0, LWA_COLORKEY);
    }

    m_pImpl->m_hConcurrencyEdit =
        CreateWindowExW(0,
                        L"EDIT",
                        L"3",
                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
                        0,
                        0,
                        0,
                        0,
                        m_pImpl->m_hHwnd,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKConcurrencyEditId)),
                        instance,
                        nullptr);
    SendMessageW(m_pImpl->m_hConcurrencyEdit, EM_SETLIMITTEXT, 1, 0);
    SendMessageW(m_pImpl->m_hConcurrencyEdit,
                 EM_SETMARGINS,
                 EC_LEFTMARGIN | EC_RIGHTMARGIN,
                 MAKELPARAM(detail::ScaleForDpi(4, nDpi), detail::ScaleForDpi(4, nDpi)));
    SetWindowSubclass(
        m_pImpl->m_hConcurrencyEdit, &Impl::ControlSubclassProc, 5, reinterpret_cast<DWORD_PTR>(m_pImpl.get()));
    m_pImpl->m_hQueueList = table::Create(instance, m_pImpl->m_hHwnd, nKQueueListId, true);
    const std::array arQueueColumns{
        table::Column{L"名称", detail::ScaleForDpi(210, nDpi), detail::ScaleForDpi(130, nDpi)},
        table::Column{L"状态", detail::ScaleForDpi(120, nDpi), detail::ScaleForDpi(90, nDpi)},
        table::Column{L"进度", detail::ScaleForDpi(120, nDpi), detail::ScaleForDpi(90, nDpi), table::Alignment::center},
        table::Column{L"大小", detail::ScaleForDpi(150, nDpi), detail::ScaleForDpi(110, nDpi)},
        table::Column{L"速度", detail::ScaleForDpi(100, nDpi), detail::ScaleForDpi(80, nDpi)},
        table::Column{L"本地路径", detail::ScaleForDpi(260, nDpi), detail::ScaleForDpi(150, nDpi)},
        table::Column{L"<->", detail::ScaleForDpi(46, nDpi), detail::ScaleForDpi(38, nDpi), table::Alignment::center},
        table::Column{L"远程路径", detail::ScaleForDpi(260, nDpi), detail::ScaleForDpi(150, nDpi)}};
    table::SetColumns(m_pImpl->m_hQueueList, arQueueColumns);
    table::SetTextProvider(m_pImpl->m_hQueueList,
                           [tPage = m_pImpl.get()](const std::size_t nRow, const std::size_t nColumn)
                           {
                               return tPage->QueueCellText(nRow, nColumn);
                           });
    table::SetImageList(m_pImpl->m_hQueueList, m_pImpl->m_tFileIcons);
    table::SetImageProvider(m_pImpl->m_hQueueList,
                            [tPage = m_pImpl.get()](const std::size_t nRow)
                            {
                                return tPage->QueueIcon(nRow);
                            });
    table::SetTreeProvider(
        m_pImpl->m_hQueueList,
        [tPage = m_pImpl.get()](const std::size_t nRow)
        {
            return tPage->QueueTreeCell(nRow);
        },
        [tPage = m_pImpl.get()](const std::size_t nRow)
        {
            tPage->ToggleQueueExpansion(nRow);
        });
    table::SetProgressProvider(m_pImpl->m_hQueueList,
                               [tPage = m_pImpl.get()](const std::size_t nRow, const std::size_t nColumn)
                               {
                                   return tPage->QueueProgress(nRow, nColumn);
                               });

    detail::ApplySelfDrawnTheme(m_pImpl->m_hConcurrencyEdit);
    detail::SetControlFont(m_pImpl->m_hConcurrencyEdit, m_pImpl->m_hFont);
    detail::SetControlFont(m_pImpl->m_hQueueList, m_pImpl->m_hFont);
    table::ApplyTheme(m_pImpl->m_hQueueList);
    detail::SetControlFont(m_pImpl->m_hConcurrencyEdit, m_pImpl->m_hPathFont);

    const transfer::FileUri tDesktop = DesktopLocation();
    m_pImpl->m_arPanes.push_back(m_pImpl->MakePane(1, true, L"本地主机", tDesktop));
    m_pImpl->m_arPaneGroups.push_back(0U);
    m_pImpl->m_arGroupActive[0] = 0;
    m_pImpl->m_nActivePaneIndex = 0;
    m_pImpl->m_arPanes.front().m_pEndpoint = std::make_shared<transfer::LocalEndpoint>();
    if (tDesktop.path() == "/")
    {
        m_pImpl->PopulateThisPc(m_pImpl->m_arPanes.front());
    }
    else
    {
        m_pImpl->RequestList(m_pImpl->m_arPanes.front(), tDesktop);
    }
    return true;
}

void TransferPage::SetBounds(const int nX, const int nY, const int nWidth, const int nHeight)
{
    detail::SetChildBounds(m_pImpl->m_hHwnd, nX, nY, nWidth, nHeight);
}

void TransferPage::Show(const bool bVisible)
{
    auto *pState = m_pImpl.get();
    const auto tWindow = pState->m_hHwnd;
    const std::weak_ptr<Impl::TAsyncLifetime> pWeak = pState->m_pAsyncLifetime;
    const auto tAlive = [&]
    {
        const auto tLifetime = pWeak.lock();
        if (!tLifetime)
        {
            return false;
        }
        std::scoped_lock tLock(tLifetime->mutex);
        return tLifetime->m_bAlive && tLifetime->m_hWindow == tWindow;
    };
    {
        std::scoped_lock tLock(pState->m_pAsyncLifetime->mutex);
        pState->m_pAsyncLifetime->m_bQueueVisible = bVisible;
    }
    if (bVisible)
    {
        pState->RefreshQueue(); // 错误回调可同步关闭整个页面。
    }
    else
    {
        pState->CancelQueueRefresh();
        pState->CancelTabDrag();
        for (auto &[id, cache] : pState->m_arQueueDetails)
        {
            (void)id;
            pState->MarkDetailCacheIdle(cache);
        }
        pState->PruneDetailCaches();
    }
    if (!tAlive())
    {
        return;
    }
    ShowWindow(tWindow, bVisible ? SW_SHOW : SW_HIDE); // 原生显示通知同样可重入销毁。
    if (!tAlive())
    {
        return;
    }
    if (bVisible)
    {
        pState->DrainDirectoryResults();
        if (!tAlive())
        {
            return;
        }
        pState->DrainMutationResults(); // 此后不再访问state或Page本体。
    }
}

void TransferPage::ApplyTheme()
{
    detail::ApplyThemeToWindowTree(m_pImpl->m_hHwnd);
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->Layout(tRect.right, tRect.bottom);
    RedrawWindow(m_pImpl->m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

TransferPaneId TransferPage::AddLocalPane(std::wstring sTitle)
{
    if (sTitle.empty())
    {
        sTitle = L"本地主机";
    }
    return m_pImpl->AppendLocal(std::move(sTitle));
}

TransferPaneId TransferPage::AddRemotePane(std::wstring sServerName, std::wstring sInitialPath)
{
    if (sServerName.empty())
    {
        sServerName = L"远程服务器";
    }
    return m_pImpl->AppendRemote(
        sServerName, SafeServerId(sServerName), ToUtf8(sInitialPath.empty() ? L"/" : sInitialPath), nullptr);
}

TransferPaneId TransferPage::AddRemotePane(std::wstring sServerName,
                                           std::string sServerId,
                                           std::shared_ptr<transfer::IFileEndpoint> pEndpoint,
                                           std::string sInitialPath)
{
    if (sServerName.empty())
    {
        sServerName = L"远程服务器";
    }
    if (sServerId.empty())
    {
        sServerId = SafeServerId(sServerName);
    }
    return m_pImpl->AppendRemote(
        std::move(sServerName), std::move(sServerId), std::move(sInitialPath), std::move(pEndpoint));
}

TransferPaneId TransferPage::AddPendingRemotePane(std::wstring sServerName, std::string sServerId)
{
    const TransferPaneId tId = m_pImpl->AppendRemote(std::move(sServerName), std::move(sServerId), "/", nullptr);
    SetPaneViewState(tId, {ViewPhase::Connecting, L"正在连接服务器…", ViewRecoveryAction::None});
    return tId;
}

bool TransferPage::ClosePane(const TransferPaneId tId)
{
    return m_pImpl->RemovePane(tId);
}

void TransferPage::ResetRemotePanes()
{
    std::vector<TransferPaneId> arIds;
    for (const auto &tPane : m_pImpl->m_arPanes)
    {
        if (!tPane.m_bLocal)
        {
            arIds.push_back(tPane.m_tId);
        }
    }
    for (const TransferPaneId tId : arIds)
    {
        m_pImpl->RemovePane(tId);
    }
}

bool TransferPage::BindPaneEndpoint(const TransferPaneId tId,
                                    std::shared_ptr<transfer::IFileEndpoint> pEndpoint,
                                    transfer::FileUri tLocation)
{
    Impl::Pane *pPane = m_pImpl->FindPane(tId);
    if (!pPane || !pEndpoint || !pEndpoint->accepts(tLocation))
    {
        return false;
    }
    // 绑定是新的端点身份，即使URI相同也不能复用旧连接尚未返回的目录请求。
    pPane->InvalidateDirectoryLoad();
    if (!m_pImpl->ReleasePaneEndpoint(*pPane))
    {
        return false;
    }
    pPane->m_pEndpoint = std::move(pEndpoint);
    pPane->m_bEndpointDisabled = false;
    pPane->m_tViewState = {ViewPhase::Loading, L"正在加载目录…", ViewRecoveryAction::None};
    return m_pImpl->RequestList(*pPane, std::move(tLocation));
}

void TransferPage::SetPaneViewState(const TransferPaneId tId, ViewState tState)
{
    Impl::Pane *pPane = m_pImpl->FindPane(tId);
    if (!pPane)
    {
        return;
    }
    pPane->m_tViewState = std::move(tState);
    if (pPane->m_tViewState.phase == ViewPhase::Connecting || pPane->m_tViewState.phase == ViewPhase::Disconnected ||
        pPane->m_tViewState.phase == ViewPhase::Error)
    {
        pPane->InvalidateDirectoryLoad();
        (void)m_pImpl->ReleasePaneEndpoint(*pPane);
        m_pImpl->PopulateUnboundRemote(*pPane);
    }
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
}

void TransferPage::SetPaneActionCallback(PaneActionCallback tCallback)
{
    m_pImpl->m_tPaneActionCallback = std::move(tCallback);
}

bool TransferPage::NavigatePane(const TransferPaneId tId, transfer::FileUri tLocation)
{
    Impl::Pane *pPane = m_pImpl->FindPane(tId);
    return pPane && m_pImpl->RequestList(*pPane, std::move(tLocation));
}

bool TransferPage::RefreshPane(const TransferPaneId tId)
{
    Impl::Pane *pPane = m_pImpl->FindPane(tId);
    return pPane && m_pImpl->RequestList(*pPane, pPane->m_tLocation);
}

bool TransferPage::HandleEnterKey(const HWND hFocusedControl)
{
    if (!hFocusedControl || !m_pImpl->m_hHwnd || !IsChild(m_pImpl->m_hHwnd, hFocusedControl))
    {
        return false;
    }
    Impl::Pane *pPane = m_pImpl->FindPaneByPath(hFocusedControl);
    if (!pPane)
    {
        return false;
    }
    m_pImpl->NavigateFromPathControl(*pPane);
    return true;
}

std::optional<transfer::FileUri> TransferPage::pane_location(const TransferPaneId tId) const
{
    const Impl::Pane *pPane = m_pImpl->FindPane(tId);
    if (!pPane)
    {
        return std::nullopt;
    }
    return pPane->m_tLocation;
}

void TransferPage::SetAsyncDirectoryList(AsyncDirectoryList tCallback)
{
    m_pImpl->m_tAsyncDirectoryList = std::move(tCallback);
}

void TransferPage::SetTransferManager(std::shared_ptr<transfer::TransferManager> pManager)
{
    m_pImpl->CancelQueueRefresh();
    if (m_pImpl->m_pTransferManager != pManager)
    {
        KillTimer(m_pImpl->m_hHwnd, tKDetailCacheTimerId);
        m_pImpl->m_arQueueDetails.clear();
        m_pImpl->m_arQueueJobSpeeds.clear();
        m_pImpl->m_tQueueItemSpeeds.clear();
        m_pImpl->m_arObservedTerminalJobs.clear();
        // 不同管理器可重用任务/子项ID；展开状态与行索引不能跨身份继承。
        m_pImpl->m_arExpandedQueueJobs.clear();
        m_pImpl->m_arExpandedQueueItems.clear();
        m_pImpl->m_arQueueJobRows.clear();
        m_pImpl->m_tQueueVisibleItemRows.clear();
        m_pImpl->m_arQueueRunningVisibleItems.clear();
        m_pImpl->m_bQueueLayoutDirty = true;
    }
    m_pImpl->m_nQueueJobsRevision = 0;
    m_pImpl->m_pTransferManager = std::move(pManager);
    if (m_pImpl->m_pTransferManager)
    {
        const auto tConcurrency = std::clamp<std::size_t>(m_pImpl->m_pTransferManager->concurrency(), 1, 8);
        m_pImpl->m_nConcurrencyValue = static_cast<int>(tConcurrency);
    }
    m_pImpl->SyncConcurrencyEdit();
    m_pImpl->RefreshQueue();
    m_pImpl->Relayout();
}

void TransferPage::NotifyQueueChanged() noexcept
{
    const auto &tLifetime = m_pImpl->m_pAsyncLifetime;
    std::scoped_lock tLock(tLifetime->mutex);
    if (!tLifetime->m_bAlive || !tLifetime->m_hWindow || !tLifetime->m_bQueueVisible ||
        tLifetime->m_bQueueUpdatePending)
    {
        return;
    }
    // 标记与PostMessage共用短锁；队列配额满时保留dirty，通过WM_PAINT兜底。
    // 尤其不能漏掉最后一次完成通知，否则没有后续事件可修正列表。
    tLifetime->m_bQueueUpdatePending = true;
    if (!PostMessageW(tLifetime->m_hWindow, nKQueueChangedMessage, 0, 0))
    {
        InvalidateRect(tLifetime->m_hWindow, nullptr, FALSE);
    }
}

void TransferPage::SetShellDragResolver(transfer::CancellableEndpointResolver tResolver)
{
    m_pImpl->m_tShellDrag.SetResolver(std::move(tResolver));
}

void TransferPage::ShutdownShellDrags() noexcept
{
    m_pImpl->m_tShellDrag.Shutdown();
}

void TransferPage::ReleaseFileEndpoints() noexcept
{
    for (auto &tPane : m_pImpl->m_arPanes)
    {
        tPane.InvalidateDirectoryLoad();
        if (!m_pImpl->ReleasePaneEndpoint(tPane))
        {
            // 此入口仅供最终退出，Reactor仍存活。极端OOM导致交接失败时必须在
            // 所有者关闭前同步归还，不能让Page残留借用已销毁Reactor的代理。
            // 日常状态切换/关闭窗格不走此兜底，仍保留并禁用端点以便稍后重试。
            tPane.m_pEndpoint.reset();
        }
    }
}

void TransferPage::SetRemoteEditCallback(RemoteEditCallback tCallback)
{
    m_pImpl->m_tRemoteEditCallback = std::move(tCallback);
}

void TransferPage::SetPaneClosedCallback(PaneClosedCallback tCallback)
{
    m_pImpl->m_tPaneClosedCallback = std::move(tCallback);
}

void TransferPage::SetPaneNavigatedCallback(PaneNavigatedCallback tCallback)
{
    m_pImpl->m_tPaneNavigatedCallback = std::move(tCallback);
}

void TransferPage::SetServerOptions(std::vector<TransferServerOption> arServers)
{
    m_pImpl->m_arServerOptions = std::move(arServers);
    m_pImpl->Relayout();
}

bool TransferPage::ActivateServer(const std::string_view sServerId)
{
    if (sServerId.empty() || !m_pImpl->m_tOpenRemoteSessionCallback)
    {
        return false;
    }
    m_pImpl->m_tOpenRemoteSessionCallback(std::string(sServerId));
    return true;
}

void TransferPage::SetOpenRemoteSessionCallback(OpenRemoteSessionCallback tCallback)
{
    m_pImpl->m_tOpenRemoteSessionCallback = std::move(tCallback);
}

void TransferPage::SetStatusCallback(StatusCallback tCallback)
{
    m_pImpl->m_tStatusCallback = std::move(tCallback);
}

std::wstring TransferPage::status_message() const
{
    return m_pImpl->m_sLastStatus;
}

bool TransferPage::CancelFileOperations()
{
    return m_pImpl->CancelFileOperations();
}

std::size_t TransferPage::detail_cache_bytes() const noexcept
{
    std::size_t nBytes{};
    for (const auto &[id, cache] : m_pImpl->m_arQueueDetails)
    {
        (void)id;
        nBytes += Impl::DetailCacheBytes(cache);
    }
    return nBytes;
}

std::size_t TransferPage::pane_count() const noexcept
{
    return m_pImpl->m_arPanes.size();
}

std::optional<TransferPaneId> TransferPage::pane_id_at(const std::size_t nIndex) const noexcept
{
    if (nIndex >= m_pImpl->m_arPanes.size())
    {
        return std::nullopt;
    }
    return m_pImpl->m_arPanes[nIndex].m_tId;
}

HWND TransferPage::hwnd() const noexcept
{
    return m_pImpl->m_hHwnd;
}

} // namespace SLink::ui
