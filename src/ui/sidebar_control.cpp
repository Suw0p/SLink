// 服务器侧栏自绘窗口类实现，提供虚拟行、实时过滤、键鼠命中和统一选择态。
#include "ui/sidebar_control.hpp"

#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <commctrl.h>
#include <string>
#include <uxtheme.h>
#include <vector>
#include <windowsx.h>

namespace SLink::ui::sidebar
{
namespace
{

constexpr UINT nKGetScrollOffsetMessage = WM_APP + 0x153;
constexpr UINT nKSetScrollOffsetMessage = WM_APP + 0x154;

struct TItem
{
    std::wstring text;
    LPARAM m_nData{};
    int m_nImage{-1};
};

struct TState
{
    HWND m_hWindow{};
    HWND m_hParent{};
    int m_nControlId{};
    HFONT m_hFont{};
    HIMAGELIST m_tImages{};
    std::vector<TItem> m_arItems;
    int m_nSelected{-1};
    int m_nHover{-1};
    int m_nScrollY{};
    int m_nItemHeight{40};
};

struct TPaintResources
{
    COLORREF m_tPanelColor{CLR_INVALID};
    COLORREF m_tPanelAltColor{CLR_INVALID};
    COLORREF m_tSelectedColor{CLR_INVALID};
    COLORREF m_tHoverColor{CLR_INVALID};
    COLORREF m_tBorderColor{CLR_INVALID};
    HBRUSH m_hPanel{};
    HBRUSH m_hPanelAlt{};
    HBRUSH m_hSelected{};
    HBRUSH m_hHover{};
    HPEN m_hBorder{};

    ~TPaintResources()
    {
        Reset();
    }

    void Reset() noexcept
    {
        if (m_hPanel)
        {
            DeleteObject(m_hPanel);
        }
        if (m_hPanelAlt)
        {
            DeleteObject(m_hPanelAlt);
        }
        if (m_hSelected)
        {
            DeleteObject(m_hSelected);
        }
        if (m_hHover)
        {
            DeleteObject(m_hHover);
        }
        if (m_hBorder)
        {
            DeleteObject(m_hBorder);
        }
        m_hPanel = m_hPanelAlt = m_hSelected = m_hHover = nullptr;
        m_hBorder = nullptr;
    }

    void Ensure()
    {
        if (m_hPanel && m_tPanelColor == theme::kPanelColor && m_tPanelAltColor == theme::kPanelAltColor &&
            m_tSelectedColor == theme::kSelectedRowColor && m_tHoverColor == theme::kPanelHoverColor &&
            m_tBorderColor == theme::kBorderColor)
        {
            return;
        }
        Reset();
        m_tPanelColor = theme::kPanelColor;
        m_tPanelAltColor = theme::kPanelAltColor;
        m_tSelectedColor = theme::kSelectedRowColor;
        m_tHoverColor = theme::kPanelHoverColor;
        m_tBorderColor = theme::kBorderColor;
        m_hPanel = CreateSolidBrush(m_tPanelColor);
        m_hPanelAlt = CreateSolidBrush(m_tPanelAltColor);
        m_hSelected = CreateSolidBrush(m_tSelectedColor);
        m_hHover = CreateSolidBrush(m_tHoverColor);
        m_hBorder = CreatePen(PS_SOLID, 1, m_tBorderColor);
    }

