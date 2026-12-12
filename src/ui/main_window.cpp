#include "core/logging.hpp"
// 无传统标题栏的主窗口、顶层菜单、自绘导航、页面切换、DPI/主题变化和 UI 任务消息
// 分发实现。
#include "ui/main_window.hpp"
#include "ui/table_control.hpp"

#include "resource.h"
#include "slink_version.hpp"
#include "ui/editor_page.hpp"
#include "ui/port_forward_page.hpp"
#include "ui/retained_ui.hpp"
#include "ui/sidebar_control.hpp"
#include "ui/terminal_page.hpp"
#include "ui/terminal_workspace.hpp"
#include "ui/transfer_page.hpp"
#include "ui/win32_ui_internal.hpp"
#include "ui_task_queue.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <commctrl.h>
#include <cwctype>
#include <deque>
#include <mutex>
#include <optional>
#include <ranges>
#include <unordered_set>
#include <utility>
#include <windowsx.h>

namespace SLink::ui
{
namespace
{

constexpr wchar_t chKMainWindowClass[] = L"SLink.MainWindow";
constexpr int nKNavigationFirstId = 1100;
constexpr int nKManageServersId = 1200;
constexpr int nKAccountPasswordsId = 1208;
constexpr int nKToggleServersId = 1201;
constexpr int nKDarkThemeId = 1202;
constexpr int nKLightThemeId = 1203;
constexpr int nKSharedServerSearchId = 1204;
constexpr int nKSharedServerListId = 1205;
constexpr int nKServerUngroupedId = 1206;
constexpr int nKEditorWordWrapId = 1207;
constexpr int nKHistorySuggestionsId = 1220;
constexpr int nKHistoryPersistenceId = 1221;
constexpr int nKHistoryManagerId = 1222;
// 分组 ID 只允许字母、数字和 -_.；该保留值可安全表示未分组标题的折叠状态。
constexpr std::string_view sKUngroupedCollapseKey = "@ungrouped";
constexpr int nKMinimizeWindowId = 1210;
constexpr int nKMaximizeWindowId = 1211;
constexpr int nKCloseWindowId = 1212;
constexpr UINT nKUiTaskMessage = WM_APP + 0x51;
constexpr UINT_PTR tKLayoutTimerId = 1;
constexpr UINT_PTR tKMotionTimerId = 2;
constexpr UINT_PTR tKIdleMaintenanceTimerId = 3;
constexpr UINT_PTR tKTableBufferTimerId = 4;
constexpr UINT nKTableBufferReuseMs = 2000;
constexpr std::size_t nKHiddenTableBufferBytes = 8U * 1024U * 1024U;
constexpr int nKNavigationIndicatorId = 1240;
constexpr int nKSidebarIndicatorId = 1241;
constexpr UINT nKLayoutIntervalMs = 16;
constexpr ULONGLONG tKNavigationMotionMs = 120;
constexpr ULONGLONG tKSidebarMotionMs = 100;
constexpr wchar_t chKSidebarResizeGuideClass[] = L"SLink.SharedSidebarResizeGuide";
constexpr COLORREF tKResizeGuideTransparentColor = RGB(1, 2, 3);

bool ClientAnimationsEnabled() noexcept
{
    BOOL bEnabled = TRUE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &bEnabled, 0) == FALSE || bEnabled != FALSE;
}

LRESULT CALLBACK SidebarResizeGuideProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    if (nMessage == WM_PAINT)
    {
        PAINTSTRUCT tPaint{};
        const HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tClient{};
        GetClientRect(hWindow, &tClient);
        const HBRUSH hTransparent = CreateSolidBrush(tKResizeGuideTransparentColor);
        FillRect(hDc, &tClient, hTransparent);
        DeleteObject(hTransparent);
        const HBRUSH hDash = CreateSolidBrush(detail::kMutedTextColor);
        const int nDashHeight = std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
        const int nStep = nDashHeight + std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
        for (int nY = 0; nY < tClient.bottom; nY += nStep)
        {
            RECT tMark{0, nY, tClient.right, std::min(static_cast<int>(tClient.bottom), nY + nDashHeight)};
            FillRect(hDc, &tMark, hDash);
        }
        DeleteObject(hDash);
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

struct TNavigationItem
{
    MainPage m_tPage;
    const wchar_t *m_pLabel;
};

constexpr std::array arKNavigationItems{
    TNavigationItem{MainPage::Terminal, L"终端"},
    TNavigationItem{MainPage::Transfer, L"传输"},
    TNavigationItem{MainPage::Editor, L"编辑"},
    TNavigationItem{MainPage::PortForward, L"转发"},
    TNavigationItem{MainPage::Settings, L"设置"},
};
constexpr int nKNavigationCount = static_cast<int>(arKNavigationItems.size());

void EnablePerMonitorDpi()
{
    using SetDpiAwarenessFn = BOOL(WINAPI *)(DPI_AWARENESS_CONTEXT);
    const auto tSetAwareness = reinterpret_cast<SetDpiAwarenessFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"));
    if (tSetAwareness)
    {
        tSetAwareness(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

} // namespace

struct MainWindow::Impl
{
    HINSTANCE m_hInstance{};
    HWND m_hHwnd{};
    MainPage m_tActivePage{MainPage::Terminal};
    bool m_bNavigationInitialized{};
    int m_nSettingsScrollDip{};
    int m_nSettingsScrollMaxDip{};
    detail::UiSurface m_tSurface;
    std::unique_ptr<TerminalPage> m_pTerminal = std::make_unique<TerminalPage>();
    std::unique_ptr<TransferPage> m_pTransfer = std::make_unique<TransferPage>();
    std::unique_ptr<EditorPage> m_pEditor = std::make_unique<EditorPage>();
    std::unique_ptr<PortForwardPage> m_pPortForward = std::make_unique<PortForwardPage>();
    HWND m_hServerSearch{};
    HWND m_hServerList{};
    HWND m_hSidebarResizeGuide{};
    HFONT m_hServerFont{};
    HFONT m_hSearchFont{};
    struct TVisibleServerRow
    {
        std::optional<std::size_t> m_nServerIndex;
        std::string m_sGroupId;
    };
    std::vector<ServerSidebarGroup> m_arServerGroups;
    std::vector<ServerSidebarItem> m_arServerItems;
    std::vector<TVisibleServerRow> m_arVisibleServerRows;
    std::unordered_set<std::string> m_arCollapsedServerGroups;
    std::function<bool(const std::vector<std::string> &)> m_arCollapsedGroupsChanged;
    std::function<bool(bool)> m_bServerUngroupedChanged;
    bool m_bServerUngrouped{};
    bool m_bEditorWordWrap{};
    std::function<bool(bool)> m_bEditorWordWrapChanged;
    std::string m_sSelectedServerId;
    std::size_t m_nVisibleServerCount{};
    bool m_bRebuildingServerList{};
    std::mutex m_tUiTaskMutex;
    std::deque<std::function<void()>> m_arUiTasks;
    std::function<void()> m_tServerManagerCallback;
    std::function<void()> m_tAccountPasswordsCallback;
    std::function<void()> m_tCommandHistoryManagerCallback;
    std::function<bool(bool, bool)> m_bCommandHistoryChanged;
    bool m_bCommandHistoryEnabled{true};
    bool m_bCommandHistoryPersist{true};
    std::function<void(std::function<void(bool)>)> m_bCloseRequestCallback;
    bool m_bClosePending{};
    std::function<std::optional<std::chrono::steady_clock::time_point>()> m_tIdleMaintenance;
    std::optional<std::chrono::steady_clock::time_point> m_tIdleMaintenanceDeadline;
    std::function<bool(theme::Mode)> m_bThemeChangedCallback;
    theme::Mode m_tSelectedTheme{theme::CurrentMode()};
    int m_nTitleBarHeight{};
    UINT m_nLayoutDpi{};
    SIZE m_tPendingLayoutSize{};
    bool m_bLayoutTimerPending{};
    bool m_bMinimized{};
    ULONGLONG m_nTableBufferDeadline{};
    bool m_bMotionEnabled{ClientAnimationsEnabled()};
    bool m_bNavMotionActive{};
    bool m_bSidebarMotionActive{};
    ULONGLONG m_tNavMotionStart{};
    ULONGLONG m_tSidebarMotionStart{};
    float m_fNavIndicatorX{-1.0F};
    float m_fNavMotionFrom{};
    float m_fNavMotionTarget{};
    float m_fSidebarIndicatorWidth{-1.0F};
    float m_fSidebarMotionFrom{};
    float m_fSidebarMotionTarget{};
    bool m_bServerSidebarVisible{true};
    int m_nServerSidebarWidthDip{theme::kServerSidebarWidth};
    RECT m_tServerSearchFrame{};
    RECT m_tServerManagerButton{};
    RECT m_tServerListFrame{};
    SIZE m_tServerSearchRegion{};
    bool m_bResizingServerSidebar{};
    int m_nSidebarResizeStart{};
    int m_nSidebarResizePreview{-1};

    ~Impl()
    {
        if (m_hSidebarResizeGuide && IsWindow(m_hSidebarResizeGuide))
        {
            DestroyWindow(m_hSidebarResizeGuide);
        }
        if (m_hHwnd && IsWindow(m_hHwnd))
        {
            DestroyWindow(m_hHwnd);
        }
        if (m_hServerFont)
        {
            DeleteObject(m_hServerFont);
        }
        if (m_hSearchFont)
        {
            DeleteObject(m_hSearchFont);
        }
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
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }

        switch (nMessage)
        {
        case WM_NCCALCSIZE:
        {
            // 主窗口的顶栏和边缘都由 surface 绘制。保留 WS_THICKFRAME 供系统缩放/
            // 贴靠使用，但不能再给默认非客户区预留一圈没有被自绘覆盖的浅色外框。
            auto *pClient =
                nWparam ? &reinterpret_cast<NCCALCSIZE_PARAMS *>(nLparam)->rgrc[0] : reinterpret_cast<RECT *>(nLparam);
            if (pClient && IsZoomed(hWindow))
            {
                MONITORINFO tMonitor{sizeof(tMonitor)};
                if (GetMonitorInfoW(MonitorFromRect(pClient, MONITOR_DEFAULTTONEAREST), &tMonitor))
                {
                    pClient->left = std::max(pClient->left, tMonitor.rcWork.left);
                    pClient->top = std::max(pClient->top, tMonitor.rcWork.top);
                    pClient->right = std::min(pClient->right, tMonitor.rcWork.right);
                    pClient->bottom = std::min(pClient->bottom, tMonitor.rcWork.bottom);
                }
            }
            return 0;
        }
        case WM_NCACTIVATE:
            if (!IsIconic(hWindow))
            {
                // 弹窗禁用/激活 owner 时，默认处理仍会按 WS_THICKFRAME 重画系统边框。
                // 保留系统激活状态更新，但用 -1 禁止覆盖已自绘的窗口边缘。
                return DefWindowProcW(hWindow, nMessage, nWparam, -1);
            }
            break;
        case WM_NCPAINT:
            if (!IsIconic(hWindow))
            {
                return 0; // 全窗口已是客户区；普通及失活边框都由 surface 负责。
            }
            break;
        case nKUiTaskMessage:
            pSelf->DrainUiTasks();
            return 0;
        case WM_CREATE:
            return pSelf->CreateChildren() ? 0 : -1;
        case WM_SIZE:
        {
            if (nWparam == SIZE_MINIMIZED)
            {
                pSelf->m_bMinimized = true;
                // 最小化不是内容布局：保留最后有效尺寸，并撤销尚未提交的缩放计时器。
                // 否则零尺寸或图标尺寸会破坏绘制资源/终端网格，恢复后又没有子窗口重绘。
                pSelf->CancelScheduledLayout();
                pSelf->CancelTableBufferRelease();
                table::ReleaseSharedBackBuffer();
                return 0;
            }
            // MAXHIDE/MAXSHOW 是其他窗口最大化/还原时的广播，不是本窗口恢复。
            // 仅自身的有效尺寸通知、且确实不再最小化时，才能消费恢复标记。
            if ((nWparam != SIZE_RESTORED && nWparam != SIZE_MAXIMIZED) || IsIconic(hWindow))
            {
                return 0;
            }
            const bool bRestoring = std::exchange(pSelf->m_bMinimized, false);
            if (bRestoring)
            {
                // 恢复不走普通缩放的延迟提交。页面 SetBounds 使用 SWP_NOREDRAW，
                // 即使恢复前后尺寸相同，也必须显式使可见子控件失效，而不是只画顶栏。
                pSelf->CommitLayoutNow();
                if (pSelf->m_tActivePage == MainPage::Editor)
                {
                    pSelf->m_pEditor->RefreshLayout();
                }
                RedrawWindow(hWindow, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
            }
            else
            {
                pSelf->ScheduleLayout(LOWORD(nLparam), HIWORD(nLparam));
            }
            return 0;
        }
        case WM_TIMER:
            if (nWparam == tKTableBufferTimerId)
            {
                // KillTimer 不撤回已排队消息；旧回收不能清掉刚返回文件页正在使用的缓存。
                if (pSelf->m_nTableBufferDeadline != 0)
                {
                    const auto nNow = GetTickCount64();
                    if (nNow < pSelf->m_nTableBufferDeadline)
                    {
                        // 提前到达的计时消息只重排剩余期限，避免忽略后再多留完整两秒。
                        if (!SetTimer(hWindow,
                                      tKTableBufferTimerId,
                                      static_cast<UINT>(pSelf->m_nTableBufferDeadline - nNow),
                                      nullptr))
                        {
                            pSelf->CancelTableBufferRelease();
                            table::ReleaseSharedBackBuffer();
                        }
                        return 0;
                    }
                    pSelf->CancelTableBufferRelease();
                    if (pSelf->m_tActivePage == MainPage::Terminal || pSelf->m_tActivePage == MainPage::Settings)
                    {
                        table::ReleaseSharedBackBuffer();
                    }
                }
                return 0;
            }
            if (nWparam == tKIdleMaintenanceTimerId)
            {
                KillTimer(hWindow, tKIdleMaintenanceTimerId);
                const auto tDue = std::exchange(pSelf->m_tIdleMaintenanceDeadline, std::nullopt);
                if (!tDue)
                {
                    return 0; // 已排队的旧消息不应唤醒已经取消的维护。
                }
                if (std::chrono::steady_clock::now() < *tDue)
                {
                    pSelf->ScheduleIdleMaintenance(*tDue);
                    return 0;
                }
                if (pSelf->m_tIdleMaintenance)
                {
                    try
                    {
                        if (const auto tNext = pSelf->m_tIdleMaintenance())
                        {
                            pSelf->ScheduleIdleMaintenance(*tNext);
                        }
                    }
                    catch (...)
                    {
                        core::LogWarn(L"SLink: idle resource maintenance deferred.\n");
                    }
                }
                return 0;
            }
            if (nWparam == tKLayoutTimerId)
            {
                pSelf->CommitScheduledLayout();
                return 0;
            }
            if (nWparam == tKMotionTimerId)
            {
                pSelf->TickMotion();
                return 0;
            }
            break;
        case WM_SETTINGCHANGE:
            pSelf->m_bMotionEnabled = ClientAnimationsEnabled();
            // 顶层窗口收到系统动画偏好变化后同步给子页面；子页面各自停止标签计时器。
            if (pSelf->m_pTerminal->hwnd())
            {
                SendMessageW(pSelf->m_pTerminal->hwnd(), nMessage, nWparam, nLparam);
            }
            if (pSelf->m_pTransfer->hwnd())
            {
                SendMessageW(pSelf->m_pTransfer->hwnd(), nMessage, nWparam, nLparam);
            }
            if (pSelf->m_pEditor->hwnd())
            {
                SendMessageW(pSelf->m_pEditor->hwnd(), nMessage, nWparam, nLparam);
            }
            if (!pSelf->m_bMotionEnabled)
            {
                pSelf->m_bNavMotionActive = false;
                pSelf->m_bSidebarMotionActive = false;
                pSelf->m_fNavIndicatorX = pSelf->m_fNavMotionTarget;
                pSelf->m_fSidebarIndicatorWidth = pSelf->m_fSidebarMotionTarget;
                KillTimer(hWindow, tKMotionTimerId);
                pSelf->CommitLayoutNow();
            }
            break;
        case WM_COMMAND:
            if (LOWORD(nWparam) == nKSharedServerSearchId && HIWORD(nWparam) == EN_CHANGE)
            {
                pSelf->PopulateServerList();
                return 0;
            }
            break;
        case WM_NOTIFY:
        {
            const auto *pHeader = reinterpret_cast<const NMHDR *>(nLparam);
            if (pHeader && pHeader->hwndFrom == pSelf->m_hServerList)
            {
                if (pHeader->code == TVN_SELCHANGEDW && !pSelf->m_bRebuildingServerList)
                {
                    if (const auto tSelected = pSelf->SelectedServerIndex())
                    {
                        pSelf->m_sSelectedServerId = pSelf->m_arServerItems[*tSelected].id;
                    }
                }
                if (pHeader->code == NM_CLICK)
                {
                    pSelf->ToggleSelectedGroup();
                }
                if (pHeader->code == NM_RETURN)
                {
                    pSelf->ToggleSelectedGroup();
                }
                if (pHeader->code == NM_DBLCLK)
                {
                    if (pSelf->SelectedServerIndex())
                    {
                        pSelf->ActivateSelectedServer();
                    }
                }
                return 0;
            }
            break;
        }
        case WM_DPICHANGED:
        {
            const RECT *pSuggested = reinterpret_cast<const RECT *>(nLparam);
            SetWindowPos(hWindow,
                         nullptr,
                         pSuggested->left,
                         pSuggested->top,
                         pSuggested->right - pSuggested->left,
                         pSuggested->bottom - pSuggested->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            pSelf->m_tSurface.DpiChanged();
            pSelf->RecreateSidebarFonts();
            pSelf->CommitLayoutNow();
            return 0;
        }
        case WM_MOUSEMOVE:
            if (pSelf->m_bResizingServerSidebar)
            {
                pSelf->UpdateSidebarResize({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
                return 0;
            }
            pSelf->m_tSurface.PointerMove({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            return 0;
        case WM_MOUSELEAVE:
            pSelf->m_tSurface.PointerLeave();
            return 0;
        case WM_MOUSEWHEEL:
            if (pSelf->m_tActivePage == MainPage::Settings)
            {
                pSelf->ScrollSettings(-MulDiv(GET_WHEEL_DELTA_WPARAM(nWparam), 48, WHEEL_DELTA));
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (pSelf->m_tActivePage == MainPage::Settings)
            {
                switch (nWparam)
                {
                case VK_NEXT:
                    pSelf->ScrollSettings(180);
                    return 0;
                case VK_PRIOR:
                    pSelf->ScrollSettings(-180);
                    return 0;
                case VK_HOME:
                    pSelf->ScrollSettings(-pSelf->m_nSettingsScrollMaxDip);
                    return 0;
                case VK_END:
                    pSelf->ScrollSettings(pSelf->m_nSettingsScrollMaxDip);
                    return 0;
                }
            }
            break;
        case WM_LBUTTONDOWN:
            if (pSelf->BeginSidebarResize({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                return 0;
            }
            if (pSelf->m_tSurface.PointerDown({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                return 0;
            }
            if (pSelf->IsTitleBarDragPoint({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                POINT tScreen{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
                ClientToScreen(hWindow, &tScreen);
                ReleaseCapture();
                SendMessageW(hWindow, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(tScreen.x, tScreen.y));
                return 0;
            }
            break;
        case WM_LBUTTONDBLCLK:
            if (pSelf->IsTitleBarDragPoint({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}))
            {
                pSelf->ToggleMaximize();
                return 0;
            }
            break;
        case WM_LBUTTONUP:
        {
            if (pSelf->m_bResizingServerSidebar)
            {
                pSelf->EndSidebarResize(true);
                return 0;
            }
            const auto tClicked = pSelf->m_tSurface.PointerUp({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            if (tClicked)
            {
                pSelf->HandleClick(*tClicked);
                return 0;
            }
            break;
        }
        case WM_CAPTURECHANGED:
            if (pSelf->m_bResizingServerSidebar)
            {
                pSelf->EndSidebarResize(false);
            }
            pSelf->m_tSurface.CancelPointer();
            return 0;
        case WM_SETCURSOR:
            // 非客户区交回系统设置缩放光标，不能被导航/侧栏残留的悬停状态覆盖。
            if (LOWORD(nLparam) != HTCLIENT)
            {
                break;
            }
            if (pSelf->SetSidebarResizeCursor())
            {
                return TRUE;
            }
            if (pSelf->m_tSurface.hovered_id() != 0)
            {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_CTLCOLOREDIT:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            if (reinterpret_cast<HWND>(nLparam) == pSelf->m_hServerSearch)
            {
                SetTextColor(hDc, detail::kTextColor);
                SetBkColor(hDc, detail::kPanelAltColor);
                return reinterpret_cast<LRESULT>(detail::PanelAltThemeBrush());
            }
            break;
        }
        case WM_NCHITTEST:
            return pSelf->NonClientHitTest({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
        case WM_PAINT:
            pSelf->m_tSurface.Paint(detail::UiColor(detail::kWindowColor));
            return 0;
        case WM_PRINTCLIENT:
        {
            RECT tBounds{};
            GetClientRect(hWindow, &tBounds);
            pSelf->m_tSurface.PaintTo(reinterpret_cast<HDC>(nWparam), tBounds, detail::UiColor(detail::kWindowColor));
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            if (pSelf->m_bClosePending)
            {
                return 0;
            }
            if (pSelf->m_bCloseRequestCallback)
            {
                pSelf->m_bClosePending = true;
                pSelf->m_pTerminal->workspace().SetEnabled(false);
                // 检查期间冻结交互，但继续泵消息，后台保存/认证及 UI 完成事件可正常结束。
                EnableWindow(hWindow, FALSE);
                try
                {
                    pSelf->m_bCloseRequestCallback(
                        [pSelf, hWindow](bool bAllowed)
                        {
                            if (!pSelf->m_bClosePending)
                            {
                                return;
                            }
                            pSelf->m_bClosePending = false;
                            EnableWindow(hWindow, TRUE);
                            if (!bAllowed)
                            {
                                pSelf->m_pTerminal->workspace().SetEnabled(true);
                            }
                            if (bAllowed)
                            {
                                ShowWindow(hWindow, SW_HIDE);
                                PostQuitMessage(0);
                            }
                        });
                }
                catch (...)
                {
                    pSelf->m_bClosePending = false;
                    EnableWindow(hWindow, TRUE);
                    pSelf->m_pTerminal->workspace().SetEnabled(true);
                    ::SLink::ui::ShowMessageDialog(
                        hWindow, L"无法保存退出快照，窗口已保留，请重试。", L"SLink", MB_OK | MB_ICONERROR);
                }
                return 0;
            }
            // 先结束消息循环，让 Application 按依赖顺序保存编辑缓冲、停止网络任务。
            // HWND 由 MainWindow 析构最后销毁，不能在正文快照之前销毁 Scintilla。
            ShowWindow(hWindow, SW_HIDE);
            pSelf->m_pTerminal->workspace().SetEnabled(false);
            PostQuitMessage(0);
            return 0;
        case WM_DESTROY:
            KillTimer(hWindow, tKLayoutTimerId);
            pSelf->CancelTableBufferRelease();
            table::ReleaseSharedBackBuffer();
            pSelf->m_bLayoutTimerPending = false;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    bool IsTitleBarDragPoint(const POINT tPoint) const noexcept
    {
        if (tPoint.y < 0 || tPoint.y >= m_nTitleBarHeight)
        {
            return false;
        }
        for (const detail::UiElement &tElement : m_tSurface.elements())
        {
            if (tElement.id == 0 || !tElement.visible || !tElement.enabled)
            {
                continue;
            }
            if (tPoint.x >= tElement.bounds.left && tPoint.x < tElement.bounds.right &&
                tPoint.y >= tElement.bounds.top && tPoint.y < tElement.bounds.bottom)
            {
                return false;
            }
        }
        return true;
    }

    int ResizeBorder() const noexcept
    {
        if (!m_hHwnd || IsZoomed(m_hHwnd))
        {
            return 0;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        return GetSystemMetricsForDpi(SM_CXSIZEFRAME, nDpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, nDpi);
    }

    LRESULT NonClientHitTest(const POINT tScreen) const noexcept
    {
        if (!m_hHwnd || IsZoomed(m_hHwnd))
        {
            return HTCLIENT;
        }
        RECT tWindowRect{};
        GetWindowRect(m_hHwnd, &tWindowRect);
        const int nFrame = ResizeBorder();
        const bool bLeft = tScreen.x < tWindowRect.left + nFrame;
        const bool bRight = tScreen.x >= tWindowRect.right - nFrame;
        const bool bTop = tScreen.y < tWindowRect.top + nFrame;
        const bool bBottom = tScreen.y >= tWindowRect.bottom - nFrame;
        if (bTop && bLeft)
        {
            return HTTOPLEFT;
        }
        if (bTop && bRight)
        {
            return HTTOPRIGHT;
        }
        if (bBottom && bLeft)
        {
            return HTBOTTOMLEFT;
        }
        if (bBottom && bRight)
        {
            return HTBOTTOMRIGHT;
        }
        if (bLeft)
        {
            return HTLEFT;
        }
        if (bRight)
        {
            return HTRIGHT;
        }
        if (bTop)
        {
            return HTTOP;
        }
        if (bBottom)
        {
            return HTBOTTOM;
        }
        return HTCLIENT;
    }

    void ToggleMaximize() const
    {
        ShowWindow(m_hHwnd, IsZoomed(m_hHwnd) ? SW_RESTORE : SW_MAXIMIZE);
    }

    bool RegisterWindowClass() const
    {
        WNDCLASSEXW tWc{sizeof(tWc)};
        tWc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        tWc.lpfnWndProc = &WindowProc;
        tWc.hInstance = m_hInstance;
        tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tWc.hIcon = static_cast<HICON>(LoadImageW(m_hInstance,
                                                  MAKEINTRESOURCEW(IDI_SLINK),
                                                  IMAGE_ICON,
                                                  GetSystemMetrics(SM_CXICON),
                                                  GetSystemMetrics(SM_CYICON),
                                                  LR_DEFAULTCOLOR));
        tWc.hIconSm = static_cast<HICON>(LoadImageW(m_hInstance,
                                                    MAKEINTRESOURCEW(IDI_SLINK),
                                                    IMAGE_ICON,
                                                    GetSystemMetrics(SM_CXSMICON),
                                                    GetSystemMetrics(SM_CYSMICON),
                                                    LR_DEFAULTCOLOR));
        tWc.lpszClassName = chKMainWindowClass;
        const ATOM tAtom = RegisterClassExW(&tWc);
        if (tAtom == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
        WNDCLASSEXW tGuide{sizeof(tGuide)};
        tGuide.lpfnWndProc = &SidebarResizeGuideProc;
        tGuide.hInstance = m_hInstance;
        tGuide.hCursor = LoadCursorW(nullptr, IDC_SIZEWE);
        tGuide.lpszClassName = chKSidebarResizeGuideClass;
        const ATOM tGuideAtom = RegisterClassExW(&tGuide);
        return tGuideAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    void DrainUiTasks()
    {
        std::deque<std::function<void()>> arPending;
        {
            std::scoped_lock tLock(m_tUiTaskMutex);
            arPending.swap(m_arUiTasks);
        }
        for (auto &tCallback : arPending)
        {
            if (!tCallback)
            {
                continue;
            }
            try
            {
                tCallback();
            }
            catch (...)
            {
                ::SLink::ui::ShowMessageDialog(
                    m_hHwnd, L"后台任务的界面回调执行失败。", L"SLink", MB_OK | MB_ICONERROR);
            }
        }
    }

    static bool IsWorkspacePage(MainPage tPage) noexcept
    {
        return tPage == MainPage::Terminal || tPage == MainPage::Transfer || tPage == MainPage::Editor;
    }

    [[nodiscard]] bool UsesSharedServerSidebar() const noexcept
    {
        return m_bServerSidebarVisible && IsWorkspacePage(m_tActivePage);
    }

    [[nodiscard]] std::optional<std::size_t> SelectedServerIndex() const
    {
        const HTREEITEM hSelected = m_hServerList ? TreeView_GetSelection(m_hServerList) : nullptr;
        if (!hSelected)
        {
            return std::nullopt;
        }
        const auto tRow = static_cast<std::size_t>(reinterpret_cast<INT_PTR>(hSelected) - 1);
        if (tRow >= m_arVisibleServerRows.size())
        {
            return std::nullopt;
        }
        return m_arVisibleServerRows[tRow].m_nServerIndex;
    }

    bool NotifyCollapsedGroupsChanged()
    {
        if (!m_arCollapsedGroupsChanged)
        {
            return true;
        }
        std::vector<std::string> arIds;
        arIds.reserve(m_arCollapsedServerGroups.size());
        for (const auto &tId : m_arCollapsedServerGroups)
        {
            arIds.push_back(tId.empty() ? std::string(sKUngroupedCollapseKey) : tId);
        }
        std::ranges::sort(arIds);
        return m_arCollapsedGroupsChanged(arIds);
    }

    void ToggleSelectedGroup()
    {
        if (m_bRebuildingServerList || !m_hServerList || GetWindowTextLengthW(m_hServerSearch) != 0)
        {
            return;
        }
        const auto tSelected = TreeView_GetSelection(m_hServerList);
        if (!tSelected)
        {
            return;
        }
        const auto tRow = static_cast<std::size_t>(reinterpret_cast<INT_PTR>(tSelected) - 1);
        if (tRow >= m_arVisibleServerRows.size() || m_arVisibleServerRows[tRow].m_nServerIndex)
        {
            return;
        }
        const auto tId = m_arVisibleServerRows[tRow].m_sGroupId;
        if (!m_arCollapsedServerGroups.erase(tId))
        {
            m_arCollapsedServerGroups.insert(tId);
        }
        if (!NotifyCollapsedGroupsChanged())
        {
            if (!m_arCollapsedServerGroups.erase(tId))
            {
                m_arCollapsedServerGroups.insert(tId);
            }
            return;
        }
        PopulateServerList(true);
    }

    void PopulateServerList(bool bPreserveScroll = false)
    {
        if (!m_hServerList)
        {
            return;
        }
        const int nPreviousScroll = bPreserveScroll ? sidebar::ScrollOffset(m_hServerList) : 0;
        const int nQueryLength = m_hServerSearch ? GetWindowTextLengthW(m_hServerSearch) : 0;
        std::wstring sQuery(static_cast<std::size_t>(std::max(0, nQueryLength)) + 1, L'\0');
        if (nQueryLength > 0)
        {
            GetWindowTextW(m_hServerSearch, sQuery.data(), nQueryLength + 1);
        }
        sQuery.resize(static_cast<std::size_t>(std::max(0, nQueryLength)));
        std::ranges::transform(sQuery,
                               sQuery.begin(),
                               [](const wchar_t chValue)
                               {
                                   return static_cast<wchar_t>(std::towlower(chValue));
                               });

        m_bRebuildingServerList = true;
        SendMessageW(m_hServerList, WM_SETREDRAW, FALSE, 0);
        TreeView_DeleteAllItems(m_hServerList);
        m_arVisibleServerRows.clear();
        HTREEITEM hSelectedItem{};
        m_nVisibleServerCount = 0;
        const auto tContainsQuery = [&](std::wstring sCandidate)
        {
            std::ranges::transform(sCandidate,
                                   sCandidate.begin(),
                                   [](const wchar_t chValue)
                                   {
                                       return static_cast<wchar_t>(std::towlower(chValue));
                                   });
            return sQuery.empty() || sCandidate.find(sQuery) != std::wstring::npos;
        };
        std::unordered_set<std::string> arKnownGroups;
        for (const auto &tGroup : m_arServerGroups)
        {
            arKnownGroups.insert(tGroup.id);
        }
        const auto tAppendGroup = [&](const std::string &sId, const std::wstring &sLabel)
        {
            std::vector<std::size_t> arMembers;
            std::vector<std::size_t> arMatches;
            const bool bGroupMatch = !sQuery.empty() && tContainsQuery(sLabel);
            for (std::size_t nIndex = 0; nIndex < m_arServerItems.size(); ++nIndex)
            {
                const auto &tItem = m_arServerItems[nIndex];
                const bool bBelongs =
                    sId.empty() ? (!tItem.group_id || !arKnownGroups.contains(*tItem.group_id)) : tItem.group_id == sId;
                if (!bBelongs)
                {
                    continue;
                }
                arMembers.push_back(nIndex);
                if (sQuery.empty() || bGroupMatch || tContainsQuery(tItem.label))
                {
                    arMatches.push_back(nIndex);
                }
            }
            if (sId.empty() && arMembers.empty())
            {
                return;
            }
            if (!sQuery.empty() && !bGroupMatch && arMatches.empty())
            {
                return;
            }
            const bool bExpanded = !sQuery.empty() || !m_arCollapsedServerGroups.contains(sId);
            std::wstring sHeading = bExpanded ? L"▾  " : L"▸  ";
            sHeading += sLabel + L" (" + std::to_wstring(arMembers.size()) + L")";
            TVINSERTSTRUCTW tGroupInsert{};
            tGroupInsert.hParent = TVI_ROOT;
            tGroupInsert.hInsertAfter = TVI_LAST;
            tGroupInsert.item.mask = TVIF_TEXT | TVIF_PARAM;
            tGroupInsert.item.pszText = sHeading.data();
            tGroupInsert.item.lParam = 0;
            TreeView_InsertItem(m_hServerList, &tGroupInsert);
            m_arVisibleServerRows.push_back({std::nullopt, sId});
            ++m_nVisibleServerCount;
            if (!bExpanded)
            {
                return;
            }
            for (const auto tIndex : arMatches)
            {
                std::wstring sText = L"    " + m_arServerItems[tIndex].label;
                TVINSERTSTRUCTW tInsert{};
                tInsert.hParent = TVI_ROOT;
                tInsert.hInsertAfter = TVI_LAST;
                tInsert.item.mask = TVIF_TEXT | TVIF_PARAM;
                tInsert.item.pszText = sText.data();
                tInsert.item.lParam = static_cast<LPARAM>(tIndex + 1);
                const HTREEITEM hInserted = TreeView_InsertItem(m_hServerList, &tInsert);
                m_arVisibleServerRows.push_back({tIndex, sId});
                ++m_nVisibleServerCount;
                if (m_arServerItems[tIndex].id == m_sSelectedServerId)
                {
                    hSelectedItem = hInserted;
                }
            }
        };
        if (m_bServerUngrouped)
        {
            for (std::size_t nIndex = 0; nIndex < m_arServerItems.size(); ++nIndex)
            {
                if (!tContainsQuery(m_arServerItems[nIndex].label))
                {
                    continue;
                }
                std::wstring sText = m_arServerItems[nIndex].label;
                TVINSERTSTRUCTW tInsert{};
                tInsert.hParent = TVI_ROOT;
                tInsert.hInsertAfter = TVI_LAST;
                tInsert.item.mask = TVIF_TEXT | TVIF_PARAM;
                tInsert.item.pszText = sText.data();
                tInsert.item.lParam = static_cast<LPARAM>(nIndex + 1);
                const HTREEITEM hInserted = TreeView_InsertItem(m_hServerList, &tInsert);
                m_arVisibleServerRows.push_back({nIndex, {}});
                ++m_nVisibleServerCount;
                if (m_arServerItems[nIndex].id == m_sSelectedServerId)
                {
                    hSelectedItem = hInserted;
                }
            }
        }
        else
        {
            tAppendGroup({}, L"未分组");
            for (const auto &tGroup : m_arServerGroups)
            {
                tAppendGroup(tGroup.id, tGroup.label);
            }
        }
        TreeView_SelectItem(m_hServerList, hSelectedItem);
        if (bPreserveScroll)
        {
            // SelectItem 会自动滚到旧服务器；分组操作应以用户正在看的位置为准。
            sidebar::SetScrollOffset(m_hServerList, nPreviousScroll);
        }
        SendMessageW(m_hServerList, WM_SETREDRAW, TRUE, 0);
        m_bRebuildingServerList = false;
        if (UsesSharedServerSidebar())
        {
            ShowWindow(m_hServerList, m_nVisibleServerCount == 0 ? SW_HIDE : SW_SHOWNOACTIVATE);
        }
        InvalidateRect(m_hServerList, nullptr, FALSE);
        InvalidateRect(m_hHwnd, &m_tServerListFrame, FALSE);
    }

    bool SelectServer(std::string_view sServerId)
    {
        const auto tFound = std::ranges::find(m_arServerItems, sServerId, &ServerSidebarItem::id);
        if (tFound == m_arServerItems.end())
        {
            return false;
        }
        m_sSelectedServerId.assign(sServerId);
        const std::size_t nTarget = static_cast<std::size_t>(std::distance(m_arServerItems.begin(), tFound));
        if (!m_bServerUngrouped && m_hServerSearch && GetWindowTextLengthW(m_hServerSearch) == 0)
        {
            const std::string sGroup = tFound->group_id.value_or(std::string{});
            if (m_arCollapsedServerGroups.erase(sGroup) != 0)
            {
                if (NotifyCollapsedGroupsChanged())
                {
                    PopulateServerList();
                }
                else
                {
                    m_arCollapsedServerGroups.insert(sGroup);
                }
            }
        }
        for (HTREEITEM item = TreeView_GetRoot(m_hServerList); item;
             item = TreeView_GetNextSibling(m_hServerList, item))
        {
            TVITEMW tValue{};
            tValue.mask = TVIF_PARAM;
            tValue.hItem = item;
            if (TreeView_GetItem(m_hServerList, &tValue) && tValue.lParam == static_cast<LPARAM>(nTarget + 1))
            {
                TreeView_SelectItem(m_hServerList, item);
                TreeView_EnsureVisible(m_hServerList, item);
                return true;
            }
        }
        // 当前搜索词可能隐藏目标；保留选择，待过滤解除后恢复高亮。
        return true;
    }

    void ActivateSelectedServer()
    {
        const auto tSelected = SelectedServerIndex();
        if (!tSelected)
        {
            return;
        }
        const std::string_view sServerId = m_arServerItems[*tSelected].id;
        switch (m_tActivePage)
        {
        case MainPage::Terminal:
            m_pTerminal->ActivateServer(sServerId);
            break;
        case MainPage::Transfer:
            m_pTransfer->ActivateServer(sServerId);
            break;
        case MainPage::Editor:
            m_pEditor->ActivateServer(sServerId);
            break;
        case MainPage::PortForward:
        case MainPage::Settings:
            break;
        }
    }

    [[nodiscard]] bool SidebarResizeHandleAt(const POINT tPoint) const noexcept
    {
        if (!UsesSharedServerSidebar())
        {
            return false;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nEdge = detail::ScaleForDpi(m_nServerSidebarWidthDip, nDpi);
        const int nHit = detail::ScaleForDpi(6, nDpi);
        return tPoint.y >= m_nTitleBarHeight && std::abs(tPoint.x - nEdge) <= nHit;
    }

    bool BeginSidebarResize(const POINT tPoint)
    {
        if (!SidebarResizeHandleAt(tPoint))
        {
            return false;
        }
        m_bResizingServerSidebar = true;
        m_nSidebarResizeStart = detail::ScaleForDpi(m_nServerSidebarWidthDip, detail::WindowDpi(m_hHwnd));
        m_nSidebarResizePreview = m_nSidebarResizeStart;
        SetCapture(m_hHwnd);
        (void)SetSidebarResizeCursor();
        UpdateSidebarResizeGuide();
        return true;
    }

    void UpdateSidebarResize(const POINT tPoint)
    {
        if (!m_bResizingServerSidebar)
        {
            return;
        }
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nPreferredMaximum = detail::ScaleForDpi(theme::kServerSidebarMaximumWidth, nDpi);
        const int nContentMinimum = detail::ScaleForDpi(theme::kServerSidebarContentMinimumWidth, nDpi);
        const int nMaximum =
            std::max(0, std::min(nPreferredMaximum, static_cast<int>(tClient.right) - nContentMinimum));
        const int nNext = std::clamp(static_cast<int>(tPoint.x), 0, nMaximum);
        if (nNext != m_nSidebarResizePreview)
        {
            m_nSidebarResizePreview = nNext;
            UpdateSidebarResizeGuide();
        }
    }

    void UpdateSidebarResizeGuide() const
    {
        if (!m_hSidebarResizeGuide || !m_bResizingServerSidebar || m_nSidebarResizePreview < 0)
        {
            if (m_hSidebarResizeGuide)
            {
                ShowWindow(m_hSidebarResizeGuide, SW_HIDE);
            }
            return;
        }
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const int nThickness = std::max(1, detail::ScaleForDpi(2, detail::WindowDpi(m_hHwnd)));
        POINT tOrigin{std::max(0, m_nSidebarResizePreview - nThickness / 2), m_nTitleBarHeight};
        ClientToScreen(m_hHwnd, &tOrigin);
        SetWindowPos(m_hSidebarResizeGuide,
                     HWND_TOPMOST,
                     tOrigin.x,
                     tOrigin.y,
                     nThickness,
                     std::max(1, static_cast<int>(tClient.bottom) - m_nTitleBarHeight),
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(m_hSidebarResizeGuide, nullptr, FALSE);
        UpdateWindow(m_hSidebarResizeGuide);
    }

    void EndSidebarResize(const bool bCommit)
    {
        if (!m_bResizingServerSidebar)
        {
            return;
        }
        ShowWindow(m_hSidebarResizeGuide, SW_HIDE);
        if (bCommit && m_nSidebarResizePreview >= 0)
        {
            // 靠近窗口左边缘即折叠；保留先前宽度，点图标时可按原宽度展开。
            if (m_nSidebarResizePreview <= detail::ScaleForDpi(24, detail::WindowDpi(m_hHwnd)))
            {
                m_bServerSidebarVisible = false;
                StartSidebarMotion();
            }
            else
            {
                m_nServerSidebarWidthDip = MulDiv(m_nSidebarResizePreview, 96, detail::WindowDpi(m_hHwnd));
            }
        }
        m_bResizingServerSidebar = false;
        m_nSidebarResizePreview = -1;
        if (GetCapture() == m_hHwnd)
        {
            ReleaseCapture();
        }
        if (bCommit)
        {
            CommitLayoutNow();
            if (m_tActivePage == MainPage::Editor)
            {
                m_pEditor->RefreshLayout();
            }
        }
    }

    [[nodiscard]] bool SetSidebarResizeCursor() const
    {
        POINT tPoint{};
        GetCursorPos(&tPoint);
        ScreenToClient(m_hHwnd, &tPoint);
        if (m_bResizingServerSidebar || SidebarResizeHandleAt(tPoint))
        {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return true;
        }
        return false;
    }

    bool CreateChildren()
    {
        if (!m_tSurface.Initialize(m_hHwnd) || !sidebar::RegisterClass(m_hInstance))
        {
            return false;
        }
        m_hServerList =
            CreateWindowExW(0,
                            sidebar::kClassName,
                            L"",
                            WS_CHILD | WS_TABSTOP | TVS_SHOWSELALWAYS | TVS_FULLROWSELECT | TVS_NONEVENHEIGHT,
                            0,
                            0,
                            0,
                            0,
                            m_hHwnd,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKSharedServerListId)),
                            m_hInstance,
                            nullptr);
        m_hServerSearch = CreateWindowExW(0,
                                          L"EDIT",
                                          L"",
                                          WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL,
                                          0,
                                          0,
                                          0,
                                          0,
                                          m_hHwnd,
                                          reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKSharedServerSearchId)),
                                          m_hInstance,
                                          nullptr);
        m_hSidebarResizeGuide = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                                chKSidebarResizeGuideClass,
                                                L"",
                                                WS_POPUP,
                                                0,
                                                0,
                                                0,
                                                0,
                                                m_hHwnd,
                                                nullptr,
                                                m_hInstance,
                                                nullptr);
        if (!m_hServerList || !m_hServerSearch || !m_hSidebarResizeGuide)
        {
            return false;
        }
        SetLayeredWindowAttributes(m_hSidebarResizeGuide, tKResizeGuideTransparentColor, 0, LWA_COLORKEY);
        RecreateSidebarFonts();
        detail::ApplySelfDrawnTheme(m_hServerList);
        detail::ApplySelfDrawnTheme(m_hServerSearch);
        if (!m_pTerminal->Create(m_hHwnd, m_hInstance) || !m_pTransfer->Create(m_hHwnd, m_hInstance) ||
            !m_pEditor->Create(m_hHwnd, m_hInstance) || !m_pPortForward->Create(m_hHwnd, m_hInstance))
        {
            return false;
        }
        m_pTerminal->ClearServers();
        Navigate(MainPage::Terminal);
        return true;
    }

    void RecreateSidebarFonts()
    {
        if (!m_hHwnd || !m_hServerList || !m_hServerSearch)
        {
            return;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        HFONT hNextServerFont = detail::CreateUiFont(nDpi, 10, false);
        HFONT hNextSearchFont = detail::CreateUiFont(nDpi, 10, false);
        detail::SetControlFont(m_hServerList, hNextServerFont);
        detail::SetControlFont(m_hServerSearch, hNextSearchFont);
        TreeView_SetItemHeight(m_hServerList, detail::ScaleForDpi(theme::kServerListItemHeight, nDpi));
        SendMessageW(m_hServerSearch,
                     EM_SETMARGINS,
                     EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(detail::ScaleForDpi(6, nDpi), detail::ScaleForDpi(6, nDpi)));
        if (m_hServerFont)
        {
            DeleteObject(m_hServerFont);
        }
        if (m_hSearchFont)
        {
            DeleteObject(m_hSearchFont);
        }
        m_hServerFont = hNextServerFont;
        m_hSearchFont = hNextSearchFont;
    }

    void HandleClick(int nId)
    {
        if (nId == nKMinimizeWindowId)
        {
            ShowWindow(m_hHwnd, SW_MINIMIZE);
            return;
        }
        if (nId == nKMaximizeWindowId)
        {
            ToggleMaximize();
            return;
        }
        if (nId == nKCloseWindowId)
        {
            SendMessageW(m_hHwnd, WM_CLOSE, 0, 0);
            return;
        }
        if (nId >= nKNavigationFirstId && nId < nKNavigationFirstId + nKNavigationCount)
        {
            Navigate(arKNavigationItems[static_cast<std::size_t>(nId - nKNavigationFirstId)].m_tPage);
            return;
        }
        if (nId == nKToggleServersId)
        {
            m_bServerSidebarVisible = !m_bServerSidebarVisible;
            StartSidebarMotion();
            CommitLayoutNow();
            // 页面边界为了窗口缩放性能使用 SWP_NOREDRAW。侧栏是一次离散切换，
            // 因此在新边界提交后立即刷新当前编辑页，确保文件列表不会保留旧剪裁区。
            if (m_tActivePage == MainPage::Editor)
            {
                m_pEditor->RefreshLayout();
            }
            return;
        }
        if (nId == nKManageServersId && m_tServerManagerCallback)
        {
            try
            {
                m_tServerManagerCallback();
            }
            catch (...)
            {
                ::SLink::ui::ShowMessageDialog(m_hHwnd, L"无法打开服务器管理界面。", L"SLink", MB_OK | MB_ICONERROR);
            }
            return;
        }
        if (nId == nKAccountPasswordsId && m_tAccountPasswordsCallback)
        {
            m_tAccountPasswordsCallback();
            return;
        }
        if (nId == nKHistoryManagerId && m_tCommandHistoryManagerCallback)
        {
            m_tCommandHistoryManagerCallback();
            return;
        }
        if (nId == nKHistorySuggestionsId || nId == nKHistoryPersistenceId)
        {
            const bool bNextEnabled =
                nId == nKHistorySuggestionsId ? !m_bCommandHistoryEnabled : m_bCommandHistoryEnabled;
            const bool bNextPersist =
                nId == nKHistoryPersistenceId ? !m_bCommandHistoryPersist : m_bCommandHistoryPersist;
            if (m_bCommandHistoryChanged && !m_bCommandHistoryChanged(bNextEnabled, bNextPersist))
            {
                return;
            }
            m_bCommandHistoryEnabled = bNextEnabled;
            m_bCommandHistoryPersist = bNextPersist;
            CommitLayoutNow();
            return;
        }
        if (nId == nKDarkThemeId || nId == nKLightThemeId)
        {
            const theme::Mode tNext = nId == nKLightThemeId ? theme::Mode::Light : theme::Mode::Dark;
            if (tNext == m_tSelectedTheme)
            {
                return;
            }
            if (m_bThemeChangedCallback && !m_bThemeChangedCallback(tNext))
            {
                return;
            }
            m_tSelectedTheme = tNext;
            ApplyThemeNow(tNext);
            return;
        }
        if (nId == nKServerUngroupedId)
        {
            const bool bNext = !m_bServerUngrouped;
            if (m_bServerUngroupedChanged && !m_bServerUngroupedChanged(bNext))
            {
                return;
            }
            m_bServerUngrouped = bNext;
            PopulateServerList(true);
            CommitLayoutNow();
            return;
        }
        if (nId == nKEditorWordWrapId)
        {
            const bool bNext = !m_bEditorWordWrap;
            if (m_bEditorWordWrapChanged && !m_bEditorWordWrapChanged(bNext))
            {
                return;
            }
            m_bEditorWordWrap = bNext;
            m_pEditor->SetWordWrap(bNext);
            CommitLayoutNow();
            return;
        }
    }

    void ApplyThemeNow(const theme::Mode tMode)
    {
        theme::SetMode(tMode);
        detail::EnableDarkTitleBar(m_hHwnd);
        detail::ApplyThemeToWindowTree(m_hHwnd);
        m_pTerminal->ApplyTheme();
        m_pTerminal->workspace().ApplyTheme();
        m_pTransfer->ApplyTheme();
        m_pEditor->ApplyTheme();
        m_pPortForward->ApplyTheme();
        // 改动快照等是拥有者窗口而非子窗口，EnumChildWindows 不会覆盖它们。
        EnumThreadWindows(
            GetCurrentThreadId(),
            +[](HWND hWindow, LPARAM nOwner) -> BOOL
            {
                if (hWindow == reinterpret_cast<HWND>(nOwner) ||
                    GetAncestor(hWindow, GA_ROOTOWNER) != reinterpret_cast<HWND>(nOwner))
                {
                    return TRUE;
                }
                wchar_t chName[128]{};
                GetClassNameW(hWindow, chName, 128);
                if (std::wstring_view(chName).starts_with(L"SLink."))
                {
                    detail::ApplyPopupWindowTheme(hWindow);
                    SendMessageW(hWindow, WM_THEMECHANGED, 0, 0);
                    RedrawWindow(hWindow, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(m_hHwnd));
        CommitLayoutNow();
        RedrawWindow(
            m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }

    void CancelTableBufferRelease() noexcept
    {
        KillTimer(m_hHwnd, tKTableBufferTimerId);
        m_nTableBufferDeadline = 0;
    }

    void RetainTableBufferBriefly() noexcept
    {
        const auto nBytes = table::SharedBackBufferBytes();
        if (nBytes == 0 || nBytes > nKHiddenTableBufferBytes)
        {
            CancelTableBufferRelease();
            table::ReleaseSharedBackBuffer();
            return;
        }
        // Terminal -> Settings 不能反复续租；从最后一次离开文件页起算，空闲后必定归还。
        if (m_nTableBufferDeadline != 0)
        {
            return;
        }
        m_nTableBufferDeadline = GetTickCount64() + nKTableBufferReuseMs;
        if (!SetTimer(m_hHwnd, tKTableBufferTimerId, nKTableBufferReuseMs, nullptr))
        {
            CancelTableBufferRelease();
            table::ReleaseSharedBackBuffer();
        }
    }

    void Navigate(MainPage tPage)
    {
        if (m_bNavigationInitialized && tPage == m_tActivePage)
        {
            // 同页不重建，但窗口刚缩放时仍须提交待处理尺寸，不能丢掉这次布局。
            if (m_bLayoutTimerPending)
            {
                CommitScheduledLayout();
            }
            return;
        }
        const bool bSharedLayout = m_bNavigationInitialized && IsWorkspacePage(m_tActivePage) && IsWorkspacePage(tPage);
        if (tPage != m_tActivePage)
        {
            StartNavigationMotion(tPage);
        }
        if (!m_bNavigationInitialized)
        {
            m_pTerminal->Show(false);
            m_pTransfer->Show(false);
            m_pEditor->Show(false);
            m_pPortForward->Show(false);
            m_bNavigationInitialized = true;
        }
        else
        {
            // 只隐藏离开的页面。反复隐藏未参与切换的页面会重复清理画布、拖拽与布局状态。
            switch (m_tActivePage)
            {
            case MainPage::Terminal:
                m_pTerminal->Show(false);
                break;
            case MainPage::Transfer:
                m_pTransfer->Show(false);
                break;
            case MainPage::Editor:
                m_pEditor->Show(false);
                break;
            case MainPage::PortForward:
                m_pPortForward->Show(false);
                break;
            case MainPage::Settings:
                break;
            }
        }
        m_tActivePage = tPage;
        if (tPage == MainPage::Terminal || tPage == MainPage::Settings)
        {
            RetainTableBufferBriefly();
        }
        else
        {
            CancelTableBufferRelease();
        }
        // Size the destination while it is still hidden. Showing a
        // page before its new bounds were committed left newly exposed areas
        // unpainted, so sibling terminal pixels could remain visible beneath
        // the editor page until the next full repaint.
        CommitLayoutNow(bSharedLayout);
        switch (tPage)
        {
        case MainPage::Terminal:
            m_pTerminal->Show(true);
            break;
        case MainPage::Transfer:
            m_pTransfer->Show(true);
            break;
        case MainPage::Editor:
            m_pEditor->Show(true);
            break;
        case MainPage::PortForward:
            m_pPortForward->Show(true);
            break;
        case MainPage::Settings:
            SetFocus(m_hHwnd);
            break;
        }
    }

    void ScheduleIdleMaintenance(std::chrono::steady_clock::time_point tDeadline)
    {
        if (!m_tIdleMaintenance || tDeadline == std::chrono::steady_clock::time_point::max())
        {
            return;
        }
        // 不同后台会话可先后发布快照；迟到的较晚期限不能推迟较早资源的回收。
        if (m_tIdleMaintenanceDeadline && *m_tIdleMaintenanceDeadline <= tDeadline)
        {
            return;
        }
        KillTimer(m_hHwnd, tKIdleMaintenanceTimerId);
        m_tIdleMaintenanceDeadline = tDeadline;
        const auto tDelay = std::chrono::ceil<std::chrono::milliseconds>(tDeadline - std::chrono::steady_clock::now());
        if (!SetTimer(m_hHwnd,
                      tKIdleMaintenanceTimerId,
                      static_cast<UINT>((std::clamp)(tDelay.count(), 1LL, 0x7fffffffLL)),
                      nullptr))
        {
            m_tIdleMaintenanceDeadline.reset();
            core::LogWarn(L"SLink: idle maintenance timer unavailable; retry on next cache update.\n");
        }
    }

    void ScheduleLayout(const int nWidth, const int nHeight)
    {
        if (m_bMinimized || IsIconic(m_hHwnd) || nWidth <= 0 || nHeight <= 0)
        {
            return;
        }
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
        InvalidateRect(m_hHwnd, nullptr, FALSE);
    }

    void CommitScheduledLayout()
    {
        if (!m_bLayoutTimerPending)
        {
            return; // KillTimer 前已排队的旧 WM_TIMER 不能覆盖恢复时的新布局。
        }
        CancelScheduledLayout();
        if (m_bMinimized || IsIconic(m_hHwnd))
        {
            return;
        }
        m_tSurface.Resize(m_tPendingLayoutSize.cx, m_tPendingLayoutSize.cy);
        Layout(m_tPendingLayoutSize.cx, m_tPendingLayoutSize.cy);
        InvalidateRect(m_hHwnd, nullptr, FALSE);
    }

    void CancelScheduledLayout()
    {
        KillTimer(m_hHwnd, tKLayoutTimerId);
        m_bLayoutTimerPending = false;
    }

    void CommitLayoutNow(bool bSharedLayout = false)
    {
        const bool bPending = m_bLayoutTimerPending;
        CancelScheduledLayout();
        if (m_bMinimized || IsIconic(m_hHwnd))
        {
            return;
        }
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        if (bSharedLayout && !bPending && tRect.right == m_tPendingLayoutSize.cx &&
            tRect.bottom == m_tPendingLayoutSize.cy && m_nLayoutDpi == detail::WindowDpi(m_hHwnd))
        {
            // 三个工作页共用同一侧栏。只布置目标页和更新导航；旧页隐藏引起的
            // 暴露区仍交给系统重绘，不能清掉已有的失效区域（如待刷新的搜索结果）。
            Layout(tRect.right, tRect.bottom, true);
            RECT tNavigation{0, 0, 0, m_nTitleBarHeight};
            for (const auto &tItem : m_tSurface.elements())
            {
                if (tItem.role == detail::UiRole::navigation || tItem.id == nKNavigationIndicatorId)
                {
                    tNavigation.right =
                        std::max(tNavigation.right, static_cast<LONG>(std::ceil(tItem.bounds.right)) + 2);
                }
            }
            InvalidateRect(m_hHwnd, &tNavigation, FALSE);
            return;
        }
        m_tPendingLayoutSize = {tRect.right, tRect.bottom};
        m_tSurface.Resize(tRect.right, tRect.bottom);
        Layout(tRect.right, tRect.bottom);
        InvalidateRect(m_hHwnd, nullptr, FALSE);
    }

    void StartNavigationMotion(const MainPage tPage)
    {
        const auto tIndex = std::ranges::find(arKNavigationItems, tPage, &TNavigationItem::m_tPage);
        if (tIndex == arKNavigationItems.end())
        {
            return;
        }
        const int nId = nKNavigationFirstId + static_cast<int>(std::distance(arKNavigationItems.begin(), tIndex));
        const float fIndicatorWidth = 28.0F * detail::WindowDpi(m_hHwnd) / 96.0F;
        for (const auto &tElement : m_tSurface.elements())
        {
            if (tElement.id != nId)
            {
                continue;
            }
            m_fNavMotionTarget =
                tElement.bounds.left + (tElement.bounds.right - tElement.bounds.left - fIndicatorWidth) / 2.0F;
            m_fNavMotionFrom = m_fNavIndicatorX < 0.0F ? m_fNavMotionTarget : m_fNavIndicatorX;
            m_tNavMotionStart = GetTickCount64();
            m_bNavMotionActive = m_bMotionEnabled && m_fNavMotionFrom != m_fNavMotionTarget;
            if (!m_bNavMotionActive)
            {
                m_fNavIndicatorX = m_fNavMotionTarget;
            }
            else
            {
                SetTimer(m_hHwnd, tKMotionTimerId, nKLayoutIntervalMs, nullptr);
            }
            return;
        }
    }

    void StartSidebarMotion()
    {
        m_fSidebarMotionTarget = m_bServerSidebarVisible ? 16.0F * detail::WindowDpi(m_hHwnd) / 96.0F : 0.0F;
        m_fSidebarMotionFrom = m_fSidebarIndicatorWidth < 0.0F ? m_fSidebarMotionTarget : m_fSidebarIndicatorWidth;
        m_tSidebarMotionStart = GetTickCount64();
        m_bSidebarMotionActive = m_bMotionEnabled && m_fSidebarMotionFrom != m_fSidebarMotionTarget;
        if (!m_bSidebarMotionActive)
        {
            m_fSidebarIndicatorWidth = m_fSidebarMotionTarget;
        }
        else
        {
            SetTimer(m_hHwnd, tKMotionTimerId, nKLayoutIntervalMs, nullptr);
        }
    }

    void TickMotion()
    {
        if (!m_bNavMotionActive && !m_bSidebarMotionActive)
        {
            KillTimer(m_hHwnd, tKMotionTimerId);
            return;
        }
        const float fPreviousNavX = m_fNavIndicatorX;
        const float fPreviousSidebarWidth = m_fSidebarIndicatorWidth;
        const ULONGLONG tNow = GetTickCount64();
        const auto tAdvance = [tNow](const ULONGLONG tStart,
                                     const ULONGLONG tDuration,
                                     const float fFrom,
                                     const float fTarget,
                                     float &fCurrent,
                                     bool &bActive)
        {
            if (!bActive)
            {
                return;
            }
            const float fFraction = std::min(1.0F, static_cast<float>(tNow - tStart) / static_cast<float>(tDuration));
            const float fEased = 1.0F - (1.0F - fFraction) * (1.0F - fFraction);
            fCurrent = fFrom + (fTarget - fFrom) * fEased;
            bActive = fFraction < 1.0F;
        };
        tAdvance(m_tNavMotionStart,
                 tKNavigationMotionMs,
                 m_fNavMotionFrom,
                 m_fNavMotionTarget,
                 m_fNavIndicatorX,
                 m_bNavMotionActive);
        tAdvance(m_tSidebarMotionStart,
                 tKSidebarMotionMs,
                 m_fSidebarMotionFrom,
                 m_fSidebarMotionTarget,
                 m_fSidebarIndicatorWidth,
                 m_bSidebarMotionActive);
        if (!m_bNavMotionActive && !m_bSidebarMotionActive)
        {
            KillTimer(m_hHwnd, tKMotionTimerId);
        }
        // 元素集合只在离散布局/状态变化时建立；每帧仅更新两条线并合并其旧/新脏区。
        const float fScale = static_cast<float>(detail::WindowDpi(m_hHwnd)) / 96.0F;
        const float fTop = m_nTitleBarHeight - 3.0F * fScale;
        const float fBottom = m_nTitleBarHeight - 1.0F * fScale;
        const auto tNavBounds = [&](float fX)
        {
            return detail::UiRect(fX, fTop, fX + 28.0F * fScale, fBottom);
        };
        const auto tSidebarBounds = [&](float fWidth)
        {
            const float fX = 8.0F * fScale + (36.0F * fScale - fWidth) / 2.0F;
            return detail::UiRect(fX, fTop, fX + fWidth, fBottom);
        };
        const auto tInvalidate = [&](D2D1_RECT_F tBefore, D2D1_RECT_F tAfter)
        {
            RECT tDirty{static_cast<LONG>(std::floor(std::min(tBefore.left, tAfter.left))) - 2,
                        static_cast<LONG>(std::floor(std::min(tBefore.top, tAfter.top))) - 2,
                        static_cast<LONG>(std::ceil(std::max(tBefore.right, tAfter.right))) + 2,
                        static_cast<LONG>(std::ceil(std::max(tBefore.bottom, tAfter.bottom))) + 2};
            InvalidateRect(m_hHwnd, &tDirty, FALSE);
        };
        if (fPreviousNavX != m_fNavIndicatorX)
        {
            m_tSurface.SetElementBounds(nKNavigationIndicatorId, tNavBounds(m_fNavIndicatorX));
            tInvalidate(tNavBounds(fPreviousNavX), tNavBounds(m_fNavIndicatorX));
        }
        if (fPreviousSidebarWidth != m_fSidebarIndicatorWidth)
        {
            m_tSurface.SetElementBounds(nKSidebarIndicatorId, tSidebarBounds(m_fSidebarIndicatorWidth));
            tInvalidate(tSidebarBounds(fPreviousSidebarWidth), tSidebarBounds(m_fSidebarIndicatorWidth));
        }
    }

    void BuildChrome(int nWidth, int nHeight, int nNavHeight)
    {
        m_tSurface.ClearElements();
        m_tSurface.Add({
            .role = detail::UiRole::panel,
            .bounds = detail::UiRect(0.0F, 0.0F, static_cast<float>(nWidth), static_cast<float>(nNavHeight)),
        });
        m_tSurface.Add({
            .role = detail::UiRole::separator,
            .bounds = detail::UiRect(
                0.0F, static_cast<float>(nNavHeight - 1), static_cast<float>(nWidth), static_cast<float>(nNavHeight)),
        });

        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const float fScale = static_cast<float>(nDpi) / 96.0F;
        // 服务器是侧栏而非页面：左侧独立折叠图标，后面是紧凑的双字纯文字导航。
        const float fWindowButtonWidth = 42.0F * fScale;
        const float fWindowButtonsLeft = std::max(0.0F, static_cast<float>(nWidth) - fWindowButtonWidth * 3.0F);
        const float fLeft = 8.0F * fScale;
        const float fGap = 3.0F * fScale;
        const float fSidebarButtonWidth = 36.0F * fScale;
        m_tSurface.Add({
            .id = nKToggleServersId,
            .role = detail::UiRole::navigation,
            .bounds = detail::UiRect(
                fLeft, 3.0F * fScale, fLeft + fSidebarButtonWidth, static_cast<float>(nNavHeight - 3.0F * fScale)),
            .icon = detail::UiIcon::sidebar_toggle,
            .alignment = detail::UiTextAlign::center,
            .selected = m_bServerSidebarVisible,
        });
        float fX = fLeft + fSidebarButtonWidth + 8.0F * fScale;
        const float fItemWidth = std::max(0.0F,
                                          std::min(54.0F * fScale,
                                                   (fWindowButtonsLeft - fX - fGap * (nKNavigationCount - 1)) /
                                                       static_cast<float>(nKNavigationCount)));
        for (std::size_t nIndex = 0; nIndex < arKNavigationItems.size(); ++nIndex)
        {
            const TNavigationItem &tItem = arKNavigationItems[nIndex];
            m_tSurface.Add({
                .id = nKNavigationFirstId + static_cast<int>(nIndex),
                .role = detail::UiRole::navigation,
                .bounds =
                    detail::UiRect(fX, 3.0F * fScale, fX + fItemWidth, static_cast<float>(nNavHeight - 3.0F * fScale)),
                .text = tItem.m_pLabel,
                .alignment = detail::UiTextAlign::center,
                .selected = m_tActivePage == tItem.m_tPage,
            });
            fX += fItemWidth + fGap;
        }
        const float fUnderlineWidth = 28.0F * fScale;
        const float fSelectedX = fLeft + fSidebarButtonWidth + 8.0F * fScale +
                                 static_cast<float>(static_cast<int>(m_tActivePage)) * (fItemWidth + fGap) +
                                 (fItemWidth - fUnderlineWidth) / 2.0F;
        if (!m_bNavMotionActive)
        {
            m_fNavIndicatorX = fSelectedX;
        }
        m_tSurface.Add({
            .id = nKNavigationIndicatorId,
            .role = detail::UiRole::accent_line,
            .bounds = detail::UiRect(m_fNavIndicatorX,
                                     static_cast<float>(nNavHeight) - 3.0F * fScale,
                                     m_fNavIndicatorX + fUnderlineWidth,
                                     static_cast<float>(nNavHeight) - 1.0F * fScale),
        });
        if (m_fSidebarIndicatorWidth < 0.0F)
        {
            m_fSidebarIndicatorWidth = m_bServerSidebarVisible ? 16.0F * fScale : 0.0F;
        }
        // 零宽度元素也保留稳定 ID，折叠动效无需在中途插入/移除控件。
        {
            const float fIndicatorX = fLeft + (fSidebarButtonWidth - m_fSidebarIndicatorWidth) / 2.0F;
            m_tSurface.Add({
                .id = nKSidebarIndicatorId,
                .role = detail::UiRole::accent_line,
                .bounds = detail::UiRect(fIndicatorX,
                                         static_cast<float>(nNavHeight) - 3.0F * fScale,
                                         fIndicatorX + m_fSidebarIndicatorWidth,
                                         static_cast<float>(nNavHeight) - 1.0F * fScale),
            });
        }

        m_tSurface.Add({
            .id = nKMinimizeWindowId,
            .role = detail::UiRole::window_button,
            .bounds = detail::UiRect(
                fWindowButtonsLeft, 0.0F, fWindowButtonsLeft + fWindowButtonWidth, static_cast<float>(nNavHeight)),
            .icon = detail::UiIcon::minimize,
            .alignment = detail::UiTextAlign::center,
        });
        m_tSurface.Add({
            .id = nKMaximizeWindowId,
            .role = detail::UiRole::window_button,
            .bounds = detail::UiRect(fWindowButtonsLeft + fWindowButtonWidth,
                                     0.0F,
                                     fWindowButtonsLeft + fWindowButtonWidth * 2.0F,
                                     static_cast<float>(nNavHeight)),
            .icon = IsZoomed(m_hHwnd) ? detail::UiIcon::restore : detail::UiIcon::maximize,
            .alignment = detail::UiTextAlign::center,
        });
        m_tSurface.Add({
            .id = nKCloseWindowId,
            .role = detail::UiRole::window_close_button,
            .bounds = detail::UiRect(fWindowButtonsLeft + fWindowButtonWidth * 2.0F,
                                     0.0F,
                                     static_cast<float>(nWidth),
                                     static_cast<float>(nNavHeight)),
            .icon = detail::UiIcon::close,
            .alignment = detail::UiTextAlign::center,
        });

        if (UsesSharedServerSidebar())
        {
            const float fSidebarRight =
                static_cast<float>(detail::ScaleForDpi(m_nServerSidebarWidthDip, detail::WindowDpi(m_hHwnd)));
            m_tSurface.Add({
                .role = detail::UiRole::panel,
                .bounds =
                    detail::UiRect(0.0F, static_cast<float>(nNavHeight), fSidebarRight, static_cast<float>(nHeight)),
            });
            m_tSurface.Add({
                .role = detail::UiRole::separator,
                .bounds = detail::UiRect(
                    fSidebarRight - 1.0F, static_cast<float>(nNavHeight), fSidebarRight, static_cast<float>(nHeight)),
            });
            if (m_tServerSearchFrame.right > m_tServerSearchFrame.left)
            {
                m_tSurface.Add({
                    .role = detail::UiRole::card,
                    .bounds = detail::UiRect(static_cast<float>(m_tServerSearchFrame.left),
                                             static_cast<float>(m_tServerSearchFrame.top),
                                             static_cast<float>(m_tServerSearchFrame.right),
                                             static_cast<float>(m_tServerSearchFrame.bottom)),
                });
                m_tSurface.Add({
                    .id = nKManageServersId,
                    .role = detail::UiRole::window_button,
                    .bounds = detail::UiRect(static_cast<float>(m_tServerManagerButton.left),
                                             static_cast<float>(m_tServerManagerButton.top),
                                             static_cast<float>(m_tServerManagerButton.right),
                                             static_cast<float>(m_tServerManagerButton.bottom)),
                    .icon = detail::UiIcon::server,
                    .alignment = detail::UiTextAlign::center,
                });
            }
            if (m_nVisibleServerCount == 0)
            {
                m_tSurface.Add({
                    .role = detail::UiRole::muted,
                    .bounds = detail::UiRect(static_cast<float>(m_tServerListFrame.left + 6),
                                             static_cast<float>(m_tServerListFrame.top + 14),
                                             static_cast<float>(m_tServerListFrame.right - 6),
                                             static_cast<float>(m_tServerListFrame.top + 44)),
                    .text = m_arServerItems.empty() ? L"暂无服务器" : L"没有匹配的服务器",
                    .alignment = detail::UiTextAlign::center,
                });
            }
        }

        if (m_tActivePage != MainPage::Settings)
        {
            return;
        }

        BuildSettingsSurface(nWidth, nHeight, nNavHeight, fScale);
    }

    void BuildSettingsSurface(int width, int nHeight, int nNavHeight, float scale)
    {
        // 按功能分成三组，所有控制器仍使用原有 ID/回调；只改变展示，不产生新配置。
        const float fMargin = (width < 620.0F * scale ? 20.0F : 36.0F) * scale;
        const float column_width = std::max(1.0F, std::min(680.0F * scale, width - 2.0F * fMargin));
        const float left = (width - column_width) / 2.0F, right = left + column_width;
        const float fTop = nNavHeight + (nHeight < 540.0F * scale ? 20.0F : 32.0F) * scale;
        m_tSurface.Add({.role = detail::UiRole::heading,
                        .bounds = detail::UiRect(left, fTop, right - 100.0F * scale, fTop + 32.0F * scale),
                        .text = L"设置"});
        m_tSurface.Add({.role = detail::UiRole::muted,
                        .bounds = detail::UiRect(right - 96.0F * scale, fTop, right, fTop + 32.0F * scale),
                        .text = version::kDisplay,
                        .alignment = detail::UiTextAlign::trailing});
        const float fBodyTop = fTop + 56.0F * scale;
        const float fBodyBottom = std::max(fBodyTop + 1.0F, nHeight - 20.0F * scale);
        const bool bStackedAction = column_width < 420.0F * scale;
        const float fActionHeight = bStackedAction ? 108.0F : 72.0F;
        const float fConnectionTop = 300.0F;
        const float fHistoryHeading = fConnectionTop + fActionHeight * 2.0F + 20.0F;
        const float fHistoryTop = fHistoryHeading + 32.0F;
        const float fContentHeight = fHistoryTop + 144.0F + fActionHeight + 16.0F;
        m_nSettingsScrollMaxDip =
            static_cast<int>(std::ceil(std::max(0.0F, fContentHeight - (fBodyBottom - fBodyTop) / scale)));
        m_nSettingsScrollDip = std::clamp(m_nSettingsScrollDip, 0, m_nSettingsScrollMaxDip);
        const auto tY = [&](float fDip)
        {
            return fBodyTop + (fDip - m_nSettingsScrollDip) * scale;
        };
        const auto tRect = [&](float fL, float fT, float fR, float fB)
        {
            return detail::UiRect(fL, tY(fT), fR, tY(fB));
        };
        const auto tAdd = [&](detail::UiElement tElement)
        {
            tElement.clip_bounds = detail::UiRect(left, fBodyTop - 2.0F * scale, right, fBodyBottom);
            m_tSurface.Add(std::move(tElement));
        };
        const float inset_left = left + 20.0F * scale, inset_right = right - 20.0F * scale;
        const auto tSection = [&](std::wstring sTitle, float fHeading, float fCardTop, float fBottom)
        {
            tAdd({.role = detail::UiRole::muted,
                  .bounds = tRect(inset_left, fHeading, inset_right, fHeading + 24.0F),
                  .text = std::move(sTitle)});
            tAdd({.role = detail::UiRole::card, .bounds = tRect(left, fCardTop, right, fBottom)});
        };
        const auto tSeparator = [&](float fAt)
        {
            tAdd({.role = detail::UiRole::separator, .bounds = tRect(inset_left, fAt, inset_right, fAt + 1.0F)});
        };
        const auto tLabels = [&](std::wstring sTitle, std::wstring sDescription, float fRowTop, float fTextRight)
        {
            tAdd({.role = detail::UiRole::label,
                  .bounds = tRect(inset_left, fRowTop + 10.0F, fTextRight, fRowTop + 34.0F),
                  .text = std::move(sTitle)});
            tAdd({.role = detail::UiRole::muted,
                  .bounds = tRect(inset_left, fRowTop + 34.0F, fTextRight, fRowTop + 58.0F),
                  .text = std::move(sDescription)});
        };
        const auto tToggle = [&](int nId, std::wstring sTitle, std::wstring sDescription, float fRowTop, bool bSelected)
        {
            tLabels(std::move(sTitle), std::move(sDescription), fRowTop, inset_right - 64.0F * scale);
            tAdd({.id = nId,
                  .role = detail::UiRole::toggle,
                  .bounds = tRect(inset_right - 42.0F * scale, fRowTop + 25.0F, inset_right, fRowTop + 47.0F),
                  .selected = bSelected});
        };
        const auto tAction =
            [&](int nId, std::wstring sTitle, std::wstring sDescription, std::wstring sButton, float fRowTop)
        {
            tLabels(std::move(sTitle),
                    std::move(sDescription),
                    fRowTop,
                    bStackedAction ? inset_right : inset_right - 132.0F * scale);
            const float fButtonLeft = bStackedAction ? inset_left : inset_right - 112.0F * scale;
            const float fButtonTop = fRowTop + (bStackedAction ? 62.0F : 19.0F);
            tAdd({.id = nId,
                  .role = detail::UiRole::ghost_button,
                  .bounds = tRect(fButtonLeft, fButtonTop, fButtonLeft + 112.0F * scale, fButtonTop + 34.0F),
                  .text = std::move(sButton),
                  .alignment = detail::UiTextAlign::center,
                  .outlined = true});
        };

        tSection(L"外观与布局", 0.0F, 32.0F, 248.0F);
        tLabels(L"主题", bStackedAction ? L"" : L"选择适合当前环境的外观", 32.0F, inset_right - 192.0F * scale);
        const float fSelectorLeft = inset_right - 176.0F * scale;
        tAdd({.role = detail::UiRole::input_field, .bounds = tRect(fSelectorLeft, 50.0F, inset_right, 86.0F)});
        tAdd({.id = nKDarkThemeId,
              .role = detail::UiRole::tab,
              .bounds = tRect(fSelectorLeft + 3.0F * scale, 53.0F, fSelectorLeft + 85.0F * scale, 83.0F),
              .text = L"深色",
              .alignment = detail::UiTextAlign::center,
              .selected = m_tSelectedTheme == theme::Mode::Dark});
        tAdd({.id = nKLightThemeId,
              .role = detail::UiRole::tab,
              .bounds = tRect(fSelectorLeft + 91.0F * scale, 53.0F, inset_right - 3.0F * scale, 83.0F),
              .text = L"浅色",
              .alignment = detail::UiTextAlign::center,
              .selected = m_tSelectedTheme == theme::Mode::Light});
        tSeparator(104.0F);
        tToggle(nKServerUngroupedId, L"服务器不分组", L"在侧栏平铺显示所有服务器", 104.0F, m_bServerUngrouped);
        tSeparator(176.0F);
        tToggle(nKEditorWordWrapId, L"编辑器自动换行", L"仅调整显示，不改变文件内容", 176.0F, m_bEditorWordWrap);

        tSection(L"连接与账户", 268.0F, fConnectionTop, fConnectionTop + fActionHeight * 2.0F);
        tAction(nKManageServersId, L"服务器管理", L"维护服务器连接与分组", L"打开管理", fConnectionTop);
        tSeparator(fConnectionTop + fActionHeight);
        tAction(nKAccountPasswordsId,
                L"账户密码",
                L"查看与复制已保存的登录密码",
                L"查看账户",
                fConnectionTop + fActionHeight);

        tSection(L"终端补全", fHistoryHeading, fHistoryTop, fHistoryTop + 144.0F + fActionHeight);
        tToggle(nKHistorySuggestionsId,
                L"命令建议",
                m_bCommandHistoryEnabled ? L"基于本机历史建议，不自动执行" : L"已暂停；已有历史保留",
                fHistoryTop,
                m_bCommandHistoryEnabled);
        tSeparator(fHistoryTop + 72.0F);
        tToggle(nKHistoryPersistenceId,
                L"保存命令历史",
                m_bCommandHistoryPersist ? L"本机加密保存，重启后继续使用" : L"新增历史仅在本次运行保留",
                fHistoryTop + 72.0F,
                m_bCommandHistoryPersist);
        tSeparator(fHistoryTop + 144.0F);
        tAction(nKHistoryManagerId, L"命令历史", L"查看、删除及清空历史", L"管理历史", fHistoryTop + 144.0F);
        if (m_nSettingsScrollMaxDip > 0)
        {
            const float fTrack = fBodyBottom - fBodyTop;
            const float fThumb = std::max(24.0F * scale, fTrack * fTrack / (fContentHeight * scale));
            const float fThumbTop = fBodyTop + (fTrack - fThumb) * m_nSettingsScrollDip / m_nSettingsScrollMaxDip;
            m_tSurface.Add(
                {.role = detail::UiRole::separator,
                 .bounds = detail::UiRect(width - 8.0F * scale, fThumbTop, width - 5.0F * scale, fThumbTop + fThumb)});
        }
    }

    void ScrollSettings(int nDelta)
    {
        const int nNext = std::clamp(m_nSettingsScrollDip + nDelta, 0, m_nSettingsScrollMaxDip);
        if (nNext == m_nSettingsScrollDip)
        {
            return;
        }
        m_nSettingsScrollDip = nNext;
        CommitLayoutNow();
    }

    void Layout(int nWidth, int nHeight, bool bReuseSidebar = false)
    {
        if (nWidth <= 0 || nHeight <= 0)
        {
            return;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nNavHeight = detail::ScaleForDpi(40, nDpi);
        m_nLayoutDpi = nDpi;
        m_nTitleBarHeight = nNavHeight;
        // 自绘外框仍属于客户区：所有页面都要让出与命中测试相同的左右/底边。
        // 否则鼠标会先命中子页面，主窗口根本收不到 WM_NCHITTEST。最大化不留空边。
        const int nFrame = ResizeBorder();
        const int nPageLeft = std::min(nFrame, nWidth);
        const int nPageRight = std::max(nPageLeft, nWidth - nFrame);
        const int nContentBottom = std::max(0, nHeight - nFrame);
        const int nContentHeight = std::max(0, nContentBottom - nNavHeight);
        const bool bShowSidebar = UsesSharedServerSidebar();
        const int nSidebarWidth =
            bShowSidebar ? std::min(nPageRight, detail::ScaleForDpi(m_nServerSidebarWidthDip, nDpi)) : 0;
        const int nContentGap = bShowSidebar ? detail::ScaleForDpi(1, nDpi) : 0;
        const int nContentX = std::clamp(nSidebarWidth + nContentGap, nPageLeft, nPageRight);
        const int nContentWidth = nPageRight - nContentX;
        if (!bReuseSidebar && bShowSidebar)
        {
            const int nPad = std::max(nFrame, detail::ScaleForDpi(theme::kServerSidebarPadding, nDpi));
            int nListTop = nNavHeight + nPad;
            const int nSearchTop = nNavHeight + detail::ScaleForDpi(11, nDpi);
            const int nSearchHeight = detail::ScaleForDpi(theme::kServerSearchHeight, nDpi);
            if (nSidebarWidth >= detail::ScaleForDpi(150, nDpi) && nSearchTop + nSearchHeight <= nContentBottom)
            {
                const int nInset = std::max(nFrame, detail::ScaleForDpi(theme::kServerSearchInset, nDpi));
                const int nButtonGap = detail::ScaleForDpi(theme::kCompactControlGap, nDpi);
                const int nButtonSize = detail::ScaleForDpi(26, nDpi);
                const int nSearchWidth = nSidebarWidth - nInset * 2 - nButtonSize - nButtonGap;
                m_tServerSearchFrame = {nInset, nSearchTop, nInset + nSearchWidth, nSearchTop + nSearchHeight};
                m_tServerManagerButton = {nSidebarWidth - nInset - nButtonSize,
                                          nSearchTop + (nSearchHeight - nButtonSize) / 2,
                                          nSidebarWidth - nInset,
                                          nSearchTop + (nSearchHeight + nButtonSize) / 2};
                const int nBorder = std::max(1, detail::ScaleForDpi(1, nDpi));
                const int nEditWidth = nSearchWidth - nBorder * 2;
                const int nEditHeight = nSearchHeight - nBorder * 2;
                MoveWindow(m_hServerSearch,
                           m_tServerSearchFrame.left + nBorder,
                           m_tServerSearchFrame.top + nBorder,
                           nEditWidth,
                           nEditHeight,
                           FALSE);
                if (m_tServerSearchRegion.cx != nEditWidth || m_tServerSearchRegion.cy != nEditHeight)
                {
                    detail::SetRoundedControlRegion(
                        m_hServerSearch, nEditWidth, nEditHeight, detail::ScaleForDpi(9, nDpi));
                    m_tServerSearchRegion = {nEditWidth, nEditHeight};
                }
                nListTop = m_tServerSearchFrame.bottom + nButtonGap;
                ShowWindow(m_hServerSearch, SW_SHOWNOACTIVATE);
            }
            else
            {
                // 空间不足时收起搜索和管理控件，不能让子窗口盖住缩放边缘。
                m_tServerSearchFrame = {};
                m_tServerManagerButton = {};
                ShowWindow(m_hServerSearch, SW_HIDE);
            }
            const int nListWidth = std::max(0, nSidebarWidth - nPad * 2);
            const int nListHeight = std::max(0, nContentBottom - nPad - nListTop);
            MoveWindow(m_hServerList, nPad, nListTop, nListWidth, nListHeight, FALSE);
            m_tServerListFrame = {nPad, nListTop, nPad + nListWidth, nListTop + nListHeight};
            ShowWindow(m_hServerList,
                       m_nVisibleServerCount != 0 && nListWidth > 0 && nListHeight > 0 ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
        else if (!bReuseSidebar)
        {
            m_tServerSearchFrame = {};
            m_tServerManagerButton = {};
            m_tServerListFrame = {};
            ShowWindow(m_hServerSearch, SW_HIDE);
            ShowWindow(m_hServerList, SW_HIDE);
        }
        switch (m_tActivePage)
        {
        case MainPage::Terminal:
            m_pTerminal->SetBounds(nContentX, nNavHeight, nContentWidth, nContentHeight);
            break;
        case MainPage::Transfer:
            m_pTransfer->SetBounds(nContentX, nNavHeight, nContentWidth, nContentHeight);
            break;
        case MainPage::Editor:
            m_pEditor->SetBounds(nContentX, nNavHeight, nContentWidth, nContentHeight);
            break;
        case MainPage::PortForward:
            m_pPortForward->SetBounds(nPageLeft, nNavHeight, nPageRight - nPageLeft, nContentHeight);
            break;
        case MainPage::Settings:
            break;
        }
        BuildChrome(nWidth, nHeight, nNavHeight);
    }
};

MainWindow::MainWindow() : m_pImpl(std::make_unique<Impl>())
{
}
MainWindow::~MainWindow() = default;

bool MainWindow::SetTerminalWorkspace(TerminalWorkspace &tWorkspace)
{
    return !m_pImpl->m_hHwnd && m_pImpl->m_pTerminal->SetWorkspace(tWorkspace);
}

bool MainWindow::Create(HINSTANCE instance, int nShowCommand)
{
    // 先确保 DPI 与通用控件环境，再注册项目窗口类；这里只创建顶层窗口，具体页面在
    // WM_CREATE 中按同一 UI 线程构造，避免页面持有尚未有效的父 HWND。
    EnablePerMonitorDpi();
    INITCOMMONCONTROLSEX tControls{sizeof(tControls)};
    tControls.dwICC = ICC_WIN95_CLASSES | ICC_TAB_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&tControls);

    m_pImpl->m_hInstance = instance;
    if (!m_pImpl->RegisterWindowClass())
    {
        return false;
    }
    m_pImpl->m_hHwnd =
        CreateWindowExW(WS_EX_APPWINDOW,
                        chKMainWindowClass,
                        L"SLink",
                        WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_CLIPCHILDREN,
                        CW_USEDEFAULT,
                        CW_USEDEFAULT,
                        1440,
                        900,
                        nullptr,
                        nullptr,
                        instance,
                        m_pImpl.get());
    if (!m_pImpl->m_hHwnd)
    {
        return false;
    }
    detail::EnableDarkTitleBar(m_pImpl->m_hHwnd);
    // 在首次显示前重新计算无标题栏客户区，不能等用户调整窗口后才移除默认外框。
    SetWindowPos(m_pImpl->m_hHwnd,
                 nullptr,
                 0,
                 0,
                 0,
                 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    ShowWindow(m_pImpl->m_hHwnd, nShowCommand);
    m_pImpl->m_pTerminal->workspace().SetMainWindow(m_pImpl->m_hHwnd);
    UpdateWindow(m_pImpl->m_hHwnd);
    return true;
}

int MainWindow::RunMessageLoop()
{
    // 消息循环先处理跨页面全局快捷键和 Enter 路由，再交给 IsDialogMessage 处理焦点
    // 导航，最后才 Translate/Dispatch。这样快捷键不会额外产生 WM_CHAR 发送到终端。
    MSG tMessage{};
    while (GetMessageW(&tMessage, nullptr, 0, 0) > 0)
    {
        // 独立窗口和主页面共用此消息循环。先按宿主/鼠标位置路由，不能用主页面
        // 当前选项卡决定另一个窗口的快捷键、滚轮或IsDialogMessage处理目标。
        if (m_pImpl->m_pTerminal->workspace().RouteMessage(tMessage))
        {
            continue;
        }
        const bool bMainMessage = GetAncestor(tMessage.hwnd, GA_ROOT) == m_pImpl->m_hHwnd;
        if (m_pImpl->m_tActivePage == MainPage::Terminal && tMessage.message == WM_MOUSEWHEEL && bMainMessage)
        {
            // 系统可能把滚轮发给键盘焦点窗口，而非鼠标下的另一个分屏。先统一命中
            // 当前可见终端，避免回滚错误窗格或把鼠标协议发往错误的远程连接。
            if (m_pImpl->m_pTerminal->HandleMouseWheel(tMessage.wParam, tMessage.lParam))
            {
                continue;
            }
            const auto tPage = m_pImpl->m_pTerminal->hwnd();
            if (tMessage.hwnd == tPage || IsChild(tPage, tMessage.hwnd))
            {
                continue; // 鼠标已移出终端正文时，不再让焦点终端误处理该滚轮。
            }
        }
        const bool bSplitShortcut = bMainMessage && m_pImpl->m_tActivePage == MainPage::Terminal &&
                                    tMessage.message == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
                                    (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (bSplitShortcut)
        {
            if (tMessage.wParam == 'D')
            {
                m_pImpl->m_pTerminal->AddHorizontalPane();
                continue;
            }
            if (tMessage.wParam == 'W')
            {
                m_pImpl->m_pTerminal->CloseActivePane();
                continue;
            }
        }
        if (bMainMessage && m_pImpl->m_tActivePage == MainPage::Transfer && tMessage.message == WM_KEYDOWN &&
            tMessage.wParam == VK_RETURN && m_pImpl->m_pTransfer->HandleEnterKey(tMessage.hwnd))
        {
            continue;
        }
        if (bMainMessage && m_pImpl->m_tActivePage == MainPage::PortForward && tMessage.message == WM_KEYDOWN &&
            tMessage.wParam == VK_RETURN && m_pImpl->m_pPortForward->HandleEnterKey(tMessage.hwnd))
        {
            continue;
        }
        if (!bMainMessage || !IsDialogMessageW(m_pImpl->m_hHwnd, &tMessage))
        {
            TranslateMessage(&tMessage);
            DispatchMessageW(&tMessage);
        }
    }
    return static_cast<int>(tMessage.wParam);
}

HWND MainWindow::hwnd() const noexcept
{
    return m_pImpl->m_hHwnd;
}

MainPage MainWindow::active_page() const noexcept
{
    return m_pImpl->m_tActivePage;
}

void MainWindow::ShowPage(MainPage tPage)
{
    m_pImpl->Navigate(tPage);
}

void MainWindow::SetServerManagerCallback(std::function<void()> tCallback)
{
    m_pImpl->m_tServerManagerCallback = std::move(tCallback);
}

void MainWindow::SetAccountPasswordsCallback(std::function<void()> tCallback)
{
    m_pImpl->m_tAccountPasswordsCallback = std::move(tCallback);
}

void MainWindow::SetCommandHistoryManagerCallback(std::function<void()> tCallback)
{
    m_pImpl->m_tCommandHistoryManagerCallback = std::move(tCallback);
}

void MainWindow::SetIdleMaintenance(std::function<std::optional<std::chrono::steady_clock::time_point>()> tCallback)
{
    KillTimer(m_pImpl->m_hHwnd, tKIdleMaintenanceTimerId);
    m_pImpl->m_tIdleMaintenanceDeadline.reset();
    m_pImpl->m_tIdleMaintenance = std::move(tCallback);
}

void MainWindow::ScheduleIdleMaintenance(std::chrono::steady_clock::time_point tDeadline)
{
    m_pImpl->ScheduleIdleMaintenance(tDeadline);
}

void MainWindow::SetCommandHistoryPreferences(bool bEnabled,
                                              bool bPersist,
                                              std::function<bool(bool, bool)> bChangedCallback)
{
    m_pImpl->m_bCommandHistoryEnabled = bEnabled;
    m_pImpl->m_bCommandHistoryPersist = bPersist;
    m_pImpl->m_bCommandHistoryChanged = std::move(bChangedCallback);
    m_pImpl->CommitLayoutNow();
}

void MainWindow::SetCloseRequestCallback(std::function<void(std::function<void(bool)>)> bCallback)
{
    m_pImpl->m_bCloseRequestCallback = std::move(bCallback);
}

void MainWindow::SetServerSidebarItems(std::vector<ServerSidebarGroup> arGroups,
                                       std::vector<ServerSidebarItem> arServers)
{
    std::ranges::sort(arGroups,
                      [](const ServerSidebarGroup &tLeft, const ServerSidebarGroup &tRight)
                      {
                          if (tLeft.sort_order != tRight.sort_order)
                          {
                              return tLeft.sort_order < tRight.sort_order;
                          }
                          const int nCompared =
                              CompareStringOrdinal(tLeft.label.c_str(), -1, tRight.label.c_str(), -1, TRUE);
                          return nCompared == CSTR_LESS_THAN || (nCompared == CSTR_EQUAL && tLeft.id < tRight.id);
                      });
    std::ranges::sort(arServers,
                      [](const ServerSidebarItem &tLeft, const ServerSidebarItem &tRight)
                      {
                          if (tLeft.fixed_first != tRight.fixed_first)
                          {
                              return tLeft.fixed_first;
                          }
                          return CompareStringOrdinal(tLeft.label.c_str(), -1, tRight.label.c_str(), -1, TRUE) ==
                                 CSTR_LESS_THAN;
                      });
    if (!m_pImpl->m_sSelectedServerId.empty() && std::ranges::none_of(arServers,
                                                                      [this](const ServerSidebarItem &tItem)
                                                                      {
                                                                          return tItem.id ==
                                                                                 m_pImpl->m_sSelectedServerId;
                                                                      }))
    {
        m_pImpl->m_sSelectedServerId.clear();
    }
    TreeView_SelectItem(m_pImpl->m_hServerList, nullptr);
    m_pImpl->m_arServerGroups = std::move(arGroups);
    m_pImpl->m_arServerItems = std::move(arServers);
    m_pImpl->PopulateServerList(true);
}

void MainWindow::SetCollapsedServerGroups(std::vector<std::string> arGroupIds,
                                          std::function<bool(const std::vector<std::string> &)> arChanged)
{
    m_pImpl->m_arCollapsedServerGroups.clear();
    for (auto &tId : arGroupIds)
    {
        m_pImpl->m_arCollapsedServerGroups.insert(tId == sKUngroupedCollapseKey ? std::string{} : std::move(tId));
    }
    m_pImpl->m_arCollapsedGroupsChanged = std::move(arChanged);
    m_pImpl->PopulateServerList();
}

void MainWindow::SetServerUngroupedPreference(const bool bUngrouped, std::function<bool(bool)> bChangedCallback)
{
    m_pImpl->m_bServerUngrouped = bUngrouped;
    m_pImpl->m_bServerUngroupedChanged = std::move(bChangedCallback);
    m_pImpl->PopulateServerList(true);
    m_pImpl->CommitLayoutNow();
}

void MainWindow::SetEditorWordWrapPreference(const bool bEnabled, std::function<bool(bool)> bChangedCallback)
{
    m_pImpl->m_bEditorWordWrap = bEnabled;
    m_pImpl->m_bEditorWordWrapChanged = std::move(bChangedCallback);
    m_pImpl->m_pEditor->SetWordWrap(bEnabled);
    m_pImpl->CommitLayoutNow();
}

bool MainWindow::SelectServerSidebarItem(const std::string_view sServerId)
{
    return m_pImpl->SelectServer(sServerId);
}

void MainWindow::SetThemePreference(const theme::Mode tSelected, std::function<bool(theme::Mode)> bChangedCallback)
{
    m_pImpl->m_tSelectedTheme = tSelected;
    m_pImpl->m_bThemeChangedCallback = std::move(bChangedCallback);
    m_pImpl->CommitLayoutNow();
}

bool MainWindow::PostUiTask(std::function<void()> tCallback)
{
    if (!tCallback || !m_pImpl->m_hHwnd || !IsWindow(m_pImpl->m_hHwnd))
    {
        return false;
    }
    const auto tWindow = m_pImpl->m_hHwnd;
    return detail::EnqueueUiTask(m_pImpl->m_tUiTaskMutex,
                                 m_pImpl->m_arUiTasks,
                                 std::move(tCallback),
                                 [tWindow]() noexcept
                                 {
                                     return PostMessageW(tWindow, nKUiTaskMessage, 0, 0) != FALSE;
                                 });
}

TerminalPage &MainWindow::terminal_page() noexcept
{
    return *m_pImpl->m_pTerminal;
}

TransferPage &MainWindow::transfer_page() noexcept
{
    return *m_pImpl->m_pTransfer;
}

EditorPage &MainWindow::editor_page() noexcept
{
    return *m_pImpl->m_pEditor;
}

PortForwardPage &MainWindow::port_forward_page() noexcept
{
    return *m_pImpl->m_pPortForward;
}

} // namespace SLink::ui
