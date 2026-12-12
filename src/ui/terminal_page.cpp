// 终端页面标签组和左右分屏实现，包含标签拖放合并/拆分、分隔条落点预览及活动终端焦点。
#include "ui/terminal_page.hpp"

#include "ui/retained_ui.hpp"
#include "ui/selector_control.hpp"
#include "ui/terminal_control.hpp"
#include "ui/terminal_tab_viewport.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <commctrl.h>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <windowsx.h>

namespace SLink::ui
{
namespace
{

#ifndef WM_DPICHANGED_AFTERPARENT
#define WM_DPICHANGED_AFTERPARENT 0x02E3
#endif

constexpr wchar_t chKTerminalPageClass[] = L"SLink.TerminalPage";
constexpr wchar_t chKTabDragPreviewClass[] = L"SLink.TerminalTabDragPreview";
constexpr wchar_t chKResizeGuideClass[] = L"SLink.TerminalResizeGuide";
constexpr int nKResizeGuideId = 2106;
constexpr COLORREF tKResizeGuideTransparentColor = RGB(1, 2, 3);
constexpr int nKTabActionFirstId = 2600;
constexpr int nKNativeControlFirstId = 3000;
constexpr UINT_PTR tKTabMotionTimerId = 1;
constexpr UINT_PTR tKDragScrollTimerId = 2;
constexpr ULONGLONG tKTabMotionDurationMs = 120;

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

enum class TabHitKind
{
    activate,
    close,
    scroll_left,
    scroll_right
};

struct TTabHitAction
{
    int id{};
    TabHitKind m_tKind{};
    std::size_t m_nPaneIndex{};
    unsigned m_nGroup{};
};

struct TPaneTabIds
{
    int m_nActivate{};
    int m_nClose{};
};

ATOM RegisterPageClass(HINSTANCE instance, WNDPROC tProc)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    tWc.lpfnWndProc = tProc;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWc.lpszClassName = chKTerminalPageClass;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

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
        const int nDashHeight = std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
        const int nStep = nDashHeight + std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
        for (int nY = tRect.top; nY < tRect.bottom; nY += nStep)
        {
            RECT tMark{tRect.left, nY, tRect.right, std::min<LONG>(nY + nDashHeight, tRect.bottom)};
            FillRect(hDc, &tMark, hDash);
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

} // namespace

// 每个 Pane 代表一个标签组而不是一个连接；标签可在组间移动。分屏拖动只记录最终比例
// 并绘制一次参考线，松开后才重排终端控件，避免连续 resize PTY 和昂贵重绘。
struct TerminalPage::Impl
{
    struct PageTab
    {
        TerminalTabId m_tId{};
        unsigned m_nGroup{};
        TPaneTabIds m_tActions{};
    };
    struct ExtractionSnapshot
    {
        PageTab m_tSlot;
        std::size_t m_nActive{};
        std::array<std::size_t, 2> m_arGroupActive{};
        bool m_bSplit{};
        unsigned m_nColumns{};
        std::array<float, 2> m_arWeights{1.0F, 1.0F};
        std::size_t m_nWeightCount{};
        std::array<std::size_t, 2> m_arScrollFirst{};
        std::array<TerminalControl *, 2> m_arReveal{};
        int m_nNativeId{};
        int m_nSelectorId{};
    };
    enum class ResizeMode
    {
        none,
        columns,
    };

    struct TabInsertionTarget
    {
        std::size_t m_nSlot{};
        unsigned m_nGroup{};
        float m_fX{};
        float m_fTop{};
        float m_fBottom{};
    };

    TerminalPage *m_pOwner{};
    std::unique_ptr<TerminalWorkspace> m_pOwnedWorkspace;
    TerminalWorkspace *m_pWorkspace{};
    HINSTANCE m_hInstance{};
    HWND m_hHwnd{};
    bool m_bCreateCalled{};
    detail::UiSurface m_tSurface;
    detail::TabDragVisual m_tTabDragVisual;
    unsigned m_nColumns{1};
    bool m_bSplitActive{};
    std::vector<std::string> m_arServerIds;
    std::vector<std::wstring> m_arServerTabNames;
    std::vector<bool> m_arServerFixedFirst;
    HWND m_hResizeGuide{};
    HWND m_hTabTooltip{};
    std::wstring m_sTabTooltipText;
    std::optional<std::size_t> m_nSelectedServer;
    std::vector<PageTab> m_arPanes;
    std::vector<TTabHitAction> m_arTabHitActions;
    std::vector<int> m_arPaneTabElementIds;
    // 稳定的自绘点击 ID 跟随标签移动；连接状态重绘时不会把一次点击映射到别的标签。
    int m_nNextTabActionId{nKTabActionFirstId + 4};
    std::array<std::size_t, 2> m_arTabScrollFirst{};
    std::array<TerminalControl *, 2> m_arRevealTab{};
    std::array<RECT, 2> m_arTabVisibleRegions{};
    std::array<bool, 2> m_arTabOverflow{};
    std::array<std::size_t, 2> m_arTabVisibleCounts{};
    int m_nNextNativeControlId{nKNativeControlFirstId};
    POINT m_tTabDragCurrent{};
    std::optional<std::pair<unsigned, int>> m_nDragScrollDirection;
    ULONGLONG m_tDragScrollNext{};
    TerminalControl *m_pAnimatedTab{};
    bool m_bTabMotionEnabled{ClientAnimationsEnabled()};
    bool m_bTabMotionActive{};
    ULONGLONG m_tTabMotionStart{};
    float m_fTabMotionProgress{1.0F};
    HFONT m_hSelectorFont{};
    mutable std::array<std::size_t, 2> m_arGroupActive{0, 0};
    mutable std::size_t m_nActivePane{};
    mutable RECT m_tPaneArea{};
    SIZE m_tLastLayoutSize{};
    UINT m_nLastLayoutDpi{};
    mutable std::vector<RECT> m_arPaneRects;
    std::vector<float> m_arColumnWeights;
    ResizeMode m_tResizeMode{ResizeMode::none};
    std::size_t m_nResizeIndex{};
    POINT m_tResizeOrigin{};
    std::vector<float> m_arResizeStartWeights;
    int m_nResizePreviewPosition{-1};
    bool m_bTabDragArmed{};
    bool m_bTabDragging{};
    int m_nDraggedTabId{};
    POINT m_tTabDragOrigin{};
    SplitDropZone m_tVisibleDropZone{SplitDropZone::none};
    std::optional<std::size_t> m_nVisibleDropPane;
    std::optional<TabInsertionTarget> m_tVisibleTabInsertion;
    std::optional<MainTabDropTarget> m_tExternalDropHint;
    std::optional<ExtractionSnapshot> m_tExtractionSnapshot;
    ServerActivatedCallback m_tServerActivated;

    TerminalTab &Tab(std::size_t nIndex) const noexcept
    {
        return *m_pWorkspace->FindTab(m_arPanes[nIndex].m_tId);
    }
    TerminalControl *Pane(std::size_t nIndex) const noexcept
    {
        return nIndex < m_arPanes.size() ? Tab(nIndex).control.get() : nullptr;
    }
    std::optional<std::size_t> IndexForId(TerminalTabId tId) const noexcept
    {
        const auto tFound = std::ranges::find(m_arPanes, tId, &PageTab::m_tId);
        return tFound == m_arPanes.end()
                   ? std::nullopt
                   : std::optional<std::size_t>(static_cast<std::size_t>(tFound - m_arPanes.begin()));
    }
    std::size_t IndexForPane(const TerminalControl *pPane) const noexcept
    {
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            if (Pane(nIndex) == pPane)
            {
                return nIndex;
            }
        }
        return m_arPanes.size();
    }
    void SetAllGroups(unsigned nGroup) noexcept
    {
        for (auto &tSlot : m_arPanes)
        {
            tSlot.m_nGroup = nGroup;
        }
    }

    ~Impl()
    {
        DestroyAuxiliaryWindows();
        DeleteObject(m_hSelectorFont);
    }

    void DestroyAuxiliaryWindows() noexcept
    {
        // WS_POPUP 的实际 owner 可能是顶层主窗口，不能依赖销毁子页面顺带释放。
        m_tTabDragVisual.Destroy();
        for (HWND *pHelper : {&m_hTabTooltip, &m_hResizeGuide})
        {
            const HWND hWindow = std::exchange(*pHelper, nullptr);
            if (hWindow && IsWindow(hWindow))
            {
                DestroyWindow(hWindow);
            }
        }
    }

    void RecreateSelectorFont()
    {
        DeleteObject(m_hSelectorFont);
        m_hSelectorFont = detail::CreateUiFont(detail::WindowDpi(m_hHwnd), 8);
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            const HWND hSelector = Tab(nIndex).encoding_selector;
            if (hSelector)
            {
                SendMessageW(hSelector, WM_SETFONT, reinterpret_cast<WPARAM>(m_hSelectorFont), TRUE);
            }
        }
    }

    bool EncodingSelectable(const std::size_t nIndex) const noexcept
    {
        return nIndex < m_arPanes.size() && Tab(nIndex).encoding_selectable;
    }

    void SetPaneEncoding(const std::size_t nIndex, const terminal::TerminalEncoding tEncoding)
    {
        if (nIndex >= m_arPanes.size())
        {
            return;
        }
        Pane(nIndex)->SetTransportEncoding(tEncoding);
        if (nIndex < m_arPanes.size() && Tab(nIndex).encoding_selector)
        {
            SendMessageW(
                Tab(nIndex).encoding_selector, CB_SETCURSEL, tEncoding == terminal::TerminalEncoding::Utf8 ? 0 : 1, 0);
        }
    }

    unsigned GroupOf(std::size_t nIndex) const noexcept
    {
        return nIndex < m_arPanes.size() && m_bSplitActive ? std::min(m_arPanes[nIndex].m_nGroup, 1U) : 0U;
    }

    std::vector<std::size_t> TabsInGroup(unsigned nGroup) const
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

    std::optional<std::size_t> FirstTabInGroup(unsigned nGroup) const noexcept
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

    std::size_t ActiveTabInGroup(unsigned nGroup) const noexcept
    {
        const std::size_t nCandidate = m_arGroupActive[std::min(nGroup, 1U)];
        if (nCandidate < m_arPanes.size() && GroupOf(nCandidate) == nGroup)
        {
            return nCandidate;
        }
        const auto first = FirstTabInGroup(nGroup);
        return first.value_or(0);
    }

    void NormalizeGroups()
    {
        if (m_arPanes.empty())
        {
            m_bSplitActive = false;
            m_nColumns = 1;
            m_arTabScrollFirst = {};
            m_arRevealTab = {};
            m_arGroupActive = {0, 0};
            m_arColumnWeights.assign(1, 1.0F);
            return;
        }

        m_nActivePane = std::min(m_nActivePane, m_arPanes.size() - 1);
        if (!m_bSplitActive || m_arPanes.size() < 2)
        {
            m_bSplitActive = false;
            m_nColumns = 1;
            m_arTabScrollFirst[1] = 0;
            m_arRevealTab[1] = nullptr;
            SetAllGroups(0U);
            m_arGroupActive[0] = m_nActivePane;
            m_arGroupActive[1] = 0;
            m_arColumnWeights.assign(1, 1.0F);
            return;
        }

        for (auto &tSlot : m_arPanes)
        {
            tSlot.m_nGroup = std::min(tSlot.m_nGroup, 1U);
        }
        const auto tLeft = FirstTabInGroup(0);
        const auto tRight = FirstTabInGroup(1);
        if (!tLeft || !tRight)
        {
            m_bSplitActive = false;
            m_nColumns = 1;
            m_arTabScrollFirst[1] = 0;
            m_arRevealTab[1] = nullptr;
            SetAllGroups(0U);
            m_arGroupActive[0] = m_nActivePane;
            m_arGroupActive[1] = 0;
            m_arColumnWeights.assign(1, 1.0F);
            return;
        }

        m_nColumns = 2;
        for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
        {
            if (m_arGroupActive[nGroup] >= m_arPanes.size() || GroupOf(m_arGroupActive[nGroup]) != nGroup)
            {
                m_arGroupActive[nGroup] = nGroup == 0 ? *tLeft : *tRight;
            }
        }
        if (m_arColumnWeights.size() != 2)
        {
            m_arColumnWeights.assign(2, 1.0F);
        }
    }

