#include "core/logging.hpp"
// 同UI线程的终端标签所有权、原生独立宿主及双向迁移事务。
#include "ui/terminal_workspace.hpp"

#include "ui/file_operation_dialogs.hpp"
#include "ui/terminal_control.hpp"
#include "ui/terminal_page.hpp"
#include "ui/theme.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <atomic>
#include <commctrl.h>
#include <dwmapi.h>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windowsx.h>

namespace SLink::ui
{
namespace
{

constexpr wchar_t chKHostClass[] = L"SLink.TerminalWorkspace.Host";
constexpr wchar_t chKDispatchClass[] = L"SLink.TerminalWorkspace.Dispatch";
constexpr UINT nKDockMessage = WM_APP + 0x647;
// 原生标题/边框已全部自绘，不再让 WS_CAPTION 在激活、置顶时补画系统浅蓝外框。
constexpr DWORD nKHostStyle = WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_CLIPCHILDREN;
constexpr UINT nKPinSystemCommand = 0x1fe0;
constexpr int nKCaptionHeightDip = 32, tKCaptionButtonWidthDip = 40;
enum class CaptionButton
{
    None = -1,
    Pin,
    Minimize,
    Maximize,
    Close
};
std::atomic<std::uint64_t> nNextTabId{1}, tNextHostId{1};

std::uint64_t AllocateId(std::atomic<std::uint64_t> &nSequence)
{
    const auto tValue = nSequence.fetch_add(1, std::memory_order_relaxed);
    if (tValue == 0 || tValue == std::numeric_limits<std::uint64_t>::max())
    {
        throw std::overflow_error("Terminal identity space exhausted");
    }
    return tValue;
}

bool Reparent(HWND hChild, HWND hParent) noexcept
{
    if (!hChild || !IsWindow(hChild) || !hParent || !IsWindow(hParent))
    {
        return false;
    }
    SetLastError(ERROR_SUCCESS);
    const auto tPrevious = SetParent(hChild, hParent);
    return (tPrevious || GetLastError() == ERROR_SUCCESS) && GetParent(hChild) == hParent;
}

void CloseSelectorPopup(const TerminalTab &tTab) noexcept
{
    const auto tCapture = GetCapture();
    if (!tCapture || !tTab.encoding_selector)
    {
        return;
    }
    wchar_t chName[80]{};
    GetClassNameW(tCapture, chName, static_cast<int>(std::size(chName)));
    if (std::wstring_view(chName).starts_with(L"SLink.Selector") &&
        GetWindow(tCapture, GW_OWNER) == GetAncestor(tTab.encoding_selector, GA_ROOT))
    {
        ReleaseCapture(); // 自绘popup由WM_CAPTURECHANGED销毁，不能发送未实现的Combo消息。
    }
}

struct THostMoveScope
{
    TerminalControl *m_pControl{};
    explicit THostMoveScope(TerminalControl *pValue) noexcept : m_pControl(pValue)
    {
        if (m_pControl)
        {
            m_pControl->BeginHostMove();
        }
    }
    ~THostMoveScope()
    {
        if (m_pControl)
        {
            m_pControl->EndHostMove(false);
        }
    }
};

} // namespace

TerminalTab::TerminalTab() = default;
TerminalTab::~TerminalTab()
{
    const auto tSelector = std::exchange(encoding_selector, nullptr);
    if (tSelector && IsWindow(tSelector))
    {
        DestroyWindow(tSelector);
    }
}
TerminalTab::TerminalTab(TerminalTab &&tOther) noexcept
    : id(std::exchange(tOther.id, 0)), control(std::move(tOther.control)),
      encoding_selector(std::exchange(tOther.encoding_selector, nullptr)), title(std::move(tOther.title)),
      view_state(std::move(tOther.view_state)), assigned(tOther.assigned),
      encoding_selectable(tOther.encoding_selectable), host_id(std::exchange(tOther.host_id, 0)),
      generation(tOther.generation), moving(tOther.moving), closing(tOther.closing)
{
}

struct TerminalWorkspace::Impl
{
    struct DockRequest
    {
        TerminalTabId m_tTab{};
        std::uint64_t m_nTabGeneration{};
        std::uint64_t m_tGesture{};
        POINT m_tPoint{};
        TerminalTabPlacement m_tPlacement;
    };
    struct Host
    {
        Impl *m_pOwner{};
        TerminalHostId m_tId{};
        TerminalTabId m_tTab{};
        HWND m_hWindow{};
        HFONT m_hFont{}, m_tCaptionFont{};
        CaptionButton m_tHovered{CaptionButton::None}, m_tPressed{CaptionButton::None};
        bool m_bFrozen{};
        bool m_bRestoreEnabled{};
        bool m_bRestoreTopmost{};
        bool m_bCaptionPending{};
        bool m_bCaptionGesture{};
        bool m_bInMove{};
        bool m_tCancelled{};
        bool m_tReleased{};
        bool m_bMoved{};
        std::uint64_t m_nGesture{};
        RECT m_tInitialRect{};
        std::optional<DockRequest> m_tPendingDock;
        ~Host()
        {
            if (m_hWindow && IsWindow(m_hWindow))
            {
                DestroyWindow(m_hWindow);
            }
            if (m_hFont)
            {
                DeleteObject(m_hFont);
            }
            if (m_tCaptionFont)
            {
                DeleteObject(m_tCaptionFont);
            }
        }
    };
    struct THookOwners
    {
        HHOOK m_tHook{};
        std::vector<Impl *> m_arOwners;
    };
    static THookOwners &ThreadHooks()
    {
        static thread_local THookOwners tHooks;
        return tHooks;
    }

    TerminalWorkspace &m_tApi;
    const DWORD m_nUiThread{GetCurrentThreadId()};
    const TerminalHostId m_tMainHost{AllocateId(tNextHostId)};
    TerminalPage *m_pMainPage{};
    HWND m_hMainWindow{}, m_tDispatchWindow{};
    bool m_bEnabled{true};
    bool m_tStopping{};
    TabCallback m_tCreated, m_tClosing;
    ErrorCallback m_tError;
    std::unordered_map<TerminalTabId, std::unique_ptr<TerminalTab>> m_arTabs;
    std::unordered_map<TerminalHostId, std::unique_ptr<Host>> m_arHosts;
    TerminalHostId m_tMovingHost{};
    unsigned m_nHookDepth{};
    std::optional<MainTabDropTarget> m_tLastHint;
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
    unsigned m_nFailedWindows{};
    unsigned m_nFailReparentStep{};
    unsigned m_nReparentStep{};
#endif

