// 虚拟化自绘表格实现：只绘制可见行，统一表头、列宽、树形展开、进度条、框选和深浅
// 主题滚动条，不依赖原生 ListView/Explorer 主题。
#include "ui/table_control.hpp"

#include "ui/theme.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <numeric>
#include <utility>
#include <windowsx.h>

#pragma comment(lib, "Comctl32.lib")

namespace SLink::ui::table
{
namespace
{

constexpr wchar_t chKTableClass[] = L"SLink.TableControl";

enum class ScrollPart
{
    none,
    horizontal_thumb,
    horizontal_track,
    vertical_thumb,
    vertical_track,
};

struct TCreateParameters
{
    bool m_bSingleSelection{};
    bool m_bBorder{};
};

// 每个表格 HWND 的轻量状态。rows 只是逻辑行数，文本/图标按可见范围通过 Provider
// 即时获取；selected 保存行号而非复制整行数据。滚动位置和列宽都在此统一裁剪。
struct TState
{
    HWND m_hWindow{};
    unsigned m_nPaintDepth{};
    HWND m_hParent{};
    int m_nControlId{};
    bool m_bSingleSelection{};
    bool m_bBorder{};
    bool m_bFillLastColumn{};
    std::vector<Column> m_arColumns;
    std::size_t m_nRows{};
    TextProvider m_tTextProvider;
    ImageProvider m_tImageProvider;
    IndentProvider m_tIndentProvider;
    TreeProvider m_tTreeProvider;
    TreeToggleHandler m_tTreeToggleHandler;
    HeaderClickHandler m_tHeaderClickHandler;
    ProgressProvider m_tProgressProvider;
    HIMAGELIST m_tImages{};
    HFONT m_hFont{};
    std::vector<HFONT> m_hColumnFonts;
    std::vector<int> m_arSelected;
    int m_nFocusedRow{-1};
    int m_nAnchorRow{-1};
    int m_nHoverRow{-1};
    int m_nDropTargetRow{-1};
    int m_nScrollX{};
    int m_nScrollY{};
    bool m_bShowHorizontalScrollbar{};
    bool m_bShowVerticalScrollbar{};
    ScrollPart m_tHoveredScrollPart{ScrollPart::none};
    ScrollPart m_tDraggedScrollPart{ScrollPart::none};
    int m_nScrollDragOffset{};
    int m_nRowHeight{22};
    int m_nHeaderHeight{26};
    bool m_bPointerDown{};
    bool m_bDragSent{};
    int m_nPointerRow{-1};
    POINT m_tPointerOrigin{};
    int m_nResizingColumn{-1};
    int m_nResizeOriginX{};
    int m_nResizeOriginWidth{};
    std::optional<std::size_t> m_nSortColumn;
    bool m_bSortAscending{true};
    bool m_bMarqueeEnabled{};
    bool m_bMarqueeArmed{};
    bool m_bMarqueeActive{};
    POINT m_tMarqueeOrigin{};
    POINT m_tMarqueeCurrent{};
    std::vector<int> m_arMarqueeBaseSelection;
};

// 所有表格共用一个有界后备位图。重入绘制不借用正在使用的DC，离页回收也不能
// 销毁外层绘制尚在使用的对象。
struct TSharedBackBuffer
{
    HDC m_hDc{};
    HBITMAP m_hBitmap{};
    HGDIOBJ m_hPreviousBitmap{};
    SIZE m_tCapacity{};
    unsigned m_nBorrowers{};
    bool m_bReleasePending{};

    ~TSharedBackBuffer()
    {
        if (m_hDc && m_hPreviousBitmap)
        {
            SelectObject(m_hDc, m_hPreviousBitmap);
        }
        if (m_hBitmap)
        {
            DeleteObject(m_hBitmap);
        }
        if (m_hDc)
        {
            DeleteDC(m_hDc);
        }
    }
};

TSharedBackBuffer &TableBackBuffer()
{
    static TSharedBackBuffer tBuffer;
    return tBuffer;
}

struct TTablePaintResources
{
    COLORREF m_tPanelColor{CLR_INVALID};
    COLORREF m_tPanelAltColor{CLR_INVALID};
    COLORREF m_tSelectedColor{CLR_INVALID};
    COLORREF m_tHoverColor{CLR_INVALID};
    COLORREF m_tBorderColor{CLR_INVALID};
    COLORREF m_tAccentColor{CLR_INVALID};
    HBRUSH m_hPanel{};
    HBRUSH m_hPanelAlt{};
    HBRUSH m_hSelected{};
    HBRUSH m_hHover{};
    HBRUSH m_hBorder{};
    HBRUSH m_hAccent{};
    HPEN m_hSeparator{};

    ~TTablePaintResources()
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
        if (m_hAccent)
        {
            DeleteObject(m_hAccent);
        }
        if (m_hSeparator)
        {
            DeleteObject(m_hSeparator);
        }
        m_hPanel = nullptr;
        m_hPanelAlt = nullptr;
        m_hSelected = nullptr;
        m_hHover = nullptr;
        m_hBorder = nullptr;
        m_hAccent = nullptr;
        m_hSeparator = nullptr;
    }