    void MoveTabToGroup(std::size_t nIndex, unsigned nGroup)
    {
        if (nIndex >= m_arPanes.size())
        {
            return;
        }
        m_arPanes[nIndex].m_nGroup = std::min(nGroup, 1U);
        m_arGroupActive[m_arPanes[nIndex].m_nGroup] = nIndex;
        m_nActivePane = nIndex;
        NormalizeGroups();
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
        case WM_MOUSEWHEEL:
            if (pSelf->RouteMouseWheel(nWparam, nLparam))
            {
                return 0;
            }
            break;
        case WM_TIMER:
            if (nWparam == tKTabMotionTimerId)
            {
                pSelf->TickTabMotion();
                return 0;
            }
            if (nWparam == tKDragScrollTimerId)
            {
                pSelf->TickDragScroll();
                return 0;
            }
            break;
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
        case WM_DESTROY:
            KillTimer(hWindow, tKTabMotionTimerId);
            KillTimer(hWindow, tKDragScrollTimerId);
            pSelf->DestroyAuxiliaryWindows();
            break;
        case WM_NCDESTROY:
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
            pSelf->m_hHwnd = nullptr;
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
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
                    pSelf->CancelDrag(true);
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
        case WM_CANCELMODE:
            pSelf->CancelDrag(true);
            pSelf->m_tSurface.CancelPointer();
            return 0;
        case WM_NOTIFY:
            if (pSelf->m_hTabTooltip && reinterpret_cast<NMHDR *>(nLparam)->hwndFrom == pSelf->m_hTabTooltip &&
                reinterpret_cast<NMHDR *>(nLparam)->code == TTN_GETDISPINFOW)
            {
                auto *pInfo = reinterpret_cast<NMTTDISPINFOW *>(nLparam);
                POINT tCursor{};
                GetCursorPos(&tCursor);
                ScreenToClient(hWindow, &tCursor);
                const auto *pAction = pSelf->ActionForId(pSelf->ElementAt(tCursor));
                pSelf->m_sTabTooltipText.clear();
                if (!pSelf->m_bTabDragging && pAction && pAction->m_tKind == TabHitKind::activate &&
                    pAction->m_nPaneIndex < pSelf->m_arPanes.size())
                {
                    pSelf->m_sTabTooltipText = pSelf->Tab(pAction->m_nPaneIndex).title;
                }
                pInfo->lpszText = pSelf->m_sTabTooltipText.data();
                return 0;
            }
            break;
        case WM_SIZE:
            pSelf->m_tSurface.Resize(LOWORD(nLparam), HIWORD(nLparam));
            pSelf->Layout(LOWORD(nLparam), HIWORD(nLparam));
            return 0;
        case WM_DPICHANGED_AFTERPARENT:
        {
            pSelf->m_tSurface.DpiChanged();
            pSelf->RecreateSelectorFont();
            RECT tRect{};
            GetClientRect(hWindow, &tRect);
            pSelf->Layout(tRect.right, tRect.bottom);
            return 0;
        }
        case WM_COMMAND:
            if (HIWORD(nWparam) == CBN_SELCHANGE)
            {
                const HWND hSelector = reinterpret_cast<HWND>(nLparam);
                for (std::size_t nIndex = 0; nIndex < pSelf->m_arPanes.size(); ++nIndex)
                {
                    if (pSelf->Tab(nIndex).encoding_selector != hSelector)
                    {
                        continue;
                    }
                    const LRESULT nSelected = SendMessageW(hSelector, CB_GETCURSEL, 0, 0);
                    pSelf->SetPaneEncoding(nIndex,
                                           nSelected == 1 ? terminal::TerminalEncoding::Gb18030
                                                          : terminal::TerminalEncoding::Utf8);
                    if (nIndex < pSelf->m_arPanes.size())
                    {
                        SetFocus(pSelf->Pane(nIndex)->hwnd());
                    }
                    return 0;
                }
            }
            break;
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
        case WM_CAPTURECHANGED:
            if (pSelf->m_tResizeMode != ResizeMode::none)
            {
                ShowWindow(pSelf->m_hResizeGuide, SW_HIDE);
                if (pSelf->m_arResizeStartWeights.size() == 2)
                {
                    pSelf->m_arColumnWeights = pSelf->m_arResizeStartWeights;
                }
            }
            pSelf->m_nResizePreviewPosition = -1;
            pSelf->m_tResizeMode = ResizeMode::none;
            pSelf->m_arResizeStartWeights.clear();
            pSelf->CancelDrag(true);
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
        case WM_DRAWITEM:
        {
            const auto *pDraw = reinterpret_cast<const DRAWITEMSTRUCT *>(nLparam);
            if (pDraw && pDraw->CtlID == nKResizeGuideId && pDraw->hDC)
            {
                const HBRUSH hBackground = CreateSolidBrush(tKResizeGuideTransparentColor);
                FillRect(pDraw->hDC, &pDraw->rcItem, hBackground);
                DeleteObject(hBackground);
                const HBRUSH hDash = CreateSolidBrush(detail::kMutedTextColor);
                const int nDashHeight = std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
                const int nStep = nDashHeight + std::max(2, detail::ScaleForDpi(3, detail::WindowDpi(hWindow)));
                for (int nY = pDraw->rcItem.top; nY < pDraw->rcItem.bottom; nY += nStep)
                {
                    RECT tMark{pDraw->rcItem.left,
                               nY,
                               pDraw->rcItem.right,
                               std::min<LONG>(nY + nDashHeight, pDraw->rcItem.bottom)};
                    FillRect(pDraw->hDC, &tMark, hDash);
                }
                DeleteObject(hDash);
                return TRUE;
            }
            break;
        }
        case WM_PAINT:
            pSelf->m_tSurface.Paint(detail::UiColor(detail::kWindowColor));
            return 0;
        case WM_CTLCOLOREDIT:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            SetTextColor(hDc, detail::kTextColor);
            SetBkColor(hDc, detail::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        }
        case WM_CTLCOLORBTN:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            SetTextColor(hDc, detail::kTextColor);
            SetBkColor(hDc, detail::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        }
        case WM_ERASEBKGND:
            return 1;
        default:
            break;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    int ElementAt(POINT tPoint) const noexcept
    {
        for (auto tIterator = m_tSurface.elements().rbegin(); tIterator != m_tSurface.elements().rend(); ++tIterator)
        {
            const auto &tElement = *tIterator;
            if (tElement.id != 0 && tElement.visible && tElement.enabled && tPoint.x >= tElement.bounds.left &&
                tPoint.x < tElement.bounds.right && tPoint.y >= tElement.bounds.top &&
                tPoint.y < tElement.bounds.bottom)
            {
                return tElement.id;
            }
        }
        return 0;
    }

    int AddTabAction(TTabHitAction tAction)
    {
        switch (tAction.m_tKind)
        {
        case TabHitKind::activate:
            tAction.id = m_arPanes[tAction.m_nPaneIndex].m_tActions.m_nActivate;
            break;
        case TabHitKind::close:
            tAction.id = m_arPanes[tAction.m_nPaneIndex].m_tActions.m_nClose;
            break;
        case TabHitKind::scroll_left:
            tAction.id = nKTabActionFirstId + static_cast<int>(tAction.m_nGroup) * 2;
            break;
        case TabHitKind::scroll_right:
            tAction.id = nKTabActionFirstId + static_cast<int>(tAction.m_nGroup) * 2 + 1;
            break;
        }
        m_arTabHitActions.push_back(tAction);
        return tAction.id;
    }

    [[nodiscard]] const TTabHitAction *ActionForId(const int nId) const noexcept
    {
        const auto tFound = std::ranges::find(m_arTabHitActions, nId, &TTabHitAction::id);
        return tFound == m_arTabHitActions.end() ? nullptr : &*tFound;
    }

    void RequestReveal(const std::size_t nIndex) noexcept
    {
        if (nIndex < m_arPanes.size())
        {
            for (TerminalControl *&tPending : m_arRevealTab)
            {
                if (tPending == Pane(nIndex))
                {
                    tPending = nullptr;
                }
            }
            m_arRevealTab[GroupOf(nIndex)] = Pane(nIndex);
        }
    }

    void ShowPaneCreationFailure() const
    {
        const HWND hPreviousFocus = GetFocus();
        ::SLink::ui::ShowMessageDialog(m_hHwnd, L"无法创建终端，请检查系统资源。", L"SLink", MB_OK | MB_ICONERROR);
        if (hPreviousFocus && IsWindow(hPreviousFocus))
        {
            SetFocus(hPreviousFocus);
        }
    }

    std::pair<ResizeMode, std::size_t> ResizeHandleAt(POINT tPoint) const noexcept
    {
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nHit = detail::ScaleForDpi(9, nDpi);
        if (!m_bSplitActive || m_arPaneRects.size() < 2)
        {
            return {ResizeMode::none, 0};
        }
        if (const auto tLeft = FirstTabInGroup(0))
        {
            const RECT &tPane = m_arPaneRects[*tLeft];
            if (std::abs(tPoint.x - tPane.right) <= nHit && tPoint.y >= m_tPaneArea.top &&
                tPoint.y <= m_tPaneArea.bottom)
            {
                return {ResizeMode::columns, 0};
            }
        }
        return {ResizeMode::none, 0};
    }

    bool BeginResize(POINT tPoint)
    {
        const auto [mode, index] = ResizeHandleAt(tPoint);
        if (mode == ResizeMode::none)
        {
            return false;
        }
        m_tResizeMode = mode;
        m_nResizeIndex = index;
        m_tResizeOrigin = tPoint;
        m_arResizeStartWeights.clear();
        if (mode == ResizeMode::columns)
        {
            m_arResizeStartWeights.assign(2, 1.0F);
            for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
            {
                const auto tTab = FirstTabInGroup(nGroup);
                if (tTab)
                {
                    m_arResizeStartWeights[nGroup] =
                        static_cast<float>(m_arPaneRects[*tTab].right - m_arPaneRects[*tTab].left);
                }
            }
            if (const auto tLeft = FirstTabInGroup(0))
            {
                m_nResizePreviewPosition = m_arPaneRects[*tLeft].right;
            }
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
        if (m_tResizeMode != ResizeMode::columns || m_nResizePreviewPosition < 0)
        {
            ShowWindow(m_hResizeGuide, SW_HIDE);
            return;
        }
        const int nThickness = std::max(1, detail::ScaleForDpi(2, detail::WindowDpi(m_hHwnd)));
        const int nGuideTop = m_tPaneArea.top;
        const int nGuideBottom = m_tPaneArea.bottom;
        POINT tOrigin{m_nResizePreviewPosition - nThickness / 2, nGuideTop};
        ClientToScreen(m_hHwnd, &tOrigin);
        SetWindowPos(m_hResizeGuide,
                     HWND_TOPMOST,
                     tOrigin.x,
                     tOrigin.y,
                     nThickness,
                     std::max(1, nGuideBottom - nGuideTop),
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(m_hResizeGuide, nullptr, FALSE);
        UpdateWindow(m_hResizeGuide);
    }

    void UpdateResize(POINT tPoint)
    {
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nMinimumPane = detail::ScaleForDpi(120, nDpi);
        if (m_tResizeMode == ResizeMode::columns && m_nResizeIndex + 1 < m_arResizeStartWeights.size())
        {
            const int nDelta = tPoint.x - m_tResizeOrigin.x;
            const float fCombined = m_arResizeStartWeights[m_nResizeIndex] + m_arResizeStartWeights[m_nResizeIndex + 1];
            const float fFirst = std::clamp(m_arResizeStartWeights[m_nResizeIndex] + static_cast<float>(nDelta),
                                            static_cast<float>(nMinimumPane),
                                            std::max(static_cast<float>(nMinimumPane), fCombined - nMinimumPane));
            const int nNextPreview = m_tPaneArea.left + static_cast<int>(std::lround(fFirst));
            if (nNextPreview != m_nResizePreviewPosition)
            {
                m_nResizePreviewPosition = nNextPreview;
                ToggleResizeGuide();
            }
            auto tWeights = m_arResizeStartWeights;
            tWeights[m_nResizeIndex] = fFirst;
            tWeights[m_nResizeIndex + 1] = fCombined - fFirst;
            m_arColumnWeights = std::move(tWeights);
        }
        // Keep terminal grids stable while the divider is dragged and commit
        // the final geometry on mouse-up.
    }

    void EndResize()
    {
        ShowWindow(m_hResizeGuide, SW_HIDE);
        m_nResizePreviewPosition = -1;
        m_tResizeMode = ResizeMode::none;
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        Layout(tClient.right, tClient.bottom);
        RedrawWindow(m_hHwnd, &m_tPaneArea, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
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
        if (m_tResizeMode == ResizeMode::columns || mode == ResizeMode::columns)
        {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return true;
        }
        return false;
    }

    bool HandlePointerDown(POINT tPoint)
    {
        const int nId = ElementAt(tPoint);
        if (const auto *pAction = ActionForId(nId); pAction && pAction->m_tKind == TabHitKind::activate)
        {
            const auto tIndex = pAction->m_nPaneIndex;
            Focus(tIndex);
            m_nDraggedTabId = m_arPanes[tIndex].m_tActions.m_nActivate;
            m_tTabDragOrigin = tPoint;
            m_tTabDragCurrent = tPoint;
            m_bTabDragArmed = true;
            m_bTabDragging = false;
        }
        const bool bCaptured = m_tSurface.PointerDown(tPoint);
        if (m_bTabDragArmed)
        {
            SetFocus(m_hHwnd); // 拖动期间键盘属于页面，不能进入 SSH/本地 CMD。
        }
        return bCaptured;
    }

    std::optional<std::size_t> TabIndexForId(int nId) const noexcept
    {
        if (nId == 0)
        {
            return std::nullopt;
        }
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            if (m_arPanes[nIndex].m_tActions.m_nActivate == nId)
            {
                return nIndex;
            }
        }
        return std::nullopt;
    }

    void HandlePointerMove(POINT tPoint, WPARAM nKeyState)
    {
        if (!m_bTabDragging)
        {
            m_tSurface.PointerMove(tPoint);
        }
        if (!m_bTabDragArmed || (nKeyState & MK_LBUTTON) == 0)
        {
            return;
        }
        const auto tSource = TabIndexForId(m_nDraggedTabId);
        if (!tSource)
        {
            CancelDrag(true);
            return;
        }
        if (!m_bTabDragging &&
            (std::abs(tPoint.x - m_tTabDragOrigin.x) >= detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd)) ||
             std::abs(tPoint.y - m_tTabDragOrigin.y) >= detail::ScaleForDpi(6, detail::WindowDpi(m_hHwnd))))
        {
            m_bTabDragging = true;
            BeginTabDragPreview(tPoint);
        }
        if (!m_bTabDragging)
        {
            return;
        }
        m_tTabDragCurrent = tPoint;
        UpdateEdgeScroll(tPoint);
        MoveTabDragPreview(tPoint);
        const auto tNextInsertion = TabInsertionAt(tPoint, *tSource);
        const auto tNextPane = tNextInsertion ? std::nullopt : PaneAt(tPoint);
        const SplitDropZone tNext = tNextInsertion ? SplitDropZone::none : DropZoneAt(tPoint);
        if (tNext != m_tVisibleDropZone || tNextPane != m_nVisibleDropPane ||
            !SameInsertion(tNextInsertion, m_tVisibleTabInsertion))
        {
            m_tVisibleDropZone = tNext;
            m_nVisibleDropPane = tNextPane;
            m_tVisibleTabInsertion = tNextInsertion;
            BuildElements();
            InvalidateTabStrip();
        }
    }

    void HandlePointerUp(POINT tPoint)
    {
        const bool bDragged = m_bTabDragging;
        const int nTab = m_nDraggedTabId;
        const auto tClicked = m_tSurface.PointerUp(tPoint);
        if (bDragged)
        {
            if (const auto tSource = TabIndexForId(nTab))
            {
                HandleTabDrop(*tSource, tPoint);
            }
            CancelDrag(true);
            return;
        }
        CancelDrag(true);
        if (tClicked)
        {
            HandleClick(*tClicked);
        }
    }

    void HandleClick(int nId)
    {
        const auto *pFound = ActionForId(nId);
        if (!pFound)
        {
            return;
        }
        const TTabHitAction tAction = *pFound;
        switch (tAction.m_tKind)
        {
        case TabHitKind::activate:
            Focus(tAction.m_nPaneIndex);
            break;
        case TabHitKind::close:
            ClosePane(tAction.m_nPaneIndex);
            break;
        case TabHitKind::scroll_left:
        case TabHitKind::scroll_right:
            ScrollGroup(tAction.m_nGroup, tAction.m_tKind == TabHitKind::scroll_left ? -1 : 1, true);
            break;
        }
    }

    bool ScrollGroup(unsigned nGroup, int nDirection, bool bRestoreFocus)
    {
        if (nGroup > 1 || !m_arTabOverflow[nGroup])
        {
            return false;
        }
        const std::size_t nTotal = TabsInGroup(nGroup).size();
        const std::size_t nCount = m_arTabVisibleCounts[nGroup];
        const std::size_t nMaximum = nTotal > nCount ? nTotal - nCount : 0;
        std::size_t &nFirst = m_arTabScrollFirst[nGroup];
        if (nDirection < 0 && nFirst > 0)
        {
            --nFirst;
        }
        else if (nDirection > 0 && nFirst < nMaximum)
        {
            ++nFirst;
        }
        else
        {
            return false;
        }
        BuildElements();
        InvalidateTabStrip();
        if (bRestoreFocus && m_nActivePane < m_arPanes.size())
        {
            SetFocus(Pane(m_nActivePane)->hwnd());
        }
        return true;
    }

    [[nodiscard]] std::optional<std::pair<unsigned, int>> ScrollZoneAt(POINT tPoint) const
    {
        const auto tStrip = TabStripAt(tPoint);
        if (!tStrip)
        {
            return std::nullopt;
        }
        const unsigned nGroup = GroupOf(*tStrip);
        if (!m_arTabOverflow[nGroup])
        {
            return std::nullopt;
        }
        if (const auto *pAction = ActionForId(ElementAt(tPoint));
            pAction && (pAction->m_tKind == TabHitKind::scroll_left || pAction->m_tKind == TabHitKind::scroll_right))
        {
            return {{nGroup, pAction->m_tKind == TabHitKind::scroll_left ? -1 : 1}};
        }
        const RECT &tRegion = m_arTabVisibleRegions[nGroup];
        const int nThreshold = detail::ScaleForDpi(16, detail::WindowDpi(m_hHwnd));
        if (tPoint.x <= tRegion.left + nThreshold)
        {
            return {{nGroup, -1}};
        }
        if (tPoint.x >= tRegion.right - nThreshold)
        {
            return {{nGroup, 1}};
        }
        return std::nullopt;
    }

    void UpdateEdgeScroll(POINT tPoint)
    {
        const auto tRequested = ScrollZoneAt(tPoint);
        if (tRequested == m_nDragScrollDirection)
        {
            return;
        }
        m_nDragScrollDirection = tRequested;
        KillTimer(m_hHwnd, tKDragScrollTimerId);
        if (tRequested)
        {
            m_tDragScrollNext = GetTickCount64() + 300;
            SetTimer(m_hHwnd, tKDragScrollTimerId, 50, nullptr);
        }
    }

    void TickDragScroll()
    {
        if (!m_bTabDragging || !m_nDragScrollDirection)
        {
            KillTimer(m_hHwnd, tKDragScrollTimerId);
            return;
        }
        const ULONGLONG tNow = GetTickCount64();
        if (tNow < m_tDragScrollNext)
        {
            return;
        }
        const auto [group, direction] = *m_nDragScrollDirection;
        if (!ScrollGroup(group, direction, false))
        {
            KillTimer(m_hHwnd, tKDragScrollTimerId);
            m_nDragScrollDirection.reset();
            return;
        }
        m_tDragScrollNext = tNow + 150;
        HandlePointerMove(m_tTabDragCurrent, MK_LBUTTON);
    }

    void CancelDrag(bool bRestoreFocus = false)
    {
        const bool bHadDrag = m_bTabDragArmed || m_bTabDragging;
        const bool bHadDropVisual = m_tVisibleDropZone != SplitDropZone::none || m_tVisibleTabInsertion.has_value();
        m_bTabDragArmed = false;
        m_bTabDragging = false;
        m_nDragScrollDirection.reset();
        KillTimer(m_hHwnd, tKDragScrollTimerId);
        m_nDraggedTabId = 0;
        m_nVisibleDropPane.reset();
        m_tVisibleTabInsertion.reset();
        m_tTabDragVisual.Hide();
        if (bHadDropVisual)
        {
            m_tVisibleDropZone = SplitDropZone::none;
            BuildElements();
            InvalidateTabStrip();
        }
        if (bHadDrag)
        {
            m_tSurface.CancelPointer();
        }
        if (bRestoreFocus && bHadDrag && GetFocus() == m_hHwnd && m_nActivePane < m_arPanes.size())
        {
            SetFocus(Pane(m_nActivePane)->hwnd());
        }
    }

    void BeginTabDragPreview(POINT tPoint)
    {
        const auto tSource = TabIndexForId(m_nDraggedTabId);
        if (!tSource)
        {
            return;
        }
        const auto tId = m_arPaneTabElementIds[*tSource];
        for (const auto &tElement : m_tSurface.elements())
        {
            if (tElement.id == tId && tElement.role == detail::UiRole::file_tab)
            {
                m_tTabDragVisual.Begin(m_hHwnd,
                                       chKTabDragPreviewClass,
                                       Tab(*tSource).title,
                                       detail::UiIcon::terminal,
                                       tElement.bounds,
                                       m_tTabDragOrigin,
                                       tPoint);
                return;
            }
        }
    }

    void MoveTabDragPreview(POINT tPoint)
    {
        m_tTabDragVisual.Move(tPoint);
    }

    std::optional<std::size_t> PaneAt(POINT tPoint) const noexcept
    {
        if (m_arPaneRects.size() != m_arPanes.size() || m_arPanes.empty())
        {
            return std::nullopt;
        }
        if (!m_bSplitActive)
        {
            const std::size_t nSelected = std::min(m_nActivePane, m_arPanes.size() - 1);
            return PtInRect(&m_arPaneRects[nSelected], tPoint) ? std::optional<std::size_t>(nSelected) : std::nullopt;
        }
        for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
        {
            const std::size_t nIndex = ActiveTabInGroup(nGroup);
            if (nIndex < m_arPaneRects.size() && PtInRect(&m_arPaneRects[nIndex], tPoint))
            {
                return nIndex;
            }
        }
        return std::nullopt;
    }

    std::optional<std::size_t> TabStripAt(POINT tPoint) const noexcept
    {
        if (m_arPaneRects.size() != m_arPanes.size() || m_arPanes.empty())
        {
            return std::nullopt;
        }
        const int nTabHeight = detail::ScaleForDpi(34, detail::WindowDpi(m_hHwnd));
        const unsigned nGroupCount = m_bSplitActive ? 2U : 1U;
        for (unsigned nGroup = 0; nGroup < nGroupCount; ++nGroup)
        {
            const std::size_t nIndex =
                m_bSplitActive ? ActiveTabInGroup(nGroup) : std::min(m_nActivePane, m_arPanes.size() - 1);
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
        const RECT &tVisibleRegion = m_arTabVisibleRegions[GroupOf(*tStrip)];
        if (tPoint.x < tVisibleRegion.left || tPoint.x >= tVisibleRegion.right)
        {
            return std::nullopt;
        }

        std::vector<const detail::UiElement *> arTabs;
        for (const auto &tElement : m_tSurface.elements())
        {
            const auto *pAction = ActionForId(tElement.id);
            if (tElement.role != detail::UiRole::file_tab || !pAction || pAction->m_tKind != TabHitKind::activate)
            {
                continue;
            }
            const std::size_t nIndex = pAction->m_nPaneIndex;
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
        tTarget.m_nSlot = ActionForId(pEdge->id)->m_nPaneIndex + 1;
        tTarget.m_fX = pEdge->bounds.right;
        tTarget.m_fTop = pEdge->bounds.top;
        tTarget.m_fBottom = pEdge->bounds.bottom;
        for (const detail::UiElement *pTab : arTabs)
        {
            const float fMidpoint = (pTab->bounds.left + pTab->bounds.right) / 2.0F;
            if (static_cast<float>(tPoint.x) < fMidpoint)
            {
                tTarget.m_nSlot = ActionForId(pTab->id)->m_nPaneIndex;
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
        const auto tSource = nSourceTab >= 0 ? std::optional<std::size_t>(nSourceTab) : TabIndexForId(m_nDraggedTabId);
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
        // 标签栏负责排序；离开标签栏后，内容区左右两侧都可分屏。
        // 不再把落点压缩到外缘 96 DIP，仅在中心留少量取消区防止误放。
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

    void HandleTabDrop(std::size_t nIndex, POINT tPoint)
    {
        if (nIndex >= m_arPanes.size())
        {
            return;
        }
        POINT tScreen = tPoint;
        ClientToScreen(m_hHwnd, &tScreen);
        RECT tMainBounds{};
        RECT tPageBounds{};
        GetClientRect(m_hHwnd, &tPageBounds);
        const HWND hMainWindow = GetAncestor(m_hHwnd, GA_ROOT);
        if (hMainWindow && GetWindowRect(hMainWindow, &tMainBounds) && !PtInRect(&tMainBounds, tScreen) &&
            !PtInRect(&tPageBounds, tPoint))
        {
            // 仅已有连接身份的标签可拖出。占位页不创建空独立窗口，也不复用关闭逻辑。
            if (Tab(nIndex).assigned)
            {
                const TerminalTabId tId = m_arPanes[nIndex].m_tId;
                CancelDrag();
                if (!m_pWorkspace->DetachTab(tId, tScreen))
                {
                    if (const auto tSource = IndexForId(tId))
                    {
                        Focus(*tSource);
                    }
                }
            }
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
        auto tTarget = TabStripAt(tPoint);
        if (!tTarget)
        {
            tTarget = PaneAt(tPoint);
        }
        if (tZone == SplitDropZone::center)
        {
            if (m_bSplitActive && tTarget)
            {
                const unsigned nTargetGroup = GroupOf(*tTarget);
                if (nTargetGroup != GroupOf(nIndex))
                {
                    MoveTabToGroup(nIndex, nTargetGroup);
                }
                RECT tRect{};
                GetClientRect(m_hHwnd, &tRect);
                Layout(tRect.right, tRect.bottom);
                Focus(nIndex);
            }
            return;
        }

        if (!m_bSplitActive)
        {
            if (m_arPanes.size() == 1)
            {
                if (!AppendPane())
                {
                    ShowPaneCreationFailure();
                    return;
                }
                SetAllGroups(0U);
                m_arPanes[1].m_nGroup = 1U;
                if (tZone == SplitDropZone::right)
                {
                    m_arPanes[0].m_nGroup = 1U;
                    m_arPanes[1].m_nGroup = 0U;
                }
            }
            else
            {
                SetAllGroups(0U);
                const unsigned nDraggedGroup = tZone == SplitDropZone::left ? 0U : 1U;
                const unsigned nRemainingGroup = 1U - nDraggedGroup;
                SetAllGroups(nRemainingGroup);
                m_arPanes[nIndex].m_nGroup = nDraggedGroup;
            }
            m_bSplitActive = true;
            m_nColumns = 2;
            m_arColumnWeights.assign(2, 1.0F);
            m_arGroupActive[0] = FirstTabInGroup(0).value_or(nIndex);
            m_arGroupActive[1] = FirstTabInGroup(1).value_or(nIndex);
        }
        else
        {
            const unsigned nTargetGroup = tZone == SplitDropZone::left ? 0U : 1U;
            if (GroupOf(nIndex) == nTargetGroup)
            {
                return;
            }
            m_arPanes[nIndex].m_nGroup = nTargetGroup;
        }
        m_arGroupActive[GroupOf(nIndex)] = nIndex;
        m_nActivePane = nIndex;
        NormalizeGroups();
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        Layout(tRect.right, tRect.bottom);
        Focus(nIndex);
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

        std::array<TerminalControl *, 2> arSelectedByGroup{};
        for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
        {
            const std::size_t nSelected = ActiveTabInGroup(nGroup);
            if (nSelected < m_arPanes.size() && GroupOf(nSelected) == nGroup)
            {
                arSelectedByGroup[nGroup] = Pane(nSelected);
            }
        }
        TerminalControl *pMoved = Pane(nSource);
        if (nTargetGroup)
        {
            m_arPanes[nSource].m_nGroup = *nTargetGroup;
        }
        MoveItem(m_arPanes, nSource, nDestination);

        const auto tIndexOf = [&](const TerminalControl *pPane)
        {
            return IndexForPane(pPane);
        };
        for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
        {
            m_arGroupActive[nGroup] = tIndexOf(arSelectedByGroup[nGroup]);
        }
        m_nActivePane = tIndexOf(pMoved);
        if (m_nActivePane >= m_arPanes.size())
        {
            return;
        }
        m_arGroupActive[GroupOf(m_nActivePane)] = m_nActivePane;
        NormalizeGroups();
        RequestReveal(m_nActivePane);
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        Layout(tRect.right, tRect.bottom);
        SetFocus(Pane(m_nActivePane)->hwnd());
    }

    bool AppendPane()
    {
        // 控件、选择器和布局容量都准备好后才交给工作区；任何预提交失败都只释放
        // 临时Tab，不能覆盖已有终端，也不能留下没有布局槽位的半个会话。
        if (m_nNextNativeControlId > std::numeric_limits<int>::max() - 2 ||
            m_nNextTabActionId > std::numeric_limits<int>::max() - 2)
        {
            return false;
        }
        const std::size_t nIndex = m_arPanes.size();
        const unsigned nGroup = m_bSplitActive && m_nActivePane < m_arPanes.size() ? GroupOf(m_nActivePane) : 0U;
        TerminalTabId tId{};
        try
        {
            m_arPanes.reserve(nIndex + 1);
            m_arPaneRects.reserve(nIndex + 1);
            m_arPaneTabElementIds.reserve(nIndex + 1);
            m_arColumnWeights.reserve(2);
            TerminalTab tTab;
            tTab.title = L"终端 " + std::to_wstring(nIndex + 1);
            tTab.view_state = {ViewPhase::Idle, {}, ViewRecoveryAction::None};
            tTab.control = std::make_unique<TerminalControl>();
            if (!tTab.control->Create(m_hHwnd, m_hInstance, m_nNextNativeControlId))
            {
                return false;
            }
            tTab.encoding_selector =
                CreateWindowExW(0,
                                selector::kClassName,
                                L"",
                                WS_CHILD | WS_TABSTOP | WS_CLIPSIBLINGS,
                                0,
                                0,
                                0,
                                0,
                                m_hHwnd,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(m_nNextNativeControlId + 1)),
                                m_hInstance,
                                nullptr);
            if (!tTab.encoding_selector)
            {
                return false;
            }
            SendMessageW(tTab.encoding_selector, WM_SETFONT, reinterpret_cast<WPARAM>(m_hSelectorFont), FALSE);
            SendMessageW(tTab.encoding_selector, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"UTF-8"));
            SendMessageW(tTab.encoding_selector, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"GB18030"));
            SendMessageW(tTab.encoding_selector, CB_SETCURSEL, 0, 0);
            SendMessageW(
                tTab.encoding_selector, CB_SETITEMHEIGHT, 0, detail::ScaleForDpi(19, detail::WindowDpi(m_hHwnd)));
            selector::SetTerminalOverlayStyle(tTab.encoding_selector, true);
            detail::ApplySelfDrawnTheme(tTab.encoding_selector);
            tTab.control->FeedUtf8("请在左侧选择服务器并双击连接。\r\n");
            tId = m_pWorkspace->AddTab(std::move(tTab), *m_pOwner);
        }
        catch (const std::exception &)
        {
            return false;
        }
        m_arPanes.push_back({tId, nGroup, {m_nNextTabActionId, m_nNextTabActionId + 1}});
        m_nNextNativeControlId += 2;
        m_nNextTabActionId += 2;
        m_pWorkspace->NotifyCreated(tId);
        return true;
    }
    void BuildPanes()
    {
        if (m_arPanes.empty())
        {
            AppendPane();
        }
        m_nActivePane = m_arPanes.empty() ? 0 : std::min(m_nActivePane, m_arPanes.size() - 1);
        NormalizeGroups();
        RequestReveal(m_nActivePane);
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        Layout(tRect.right, tRect.bottom);
    }

    std::size_t ActivePane() const noexcept
    {
        const HWND hFocused = GetFocus();
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            const HWND hPane = Pane(nIndex)->hwnd();
            if (hFocused == hPane || IsChild(hPane, hFocused))
            {
                m_nActivePane = nIndex;
                m_arGroupActive[GroupOf(nIndex)] = nIndex;
                return nIndex;
            }
        }
        return m_arPanes.empty() ? 0 : std::min(m_nActivePane, m_arPanes.size() - 1);
    }

    bool RouteMouseWheel(WPARAM nKeysAndDelta, LPARAM nScreenPoint)
    {
        if (!(GetWindowLongPtrW(m_hHwnd, GWL_STYLE) & WS_VISIBLE) || IsIconic(GetAncestor(m_hHwnd, GA_ROOT)))
        {
            return false;
        }
        const POINT tPoint{GET_X_LPARAM(nScreenPoint), GET_Y_LPARAM(nScreenPoint)};
        const auto tCount = m_bSplitActive ? 2U : 1U;
        for (unsigned nGroup = 0; nGroup < tCount; ++nGroup)
        {
            const auto tIndex = m_bSplitActive ? ActiveTabInGroup(nGroup) : ActivePane();
            if (tIndex >= m_arPanes.size())
            {
                continue;
            }
            const auto tTarget = Pane(tIndex)->hwnd();
            RECT tBounds{};
            // 不能遍历所有标签的旧矩形：隐藏标签可能仍保留与当前标签相同的边界。
            if ((GetWindowLongPtrW(tTarget, GWL_STYLE) & WS_VISIBLE) && GetWindowRect(tTarget, &tBounds) &&
                PtInRect(&tBounds, tPoint))
            {
                SendMessageW(tTarget, WM_MOUSEWHEEL, nKeysAndDelta, nScreenPoint);
                return true;
            }
        }
        return false;
    }

    void Focus(std::size_t nIndex)
    {
        if (nIndex >= m_arPanes.size())
        {
            return;
        }
        m_nActivePane = nIndex;
        m_arGroupActive[GroupOf(nIndex)] = nIndex;
        RequestReveal(nIndex);
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        Layout(tRect.right, tRect.bottom);
        SetFocus(Pane(nIndex)->hwnd());
    }

    bool ActivateSelectedServer()
    {
        if (!m_nSelectedServer || *m_nSelectedServer >= m_arServerIds.size() || !m_tServerActivated)
        {
            return false;
        }
        CancelDrag(true);
        const std::size_t nServerIndex = *m_nSelectedServer;
        if (m_arPanes.empty() && !AppendPane())
        {
            ShowPaneCreationFailure();
            return false;
        }
        std::size_t nPaneIndex = ActivePane();
        if (nPaneIndex < m_arPanes.size() && Tab(nPaneIndex).assigned)
        {
            if (!AppendPane())
            {
                ShowPaneCreationFailure();
                return false;
            }
            nPaneIndex = m_arPanes.size() - 1;
            m_nActivePane = nPaneIndex;
        }
        if (nServerIndex < m_arServerTabNames.size())
        {
            if (nPaneIndex < m_arPanes.size())
            {
                Tab(nPaneIndex).title = m_arServerTabNames[nServerIndex];
            }
            if (nPaneIndex < m_arPanes.size())
            {
                Tab(nPaneIndex).assigned = true;
            }
            if (nPaneIndex < m_arPanes.size())
            {
                Tab(nPaneIndex).encoding_selectable =
                    nServerIndex >= m_arServerFixedFirst.size() || !m_arServerFixedFirst[nServerIndex];
            }
            SetPaneEncoding(nPaneIndex, terminal::TerminalEncoding::Utf8);
        }
        Tab(nPaneIndex).view_state = {ViewPhase::Connecting, {}, ViewRecoveryAction::None};
        m_tServerActivated(m_arServerIds[nServerIndex], m_arPanes[nPaneIndex].m_tId);
        Focus(nPaneIndex);
        return true;
    }

    void AddHorizontal()
    {
        CancelDrag(true);
        const std::size_t nPreviousActive = ActivePane();
        const std::size_t nPreviousLeftActive = m_arGroupActive[0];
        const bool bWasSplit = m_bSplitActive;
        if (AppendPane())
        {
            const std::size_t nAdded = m_arPanes.size() - 1;
            if (!m_bSplitActive)
            {
                SetAllGroups(0U);
                m_arPanes[nAdded].m_nGroup = 1U;
            }
            else
            {
                m_arPanes[nAdded].m_nGroup = 1U;
            }
            m_bSplitActive = true;
            m_nColumns = 2;
            m_arColumnWeights.assign(2, 1.0F);
            // 新增右侧分屏时保持左侧当前标签不变。旧逻辑总是跳到左组第一个标签，
            // 不但改变用户正在看的终端，本地标签还会让远程编码选择器随之消失。
            if (!bWasSplit && nPreviousActive < nAdded && GroupOf(nPreviousActive) == 0U)
            {
                m_arGroupActive[0] = nPreviousActive;
            }
            else if (bWasSplit && nPreviousLeftActive < nAdded && GroupOf(nPreviousLeftActive) == 0U)
            {
                m_arGroupActive[0] = nPreviousLeftActive;
            }
            else
            {
                m_arGroupActive[0] = FirstTabInGroup(0).value_or(0);
            }
            m_arGroupActive[1] = nAdded;
            Focus(nAdded);
        }
        else
        {
            ShowPaneCreationFailure();
        }
    }

    void CloseActive()
    {
        ClosePane(ActivePane());
    }

    std::optional<TerminalTabPlacement> ExtractSlot(TerminalTabId tId) noexcept
    {
        const auto tPosition = IndexForId(tId);
        if (!tPosition)
        {
            return std::nullopt;
        }
        const auto tIndex = *tPosition;
        ExtractionSnapshot tSnapshot;
        tSnapshot.m_tSlot = m_arPanes[tIndex];
        tSnapshot.m_nActive = m_nActivePane;
        tSnapshot.m_arGroupActive = m_arGroupActive;
        tSnapshot.m_bSplit = m_bSplitActive;
        tSnapshot.m_nColumns = m_nColumns;
        tSnapshot.m_nWeightCount = std::min(m_arColumnWeights.size(), std::size_t{2});
        for (std::size_t nWeight = 0; nWeight < std::min(m_arColumnWeights.size(), std::size_t{2}); ++nWeight)
        {
            tSnapshot.m_arWeights[nWeight] = m_arColumnWeights[nWeight];
        }
        tSnapshot.m_arScrollFirst = m_arTabScrollFirst;
        tSnapshot.m_arReveal = m_arRevealTab;
        tSnapshot.m_nNativeId = GetDlgCtrlID(Pane(tIndex)->hwnd());
        tSnapshot.m_nSelectorId = GetDlgCtrlID(Tab(tIndex).encoding_selector);
        m_tExtractionSnapshot = tSnapshot;
        TerminalTabPlacement tPlacement{tIndex,
                                        GroupOf(tIndex),
                                        m_nActivePane == tIndex,
                                        tIndex + 1 < m_arPanes.size() ? m_arPanes[tIndex + 1].m_tId : 0};
        const auto tRemoved = Pane(tIndex);
        for (auto *&tPending : m_arRevealTab)
        {
            if (tPending == tRemoved)
            {
                tPending = nullptr;
            }
        }
        if (m_pAnimatedTab == tRemoved)
        {
            m_pAnimatedTab = nullptr;
            m_bTabMotionActive = false;
            KillTimer(m_hHwnd, tKTabMotionTimerId);
        }
        m_arPanes.erase(m_arPanes.begin() + static_cast<std::ptrdiff_t>(tIndex));
        for (auto &tSelected : m_arGroupActive)
        {
            if (tSelected == tIndex)
            {
                tSelected = m_arPanes.size();
            }
            else if (tSelected > tIndex)
            {
                --tSelected;
            }
        }
        if (m_arPanes.empty())
        {
            m_nActivePane = 0;
        }
        else if (tSnapshot.m_nActive != tIndex)
        {
            m_nActivePane = tSnapshot.m_nActive > tIndex ? tSnapshot.m_nActive - 1 : tSnapshot.m_nActive;
        }
        else if (m_bSplitActive)
        {
            m_nActivePane = FirstTabInGroup(tPlacement.group).value_or(std::min(tIndex, m_arPanes.size() - 1));
        }
        else
        {
            m_nActivePane = std::min(tIndex, m_arPanes.size() - 1);
        }
        // 事务提交前不折叠空组/重排其它控件。失败Insert回源时可还原完整分屏与选中状态。
        return tPlacement;
    }

    void ClosePane(std::size_t nActive)
    {
        if (nActive >= m_arPanes.size())
        {
            return;
        }
        CancelDrag();
        const auto tId = m_arPanes[nActive].m_tId;
        if (!m_pWorkspace->CloseTab(tId))
        {
            return;
        }
        // 只有用户真正关闭最后标签才补一个占位；Detach/Extract不走这里。
        if (m_arPanes.empty())
        {
            AppendPane();
        }
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        Layout(tRect.right, tRect.bottom);
        if (GetFocus() == m_hHwnd && !m_arPanes.empty())
        {
            SetFocus(Pane(m_nActivePane)->hwnd());
        }
    }
    void BuildElements()
    {
        m_tSurface.ClearElements();
        m_arTabHitActions.clear();
        m_arPaneTabElementIds.assign(m_arPanes.size(), 0);
        m_arTabVisibleRegions = {};
        m_arTabOverflow = {};
        m_arTabVisibleCounts = {};
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const float fScale = static_cast<float>(nDpi) / 96.0F;
        const float fWidth = static_cast<float>(std::max(0L, m_tPaneArea.right));
        const float fStripHeight = 34.0F * fScale;
        const auto tAddTab =
            [&](const std::size_t nIndex, const float fLeft, const float fTop, const float fRight, const bool bSelected)
        {
            const float fInset = 3.0F * fScale;
            const float fTabBottom = fTop + fStripHeight - 1.0F * fScale;
            const unsigned nGroup = GroupOf(nIndex);
            const int nTabId = AddTabAction({0, TabHitKind::activate, nIndex, nGroup});
            m_arPaneTabElementIds[nIndex] = nTabId;
            m_tSurface.Add({
                .id = nTabId,
                .role = detail::UiRole::file_tab,
                .bounds = detail::UiRect(fLeft, fTop + fInset, fRight, fTabBottom),
                .text = Tab(nIndex).title + (Tab(nIndex).view_state.phase == ViewPhase::Connecting     ? L" · 连接中"
                                             : Tab(nIndex).view_state.phase == ViewPhase::Disconnected ? L" · 已断开"
                                             : Tab(nIndex).view_state.phase == ViewPhase::Error        ? L" · 连接失败"
                                                                                                       : L""),
                .icon = detail::UiIcon::terminal,
                .alignment = detail::UiTextAlign::leading,
                .selected = bSelected,
                .compact_text = true,
            });
            if (fRight - fLeft >= 48.0F * fScale)
            {
                const float fCloseSize = 18.0F * fScale;
                m_tSurface.Add({
                    .id = AddTabAction({0, TabHitKind::close, nIndex, nGroup}),
                    .role = detail::UiRole::tab_close,
                    .bounds = detail::UiRect(fRight - fCloseSize - 5.0F * fScale,
                                             fTop + (fStripHeight - fCloseSize) / 2.0F,
                                             fRight - 5.0F * fScale,
                                             fTop + (fStripHeight + fCloseSize) / 2.0F),
                    .icon = detail::UiIcon::close,
                    .alignment = detail::UiTextAlign::center,
                });
            }
        };
        const auto tHasArea = [](const RECT &tRect) noexcept
        {
            return tRect.right > tRect.left && tRect.bottom > tRect.top;
        };
        const auto tAddStrip =
            [&](const unsigned nGroupId, const RECT &tGroupRect, const std::vector<std::size_t> &arTabs)
        {
            if (!tHasArea(tGroupRect) || arTabs.empty())
            {
                return;
            }
            const float fLeft = static_cast<float>(tGroupRect.left);
            const float fTop = static_cast<float>(tGroupRect.top);
            const float fRight = static_cast<float>(tGroupRect.right);
            m_tSurface.Add({
                .role = detail::UiRole::panel,
                .bounds = detail::UiRect(fLeft, fTop, fRight, fTop + fStripHeight),
            });
            const float fMargin = std::min(5.0F * fScale, (fRight - fLeft) / 8.0F);
            const float fUsableWidth = std::max(1.0F, fRight - fLeft - 2.0F * fMargin);
            const float fButtonWidth = std::min(22.0F * fScale, fUsableWidth / 4.0F);
            const float fButtonGap = std::min(2.0F * fScale, fUsableWidth / 16.0F);
            const float fArrowPairWidth = 2.0F * fButtonWidth + fButtonGap;
            const int nInnerWidth = std::max(1, static_cast<int>(fUsableWidth));
            auto tViewport = ComputeTerminalTabViewport(nInnerWidth,
                                                        detail::ScaleForDpi(78, nDpi),
                                                        detail::ScaleForDpi(147, nDpi),
                                                        detail::ScaleForDpi(2, nDpi),
                                                        static_cast<int>(fArrowPairWidth),
                                                        arTabs.size(),
                                                        m_arTabScrollFirst[nGroupId]);
            if (TerminalControl *pTarget = m_arRevealTab[nGroupId])
            {
                const auto tFound = std::ranges::find_if(arTabs,
                                                         [this, pTarget](std::size_t nIndex)
                                                         {
                                                             return Pane(nIndex) == pTarget;
                                                         });
                if (tFound != arTabs.end())
                {
                    tViewport.Reveal(static_cast<std::size_t>(tFound - arTabs.begin()), arTabs.size());
                }
                m_arRevealTab[nGroupId] = nullptr;
            }
            m_arTabScrollFirst[nGroupId] = tViewport.first;
            m_arTabOverflow[nGroupId] = tViewport.overflow;
            m_arTabVisibleCounts[nGroupId] = tViewport.count;
            const float fTabRightEdge = fRight - fMargin - (tViewport.overflow ? fArrowPairWidth : 0.0F);
            m_arTabVisibleRegions[nGroupId] = {static_cast<LONG>(fLeft + fMargin),
                                               static_cast<LONG>(fTop),
                                               static_cast<LONG>(fTabRightEdge),
                                               static_cast<LONG>(fTop + fStripHeight)};
            float fTabLeft = fLeft + fMargin;
            for (std::size_t nOrdinal = tViewport.first; nOrdinal < tViewport.first + tViewport.count; ++nOrdinal)
            {
                const std::size_t nIndex = arTabs[nOrdinal];
                if (nIndex >= m_arPanes.size() || fTabLeft >= fTabRightEdge)
                {
                    break;
                }
                const float fTabRight = std::min(fTabLeft + tViewport.tab_width, fTabRightEdge);
                tAddTab(nIndex, fTabLeft, fTop, fTabRight, nIndex == ActiveTabInGroup(GroupOf(nIndex)));
                fTabLeft = fTabRight + 2.0F * fScale;
            }
            if (tViewport.overflow)
            {
                const float fArrowsLeft = fRight - fMargin - fArrowPairWidth;
                const auto tAddArrow = [&](TabHitKind tKind, float fArrowLeft, bool bEnabled, detail::UiIcon tIcon)
                {
                    m_tSurface.Add({
                        .id = AddTabAction({0, tKind, 0, nGroupId}),
                        .role = detail::UiRole::icon_button,
                        .bounds = detail::UiRect(fArrowLeft,
                                                 fTop + 5.0F * fScale,
                                                 fArrowLeft + fButtonWidth,
                                                 fTop + fStripHeight - 5.0F * fScale),
                        .icon = tIcon,
                        .alignment = detail::UiTextAlign::center,
                        .enabled = bEnabled,
                    });
                };
                tAddArrow(TabHitKind::scroll_left, fArrowsLeft, tViewport.first > 0, detail::UiIcon::chevron_left);
                tAddArrow(TabHitKind::scroll_right,
                          fArrowsLeft + fButtonWidth + fButtonGap,
                          tViewport.first + tViewport.count < arTabs.size(),
                          detail::UiIcon::chevron);
            }
        };
        const bool bGeometryReady = !m_arPanes.empty() && m_arPaneRects.size() == m_arPanes.size();
        if (m_arPanes.empty() && m_tPaneArea.right > m_tPaneArea.left)
        {
            // 最后标签拖出后留空，不创建假会话；保留同样紧凑的标签栏作为拖回落点。
            m_tSurface.Add({.role = detail::UiRole::panel, .bounds = detail::UiRect(0.0F, 0.0F, fWidth, fStripHeight)});
        }
        if (bGeometryReady)
        {
            if (m_bSplitActive)
            {
                for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
                {
                    const auto tTabs = TabsInGroup(nGroup);
                    if (!tTabs.empty() && tHasArea(m_arPaneRects[tTabs.front()]))
                    {
                        tAddStrip(nGroup, m_arPaneRects[tTabs.front()], tTabs);
                    }
                }
            }
            else
            {
                const std::size_t nSelected = std::min(m_nActivePane, m_arPanes.size() - 1);
                if (tHasArea(m_arPaneRects[nSelected]))
                {
                    std::vector<std::size_t> arTabs(m_arPanes.size());
                    for (std::size_t nIndex = 0; nIndex < arTabs.size(); ++nIndex)
                    {
                        arTabs[nIndex] = nIndex;
                    }
                    tAddStrip(0, m_arPaneRects[nSelected], arTabs);
                }
            }
        }

        if (m_bSplitActive && !m_arPaneRects.empty())
        {
            const float fSplitter = std::max(2.0F, 2.0F * fScale);
            if (const auto tLeft = FirstTabInGroup(0))
            {
                const float fX = static_cast<float>(m_arPaneRects[*tLeft].right);
                m_tSurface.Add({
                    .role = detail::UiRole::separator,
                    .bounds = detail::UiRect(fX,
                                             static_cast<float>(m_tPaneArea.top),
                                             fX + fSplitter,
                                             static_cast<float>(m_tPaneArea.bottom)),
                });
            }
        }

        if (m_tVisibleDropZone != SplitDropZone::none)
        {
            const RECT tDrop = DropZoneRect();
            m_tSurface.Add({
                .role = detail::UiRole::separator,
                .bounds = detail::UiRect(static_cast<float>(tDrop.left),
                                         static_cast<float>(tDrop.top),
                                         static_cast<float>(tDrop.right),
                                         static_cast<float>(tDrop.bottom)),
            });
        }
        if (m_tVisibleTabInsertion)
        {
            const float fHalfWidth = std::max(1.0F, 1.5F * fScale);
            m_tSurface.Add({
                .role = detail::UiRole::tab_insert,
                .bounds = detail::UiRect(m_tVisibleTabInsertion->m_fX - fHalfWidth,
                                         m_tVisibleTabInsertion->m_fTop + 2.0F * fScale,
                                         m_tVisibleTabInsertion->m_fX + fHalfWidth,
                                         m_tVisibleTabInsertion->m_fBottom - 2.0F * fScale),
            });
        }
        if (m_tExternalDropHint)
        {
            const auto &tHint = *m_tExternalDropHint;
            float fX = 5.0F * fScale;
            float fTop = 0.0F;
            float fBottom = fStripHeight;
            bool bLocated = m_arPanes.empty();
            for (const auto &tElement : m_tSurface.elements())
            {
                const auto *pAction = ActionForId(tElement.id);
                if (!pAction || pAction->m_tKind != TabHitKind::activate ||
                    GroupOf(pAction->m_nPaneIndex) != tHint.group)
                {
                    continue;
                }
                fTop = tElement.bounds.top;
                fBottom = tElement.bounds.bottom;
                if (!tHint.before_tab_id)
                {
                    fX = tElement.bounds.right;
                    bLocated = true;
                }
                else if (m_arPanes[pAction->m_nPaneIndex].m_tId == tHint.before_tab_id)
                {
                    fX = tElement.bounds.left;
                    bLocated = true;
                    break;
                }
            }
            if (bLocated)
            {
                const float fHalfWidth = std::max(1.0F, 1.5F * fScale);
                m_tSurface.Add({.role = detail::UiRole::tab_insert,
                                .bounds = detail::UiRect(
                                    fX - fHalfWidth, fTop + 2.0F * fScale, fX + fHalfWidth, fBottom - 2.0F * fScale)});
            }
        }
        StartTabMotionIfNeeded();
        (void)fWidth;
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
        if (m_arPanes.empty() || m_nActivePane >= m_arPanes.size())
        {
            m_tSurface.SetOverlayAccent(std::nullopt);
            return;
        }
        const int nTabId = m_nActivePane < m_arPaneTabElementIds.size() ? m_arPaneTabElementIds[m_nActivePane] : 0;
        if (nTabId == 0)
        {
            m_tSurface.SetOverlayAccent(std::nullopt);
            return;
        }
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
        TerminalControl *pCurrent =
            m_arPanes.empty() || m_nActivePane >= m_arPanes.size() ? nullptr : Pane(m_nActivePane);
        if (m_pAnimatedTab != pCurrent)
        {
            m_pAnimatedTab = pCurrent;
            m_tTabMotionStart = GetTickCount64();
            m_bTabMotionActive =
                pCurrent != nullptr && m_bTabMotionEnabled && SetTimer(m_hHwnd, tKTabMotionTimerId, 16, nullptr) != 0;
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

    void Layout(int nWidth, int nHeight)
    {
        // 历史预算由整个工作区统一管理；移动窗口不改变标签总数，不能在这里按页
        // 重算/裁剪历史，否则多个独立窗口会放大上限并破坏正在搬移的回滚内容。
        if (nWidth <= 0 || nHeight <= 0)
        {
            m_tPaneArea = {};
            m_arPaneRects.clear();
            // 几何已失效，不能继续命中上一次非零尺寸的 Show() 快路径。
            m_tLastLayoutSize = {};
            m_nLastLayoutDpi = 0;
            return;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        // IsWindowVisible 会把祖先的隐藏状态算进来，不能据此判断子窗口自己的显示样式。
        // 后台状态刷新仍可更新布局，但不能 Show(true) 撤销隐藏画布的有界回收租期。
        const bool bPageVisible = (GetWindowLongPtrW(m_hHwnd, GWL_STYLE) & WS_VISIBLE) != 0;
        const auto tOwnVisible = [](HWND hWindow)
        {
            return (GetWindowLongPtrW(hWindow, GWL_STYLE) & WS_VISIBLE) != 0;
        };
        const int nPadding = detail::ScaleForDpi(10, nDpi);
        const int nGap = detail::ScaleForDpi(5, nDpi);
        const int nTabHeight = detail::ScaleForDpi(34, nDpi);
        m_tPaneArea = {0, 0, nWidth - nPadding, nHeight - nPadding};

        const int nContentWidth = std::max(0, static_cast<int>(m_tPaneArea.right - m_tPaneArea.left));
        const int nContentHeight = std::max(0, static_cast<int>(m_tPaneArea.bottom - m_tPaneArea.top));
        NormalizeGroups();
        m_arPaneRects.assign(m_arPanes.size(), RECT{});
        for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
        {
            const HWND hSelector = Tab(nIndex).encoding_selector;
            if (hSelector && tOwnVisible(hSelector))
            {
                ShowWindow(hSelector, SW_HIDE);
            }
        }
        if (!m_bSplitActive)
        {
            const std::size_t nSelected = m_arPanes.empty() ? 0 : std::min(m_nActivePane, m_arPanes.size() - 1);
            for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
            {
                const bool bShouldShow = bPageVisible && nIndex == nSelected;
                if (tOwnVisible(Pane(nIndex)->hwnd()) != bShouldShow)
                {
                    Pane(nIndex)->Show(bShouldShow);
                }
            }
            if (!m_arPanes.empty())
            {
                Pane(nSelected)->SetBounds(m_tPaneArea.left,
                                           m_tPaneArea.top + nTabHeight - 1,
                                           nContentWidth,
                                           std::max(1, nContentHeight - nTabHeight + 1));
                m_arPaneRects[nSelected] = m_tPaneArea;
                if (EncodingSelectable(nSelected) && nSelected < m_arPanes.size())
                {
                    const int nSelectorWidth = detail::ScaleForDpi(80, nDpi);
                    const int nSelectorHeight = detail::ScaleForDpi(19, nDpi);
                    const int nMargin = detail::ScaleForDpi(1, nDpi);
                    SetWindowPos(Tab(nSelected).encoding_selector,
                                 HWND_TOP,
                                 m_tPaneArea.right - nSelectorWidth - nMargin,
                                 m_tPaneArea.bottom - nSelectorHeight - nMargin,
                                 nSelectorWidth,
                                 nSelectorHeight,
                                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
            }
        }
        else
        {
            if (m_arColumnWeights.size() != 2)
            {
                m_arColumnWeights.assign(2, 1.0F);
            }
            const int nAvailable = std::max(2, nContentWidth - nGap);
            const float fLeftWeight = std::max(0.01F, m_arColumnWeights[0]);
            const float fRightWeight = std::max(0.01F, m_arColumnWeights[1]);
            const int nLeftWidth = std::clamp(static_cast<int>(nAvailable * fLeftWeight / (fLeftWeight + fRightWeight)),
                                              1,
                                              std::max(1, nAvailable - 1));
            const std::array<RECT, 2> arGroupRects{{
                {m_tPaneArea.left, m_tPaneArea.top, m_tPaneArea.left + nLeftWidth, m_tPaneArea.bottom},
                {m_tPaneArea.left + nLeftWidth + nGap, m_tPaneArea.top, m_tPaneArea.right, m_tPaneArea.bottom},
            }};
            std::array<std::size_t, 2> arSelectedTabs{ActiveTabInGroup(0), ActiveTabInGroup(1)};
            for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
            {
                for (const std::size_t nIndex : TabsInGroup(nGroup))
                {
                    m_arPaneRects[nIndex] = arGroupRects[nGroup];
                    const bool bShouldShow = nIndex == arSelectedTabs[nGroup];
                    if (!bShouldShow && tOwnVisible(Pane(nIndex)->hwnd()))
                    {
                        Pane(nIndex)->Show(false);
                    }
                }
            }
            HDWP tPositions = BeginDeferWindowPos(4);
            for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
            {
                const std::size_t nIndex = arSelectedTabs[nGroup];
                if (nIndex >= m_arPanes.size())
                {
                    continue;
                }
                const RECT &tTarget = arGroupRects[nGroup];
                tPositions = tPositions ? DeferWindowPos(tPositions,
                                                         Pane(nIndex)->hwnd(),
                                                         nullptr,
                                                         tTarget.left,
                                                         tTarget.top + nTabHeight - 1,
                                                         std::max(1L, tTarget.right - tTarget.left),
                                                         std::max(1L, tTarget.bottom - tTarget.top - nTabHeight + 1),
                                                         SWP_NOACTIVATE | SWP_NOZORDER)
                                        : nullptr;
                if (tPositions && EncodingSelectable(nIndex) && nIndex < m_arPanes.size())
                {
                    const int nSelectorWidth = detail::ScaleForDpi(80, nDpi);
                    const int nSelectorHeight = detail::ScaleForDpi(19, nDpi);
                    const int nMargin = detail::ScaleForDpi(1, nDpi);
                    tPositions = DeferWindowPos(tPositions,
                                                Tab(nIndex).encoding_selector,
                                                HWND_TOP,
                                                tTarget.right - nSelectorWidth - nMargin,
                                                tTarget.bottom - nSelectorHeight - nMargin,
                                                nSelectorWidth,
                                                nSelectorHeight,
                                                SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
            }
            // 批处理也可能在最终提交时失败，不能将未应用的分屏几何记入布局缓存。
            if (!tPositions || !EndDeferWindowPos(tPositions))
            {
                for (unsigned nGroup = 0; nGroup < 2; ++nGroup)
                {
                    const std::size_t nIndex = arSelectedTabs[nGroup];
                    if (nIndex >= m_arPanes.size())
                    {
                        continue;
                    }
                    const RECT &tTarget = arGroupRects[nGroup];
                    Pane(nIndex)->SetBounds(tTarget.left,
                                            tTarget.top + nTabHeight - 1,
                                            std::max(1L, tTarget.right - tTarget.left),
                                            std::max(1L, tTarget.bottom - tTarget.top - nTabHeight + 1));
                    if (EncodingSelectable(nIndex) && nIndex < m_arPanes.size())
                    {
                        const int nSelectorWidth = detail::ScaleForDpi(80, nDpi);
                        const int nSelectorHeight = detail::ScaleForDpi(19, nDpi);
                        const int nMargin = detail::ScaleForDpi(1, nDpi);
                        SetWindowPos(Tab(nIndex).encoding_selector,
                                     HWND_TOP,
                                     tTarget.right - nSelectorWidth - nMargin,
                                     tTarget.bottom - nSelectorHeight - nMargin,
                                     nSelectorWidth,
                                     nSelectorHeight,
                                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    }
                }
            }
            for (const std::size_t nIndex : arSelectedTabs)
            {
                if (nIndex < m_arPanes.size() && tOwnVisible(Pane(nIndex)->hwnd()) != bPageVisible)
                {
                    Pane(nIndex)->Show(bPageVisible);
                }
            }
            RedrawWindow(m_hHwnd, &m_tPaneArea, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
        }
        BuildElements();
        InvalidateRect(m_hHwnd, nullptr, FALSE);
        m_tLastLayoutSize = {nWidth, nHeight};
        m_nLastLayoutDpi = nDpi;
    }
};

TerminalPage::TerminalPage() : m_pImpl(std::make_unique<Impl>())
{
    m_pImpl->m_pOwner = this;
    m_pImpl->m_pOwnedWorkspace = std::make_unique<TerminalWorkspace>();
    m_pImpl->m_pWorkspace = m_pImpl->m_pOwnedWorkspace.get();
    m_pImpl->m_pWorkspace->SetMainPage(this);
}

TerminalPage::~TerminalPage()
{
    m_pImpl->m_pWorkspace->UnregisterMainPage(*this);
    if (m_pImpl->m_hHwnd && IsWindow(m_pImpl->m_hHwnd))
    {
        DestroyWindow(m_pImpl->m_hHwnd);
    }
}

bool TerminalPage::SetWorkspace(TerminalWorkspace &tWorkspace)
{
    if (m_pImpl->m_pWorkspace == &tWorkspace)
    {
        return true;
    }
    // 主布局已空不代表工作区为空：最后一项可能仍在独立窗口中运行。Create以后
    // 绝不替换所有者，避免销毁fallback工作区时顺带终止这些被移出的会话。
    if (m_pImpl->m_bCreateCalled || !m_pImpl->m_arPanes.empty())
    {
        return false;
    }
    m_pImpl->m_pWorkspace->UnregisterMainPage(*this);
    m_pImpl->m_pOwnedWorkspace.reset();
    m_pImpl->m_pWorkspace = &tWorkspace;
    m_pImpl->m_pWorkspace->SetMainPage(this);
    return true;
}

TerminalWorkspace &TerminalPage::workspace() noexcept
{
    return *m_pImpl->m_pWorkspace;
}

const TerminalWorkspace &TerminalPage::workspace() const noexcept
{
    return *m_pImpl->m_pWorkspace;
}

bool TerminalPage::Create(HWND hParent, HINSTANCE instance)
{
    m_pImpl->m_bCreateCalled = true;
    m_pImpl->m_hInstance = instance;
    if (!RegisterPageClass(instance, &Impl::WindowProc) || !RegisterResizeGuideClass(instance) ||
        !selector::RegisterClass(instance))
    {
        return false;
    }
    m_pImpl->m_hHwnd = CreateWindowExW(0,
                                       chKTerminalPageClass,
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
    if (!m_pImpl->m_hHwnd || !m_pImpl->m_tSurface.Initialize(m_pImpl->m_hHwnd))
    {
        return false;
    }
    m_pImpl->RecreateSelectorFont();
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
    m_pImpl->m_hTabTooltip = CreateWindowExW(WS_EX_TOPMOST,
                                             TOOLTIPS_CLASSW,
                                             nullptr,
                                             WS_POPUP | TTS_ALWAYSTIP,
                                             CW_USEDEFAULT,
                                             CW_USEDEFAULT,
                                             CW_USEDEFAULT,
                                             CW_USEDEFAULT,
                                             m_pImpl->m_hHwnd,
                                             nullptr,
                                             instance,
                                             nullptr);
    if (m_pImpl->m_hTabTooltip)
    {
        TOOLINFOW tTool{sizeof(tTool)};
        tTool.uFlags = TTF_IDISHWND | TTF_SUBCLASS | TTF_TRANSPARENT;
        tTool.hwnd = m_pImpl->m_hHwnd;
        tTool.uId = reinterpret_cast<UINT_PTR>(m_pImpl->m_hHwnd);
        tTool.lpszText = LPSTR_TEXTCALLBACKW;
        SendMessageW(m_pImpl->m_hTabTooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tTool));
        SendMessageW(m_pImpl->m_hTabTooltip,
                     TTM_SETMAXTIPWIDTH,
                     0,
                     detail::ScaleForDpi(480, detail::WindowDpi(m_pImpl->m_hHwnd)));
    }
    m_pImpl->BuildPanes();
    return !m_pImpl->m_arPanes.empty();
}

void TerminalPage::SetBounds(int nX, int nY, int nWidth, int nHeight)
{
    detail::SetChildBounds(m_pImpl->m_hHwnd, nX, nY, nWidth, nHeight);
}

void TerminalPage::Show(bool bVisible)
{
    const bool bAlreadyVisible = (GetWindowLongPtrW(m_pImpl->m_hHwnd, GWL_STYLE) & WS_VISIBLE) != 0;
    if (bAlreadyVisible == bVisible)
    {
        return;
    }
    if (!bVisible)
    {
        m_pImpl->CancelDrag();
        m_pImpl->m_tSurface.CancelPointer();
        // 只为切走时的活动1–2个画布提供短租约；隐藏标签不累积位图，4K等超额
        // 画布直接释放。总预算独立于标签数量，计时到期自动归还，不保留空闲线程。
        std::size_t nRemainingBufferBytes = 16U * 1024U * 1024U;
        for (std::size_t nIndex = 0; nIndex < m_pImpl->m_arPanes.size(); ++nIndex)
        {
            nRemainingBufferBytes -= m_pImpl->Pane(nIndex)->HideForPageSwitch(nRemainingBufferBytes);
        }
        ShowWindow(m_pImpl->m_hHwnd, SW_HIDE);
        return;
    }
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    if (m_pImpl->m_tLastLayoutSize.cx != tRect.right || m_pImpl->m_tLastLayoutSize.cy != tRect.bottom ||
        m_pImpl->m_nLastLayoutDpi != detail::WindowDpi(m_pImpl->m_hHwnd))
    {
        m_pImpl->Layout(tRect.right, tRect.bottom);
    }
    // 离页只隐藏画布，不丢弃布局；同尺寸返回只恢复当前组的活动标签，避免遍历全部标签。
    const auto tRestore = [&](std::size_t nIndex)
    {
        if (nIndex < m_pImpl->m_arPanes.size())
        {
            m_pImpl->Pane(nIndex)->Show(true);
        }
    };
    if (m_pImpl->m_bSplitActive)
    {
        tRestore(m_pImpl->ActiveTabInGroup(0));
        tRestore(m_pImpl->ActiveTabInGroup(1));
    }
    else
    {
        tRestore(m_pImpl->m_nActivePane);
    }
    ShowWindow(m_pImpl->m_hHwnd, SW_SHOW);
    RedrawWindow(m_pImpl->m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
}

void TerminalPage::ApplyTheme()
{
    detail::ApplyThemeToWindowTree(m_pImpl->m_hHwnd);
    for (std::size_t nIndex = 0; nIndex < m_pImpl->m_arPanes.size(); ++nIndex)
    {
        m_pImpl->Pane(nIndex)->ApplyTheme();
        const HWND hSelector = m_pImpl->Tab(nIndex).encoding_selector;
        detail::ApplySelfDrawnTheme(hSelector);
        InvalidateRect(hSelector, nullptr, TRUE);
    }
    m_pImpl->BuildElements();
    RedrawWindow(m_pImpl->m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void TerminalPage::AddServer(std::string sServerId,
                             std::wstring sDisplayName,
                             std::wstring sTabName,
                             const bool bFixedFirst)
{
    if (sServerId.empty())
    {
        return;
    }
    m_pImpl->m_arServerIds.push_back(std::move(sServerId));
    m_pImpl->m_arServerTabNames.push_back(sTabName.empty() ? std::move(sDisplayName) : std::move(sTabName));
    m_pImpl->m_arServerFixedFirst.push_back(bFixedFirst);
    if (!m_pImpl->m_nSelectedServer)
    {
        m_pImpl->m_nSelectedServer = 0;
    }
    m_pImpl->BuildElements();
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
}

void TerminalPage::ClearServers()
{
    m_pImpl->m_arServerIds.clear();
    m_pImpl->m_arServerTabNames.clear();
    m_pImpl->m_arServerFixedFirst.clear();
    m_pImpl->m_nSelectedServer.reset();
    m_pImpl->BuildElements();
    InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
}

bool TerminalPage::ActivateServer(const std::string_view sServerId)
{
    const auto tFound = std::find(m_pImpl->m_arServerIds.begin(), m_pImpl->m_arServerIds.end(), sServerId);
    if (tFound == m_pImpl->m_arServerIds.end())
    {
        return false;
    }
    m_pImpl->m_nSelectedServer = static_cast<std::size_t>(std::distance(m_pImpl->m_arServerIds.begin(), tFound));
    return m_pImpl->ActivateSelectedServer();
}

void TerminalPage::SetPaneViewState(TerminalControl &tPane, ViewState tState)
{
    const auto tIndex = m_pImpl->IndexForPane(&tPane);
    if (tIndex >= m_pImpl->m_arPanes.size())
    {
        return;
    }
    m_pImpl->Tab(tIndex).view_state = std::move(tState);
    m_pImpl->BuildElements();
    m_pImpl->InvalidateTabStrip();
}

void TerminalPage::SetServerActivatedCallback(ServerActivatedCallback tCallback)
{
    m_pImpl->m_tServerActivated = std::move(tCallback);
}

void TerminalPage::SetPaneClosingCallback(PaneClosingCallback tCallback)
{
    m_pImpl->m_pWorkspace->SetClosingCallback(
        tCallback ? TerminalWorkspace::TabCallback(
                        [tCallback = std::move(tCallback)](TerminalTabId tId, TerminalControl &)
                        {
                            tCallback(tId);
                        })
                  : TerminalWorkspace::TabCallback{});
}

void TerminalPage::SetPaneCreatedCallback(PaneCreatedCallback tCallback)
{
    m_pImpl->m_pWorkspace->SetCreatedCallback(std::move(tCallback));
}

void TerminalPage::AddHorizontalPane()
{
    m_pImpl->AddHorizontal();
}

void TerminalPage::CloseActivePane()
{
    m_pImpl->CloseActive();
}

void TerminalPage::FocusPane(std::size_t nIndex)
{
    m_pImpl->Focus(nIndex);
}

bool TerminalPage::HandleMouseWheel(WPARAM nKeysAndDelta, LPARAM nScreenPoint)
{
    return m_pImpl->RouteMouseWheel(nKeysAndDelta, nScreenPoint);
}

std::size_t TerminalPage::active_pane_index() const noexcept
{
    return m_pImpl->ActivePane();
}

std::size_t TerminalPage::pane_count() const noexcept
{
    return m_pImpl->m_arPanes.size();
}

TerminalControl *TerminalPage::pane_at(std::size_t nIndex) noexcept
{
    return nIndex < m_pImpl->m_arPanes.size() ? m_pImpl->Pane(nIndex) : nullptr;
}

const TerminalControl *TerminalPage::pane_at(std::size_t nIndex) const noexcept
{
    return nIndex < m_pImpl->m_arPanes.size() ? m_pImpl->Pane(nIndex) : nullptr;
}

TerminalTabId TerminalPage::tab_id_at(std::size_t nIndex) const noexcept
{
    return nIndex < m_pImpl->m_arPanes.size() ? m_pImpl->m_arPanes[nIndex].m_tId : 0;
}

TerminalControl *TerminalPage::pane_by_id(TerminalTabId tId) noexcept
{
    const auto tIndex = m_pImpl->IndexForId(tId);
    return tIndex ? m_pImpl->Pane(*tIndex) : nullptr;
}

const TerminalControl *TerminalPage::pane_by_id(TerminalTabId tId) const noexcept
{
    const auto tIndex = m_pImpl->IndexForId(tId);
    return tIndex ? m_pImpl->Pane(*tIndex) : nullptr;
}

bool TerminalPage::PrepareTabMove(TerminalTabId tId)
{
    if (!m_pImpl->IndexForId(tId))
    {
        return false;
    }
    try
    {
        m_pImpl->CancelDrag();
        m_pImpl->m_tSurface.CancelPointer();
        ClearExternalDropHint();
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool TerminalPage::PrepareTabInsert()
{
    if (m_pImpl->m_nNextNativeControlId > std::numeric_limits<int>::max() - 2 ||
        m_pImpl->m_nNextTabActionId > std::numeric_limits<int>::max() - 2)
    {
        return false;
    }
    try
    {
        const auto tCount = m_pImpl->m_arPanes.size() + 1;
        m_pImpl->m_arPanes.reserve(tCount);
        m_pImpl->m_arPaneRects.reserve(tCount);
        m_pImpl->m_arPaneTabElementIds.reserve(tCount);
        m_pImpl->m_arTabHitActions.reserve(tCount * 2 + 4);
        m_pImpl->m_arColumnWeights.reserve(2);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::optional<TerminalTabPlacement> TerminalPage::ExtractTabSlot(TerminalTabId tId) noexcept
{
    return m_pImpl->ExtractSlot(tId);
}

bool TerminalPage::InsertTabSlot(TerminalTabId tId, const TerminalTabPlacement &tPlacement) noexcept
{
    auto *pTab = m_pImpl->m_pWorkspace->FindTab(tId);
    if (!pTab || !pTab->control || !IsWindow(pTab->control->hwnd()) || !IsWindow(pTab->encoding_selector) ||
        m_pImpl->IndexForId(tId) || m_pImpl->m_arPanes.size() == m_pImpl->m_arPanes.capacity())
    {
        return false;
    }
    const bool bRestoring = m_pImpl->m_tExtractionSnapshot && m_pImpl->m_tExtractionSnapshot->m_tSlot.m_tId == tId;
    std::size_t nIndex = std::min(tPlacement.index, m_pImpl->m_arPanes.size());
    if (!bRestoring && tPlacement.before_tab_id)
    {
        const auto tBefore = m_pImpl->IndexForId(tPlacement.before_tab_id);
        if (!tBefore)
        {
            return false;
        }
        nIndex = *tBefore;
    }
    const int nNativeId = bRestoring ? m_pImpl->m_tExtractionSnapshot->m_nNativeId : m_pImpl->m_nNextNativeControlId;
    const int nSelectorId = bRestoring ? m_pImpl->m_tExtractionSnapshot->m_nSelectorId : nNativeId + 1;
    if (!bRestoring && (nNativeId > std::numeric_limits<int>::max() - 2 ||
                        m_pImpl->m_nNextTabActionId > std::numeric_limits<int>::max() - 2))
    {
        return false;
    }
    SetLastError(ERROR_SUCCESS);
    if (!SetWindowLongPtrW(pTab->control->hwnd(), GWLP_ID, nNativeId) && GetLastError() != ERROR_SUCCESS)
    {
        return false;
    }
    SetLastError(ERROR_SUCCESS);
    if (!SetWindowLongPtrW(pTab->encoding_selector, GWLP_ID, nSelectorId) && GetLastError() != ERROR_SUCCESS)
    {
        return false;
    }
    Impl::PageTab tSlot{
        tId, std::min(tPlacement.group, 1U), {m_pImpl->m_nNextTabActionId, m_pImpl->m_nNextTabActionId + 1}};
    if (bRestoring)
    {
        tSlot = m_pImpl->m_tExtractionSnapshot->m_tSlot;
    }
    // PrepareTabInsert/原vector的保留容量保证此处纯提交不分配；布局重画放到事务结束后。
    m_pImpl->m_arPanes.insert(m_pImpl->m_arPanes.begin() + static_cast<std::ptrdiff_t>(nIndex), tSlot);
    if (bRestoring)
    {
        const auto tSnapshot = *m_pImpl->m_tExtractionSnapshot;
        m_pImpl->m_nActivePane = tSnapshot.m_nActive;
        m_pImpl->m_arGroupActive = tSnapshot.m_arGroupActive;
        m_pImpl->m_bSplitActive = tSnapshot.m_bSplit;
        m_pImpl->m_nColumns = tSnapshot.m_nColumns;
        m_pImpl->m_arColumnWeights.assign(tSnapshot.m_arWeights.begin(),
                                          tSnapshot.m_arWeights.begin() + tSnapshot.m_nWeightCount);
        m_pImpl->m_arTabScrollFirst = tSnapshot.m_arScrollFirst;
        m_pImpl->m_arRevealTab = tSnapshot.m_arReveal;
        m_pImpl->m_tExtractionSnapshot.reset();
    }
    else
    {
        for (auto &tSelected : m_pImpl->m_arGroupActive)
        {
            if (tSelected >= nIndex)
            {
                ++tSelected;
            }
        }
        if (m_pImpl->m_nActivePane >= nIndex)
        {
            ++m_pImpl->m_nActivePane;
        }
        if (tPlacement.was_active || m_pImpl->m_arPanes.size() == 1)
        {
            m_pImpl->m_nActivePane = nIndex;
            m_pImpl->m_arGroupActive[tSlot.m_nGroup] = nIndex;
        }
        m_pImpl->m_nNextNativeControlId += 2;
        m_pImpl->m_nNextTabActionId += 2;
        m_pImpl->RequestReveal(nIndex);
    }
    SendMessageW(pTab->encoding_selector, WM_SETFONT, reinterpret_cast<WPARAM>(m_pImpl->m_hSelectorFont), FALSE);
    SendMessageW(
        pTab->encoding_selector, CB_SETITEMHEIGHT, 0, detail::ScaleForDpi(19, detail::WindowDpi(m_pImpl->m_hHwnd)));
    return true;
}

std::optional<TerminalTabPlacement> TerminalPage::PlacementForTab(TerminalTabId tId) const noexcept
{
    const auto tIndex = m_pImpl->IndexForId(tId);
    if (!tIndex)
    {
        return std::nullopt;
    }
    return TerminalTabPlacement{*tIndex, m_pImpl->GroupOf(*tIndex), m_pImpl->m_nActivePane == *tIndex, tId};
}

std::optional<MainTabDropTarget> TerminalPage::DropTargetAtScreen(POINT tScreen) const
{
    if (!m_pImpl->m_hHwnd || !IsWindowVisible(m_pImpl->m_hHwnd) || IsIconic(GetAncestor(m_pImpl->m_hHwnd, GA_ROOT)))
    {
        return std::nullopt;
    }
    ScreenToClient(m_pImpl->m_hHwnd, &tScreen);
    const LONG nStripHeight = detail::ScaleForDpi(34, detail::WindowDpi(m_pImpl->m_hHwnd));
    if (m_pImpl->m_arPanes.empty())
    {
        RECT tClient{};
        GetClientRect(m_pImpl->m_hHwnd, &tClient);
        return tScreen.x >= 0 && tScreen.x < tClient.right && tScreen.y >= 0 &&
                       tScreen.y < std::min(tClient.bottom, nStripHeight)
                   ? std::optional<MainTabDropTarget>(MainTabDropTarget{})
                   : std::nullopt;
    }
    for (unsigned nGroup = 0; nGroup < (m_pImpl->m_bSplitActive ? 2U : 1U); ++nGroup)
    {
        const RECT &tRegion = m_pImpl->m_arTabVisibleRegions[nGroup];
        if (!PtInRect(&tRegion, tScreen))
        {
            continue;
        }
        MainTabDropTarget tTarget{nGroup, 0};
        for (const auto &tElement : m_pImpl->m_tSurface.elements())
        {
            const auto *pAction = m_pImpl->ActionForId(tElement.id);
            if (!pAction || pAction->m_tKind != TabHitKind::activate || pAction->m_nGroup != nGroup)
            {
                continue;
            }
            if (tScreen.x < (tElement.bounds.left + tElement.bounds.right) / 2.0F)
            {
                tTarget.before_tab_id = m_pImpl->m_arPanes[pAction->m_nPaneIndex].m_tId;
                break;
            }
        }
        return tTarget;
    }
    return std::nullopt;
}

bool TerminalPage::HitMainTabStrip(POINT tScreen, TerminalTabPlacement &tPlacement) const
{
    const auto tTarget = DropTargetAtScreen(tScreen);
    if (!tTarget)
    {
        return false;
    }
    tPlacement = {m_pImpl->m_arPanes.size(), tTarget->group, true, tTarget->before_tab_id};
    if (tTarget->before_tab_id)
    {
        tPlacement.index = *m_pImpl->IndexForId(tTarget->before_tab_id);
    }
    else
    {
        for (std::size_t nIndex = 0; nIndex < m_pImpl->m_arPanes.size(); ++nIndex)
        {
            if (m_pImpl->GroupOf(nIndex) == tTarget->group)
            {
                tPlacement.index = nIndex + 1;
            }
        }
    }
    return true;
}

void TerminalPage::SetExternalDropHint(const MainTabDropTarget &tTarget)
{
    if (m_pImpl->m_tExternalDropHint && m_pImpl->m_tExternalDropHint->group == tTarget.group &&
        m_pImpl->m_tExternalDropHint->before_tab_id == tTarget.before_tab_id)
    {
        return;
    }
    m_pImpl->m_tExternalDropHint = tTarget;
    m_pImpl->BuildElements();
    m_pImpl->InvalidateTabStrip();
}

void TerminalPage::ClearExternalDropHint()
{
    if (!m_pImpl->m_tExternalDropHint)
    {
        return;
    }
    m_pImpl->m_tExternalDropHint.reset();
    m_pImpl->BuildElements();
    m_pImpl->InvalidateTabStrip();
}

void TerminalPage::RefreshTabs()
{
    m_pImpl->m_tExtractionSnapshot.reset();
    RECT tBounds{};
    if (m_pImpl->m_hHwnd && GetClientRect(m_pImpl->m_hHwnd, &tBounds))
    {
        m_pImpl->Layout(tBounds.right, tBounds.bottom);
    }
}

void TerminalPage::RevealTab(TerminalTabId tId)
{
    const auto tIndex = m_pImpl->IndexForId(tId);
    if (tIndex)
    {
        m_pImpl->Focus(*tIndex);
    }
}

HWND TerminalPage::hwnd() const noexcept
{
    return m_pImpl->m_hHwnd;
}

} // namespace SLink::ui