    HBRUSH RowBrush(bool bIsSelected, bool bIsHovered) const noexcept
    {
        return bIsSelected ? m_hSelected : bIsHovered ? m_hHover : m_hPanel;
    }
};

TPaintResources &SharedPaintResources()
{
    static TPaintResources tResources;
    tResources.Ensure();
    return tResources;
}

TState *GetState(HWND hWindow)
{
    return reinterpret_cast<TState *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
}

int Scale(HWND hWindow, int nValue)
{
    return detail::ScaleForDpi(nValue, detail::WindowDpi(hWindow));
}

HTREEITEM ItemHandle(int nIndex)
{
    return nIndex < 0 ? nullptr : reinterpret_cast<HTREEITEM>(static_cast<INT_PTR>(nIndex + 1));
}

int ItemIndex(HTREEITEM item)
{
    if (!item || item == TVI_ROOT || item == TVI_FIRST || item == TVI_LAST || item == TVI_SORT)
    {
        return -1;
    }
    return static_cast<int>(reinterpret_cast<INT_PTR>(item)) - 1;
}

int ContentHeight(const TState &tState)
{
    return static_cast<int>(tState.m_arItems.size()) * tState.m_nItemHeight;
}

int MaximumScroll(const TState &tState)
{
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    return std::max(0, ContentHeight(tState) - static_cast<int>(tClient.bottom - tClient.top));
}

void ClampScroll(TState &tState)
{
    tState.m_nScrollY = std::clamp(tState.m_nScrollY, 0, MaximumScroll(tState));
}

RECT ItemRect(const TState &tState, int nIndex)
{
    const int nGap = Scale(tState.m_hWindow, 4);
    const int nTop = nIndex * tState.m_nItemHeight - tState.m_nScrollY + nGap / 2;
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    const int nScrollbar = MaximumScroll(tState) > 0 ? Scale(tState.m_hWindow, 8) : 0;
    return {
        tClient.left + Scale(tState.m_hWindow, 2),
        nTop,
        std::max(tClient.left + Scale(tState.m_hWindow, 3), tClient.right - Scale(tState.m_hWindow, 2) - nScrollbar),
        nTop + tState.m_nItemHeight - nGap};
}

int HitItem(const TState &tState, POINT tPoint)
{
    if (tPoint.y < 0)
    {
        return -1;
    }
    const int nIndex = (tPoint.y + tState.m_nScrollY) / tState.m_nItemHeight;
    if (nIndex < 0 || nIndex >= static_cast<int>(tState.m_arItems.size()))
    {
        return -1;
    }
    const RECT tRect = ItemRect(tState, nIndex);
    return PtInRect(&tRect, tPoint) ? nIndex : -1;
}

void NotifySimple(const TState &tState, UINT nCode)
{
    NMHDR tNotification{};
    tNotification.hwndFrom = tState.m_hWindow;
    tNotification.idFrom = static_cast<UINT_PTR>(tState.m_nControlId);
    tNotification.code = nCode;
    SendMessageW(tState.m_hParent, WM_NOTIFY, tNotification.idFrom, reinterpret_cast<LPARAM>(&tNotification));
}

void NotifySelectionChanged(const TState &tState, int nOldIndex, int nNewIndex)
{
    NMTREEVIEWW tNotification{};
    tNotification.hdr.hwndFrom = tState.m_hWindow;
    tNotification.hdr.idFrom = static_cast<UINT_PTR>(tState.m_nControlId);
    tNotification.hdr.code = TVN_SELCHANGEDW;
    tNotification.itemOld.hItem = ItemHandle(nOldIndex);
    tNotification.itemNew.hItem = ItemHandle(nNewIndex);
    if (nOldIndex >= 0 && nOldIndex < static_cast<int>(tState.m_arItems.size()))
    {
        tNotification.itemOld.lParam = tState.m_arItems[nOldIndex].m_nData;
    }
    if (nNewIndex >= 0 && nNewIndex < static_cast<int>(tState.m_arItems.size()))
    {
        tNotification.itemNew.lParam = tState.m_arItems[nNewIndex].m_nData;
    }
    SendMessageW(tState.m_hParent, WM_NOTIFY, tNotification.hdr.idFrom, reinterpret_cast<LPARAM>(&tNotification));
}

void Select(TState &tState, int nIndex, bool bNotify = true)
{
    if (nIndex < 0 || nIndex >= static_cast<int>(tState.m_arItems.size()))
    {
        nIndex = -1;
    }
    if (tState.m_nSelected == nIndex)
    {
        return;
    }
    const int nOld = tState.m_nSelected;
    tState.m_nSelected = nIndex;
    InvalidateRect(tState.m_hWindow, nullptr, FALSE);
    if (bNotify)
    {
        NotifySelectionChanged(tState, nOld, nIndex);
    }
}

void EnsureVisible(TState &tState, int nIndex)
{
    if (nIndex < 0 || nIndex >= static_cast<int>(tState.m_arItems.size()))
    {
        return;
    }
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    const int nTop = nIndex * tState.m_nItemHeight;
    const int nBottom = nTop + tState.m_nItemHeight;
    if (nTop < tState.m_nScrollY)
    {
        tState.m_nScrollY = nTop;
    }
    else if (nBottom > tState.m_nScrollY + tClient.bottom)
    {
        tState.m_nScrollY = nBottom - tClient.bottom;
    }
    ClampScroll(tState);
}

void Draw(TState &tState, HDC hTarget, const RECT &tClient)
{
    TPaintResources &tResources = SharedPaintResources();
    HDC hDc = hTarget;
    HPAINTBUFFER hPaintBuffer = BeginBufferedPaint(hTarget, &tClient, BPBF_COMPATIBLEBITMAP, nullptr, &hDc);
    if (!hPaintBuffer)
    {
        hDc = hTarget;
    }

    FillRect(hDc, &tClient, tResources.m_hPanel);
    const HGDIOBJ hOldFont = tState.m_hFont ? SelectObject(hDc, tState.m_hFont) : nullptr;
    SetBkMode(hDc, TRANSPARENT);
    SetTextColor(hDc, theme::kTextColor);

    const int nFirst = std::max(0, tState.m_nScrollY / tState.m_nItemHeight);
    const int nVisible = std::max(1, static_cast<int>(tClient.bottom - tClient.top) / tState.m_nItemHeight + 2);
    const int nLast = std::min(static_cast<int>(tState.m_arItems.size()), nFirst + nVisible);
    for (int nIndex = nFirst; nIndex < nLast; ++nIndex)
    {
        const RECT tRow = ItemRect(tState, nIndex);
        const bool bSelected = nIndex == tState.m_nSelected;
        const bool bHovered = nIndex == tState.m_nHover;
        if (bSelected || bHovered)
        {
            const HGDIOBJ hOldBrush = SelectObject(hDc, tResources.RowBrush(bSelected, bHovered));
            const HGDIOBJ hOldPen = SelectObject(hDc, GetStockObject(NULL_PEN));
            const int nRadius = Scale(tState.m_hWindow, 8);
            RoundRect(hDc, tRow.left, tRow.top, tRow.right, tRow.bottom, nRadius, nRadius);
            SelectObject(hDc, hOldPen);
            SelectObject(hDc, hOldBrush);
        }

        RECT tText = tRow;
        tText.left += Scale(tState.m_hWindow, 12);
        tText.right -= Scale(tState.m_hWindow, 9);
        if (tState.m_tImages && tState.m_arItems[nIndex].m_nImage >= 0)
        {
            int nIconWidth = Scale(tState.m_hWindow, 16);
            int nIconHeight = nIconWidth;
            ImageList_GetIconSize(tState.m_tImages, &nIconWidth, &nIconHeight);
            const int nIconY = tRow.top + std::max(0, static_cast<int>(tRow.bottom - tRow.top) - nIconHeight) / 2;
            ImageList_Draw(
                tState.m_tImages, tState.m_arItems[nIndex].m_nImage, hDc, tText.left, nIconY, ILD_TRANSPARENT);
            tText.left += nIconWidth + Scale(tState.m_hWindow, 6);
        }
        DrawTextW(hDc,
                  tState.m_arItems[nIndex].text.c_str(),
                  -1,
                  &tText,
                  DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    const int nMaximum = MaximumScroll(tState);
    if (nMaximum > 0)
    {
        const int nWidth = Scale(tState.m_hWindow, 8);
        RECT tTrack{tClient.right - nWidth, tClient.top, tClient.right, tClient.bottom};
        const int nTrackHeight = std::max(1, static_cast<int>(tTrack.bottom - tTrack.top));
        const int nContentHeight = std::max(1, ContentHeight(tState));
        const int nThumbHeight =
            std::clamp(MulDiv(nTrackHeight, nTrackHeight, nContentHeight), Scale(tState.m_hWindow, 18), nTrackHeight);
        const int nTravel = std::max(0, nTrackHeight - nThumbHeight);
        const int nOffset = nMaximum > 0 ? MulDiv(tState.m_nScrollY, nTravel, nMaximum) : 0;
        RECT tThumb{
            tTrack.left + 1, tTrack.top + nOffset + 1, tTrack.right - 1, tTrack.top + nOffset + nThumbHeight - 1};
        FillRect(hDc, &tTrack, tResources.m_hPanelAlt);
        const HGDIOBJ hOldBrush = SelectObject(hDc, tResources.m_hHover);
        const HGDIOBJ hOldPen = SelectObject(hDc, GetStockObject(NULL_PEN));
        const int nRadius = Scale(tState.m_hWindow, 5);
        RoundRect(hDc, tThumb.left, tThumb.top, tThumb.right, tThumb.bottom, nRadius, nRadius);
        SelectObject(hDc, hOldPen);
        SelectObject(hDc, hOldBrush);
    }

    const HGDIOBJ hOldPen = SelectObject(hDc, tResources.m_hBorder);
    MoveToEx(hDc, tClient.right - 1, tClient.top, nullptr);
    LineTo(hDc, tClient.right - 1, tClient.bottom);
    SelectObject(hDc, hOldPen);
    if (hOldFont)
    {
        SelectObject(hDc, hOldFont);
    }
    if (hPaintBuffer)
    {
        EndBufferedPaint(hPaintBuffer, TRUE);
    }
}

LRESULT WindowMessage(TState &tState, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    switch (nMessage)
    {
    case TVM_DELETEITEM:
        if (reinterpret_cast<HTREEITEM>(nLparam) == TVI_ROOT)
        {
            tState.m_arItems.clear();
            tState.m_nSelected = -1;
            tState.m_nHover = -1;
            tState.m_nScrollY = 0;
            InvalidateRect(tState.m_hWindow, nullptr, FALSE);
            return TRUE;
        }
        return FALSE;
    case TVM_INSERTITEMW:
    {
        const auto *pInsert = reinterpret_cast<const TVINSERTSTRUCTW *>(nLparam);
        if (!pInsert)
        {
            return 0;
        }
        TItem tItem;
        if ((pInsert->item.mask & TVIF_TEXT) != 0 && pInsert->item.pszText)
        {
            tItem.text = pInsert->item.pszText;
        }
        if ((pInsert->item.mask & TVIF_PARAM) != 0)
        {
            tItem.m_nData = pInsert->item.lParam;
        }
        if ((pInsert->item.mask & TVIF_IMAGE) != 0)
        {
            tItem.m_nImage = pInsert->item.iImage;
        }
        tState.m_arItems.push_back(std::move(tItem));
        ClampScroll(tState);
        InvalidateRect(tState.m_hWindow, nullptr, FALSE);
        return reinterpret_cast<LRESULT>(ItemHandle(static_cast<int>(tState.m_arItems.size()) - 1));
    }
    case TVM_GETITEMW:
    {
        auto *pItem = reinterpret_cast<TVITEMW *>(nLparam);
        const int nIndex = pItem ? ItemIndex(pItem->hItem) : -1;
        if (!pItem || nIndex < 0 || nIndex >= static_cast<int>(tState.m_arItems.size()))
        {
            return FALSE;
        }
        if ((pItem->mask & TVIF_PARAM) != 0)
        {
            pItem->lParam = tState.m_arItems[nIndex].m_nData;
        }
        if ((pItem->mask & TVIF_TEXT) != 0 && pItem->pszText && pItem->cchTextMax > 0)
        {
            wcsncpy_s(pItem->pszText,
                      static_cast<std::size_t>(pItem->cchTextMax),
                      tState.m_arItems[nIndex].text.c_str(),
                      _TRUNCATE);
        }
        return TRUE;
    }
    case TVM_GETNEXTITEM:
        if (nWparam == TVGN_CARET)
        {
            return reinterpret_cast<LRESULT>(ItemHandle(tState.m_nSelected));
        }
        if (nWparam == TVGN_ROOT)
        {
            return reinterpret_cast<LRESULT>(tState.m_arItems.empty() ? nullptr : ItemHandle(0));
        }
        if (nWparam == TVGN_NEXT)
        {
            const int nIndex = ItemIndex(reinterpret_cast<HTREEITEM>(nLparam));
            return reinterpret_cast<LRESULT>(nIndex >= 0 && nIndex + 1 < static_cast<int>(tState.m_arItems.size())
                                                 ? ItemHandle(nIndex + 1)
                                                 : nullptr);
        }
        return 0;
    case TVM_SELECTITEM:
        if (nWparam == TVGN_CARET)
        {
            Select(tState, ItemIndex(reinterpret_cast<HTREEITEM>(nLparam)));
            EnsureVisible(tState, tState.m_nSelected);
            return TRUE;
        }
        return FALSE;
    case TVM_GETITEMRECT:
    {
        auto *pRect = reinterpret_cast<RECT *>(nLparam);
        if (!pRect)
        {
            return FALSE;
        }
        const HTREEITEM item = *reinterpret_cast<HTREEITEM *>(pRect);
        const int nIndex = ItemIndex(item);
        if (nIndex < 0 || nIndex >= static_cast<int>(tState.m_arItems.size()))
        {
            return FALSE;
        }
        *pRect = ItemRect(tState, nIndex);
        return TRUE;
    }
    case TVM_HITTEST:
    {
        auto *pHit = reinterpret_cast<TVHITTESTINFO *>(nLparam);
        if (!pHit)
        {
            return 0;
        }
        const int nIndex = HitItem(tState, pHit->pt);
        pHit->hItem = ItemHandle(nIndex);
        pHit->flags = nIndex >= 0 ? TVHT_ONITEM : TVHT_NOWHERE;
        return reinterpret_cast<LRESULT>(pHit->hItem);
    }
    case TVM_SETITEMHEIGHT:
    {
        const int nPrevious = tState.m_nItemHeight;
        tState.m_nItemHeight = std::max(Scale(tState.m_hWindow, 24), static_cast<int>(nWparam));
        ClampScroll(tState);
        InvalidateRect(tState.m_hWindow, nullptr, FALSE);
        return nPrevious;
    }
    case TVM_GETITEMHEIGHT:
        return tState.m_nItemHeight;
    case TVM_GETCOUNT:
        return static_cast<LRESULT>(tState.m_arItems.size());
    case TVM_SETIMAGELIST:
    {
        const HIMAGELIST tPrevious = tState.m_tImages;
        tState.m_tImages = reinterpret_cast<HIMAGELIST>(nLparam);
        InvalidateRect(tState.m_hWindow, nullptr, FALSE);
        return reinterpret_cast<LRESULT>(tPrevious);
    }
    case TVM_GETIMAGELIST:
        return reinterpret_cast<LRESULT>(tState.m_tImages);
    case TVM_ENSUREVISIBLE:
        EnsureVisible(tState, ItemIndex(reinterpret_cast<HTREEITEM>(nLparam)));
        InvalidateRect(tState.m_hWindow, nullptr, FALSE);
        return TRUE;
    case TVM_SETBKCOLOR:
    case TVM_SETTEXTCOLOR:
    case TVM_SETLINECOLOR:
    case TVM_SETEXTENDEDSTYLE:
        return 0;
    default:
        return DefWindowProcW(tState.m_hWindow, nMessage, nWparam, nLparam);
    }
}

LRESULT CALLBACK WindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    TState *pState = GetState(hWindow);
    if (nMessage == WM_NCCREATE)
    {
        const auto *pCreate = reinterpret_cast<const CREATESTRUCTW *>(nLparam);
        pState = new TState{};
        pState->m_hWindow = hWindow;
        pState->m_hParent = pCreate->hwndParent;
        pState->m_nControlId = static_cast<int>(reinterpret_cast<INT_PTR>(pCreate->hMenu));
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
    }
    if (!pState)
    {
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
    if (nMessage >= TV_FIRST && nMessage < TV_FIRST + 128)
    {
        return WindowMessage(*pState, nMessage, nWparam, nLparam);
    }
    switch (nMessage)
    {
    case nKGetScrollOffsetMessage:
        return pState->m_nScrollY;
    case nKSetScrollOffsetMessage:
        pState->m_nScrollY = static_cast<int>(nWparam);
        ClampScroll(*pState);
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_SETFONT:
        pState->m_hFont = reinterpret_cast<HFONT>(nWparam);
        if (LOWORD(nLparam))
        {
            InvalidateRect(hWindow, nullptr, FALSE);
        }
        return 0;
    case WM_GETFONT:
        return reinterpret_cast<LRESULT>(pState->m_hFont);
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT tPaint{};
        HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tClient{};
        GetClientRect(hWindow, &tClient);
        Draw(*pState, hDc, tClient);
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    case WM_SIZE:
        ClampScroll(*pState);
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE:
    {
        const int nHover = HitItem(*pState, {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
        if (nHover != pState->m_nHover)
        {
            pState->m_nHover = nHover;
            InvalidateRect(hWindow, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tTracking{sizeof(tTracking), TME_LEAVE, hWindow, 0};
        TrackMouseEvent(&tTracking);
        return 0;
    }
    case WM_MOUSELEAVE:
        pState->m_nHover = -1;
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
    {
        SetFocus(hWindow);
        const int nIndex = HitItem(*pState, {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
        Select(*pState, nIndex);
        NotifySimple(*pState, NM_CLICK);
        return 0;
    }
    case WM_LBUTTONDBLCLK:
    {
        const int nIndex = HitItem(*pState, {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
        Select(*pState, nIndex);
        NotifySimple(*pState, NM_DBLCLK);
        return 0;
    }
    case WM_RBUTTONUP:
    {
        const int nIndex = HitItem(*pState, {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
        Select(*pState, nIndex);
        NotifySimple(*pState, NM_RCLICK);
        return 0;
    }
    case WM_MOUSEWHEEL:
    {
        const int nSteps = std::max(1, std::abs(GET_WHEEL_DELTA_WPARAM(nWparam)) / WHEEL_DELTA);
        pState->m_nScrollY += (GET_WHEEL_DELTA_WPARAM(nWparam) > 0 ? -1 : 1) * nSteps * pState->m_nItemHeight * 3;
        ClampScroll(*pState);
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (nWparam == VK_UP || nWparam == VK_DOWN)
        {
            const int nDirection = nWparam == VK_UP ? -1 : 1;
            const int nStart = pState->m_nSelected < 0
                                   ? (nDirection > 0 ? -1 : static_cast<int>(pState->m_arItems.size()))
                                   : pState->m_nSelected;
            Select(*pState, nStart + nDirection);
            EnsureVisible(*pState, pState->m_nSelected);
            return 0;
        }
        if ((nWparam == VK_RETURN || nWparam == VK_SPACE) && pState->m_nSelected >= 0)
        {
            NotifySimple(*pState, pState->m_arItems[pState->m_nSelected].m_nData == 0 ? NM_RETURN : NM_DBLCLK);
            return 0;
        }
        break;
    case WM_SETFOCUS:
        NotifySimple(*pState, NM_SETFOCUS);
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_KILLFOCUS:
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_THEMECHANGED:
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
        delete pState;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

} // namespace

bool RegisterClass(HINSTANCE instance)
{
    BufferedPaintInit();
    WNDCLASSEXW tWindowClass{sizeof(tWindowClass)};
    tWindowClass.style = CS_DBLCLKS;
    tWindowClass.lpfnWndProc = &WindowProc;
    tWindowClass.hInstance = instance;
    tWindowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWindowClass.lpszClassName = kClassName;
    if (RegisterClassExW(&tWindowClass) != 0)
    {
        return true;
    }
    return GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

int ScrollOffset(HWND hWindow) noexcept
{
    return hWindow ? static_cast<int>(SendMessageW(hWindow, nKGetScrollOffsetMessage, 0, 0)) : 0;
}

void SetScrollOffset(HWND hWindow, int nOffset) noexcept
{
    if (hWindow)
    {
        SendMessageW(hWindow, nKSetScrollOffsetMessage, static_cast<WPARAM>(nOffset), 0);
    }
}

} // namespace SLink::ui::sidebar
