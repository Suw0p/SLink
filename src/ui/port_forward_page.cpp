// 端口转发规则输入、表格显示、代理开关和防火墙辅助进程开关的页面实现。
#include "ui/port_forward_page.hpp"

#include "ui/retained_ui.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>
#include <windowsx.h>

namespace SLink::ui
{
namespace
{

constexpr wchar_t chKPageClass[] = L"SLink.PortForwardPage";
constexpr wchar_t chKInputFrameClass[] = L"SLink.PortForwardInputFrame";
constexpr int nKBindEditId = 5101;
constexpr int nKTargetEditId = 5102;
constexpr int nKHelperToggleId = 5103;
constexpr int nKAddForwardId = 5104;
constexpr int nKStopFirstId = 5200;
constexpr int nKFirewallFirstId = 15200;
constexpr int nKProxyFirstId = 25200;

bool RegisterClassOnce(HINSTANCE instance, const wchar_t *pName, WNDPROC tProcedure)
{
    WNDCLASSEXW tWc{sizeof(tWc)};
    tWc.style = CS_HREDRAW | CS_VREDRAW;
    tWc.lpfnWndProc = tProcedure;
    tWc.hInstance = instance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWc.lpszClassName = pName;
    const ATOM tAtom = RegisterClassExW(&tWc);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

std::wstring Trim(std::wstring sValue)
{
    const auto tNonSpace = [](wchar_t chCh)
    {
        return !iswspace(chCh);
    };
    sValue.erase(sValue.begin(), std::find_if(sValue.begin(), sValue.end(), tNonSpace));
    sValue.erase(std::find_if(sValue.rbegin(), sValue.rend(), tNonSpace).base(), sValue.end());
    return sValue;
}

std::optional<std::uint16_t> ParsePort(std::wstring_view sText)
{
    if (sText.empty() || sText.size() > 5)
    {
        return std::nullopt;
    }
    unsigned nValue = 0;
    for (const wchar_t chDigit : sText)
    {
        if (!iswdigit(chDigit))
        {
            return std::nullopt;
        }
        nValue = nValue * 10U + static_cast<unsigned>(chDigit - L'0');
    }
    if (nValue == 0 || nValue > 65535U)
    {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(nValue);
}

bool IsIpv4(std::wstring_view sText)
{
    int nGroups = 0;
    std::size_t nBegin = 0;
    while (nBegin <= sText.size())
    {
        const std::size_t nEnd = sText.find(L'.', nBegin);
        const std::wstring_view sGroup =
            sText.substr(nBegin, nEnd == std::wstring_view::npos ? std::wstring_view::npos : nEnd - nBegin);
        if (sGroup.empty() || sGroup.size() > 3)
        {
            return false;
        }
        unsigned nValue = 0;
        for (const wchar_t chDigit : sGroup)
        {
            if (!iswdigit(chDigit))
            {
                return false;
            }
            nValue = nValue * 10U + static_cast<unsigned>(chDigit - L'0');
        }
        if (nValue > 255U)
        {
            return false;
        }
        ++nGroups;
        if (nEnd == std::wstring_view::npos)
        {
            break;
        }
        nBegin = nEnd + 1;
    }
    return nGroups == 4;
}

std::string NarrowIpv4(std::wstring_view sValue)
{
    std::string sResult;
    sResult.reserve(sValue.size());
    for (const wchar_t chCharacter : sValue)
    {
        sResult.push_back(static_cast<char>(chCharacter));
    }
    return sResult;
}

LRESULT CALLBACK InputFrameProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    switch (nMessage)
    {
    case WM_COMMAND:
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
        const int nDiameter = detail::ScaleForDpi(8, nDpi);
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

} // namespace

std::optional<PortForwardRequest> ParsePortForwardRequest(std::wstring sBindText, std::wstring sTargetText)
{
    const std::wstring sBind = Trim(std::move(sBindText));
    const std::wstring sTarget = Trim(std::move(sTargetText));
    PortForwardRequest tRequest;
    const std::size_t nBindColon = sBind.rfind(L':');
    if (nBindColon == std::wstring::npos)
    {
        const auto tPort = ParsePort(sBind);
        if (!tPort)
        {
            return std::nullopt;
        }
        tRequest.bind_address = "127.0.0.1";
        tRequest.local_port = *tPort;
    }
    else
    {
        const std::wstring_view sAddress(sBind.data(), nBindColon);
        const auto tPort = ParsePort(std::wstring_view(sBind).substr(nBindColon + 1));
        if (!tPort || (sAddress != L"127.0.0.1" && sAddress != L"0.0.0.0"))
        {
            return std::nullopt;
        }
        tRequest.bind_address = NarrowIpv4(sAddress);
        tRequest.local_port = *tPort;
    }
    const std::size_t nTargetColon = sTarget.rfind(L':');
    if (nTargetColon == std::wstring::npos)
    {
        return std::nullopt;
    }
    const std::wstring_view sTargetAddress(sTarget.data(), nTargetColon);
    const auto tTargetPort = ParsePort(std::wstring_view(sTarget).substr(nTargetColon + 1));
    if (!tTargetPort || !IsIpv4(sTargetAddress))
    {
        return std::nullopt;
    }
    tRequest.target_address = NarrowIpv4(sTargetAddress);
    tRequest.target_port = *tTargetPort;
    return tRequest;
}

// 页面 entries 是数据库/控制器状态的 UI 镜像。开关处于 busy 时禁止重复点击，异步
// 回调按 bind_address + port 更新对应行，避免同端口不同监听地址相互覆盖。
struct PortForwardPage::Impl
{
    HINSTANCE m_hInstance{};
    HWND m_hHwnd{};
    HWND m_hBindFrame{};
    HWND m_hBindEdit{};
    HWND m_hTargetFrame{};
    HWND m_hTargetEdit{};
    HFONT m_hFont{};
    detail::UiSurface m_tSurface;
    StartRequestedCallback m_tStartRequested;
    DeleteRequestedCallback m_tDeleteRequested;
    ProxyRequestedCallback m_tProxyRequested;
    FirewallHelperRequestedCallback m_tHelperRequested;
    FirewallRuleRequestedCallback m_tFirewallRequested;
    FirewallHelperUiState m_tHelperState{FirewallHelperUiState::off};
    std::wstring m_sHelperMessage;
    std::vector<PortForwardEntry> m_arEntries;
    std::size_t m_nFirstVisibleEntry{};
    std::size_t m_nVisibleEntryCount{};
    int m_nWheelDeltaRemainder{};
    bool m_bDraggingScrollThumb{};
    int m_nScrollDragOffset{};
    RECT m_tScrollTrack{};
    RECT m_tScrollThumb{};

    [[nodiscard]] bool HasVerticalScroll() const noexcept
    {
        return m_nVisibleEntryCount > 0 && m_arEntries.size() > m_nVisibleEntryCount;
    }

    [[nodiscard]] std::size_t MaximumFirstVisible() const noexcept
    {
        return m_arEntries.size() > m_nVisibleEntryCount ? m_arEntries.size() - m_nVisibleEntryCount : 0U;
    }

    void ScrollRows(int nRows)
    {
        const auto tMaximum = MaximumFirstVisible();
        const auto tCurrent = static_cast<long long>(m_nFirstVisibleEntry);
        m_nFirstVisibleEntry =
            static_cast<std::size_t>(std::clamp<long long>(tCurrent + nRows, 0, static_cast<long long>(tMaximum)));
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        Layout(tRect.right, tRect.bottom);
    }

    [[nodiscard]] bool PointIn(const RECT &tRect, POINT tPoint) const noexcept
    {
        return tPoint.x >= tRect.left && tPoint.x < tRect.right && tPoint.y >= tRect.top && tPoint.y < tRect.bottom;
    }

    void DragScrollThumb(int nMouseY)
    {
        if (!HasVerticalScroll())
        {
            return;
        }
        const int nThumbHeight = static_cast<int>(m_tScrollThumb.bottom - m_tScrollThumb.top);
        const int nTravel = std::max(0, static_cast<int>(m_tScrollTrack.bottom - m_tScrollTrack.top) - nThumbHeight);
        if (nTravel == 0)
        {
            return;
        }
        const int nThumbTop = std::clamp(nMouseY - m_nScrollDragOffset,
                                         static_cast<int>(m_tScrollTrack.top),
                                         static_cast<int>(m_tScrollTrack.bottom) - nThumbHeight);
        const auto tMaximum = MaximumFirstVisible();
        const auto tNext = static_cast<std::size_t>(
            (static_cast<long long>(nThumbTop - m_tScrollTrack.top) * static_cast<long long>(tMaximum) + nTravel / 2) /
            nTravel);
        if (tNext == m_nFirstVisibleEntry)
        {
            return;
        }
        m_nFirstVisibleEntry = tNext;
        RECT tRect{};
        GetClientRect(m_hHwnd, &tRect);
        Layout(tRect.right, tRect.bottom);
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
        case WM_SIZE:
            pSelf->Layout(LOWORD(nLparam), HIWORD(nLparam));
            return 0;
        case WM_MOUSEMOVE:
            if (pSelf->m_bDraggingScrollThumb)
            {
                pSelf->DragScrollThumb(GET_Y_LPARAM(nLparam));
                return 0;
            }
            pSelf->m_tSurface.PointerMove({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            return 0;
        case WM_MOUSELEAVE:
            pSelf->m_tSurface.PointerLeave();
            return 0;
        case WM_LBUTTONDOWN:
        {
            const POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
            if (pSelf->HasVerticalScroll() && pSelf->PointIn(pSelf->m_tScrollThumb, tPoint))
            {
                pSelf->m_bDraggingScrollThumb = true;
                pSelf->m_nScrollDragOffset = tPoint.y - pSelf->m_tScrollThumb.top;
                SetCapture(hWindow);
                return 0;
            }
            if (pSelf->HasVerticalScroll() && pSelf->PointIn(pSelf->m_tScrollTrack, tPoint))
            {
                pSelf->ScrollRows(tPoint.y < pSelf->m_tScrollThumb.top ? -static_cast<int>(pSelf->m_nVisibleEntryCount)
                                                                       : static_cast<int>(pSelf->m_nVisibleEntryCount));
                return 0;
            }
            pSelf->m_tSurface.PointerDown({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            return 0;
        }
        case WM_LBUTTONUP:
        {
            if (pSelf->m_bDraggingScrollThumb)
            {
                pSelf->m_bDraggingScrollThumb = false;
                if (GetCapture() == hWindow)
                {
                    ReleaseCapture();
                }
                return 0;
            }
            const auto tClicked = pSelf->m_tSurface.PointerUp({GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)});
            if (!tClicked)
            {
                return 0;
            }
            if (*tClicked == nKAddForwardId)
            {
                pSelf->Submit();
            }
            else if (*tClicked == nKHelperToggleId)
            {
                const bool bEnable = pSelf->m_tHelperState == FirewallHelperUiState::off ||
                                     pSelf->m_tHelperState == FirewallHelperUiState::error;
                pSelf->m_tHelperState = bEnable ? FirewallHelperUiState::starting : FirewallHelperUiState::stopping;
                if (pSelf->m_tHelperRequested)
                {
                    pSelf->m_tHelperRequested(bEnable);
                }
                RECT tRect{};
                GetClientRect(pSelf->m_hHwnd, &tRect);
                pSelf->Layout(tRect.right, tRect.bottom);
            }
            else if (*tClicked >= nKProxyFirstId)
            {
                const std::size_t nIndex = static_cast<std::size_t>(*tClicked - nKProxyFirstId);
                if (nIndex < pSelf->m_arEntries.size() && pSelf->m_tProxyRequested)
                {
                    auto &tEntry = pSelf->m_arEntries[nIndex];
                    tEntry.proxy_busy = true;
                    pSelf->m_tProxyRequested(tEntry.bind_address, tEntry.local_port, !tEntry.proxy_enabled);
                    RECT tRect{};
                    GetClientRect(pSelf->m_hHwnd, &tRect);
                    pSelf->Layout(tRect.right, tRect.bottom);
                }
            }
            else if (*tClicked >= nKFirewallFirstId)
            {
                const std::size_t nIndex = static_cast<std::size_t>(*tClicked - nKFirewallFirstId);
                if (nIndex < pSelf->m_arEntries.size() && pSelf->m_tFirewallRequested)
                {
                    auto &tEntry = pSelf->m_arEntries[nIndex];
                    tEntry.firewall_busy = true;
                    pSelf->m_tFirewallRequested(tEntry.bind_address, tEntry.local_port, !tEntry.firewall_open);
                    RECT tRect{};
                    GetClientRect(pSelf->m_hHwnd, &tRect);
                    pSelf->Layout(tRect.right, tRect.bottom);
                }
            }
            else if (*tClicked >= nKStopFirstId)
            {
                const std::size_t nIndex = static_cast<std::size_t>(*tClicked - nKStopFirstId);
                if (nIndex < pSelf->m_arEntries.size() && pSelf->m_tDeleteRequested)
                {
                    pSelf->m_tDeleteRequested(pSelf->m_arEntries[nIndex].bind_address,
                                              pSelf->m_arEntries[nIndex].local_port);
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            pSelf->m_bDraggingScrollThumb = false;
            pSelf->m_tSurface.CancelPointer();
            return 0;
        case WM_MOUSEWHEEL:
        {
            if (!pSelf->HasVerticalScroll())
            {
                return 0;
            }
            pSelf->m_nWheelDeltaRemainder += GET_WHEEL_DELTA_WPARAM(nWparam);
            const int nSteps = pSelf->m_nWheelDeltaRemainder / WHEEL_DELTA;
            pSelf->m_nWheelDeltaRemainder %= WHEEL_DELTA;
            if (nSteps != 0)
            {
                pSelf->ScrollRows(-nSteps * 3);
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (pSelf->m_tSurface.hovered_id() == nKAddForwardId ||
                pSelf->m_tSurface.hovered_id() == nKHelperToggleId || pSelf->m_tSurface.hovered_id() >= nKStopFirstId)
            {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            pSelf->m_tSurface.Paint(detail::UiColor(detail::kWindowColor));
            return 0;
        case WM_NCDESTROY:
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
            pSelf->m_hHwnd = nullptr;
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        default:
            break;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    void Submit()
    {
        std::array<wchar_t, 128> arBindBuffer{};
        std::array<wchar_t, 128> arTargetBuffer{};
        GetWindowTextW(m_hBindEdit, arBindBuffer.data(), static_cast<int>(arBindBuffer.size()));
        GetWindowTextW(m_hTargetEdit, arTargetBuffer.data(), static_cast<int>(arTargetBuffer.size()));
        auto tRequest = ParsePortForwardRequest(arBindBuffer.data(), arTargetBuffer.data());
        if (!tRequest)
        {
            ::SLink::ui::ShowMessageDialog(m_hHwnd,
                                           L"本机监听可填写：3000、127.0.0.1:3000 或 0.0.0.0:3000。\r\n"
                                           L"转发目标请填写服务器 IPv4 和端口，例如 10.0.0.20:8080。",
                                           L"端口转发地址无效",
                                           MB_OK | MB_ICONWARNING);
            return;
        }
        if (m_tStartRequested)
        {
            m_tStartRequested(std::move(*tRequest));
        }
    }

    void BuildSurface(int nWidth, int nHeight)
    {
        m_tSurface.ClearElements();
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const float fScale = static_cast<float>(nDpi) / 96.0F;
        const float fPad = 18.0F * fScale;
        const float fTop = 16.0F * fScale;
        const float fInputHeight = 30.0F * fScale;
        const float fHeaderTop = fTop + fInputHeight + 18.0F * fScale;
        const float fHeaderHeight = 34.0F * fScale;
        const float fTableRight = std::max(fPad, static_cast<float>(nWidth) - fPad);
        const float fTableWidth = std::max(0.0F, fTableRight - fPad);
        const float fFirst = fPad + fTableWidth * 0.26F;
        const float fSecond = fPad + fTableWidth * 0.51F;
        const float fThird = fPad + fTableWidth * 0.78F;
        const float fToggleWidth = 42.0F * fScale;
        const float fToggleHeight = 22.0F * fScale;
        const float fInputGap = 8.0F * fScale;
        const float fInputAvailable = std::max(0.0F, static_cast<float>(nWidth) - fPad * 2.0F - fInputGap);
        const float fBindWidth = fInputAvailable * 0.26F;
        const float fTargetWidth = fInputAvailable * 0.25F;
        const float fAddLeft = fPad + fBindWidth + fInputGap + fTargetWidth + fInputGap;
        const float fAddRight = fAddLeft + fInputHeight;
        const bool bHelperOn = m_tHelperState == FirewallHelperUiState::running;
        const bool bHelperTransition =
            m_tHelperState == FirewallHelperUiState::starting || m_tHelperState == FirewallHelperUiState::stopping;
        std::wstring sStateText = m_sHelperMessage;
        if (sStateText.empty() && m_tHelperState == FirewallHelperUiState::starting)
        {
            sStateText = L"正在请求管理员授权...";
        }
        else if (sStateText.empty() && m_tHelperState == FirewallHelperUiState::stopping)
        {
            sStateText = L"正在清理防火墙规则...";
        }
        m_tSurface.Add(
            {.role = m_tHelperState == FirewallHelperUiState::error ? detail::UiRole::status : detail::UiRole::muted,
             .bounds = detail::UiRect((std::max)(fSecond + 8.0F * fScale, fAddRight + fInputGap),
                                      fTop,
                                      fTableRight - 150.0F * fScale,
                                      fTop + fInputHeight),
             .text = std::move(sStateText)});
        m_tSurface.Add({.role = detail::UiRole::label,
                        .bounds = detail::UiRect(
                            fTableRight - 142.0F * fScale, fTop, fTableRight - 54.0F * fScale, fTop + fInputHeight),
                        .text = L"防火墙管理",
                        .alignment = detail::UiTextAlign::trailing});
        m_tSurface.Add({.id = nKHelperToggleId,
                        .role = detail::UiRole::toggle,
                        .bounds = detail::UiRect(fTableRight - fToggleWidth,
                                                 fTop + (fInputHeight - fToggleHeight) / 2.0F,
                                                 fTableRight,
                                                 fTop + (fInputHeight + fToggleHeight) / 2.0F),
                        .selected = bHelperOn || bHelperTransition,
                        .enabled = !bHelperTransition});
        m_tSurface.Add({.id = nKAddForwardId,
                        .role = detail::UiRole::icon_button,
                        .bounds = detail::UiRect(fAddLeft, fTop, fAddRight, fTop + fInputHeight),
                        .icon = detail::UiIcon::plus,
                        .alignment = detail::UiTextAlign::center,
                        .enabled = true});
        m_tSurface.Add({.role = detail::UiRole::panel,
                        .bounds = detail::UiRect(fPad, fHeaderTop, fTableRight, static_cast<float>(nHeight) - fPad)});
        m_tSurface.Add({.role = detail::UiRole::label,
                        .bounds = detail::UiRect(
                            fPad + 10.0F * fScale, fHeaderTop, fFirst - 8.0F * fScale, fHeaderTop + fHeaderHeight),
                        .text = L"本机监听"});
        m_tSurface.Add({.role = detail::UiRole::label,
                        .bounds = detail::UiRect(
                            fFirst + 10.0F * fScale, fHeaderTop, fSecond - 8.0F * fScale, fHeaderTop + fHeaderHeight),
                        .text = L"转发目标"});
        m_tSurface.Add({.role = detail::UiRole::label,
                        .bounds = detail::UiRect(
                            fSecond + 10.0F * fScale, fHeaderTop, fThird - 8.0F * fScale, fHeaderTop + fHeaderHeight),
                        .text = L"代理状态"});
        m_tSurface.Add(
            {.role = detail::UiRole::label,
             .bounds = detail::UiRect(
                 fThird + 10.0F * fScale, fHeaderTop, fTableRight - 38.0F * fScale, fHeaderTop + fHeaderHeight),
             .text = L"防火墙"});
        for (const float fX : {fFirst, fSecond, fThird})
        {
            m_tSurface.Add({.role = detail::UiRole::separator,
                            .bounds = detail::UiRect(fX, fHeaderTop, fX + 1.0F, fHeaderTop + fHeaderHeight)});
        }
        m_tSurface.Add({.role = detail::UiRole::separator,
                        .bounds = detail::UiRect(
                            fPad, fHeaderTop + fHeaderHeight - 1.0F, fTableRight, fHeaderTop + fHeaderHeight)});
        float fRowTop = fHeaderTop + fHeaderHeight;
        const float fRowHeight = 38.0F * fScale;
        const float fBodyBottom = static_cast<float>(nHeight) - fPad;
        m_nVisibleEntryCount =
            static_cast<std::size_t>(std::max(0.0F, std::floor((fBodyBottom - fRowTop) / fRowHeight)));
        m_nFirstVisibleEntry = std::min(m_nFirstVisibleEntry, MaximumFirstVisible());
        const bool bShowScrollbar = HasVerticalScroll();
        const float fScrollbarWidth = 8.0F * fScale;
        const float fRowRight = bShowScrollbar ? fTableRight - fScrollbarWidth - 3.0F * fScale : fTableRight;
        const std::size_t nLastEntry = std::min(m_arEntries.size(), m_nFirstVisibleEntry + m_nVisibleEntryCount);
        for (std::size_t nIndex = m_nFirstVisibleEntry; nIndex < nLastEntry; ++nIndex)
        {
            const auto &tEntry = m_arEntries[nIndex];
            m_tSurface.Add(
                {.role = detail::UiRole::label,
                 .bounds = detail::UiRect(fPad + 10.0F * fScale, fRowTop, fFirst - 8.0F * fScale, fRowTop + fRowHeight),
                 .text = tEntry.local_endpoint});
            m_tSurface.Add({.role = detail::UiRole::muted,
                            .bounds = detail::UiRect(
                                fFirst + 10.0F * fScale, fRowTop, fSecond - 8.0F * fScale, fRowTop + fRowHeight),
                            .text = tEntry.target_endpoint});
            m_tSurface.Add({.role = tEntry.failed ? detail::UiRole::status : detail::UiRole::muted,
                            .bounds = detail::UiRect(
                                fSecond + 62.0F * fScale, fRowTop, fThird - 8.0F * fScale, fRowTop + fRowHeight),
                            .text = tEntry.process,
                            .status_online = tEntry.running});
            m_tSurface.Add({.id = nKProxyFirstId + static_cast<int>(nIndex),
                            .role = detail::UiRole::toggle,
                            .bounds = detail::UiRect(fSecond + 12.0F * fScale,
                                                     fRowTop + 8.0F * fScale,
                                                     fSecond + 50.0F * fScale,
                                                     fRowTop + fRowHeight - 8.0F * fScale),
                            .selected = tEntry.proxy_enabled,
                            .enabled = !tEntry.proxy_busy});
            if (tEntry.lan_listener)
            {
                m_tSurface.Add({.id = nKFirewallFirstId + static_cast<int>(nIndex),
                                .role = detail::UiRole::toggle,
                                .bounds = detail::UiRect(fThird + 12.0F * fScale,
                                                         fRowTop + 8.0F * fScale,
                                                         fThird + 50.0F * fScale,
                                                         fRowTop + fRowHeight - 8.0F * fScale),
                                .selected = tEntry.firewall_open,
                                .enabled = bHelperOn && tEntry.running && !tEntry.firewall_busy});
            }
            else
            {
                m_tSurface.Add({.role = detail::UiRole::muted,
                                .bounds = detail::UiRect(
                                    fThird + 10.0F * fScale, fRowTop, fRowRight - 38.0F * fScale, fRowTop + fRowHeight),
                                .text = L"仅本机"});
            }
            m_tSurface.Add({.id = nKStopFirstId + static_cast<int>(nIndex),
                            .role = detail::UiRole::icon_button,
                            .bounds = detail::UiRect(fRowRight - 36.0F * fScale,
                                                     fRowTop + 5.0F * fScale,
                                                     fRowRight - 6.0F * fScale,
                                                     fRowTop + fRowHeight - 5.0F * fScale),
                            .icon = detail::UiIcon::close,
                            .alignment = detail::UiTextAlign::center,
                            .enabled = true});
            fRowTop += fRowHeight;
        }
        m_tScrollTrack = {};
        m_tScrollThumb = {};
        if (bShowScrollbar)
        {
            const int nTrackLeft = static_cast<int>(std::lround(fTableRight - fScrollbarWidth - 1.0F * fScale));
            m_tScrollTrack = {nTrackLeft,
                              static_cast<int>(std::lround(fHeaderTop + fHeaderHeight + 2.0F * fScale)),
                              static_cast<int>(std::lround(fTableRight - 1.0F * fScale)),
                              static_cast<int>(std::lround(fBodyBottom - 2.0F * fScale))};
            const int nTrackHeight = std::max(1, static_cast<int>(m_tScrollTrack.bottom - m_tScrollTrack.top));
            const int nMinimumThumb = detail::ScaleForDpi(18, nDpi);
            const int nThumbHeight = std::clamp(
                static_cast<int>(static_cast<long long>(nTrackHeight) * static_cast<long long>(m_nVisibleEntryCount) /
                                 static_cast<long long>(m_arEntries.size())),
                std::min(nMinimumThumb, nTrackHeight),
                nTrackHeight);
            const int nTravel = std::max(0, nTrackHeight - nThumbHeight);
            const auto tMaximum = MaximumFirstVisible();
            const int nThumbOffset = tMaximum > 0 ? static_cast<int>(static_cast<long long>(nTravel) *
                                                                     static_cast<long long>(m_nFirstVisibleEntry) /
                                                                     static_cast<long long>(tMaximum))
                                                  : 0;
            m_tScrollThumb = {m_tScrollTrack.left + 1,
                              m_tScrollTrack.top + nThumbOffset + 1,
                              m_tScrollTrack.right - 1,
                              m_tScrollTrack.top + nThumbOffset + nThumbHeight - 1};
            m_tSurface.Add({.role = detail::UiRole::panel,
                            .bounds = detail::UiRect(static_cast<float>(m_tScrollTrack.left),
                                                     static_cast<float>(m_tScrollTrack.top),
                                                     static_cast<float>(m_tScrollTrack.right),
                                                     static_cast<float>(m_tScrollTrack.bottom))});
            m_tSurface.Add({.role = detail::UiRole::icon_button,
                            .bounds = detail::UiRect(static_cast<float>(m_tScrollThumb.left),
                                                     static_cast<float>(m_tScrollThumb.top),
                                                     static_cast<float>(m_tScrollThumb.right),
                                                     static_cast<float>(m_tScrollThumb.bottom))});
        }
    }

    void Layout(int nWidth, int nHeight)
    {
        if (nWidth <= 0 || nHeight <= 0)
        {
            return;
        }
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        const int nPad = detail::ScaleForDpi(18, nDpi);
        const int nTop = detail::ScaleForDpi(16, nDpi);
        const int nGap = detail::ScaleForDpi(8, nDpi);
        const int nFrameHeight = detail::ScaleForDpi(30, nDpi);
        const int nAvailable = std::max(0, nWidth - nPad * 2 - nGap);
        const int nBindWidth = nAvailable * 26 / 100;
        const int nTargetWidth = nAvailable * 25 / 100;
        MoveWindow(m_hBindFrame, nPad, nTop, nBindWidth, nFrameHeight, TRUE);
        MoveWindow(m_hTargetFrame, nPad + nBindWidth + nGap, nTop, nTargetWidth, nFrameHeight, TRUE);
        const auto tPlaceEdit = [&](HWND hEdit, int nFrameWidth)
        {
            const int nInset = detail::ScaleForDpi(2, nDpi);
            HDC hDc = GetDC(hEdit);
            const HGDIOBJ hPrevious = hDc && m_hFont ? SelectObject(hDc, m_hFont) : nullptr;
            TEXTMETRICW tMetrics{};
            if (hDc)
            {
                GetTextMetricsW(hDc, &tMetrics);
            }
            if (hDc && hPrevious)
            {
                SelectObject(hDc, hPrevious);
            }
            if (hDc)
            {
                ReleaseDC(hEdit, hDc);
            }
            const int nTextHeight = tMetrics.tmHeight > 0 ? tMetrics.tmHeight : detail::ScaleForDpi(16, nDpi);
            const int nEditHeight = std::min(nFrameHeight - nInset * 2, nTextHeight + detail::ScaleForDpi(4, nDpi));
            const int nEditTop = std::max(0, (nFrameHeight - nEditHeight) / 2);
            MoveWindow(hEdit,
                       nInset + detail::ScaleForDpi(7, nDpi),
                       nEditTop,
                       std::max(0, nFrameWidth - nInset * 2 - detail::ScaleForDpi(7, nDpi)),
                       std::max(0, nEditHeight),
                       TRUE);
        };
        tPlaceEdit(m_hBindEdit, nBindWidth);
        tPlaceEdit(m_hTargetEdit, nTargetWidth);
        detail::SetRoundedControlRegion(m_hBindFrame, nBindWidth, nFrameHeight, detail::ScaleForDpi(8, nDpi));
        detail::SetRoundedControlRegion(m_hTargetFrame, nTargetWidth, nFrameHeight, detail::ScaleForDpi(8, nDpi));
        m_tSurface.Resize(nWidth, nHeight);
        BuildSurface(nWidth, nHeight);
        InvalidateRect(m_hHwnd, nullptr, FALSE);
    }
};

PortForwardPage::PortForwardPage() : m_pImpl(std::make_unique<Impl>())
{
}
PortForwardPage::~PortForwardPage()
{
    if (m_pImpl->m_hHwnd)
    {
        DestroyWindow(m_pImpl->m_hHwnd);
    }
    DeleteObject(m_pImpl->m_hFont);
}

bool PortForwardPage::Create(HWND hParent, HINSTANCE instance)
{
    m_pImpl->m_hInstance = instance;
    if (!RegisterClassOnce(instance, chKPageClass, &Impl::WindowProc) ||
        !RegisterClassOnce(instance, chKInputFrameClass, &InputFrameProc))
    {
        return false;
    }
    m_pImpl->m_hHwnd = CreateWindowExW(0,
                                       chKPageClass,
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

    const auto tCreateInput = [&](int nId, HWND &hFrame, HWND &hEdit, const wchar_t *pCue)
    {
        hFrame = CreateWindowExW(0,
                                 chKInputFrameClass,
                                 L"",
                                 WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                                 0,
                                 0,
                                 0,
                                 0,
                                 m_pImpl->m_hHwnd,
                                 nullptr,
                                 instance,
                                 nullptr);
        hEdit = CreateWindowExW(0,
                                L"EDIT",
                                L"",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                0,
                                0,
                                0,
                                0,
                                hFrame,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                                instance,
                                nullptr);
        if (hEdit)
        {
            detail::ApplySelfDrawnTheme(hEdit);
            SendMessageW(hEdit, EM_SETLIMITTEXT, 63, 0);
            SendMessageW(hEdit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(pCue));
        }
        return hFrame && hEdit;
    };
    if (!tCreateInput(nKBindEditId, m_pImpl->m_hBindFrame, m_pImpl->m_hBindEdit, L"本地监听地址") ||
        !tCreateInput(nKTargetEditId, m_pImpl->m_hTargetFrame, m_pImpl->m_hTargetEdit, L"服务器地址 ip:port"))
    {
        return false;
    }
    const UINT nDpi = detail::WindowDpi(hParent);
    m_pImpl->m_hFont = detail::CreateUiFont(nDpi, 10);
    detail::SetControlFont(m_pImpl->m_hBindEdit, m_pImpl->m_hFont);
    detail::SetControlFont(m_pImpl->m_hTargetEdit, m_pImpl->m_hFont);
    return true;
}

void PortForwardPage::SetBounds(int nX, int nY, int nWidth, int nHeight)
{
    detail::SetChildBounds(m_pImpl->m_hHwnd, nX, nY, nWidth, nHeight);
}
void PortForwardPage::Show(bool bVisible)
{
    ShowWindow(m_pImpl->m_hHwnd, bVisible ? SW_SHOW : SW_HIDE);
    if (bVisible)
    {
        RedrawWindow(m_pImpl->m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
    }
}
void PortForwardPage::ApplyTheme()
{
    detail::ApplyThemeToWindowTree(m_pImpl->m_hHwnd);
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->Layout(tRect.right, tRect.bottom);
    RedrawWindow(m_pImpl->m_hHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}
bool PortForwardPage::HandleEnterKey(HWND hSource)
{
    if (hSource != m_pImpl->m_hBindEdit && hSource != m_pImpl->m_hTargetEdit && hSource != m_pImpl->m_hBindFrame &&
        hSource != m_pImpl->m_hTargetFrame)
    {
        return false;
    }
    m_pImpl->Submit();
    return true;
}
void PortForwardPage::SetStartRequestedCallback(StartRequestedCallback tCallback)
{
    m_pImpl->m_tStartRequested = std::move(tCallback);
}
void PortForwardPage::SetDeleteRequestedCallback(DeleteRequestedCallback tCallback)
{
    m_pImpl->m_tDeleteRequested = std::move(tCallback);
}
void PortForwardPage::SetProxyRequestedCallback(ProxyRequestedCallback tCallback)
{
    m_pImpl->m_tProxyRequested = std::move(tCallback);
}
void PortForwardPage::SetFirewallHelperRequestedCallback(FirewallHelperRequestedCallback tCallback)
{
    m_pImpl->m_tHelperRequested = std::move(tCallback);
}
void PortForwardPage::SetFirewallRuleRequestedCallback(FirewallRuleRequestedCallback tCallback)
{
    m_pImpl->m_tFirewallRequested = std::move(tCallback);
}
void PortForwardPage::SetFirewallHelperState(FirewallHelperUiState tState, std::wstring sMessage)
{
    m_pImpl->m_tHelperState = tState;
    m_pImpl->m_sHelperMessage = std::move(sMessage);
    if (tState == FirewallHelperUiState::off || tState == FirewallHelperUiState::error)
    {
        for (auto &tEntry : m_pImpl->m_arEntries)
        {
            tEntry.firewall_open = false;
            tEntry.firewall_busy = false;
        }
    }
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->Layout(tRect.right, tRect.bottom);
}
void PortForwardPage::SetFirewallRuleState(
    std::string_view sBindAddress, std::uint16_t nLocalPort, bool bEnabled, bool bSucceeded, std::wstring sMessage)
{
    const auto tFound = std::find_if(m_pImpl->m_arEntries.begin(),
                                     m_pImpl->m_arEntries.end(),
                                     [&](const PortForwardEntry &tValue)
                                     {
                                         return tValue.bind_address == sBindAddress && tValue.local_port == nLocalPort;
                                     });
    if (tFound != m_pImpl->m_arEntries.end())
    {
        tFound->firewall_busy = false;
        if (bSucceeded)
        {
            tFound->firewall_open = bEnabled;
        }
    }
    if (!bSucceeded && !sMessage.empty())
    {
        ::SLink::ui::ShowMessageDialog(m_pImpl->m_hHwnd, sMessage.c_str(), L"Windows 防火墙", MB_OK | MB_ICONERROR);
    }
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->Layout(tRect.right, tRect.bottom);
}
void PortForwardPage::SetProxyState(std::string_view sBindAddress,
                                    std::uint16_t nLocalPort,
                                    bool bEnabled,
                                    bool bRunning,
                                    bool bFailed,
                                    std::wstring sMessage)
{
    const auto tFound = std::find_if(m_pImpl->m_arEntries.begin(),
                                     m_pImpl->m_arEntries.end(),
                                     [&](const PortForwardEntry &tValue)
                                     {
                                         return tValue.bind_address == sBindAddress && tValue.local_port == nLocalPort;
                                     });
    if (tFound != m_pImpl->m_arEntries.end())
    {
        tFound->proxy_enabled = bEnabled;
        tFound->proxy_busy = false;
        tFound->running = bRunning;
        tFound->failed = bFailed;
        tFound->process = std::move(sMessage);
    }
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->Layout(tRect.right, tRect.bottom);
}
void PortForwardPage::UpsertEntry(PortForwardEntry tEntry)
{
    const auto tFound =
        std::find_if(m_pImpl->m_arEntries.begin(),
                     m_pImpl->m_arEntries.end(),
                     [&](const PortForwardEntry &tValue)
                     {
                         return tValue.bind_address == tEntry.bind_address && tValue.local_port == tEntry.local_port;
                     });
    if (tFound == m_pImpl->m_arEntries.end())
    {
        m_pImpl->m_arEntries.push_back(std::move(tEntry));
        std::ranges::sort(m_pImpl->m_arEntries,
                          [](const PortForwardEntry &tLeft, const PortForwardEntry &tRight)
                          {
                              if (tLeft.local_port != tRight.local_port)
                              {
                                  return tLeft.local_port < tRight.local_port;
                              }
                              return tLeft.bind_address < tRight.bind_address;
                          });
    }
    else
    {
        tEntry.firewall_open = tEntry.lan_listener && tFound->firewall_open;
        tEntry.firewall_busy = tEntry.lan_listener && tFound->firewall_busy;
        *tFound = std::move(tEntry);
    }
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->Layout(tRect.right, tRect.bottom);
}
void PortForwardPage::RemoveEntry(std::string_view sBindAddress, std::uint16_t nLocalPort)
{
    std::erase_if(m_pImpl->m_arEntries,
                  [&](const PortForwardEntry &tValue)
                  {
                      return tValue.bind_address == sBindAddress && tValue.local_port == nLocalPort;
                  });
    RECT tRect{};
    GetClientRect(m_pImpl->m_hHwnd, &tRect);
    m_pImpl->Layout(tRect.right, tRect.bottom);
}
HWND PortForwardPage::hwnd() const noexcept
{
    return m_pImpl->m_hHwnd;
}

} // namespace SLink::ui