    void Ensure()
    {
        if (m_hPanel && m_tPanelColor == theme::kPanelColor && m_tPanelAltColor == theme::kPanelAltColor &&
            m_tSelectedColor == theme::kSelectedRowColor && m_tHoverColor == theme::kPanelHoverColor &&
            m_tBorderColor == theme::kBorderColor && m_tAccentColor == theme::kAccentColor)
        {
            return;
        }
        Reset();
        m_tPanelColor = theme::kPanelColor;
        m_tPanelAltColor = theme::kPanelAltColor;
        m_tSelectedColor = theme::kSelectedRowColor;
        m_tHoverColor = theme::kPanelHoverColor;
        m_tBorderColor = theme::kBorderColor;
        m_tAccentColor = theme::kAccentColor;
        m_hPanel = CreateSolidBrush(m_tPanelColor);
        m_hPanelAlt = CreateSolidBrush(m_tPanelAltColor);
        m_hSelected = CreateSolidBrush(m_tSelectedColor);
        m_hHover = CreateSolidBrush(m_tHoverColor);
        m_hBorder = CreateSolidBrush(m_tBorderColor);
        m_hAccent = CreateSolidBrush(m_tAccentColor);
        m_hSeparator = CreatePen(PS_SOLID, 1, m_tBorderColor);
    }
};

TTablePaintResources &TableResources()
{
    static TTablePaintResources tResources;
    tResources.Ensure();
    return tResources;
}

UINT WindowDpi(HWND hWindow)
{
    using GetDpiForWindowFn = UINT(WINAPI *)(HWND);
    static const auto tGetDpi =
        reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    return tGetDpi ? tGetDpi(hWindow) : 96U;
}

int Scale(HWND hWindow, int nValue)
{
    return MulDiv(nValue, static_cast<int>(WindowDpi(hWindow)), 96);
}

TState *GetState(HWND hWindow)
{
    return reinterpret_cast<TState *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
}

int TotalWidth(const TState &tState)
{
    return std::accumulate(tState.m_arColumns.begin(),
                           tState.m_arColumns.end(),
                           0,
                           [](const int nTotal, const Column &tColumn)
                           {
                               return nTotal + std::max(1, tColumn.width);
                           });
}

int ContentHeight(const TState &tState)
{
    const std::size_t nMaximumRows =
        static_cast<std::size_t>((std::numeric_limits<int>::max)() / std::max(1, tState.m_nRowHeight));
    return static_cast<int>(std::min(tState.m_nRows, nMaximumRows)) * tState.m_nRowHeight;
}

int ScrollbarThickness(const TState &tState)
{
    return Scale(tState.m_hWindow, 8);
}

int ViewportWidth(const TState &tState, const RECT &tClient)
{
    (void)tState;
    return std::max(1, static_cast<int>(tClient.right - tClient.left));
}

int ViewportBodyHeight(const TState &tState, const RECT &tClient)
{
    return std::max(1,
                    static_cast<int>(tClient.bottom - tClient.top) - tState.m_nHeaderHeight -
                        (tState.m_bShowHorizontalScrollbar ? ScrollbarThickness(tState) : 0));
}

void FitLastColumn(TState &tState)
{
    if (!tState.m_bFillLastColumn || tState.m_arColumns.empty())
    {
        return;
    }
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    int nPrecedingWidth = 0;
    for (std::size_t nColumn = 0; nColumn + 1 < tState.m_arColumns.size(); ++nColumn)
    {
        nPrecedingWidth += std::max(1, tState.m_arColumns[nColumn].width);
    }
    Column &tLast = tState.m_arColumns.back();
    const int nAvailable = std::max(0, static_cast<int>(tClient.right - tClient.left) - nPrecedingWidth);
    tLast.width = std::max(tLast.minimum_width, nAvailable);
}

void UpdateScrollbars(TState &tState)
{
    FitLastColumn(tState);
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    const int nFullWidth = std::max(1, static_cast<int>(tClient.right - tClient.left));
    const int nFullBodyHeight = std::max(1, static_cast<int>(tClient.bottom - tClient.top) - tState.m_nHeaderHeight);
    const int nThickness = ScrollbarThickness(tState);
    bool bHorizontal = TotalWidth(tState) > nFullWidth;
    bool bVertical = ContentHeight(tState) > nFullBodyHeight - (bHorizontal ? nThickness : 0);
    if (bHorizontal && !bVertical && ContentHeight(tState) > nFullBodyHeight - nThickness)
    {
        bVertical = true;
    }
    tState.m_bShowHorizontalScrollbar = bHorizontal;
    tState.m_bShowVerticalScrollbar = bVertical;
    const int nViewportWidth = ViewportWidth(tState, tClient);
    const int nViewportHeight = ViewportBodyHeight(tState, tClient);
    tState.m_nScrollX = std::clamp(tState.m_nScrollX, 0, std::max(0, TotalWidth(tState) - nViewportWidth));
    tState.m_nScrollY = std::clamp(tState.m_nScrollY, 0, std::max(0, ContentHeight(tState) - nViewportHeight));
    if (!bHorizontal && (tState.m_tHoveredScrollPart == ScrollPart::horizontal_thumb ||
                         tState.m_tHoveredScrollPart == ScrollPart::horizontal_track))
    {
        tState.m_tHoveredScrollPart = ScrollPart::none;
    }
    if (!bVertical && (tState.m_tHoveredScrollPart == ScrollPart::vertical_thumb ||
                       tState.m_tHoveredScrollPart == ScrollPart::vertical_track))
    {
        tState.m_tHoveredScrollPart = ScrollPart::none;
    }
}

void Notify(TState &tState, UINT nCode, int nRow = -1, POINT tPoint = {})
{
    NMITEMACTIVATE tNotification{};
    tNotification.hdr.hwndFrom = tState.m_hWindow;
    tNotification.hdr.idFrom = static_cast<UINT_PTR>(tState.m_nControlId);
    tNotification.hdr.code = nCode;
    tNotification.iItem = nRow;
    tNotification.ptAction = tPoint;
    SendMessageW(tState.m_hParent,
                 WM_NOTIFY,
                 static_cast<WPARAM>(tState.m_nControlId),
                 reinterpret_cast<LPARAM>(&tNotification));
}

bool ContainsSelection(const TState &tState, int nRow)
{
    return std::binary_search(tState.m_arSelected.begin(), tState.m_arSelected.end(), nRow);
}

void SelectionChanged(TState &tState)
{
    InvalidateRect(tState.m_hWindow, nullptr, FALSE);
    Notify(tState, LVN_ITEMCHANGED, tState.m_nFocusedRow);
}

void ClearSelectionInternal(TState &tState, bool bNotify)
{
    if (tState.m_arSelected.empty() && tState.m_nFocusedRow < 0)
    {
        return;
    }
    tState.m_arSelected.clear();
    tState.m_nFocusedRow = -1;
    tState.m_nAnchorRow = -1;
    if (bNotify)
    {
        SelectionChanged(tState);
    }
}

void SelectInternal(TState &tState, int nRow, bool bClearExisting, bool bToggle, bool bRange)
{
    if (nRow < 0 || static_cast<std::size_t>(nRow) >= tState.m_nRows)
    {
        ClearSelectionInternal(tState, true);
        return;
    }
    const std::vector<int> arPrevious = tState.m_arSelected;
    if (tState.m_bSingleSelection)
    {
        bClearExisting = true;
        bToggle = false;
        bRange = false;
    }
    if (bRange && tState.m_nAnchorRow >= 0)
    {
        if (bClearExisting)
        {
            tState.m_arSelected.clear();
        }
        const int nFirst = std::min(tState.m_nAnchorRow, nRow);
        const int nLast = std::max(tState.m_nAnchorRow, nRow);
        for (int nCurrent = nFirst; nCurrent <= nLast; ++nCurrent)
        {
            tState.m_arSelected.push_back(nCurrent);
        }
    }
    else if (bToggle)
    {
        const auto tFound = std::lower_bound(tState.m_arSelected.begin(), tState.m_arSelected.end(), nRow);
        if (tFound != tState.m_arSelected.end() && *tFound == nRow)
        {
            tState.m_arSelected.erase(tFound);
        }
        else
        {
            tState.m_arSelected.insert(tFound, nRow);
        }
        tState.m_nAnchorRow = nRow;
    }
    else
    {
        if (bClearExisting)
        {
            tState.m_arSelected.assign(1, nRow);
        }
        else if (!ContainsSelection(tState, nRow))
        {
            tState.m_arSelected.push_back(nRow);
        }
        tState.m_nAnchorRow = nRow;
    }
    std::ranges::sort(tState.m_arSelected);
    tState.m_arSelected.erase(std::unique(tState.m_arSelected.begin(), tState.m_arSelected.end()),
                              tState.m_arSelected.end());
    tState.m_nFocusedRow = nRow;
    if (tState.m_arSelected != arPrevious)
    {
        SelectionChanged(tState);
    }
    else
    {
        InvalidateRect(tState.m_hWindow, nullptr, FALSE);
    }
}

RECT MarqueeRect(const TState &tState)
{
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    const int nBodyBottom = tState.m_nHeaderHeight + ViewportBodyHeight(tState, tClient);
    return {std::clamp<LONG>((std::min)(tState.m_tMarqueeOrigin.x, tState.m_tMarqueeCurrent.x),
                             tClient.left,
                             ViewportWidth(tState, tClient)),
            std::clamp<LONG>(
                (std::min)(tState.m_tMarqueeOrigin.y, tState.m_tMarqueeCurrent.y), tState.m_nHeaderHeight, nBodyBottom),
            std::clamp<LONG>((std::max)(tState.m_tMarqueeOrigin.x, tState.m_tMarqueeCurrent.x),
                             tClient.left,
                             ViewportWidth(tState, tClient)),
            std::clamp<LONG>((std::max)(tState.m_tMarqueeOrigin.y, tState.m_tMarqueeCurrent.y),
                             tState.m_nHeaderHeight,
                             nBodyBottom)};
}

void UpdateMarqueeSelection(TState &tState, const POINT tPoint)
{
    tState.m_tMarqueeCurrent = tPoint;
    const RECT tRectangle = MarqueeRect(tState);
    std::vector<int> arSelected = tState.m_arMarqueeBaseSelection;
    if (tRectangle.bottom > tRectangle.top && tRectangle.right > tRectangle.left && tState.m_nRows != 0)
    {
        const int nContentTop = tRectangle.top - tState.m_nHeaderHeight + tState.m_nScrollY;
        const int nContentBottom = tRectangle.bottom - tState.m_nHeaderHeight + tState.m_nScrollY - 1;
        const int nFirst =
            std::clamp(nContentTop / std::max(1, tState.m_nRowHeight), 0, static_cast<int>(tState.m_nRows) - 1);
        const int nLast =
            std::clamp(nContentBottom / std::max(1, tState.m_nRowHeight), 0, static_cast<int>(tState.m_nRows) - 1);
        for (int nRow = nFirst; nRow <= nLast; ++nRow)
        {
            arSelected.push_back(nRow);
        }
    }
    std::ranges::sort(arSelected);
    arSelected.erase(std::unique(arSelected.begin(), arSelected.end()), arSelected.end());
    if (arSelected == tState.m_arSelected)
    {
        InvalidateRect(tState.m_hWindow, nullptr, FALSE);
        return;
    }
    tState.m_arSelected = std::move(arSelected);
    tState.m_nFocusedRow = tState.m_arSelected.empty() ? -1 : tState.m_arSelected.back();
    tState.m_nAnchorRow = tState.m_nFocusedRow;
    SelectionChanged(tState);
}

int HitRow(const TState &tState, POINT tPoint)
{
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    if (tPoint.y < tState.m_nHeaderHeight || tPoint.x >= ViewportWidth(tState, tClient) ||
        tPoint.y >= tState.m_nHeaderHeight + ViewportBodyHeight(tState, tClient))
    {
        return -1;
    }
    const int nBodyY = tPoint.y - tState.m_nHeaderHeight + tState.m_nScrollY;
    if (nBodyY < 0)
    {
        return -1;
    }
    const int nRow = nBodyY / std::max(1, tState.m_nRowHeight);
    return nRow >= 0 && static_cast<std::size_t>(nRow) < tState.m_nRows ? nRow : -1;
}

int TreeSlotWidth(const TState &tState)
{
    return Scale(tState.m_hWindow, 18);
}

std::optional<RECT> TreeToggleRect(const TState &tState, const int nRow)
{
    if (!tState.m_tTreeProvider || nRow < 0 || static_cast<std::size_t>(nRow) >= tState.m_nRows)
    {
        return std::nullopt;
    }
    const auto tTree = tState.m_tTreeProvider(static_cast<std::size_t>(nRow));
    if (!tTree || !tTree->expandable)
    {
        return std::nullopt;
    }
    const int nRowTop = tState.m_nHeaderHeight + nRow * tState.m_nRowHeight - tState.m_nScrollY;
    const int nSlot = TreeSlotWidth(tState);
    const int nLeft = -tState.m_nScrollX + Scale(tState.m_hWindow, 7) + static_cast<int>(tTree->depth) * nSlot;
    return RECT{nLeft, nRowTop, nLeft + nSlot, nRowTop + tState.m_nRowHeight};
}

int HeaderSeparatorAt(const TState &tState, POINT tPoint)
{
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    if (tPoint.y < 0 || tPoint.y >= tState.m_nHeaderHeight || tPoint.x >= ViewportWidth(tState, tClient))
    {
        return -1;
    }
    int nEdge = -tState.m_nScrollX;
    const int nTolerance = Scale(tState.m_hWindow, 4);
    for (std::size_t nIndex = 0; nIndex + 1 < tState.m_arColumns.size(); ++nIndex)
    {
        nEdge += tState.m_arColumns[nIndex].width;
        if (std::abs(tPoint.x - nEdge) <= nTolerance)
        {
            return static_cast<int>(nIndex);
        }
    }
    return -1;
}

int HeaderColumnAt(const TState &tState, POINT tPoint)
{
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    if (tPoint.y < 0 || tPoint.y >= tState.m_nHeaderHeight || tPoint.x < tClient.left ||
        tPoint.x >= ViewportWidth(tState, tClient))
    {
        return -1;
    }
    const int nContentX = tPoint.x + tState.m_nScrollX;
    int nRight = 0;
    for (std::size_t nIndex = 0; nIndex < tState.m_arColumns.size(); ++nIndex)
    {
        nRight += std::max(1, tState.m_arColumns[nIndex].width);
        if (nContentX < nRight)
        {
            return static_cast<int>(nIndex);
        }
    }
    return -1;
}

RECT HorizontalTrack(const TState &tState, const RECT &tClient)
{
    if (!tState.m_bShowHorizontalScrollbar)
    {
        return {};
    }
    const int nThickness = ScrollbarThickness(tState);
    return {tClient.left,
            tClient.bottom - nThickness,
            tClient.right - (tState.m_bShowVerticalScrollbar ? nThickness : 0),
            tClient.bottom};
}

RECT VerticalTrack(const TState &tState, const RECT &tClient)
{
    if (!tState.m_bShowVerticalScrollbar)
    {
        return {};
    }
    const int nThickness = ScrollbarThickness(tState);
    return {tClient.right - nThickness,
            tClient.top + tState.m_nHeaderHeight,
            tClient.right,
            tClient.bottom - (tState.m_bShowHorizontalScrollbar ? nThickness : 0)};
}

RECT HorizontalThumb(const TState &tState, const RECT &tClient)
{
    RECT tTrack = HorizontalTrack(tState, tClient);
    if (tTrack.right <= tTrack.left)
    {
        return {};
    }
    const int nTrackLength = tTrack.right - tTrack.left;
    const int nViewport = ViewportWidth(tState, tClient);
    const int nTotal = std::max(nViewport, TotalWidth(tState));
    const int nThumbLength =
        std::clamp(MulDiv(nTrackLength, nViewport, nTotal), Scale(tState.m_hWindow, 22), nTrackLength);
    const int nMaximumScroll = std::max(0, nTotal - nViewport);
    const int nTravel = std::max(0, nTrackLength - nThumbLength);
    const int nOffset = nMaximumScroll > 0 ? MulDiv(tState.m_nScrollX, nTravel, nMaximumScroll) : 0;
    const int nInset = Scale(tState.m_hWindow, 1);
    return {tTrack.left + nOffset + nInset,
            tTrack.top + nInset,
            tTrack.left + nOffset + nThumbLength - nInset,
            tTrack.bottom - nInset};
}

RECT VerticalThumb(const TState &tState, const RECT &tClient)
{
    RECT tTrack = VerticalTrack(tState, tClient);
    if (tTrack.bottom <= tTrack.top)
    {
        return {};
    }
    const int nTrackLength = tTrack.bottom - tTrack.top;
    const int nViewport = ViewportBodyHeight(tState, tClient);
    const int nTotal = std::max(nViewport, ContentHeight(tState));
    const int nThumbLength =
        std::clamp(MulDiv(nTrackLength, nViewport, nTotal), Scale(tState.m_hWindow, 22), nTrackLength);
    const int nMaximumScroll = std::max(0, nTotal - nViewport);
    const int nTravel = std::max(0, nTrackLength - nThumbLength);
    const int nOffset = nMaximumScroll > 0 ? MulDiv(tState.m_nScrollY, nTravel, nMaximumScroll) : 0;
    const int nInset = Scale(tState.m_hWindow, 1);
    return {tTrack.left + nInset,
            tTrack.top + nOffset + nInset,
            tTrack.right - nInset,
            tTrack.top + nOffset + nThumbLength - nInset};
}

ScrollPart ScrollPartAt(const TState &tState, POINT tPoint)
{
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    RECT tThumb = VerticalThumb(tState, tClient);
    if (tState.m_bShowVerticalScrollbar && PtInRect(&tThumb, tPoint))
    {
        return ScrollPart::vertical_thumb;
    }
    RECT tTrack = VerticalTrack(tState, tClient);
    if (tState.m_bShowVerticalScrollbar && PtInRect(&tTrack, tPoint))
    {
        return ScrollPart::vertical_track;
    }
    tThumb = HorizontalThumb(tState, tClient);
    if (tState.m_bShowHorizontalScrollbar && PtInRect(&tThumb, tPoint))
    {
        return ScrollPart::horizontal_thumb;
    }
    tTrack = HorizontalTrack(tState, tClient);
    if (tState.m_bShowHorizontalScrollbar && PtInRect(&tTrack, tPoint))
    {
        return ScrollPart::horizontal_track;
    }
    return ScrollPart::none;
}

void SetScrollFromThumb(TState &tState, POINT tPoint)
{
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    if (tState.m_tDraggedScrollPart == ScrollPart::vertical_thumb)
    {
        const RECT tTrack = VerticalTrack(tState, tClient);
        const RECT tThumb = VerticalThumb(tState, tClient);
        const int nThumbLength = tThumb.bottom - tThumb.top;
        const int nTravel = std::max(1, static_cast<int>(tTrack.bottom - tTrack.top) - nThumbLength);
        const int nPosition =
            std::clamp(static_cast<int>(tPoint.y - tTrack.top) - tState.m_nScrollDragOffset, 0, nTravel);
        const int nMaximumScroll = std::max(0, ContentHeight(tState) - ViewportBodyHeight(tState, tClient));
        tState.m_nScrollY = MulDiv(nPosition, nMaximumScroll, nTravel);
    }
    else if (tState.m_tDraggedScrollPart == ScrollPart::horizontal_thumb)
    {
        const RECT tTrack = HorizontalTrack(tState, tClient);
        const RECT tThumb = HorizontalThumb(tState, tClient);
        const int nThumbLength = tThumb.right - tThumb.left;
        const int nTravel = std::max(1, static_cast<int>(tTrack.right - tTrack.left) - nThumbLength);
        const int nPosition =
            std::clamp(static_cast<int>(tPoint.x - tTrack.left) - tState.m_nScrollDragOffset, 0, nTravel);
        const int nMaximumScroll = std::max(0, TotalWidth(tState) - ViewportWidth(tState, tClient));
        tState.m_nScrollX = MulDiv(nPosition, nMaximumScroll, nTravel);
    }
    InvalidateRect(tState.m_hWindow, nullptr, FALSE);
}

void ReleaseBackBuffer(TSharedBackBuffer &tBuffer)
{
    if (tBuffer.m_hDc && tBuffer.m_hPreviousBitmap)
    {
        SelectObject(tBuffer.m_hDc, tBuffer.m_hPreviousBitmap);
    }
    if (tBuffer.m_hBitmap)
    {
        DeleteObject(tBuffer.m_hBitmap);
    }
    if (tBuffer.m_hDc)
    {
        DeleteDC(tBuffer.m_hDc);
    }
    tBuffer.m_hDc = nullptr;
    tBuffer.m_hBitmap = nullptr;
    tBuffer.m_hPreviousBitmap = nullptr;
    tBuffer.m_tCapacity = {};
    tBuffer.m_bReleasePending = false;
}

bool EnsureBackBuffer(TSharedBackBuffer &tBuffer, HDC hTarget, int nWidth, int nHeight)
{
    if (tBuffer.m_hDc && tBuffer.m_hBitmap && tBuffer.m_tCapacity.cx >= nWidth && tBuffer.m_tCapacity.cy >= nHeight)
    {
        return true;
    }
    const int nCapacityWidth = nWidth;
    const int nCapacityHeight = nHeight;
    ReleaseBackBuffer(tBuffer);
    tBuffer.m_hDc = CreateCompatibleDC(hTarget);
    // 使用顶向下的 32 位 DIB，避免多次在设备位图和内存之间转换；宽度乘 4 已按 DWORD 对齐。
    BITMAPINFO tInfo{};
    tInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    tInfo.bmiHeader.biWidth = nCapacityWidth;
    tInfo.bmiHeader.biHeight = -nCapacityHeight;
    tInfo.bmiHeader.biPlanes = 1;
    tInfo.bmiHeader.biBitCount = 32;
    tInfo.bmiHeader.biCompression = BI_RGB;
    void *pPixels = nullptr;
    tBuffer.m_hBitmap = CreateDIBSection(hTarget, &tInfo, DIB_RGB_COLORS, &pPixels, nullptr, 0);
    if (!tBuffer.m_hDc || !tBuffer.m_hBitmap)
    {
        ReleaseBackBuffer(tBuffer);
        return false;
    }
    tBuffer.m_hPreviousBitmap = SelectObject(tBuffer.m_hDc, tBuffer.m_hBitmap);
    if (!tBuffer.m_hPreviousBitmap || tBuffer.m_hPreviousBitmap == HGDI_ERROR)
    {
        tBuffer.m_hPreviousBitmap = nullptr;
        ReleaseBackBuffer(tBuffer);
        return false;
    }
    tBuffer.m_tCapacity = {nCapacityWidth, nCapacityHeight};
    tBuffer.m_bReleasePending = false;
    return true;
}

void EnsureRowVisible(TState &tState, int nRow)
{
    if (nRow < 0)
    {
        return;
    }
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    const int nBodyHeight = ViewportBodyHeight(tState, tClient);
    const int nTop = nRow * tState.m_nRowHeight;
    const int nBottom = nTop + tState.m_nRowHeight;
    if (nTop < tState.m_nScrollY)
    {
        tState.m_nScrollY = nTop;
    }
    else if (nBottom > tState.m_nScrollY + nBodyHeight)
    {
        tState.m_nScrollY = nBottom - nBodyHeight;
    }
    UpdateScrollbars(tState);
}

void DrawTableFrame(const TState &tState, HDC hBuffer, const RECT &tClient)
{
    auto &tResources = TableResources();
    const bool bHotScrollbar =
        tState.m_tDraggedScrollPart != ScrollPart::none || tState.m_tHoveredScrollPart != ScrollPart::none;
    const HBRUSH hScrollThumb = bHotScrollbar ? tResources.m_hBorder : tResources.m_hHover;
    const HGDIOBJ hOldBrush = SelectObject(hBuffer, hScrollThumb);
    const HGDIOBJ hOldScrollPen = SelectObject(hBuffer, GetStockObject(NULL_PEN));
    const auto tDrawScrollbar = [&](const RECT tTrack, const RECT tThumb)
    {
        if (tTrack.right <= tTrack.left || tTrack.bottom <= tTrack.top)
        {
            return;
        }
        FillRect(hBuffer, &tTrack, tResources.m_hPanelAlt);
        const int nRadius = Scale(tState.m_hWindow, 5);
        RoundRect(hBuffer, tThumb.left, tThumb.top, tThumb.right, tThumb.bottom, nRadius, nRadius);
    };
    if (tState.m_bShowVerticalScrollbar)
    {
        tDrawScrollbar(VerticalTrack(tState, tClient), VerticalThumb(tState, tClient));
    }
    if (tState.m_bShowHorizontalScrollbar)
    {
        tDrawScrollbar(HorizontalTrack(tState, tClient), HorizontalThumb(tState, tClient));
    }
    SelectObject(hBuffer, hOldScrollPen);
    SelectObject(hBuffer, hOldBrush);

    if (tState.m_bBorder)
    {
        FrameRect(hBuffer, &tClient, tResources.m_hBorder);
    }
}

void DrawTableBand(TState &tState, HDC hTarget, HDC hBuffer, const RECT &tClient, const RECT &tDirty);

void Draw(TState &tState, HDC hTarget, const RECT &tClient, const RECT &tInvalid)
{
    if (!hTarget || IsRectEmpty(&tInvalid))
    {
        return;
    }
    // 取数回调可以同步关闭页面。窗口销毁后不再取下一格或下一带，最后一层
    // 绘制退出时才析构状态及正在执行的 std::function。
    struct TPaintLease
    {
        TState *m_pState;
        ~TPaintLease()
        {
            if (--m_pState->m_nPaintDepth == 0 && !m_pState->m_hWindow)
            {
                delete m_pState;
            }
        }
    } tPaint{&tState};
    ++tState.m_nPaintDepth;
    const int nWidth = std::max(1, static_cast<int>(tClient.right));
    int nHeight = std::max(1, static_cast<int>(tClient.bottom));
    RECT tDirty = tInvalid;
    // 短列表只缓存表头和实际行。余下区域直接填底色，仍需补齐边框和底部横向滚动条。
    // 框选可跨入空白区，这时保持整块双缓冲。
    if (!tState.m_bShowVerticalScrollbar && !tState.m_bMarqueeActive && tState.m_nScrollY == 0 &&
        tState.m_nRows <= static_cast<std::size_t>(nHeight / tState.m_nRowHeight))
    {
        const int nBottom = tState.m_nHeaderHeight + static_cast<int>(tState.m_nRows) * tState.m_nRowHeight;
        if (nBottom + tState.m_nRowHeight < nHeight)
        {
            RECT tTail = tInvalid;
            tTail.top = std::max<LONG>(tTail.top, nBottom);
            if (!IsRectEmpty(&tTail))
            {
                const int nSaved = SaveDC(hTarget);
                if (nSaved)
                {
                    IntersectClipRect(hTarget, tTail.left, tTail.top, tTail.right, tTail.bottom);
                    FillRect(hTarget, &tTail, TableResources().m_hPanel);
                    DrawTableFrame(tState, hTarget, tClient);
                    RestoreDC(hTarget, nSaved);
                    tDirty.bottom = nBottom;
                }
            }
            if (IsRectEmpty(&tDirty))
            {
                return;
            }
            nHeight = std::min<int>(nHeight, std::max<LONG>(nBottom, tDirty.bottom));
        }
    }
    auto &tSharedBuffer = TableBackBuffer();
    // 复用最宽表格的位图，按整行分带。窄而高的文件树与宽而矮的队列交替显示时，
    // 不再按两个窗口各自的最大宽高反复分配。每次绘制只借用一次，回调重入仍直绘。
    constexpr int nPixelBudget = 1024 * 1024 / 4;
    // 超宽窗口缩小后，不能让过往的宽度把后续的分带压缩到一两行。
    const int nRowHeight = tState.m_nRowHeight;
    const int nBufferWidth = tSharedBuffer.m_tCapacity.cx > nPixelBudget / (4 * nRowHeight)
                                 ? nWidth
                                 : std::max<int>(nWidth, tSharedBuffer.m_tCapacity.cx);
    const int nBandHeight = std::min(nHeight, nPixelBudget / nBufferWidth);
    if (tSharedBuffer.m_nBorrowers || nBandHeight < tState.m_nRowHeight ||
        !EnsureBackBuffer(tSharedBuffer, hTarget, nBufferWidth, nBandHeight))
    {
        DrawTableBand(tState, hTarget, hTarget, tClient, tDirty);
        return;
    }
    struct TBufferLease
    {
        TSharedBackBuffer &m_tShared;
        ~TBufferLease()
        {
            if (--m_tShared.m_nBorrowers == 0 && m_tShared.m_bReleasePending)
            {
                ReleaseBackBuffer(m_tShared);
            }
        }
    } tLease{tSharedBuffer};
    ++tSharedBuffer.m_nBorrowers;
    RECT tBand = tDirty;
    // 回调内发生 DPI 变化时，WM_SIZE 已安排新帧，不能用新行高继续切分旧位图。
    while (tState.m_hWindow && tState.m_nRowHeight == nRowHeight && tBand.top < tDirty.bottom)
    {
        tBand.bottom = std::min<LONG>(tDirty.bottom, tBand.top + nBandHeight);
        if (tBand.bottom < tDirty.bottom)
        {
            const int nBodyY = tBand.bottom - tState.m_nHeaderHeight + tState.m_nScrollY;
            if (nBodyY > 0)
            {
                tBand.bottom -= nBodyY % nRowHeight;
            }
        }
        DrawTableBand(tState, hTarget, tSharedBuffer.m_hDc, tClient, tBand);
        tBand.top = tBand.bottom;
    }
}

void DrawTableBand(TState &tState, HDC hTarget, HDC hBuffer, const RECT &tClient, const RECT &tDirty)
{
    const int nSavedDirtyDc = SaveDC(hBuffer);
    if (!nSavedDirtyDc)
    {
        return;
    }
    struct TDcRestore
    {
        HDC m_hDc;
        int m_nLevel;
        ~TDcRestore()
        {
            RestoreDC(m_hDc, m_nLevel);
        }
    } tRestore{hBuffer, nSavedDirtyDc};
    const bool bBuffered = hBuffer != hTarget;
    if (bBuffered)
    {
        SetViewportOrgEx(hBuffer, 0, -tDirty.top, nullptr);
    }
    IntersectClipRect(hBuffer, tDirty.left, tDirty.top, tDirty.right, tDirty.bottom);
    auto &tResources = TableResources();
    if (tState.m_hFont)
    {
        SelectObject(hBuffer, tState.m_hFont);
    }
    SetBkMode(hBuffer, TRANSPARENT);

    FillRect(hBuffer, &tClient, tResources.m_hPanel);

    const int nViewportRight = tClient.left + ViewportWidth(tState, tClient);
    RECT tHeader{
        tClient.left, tClient.top, nViewportRight, std::min(static_cast<int>(tClient.bottom), tState.m_nHeaderHeight)};
    if (tDirty.top < tHeader.bottom)
    {
        const int nHeaderPadding = Scale(tState.m_hWindow, 8);
        const HGDIOBJ hPreviousPen = SelectObject(hBuffer, tResources.m_hSeparator);
        SetTextColor(hBuffer, theme::kMutedTextColor);
        int nX = -tState.m_nScrollX;
        for (std::size_t nColumn = 0; nColumn < tState.m_arColumns.size(); ++nColumn)
        {
            const int nColumnWidth = std::max(1, tState.m_arColumns[nColumn].width);
            RECT tCell{nX, tHeader.top, nX + nColumnWidth, tHeader.bottom};
            if (tCell.right > tClient.left && tCell.left < nViewportRight)
            {
                RECT tText = tCell;
                tText.left += nHeaderPadding;
                tText.right = std::min(static_cast<int>(tText.right) - nHeaderPadding, nViewportRight);
                if (tState.m_nSortColumn && *tState.m_nSortColumn == nColumn)
                {
                    RECT tIndicator = tText;
                    const int nIndicatorWidth = Scale(tState.m_hWindow, 14);
                    tIndicator.left = std::max(static_cast<int>(tIndicator.left),
                                               static_cast<int>(tIndicator.right) - nIndicatorWidth);
                    tText.right = std::max(static_cast<int>(tText.left),
                                           static_cast<int>(tIndicator.left) - Scale(tState.m_hWindow, 2));
                    DrawTextW(hBuffer,
                              tState.m_bSortAscending ? L"▲" : L"▼",
                              -1,
                              &tIndicator,
                              DT_SINGLELINE | DT_RIGHT | DT_VCENTER | DT_NOPREFIX);
                }
                UINT nFormat = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX;
                nFormat |= tState.m_arColumns[nColumn].alignment == Alignment::right    ? DT_RIGHT
                           : tState.m_arColumns[nColumn].alignment == Alignment::center ? DT_CENTER
                                                                                        : DT_LEFT;
                DrawTextW(hBuffer, tState.m_arColumns[nColumn].title.c_str(), -1, &tText, nFormat);
            }
            nX += nColumnWidth;
        }
        MoveToEx(hBuffer, tClient.left, tHeader.bottom - 1, nullptr);
        LineTo(hBuffer, nViewportRight, tHeader.bottom - 1);
        SelectObject(hBuffer, hPreviousPen);
    }

    RECT tBody{tClient.left, tHeader.bottom, nViewportRight, tHeader.bottom + ViewportBodyHeight(tState, tClient)};
    const int nFirstRow = std::max(
        0, (static_cast<int>(std::max(tBody.top, tDirty.top) - tBody.top) + tState.m_nScrollY) / tState.m_nRowHeight);
    const int nVisibleRows = std::max(0,
                                      (static_cast<int>(std::min(tBody.bottom, tDirty.bottom) - tBody.top) +
                                       tState.m_nScrollY + tState.m_nRowHeight - 1) /
                                              tState.m_nRowHeight -
                                          nFirstRow);
    const int nLastRow = std::min(
        static_cast<int>((std::min)(tState.m_nRows, static_cast<std::size_t>((std::numeric_limits<int>::max)()))),
        nFirstRow + nVisibleRows);
    const int nTextPadding = Scale(tState.m_hWindow, 7);
    const int nImageGap = Scale(tState.m_hWindow, 5);
    const int nSavedBodyDc = SaveDC(hBuffer);
    if (!nSavedBodyDc)
    {
        return;
    }
    IntersectClipRect(hBuffer, tBody.left, tBody.top, tBody.right, tBody.bottom);
    for (int nRow = nFirstRow; nRow < nLastRow; ++nRow)
    {
        const int nRowTop = tBody.top + nRow * tState.m_nRowHeight - tState.m_nScrollY;
        RECT tRowRect{tBody.left, nRowTop, tBody.right, nRowTop + tState.m_nRowHeight};
        if (ContainsSelection(tState, nRow))
        {
            FillRect(hBuffer, &tRowRect, tResources.m_hSelected);
        }
        else if (nRow == tState.m_nDropTargetRow || nRow == tState.m_nHoverRow)
        {
            FillRect(hBuffer, &tRowRect, tResources.m_hHover);
        }
        SetTextColor(hBuffer, theme::kTextColor);
        int nX = -tState.m_nScrollX;
        for (std::size_t nColumn = 0; nColumn < tState.m_arColumns.size(); ++nColumn)
        {
            const HFONT hColumnFont = nColumn < tState.m_hColumnFonts.size() ? tState.m_hColumnFonts[nColumn] : nullptr;
            const HGDIOBJ hPreviousColumnFont = hColumnFont ? SelectObject(hBuffer, hColumnFont) : nullptr;
            const int nColumnWidth = std::max(1, tState.m_arColumns[nColumn].width);
            RECT tCell{nX, tRowRect.top, nX + nColumnWidth, tRowRect.bottom};
            if (tCell.right > tBody.left && tCell.left < tBody.right)
            {
                if (tState.m_tProgressProvider)
                {
                    const auto tProgress = tState.m_tProgressProvider(static_cast<std::size_t>(nRow), nColumn);
                    if (!tState.m_hWindow)
                    {
                        return;
                    }
                    if (tProgress)
                    {
                        RECT tTrack = tCell;
                        InflateRect(&tTrack, -Scale(tState.m_hWindow, 2), -Scale(tState.m_hWindow, 3));
                        tTrack.right = std::min<LONG>(tTrack.right, tBody.right);
                        if (tTrack.right > tTrack.left && tTrack.bottom > tTrack.top)
                        {
                            FillRect(hBuffer, &tTrack, tResources.m_hPanelAlt);
                            RECT tFill = tTrack;
                            tFill.right = tFill.left + static_cast<int>((tFill.right - tFill.left) *
                                                                        std::min(100U, *tProgress) / 100U);
                            if (tFill.right > tFill.left)
                            {
                                FillRect(hBuffer, &tFill, tResources.m_hAccent);
                            }
                        }
                    }
                }
                RECT tText = tCell;
                tText.left += nTextPadding;
                tText.right = std::min(static_cast<int>(tText.right) - nTextPadding, static_cast<int>(tBody.right));
                if (nColumn == 0 && tState.m_tImages && tState.m_tImageProvider)
                {
                    if (tState.m_tTreeProvider)
                    {
                        const auto tTree = tState.m_tTreeProvider(static_cast<std::size_t>(nRow));
                        if (!tState.m_hWindow)
                        {
                            return;
                        }
                        if (tTree)
                        {
                            const int nSlot = TreeSlotWidth(tState);
                            const int nHalf = nSlot / 2;
                            const int nCenterY = tRowRect.top + tState.m_nRowHeight / 2;
                            const int nBaseX = tText.left;
                            const HGDIOBJ hOldTreePen = SelectObject(hBuffer, tResources.m_hSeparator);
                            for (std::size_t nLevel = 0; nLevel + 1 < tTree->depth && nLevel < 64; ++nLevel)
                            {
                                if ((tTree->ancestor_lines & (std::uint64_t{1} << nLevel)) == 0)
                                {
                                    continue;
                                }
                                const int nLineX = nBaseX + static_cast<int>(nLevel) * nSlot + nHalf;
                                MoveToEx(hBuffer, nLineX, tRowRect.top, nullptr);
                                LineTo(hBuffer, nLineX, tRowRect.bottom);
                            }
                            if (tTree->depth > 0)
                            {
                                const int nParentX = nBaseX + (static_cast<int>(tTree->depth) - 1) * nSlot + nHalf;
                                MoveToEx(hBuffer, nParentX, tRowRect.top, nullptr);
                                LineTo(hBuffer, nParentX, tTree->last_sibling ? nCenterY : tRowRect.bottom);
                                LineTo(hBuffer, nBaseX + static_cast<int>(tTree->depth) * nSlot + nHalf, nCenterY);
                            }
                            if (tTree->expandable)
                            {
                                const int nBoxSize = Scale(tState.m_hWindow, 11);
                                const int nBoxLeft =
                                    nBaseX + static_cast<int>(tTree->depth) * nSlot + (nSlot - nBoxSize) / 2;
                                RECT tBox{nBoxLeft,
                                          nCenterY - nBoxSize / 2,
                                          nBoxLeft + nBoxSize,
                                          nCenterY - nBoxSize / 2 + nBoxSize};
                                FillRect(hBuffer, &tBox, tResources.m_hPanelAlt);
                                FrameRect(hBuffer, &tBox, tResources.m_hBorder);
                                const int nGlyphPad = Scale(tState.m_hWindow, 3);
                                MoveToEx(hBuffer, tBox.left + nGlyphPad, nCenterY, nullptr);
                                LineTo(hBuffer, tBox.right - nGlyphPad, nCenterY);
                                if (!tTree->expanded)
                                {
                                    const int nCenterX = (tBox.left + tBox.right) / 2;
                                    MoveToEx(hBuffer, nCenterX, tBox.top + nGlyphPad, nullptr);
                                    LineTo(hBuffer, nCenterX, tBox.bottom - nGlyphPad);
                                }
                            }
                            SelectObject(hBuffer, hOldTreePen);
                            tText.left += (static_cast<int>(tTree->depth) + 1) * nSlot;
                        }
                    }
                    else if (tState.m_tIndentProvider)
                    {
                        tText.left += std::max(0, tState.m_tIndentProvider(static_cast<std::size_t>(nRow)));
                        if (!tState.m_hWindow)
                        {
                            return;
                        }
                    }
                    const int nImage = tState.m_tImageProvider(static_cast<std::size_t>(nRow));
                    if (!tState.m_hWindow)
                    {
                        return;
                    }
                    if (nImage >= 0)
                    {
                        int nIconWidth = Scale(tState.m_hWindow, 16);
                        int nIconHeight = nIconWidth;
                        ImageList_GetIconSize(tState.m_tImages, &nIconWidth, &nIconHeight);
                        const int nIconY = tRowRect.top + (tState.m_nRowHeight - nIconHeight) / 2;
                        ImageList_Draw(tState.m_tImages, nImage, hBuffer, tText.left, nIconY, ILD_TRANSPARENT);
                        tText.left += nIconWidth + nImageGap;
                    }
                }
                const std::wstring sValue = tState.m_tTextProvider
                                                ? tState.m_tTextProvider(static_cast<std::size_t>(nRow), nColumn)
                                                : std::wstring{};
                if (!tState.m_hWindow || nColumn >= tState.m_arColumns.size())
                {
                    return;
                }
                UINT nFormat = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX;
                nFormat |= tState.m_arColumns[nColumn].alignment == Alignment::right    ? DT_RIGHT
                           : tState.m_arColumns[nColumn].alignment == Alignment::center ? DT_CENTER
                                                                                        : DT_LEFT;
                if (!sValue.empty() && tText.left < tText.right)
                {
                    DrawTextW(hBuffer, sValue.c_str(), -1, &tText, nFormat);
                }
            }
            if (hPreviousColumnFont)
            {
                SelectObject(hBuffer, hPreviousColumnFont);
            }
            nX += nColumnWidth;
        }
    }
    RestoreDC(hBuffer, nSavedBodyDc);

    if (tState.m_bMarqueeActive)
    {
        RECT tMarquee = MarqueeRect(tState);
        if (tMarquee.right > tMarquee.left && tMarquee.bottom > tMarquee.top)
        {
            FrameRect(hBuffer, &tMarquee, tResources.m_hAccent);
        }
    }

    if (tState.m_bBorder || tState.m_bShowVerticalScrollbar ||
        (tState.m_bShowHorizontalScrollbar && tDirty.bottom > HorizontalTrack(tState, tClient).top))
    {
        DrawTableFrame(tState, hBuffer, tClient);
    }

    if (bBuffered)
    {
        BitBlt(hTarget,
               tDirty.left,
               tDirty.top,
               tDirty.right - tDirty.left,
               tDirty.bottom - tDirty.top,
               hBuffer,
               tDirty.left,
               tDirty.top,
               SRCCOPY);
    }
}

void ScrollBy(TState &tState, bool bVertical, int nDelta)
{
    RECT tClient{};
    GetClientRect(tState.m_hWindow, &tClient);
    if (bVertical)
    {
        const int nMaximum = std::max(0, ContentHeight(tState) - ViewportBodyHeight(tState, tClient));
        tState.m_nScrollY = std::clamp(tState.m_nScrollY + nDelta, 0, nMaximum);
    }
    else
    {
        const int nMaximum = std::max(0, TotalWidth(tState) - ViewportWidth(tState, tClient));
        tState.m_nScrollX = std::clamp(tState.m_nScrollX + nDelta, 0, nMaximum);
    }
    InvalidateRect(tState.m_hWindow, nullptr, FALSE);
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
        const auto *pParameters = static_cast<const TCreateParameters *>(pCreate->lpCreateParams);
        pState->m_bSingleSelection = pParameters && pParameters->m_bSingleSelection;
        pState->m_bBorder = pParameters && pParameters->m_bBorder;
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
    }
    if (!pState)
    {
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
    switch (nMessage)
    {
    case WM_CREATE:
    case WM_SIZE:
        pState->m_nRowHeight = Scale(hWindow, 22);
        pState->m_nHeaderHeight = Scale(hWindow, 27);
        UpdateScrollbars(*pState);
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
    case WM_PRINTCLIENT:
    {
        // 复用相同绘制路径，支持不显示窗口的界面回归检查。
        RECT tClient{};
        GetClientRect(hWindow, &tClient);
        Draw(*pState, reinterpret_cast<HDC>(nWparam), tClient, tClient);
        return 0;
    }
    case WM_PAINT:
    {
        PAINTSTRUCT tPaint{};
        HDC hDc = BeginPaint(hWindow, &tPaint);
        RECT tClient{};
        GetClientRect(hWindow, &tClient);
        Draw(*pState, hDc, tClient, tPaint.rcPaint);
        EndPaint(hWindow, &tPaint);
        return 0;
    }
    case WM_MOUSEWHEEL:
    {
        const int nLines = std::max(1, std::abs(GET_WHEEL_DELTA_WPARAM(nWparam)) / WHEEL_DELTA * 3);
        const int nDirection = GET_WHEEL_DELTA_WPARAM(nWparam) > 0 ? -1 : 1;
        const bool bHorizontal = (GET_KEYSTATE_WPARAM(nWparam) & MK_SHIFT) != 0 ||
                                 (!pState->m_bShowVerticalScrollbar && pState->m_bShowHorizontalScrollbar);
        ScrollBy(
            *pState, !bHorizontal, nDirection * nLines * (bHorizontal ? Scale(hWindow, 32) : pState->m_nRowHeight));
        return 0;
    }
    case WM_SETCURSOR:
    {
        POINT tPoint{};
        GetCursorPos(&tPoint);
        ScreenToClient(hWindow, &tPoint);
        if (ScrollPartAt(*pState, tPoint) != ScrollPart::none)
        {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        if (pState->m_nResizingColumn >= 0 || HeaderSeparatorAt(*pState, tPoint) >= 0)
        {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return TRUE;
        }
        break;
    }
    case WM_LBUTTONDOWN:
    {
        SetFocus(hWindow);
        POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        const ScrollPart tScrollPart = ScrollPartAt(*pState, tPoint);
        if (tScrollPart != ScrollPart::none)
        {
            RECT tClient{};
            GetClientRect(hWindow, &tClient);
            if (tScrollPart == ScrollPart::vertical_thumb)
            {
                const RECT tThumb = VerticalThumb(*pState, tClient);
                pState->m_tDraggedScrollPart = tScrollPart;
                pState->m_nScrollDragOffset = tPoint.y - tThumb.top;
                SetCapture(hWindow);
            }
            else if (tScrollPart == ScrollPart::horizontal_thumb)
            {
                const RECT tThumb = HorizontalThumb(*pState, tClient);
                pState->m_tDraggedScrollPart = tScrollPart;
                pState->m_nScrollDragOffset = tPoint.x - tThumb.left;
                SetCapture(hWindow);
            }
            else if (tScrollPart == ScrollPart::vertical_track)
            {
                const RECT tThumb = VerticalThumb(*pState, tClient);
                ScrollBy(*pState,
                         true,
                         tPoint.y < tThumb.top ? -ViewportBodyHeight(*pState, tClient)
                                               : ViewportBodyHeight(*pState, tClient));
            }
            else
            {
                const RECT tThumb = HorizontalThumb(*pState, tClient);
                ScrollBy(*pState,
                         false,
                         tPoint.x < tThumb.left ? -ViewportWidth(*pState, tClient) : ViewportWidth(*pState, tClient));
            }
            return 0;
        }
        const int nSeparator = HeaderSeparatorAt(*pState, tPoint);
        if (nSeparator >= 0)
        {
            pState->m_nResizingColumn = nSeparator;
            pState->m_nResizeOriginX = tPoint.x;
            pState->m_nResizeOriginWidth = pState->m_arColumns[static_cast<std::size_t>(nSeparator)].width;
            SetCapture(hWindow);
            return 0;
        }
        if (tPoint.y < pState->m_nHeaderHeight)
        {
            const int nColumn = HeaderColumnAt(*pState, tPoint);
            if (nColumn >= 0 && pState->m_tHeaderClickHandler)
            {
                pState->m_tHeaderClickHandler(static_cast<std::size_t>(nColumn));
            }
            return 0;
        }
        const int nRow = HitRow(*pState, tPoint);
        const bool bControl = (nWparam & MK_CONTROL) != 0;
        const bool bShift = (nWparam & MK_SHIFT) != 0;
        if (nRow >= 0)
        {
            if (const auto tToggle = TreeToggleRect(*pState, nRow); tToggle && PtInRect(&*tToggle, tPoint))
            {
                SelectInternal(*pState, nRow, true, false, false);
                if (pState->m_tTreeToggleHandler)
                {
                    pState->m_tTreeToggleHandler(static_cast<std::size_t>(nRow));
                }
                return 0;
            }
            SelectInternal(*pState, nRow, !bControl, bControl, bShift);
            pState->m_bPointerDown = true;
            pState->m_bDragSent = false;
            pState->m_nPointerRow = nRow;
            pState->m_tPointerOrigin = tPoint;
            SetCapture(hWindow);
        }
        else if (tPoint.y >= pState->m_nHeaderHeight)
        {
            const std::vector<int> arPreviousSelection = bControl ? pState->m_arSelected : std::vector<int>{};
            if (!bControl)
            {
                ClearSelectionInternal(*pState, true);
            }
            if (pState->m_bMarqueeEnabled && !pState->m_bSingleSelection)
            {
                pState->m_bMarqueeArmed = true;
                pState->m_bMarqueeActive = false;
                pState->m_tMarqueeOrigin = tPoint;
                pState->m_tMarqueeCurrent = tPoint;
                pState->m_arMarqueeBaseSelection = arPreviousSelection;
                SetCapture(hWindow);
            }
        }
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        if (pState->m_tDraggedScrollPart != ScrollPart::none)
        {
            SetScrollFromThumb(*pState, tPoint);
            return 0;
        }
        if (pState->m_bMarqueeArmed)
        {
            if (!pState->m_bMarqueeActive &&
                (std::abs(tPoint.x - pState->m_tMarqueeOrigin.x) >= GetSystemMetrics(SM_CXDRAG) ||
                 std::abs(tPoint.y - pState->m_tMarqueeOrigin.y) >= GetSystemMetrics(SM_CYDRAG)))
            {
                pState->m_bMarqueeActive = true;
            }
            if (pState->m_bMarqueeActive)
            {
                RECT tClient{};
                GetClientRect(hWindow, &tClient);
                const int nBodyBottom = pState->m_nHeaderHeight + ViewportBodyHeight(*pState, tClient);
                if (tPoint.y < pState->m_nHeaderHeight)
                {
                    ScrollBy(*pState, true, -pState->m_nRowHeight);
                }
                else if (tPoint.y > nBodyBottom)
                {
                    ScrollBy(*pState, true, pState->m_nRowHeight);
                }
                UpdateMarqueeSelection(*pState, tPoint);
            }
            return 0;
        }
        if (pState->m_nResizingColumn >= 0)
        {
            Column &tColumn = pState->m_arColumns[static_cast<std::size_t>(pState->m_nResizingColumn)];
            int nWidth = std::max(tColumn.minimum_width,
                                  pState->m_nResizeOriginWidth + static_cast<int>(tPoint.x) - pState->m_nResizeOriginX);
            if (pState->m_bFillLastColumn &&
                static_cast<std::size_t>(pState->m_nResizingColumn) + 1 < pState->m_arColumns.size())
            {
                RECT tClient{};
                GetClientRect(hWindow, &tClient);
                int nReserved = pState->m_arColumns.back().minimum_width;
                for (std::size_t nIndex = 0; nIndex + 1 < pState->m_arColumns.size(); ++nIndex)
                {
                    if (nIndex != static_cast<std::size_t>(pState->m_nResizingColumn))
                    {
                        nReserved += std::max(1, pState->m_arColumns[nIndex].width);
                    }
                }
                const int nMaximum =
                    std::max(tColumn.minimum_width, static_cast<int>(tClient.right - tClient.left) - nReserved);
                nWidth = std::min(nWidth, nMaximum);
            }
            tColumn.width = nWidth;
            UpdateScrollbars(*pState);
            InvalidateRect(hWindow, nullptr, FALSE);
            return 0;
        }
        const ScrollPart tHoveredScroll = ScrollPartAt(*pState, tPoint);
        if (tHoveredScroll != pState->m_tHoveredScrollPart)
        {
            pState->m_tHoveredScrollPart = tHoveredScroll;
            InvalidateRect(hWindow, nullptr, FALSE);
        }
        const int nRow = HitRow(*pState, tPoint);
        if (nRow != pState->m_nHoverRow)
        {
            pState->m_nHoverRow = nRow;
            InvalidateRect(hWindow, nullptr, FALSE);
        }
        if (pState->m_bPointerDown && !pState->m_bDragSent && pState->m_nPointerRow >= 0 &&
            (std::abs(tPoint.x - pState->m_tPointerOrigin.x) >= GetSystemMetrics(SM_CXDRAG) ||
             std::abs(tPoint.y - pState->m_tPointerOrigin.y) >= GetSystemMetrics(SM_CYDRAG)))
        {
            pState->m_bDragSent = true;
            pState->m_bPointerDown = false;
            if (GetCapture() == hWindow)
            {
                ReleaseCapture();
            }
            Notify(*pState, LVN_BEGINDRAG, pState->m_nPointerRow, tPoint);
        }
        TRACKMOUSEEVENT tTracking{sizeof(tTracking), TME_LEAVE, hWindow, 0};
        TrackMouseEvent(&tTracking);
        return 0;
    }
    case WM_MOUSELEAVE:
        pState->m_nHoverRow = -1;
        pState->m_tHoveredScrollPart = ScrollPart::none;
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
        if (pState->m_bMarqueeArmed)
        {
            pState->m_bMarqueeArmed = false;
            pState->m_bMarqueeActive = false;
            pState->m_arMarqueeBaseSelection.clear();
            InvalidateRect(hWindow, nullptr, FALSE);
        }
        pState->m_bPointerDown = false;
        pState->m_tDraggedScrollPart = ScrollPart::none;
        if (pState->m_nResizingColumn >= 0)
        {
            pState->m_nResizingColumn = -1;
        }
        if (GetCapture() == hWindow)
        {
            ReleaseCapture();
        }
        return 0;
    case WM_CAPTURECHANGED:
        pState->m_bPointerDown = false;
        pState->m_bMarqueeArmed = false;
        pState->m_bMarqueeActive = false;
        pState->m_arMarqueeBaseSelection.clear();
        pState->m_nResizingColumn = -1;
        pState->m_tDraggedScrollPart = ScrollPart::none;
        return 0;
    case WM_LBUTTONDBLCLK:
    {
        POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        const int nRow = HitRow(*pState, tPoint);
        if (nRow >= 0)
        {
            Notify(*pState, NM_DBLCLK, nRow, tPoint);
        }
        return 0;
    }
    case WM_RBUTTONUP:
    {
        SetFocus(hWindow);
        POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        const int nRow = HitRow(*pState, tPoint);
        if (nRow >= 0 && !ContainsSelection(*pState, nRow))
        {
            SelectInternal(*pState, nRow, true, false, false);
        }
        Notify(*pState, NM_RCLICK, nRow, tPoint);
        return 0;
    }
    case WM_KEYDOWN:
    {
        if (pState->m_nRows == 0)
        {
            return 0;
        }
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0 && (nWparam == 'A' || nWparam == 'a') &&
            !pState->m_bSingleSelection)
        {
            pState->m_arSelected.resize(pState->m_nRows);
            std::iota(pState->m_arSelected.begin(), pState->m_arSelected.end(), 0);
            pState->m_nFocusedRow = pState->m_arSelected.empty() ? -1 : pState->m_arSelected.back();
            SelectionChanged(*pState);
            return 0;
        }
        int nRow = pState->m_nFocusedRow >= 0 ? pState->m_nFocusedRow : 0;
        RECT tClient{};
        GetClientRect(hWindow, &tClient);
        const int nPage =
            std::max(1, (static_cast<int>(tClient.bottom) - pState->m_nHeaderHeight) / pState->m_nRowHeight);
        switch (nWparam)
        {
        case VK_UP:
            --nRow;
            break;
        case VK_DOWN:
            ++nRow;
            break;
        case VK_HOME:
            nRow = 0;
            break;
        case VK_END:
            nRow = static_cast<int>(pState->m_nRows - 1);
            break;
        case VK_PRIOR:
            nRow -= nPage;
            break;
        case VK_NEXT:
            nRow += nPage;
            break;
        default:
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }
        nRow = std::clamp(nRow, 0, static_cast<int>(pState->m_nRows - 1));
        const bool bShift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        SelectInternal(*pState, nRow, !bShift, false, bShift);
        EnsureRowVisible(*pState, nRow);
        return 0;
    }
    case WM_SETFOCUS:
        Notify(*pState, NM_SETFOCUS, pState->m_nFocusedRow);
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_KILLFOCUS:
    case WM_THEMECHANGED:
    case WM_DPICHANGED_AFTERPARENT:
        UpdateScrollbars(*pState);
        InvalidateRect(hWindow, nullptr, FALSE);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
        pState->m_hWindow = nullptr;
        if (!pState->m_nPaintDepth)
        {
            delete pState;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    default:
        break;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

bool Register(HINSTANCE instance)
{
    WNDCLASSEXW tWindowClass{sizeof(tWindowClass)};
    tWindowClass.style = CS_DBLCLKS;
    tWindowClass.lpfnWndProc = &WindowProc;
    tWindowClass.hInstance = instance;
    tWindowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWindowClass.hbrBackground = nullptr;
    tWindowClass.lpszClassName = chKTableClass;
    const ATOM tAtom = RegisterClassExW(&tWindowClass);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

} // namespace

void ReleaseSharedBackBuffer() noexcept
{
    auto &tBuffer = TableBackBuffer();
    if (tBuffer.m_nBorrowers != 0)
    {
        tBuffer.m_bReleasePending = true;
    }
    else
    {
        ReleaseBackBuffer(tBuffer);
    }
}

std::size_t SharedBackBufferBytes() noexcept
{
    const auto &tBuffer = TableBackBuffer();
    BITMAP tBitmap{};
    constexpr int nBitmapSize = static_cast<int>(sizeof(BITMAP));
    if (!tBuffer.m_hBitmap || GetObjectW(tBuffer.m_hBitmap, nBitmapSize, &tBitmap) != nBitmapSize)
    {
        return 0;
    }
    return static_cast<std::size_t>(tBitmap.bmWidthBytes) * tBitmap.bmHeight;
}

HWND Create(HINSTANCE instance, HWND hParent, int nControlId, bool bSingleSelection, DWORD nExtraStyle)
{
    if (!Register(instance))
    {
        return nullptr;
    }
    const TCreateParameters tParameters{bSingleSelection, (nExtraStyle & WS_BORDER) != 0};
    return CreateWindowExW(0,
                           chKTableClass,
                           L"",
                           WS_CHILD | WS_VISIBLE | WS_TABSTOP | (nExtraStyle & ~WS_BORDER),
                           0,
                           0,
                           0,
                           0,
                           hParent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(nControlId)),
                           instance,
                           const_cast<TCreateParameters *>(&tParameters));
}

void SetColumns(HWND hTable, std::span<const Column> arColumns)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_arColumns.assign(arColumns.begin(), arColumns.end());
        pState->m_hColumnFonts.resize(pState->m_arColumns.size(), nullptr);
        for (Column &tColumn : pState->m_arColumns)
        {
            tColumn.minimum_width = std::max(1, tColumn.minimum_width);
            tColumn.width = std::max(tColumn.minimum_width, tColumn.width);
        }
        UpdateScrollbars(*pState);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetColumnFont(HWND hTable, std::size_t nColumn, HFONT hFont)
{
    if (TState *pState = GetState(hTable); pState && nColumn < pState->m_arColumns.size())
    {
        if (pState->m_hColumnFonts.size() < pState->m_arColumns.size())
        {
            pState->m_hColumnFonts.resize(pState->m_arColumns.size(), nullptr);
        }
        pState->m_hColumnFonts[nColumn] = hFont;
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetFillLastColumn(HWND hTable, bool bEnabled)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_bFillLastColumn = bEnabled;
        UpdateScrollbars(*pState);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetColumnWidths(HWND hTable, std::span<const int> arWidths)
{
    if (TState *pState = GetState(hTable))
    {
        const std::size_t nCount = std::min(arWidths.size(), pState->m_arColumns.size());
        bool bChanged = false;
        for (std::size_t nIndex = 0; nIndex < nCount; ++nIndex)
        {
            const int nWidth = std::max(pState->m_arColumns[nIndex].minimum_width, arWidths[nIndex]);
            bChanged = bChanged || pState->m_arColumns[nIndex].width != nWidth;
            pState->m_arColumns[nIndex].width = nWidth;
        }
        if (bChanged)
        {
            UpdateScrollbars(*pState);
            InvalidateRect(hTable, nullptr, FALSE);
        }
    }
}

void SetColumnWidth(HWND hTable, std::size_t nColumn, int nWidth)
{
    if (TState *pState = GetState(hTable); pState && nColumn < pState->m_arColumns.size())
    {
        pState->m_arColumns[nColumn].width = std::max(pState->m_arColumns[nColumn].minimum_width, nWidth);
        UpdateScrollbars(*pState);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

int ColumnWidth(HWND hTable, std::size_t nColumn)
{
    if (TState *pState = GetState(hTable); pState && nColumn < pState->m_arColumns.size())
    {
        return pState->m_arColumns[nColumn].width;
    }
    return 0;
}

std::size_t ColumnCount(HWND hTable)
{
    const TState *pState = GetState(hTable);
    return pState ? pState->m_arColumns.size() : 0U;
}

void SetTextProvider(HWND hTable, TextProvider tProvider)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_tTextProvider = std::move(tProvider);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetImageProvider(HWND hTable, ImageProvider tProvider)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_tImageProvider = std::move(tProvider);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetIndentProvider(HWND hTable, IndentProvider tProvider)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_tIndentProvider = std::move(tProvider);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetTreeProvider(HWND hTable, TreeProvider tProvider, TreeToggleHandler tToggleHandler)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_tTreeProvider = std::move(tProvider);
        pState->m_tTreeToggleHandler = std::move(tToggleHandler);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetMarqueeSelection(HWND hTable, const bool bEnabled)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_bMarqueeEnabled = bEnabled;
        if (!bEnabled)
        {
            pState->m_bMarqueeArmed = false;
            pState->m_bMarqueeActive = false;
            pState->m_arMarqueeBaseSelection.clear();
        }
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetProgressProvider(HWND hTable, ProgressProvider tProvider)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_tProgressProvider = std::move(tProvider);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetHeaderClickHandler(HWND hTable, HeaderClickHandler tHandler)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_tHeaderClickHandler = std::move(tHandler);
    }
}

void SetSortIndicator(HWND hTable, const std::optional<std::size_t> nColumn, const bool bAscending)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_nSortColumn = nColumn && *nColumn < pState->m_arColumns.size() ? nColumn : std::nullopt;
        pState->m_bSortAscending = bAscending;
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetImageList(HWND hTable, HIMAGELIST tImages)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_tImages = tImages;
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void SetRowCount(HWND hTable, std::size_t nRows, bool bPreserveScroll)
{
    if (TState *pState = GetState(hTable))
    {
        pState->m_nRows = nRows;
        std::erase_if(pState->m_arSelected,
                      [nRows](const int nRow)
                      {
                          return nRow < 0 || static_cast<std::size_t>(nRow) >= nRows;
                      });
        if (pState->m_nFocusedRow >= 0 && static_cast<std::size_t>(pState->m_nFocusedRow) >= nRows)
        {
            pState->m_nFocusedRow = pState->m_arSelected.empty() ? -1 : pState->m_arSelected.back();
        }
        if (pState->m_nDropTargetRow >= 0 && static_cast<std::size_t>(pState->m_nDropTargetRow) >= nRows)
        {
            pState->m_nDropTargetRow = -1;
        }
        if (!bPreserveScroll)
        {
            pState->m_nScrollY = 0;
        }
        UpdateScrollbars(*pState);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

std::size_t RowCount(HWND hTable)
{
    const TState *pState = GetState(hTable);
    return pState ? pState->m_nRows : 0U;
}

std::vector<int> SelectedRows(HWND hTable)
{
    const TState *pState = GetState(hTable);
    return pState ? pState->m_arSelected : std::vector<int>{};
}

int SelectedRow(HWND hTable)
{
    const TState *pState = GetState(hTable);
    return pState && !pState->m_arSelected.empty() ? pState->m_arSelected.front() : -1;
}

bool IsRowSelected(HWND hTable, int nRow)
{
    const TState *pState = GetState(hTable);
    return pState && ContainsSelection(*pState, nRow);
}

void SelectRow(HWND hTable, int nRow, bool bClearExisting)
{
    if (TState *pState = GetState(hTable))
    {
        SelectInternal(*pState, nRow, bClearExisting, false, false);
        EnsureRowVisible(*pState, nRow);
    }
}

void SetSelectedRows(HWND hTable, std::span<const int> arRows, const bool bNotify)
{
    if (TState *pState = GetState(hTable))
    {
        std::vector<int> arSelected;
        arSelected.reserve(pState->m_bSingleSelection ? std::min<std::size_t>(1, arRows.size()) : arRows.size());
        for (const int nRow : arRows)
        {
            if (nRow >= 0 && static_cast<std::size_t>(nRow) < pState->m_nRows)
            {
                arSelected.push_back(nRow);
                if (pState->m_bSingleSelection)
                {
                    break;
                }
            }
        }
        std::sort(arSelected.begin(), arSelected.end());
        arSelected.erase(std::unique(arSelected.begin(), arSelected.end()), arSelected.end());
        const bool bChanged = pState->m_arSelected != arSelected;
        pState->m_arSelected = std::move(arSelected);
        pState->m_nFocusedRow = pState->m_arSelected.empty() ? -1 : pState->m_arSelected.front();
        pState->m_nAnchorRow = pState->m_nFocusedRow;
        if (bChanged && bNotify)
        {
            SelectionChanged(*pState);
        }
        else if (bChanged)
        {
            InvalidateRect(hTable, nullptr, FALSE);
        }
    }
}

ScopedRedraw::ScopedRedraw(HWND hTable) noexcept : m_hTable(hTable)
{
    // WM_SETREDRAW(TRUE)会设置WS_VISIBLE；隐藏标签不能因一次模型更新被意外显示。
    m_bSuspended = (GetWindowLongPtrW(m_hTable, GWL_STYLE) & WS_VISIBLE) != 0;
    if (m_bSuspended)
    {
        SendMessageW(m_hTable, WM_SETREDRAW, FALSE, 0);
    }
}

ScopedRedraw::~ScopedRedraw()
{
    if (IsWindow(m_hTable))
    {
        if (m_bSuspended)
        {
            SendMessageW(m_hTable, WM_SETREDRAW, TRUE, 0);
        }
        InvalidateRect(m_hTable, nullptr, FALSE);
    }
}

ViewportPosition GetViewportPosition(HWND hTable)
{
    const TState *pState = GetState(hTable);
    if (!pState)
    {
        return {};
    }
    return {static_cast<std::size_t>(pState->m_nScrollY / pState->m_nRowHeight),
            pState->m_nScrollY % pState->m_nRowHeight,
            pState->m_nScrollX};
}

void SetViewportPosition(HWND hTable, ViewportPosition tPosition)
{
    if (TState *pState = GetState(hTable))
    {
        const auto tMaximumRow = static_cast<std::size_t>((std::numeric_limits<int>::max)() / pState->m_nRowHeight);
        const auto tVertical =
            static_cast<std::int64_t>(std::min(tPosition.top_row, tMaximumRow)) * pState->m_nRowHeight +
            std::clamp(tPosition.row_offset, 0, pState->m_nRowHeight - 1);
        pState->m_nScrollY = static_cast<int>(std::min<std::int64_t>(tVertical, (std::numeric_limits<int>::max)()));
        pState->m_nScrollX = std::max(0, tPosition.horizontal_offset);
        UpdateScrollbars(*pState);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void EnsureCellVisible(HWND hTable, const std::size_t nRow, const std::size_t nColumn)
{
    if (TState *pState = GetState(hTable))
    {
        if (nRow >= pState->m_nRows || nColumn >= pState->m_arColumns.size())
        {
            return;
        }
        EnsureRowVisible(*pState, static_cast<int>(nRow));
        RECT tClient{};
        GetClientRect(hTable, &tClient);
        int nLeft = 0;
        for (std::size_t nIndex = 0; nIndex < nColumn; ++nIndex)
        {
            nLeft += std::max(1, pState->m_arColumns[nIndex].width);
        }
        const int nRight = nLeft + std::max(1, pState->m_arColumns[nColumn].width);
        const int nViewport = ViewportWidth(*pState, tClient);
        if (nLeft < pState->m_nScrollX)
        {
            pState->m_nScrollX = nLeft;
        }
        else if (nRight > pState->m_nScrollX + nViewport)
        {
            pState->m_nScrollX = std::max(0, nRight - nViewport);
        }
        UpdateScrollbars(*pState);
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

void ClearSelection(HWND hTable)
{
    if (TState *pState = GetState(hTable))
    {
        ClearSelectionInternal(*pState, true);
    }
}

void SetDropTargetRow(HWND hTable, int nRow)
{
    if (TState *pState = GetState(hTable))
    {
        if (nRow < 0 || static_cast<std::size_t>(nRow) >= pState->m_nRows)
        {
            nRow = -1;
        }
        if (pState->m_nDropTargetRow == nRow)
        {
            return;
        }
        pState->m_nDropTargetRow = nRow;
        InvalidateRect(hTable, nullptr, FALSE);
    }
}

int HitTest(HWND hTable, POINT tClientPoint)
{
    const TState *pState = GetState(hTable);
    return pState ? HitRow(*pState, tClientPoint) : -1;
}

std::optional<RECT> CellTextRect(HWND hTable, const std::size_t nRow, const std::size_t nColumn)
{
    const TState *pState = GetState(hTable);
    if (!pState || nRow >= pState->m_nRows || nColumn >= pState->m_arColumns.size())
    {
        return std::nullopt;
    }
    RECT tClient{};
    GetClientRect(hTable, &tClient);
    const int nViewportRight = tClient.left + ViewportWidth(*pState, tClient);
    const int nBodyBottom = pState->m_nHeaderHeight + ViewportBodyHeight(*pState, tClient);
    const int nRowTop = pState->m_nHeaderHeight + static_cast<int>(nRow) * pState->m_nRowHeight - pState->m_nScrollY;
    if (nRowTop + pState->m_nRowHeight <= pState->m_nHeaderHeight || nRowTop >= nBodyBottom)
    {
        return std::nullopt;
    }

    int nX = -pState->m_nScrollX;
    for (std::size_t nIndex = 0; nIndex < nColumn; ++nIndex)
    {
        nX += std::max(1, pState->m_arColumns[nIndex].width);
    }
    RECT tText{nX + Scale(hTable, 7),
               nRowTop,
               nX + std::max(1, pState->m_arColumns[nColumn].width) - Scale(hTable, 7),
               nRowTop + pState->m_nRowHeight};
    if (nColumn == 0 && pState->m_tImages && pState->m_tImageProvider)
    {
        if (pState->m_tTreeProvider)
        {
            if (const auto tTree = pState->m_tTreeProvider(nRow))
            {
                tText.left += (static_cast<int>(tTree->depth) + 1) * TreeSlotWidth(*pState);
            }
        }
        else if (pState->m_tIndentProvider)
        {
            tText.left += std::max(0, pState->m_tIndentProvider(nRow));
        }
        const int nImage = pState->m_tImageProvider(nRow);
        if (nImage >= 0)
        {
            int nIconWidth = Scale(hTable, 16);
            int nIconHeight = nIconWidth;
            ImageList_GetIconSize(pState->m_tImages, &nIconWidth, &nIconHeight);
            tText.left += nIconWidth + Scale(hTable, 5);
        }
    }
    tText.left = std::max<LONG>(tText.left, tClient.left);
    tText.right = std::min<LONG>(tText.right, nViewportRight);
    tText.top = std::max<LONG>(tText.top, pState->m_nHeaderHeight);
    tText.bottom = std::min<LONG>(tText.bottom, nBodyBottom);
    if (tText.right <= tText.left || tText.bottom <= tText.top)
    {
        return std::nullopt;
    }
    return tText;
}

void Refresh(HWND hTable, bool bErase)
{
    InvalidateRect(hTable, nullptr, bErase ? TRUE : FALSE);
}

void RefreshRows(HWND hTable, std::span<const std::size_t> arRows)
{
    const TState *pState = GetState(hTable);
    if (!pState || arRows.empty())
    {
        return;
    }
    RECT tClient{};
    GetClientRect(hTable, &tClient);
    const int nBodyBottom = pState->m_nHeaderHeight + ViewportBodyHeight(*pState, tClient);
    std::vector<std::size_t> arVisible;
    arVisible.reserve(arRows.size());
    for (const auto tRow : arRows)
    {
        if (tRow >= pState->m_nRows || tRow > static_cast<std::size_t>(INT_MAX / pState->m_nRowHeight))
        {
            continue;
        }
        const int nTop = pState->m_nHeaderHeight + static_cast<int>(tRow) * pState->m_nRowHeight - pState->m_nScrollY;
        if (nTop < nBodyBottom && nTop + pState->m_nRowHeight > pState->m_nHeaderHeight)
        {
            arVisible.push_back(tRow);
        }
    }
    std::sort(arVisible.begin(), arVisible.end());
    arVisible.erase(std::unique(arVisible.begin(), arVisible.end()), arVisible.end());
    for (std::size_t nIndex = 0; nIndex < arVisible.size();)
    {
        std::size_t nEnd = nIndex + 1;
        while (nEnd < arVisible.size() && arVisible[nEnd] == arVisible[nEnd - 1] + 1)
        {
            ++nEnd;
        }
        const int nFirst =
            pState->m_nHeaderHeight + static_cast<int>(arVisible[nIndex]) * pState->m_nRowHeight - pState->m_nScrollY;
        const int nLast = pState->m_nHeaderHeight + static_cast<int>(arVisible[nEnd - 1] + 1) * pState->m_nRowHeight -
                          pState->m_nScrollY;
        RECT tRegion{
            tClient.left, std::max(nFirst, pState->m_nHeaderHeight), tClient.right, std::min(nLast, nBodyBottom)};
        InvalidateRect(hTable, &tRegion, FALSE);
        nIndex = nEnd;
    }
}

void ApplyTheme(HWND hTable)
{
    if (TState *pState = GetState(hTable))
    {
        UpdateScrollbars(*pState);
        InvalidateRect(hTable, nullptr, TRUE);
    }
}

} // namespace SLink::ui::table