    explicit Impl(TerminalWorkspace &tWorkspace) : m_tApi(tWorkspace)
    {
    }
    bool OnUiThread() const noexcept
    {
        return GetCurrentThreadId() == m_nUiThread;
    }
    TerminalTab *Tab(TerminalTabId tId) const noexcept
    {
        const auto tFound = m_arTabs.find(tId);
        return tFound == m_arTabs.end() ? nullptr : tFound->second.get();
    }
    Host *HostFor(TerminalHostId tId) const noexcept
    {
        const auto tFound = m_arHosts.find(tId);
        return tFound == m_arHosts.end() ? nullptr : tFound->second.get();
    }
    void RetireEmptyHosts() noexcept
    {
        for (auto tCurrent = m_arHosts.begin(); tCurrent != m_arHosts.end();)
        {
            const auto *pTab = Tab(tCurrent->second->m_tTab);
            const auto tWindow = tCurrent->second->m_hWindow;
            const bool bOwnsChild =
                pTab && (GetParent(pTab->control->hwnd()) == tWindow ||
                         (pTab->encoding_selector && GetParent(pTab->encoding_selector) == tWindow));
            if (!bOwnsChild && (!pTab || pTab->host_id != tCurrent->first))
            {
                tCurrent = m_arHosts.erase(tCurrent);
            }
            else
            {
                ++tCurrent;
            }
        }
    }
    HWND MainOwner() const noexcept
    {
        if (m_hMainWindow && IsWindow(m_hMainWindow))
        {
            return m_hMainWindow;
        }
        return m_pMainPage && IsWindow(m_pMainPage->hwnd()) ? GetAncestor(m_pMainPage->hwnd(), GA_ROOT) : nullptr;
    }
    void Report(std::wstring_view sMessage, HWND hOwner = nullptr) noexcept
    {
        try
        {
            if (m_tError)
            {
                m_tError(sMessage);
            }
            else if (!m_tStopping)
            {
                ShowMessageDialog(
                    hOwner ? hOwner : MainOwner(), std::wstring(sMessage).c_str(), L"终端窗口", MB_OK | MB_ICONERROR);
            }
        }
        catch (...)
        {
            core::LogWarn(L"SLink: terminal host operation failed.\n");
        }
    }
    void ClearHint() noexcept
    {
        if (m_tLastHint && m_pMainPage)
        {
            try
            {
                m_pMainPage->ClearExternalDropHint();
            }
            catch (...)
            {
            }
        }
        m_tLastHint.reset();
    }
    bool DropAt(POINT tPoint, TerminalTabPlacement &tPlacement, TerminalHostId tSourceHost = 0) const
    {
        if (!(m_bEnabled && !m_tStopping && m_pMainPage && IsWindowVisible(m_pMainPage->hwnd()) &&
              IsWindowEnabled(MainOwner()) && !IsIconic(MainOwner()) &&
              m_pMainPage->HitMainTabStrip(tPoint, tPlacement)))
        {
            return false;
        }
        auto tHit = GetAncestor(WindowFromPoint(tPoint), GA_ROOT);
        if (tSourceHost == 0)
        {
            tSourceHost = m_tMovingHost;
        }
        const auto *pSource = HostFor(tSourceHost);
        if (pSource && tHit == pSource->m_hWindow)
        {
            // 原生标题拖动时鼠标必然在移动窗的caption内。只排除正在移动的源窗，
            // 其后首个可见顶层若属于其它应用，则绝不能隔着遮挡停靠到主窗。
            tHit = nullptr;
            for (auto tBelow = GetWindow(pSource->m_hWindow, GW_HWNDNEXT); tBelow;
                 tBelow = GetWindow(tBelow, GW_HWNDNEXT))
            {
                RECT tBounds{};
                DWORD nCloaked{};
                if (!IsWindowVisible(tBelow) || IsIconic(tBelow) ||
                    (SUCCEEDED(DwmGetWindowAttribute(tBelow, DWMWA_CLOAKED, &nCloaked, sizeof(nCloaked))) &&
                     nCloaked) ||
                    !GetWindowRect(tBelow, &tBounds) || !PtInRect(&tBounds, tPoint))
                {
                    continue;
                }
                tHit = GetAncestor(tBelow, GA_ROOT);
                break;
            }
        }
        return tHit == MainOwner();
    }
    void UpdateHint(POINT tPoint) noexcept
    {
        try
        {
            TerminalTabPlacement tPlacement;
            if (!DropAt(tPoint, tPlacement))
            {
                ClearHint();
                return;
            }
            MainTabDropTarget tNext{tPlacement.group, tPlacement.before_tab_id};
            if (!m_tLastHint || m_tLastHint->group != tNext.group || m_tLastHint->before_tab_id != tNext.before_tab_id)
            {
                m_pMainPage->SetExternalDropHint(tNext);
                m_tLastHint = tNext;
            }
        }
        catch (...)
        {
            ClearHint();
        }
    }
    static LRESULT CALLBACK Filter(int nCode, WPARAM nWparam, LPARAM nLparam)
    {
        auto &tHooks = ThreadHooks();
        if (nCode >= 0 && nWparam == PM_REMOVE && nLparam)
        {
            const auto &tMessage = *reinterpret_cast<const MSG *>(nLparam);
            for (auto *pWorkspace : tHooks.m_arOwners)
            {
                auto *pHost = pWorkspace->HostFor(pWorkspace->m_tMovingHost);
                if (!pHost || !pHost->m_bInMove || !pHost->m_bCaptionGesture)
                {
                    continue;
                }
                if ((tMessage.message == WM_KEYDOWN || tMessage.message == WM_SYSKEYDOWN) &&
                    (tMessage.wParam == VK_ESCAPE || tMessage.wParam == VK_SPACE))
                {
                    pHost->m_tCancelled = true;
                    pWorkspace->ClearHint();
                }
                else if (tMessage.message == WM_RBUTTONDOWN || tMessage.message == WM_CANCELMODE)
                {
                    pHost->m_tCancelled = true;
                    pWorkspace->ClearHint();
                }
                else if (tMessage.message == WM_LBUTTONUP)
                {
                    pHost->m_tReleased = true;
                }
                else if ((tMessage.message == WM_MOUSEMOVE || tMessage.message == WM_NCMOUSEMOVE) &&
                         !pHost->m_tCancelled)
                {
                    POINT tPoint{};
                    if (GetCursorPos(&tPoint))
                    {
                        pWorkspace->UpdateHint(tPoint);
                    }
                }
            }
        }
        return CallNextHookEx(tHooks.m_tHook, nCode, nWparam, nLparam);
    }
    bool Infrastructure()
    {
        WNDCLASSEXW tHostClass{sizeof(tHostClass)};
        tHostClass.hInstance = GetModuleHandleW(nullptr);
        tHostClass.style = CS_DBLCLKS;
        tHostClass.lpfnWndProc = HostProc;
        tHostClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tHostClass.lpszClassName = chKHostClass;
        if (!RegisterClassExW(&tHostClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
        WNDCLASSEXW tDispatchClass{sizeof(tDispatchClass)};
        tDispatchClass.hInstance = tHostClass.hInstance;
        tDispatchClass.lpfnWndProc = DispatchProc;
        tDispatchClass.lpszClassName = chKDispatchClass;
        if (!RegisterClassExW(&tDispatchClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
        if (!m_tDispatchWindow)
        {
            m_tDispatchWindow = CreateWindowExW(
                0, chKDispatchClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, tHostClass.hInstance, this);
            if (!m_tDispatchWindow)
            {
                return false;
            }
        }
        return true;
    }
    bool BeginGestureHook()
    {
        if (m_nHookDepth != 0)
        {
            ++m_nHookDepth;
            return true;
        }
        auto &tHooks = ThreadHooks();
        tHooks.m_arOwners.push_back(this);
        if (!tHooks.m_tHook)
        {
            tHooks.m_tHook = SetWindowsHookExW(WH_GETMESSAGE, Filter, nullptr, m_nUiThread);
            if (!tHooks.m_tHook)
            {
                tHooks.m_arOwners.pop_back();
                return false;
            }
        }
        m_nHookDepth = 1;
        return true;
    }
    void EndGestureHook() noexcept
    {
        if (m_nHookDepth == 0 || --m_nHookDepth != 0)
        {
            return;
        }
        auto &tHooks = ThreadHooks();
        std::erase(tHooks.m_arOwners, this);
        if (tHooks.m_arOwners.empty() && tHooks.m_tHook)
        {
            UnhookWindowsHookEx(tHooks.m_tHook);
            tHooks.m_tHook = nullptr;
        }
    }
    void ReleaseInfrastructure() noexcept
    {
        if (!m_arHosts.empty())
        {
            return;
        }
        ClearHint();
        m_tMovingHost = 0;
        auto &tHooks = ThreadHooks();
        std::erase(tHooks.m_arOwners, this);
        m_nHookDepth = 0;
        if (tHooks.m_arOwners.empty() && tHooks.m_tHook)
        {
            UnhookWindowsHookEx(tHooks.m_tHook);
            tHooks.m_tHook = nullptr;
        }
        const auto tWindow = std::exchange(m_tDispatchWindow, nullptr);
        if (tWindow && IsWindow(tWindow))
        {
            DestroyWindow(tWindow);
        }
    }
    bool ParentStep(HWND hChild, HWND hParent) noexcept
    {
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
        if (m_nFailReparentStep != 0 && ++m_nReparentStep == m_nFailReparentStep)
        {
            m_nFailReparentStep = 0; // 只拒绝正向操作，真实回滚不再注入失败。
            return false;
        }
#endif
        return Reparent(hChild, hParent);
    }
    void BeginParentSteps() noexcept
    {
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
        m_nReparentStep = 0;
#endif
    }
    void SetTitle(Host &tHost) noexcept
    {
        try
        {
            auto *pTab = Tab(tHost.m_tTab);
            if (!pTab)
            {
                return;
            }
            // 独立窗口沿用服务器标签名；连接反馈留在终端正文，不混入窗口标题。
            SetWindowTextW(tHost.m_hWindow, pTab->title.empty() ? L"终端" : pTab->title.c_str());
        }
        catch (...)
        {
        }
    }
    void SelectorFont(Host &tHost, TerminalTab &tTab)
    {
        const auto tFont = detail::CreateUiFont(detail::WindowDpi(tHost.m_hWindow), 8);
        if (tFont)
        {
            const auto tPrevious = std::exchange(tHost.m_hFont, tFont);
            if (tTab.encoding_selector)
            {
                SendMessageW(tTab.encoding_selector, WM_SETFONT, reinterpret_cast<WPARAM>(tFont), TRUE);
            }
            if (tPrevious)
            {
                DeleteObject(tPrevious);
            }
        }
        if (tTab.encoding_selector)
        {
            SendMessageW(tTab.encoding_selector,
                         CB_SETITEMHEIGHT,
                         static_cast<WPARAM>(-1),
                         detail::ScaleForDpi(19, detail::WindowDpi(tHost.m_hWindow)));
        }
    }
    void Layout(Host &tHost)
    {
        auto *pTab = Tab(tHost.m_tTab);
        if (!pTab || pTab->host_id != tHost.m_tId || !pTab->control || IsIconic(tHost.m_hWindow))
        {
            return;
        }
        RECT tClient{};
        GetClientRect(tHost.m_hWindow, &tClient);
        if (tClient.right <= 0 || tClient.bottom <= 0)
        {
            return;
        }
        const auto tCaptionHeight = std::min<LONG>(tClient.bottom, CaptionHeight(tHost.m_hWindow));
        const auto tEdge = ResizeBorder(tHost.m_hWindow);
        // 自绘外框已无系统非客户区；正文和覆盖选择器都必须让出真正可命中的缩放边缘。
        const auto tBodyLeft = std::min<LONG>(tEdge, tClient.right);
        const RECT tBody{tBodyLeft,
                         tCaptionHeight,
                         std::max<LONG>(tBodyLeft, tClient.right - tEdge),
                         std::max<LONG>(tCaptionHeight, tClient.bottom - tEdge)};
        pTab->control->SetBounds(
            tBody.left, tBody.top, std::max(0L, tBody.right - tBody.left), std::max(0L, tBody.bottom - tBody.top));
        if (pTab->encoding_selector)
        {
            const auto tDpi = detail::WindowDpi(tHost.m_hWindow);
            const int nWidth = std::min<LONG>(tBody.right - tBody.left, detail::ScaleForDpi(85, tDpi));
            const int nHeight = std::min<LONG>(tBody.bottom - tBody.top, detail::ScaleForDpi(18, tDpi));
            SetWindowPos(pTab->encoding_selector,
                         HWND_TOP,
                         std::max(tBody.left, tBody.right - nWidth),
                         std::max(tBody.top, tBody.bottom - nHeight),
                         nWidth,
                         nHeight,
                         SWP_NOACTIVATE);
            ShowWindow(pTab->encoding_selector, pTab->encoding_selectable ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
    }
    static RECT WorkArea(POINT tPoint) noexcept
    {
        MONITORINFO tInfo{sizeof(tInfo)};
        if (GetMonitorInfoW(MonitorFromPoint(tPoint, MONITOR_DEFAULTTONEAREST), &tInfo))
        {
            return tInfo.rcWork;
        }
        return {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    static RECT FrameForClient(HWND hWindow, LONG nWidth, LONG nHeight) noexcept
    {
        // 外框补回实际预留的左右/底边，避免迁出时缩小原终端网格；顶边已含在标题区内。
        const auto tEdge = ResizeBorder(hWindow);
        return {0, 0, nWidth + 2 * tEdge, nHeight + CaptionHeight(hWindow) + tEdge};
    }
    static int ResizeBorder(HWND hWindow) noexcept
    {
        if (IsZoomed(hWindow))
        {
            return 0;
        }
        const auto tDpi = detail::WindowDpi(hWindow);
        return GetSystemMetricsForDpi(SM_CXSIZEFRAME, tDpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, tDpi);
    }
    static int CaptionHeight(HWND hWindow) noexcept
    {
        return detail::ScaleForDpi(nKCaptionHeightDip, detail::WindowDpi(hWindow));
    }
    static RECT CaptionBounds(HWND hWindow) noexcept
    {
        RECT tBounds{};
        GetClientRect(hWindow, &tBounds);
        tBounds.bottom = std::min<LONG>(tBounds.bottom, CaptionHeight(hWindow));
        return tBounds;
    }
    static RECT ButtonBounds(HWND hWindow, CaptionButton tButton) noexcept
    {
        if (tButton == CaptionButton::None)
        {
            return {};
        }
        RECT tBounds = CaptionBounds(hWindow);
        const int nWidth = detail::ScaleForDpi(tKCaptionButtonWidthDip, detail::WindowDpi(hWindow));
        tBounds.left = std::max(0L, tBounds.right - (4 - static_cast<int>(tButton)) * nWidth);
        tBounds.right = std::min(tBounds.right, tBounds.left + nWidth);
        return tBounds;
    }
    static CaptionButton ButtonAt(HWND hWindow, POINT tPoint) noexcept
    {
        for (int nIndex = 0; nIndex < 4; ++nIndex)
        {
            const auto tButton = static_cast<CaptionButton>(nIndex);
            const auto tBounds = ButtonBounds(hWindow, tButton);
            if (PtInRect(&tBounds, tPoint))
            {
                return tButton;
            }
        }
        return CaptionButton::None;
    }
    static bool Pinned(HWND hWindow) noexcept
    {
        return (GetWindowLongPtrW(hWindow, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    }
    static void InvalidateCaption(HWND hWindow) noexcept
    {
        const auto tBounds = CaptionBounds(hWindow);
        InvalidateRect(hWindow, &tBounds, FALSE);
    }
    static void RefreshCaptionFont(Host &tHost) noexcept
    {
        if (const auto tFont = detail::CreateUiFont(detail::WindowDpi(tHost.m_hWindow), 10, true))
        {
            const auto tPrevious = std::exchange(tHost.m_tCaptionFont, tFont);
            if (tPrevious)
            {
                DeleteObject(tPrevious);
            }
        }
    }
    static LRESULT HitTest(HWND hWindow, POINT screen) noexcept
    {
        RECT frame{};
        GetWindowRect(hWindow, &frame);
        if (!PtInRect(&frame, screen))
        {
            return HTNOWHERE;
        }
        if (!IsZoomed(hWindow))
        {
            const int edge = ResizeBorder(hWindow);
            const bool left = screen.x < frame.left + edge, right = screen.x >= frame.right - edge;
            const bool top = screen.y < frame.top + edge, bottom = screen.y >= frame.bottom - edge;
            if (top && left)
            {
                return HTTOPLEFT;
            }
            if (top && right)
            {
                return HTTOPRIGHT;
            }
            if (bottom && left)
            {
                return HTBOTTOMLEFT;
            }
            if (bottom && right)
            {
                return HTBOTTOMRIGHT;
            }
            if (left)
            {
                return HTLEFT;
            }
            if (right)
            {
                return HTRIGHT;
            }
            if (top)
            {
                return HTTOP;
            }
            if (bottom)
            {
                return HTBOTTOM;
            }
        }
        ScreenToClient(hWindow, &screen);
        const auto tButton = ButtonAt(hWindow, screen);
        if (tButton == CaptionButton::Maximize)
        {
            return HTMAXBUTTON; // Windows 11仍可用最大化按钮的Snap布局，不把它误判为拖动。
        }
        if (tButton != CaptionButton::None)
        {
            return HTCLIENT;
        }
        return screen.y < CaptionHeight(hWindow) ? HTCAPTION : HTCLIENT;
    }
    void TogglePin(Host &tHost) noexcept
    {
        if (!m_bEnabled || m_tStopping || !IsWindowEnabled(tHost.m_hWindow))
        {
            return;
        }
        if (SetWindowPos(tHost.m_hWindow,
                         Pinned(tHost.m_hWindow) ? HWND_NOTOPMOST : HWND_TOPMOST,
                         0,
                         0,
                         0,
                         0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE))
        {
            CheckMenuItem(GetSystemMenu(tHost.m_hWindow, FALSE),
                          nKPinSystemCommand,
                          MF_BYCOMMAND | (Pinned(tHost.m_hWindow) ? MF_CHECKED : MF_UNCHECKED));
            InvalidateCaption(tHost.m_hWindow);
        }
    }
    static void DrawCaption(const Host &tHost, HDC hDc) noexcept
    {
        const auto tWindow = tHost.m_hWindow;
        const auto tBounds = CaptionBounds(tWindow);
        const auto tBrush = CreateSolidBrush(theme::kPanelColor);
        FillRect(hDc, &tBounds, tBrush);
        DeleteObject(tBrush);
        const auto tSaved = SaveDC(hDc);
        if (!tSaved)
        {
            return;
        }
        IntersectClipRect(hDc, tBounds.left, tBounds.top, tBounds.right, tBounds.bottom);
        SetBkMode(hDc, TRANSPARENT);
        if (tHost.m_tCaptionFont)
        {
            SelectObject(hDc, tHost.m_tCaptionFont);
        }
        SetTextColor(hDc, IsWindowEnabled(tWindow) ? theme::kTextColor : theme::kMutedTextColor);
        const auto tDpi = detail::WindowDpi(tWindow);
        const auto tScale = [tDpi](int nValue)
        {
            return detail::ScaleForDpi(nValue, tDpi);
        };
        RECT tTitle = tBounds;
        tTitle.left += tScale(12);
        tTitle.right = std::max(tTitle.left, ButtonBounds(tWindow, CaptionButton::Pin).left - tScale(8));
        wchar_t chText[1024]{};
        GetWindowTextW(tWindow, chText, static_cast<int>(std::size(chText)));
        DrawTextW(hDc, chText, -1, &tTitle, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        for (int nIndex = 0; nIndex < 4; ++nIndex)
        {
            const auto tButton = static_cast<CaptionButton>(nIndex);
            const auto box = ButtonBounds(tWindow, tButton);
            const int cx = (box.left + box.right) / 2, cy = (box.top + box.bottom) / 2;
            const bool bSelected = tButton == CaptionButton::Pin && Pinned(tWindow);
            const bool bHot = tHost.m_tHovered == tButton && IsWindowEnabled(tWindow);
            if (bHot)
            {
                RECT tFill = box;
                if (tButton == CaptionButton::Pin)
                {
                    // 保留完整点击热区，只收紧图钉的视觉底色，与其余窗口按钮区分层级。
                    tFill = {cx - tScale(12), cy - tScale(12), cx + tScale(12), cy + tScale(12)};
                }
                else
                {
                    InflateRect(&tFill, -tScale(4), -tScale(4));
                }
                const auto tColor = tButton == CaptionButton::Close ? RGB(196, 43, 28) : theme::kPanelHoverColor;
                const auto tFillBrush = CreateSolidBrush(tColor);
                const auto tOldBrush = SelectObject(hDc, tFillBrush);
                const auto tOldPen = SelectObject(hDc, GetStockObject(NULL_PEN));
                const int nCorner = tScale(tButton == CaptionButton::Pin ? 6 : 7);
                RoundRect(hDc, tFill.left, tFill.top, tFill.right, tFill.bottom, nCorner, nCorner);
                SelectObject(hDc, tOldPen);
                SelectObject(hDc, tOldBrush);
                DeleteObject(tFillBrush);
            }
            const auto tColor = !IsWindowEnabled(tWindow)                              ? theme::kMutedTextColor
                                : tButton == CaptionButton::Close && bHot              ? RGB(255, 255, 255)
                                : tButton == CaptionButton::Pin && !bHot && !bSelected ? theme::kMutedTextColor
                                                                                       : theme::kTextColor;
            const auto tPen = CreatePen(PS_SOLID, std::max(1, tScale(1)), tColor);
            const auto tOldPen = SelectObject(hDc, tPen);
            const auto tOldBrush = SelectObject(hDc, GetStockObject(NULL_BRUSH));
            const auto tLine = [&](int nX1, int nY1, int nX2, int nY2)
            {
                MoveToEx(hDc, cx + tScale(nX1), cy + tScale(nY1), nullptr);
                LineTo(hDc, cx + tScale(nX2), cy + tScale(nY2));
            };
            if (tButton == CaptionButton::Pin)
            {
                // E款「向上置顶」：顶线加向上箭头，置顶时实心箭头，不使用彩色底框。
                tLine(-7, -8, 7, -8);
                tLine(0, 8, 0, -3);
                if (bSelected)
                {
                    const POINT tArrow[]{
                        {cx, cy - tScale(3)}, {cx - tScale(4), cy + tScale(1)}, {cx + tScale(4), cy + tScale(1)}};
                    const auto tFill = CreateSolidBrush(tColor);
                    const auto tPrevious = SelectObject(hDc, tFill);
                    Polygon(hDc, tArrow, static_cast<int>(std::size(tArrow)));
                    SelectObject(hDc, tPrevious);
                    DeleteObject(tFill);
                }
                else
                {
                    tLine(-4, 1, 0, -3);
                    tLine(0, -3, 4, 1);
                }
            }
            else if (tButton == CaptionButton::Minimize)
            {
                tLine(-5, 0, 6, 0);
            }
            else if (tButton == CaptionButton::Maximize)
            {
                if (IsZoomed(tWindow))
                {
                    Rectangle(hDc, cx - tScale(3), cy - tScale(5), cx + tScale(6), cy + tScale(4));
                    const auto tBackground = CreateSolidBrush(bHot ? theme::kPanelHoverColor : theme::kPanelColor);
                    const auto tPrevious = SelectObject(hDc, tBackground);
                    Rectangle(hDc, cx - tScale(6), cy - tScale(2), cx + tScale(3), cy + tScale(7));
                    SelectObject(hDc, tPrevious);
                    DeleteObject(tBackground);
                }
                else
                {
                    Rectangle(hDc, cx - tScale(5), cy - tScale(5), cx + tScale(6), cy + tScale(6));
                }
            }
            else
            {
                tLine(-5, -5, 6, 6);
                tLine(5, -5, -6, 6);
            }
            SelectObject(hDc, tOldBrush);
            SelectObject(hDc, tOldPen);
            DeleteObject(tPen);
        }
        RestoreDC(hDc, tSaved);
    }
    void CancelCaptionPress(Host &tHost, bool bReleaseCapture) noexcept
    {
        if (std::exchange(tHost.m_tPressed, CaptionButton::None) == CaptionButton::None)
        {
            return;
        }
        if (bReleaseCapture && GetCapture() == tHost.m_hWindow)
        {
            ReleaseCapture();
        }
        InvalidateCaption(tHost.m_hWindow);
    }
    void HoverCaption(Host &tHost, POINT tPoint, bool bNonclient) noexcept
    {
        const auto tHovered = ButtonAt(tHost.m_hWindow, tPoint);
        if (std::exchange(tHost.m_tHovered, tHovered) != tHovered)
        {
            InvalidateCaption(tHost.m_hWindow);
        }
        TRACKMOUSEEVENT tTrack{sizeof(tTrack), TME_LEAVE | (bNonclient ? TME_NONCLIENT : 0U), tHost.m_hWindow, 0};
        TrackMouseEvent(&tTrack);
    }
    void BeginCaptionPress(Host &tHost, CaptionButton tButton) noexcept
    {
        if (tButton == CaptionButton::None || !m_bEnabled || m_tStopping || !IsWindowEnabled(tHost.m_hWindow))
        {
            return;
        }
        tHost.m_tPendingDock.reset();
        tHost.m_bCaptionPending = false;
        tHost.m_tCancelled = true;
        ++tHost.m_nGesture;
        ClearHint();
        tHost.m_tHovered = tHost.m_tPressed = tButton;
        SetCapture(tHost.m_hWindow);
        if (GetCapture() != tHost.m_hWindow)
        {
            tHost.m_tPressed = CaptionButton::None;
        }
        InvalidateCaption(tHost.m_hWindow);
    }
    void EndCaptionPress(Host &tHost, POINT tPoint) noexcept
    {
        const auto tButton = tHost.m_tPressed;
        const bool bActivate = tButton != CaptionButton::None && tButton == ButtonAt(tHost.m_hWindow, tPoint) &&
                               m_bEnabled && !m_tStopping && IsWindowEnabled(tHost.m_hWindow);
        CancelCaptionPress(tHost, true);
        if (!bActivate)
        {
            return;
        }
        switch (tButton)
        {
        case CaptionButton::Pin:
            TogglePin(tHost);
            break;
        case CaptionButton::Minimize:
            ShowWindow(tHost.m_hWindow, SW_MINIMIZE);
            break;
        case CaptionButton::Maximize:
            ShowWindow(tHost.m_hWindow, IsZoomed(tHost.m_hWindow) ? SW_RESTORE : SW_MAXIMIZE);
            break;
        case CaptionButton::Close:
            PostMessageW(tHost.m_hWindow, WM_CLOSE, 0, 0);
            break;
        default:
            break;
        }
    }
    Host *CreateHost(TerminalTab &tTab, POINT tPoint)
    {
#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
        if (m_nFailedWindows != 0)
        {
            --m_nFailedWindows;
            return nullptr;
        }
#endif
        if (!Infrastructure())
        {
            return nullptr;
        }
        auto tHost = std::make_unique<Host>();
        tHost->m_pOwner = this;
        tHost->m_tId = AllocateId(tNextHostId);
        tHost->m_tTab = tTab.id;
        auto *pRaw = tHost.get();
        const auto tId = tHost->m_tId;
        m_arHosts.emplace(tId, std::move(tHost));
        RECT tSource{};
        GetClientRect(tTab.control->hwnd(), &tSource);
        pRaw->m_hWindow = CreateWindowExW(WS_EX_APPWINDOW,
                                          chKHostClass,
                                          L"终端",
                                          nKHostStyle,
                                          tPoint.x - 32,
                                          tPoint.y - 12,
                                          std::max(200L, tSource.right),
                                          std::max(120L, tSource.bottom),
                                          nullptr,
                                          nullptr,
                                          GetModuleHandleW(nullptr),
                                          pRaw);
        if (!pRaw->m_hWindow)
        {
            m_arHosts.erase(tId);
            ReleaseInfrastructure();
            return nullptr;
        }
        detail::EnableDarkTitleBar(pRaw->m_hWindow);
        RefreshCaptionFont(*pRaw);
        if (const auto tMenu = GetSystemMenu(pRaw->m_hWindow, FALSE))
        {
            AppendMenuW(tMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(tMenu, MF_STRING, nKPinSystemCommand, L"窗口置顶(&T)");
        }
        const auto tSourceDpi = detail::WindowDpi(tTab.control->hwnd());
        const auto tTargetDpi = detail::WindowDpi(pRaw->m_hWindow);
        const auto tFrame = FrameForClient(
            pRaw->m_hWindow,
            std::max(detail::ScaleForDpi(480, tTargetDpi), MulDiv(std::max(1L, tSource.right), tTargetDpi, tSourceDpi)),
            std::max(detail::ScaleForDpi(300, tTargetDpi),
                     MulDiv(std::max(1L, tSource.bottom), tTargetDpi, tSourceDpi)));
        const auto tWork = WorkArea(tPoint);
        const auto tWidth = std::min(tFrame.right - tFrame.left, tWork.right - tWork.left);
        const auto tHeight = std::min(tFrame.bottom - tFrame.top, tWork.bottom - tWork.top);
        SetWindowPos(pRaw->m_hWindow,
                     nullptr,
                     std::clamp(tPoint.x - 32, tWork.left, tWork.right - tWidth),
                     std::clamp(tPoint.y - 12, tWork.top, tWork.bottom - tHeight),
                     tWidth,
                     tHeight,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        SetTitle(*pRaw);
        return pRaw;
    }
    bool PrepareDock(Host &tHost, POINT tPoint)
    {
        auto *pTab = Tab(tHost.m_tTab);
        TerminalTabPlacement tPlacement;
        if (!pTab || pTab->host_id != tHost.m_tId || pTab->moving || pTab->closing ||
            !DropAt(tPoint, tPlacement, tHost.m_tId))
        {
            return false;
        }
        tHost.m_tPendingDock = DockRequest{pTab->id, pTab->generation, tHost.m_nGesture, tPoint, tPlacement};
        return true;
    }
    bool PostDock(Host &tHost)
    {
        if (!tHost.m_tPendingDock)
        {
            return false;
        }
        if (!PostMessageW(m_tDispatchWindow, nKDockMessage, static_cast<WPARAM>(tHost.m_tId), 0))
        {
            tHost.m_tPendingDock.reset();
            return false;
        }
        return true;
    }
    static LRESULT CALLBACK DispatchProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        auto *pSelf = reinterpret_cast<Impl *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            pSelf = static_cast<Impl *>(reinterpret_cast<CREATESTRUCTW *>(nLparam)->lpCreateParams);
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
        }
        if (pSelf && nMessage == nKDockMessage)
        {
            auto *pHost = pSelf->HostFor(static_cast<TerminalHostId>(nWparam));
            if (!pHost || !pHost->m_tPendingDock)
            {
                return 0;
            }
            const auto tRequest = std::exchange(pHost->m_tPendingDock, std::nullopt).value();
            auto *pTab = pSelf->Tab(tRequest.m_tTab);
            TerminalTabPlacement tCurrent;
            if (pTab && pTab->host_id == pHost->m_tId && pTab->generation == tRequest.m_nTabGeneration &&
                pHost->m_nGesture == tRequest.m_tGesture && !pHost->m_bInMove && !pHost->m_tCancelled &&
                IsWindowEnabled(pHost->m_hWindow) && !IsZoomed(pHost->m_hWindow) && !IsIconic(pHost->m_hWindow) &&
                pSelf->DropAt(tRequest.m_tPoint, tCurrent, pHost->m_tId) &&
                tCurrent.group == tRequest.m_tPlacement.group)
            {
                auto tStable = tRequest.m_tPlacement;
                if (tStable.before_tab_id != 0)
                {
                    const auto tTarget = pSelf->m_pMainPage->PlacementForTab(tStable.before_tab_id);
                    if (!tTarget || tTarget->group != tStable.group)
                    {
                        return 0;
                    }
                    tStable.index = tTarget->index;
                }
                else
                {
                    tStable.index = pSelf->m_pMainPage->pane_count();
                }
                pSelf->m_tApi.AttachTab(tRequest.m_tTab, tStable);
            }
            return 0;
        }
        if (nMessage == WM_NCDESTROY)
        {
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
    static LRESULT CALLBACK HostProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        auto *pHost = reinterpret_cast<Host *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            pHost = static_cast<Host *>(reinterpret_cast<CREATESTRUCTW *>(nLparam)->lpCreateParams);
            pHost->m_hWindow = hWindow;
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pHost));
        }
        if (!pHost)
        {
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }
        auto &tSelf = *pHost->m_pOwner;
        try
        {
            switch (nMessage)
            {
            case WM_NCCALCSIZE:
            {
                // 标题及按钮统一在客户区绘制，不再预留原生图标或额外一圈系统外框。
                auto *pBounds = nWparam ? &reinterpret_cast<NCCALCSIZE_PARAMS *>(nLparam)->rgrc[0]
                                        : reinterpret_cast<RECT *>(nLparam);
                if (pBounds && IsZoomed(hWindow))
                {
                    MONITORINFO tMonitor{sizeof(tMonitor)};
                    // 最大化外框可能越过相邻屏幕几像素，不能用左上角点误选另一台显示器。
                    if (GetMonitorInfoW(MonitorFromRect(pBounds, MONITOR_DEFAULTTONEAREST), &tMonitor))
                    {
                        pBounds->left = std::max(pBounds->left, tMonitor.rcWork.left);
                        pBounds->top = std::max(pBounds->top, tMonitor.rcWork.top);
                        pBounds->right = std::min(pBounds->right, tMonitor.rcWork.right);
                        pBounds->bottom = std::min(pBounds->bottom, tMonitor.rcWork.bottom);
                    }
                }
                return 0;
            }
            case WM_NCHITTEST:
                return HitTest(hWindow, {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            case WM_NCACTIVATE:
                InvalidateCaption(hWindow);
                if (!IsIconic(hWindow))
                {
                    return DefWindowProcW(hWindow, nMessage, nWparam, -1);
                }
                break;
            case WM_NCPAINT:
                if (!IsIconic(hWindow))
                {
                    return 0;
                }
                break;
            case WM_SETTEXT:
            {
                const auto tResult = DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
                InvalidateCaption(hWindow);
                return tResult;
            }
            case WM_GETMINMAXINFO:
            {
                auto *pLimits = reinterpret_cast<MINMAXINFO *>(nLparam);
                const auto tDpi = detail::WindowDpi(hWindow);
                const auto tMinimum =
                    FrameForClient(hWindow, detail::ScaleForDpi(480, tDpi), detail::ScaleForDpi(300, tDpi));
                RECT tBounds{};
                GetWindowRect(hWindow, &tBounds);
                const auto tWork = WorkArea({tBounds.left, tBounds.top});
                pLimits->ptMinTrackSize.x = std::min(tMinimum.right - tMinimum.left, tWork.right - tWork.left);
                pLimits->ptMinTrackSize.y = std::min(tMinimum.bottom - tMinimum.top, tWork.bottom - tWork.top);
                return 0;
            }
            case WM_CLOSE:
                if (auto *pTab = tSelf.Tab(pHost->m_tTab);
                    tSelf.m_bEnabled && !tSelf.m_tStopping && pTab && pTab->host_id == pHost->m_tId)
                {
                    tSelf.m_tApi.CloseTab(pHost->m_tTab);
                }
                return 0;
            case WM_SIZE:
                if (nWparam == SIZE_MAXIMIZED || nWparam == SIZE_MINIMIZED)
                {
                    pHost->m_tCancelled = true;
                    pHost->m_tPendingDock.reset();
                    ++pHost->m_nGesture;
                }
                if (nWparam != SIZE_MINIMIZED)
                {
                    tSelf.Layout(*pHost);
                }
                InvalidateCaption(hWindow);
                return 0;
            case WM_DPICHANGED:
            {
                auto *pTab = tSelf.Tab(pHost->m_tTab);
                THostMoveScope tMoving(pTab && pTab->control ? pTab->control.get() : nullptr);
                const auto &tSuggested = *reinterpret_cast<const RECT *>(nLparam);
                SetWindowPos(hWindow,
                             nullptr,
                             tSuggested.left,
                             tSuggested.top,
                             tSuggested.right - tSuggested.left,
                             tSuggested.bottom - tSuggested.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                if (pTab)
                {
                    tSelf.SelectorFont(*pHost, *pTab);
                    tSelf.Layout(*pHost);
                }
                RefreshCaptionFont(*pHost);
                InvalidateCaption(hWindow);
                return 0;
            }
            case WM_SETFOCUS:
                if (auto *pTab = tSelf.Tab(pHost->m_tTab); pTab && !pTab->moving && !pTab->closing)
                {
                    SetFocus(pTab->control->hwnd());
                }
                return 0;
            case WM_ENABLE:
                if (!nWparam)
                {
                    tSelf.CancelCaptionPress(*pHost, true);
                }
                if (nWparam && !tSelf.m_bEnabled)
                {
                    pHost->m_bRestoreEnabled = true; // modal结束的恢复意图延迟到全局取消后生效。
                    EnableWindow(hWindow, FALSE);
                }
                InvalidateCaption(hWindow);
                return 0;
            case WM_LBUTTONDOWN:
                tSelf.BeginCaptionPress(*pHost, ButtonAt(hWindow, {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}));
                return 0;
            case WM_LBUTTONUP:
                tSelf.EndCaptionPress(*pHost, {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
                return 0;
            case WM_NCLBUTTONUP:
            {
                POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
                ScreenToClient(hWindow, &tPoint);
                if (pHost->m_tPressed != CaptionButton::None)
                {
                    tSelf.EndCaptionPress(*pHost, tPoint);
                    return 0;
                }
                break;
            }
            case WM_MOUSEMOVE:
                tSelf.HoverCaption(*pHost, {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)}, false);
                return 0;
            case WM_NCMOUSEMOVE:
            {
                POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
                ScreenToClient(hWindow, &tPoint);
                tSelf.HoverCaption(*pHost, tPoint, true);
                break; // 最大化区保留系统非客户区悬停处理（Win11 Snap）。
            }
            case WM_MOUSELEAVE:
            case WM_NCMOUSELEAVE:
                if (std::exchange(pHost->m_tHovered, CaptionButton::None) != CaptionButton::None)
                {
                    InvalidateCaption(hWindow);
                }
                return 0;
            case WM_CAPTURECHANGED:
                tSelf.CancelCaptionPress(*pHost, false);
                return 0;
            case WM_KEYDOWN:
                if (nWparam == VK_ESCAPE && pHost->m_tPressed != CaptionButton::None)
                {
                    tSelf.CancelCaptionPress(*pHost, true);
                    return 0;
                }
                break;
            case WM_COMMAND:
                if (auto *pTab = tSelf.Tab(pHost->m_tTab); pTab && !pTab->moving && !pTab->closing &&
                                                           HIWORD(nWparam) == CBN_SELCHANGE &&
                                                           reinterpret_cast<HWND>(nLparam) == pTab->encoding_selector)
                {
                    const auto tSelected = SendMessageW(pTab->encoding_selector, CB_GETCURSEL, 0, 0);
                    if (pTab->encoding_selectable && (tSelected == 0 || tSelected == 1))
                    {
                        pTab->control->SetTransportEncoding(tSelected == 0 ? terminal::TerminalEncoding::Utf8
                                                                           : terminal::TerminalEncoding::Gb18030);
                    }
                    SetFocus(pTab->control->hwnd());
                }
                return 0;
            case WM_NCLBUTTONDOWN:
            {
                if (nWparam == HTMAXBUTTON)
                {
                    tSelf.BeginCaptionPress(*pHost, CaptionButton::Maximize);
                    return 0;
                }
                const auto tId = pHost->m_tId;
                pHost->m_tPendingDock.reset();
                ++pHost->m_nGesture;
                const bool bObserve = nWparam == HTCAPTION && tSelf.m_bEnabled && tSelf.BeginGestureHook();
                pHost->m_bCaptionPending = bObserve;
                const auto tResult = DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
                // 这里已退出最外层原生move loop。退出通知内只保存candidate，不能pump时销毁源窗。
                if (bObserve)
                {
                    tSelf.EndGestureHook();
                }
                if (auto *pCurrent = tSelf.HostFor(tId))
                {
                    pCurrent->m_bCaptionPending = false;
                    if (pCurrent->m_tPendingDock && !pCurrent->m_bInMove && !pCurrent->m_tCancelled)
                    {
                        tSelf.PostDock(*pCurrent);
                    }
                }
                return tResult;
            }
            case WM_NCLBUTTONDBLCLK:
                if (nWparam == HTMAXBUTTON)
                {
                    return 0; // 首次按下已处理，不能双击额外执行一次原生按钮动作。
                }
                pHost->m_bCaptionPending = false;
                pHost->m_tCancelled = true;
                pHost->m_tPendingDock.reset();
                ++pHost->m_nGesture;
                break;
            case WM_SYSCOMMAND:
                if ((nWparam & 0xfff0) == nKPinSystemCommand)
                {
                    pHost->m_tPendingDock.reset();
                    pHost->m_bCaptionPending = false;
                    pHost->m_tCancelled = true;
                    ++pHost->m_nGesture;
                    tSelf.ClearHint();
                    tSelf.TogglePin(*pHost);
                    return 0;
                }
                if ((nWparam & 0xfff0) != SC_MOVE || !pHost->m_bCaptionPending)
                {
                    pHost->m_bCaptionPending = false;
                    pHost->m_tCancelled = true;
                    pHost->m_tPendingDock.reset();
                    ++pHost->m_nGesture;
                    tSelf.ClearHint();
                }
                break;
            case WM_ENTERSIZEMOVE:
                ++pHost->m_nGesture;
                pHost->m_bInMove = true;
                pHost->m_bCaptionGesture = pHost->m_bCaptionPending && !IsZoomed(hWindow);
                pHost->m_tCancelled = false;
                pHost->m_tReleased = pHost->m_bMoved = false;
                pHost->m_tPendingDock.reset();
                GetWindowRect(hWindow, &pHost->m_tInitialRect);
                tSelf.m_tMovingHost = pHost->m_tId;
                break;
            case WM_MOVING:
                if (pHost->m_bCaptionGesture && nLparam)
                {
                    const auto &tNext = *reinterpret_cast<RECT *>(nLparam);
                    pHost->m_bMoved |=
                        tNext.left != pHost->m_tInitialRect.left || tNext.top != pHost->m_tInitialRect.top;
                }
                break;
            case WM_SIZING:
            case WM_CANCELMODE:
                tSelf.CancelCaptionPress(*pHost, true);
                pHost->m_tCancelled = true;
                tSelf.ClearHint();
                break;
            case WM_EXITSIZEMOVE:
            {
                const bool bAccepted = pHost->m_bInMove && pHost->m_bCaptionGesture && pHost->m_bMoved &&
                                       !pHost->m_tCancelled && !IsZoomed(hWindow) && !IsIconic(hWindow) &&
                                       (pHost->m_tReleased || !(GetAsyncKeyState(VK_LBUTTON) & 0x8000));
                pHost->m_bInMove = false;
                pHost->m_bCaptionPending = false;
                tSelf.m_tMovingHost = 0;
                tSelf.ClearHint();
                POINT tPoint{};
                if (bAccepted && GetCursorPos(&tPoint))
                {
                    tSelf.PrepareDock(*pHost, tPoint); // 此处不post；最外层DefWindowProc返回后才投递。
                }
                break;
            }
            case WM_THEMECHANGED:
                detail::EnableDarkTitleBar(hWindow);
                RefreshCaptionFont(*pHost);
                if (auto *pTab = tSelf.Tab(pHost->m_tTab))
                {
                    pTab->control->ApplyTheme();
                    SendMessageW(pTab->encoding_selector, WM_THEMECHANGED, 0, 0);
                }
                InvalidateRect(hWindow, nullptr, FALSE);
                return 0;
            case WM_STYLECHANGED:
                if (nWparam == GWL_EXSTYLE)
                {
                    CheckMenuItem(GetSystemMenu(hWindow, FALSE),
                                  nKPinSystemCommand,
                                  MF_BYCOMMAND | (Pinned(hWindow) ? MF_CHECKED : MF_UNCHECKED));
                    InvalidateCaption(hWindow);
                }
                break;
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT:
            {
                PAINTSTRUCT tPaint{};
                const auto tDc = BeginPaint(hWindow, &tPaint);
                RECT tBounds{};
                GetClientRect(hWindow, &tBounds);
                const auto tBrush = CreateSolidBrush(theme::TerminalBackgroundColor());
                FillRect(tDc, &tBounds, tBrush);
                DeleteObject(tBrush);
                DrawCaption(*pHost, tDc);
                EndPaint(hWindow, &tPaint);
                return 0;
            }
            case WM_PRINTCLIENT:
                DrawCaption(*pHost, reinterpret_cast<HDC>(nWparam));
                return 0;
            case WM_NCDESTROY:
                if (tSelf.m_tMovingHost == pHost->m_tId)
                {
                    tSelf.m_tMovingHost = 0;
                }
                pHost->m_hWindow = nullptr;
                SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
                break;
            }
        }
        catch (...)
        {
            core::LogWarn(L"SLink: terminal host UI update deferred.\n");
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
};

TerminalWorkspace::TerminalWorkspace() : m_pImpl(std::make_unique<Impl>(*this))
{
}
TerminalWorkspace::~TerminalWorkspace()
{
    ShutdownViews();
}
void TerminalWorkspace::SetMainPage(TerminalPage *pPage) noexcept
{
    m_pImpl->m_pMainPage = pPage;
}
void TerminalWorkspace::SetMainWindow(HWND hWindow) noexcept
{
    m_pImpl->m_hMainWindow = hWindow;
}
void TerminalWorkspace::SetCreatedCallback(TabCallback tCallback)
{
    m_pImpl->m_tCreated = std::move(tCallback);
}
void TerminalWorkspace::SetClosingCallback(TabCallback tCallback)
{
    m_pImpl->m_tClosing = std::move(tCallback);
}
void TerminalWorkspace::SetErrorCallback(ErrorCallback tCallback)
{
    m_pImpl->m_tError = std::move(tCallback);
}
TerminalHostId TerminalWorkspace::main_host_id() const noexcept
{
    return m_pImpl->m_tMainHost;
}
TerminalTab *TerminalWorkspace::FindTab(TerminalTabId tId) noexcept
{
    return m_pImpl->Tab(tId);
}
const TerminalTab *TerminalWorkspace::FindTab(TerminalTabId tId) const noexcept
{
    return m_pImpl->Tab(tId);
}
TerminalTabId TerminalWorkspace::TabIdFor(const TerminalControl &tControl) const noexcept
{
    for (const auto &[id, tab] : m_pImpl->m_arTabs)
    {
        if (tab->control.get() == &tControl)
        {
            return id;
        }
    }
    return 0;
}
HWND TerminalWorkspace::OwnerFor(TerminalTabId tId) const noexcept
{
    const auto *pTab = m_pImpl->Tab(tId);
    if (!pTab)
    {
        return nullptr;
    }
    if (pTab->host_id == m_pImpl->m_tMainHost)
    {
        return m_pImpl->MainOwner();
    }
    const auto *pHost = m_pImpl->HostFor(pTab->host_id);
    return pHost && IsWindow(pHost->m_hWindow) ? pHost->m_hWindow : nullptr;
}
HWND TerminalWorkspace::OwnerFor(const TerminalControl &tControl) const noexcept
{
    return OwnerFor(TabIdFor(tControl));
}
TerminalTabId TerminalWorkspace::AddTab(TerminalTab &&tTab, TerminalPage &tPage)
{
    if (!m_pImpl->OnUiThread() || m_pImpl->m_tStopping || !tTab.control || !IsWindow(tTab.control->hwnd()) ||
        (m_pImpl->m_pMainPage && m_pImpl->m_pMainPage != &tPage))
    {
        throw std::invalid_argument("Terminal tab owner is unavailable");
    }
    if (!m_pImpl->m_pMainPage)
    {
        m_pImpl->m_pMainPage = &tPage;
    }
    const auto tId = AllocateId(nNextTabId);
    const auto [slot, inserted] = m_pImpl->m_arTabs.try_emplace(tId);
    try
    {
        slot->second = std::make_unique<TerminalTab>(std::move(tTab));
    }
    catch (...)
    {
        m_pImpl->m_arTabs.erase(slot);
        throw;
    }
    slot->second->id = tId;
    slot->second->host_id = m_pImpl->m_tMainHost;
    RebalanceScrollback();
    return tId;
}
void TerminalWorkspace::NotifyCreated(TerminalTabId tId) noexcept
{
    auto *pTab = m_pImpl->Tab(tId);
    if (pTab && m_pImpl->m_tCreated)
    {
        try
        {
            m_pImpl->m_tCreated(tId, *pTab->control);
        }
        catch (...)
        {
            m_pImpl->Report(L"终端已创建，但初始化通知未能完成。");
        }
    }
}
void TerminalWorkspace::RebalanceScrollback()
{
    if (m_pImpl->m_arTabs.empty())
    {
        return;
    }
    const auto tLimit = kMaximumTotalScrollbackBytes / m_pImpl->m_arTabs.size();
    for (auto &[id, tab] : m_pImpl->m_arTabs)
    {
        (void)id;
        try
        {
            tab->control->SetScrollbackByteLimit(tLimit);
        }
        catch (...)
        {
            core::LogWarn(L"SLink: terminal scrollback budget update deferred.\n");
        }
    }
}

bool TerminalWorkspace::CloseTab(TerminalTabId tId)
{
    auto *pTab = m_pImpl->Tab(tId);
    if (!m_pImpl->OnUiThread() || !m_pImpl->m_bEnabled || m_pImpl->m_tStopping || !pTab || pTab->moving ||
        pTab->closing)
    {
        return false;
    }
    pTab->closing = true;
    const auto tHostId = pTab->host_id;
    try
    {
        if (tHostId == m_pImpl->m_tMainHost && m_pImpl->m_pMainPage && !m_pImpl->m_pMainPage->PrepareTabMove(tId))
        {
            pTab->closing = false;
            return false;
        }
        if (m_pImpl->m_tClosing)
        {
            m_pImpl->m_tClosing(tId, *pTab->control); // 原控件仍活着，先停止并join它自己的会话。
        }
    }
    catch (...)
    {
        pTab->closing = false;
        m_pImpl->Report(L"无法关闭此终端，连接和现有内容已保留。", OwnerFor(tId));
        return false;
    }
    if (tHostId == m_pImpl->m_tMainHost && m_pImpl->m_pMainPage)
    {
        (void)m_pImpl->m_pMainPage->ExtractTabSlot(tId);
    }
    m_pImpl->m_arTabs.erase(tId);
    if (tHostId != m_pImpl->m_tMainHost)
    {
        m_pImpl->m_arHosts.erase(tHostId); // 先销毁控件，再销毁其原生父窗。
    }
    m_pImpl->RetireEmptyHosts();
    m_pImpl->ReleaseInfrastructure();
    RebalanceScrollback();
    if (tHostId == m_pImpl->m_tMainHost && m_pImpl->m_pMainPage)
    {
        try
        {
            m_pImpl->m_pMainPage->RefreshTabs();
        }
        catch (...)
        {
            InvalidateRect(m_pImpl->m_pMainPage->hwnd(), nullptr, FALSE);
        }
    }
    return true;
}

bool TerminalWorkspace::DetachTab(TerminalTabId tId, POINT tScreenPoint)
{
    auto *pTab = m_pImpl->Tab(tId);
    if (!m_pImpl->OnUiThread() || !m_pImpl->m_bEnabled || m_pImpl->m_tStopping || !pTab || pTab->moving ||
        pTab->closing || !pTab->assigned || pTab->host_id != m_pImpl->m_tMainHost || !m_pImpl->m_pMainPage)
    {
        return false;
    }
    const auto tOldFocus = GetFocus();
    const auto tOldParent = GetParent(pTab->control->hwnd());
    const auto tOldSelectorParent = GetParent(pTab->encoding_selector);
    Impl::Host *pHost{};
    std::optional<TerminalTabPlacement> tOriginal;
    bool bBegun{};
    pTab->moving = true;
    ++pTab->generation;
    try
    {
        pHost = m_pImpl->CreateHost(*pTab, tScreenPoint);
        if (!pHost || !m_pImpl->m_pMainPage->PrepareTabMove(tId))
        {
            throw std::runtime_error("Cannot create terminal host");
        }
        CloseSelectorPopup(*pTab);
        tOriginal = m_pImpl->m_pMainPage->ExtractTabSlot(tId);
        if (!tOriginal)
        {
            throw std::runtime_error("Terminal tab changed during detach");
        }
        pTab->control->BeginHostMove();
        bBegun = true;
        m_pImpl->BeginParentSteps();
        if (!m_pImpl->ParentStep(pTab->control->hwnd(), pHost->m_hWindow) ||
            (pTab->encoding_selector && !m_pImpl->ParentStep(pTab->encoding_selector, pHost->m_hWindow)))
        {
            throw std::runtime_error("Cannot reparent terminal controls");
        }
        pTab->host_id = pHost->m_tId;
        m_pImpl->SelectorFont(*pHost, *pTab);
        m_pImpl->Layout(*pHost);
        pTab->control->Show(true);
        pTab->control->EndHostMove(false);
        bBegun = false;
        pTab->moving = false;
        ShowWindow(pHost->m_hWindow, SW_SHOWNORMAL);
        SetForegroundWindow(pHost->m_hWindow);
        SetFocus(pTab->control->hwnd());
        try
        {
            m_pImpl->m_pMainPage->RefreshTabs();
        }
        catch (...)
        {
            InvalidateRect(m_pImpl->m_pMainPage->hwnd(), nullptr, FALSE);
        }
        return true;
    }
    catch (...)
    {
        const bool bRestoredControl =
            GetParent(pTab->control->hwnd()) == tOldParent || Reparent(pTab->control->hwnd(), tOldParent);
        const bool bRestoredSelector = !pTab->encoding_selector ||
                                       GetParent(pTab->encoding_selector) == tOldSelectorParent ||
                                       Reparent(pTab->encoding_selector, tOldSelectorParent);
        const bool bRestored = bRestoredControl && bRestoredSelector;
        bool bRecoveredDetached{};
        if (!bRestored && pHost && IsWindow(pHost->m_hWindow))
        {
            // 系统若连逆向SetParent也拒绝，尽量把两个控件收拢到仍有效的目标宿主。
            // 不得把实际仍在浮窗中的终端谎报为main，再隐藏/销毁它的父窗口。
            Reparent(pTab->control->hwnd(), pHost->m_hWindow);
            if (pTab->encoding_selector)
            {
                Reparent(pTab->encoding_selector, pHost->m_hWindow);
            }
            bRecoveredDetached = GetParent(pTab->control->hwnd()) == pHost->m_hWindow;
        }
        pTab->host_id = bRecoveredDetached ? pHost->m_tId : m_pImpl->m_tMainHost;
        if (!bRecoveredDetached && tOriginal)
        {
            (void)m_pImpl->m_pMainPage->InsertTabSlot(tId, *tOriginal);
        }
        if (bRecoveredDetached)
        {
            try
            {
                m_pImpl->SelectorFont(*pHost, *pTab);
                m_pImpl->Layout(*pHost);
                pTab->control->Show(true);
            }
            catch (...)
            {
            }
            if (pTab->encoding_selector && GetParent(pTab->encoding_selector) != pHost->m_hWindow)
            {
                ShowWindow(pTab->encoding_selector, SW_HIDE);
            }
        }
        if (bBegun)
        {
            pTab->control->EndHostMove(false);
        }
        pTab->moving = false;
        if (bRecoveredDetached)
        {
            ShowWindow(pHost->m_hWindow, SW_SHOWNORMAL);
        }
        // 只有确定没有存活child仍依赖该父窗才回收；主控件恢复源页但selector仍在旧父窗
        // 的极端情况，也会保留父窗至该Tab关闭，避免销毁尚由Tab唯一拥有的HWND。
        m_pImpl->RetireEmptyHosts();
        m_pImpl->ReleaseInfrastructure();
        try
        {
            m_pImpl->m_pMainPage->RefreshTabs();
        }
        catch (...)
        {
        }
        if (bRecoveredDetached)
        {
            SetFocus(pTab->control->hwnd());
        }
        else if (IsWindow(tOldFocus))
        {
            SetFocus(tOldFocus);
        }
        m_pImpl->Report(bRecoveredDetached ? L"原窗口恢复受到系统限制，连接已保留在可用的独立终端中。"
                                           : L"无法创建独立终端窗口，原连接和标签已保留。",
                        bRecoveredDetached ? pHost->m_hWindow : m_pImpl->MainOwner());
        return false;
    }
}

bool TerminalWorkspace::AttachTab(TerminalTabId tId, const TerminalTabPlacement &tPlacement)
{
    auto *pTab = m_pImpl->Tab(tId);
    if (!m_pImpl->OnUiThread() || !m_pImpl->m_bEnabled || m_pImpl->m_tStopping || !pTab || pTab->moving ||
        pTab->closing || pTab->host_id == m_pImpl->m_tMainHost || !m_pImpl->m_pMainPage)
    {
        return false;
    }
    auto *pHost = m_pImpl->HostFor(pTab->host_id);
    if (!pHost || !IsWindow(pHost->m_hWindow) || !IsWindowEnabled(pHost->m_hWindow))
    {
        return false;
    }
    const auto tOldFocus = GetFocus();
    const auto tHostId = pHost->m_tId;
    bool begun{}, inserted{};
    pTab->moving = true;
    ++pTab->generation;
    pHost->m_tPendingDock.reset();
    try
    {
        if (!m_pImpl->m_pMainPage->PrepareTabInsert())
        {
            throw std::runtime_error("Cannot prepare main terminal tab");
        }
        CloseSelectorPopup(*pTab);
        pTab->control->BeginHostMove();
        begun = true;
        m_pImpl->BeginParentSteps();
        if (!m_pImpl->ParentStep(pTab->control->hwnd(), m_pImpl->m_pMainPage->hwnd()) ||
            (pTab->encoding_selector && !m_pImpl->ParentStep(pTab->encoding_selector, m_pImpl->m_pMainPage->hwnd())))
        {
            throw std::runtime_error("Cannot restore terminal controls");
        }
        if (!m_pImpl->m_pMainPage->InsertTabSlot(tId, tPlacement))
        {
            throw std::runtime_error("Cannot insert main terminal tab");
        }
        inserted = true;
        pTab->host_id = m_pImpl->m_tMainHost;
    }
    catch (...)
    {
        if (inserted)
        {
            (void)m_pImpl->m_pMainPage->ExtractTabSlot(tId);
        }
        const bool bRestoredControl =
            GetParent(pTab->control->hwnd()) == pHost->m_hWindow || Reparent(pTab->control->hwnd(), pHost->m_hWindow);
        const bool bRestoredSelector = !pTab->encoding_selector ||
                                       GetParent(pTab->encoding_selector) == pHost->m_hWindow ||
                                       Reparent(pTab->encoding_selector, pHost->m_hWindow);
        bool bRecoveredMain{};
        if (!bRestoredControl || !bRestoredSelector)
        {
            Reparent(pTab->control->hwnd(), m_pImpl->m_pMainPage->hwnd());
            if (pTab->encoding_selector)
            {
                Reparent(pTab->encoding_selector, m_pImpl->m_pMainPage->hwnd());
            }
            bRecoveredMain = GetParent(pTab->control->hwnd()) == m_pImpl->m_pMainPage->hwnd() &&
                             m_pImpl->m_pMainPage->InsertTabSlot(tId, tPlacement);
        }
        pTab->host_id = bRecoveredMain ? m_pImpl->m_tMainHost : tHostId;
        if (!bRecoveredMain)
        {
            try
            {
                m_pImpl->SelectorFont(*pHost, *pTab);
                m_pImpl->Layout(*pHost);
                pTab->control->Show(true);
            }
            catch (...)
            {
            }
            if (pTab->encoding_selector && GetParent(pTab->encoding_selector) != pHost->m_hWindow)
            {
                ShowWindow(pTab->encoding_selector, SW_HIDE);
            }
        }
        else if (pTab->encoding_selector && GetParent(pTab->encoding_selector) == pHost->m_hWindow)
        {
            ShowWindow(pHost->m_hWindow, SW_HIDE);
        }
        if (begun)
        {
            pTab->control->EndHostMove(false);
        }
        pTab->moving = false;
        try
        {
            m_pImpl->m_pMainPage->RefreshTabs();
        }
        catch (...)
        {
        }
        if (bRecoveredMain)
        {
            SetFocus(pTab->control->hwnd());
        }
        else if (IsWindow(tOldFocus))
        {
            SetFocus(tOldFocus);
        }
        m_pImpl->RetireEmptyHosts();
        m_pImpl->ReleaseInfrastructure();
        m_pImpl->Report(bRecoveredMain ? L"独立窗口恢复受到系统限制，连接已保留在主窗口标签中。"
                                       : L"无法移回主窗口，独立终端和连接已保留。",
                        bRecoveredMain ? m_pImpl->MainOwner() : OwnerFor(tId));
        return false;
    }
    // Insert+host_id是提交点。此后Surface/提示文字分配失败只延期布局，不能再次提取
    // 目标slot来“回滚”，否则会丢失主页面原来的活动组、比例和滚动位置。
    try
    {
        m_pImpl->m_pMainPage->RefreshTabs();
        m_pImpl->m_pMainPage->RevealTab(tId);
    }
    catch (...)
    {
        RECT tBounds{};
        GetClientRect(m_pImpl->m_pMainPage->hwnd(), &tBounds);
        PostMessageW(m_pImpl->m_pMainPage->hwnd(), WM_SIZE, SIZE_RESTORED, MAKELPARAM(tBounds.right, tBounds.bottom));
        InvalidateRect(m_pImpl->m_pMainPage->hwnd(), nullptr, FALSE);
    }
    pTab->control->EndHostMove(false);
    begun = false;
    pTab->moving = false;
    m_pImpl->m_arHosts.erase(tHostId);
    m_pImpl->ReleaseInfrastructure();
    SetForegroundWindow(m_pImpl->MainOwner());
    SetFocus(pTab->control->hwnd());
    return true;
}

void TerminalWorkspace::UpdateState(TerminalControl &tControl, ViewState tState)
{
    auto *pTab = FindTab(TabIdFor(tControl));
    if (!pTab)
    {
        return;
    }
    pTab->view_state = std::move(tState);
    if (pTab->host_id == m_pImpl->m_tMainHost && m_pImpl->m_pMainPage)
    {
        m_pImpl->m_pMainPage->SetPaneViewState(tControl, pTab->view_state);
    }
    else if (auto *pHost = m_pImpl->HostFor(pTab->host_id))
    {
        m_pImpl->SetTitle(*pHost);
    }
}
void TerminalWorkspace::SetEnabled(bool bEnabled) noexcept
{
    if (m_pImpl->m_bEnabled == bEnabled)
    {
        return;
    }
    m_pImpl->m_bEnabled = bEnabled;
    if (!bEnabled)
    {
        m_pImpl->ClearHint();
    }
    for (auto &[id, host] : m_pImpl->m_arHosts)
    {
        (void)id;
        if (!IsWindow(host->m_hWindow))
        {
            continue;
        }
        if (!bEnabled)
        {
            host->m_bFrozen = true;
            host->m_bRestoreEnabled = IsWindowEnabled(host->m_hWindow) != FALSE;
            // 独立窗没有main owner，退出检查时不能以topmost遮住主窗口的保存/确认弹窗。
            host->m_bRestoreTopmost = Impl::Pinned(host->m_hWindow);
            if (host->m_bRestoreTopmost)
            {
                SetWindowPos(host->m_hWindow, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            EnableWindow(host->m_hWindow, FALSE);
        }
        else if (host->m_bFrozen)
        {
            host->m_bFrozen = false;
            if (std::exchange(host->m_bRestoreTopmost, false))
            {
                SetWindowPos(host->m_hWindow, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            if (host->m_bRestoreEnabled)
            {
                EnableWindow(host->m_hWindow, TRUE);
            }
        }
    }
}
void TerminalWorkspace::ApplyTheme()
{
    for (auto &[id, host] : m_pImpl->m_arHosts)
    {
        (void)id;
        if (host->m_hWindow)
        {
            SendMessageW(host->m_hWindow, WM_THEMECHANGED, 0, 0);
        }
    }
}
bool TerminalWorkspace::HandleMouseWheel(WPARAM nKeysAndDelta, LPARAM nScreenPoint)
{
    if (!m_pImpl->m_bEnabled || m_pImpl->m_tStopping)
    {
        return false;
    }
    const POINT tPoint{GET_X_LPARAM(nScreenPoint), GET_Y_LPARAM(nScreenPoint)};
    const auto tHit = WindowFromPoint(tPoint);
    const auto tActualRoot = GetAncestor(tHit, GA_ROOT);
    for (const auto &[id, host] : m_pImpl->m_arHosts)
    {
        auto *pTab = m_pImpl->Tab(host->m_tTab);
        RECT tBounds{};
        if (tActualRoot == host->m_hWindow && pTab && pTab->host_id == id && !pTab->moving && !pTab->closing &&
            IsWindowVisible(host->m_hWindow) && IsWindowEnabled(host->m_hWindow) && !IsIconic(host->m_hWindow) &&
            (tHit == pTab->control->hwnd() || IsChild(pTab->control->hwnd(), tHit)) &&
            GetWindowRect(pTab->control->hwnd(), &tBounds) && PtInRect(&tBounds, tPoint))
        {
            SendMessageW(pTab->control->hwnd(), WM_MOUSEWHEEL, nKeysAndDelta, nScreenPoint);
            return true;
        }
    }
    return tActualRoot == m_pImpl->MainOwner() && m_pImpl->m_pMainPage &&
           IsWindowVisible(m_pImpl->m_pMainPage->hwnd()) && IsWindowEnabled(m_pImpl->MainOwner()) &&
           m_pImpl->m_pMainPage->HandleMouseWheel(nKeysAndDelta, nScreenPoint);
}
bool TerminalWorkspace::RouteMessage(MSG &tMessage)
{
    if (tMessage.message == WM_MOUSEWHEEL && HandleMouseWheel(tMessage.wParam, tMessage.lParam))
    {
        return true;
    }
    const auto tRoot = GetAncestor(tMessage.hwnd, GA_ROOT);
    Impl::Host *pHost{};
    for (const auto &[id, candidate] : m_pImpl->m_arHosts)
    {
        (void)id;
        if (candidate->m_hWindow == tRoot)
        {
            pHost = candidate.get();
            break;
        }
    }
    if (!pHost)
    {
        return false;
    }
    const bool bSystemInput =
        tMessage.message == WM_SYSKEYDOWN || tMessage.message == WM_SYSKEYUP || tMessage.message == WM_SYSCHAR;
    if (bSystemInput)
    {
        const bool bAlt = (tMessage.lParam & (LPARAM{1} << 29)) != 0 || (GetKeyState(VK_MENU) & 0x8000) != 0;
        const bool bModified = (GetKeyState(VK_CONTROL) & 0x8000) != 0 || (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (bAlt && !bModified)
        {
            // 独立窗口的系统快捷键先于终端编解码/TranslateMessage处理。保留其它Alt组合
            // 和Ctrl+Alt(AltGr)远端输入；SYSCHAR的字符值不能拿VK_F4(恰好为's')比较。
            if ((tMessage.message == WM_SYSKEYDOWN || tMessage.message == WM_SYSKEYUP) &&
                (tMessage.wParam == VK_F4 || tMessage.wParam == VK_SPACE))
            {
                if (tMessage.message == WM_SYSKEYDOWN && !(tMessage.lParam & (LPARAM{1} << 30)) &&
                    m_pImpl->m_bEnabled && !m_pImpl->m_tStopping && IsWindowEnabled(pHost->m_hWindow))
                {
                    const auto tWindow = pHost->m_hWindow;
                    const auto tCommand = tMessage.wParam == VK_F4 ? SC_CLOSE : SC_KEYMENU;
                    // 原生菜单会运行嵌套消息循环，甚至关闭此Host；发送后不能再访问host指针。
                    SendMessageW(
                        tWindow, WM_SYSCOMMAND, tCommand, tCommand == SC_KEYMENU ? static_cast<LPARAM>(VK_SPACE) : 0);
                }
                return true;
            }
            if (tMessage.message == WM_SYSCHAR && tMessage.wParam == L' ')
            {
                return true; // 兼容已经排队的Alt+Space字符，菜单返回/ALT松开后依旧按消息上下文识别。
            }
        }
    }
    if (tMessage.message == WM_KEYDOWN && tMessage.wParam == VK_ESCAPE && pHost->m_tPressed != CaptionButton::None)
    {
        m_pImpl->CancelCaptionPress(*pHost, true);
        return true; // 按钮捕获期间的Esc不落到仍持有键盘焦点的远端终端。
    }
    if (tMessage.message == WM_MOUSEWHEEL)
    {
        // 焦点窗可能仍收到其它自有控件/selector popup上方的滚轮。交还真实控件，
        // 但绝不把事件送往被遮挡终端，也不向外部应用跨进程转发输入。
        const POINT tPoint{GET_X_LPARAM(tMessage.lParam), GET_Y_LPARAM(tMessage.lParam)};
        const auto tHit = WindowFromPoint(tPoint);
        const auto tHitRoot = GetAncestor(tHit, GA_ROOT);
        const auto tOwnerRoot = GetAncestor(GetWindow(tHitRoot, GW_OWNER), GA_ROOT);
        const auto tMainOwner = m_pImpl->MainOwner();
        bool bOwned = tMainOwner && (tHitRoot == tMainOwner || tOwnerRoot == tMainOwner);
        for (const auto &[id, candidate] : m_pImpl->m_arHosts)
        {
            (void)id;
            bOwned |= candidate->m_hWindow && (tHitRoot == candidate->m_hWindow || tOwnerRoot == candidate->m_hWindow);
        }
        if (tHit && bOwned)
        {
            if (tHit == tMessage.hwnd)
            {
                DispatchMessageW(&tMessage);
            }
            else
            {
                SendMessageW(tHit, WM_MOUSEWHEEL, tMessage.wParam, tMessage.lParam);
            }
        }
        return true;
    }
    if (tMessage.message == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000))
    {
        if (tMessage.wParam == 'W')
        {
            CloseTab(pHost->m_tTab);
            return true;
        }
        if (tMessage.wParam == 'D')
        {
            return true; // 单终端宿主不能误触发主页面分屏。
        }
    }
    TranslateMessage(&tMessage);
    DispatchMessageW(&tMessage);
    return true;
}
void TerminalWorkspace::UnregisterMainPage(TerminalPage &tPage) noexcept
{
    if (m_pImpl->m_pMainPage != &tPage)
    {
        return;
    }
    m_pImpl->m_pMainPage = nullptr; // 之后的析构/迟到dock绝不访问正在销毁的Page。
    m_pImpl->ClearHint();
    for (;;)
    {
        const auto tFound = std::find_if(m_pImpl->m_arTabs.begin(),
                                         m_pImpl->m_arTabs.end(),
                                         [&](const auto &tEntry)
                                         {
                                             return tEntry.second->host_id == m_pImpl->m_tMainHost;
                                         });
        if (tFound == m_pImpl->m_arTabs.end())
        {
            break;
        }
        const auto tId = tFound->first;
        tFound->second->closing = true;
        // 与原Page析构约定一致：视图注销不是用户关闭，不再调用外部Closing回调。
        // 其捕获变量可能已按栈/成员顺序析构；业务所有者必须先停止会话再销毁视图。
        // 显式CloseTab才发通知，Application正常退出和异常析构都已先解除这些回调。
        m_pImpl->m_arTabs.erase(tId);
    }
    m_pImpl->RetireEmptyHosts();
    m_pImpl->ReleaseInfrastructure();
    RebalanceScrollback();
}
void TerminalWorkspace::ShutdownViews() noexcept
{
    if (!m_pImpl || m_pImpl->m_tStopping)
    {
        return;
    }
    m_pImpl->m_tStopping = true;
    m_pImpl->m_bEnabled = false;
    m_pImpl->ClearHint();
    // Application已停止会话；清除回调后，不让视图析构反向访问已释放的控制器。
    m_pImpl->m_tCreated = {};
    m_pImpl->m_tClosing = {};
    while (!m_pImpl->m_arTabs.empty())
    {
        const auto tId = m_pImpl->m_arTabs.begin()->first;
        if (m_pImpl->m_pMainPage && m_pImpl->m_arTabs.begin()->second->host_id == m_pImpl->m_tMainHost)
        {
            (void)m_pImpl->m_pMainPage->ExtractTabSlot(tId);
        }
        m_pImpl->m_arTabs.erase(tId);
    }
    m_pImpl->m_pMainPage = nullptr;
    m_pImpl->m_arHosts.clear();
    m_pImpl->ReleaseInfrastructure();
}
std::size_t TerminalWorkspace::tab_count() const noexcept
{
    return m_pImpl->m_arTabs.size();
}
std::size_t TerminalWorkspace::detached_window_count() const noexcept
{
    return m_pImpl->m_arHosts.size();
}

#ifdef SLINK_TERMINAL_WORKSPACE_TESTS
RECT TerminalWorkspaceTestAccess::CaptionButtonBounds(TerminalWorkspace &tWorkspace,
                                                      TerminalTabId tId,
                                                      unsigned nButton)
{
    const auto *pTab = tWorkspace.m_pImpl->Tab(tId);
    const auto *pHost = pTab ? tWorkspace.m_pImpl->HostFor(pTab->host_id) : nullptr;
    return pHost && nButton < 4
               ? TerminalWorkspace::Impl::ButtonBounds(pHost->m_hWindow, static_cast<CaptionButton>(nButton))
               : RECT{};
}
int TerminalWorkspaceTestAccess::CaptionHeight(TerminalWorkspace &tWorkspace, TerminalTabId tId)
{
    const auto *pTab = tWorkspace.m_pImpl->Tab(tId);
    const auto *pHost = pTab ? tWorkspace.m_pImpl->HostFor(pTab->host_id) : nullptr;
    return pHost ? TerminalWorkspace::Impl::CaptionHeight(pHost->m_hWindow) : 0;
}
void TerminalWorkspaceTestAccess::FailWindowCreation(TerminalWorkspace &tWorkspace, unsigned nCount)
{
    tWorkspace.m_pImpl->m_nFailedWindows = nCount;
}
void TerminalWorkspaceTestAccess::FailReparent(TerminalWorkspace &tWorkspace, unsigned nStep)
{
    tWorkspace.m_pImpl->m_nFailReparentStep = nStep;
    tWorkspace.m_pImpl->m_nReparentStep = 0;
}
bool TerminalWorkspaceTestAccess::CaptionDrop(
    TerminalWorkspace &tWorkspace, TerminalTabId tId, POINT tScreenPoint, bool bCancelled, bool bSizing)
{
    auto *pTab = tWorkspace.m_pImpl->Tab(tId);
    auto *pHost = pTab ? tWorkspace.m_pImpl->HostFor(pTab->host_id) : nullptr;
    if (!pHost)
    {
        return false;
    }
    ++pHost->m_nGesture;
    pHost->m_bInMove = false;
    pHost->m_tCancelled = bCancelled || bSizing;
    if (pHost->m_tCancelled)
    {
        return false;
    }
    return tWorkspace.m_pImpl->PrepareDock(*pHost, tScreenPoint) && tWorkspace.m_pImpl->PostDock(*pHost);
}
#endif

} // namespace SLink::ui
