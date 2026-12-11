// 服务器管理及新建/编辑模态窗口实现，同时负责稳定凭据容器的编解码和 Vault 提交。
// profile 与 credential 的写入按业务顺序处理，任何敏感字节都不进入 state.db。
#include "app/server_manager_dialog.hpp"

#include "ui/selector_control.hpp"
#include "ui/table_control.hpp"
#include "ui/theme.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <commctrl.h>
#include <commdlg.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <dwmapi.h>
#include <limits>
#include <objbase.h>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <uxtheme.h>
#include <vector>
#include <windowsx.h>

#pragma comment(lib, "Comctl32.lib")
#pragma comment(lib, "Comdlg32.lib")
#pragma comment(lib, "Dwmapi.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Uxtheme.lib")

namespace SLink::app
{
namespace
{

using ui::theme::kAccentColor;
using ui::theme::kBorderColor;
using ui::theme::kMutedTextColor;
using ui::theme::kPanelAltColor;
using ui::theme::kPanelColor;
using ui::theme::kTextColor;
using ui::theme::kWindowColor;

HBRUSH WindowBrush()
{
    static const HBRUSH hDark = CreateSolidBrush(ui::theme::kDarkPalette.window);
    static const HBRUSH hLight = CreateSolidBrush(ui::theme::kLightPalette.window);
    return ui::theme::IsDark() ? hDark : hLight;
}

HBRUSH PanelAltBrush()
{
    static const HBRUSH hDark = CreateSolidBrush(ui::theme::kDarkPalette.panel_alt);
    static const HBRUSH hLight = CreateSolidBrush(ui::theme::kLightPalette.panel_alt);
    return ui::theme::IsDark() ? hDark : hLight;
}

constexpr std::array<std::byte, 8> arKCredentialMagic{std::byte{'S'},
                                                      std::byte{'W'},
                                                      std::byte{'B'},
                                                      std::byte{'C'},
                                                      std::byte{'R'},
                                                      std::byte{'E'},
                                                      std::byte{'D'},
                                                      std::byte{0}};
constexpr std::uint16_t nKCredentialVersion = 1;
constexpr std::size_t nKMaximumPasswordBytes = 64U * 1024U;
constexpr std::size_t nKMaximumPrivateKeyBytes = 8U * 1024U * 1024U;
constexpr std::size_t nKMaximumCredentialBytes = nKMaximumPrivateKeyBytes + (2U * nKMaximumPasswordBytes) + 256U;

enum class CredentialField : std::uint8_t
{
    Password = 1,
    PrivateKey = 2,
    PrivateKeyPassphrase = 3,
};

storage::StorageStatus InvalidCredential(std::wstring sMessage)
{
    return storage::StorageStatus::Error(storage::StorageErrc::invalid_argument, std::move(sMessage));
}

storage::StorageStatus CorruptCredential(std::wstring sMessage)
{
    return storage::StorageStatus::Error(storage::StorageErrc::corrupt_data, std::move(sMessage));
}

template <typename UInt> void WriteUnsigned(std::span<std::byte> arDestination, std::size_t &nCursor, UInt tValue)
{
    static_assert(std::is_unsigned_v<UInt>);
    for (std::size_t nIndex = 0; nIndex < sizeof(UInt); ++nIndex)
    {
        arDestination[nCursor++] = static_cast<std::byte>((tValue >> (nIndex * 8U)) & 0xffU);
    }
}

template <typename UInt> bool ReadUnsigned(std::span<const std::byte> arSource, std::size_t &nCursor, UInt &tValue)
{
    static_assert(std::is_unsigned_v<UInt>);
    if (nCursor > arSource.size() || arSource.size() - nCursor < sizeof(UInt))
    {
        return false;
    }
    tValue = 0;
    for (std::size_t nIndex = 0; nIndex < sizeof(UInt); ++nIndex)
    {
        tValue |= static_cast<UInt>(std::to_integer<unsigned char>(arSource[nCursor + nIndex])) << (nIndex * 8U);
    }
    nCursor += sizeof(UInt);
    return true;
}

storage::StorageResult<storage::SecureBuffer> CopySecure(std::span<const std::byte> arSource)
{
    try
    {
        storage::SecureBuffer tDestination(arSource.size());
        if (!arSource.empty())
        {
            std::memcpy(tDestination.bytes().data(), arSource.data(), arSource.size());
        }
        return storage::StorageResult<storage::SecureBuffer>::Success(std::move(tDestination));
    }
    catch (...)
    {
        return storage::StorageResult<storage::SecureBuffer>::Failure(
            storage::StorageStatus::Error(storage::StorageErrc::backend_error, L"无法分配锁定内存来保存凭据。"));
    }
}

std::wstring Utf8ToWide(std::string_view sValue)
{
    if (sValue.empty())
    {
        return {};
    }
    const int nRequired = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        sValue.data(),
        static_cast<int>((std::min)(sValue.size(), static_cast<std::size_t>((std::numeric_limits<int>::max)()))),
        nullptr,
        0);
    if (nRequired <= 0)
    {
        return {};
    }
    std::wstring sResult(static_cast<std::size_t>(nRequired), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, sValue.data(), static_cast<int>(sValue.size()), sResult.data(), nRequired) !=
        nRequired)
    {
        return {};
    }
    return sResult;
}

std::optional<std::string> WideToUtf8(std::wstring_view sValue)
{
    if (sValue.empty())
    {
        return std::string{};
    }
    if (sValue.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
    {
        return std::nullopt;
    }
    const int nRequired = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, sValue.data(), static_cast<int>(sValue.size()), nullptr, 0, nullptr, nullptr);
    if (nRequired <= 0)
    {
        return std::nullopt;
    }
    std::string sResult(static_cast<std::size_t>(nRequired), '\0');
    if (WideCharToMultiByte(CP_UTF8,
                            WC_ERR_INVALID_CHARS,
                            sValue.data(),
                            static_cast<int>(sValue.size()),
                            sResult.data(),
                            nRequired,
                            nullptr,
                            nullptr) != nRequired)
    {
        return std::nullopt;
    }
    return sResult;
}

std::wstring WindowText(HWND hControl)
{
    const int length = GetWindowTextLengthW(hControl);
    if (length <= 0)
    {
        return {};
    }
    std::wstring sText(static_cast<std::size_t>(length) + 1U, L'\0');
    const int nCopied = GetWindowTextW(hControl, sText.data(), length + 1);
    sText.resize(nCopied > 0 ? static_cast<std::size_t>(nCopied) : 0U);
    return sText;
}

storage::StorageResult<storage::SecureBuffer> SecretControlUtf8(HWND hControl)
{
    const int length = GetWindowTextLengthW(hControl);
    if (length <= 0)
    {
        SetWindowTextW(hControl, L"");
        return storage::StorageResult<storage::SecureBuffer>::Success({});
    }

    try
    {
        storage::SecureBuffer tWideBytes((static_cast<std::size_t>(length) + 1U) * sizeof(wchar_t));
        auto *pWideText = reinterpret_cast<wchar_t *>(tWideBytes.bytes().data());
        const int nCopied = GetWindowTextW(hControl, pWideText, length + 1);
        SetWindowTextW(hControl, L"");
        if (nCopied <= 0)
        {
            return storage::StorageResult<storage::SecureBuffer>::Failure(InvalidCredential(L"无法读取密码输入框。"));
        }

        const int nRequired =
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, pWideText, nCopied, nullptr, 0, nullptr, nullptr);
        if (nRequired <= 0)
        {
            return storage::StorageResult<storage::SecureBuffer>::Failure(
                InvalidCredential(L"密码包含无效的 Unicode 字符。"));
        }
        storage::SecureBuffer tUtf8(static_cast<std::size_t>(nRequired));
        if (WideCharToMultiByte(CP_UTF8,
                                WC_ERR_INVALID_CHARS,
                                pWideText,
                                nCopied,
                                reinterpret_cast<char *>(tUtf8.bytes().data()),
                                nRequired,
                                nullptr,
                                nullptr) != nRequired)
        {
            return storage::StorageResult<storage::SecureBuffer>::Failure(InvalidCredential(L"无法转换密码编码。"));
        }
        return storage::StorageResult<storage::SecureBuffer>::Success(std::move(tUtf8));
    }
    catch (...)
    {
        SetWindowTextW(hControl, L"");
        return storage::StorageResult<storage::SecureBuffer>::Failure(
            storage::StorageStatus::Error(storage::StorageErrc::backend_error, L"无法分配锁定内存来读取密码。"));
    }
}

void ShowStorageError(HWND hOwner, std::wstring_view sOperation, const storage::StorageStatus &tStatus)
{
    std::wstring sMessage(sOperation);
    if (!tStatus.message.empty())
    {
        sMessage += L"\r\n\r\n";
        sMessage += tStatus.message;
    }
    ::SLink::ui::ShowMessageDialog(hOwner, sMessage.c_str(), L"SLink", MB_OK | MB_ICONERROR);
}

UINT WindowDpi(HWND hWindow)
{
    using GetDpiForWindowFunction = UINT(WINAPI *)(HWND);
    const auto tFunction =
        reinterpret_cast<GetDpiForWindowFunction>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    return tFunction ? tFunction(hWindow) : 96U;
}

int Scale(int nValue, UINT nDpi)
{
    return MulDiv(nValue, static_cast<int>(nDpi), 96);
}

// 表单与其他弹窗使用同一 DPI 比例，不再把输入框间距额外缩成 75%。
int ProfileLayoutScale(int nValue, UINT nDpi)
{
    return Scale(nValue, nDpi);
}

HFONT CreateDialogFont(UINT nDpi, bool bBold = false, int nSize = 14)
{
    return CreateFontW(-Scale(nSize, nDpi),
                       0,
                       0,
                       0,
                       bBold ? FW_SEMIBOLD : FW_NORMAL,
                       FALSE,
                       FALSE,
                       FALSE,
                       DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE,
                       L"Segoe UI");
}

void SetFont(HWND hControl, HFONT hFont)
{
    SendMessageW(hControl, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
}

void EnableDarkWindow(HWND hWindow)
{
    ui::detail::ApplyPopupWindowTheme(hWindow);
}

void ApplyDarkControl(HWND hControl)
{
    ui::detail::ApplySelfDrawnTheme(hControl);
}

// 管理类弹窗共用简洁的客户区标题栏；窗口边界/圆角仍由统一弹窗主题负责。
std::optional<LRESULT>
HandleManagerChrome(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam, HFONT hHeadingFont, UINT nDpi)
{
    RECT tClient{};
    GetClientRect(hWindow, &tClient);
    const RECT tClose{
        tClient.right - Scale(46, nDpi), Scale(8, nDpi), tClient.right - Scale(10, nDpi), Scale(44, nDpi)};
    if (nMessage == WM_NCHITTEST)
    {
        POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        ScreenToClient(hWindow, &tPoint);
        if (PtInRect(&tClose, tPoint))
        {
            return HTCLIENT;
        }
        if (tPoint.y >= 0 && tPoint.y < Scale(48, nDpi))
        {
            return HTCAPTION;
        }
    }
    else if (nMessage == WM_LBUTTONUP)
    {
        const POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
        if (PtInRect(&tClose, tPoint))
        {
            SendMessageW(hWindow, WM_CLOSE, 0, 0);
            return 0;
        }
    }
    else if (nMessage == WM_COMMAND && (HIWORD(nWparam) == EN_SETFOCUS || HIWORD(nWparam) == EN_KILLFOCUS))
    {
        InvalidateRect(hWindow, nullptr, FALSE);
    }
    else if (nMessage == WM_PAINT || nMessage == WM_PRINTCLIENT)
    {
        PAINTSTRUCT tPaint{};
        const HDC hDc = nMessage == WM_PAINT ? BeginPaint(hWindow, &tPaint) : reinterpret_cast<HDC>(nWparam);
        FillRect(hDc, &tClient, WindowBrush());
        // 原生 EDIT 只负责文本和 IME，父窗口统一绘制圆角输入框，不保留系统方形边框。
        struct TFrames
        {
            HWND m_hParent;
            HDC dc;
            UINT m_nDpi;
        } tFrames{hWindow, hDc, nDpi};
        EnumChildWindows(
            hWindow,
            [](HWND hChild, LPARAM nValue) -> BOOL
            {
                wchar_t chType[32]{};
                GetClassNameW(hChild, chType, static_cast<int>(std::size(chType)));
                if (_wcsicmp(chType, L"EDIT") != 0 || !(GetWindowLongPtrW(hChild, GWL_STYLE) & WS_VISIBLE))
                {
                    return TRUE;
                }
                const auto &frame = *reinterpret_cast<const TFrames *>(nValue);
                RECT tBounds{};
                GetWindowRect(hChild, &tBounds);
                MapWindowPoints(nullptr, frame.m_hParent, reinterpret_cast<POINT *>(&tBounds), 2);
                InflateRect(&tBounds, Scale(10, frame.m_nDpi), Scale(5, frame.m_nDpi));
                const auto fill = CreateSolidBrush(kPanelAltColor);
                const auto border = CreatePen(PS_SOLID, 1, GetFocus() == hChild ? kAccentColor : kBorderColor);
                const auto old_fill = SelectObject(frame.dc, fill), old_border = SelectObject(frame.dc, border);
                const auto tRadius = Scale(8, frame.m_nDpi);
                RoundRect(frame.dc, tBounds.left, tBounds.top, tBounds.right, tBounds.bottom, tRadius, tRadius);
                SelectObject(frame.dc, old_border);
                SelectObject(frame.dc, old_fill);
                DeleteObject(border);
                DeleteObject(fill);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&tFrames));
        const auto tPrevious = hHeadingFont ? SelectObject(hDc, hHeadingFont) : nullptr;
        SetBkMode(hDc, TRANSPARENT);
        SetTextColor(hDc, kTextColor);
        wchar_t chTitle[128]{};
        GetWindowTextW(hWindow, chTitle, static_cast<int>(std::size(chTitle)));
        RECT tTitleBounds{Scale(24, nDpi), Scale(8, nDpi), tClose.left - Scale(12, nDpi), Scale(48, nDpi)};
        DrawTextW(hDc, chTitle, -1, &tTitleBounds, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        SetTextColor(hDc, kMutedTextColor);
        RECT tGlyph = tClose;
        DrawTextW(hDc, L"×", 1, &tGlyph, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
        if (tPrevious)
        {
            SelectObject(hDc, tPrevious);
        }
        if (nMessage == WM_PAINT)
        {
            EndPaint(hWindow, &tPaint);
        }
        return 0;
    }
    return {};
}

void RefreshManagerFonts(HWND hWindow, HFONT &hFont, HFONT &hHeadingFont, UINT dpi)
{
    const auto next = CreateDialogFont(dpi), heading = CreateDialogFont(dpi, true, 18);
    if (!next || !heading)
    {
        DeleteObject(next);
        DeleteObject(heading);
        return;
    }
    EnumChildWindows(
        hWindow,
        [](HWND hChild, LPARAM nValue) -> BOOL
        {
            SetFont(hChild, reinterpret_cast<HFONT>(nValue));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(next));
    DeleteObject(hFont);
    DeleteObject(hHeadingFont);
    hFont = next;
    hHeadingFont = heading;
}

bool DrawDialogButton(const DRAWITEMSTRUCT &tDraw, HFONT hFont, bool bPrimary)
{
    if (!tDraw.hDC || tDraw.CtlType != ODT_BUTTON)
    {
        return false;
    }
    RECT tRect = tDraw.rcItem;
    const bool bDisabled = (tDraw.itemState & ODS_DISABLED) != 0;
    const bool bPressed = (tDraw.itemState & ODS_SELECTED) != 0;
    const COLORREF tFillColor = bDisabled  ? kPanelColor
                                : bPrimary ? (bPressed ? RGB(59, 103, 174) : kAccentColor)
                                           : (bPressed ? ui::theme::kPanelHoverColor : kPanelAltColor);
    const COLORREF tBorderColor = bPrimary && !bDisabled ? kAccentColor : kBorderColor;
    const HBRUSH hFill = CreateSolidBrush(tFillColor);
    const HPEN hBorder = CreatePen(PS_SOLID, 1, tBorderColor);
    const HGDIOBJ hOldBrush = SelectObject(tDraw.hDC, hFill);
    const HGDIOBJ hOldPen = SelectObject(tDraw.hDC, hBorder);
    const auto tRadius = Scale(8, WindowDpi(tDraw.hwndItem));
    RoundRect(tDraw.hDC, tRect.left, tRect.top, tRect.right, tRect.bottom, tRadius, tRadius);
    SelectObject(tDraw.hDC, hOldPen);
    SelectObject(tDraw.hDC, hOldBrush);
    DeleteObject(hBorder);
    DeleteObject(hFill);

    wchar_t chText[128]{};
    GetWindowTextW(tDraw.hwndItem, chText, static_cast<int>(std::size(chText)));
    SetBkMode(tDraw.hDC, TRANSPARENT);
    SetTextColor(tDraw.hDC, bDisabled ? kMutedTextColor : bPrimary ? RGB(255, 255, 255) : kTextColor);
    const HGDIOBJ hOldFont = hFont ? SelectObject(tDraw.hDC, hFont) : nullptr;
    DrawTextW(tDraw.hDC, chText, -1, &tRect, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    if (hOldFont)
    {
        SelectObject(tDraw.hDC, hOldFont);
    }
    if ((tDraw.itemState & ODS_FOCUS) != 0 && !bDisabled)
    {
        RECT tFocus = tRect;
        InflateRect(&tFocus, -4, -4);
        DrawFocusRect(tDraw.hDC, &tFocus);
    }
    return true;
}

LRESULT DialogControlColor(UINT nMessage, WPARAM nWparam)
{
    const HDC hDc = reinterpret_cast<HDC>(nWparam);
    SetTextColor(hDc, kTextColor);
    if (nMessage == WM_CTLCOLOREDIT || nMessage == WM_CTLCOLORLISTBOX)
    {
        SetBkColor(hDc, kPanelAltColor);
        return reinterpret_cast<LRESULT>(PanelAltBrush());
    }
    SetBkMode(hDc, TRANSPARENT);
    SetBkColor(hDc, kWindowColor);
    return reinterpret_cast<LRESULT>(WindowBrush());
}

bool DrawDarkComboItem(const DRAWITEMSTRUCT &tDraw, HFONT hFont)
{
    if (!tDraw.hDC || tDraw.CtlType != ODT_COMBOBOX)
    {
        return false;
    }

    const bool bSelected = (tDraw.itemState & ODS_SELECTED) != 0;
    const bool bDisabled = (tDraw.itemState & ODS_DISABLED) != 0;
    const COLORREF tBackground = bSelected ? RGB(47, 79, 128) : kPanelAltColor;
    const HBRUSH hBrush = CreateSolidBrush(tBackground);
    FillRect(tDraw.hDC, &tDraw.rcItem, hBrush);
    DeleteObject(hBrush);

    if (tDraw.itemID != static_cast<UINT>(-1))
    {
        wchar_t chText[128]{};
        SendMessageW(tDraw.hwndItem, CB_GETLBTEXT, tDraw.itemID, reinterpret_cast<LPARAM>(chText));
        RECT tTextRect = tDraw.rcItem;
        tTextRect.left += Scale(8, WindowDpi(tDraw.hwndItem));
        tTextRect.right -= Scale(4, WindowDpi(tDraw.hwndItem));
        SetBkMode(tDraw.hDC, TRANSPARENT);
        SetTextColor(tDraw.hDC, bDisabled ? kMutedTextColor : kTextColor);
        const HGDIOBJ hOldFont = hFont ? SelectObject(tDraw.hDC, hFont) : nullptr;
        DrawTextW(
            tDraw.hDC, chText, -1, &tTextRect, DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        if (hOldFont)
        {
            SelectObject(tDraw.hDC, hOldFont);
        }
    }
    return true;
}

void CenterWindow(HWND hWindow, HWND hOwner)
{
    RECT tWindowRect{};
    RECT tOwnerRect{};
    GetWindowRect(hWindow, &tWindowRect);
    if (!hOwner || !GetWindowRect(hOwner, &tOwnerRect))
    {
        tOwnerRect = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    MONITORINFO tMonitor{sizeof(tMonitor)};
    if (!GetMonitorInfoW(MonitorFromWindow(hOwner ? hOwner : hWindow, MONITOR_DEFAULTTONEAREST), &tMonitor))
    {
        tMonitor.rcWork = tOwnerRect;
    }
    const int nWidth =
        std::min(int(tWindowRect.right - tWindowRect.left), int(tMonitor.rcWork.right - tMonitor.rcWork.left));
    const int nHeight =
        std::min(int(tWindowRect.bottom - tWindowRect.top), int(tMonitor.rcWork.bottom - tMonitor.rcWork.top));
    const int nLeft = std::clamp(tOwnerRect.left + ((tOwnerRect.right - tOwnerRect.left - nWidth) / 2),
                                 tMonitor.rcWork.left,
                                 tMonitor.rcWork.right - nWidth);
    const int nTop = std::clamp(tOwnerRect.top + ((tOwnerRect.bottom - tOwnerRect.top - nHeight) / 2),
                                tMonitor.rcWork.top,
                                tMonitor.rcWork.bottom - nHeight);
    SetWindowPos(hWindow, HWND_TOP, nLeft, nTop, nWidth, nHeight, SWP_NOACTIVATE);
}

void RaiseModalOwnerChain(HWND hWindow)
{
    ui::detail::RaiseOwnedWindowGroup(hWindow);
}

void CloseModalWindow(HWND hWindow)
{
    if (!hWindow || !IsWindow(hWindow))
    {
        return;
    }
    ui::detail::PrepareModalWindowClose(hWindow);
    DestroyWindow(hWindow);
}

void RunModalWindow(HWND hWindow, HWND hOwner)
{
    const bool bOwnerEnabled = hOwner && IsWindowEnabled(hOwner);
    if (bOwnerEnabled)
    {
        EnableWindow(hOwner, FALSE);
    }
    ShowWindow(hWindow, SW_SHOW);
    UpdateWindow(hWindow);

    MSG tMessage{};
    bool bQuitReceived = false;
    int nQuitCode = 0;
    while (IsWindow(hWindow))
    {
        const BOOL bResult = GetMessageW(&tMessage, nullptr, 0, 0);
        if (bResult <= 0)
        {
            if (bResult == 0)
            {
                bQuitReceived = true;
                nQuitCode = static_cast<int>(tMessage.wParam);
            }
            break;
        }
        if (!IsDialogMessageW(hWindow, &tMessage))
        {
            TranslateMessage(&tMessage);
            DispatchMessageW(&tMessage);
        }
    }

    if (IsWindow(hWindow))
    {
        CloseModalWindow(hWindow);
    }
    if (bOwnerEnabled && hOwner && IsWindow(hOwner))
    {
        EnableWindow(hOwner, TRUE);
    }
    if (!bQuitReceived)
    {
        ui::detail::ActivateModalOwner(hOwner);
    }
    if (bQuitReceived)
    {
        PostQuitMessage(nQuitCode);
    }
}

bool EnsureVaultUnlocked(HWND hOwner, storage::Vault *pVault)
{
    if (!pVault || !storage::Vault::IsSupported())
    {
        ::SLink::ui::ShowMessageDialog(hOwner,
                                       L"当前构建没有可用的加密凭据库，无法保存密码或私钥。\r\n"
                                       L"请使用包含 libsodium 的正式构建。",
                                       L"SLink",
                                       MB_OK | MB_ICONERROR);
        return false;
    }
    if (pVault->is_unlocked())
    {
        return true;
    }
    const auto tStatus = pVault->UnlockPortable();
    if (!tStatus)
    {
        ShowStorageError(hOwner, L"无法打开便携凭据库。", tStatus);
        return false;
    }
    return true;
}

std::string NewServerId()
{
    GUID tGuid{};
    if (FAILED(CoCreateGuid(&tGuid)))
    {
        const ULONGLONG tTicks = GetTickCount64();
        return "server-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(tTicks);
    }
    constexpr char chDigits[] = "0123456789abcdef";
    const auto tBytes = std::span<const std::byte>(reinterpret_cast<const std::byte *>(&tGuid), sizeof(tGuid));
    std::string sResult = "server-";
    sResult.reserve(sResult.size() + (tBytes.size() * 2U));
    for (const std::byte tValue : tBytes)
    {
        const unsigned char nRaw = std::to_integer<unsigned char>(tValue);
        sResult.push_back(chDigits[nRaw >> 4U]);
        sResult.push_back(chDigits[nRaw & 0x0fU]);
    }
    return sResult;
}

std::wstring AuthenticationName(storage::AuthenticationKind tKind)
{
    switch (tKind)
    {
    case storage::AuthenticationKind::Password:
        return L"密码";
    case storage::AuthenticationKind::PrivateKey:
        return L"私钥";
    case storage::AuthenticationKind::OpenSshAgent:
        return L"OpenSSH Agent";
    case storage::AuthenticationKind::KeyboardInteractive:
        return L"Keyboard-interactive";
    }
    return L"未知";
}

storage::AuthenticationKind AuthenticationFromCombo(int nSelection)
{
    switch (nSelection)
    {
    case 1:
        return storage::AuthenticationKind::PrivateKey;
    case 2:
        return storage::AuthenticationKind::OpenSshAgent;
    case 3:
        return storage::AuthenticationKind::KeyboardInteractive;
    default:
        return storage::AuthenticationKind::Password;
    }
}

int AuthenticationComboIndex(storage::AuthenticationKind tKind)
{
    switch (tKind)
    {
    case storage::AuthenticationKind::Password:
        return 0;
    case storage::AuthenticationKind::PrivateKey:
        return 1;
    case storage::AuthenticationKind::OpenSshAgent:
        return 2;
    case storage::AuthenticationKind::KeyboardInteractive:
        return 3;
    }
    return 0;
}

storage::StorageResult<storage::SecureBuffer> ReadPrivateKeyFile(const std::wstring &sPath)
{
    HANDLE hFile = CreateFileW(sPath.c_str(),
                               GENERIC_READ,
                               FILE_SHARE_READ,
                               nullptr,
                               OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                               nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        return storage::StorageResult<storage::SecureBuffer>::Failure(storage::StorageStatus::Error(
            storage::StorageErrc::io_error, L"无法打开所选私钥文件。Windows 错误：" + std::to_wstring(GetLastError())));
    }
    LARGE_INTEGER tSize{};
    if (!GetFileSizeEx(hFile, &tSize) || tSize.QuadPart <= 0 ||
        static_cast<unsigned long long>(tSize.QuadPart) > nKMaximumPrivateKeyBytes)
    {
        CloseHandle(hFile);
        return storage::StorageResult<storage::SecureBuffer>::Failure(
            InvalidCredential(L"私钥文件必须大于 0 且不超过 8 MB。"));
    }
    try
    {
        storage::SecureBuffer tContent(static_cast<std::size_t>(tSize.QuadPart));
        std::size_t nOffset = 0;
        while (nOffset < tContent.size())
        {
            const DWORD nChunk = static_cast<DWORD>(
                (std::min)(tContent.size() - nOffset, static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
            DWORD nRead = 0;
            if (!ReadFile(hFile, tContent.bytes().data() + nOffset, nChunk, &nRead, nullptr) || nRead == 0)
            {
                const DWORD nError = GetLastError();
                CloseHandle(hFile);
                return storage::StorageResult<storage::SecureBuffer>::Failure(storage::StorageStatus::Error(
                    storage::StorageErrc::io_error, L"读取私钥文件失败。Windows 错误：" + std::to_wstring(nError)));
            }
            nOffset += nRead;
        }
        CloseHandle(hFile);
        return storage::StorageResult<storage::SecureBuffer>::Success(std::move(tContent));
    }
    catch (...)
    {
        CloseHandle(hFile);
        return storage::StorageResult<storage::SecureBuffer>::Failure(
            storage::StorageStatus::Error(storage::StorageErrc::backend_error, L"无法分配锁定内存来读取私钥。"));
    }
}

enum class CredentialUpdate
{
    Keep,
    Clear,
    Password,
    PrivateKey,
};

struct ProfileEditResult
{
    storage::ServerProfile m_tProfile;
    CredentialUpdate m_tCredentialUpdate{CredentialUpdate::Keep};
    storage::SecureBuffer m_tPrimarySecret;
    storage::SecureBuffer m_tSecondarySecret;
};

constexpr wchar_t chKProfileEditorClass[] = L"SLink.ServerManager.ProfileEditor";
constexpr int nKNameId = 3001;
constexpr int nKHostId = 3002;
constexpr int nKPortId = 3003;
constexpr int nKUsernameId = 3004;
constexpr int nKAuthenticationId = 3005;
constexpr int nKPasswordId = 3006;
constexpr int nKPrivateKeyPathId = 3007;
constexpr int nKBrowsePrivateKeyId = 3008;
constexpr int nKPassphraseId = 3009;
constexpr int nKInitialDirectoryId = 3010;
constexpr int nKProfileGroupId = 3011;

// 新建/编辑窗口的短生命周期状态。敏感输入在提交时编码进 SecureBuffer，窗口销毁前
// 清理临时字节；组合框和按钮只负责 UI，不直接修改数据库。
struct TProfileEditorState
{
    UINT m_nDpi{96};
    HWND m_hOwner{};
    storage::ServerProfile m_tInitial;
    std::vector<storage::ServerGroup> m_arGroups;
    bool m_bEditing{};
    HWND m_hName{};
    HWND m_hHost{};
    HWND m_hPort{};
    HWND m_hUsername{};
    HWND m_hInitialDirectory{};
    HWND m_hGroup{};
    HWND m_hAuthentication{};
    std::array<HWND, 7> m_hLabels{};
    HWND m_hCredentialLabel{};
    HWND m_hPassword{};
    HWND m_hPrivateKeyPath{};
    HWND m_hBrowsePrivateKey{};
    HWND m_hPassphraseLabel{};
    HWND m_hPassphrase{};
    HFONT m_hFont{};
    HFONT m_hHeadingFont{};
    storage::SecureBuffer m_tSelectedPrivateKey;
    std::optional<ProfileEditResult> m_tResult;

    ~TProfileEditorState()
    {
        if (m_hPassword && IsWindow(m_hPassword))
        {
            SetWindowTextW(m_hPassword, L"");
        }
        if (m_hPassphrase && IsWindow(m_hPassphrase))
        {
            SetWindowTextW(m_hPassphrase, L"");
        }
        DeleteObject(m_hFont);
        DeleteObject(m_hHeadingFont);
    }
};

void LayoutProfileEditor(HWND hWindow, TProfileEditorState &tState)
{
    if (!tState.m_hAuthentication)
    {
        return;
    }
    const UINT dpi = tState.m_nDpi;
    RECT tClient{};
    GetClientRect(hWindow, &tClient);
    const int pad = Scale(24, dpi), field_left = Scale(132, dpi);
    const int nFieldWidth = std::max(Scale(160, dpi), int(tClient.right) - field_left - pad);
    const int nFieldHeight = Scale(32, dpi);
    const auto tAuthentication =
        AuthenticationFromCombo(static_cast<int>(SendMessageW(tState.m_hAuthentication, CB_GETCURSEL, 0, 0)));
    const int nRows = tAuthentication == storage::AuthenticationKind::PrivateKey ? 9
                      : tAuthentication == storage::AuthenticationKind::Password ? 8
                                                                                 : 7;
    const int nStep = std::clamp((int(tClient.bottom) - Scale(176, dpi)) / (nRows - 1), Scale(32, dpi), Scale(40, dpi));
    const std::array arFields{tState.m_hName,
                              tState.m_hHost,
                              tState.m_hPort,
                              tState.m_hUsername,
                              tState.m_hInitialDirectory,
                              tState.m_hGroup,
                              tState.m_hAuthentication};
    for (std::size_t nIndex = 0; nIndex < arFields.size(); ++nIndex)
    {
        const int nTop = Scale(64, dpi) + static_cast<int>(nIndex) * nStep;
        MoveWindow(tState.m_hLabels[nIndex], pad, nTop + Scale(5, dpi), Scale(96, dpi), Scale(24, dpi), TRUE);
        const bool bSelector = arFields[nIndex] == tState.m_hGroup || arFields[nIndex] == tState.m_hAuthentication;
        MoveWindow(arFields[nIndex],
                   field_left + (bSelector ? 0 : Scale(10, dpi)),
                   nTop + (bSelector ? 0 : Scale(5, dpi)),
                   nFieldWidth - (bSelector ? 0 : Scale(20, dpi)),
                   bSelector ? nFieldHeight : Scale(22, dpi),
                   TRUE);
    }
    const int nCredentialTop = Scale(64, dpi) + 7 * nStep;
    const int nPassphraseTop = Scale(64, dpi) + 8 * nStep;
    MoveWindow(tState.m_hCredentialLabel, pad, nCredentialTop + Scale(5, dpi), Scale(96, dpi), Scale(24, dpi), TRUE);
    MoveWindow(tState.m_hPassword,
               field_left + Scale(10, dpi),
               nCredentialTop + Scale(5, dpi),
               nFieldWidth - Scale(20, dpi),
               Scale(22, dpi),
               TRUE);
    MoveWindow(tState.m_hPrivateKeyPath,
               field_left + Scale(10, dpi),
               nCredentialTop + Scale(5, dpi),
               std::max(1, nFieldWidth - Scale(108, dpi)),
               Scale(22, dpi),
               TRUE);
    MoveWindow(tState.m_hBrowsePrivateKey,
               tClient.right - pad - Scale(80, dpi),
               nCredentialTop,
               Scale(80, dpi),
               nFieldHeight,
               TRUE);
    MoveWindow(tState.m_hPassphraseLabel, pad, nPassphraseTop + Scale(5, dpi), Scale(96, dpi), Scale(24, dpi), TRUE);
    MoveWindow(tState.m_hPassphrase,
               field_left + Scale(10, dpi),
               nPassphraseTop + Scale(5, dpi),
               nFieldWidth - Scale(20, dpi),
               Scale(22, dpi),
               TRUE);
    MoveWindow(GetDlgItem(hWindow, IDOK),
               tClient.right - pad - Scale(176, dpi),
               tClient.bottom - Scale(56, dpi),
               Scale(84, dpi),
               Scale(32, dpi),
               TRUE);
    MoveWindow(GetDlgItem(hWindow, IDCANCEL),
               tClient.right - pad - Scale(84, dpi),
               tClient.bottom - Scale(56, dpi),
               Scale(84, dpi),
               Scale(32, dpi),
               TRUE);
    InvalidateRect(hWindow, nullptr, FALSE);
}

void ShowAuthenticationFields(TProfileEditorState &tState)
{
    const auto tAuthentication =
        AuthenticationFromCombo(static_cast<int>(SendMessageW(tState.m_hAuthentication, CB_GETCURSEL, 0, 0)));
    const bool bPassword = tAuthentication == storage::AuthenticationKind::Password;
    const bool bPrivateKey = tAuthentication == storage::AuthenticationKind::PrivateKey;
    ShowWindow(tState.m_hCredentialLabel, bPassword || bPrivateKey ? SW_SHOW : SW_HIDE);
    ShowWindow(tState.m_hPassword, bPassword ? SW_SHOW : SW_HIDE);
    ShowWindow(tState.m_hPrivateKeyPath, bPrivateKey ? SW_SHOW : SW_HIDE);
    ShowWindow(tState.m_hBrowsePrivateKey, bPrivateKey ? SW_SHOW : SW_HIDE);
    ShowWindow(tState.m_hPassphraseLabel, bPrivateKey ? SW_SHOW : SW_HIDE);
    ShowWindow(tState.m_hPassphrase, bPrivateKey ? SW_SHOW : SW_HIDE);
    const HWND hWindow = GetParent(tState.m_hAuthentication);
    const UINT nDpi = tState.m_nDpi;
    SetWindowTextW(tState.m_hCredentialLabel, bPrivateKey ? L"私钥文件" : L"密码");
    // 不显示不存在的凭据行，也不留两行空洞；切换认证只调整当前弹窗的底部高度。
    MONITORINFO tMonitor{sizeof(tMonitor)};
    const bool bHaveMonitor = GetMonitorInfoW(MonitorFromWindow(hWindow, MONITOR_DEFAULTTONEAREST), &tMonitor);
    const int nDesiredHeight = Scale(bPrivateKey ? 500 : bPassword ? 460 : 416, nDpi);
    SetWindowPos(hWindow,
                 nullptr,
                 0,
                 0,
                 Scale(560, nDpi),
                 bHaveMonitor ? std::min(nDesiredHeight, int(tMonitor.rcWork.bottom - tMonitor.rcWork.top))
                              : nDesiredHeight,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    LayoutProfileEditor(hWindow, tState);
}

void ClearProfileSecretControls(TProfileEditorState &tState)
{
    if (tState.m_hPassword)
    {
        SetWindowTextW(tState.m_hPassword, L"");
    }
    if (tState.m_hPassphrase)
    {
        SetWindowTextW(tState.m_hPassphrase, L"");
    }
}

bool ValidateAndCloseProfileEditor(HWND hWindow, TProfileEditorState &tState)
{
    auto tName = WideToUtf8(WindowText(tState.m_hName));
    auto tHost = WideToUtf8(WindowText(tState.m_hHost));
    auto tUsername = WideToUtf8(WindowText(tState.m_hUsername));
    auto tInitialDirectory = WideToUtf8(WindowText(tState.m_hInitialDirectory));
    const std::wstring sPortText = WindowText(tState.m_hPort);
    if (!tName || tName->empty())
    {
        ::SLink::ui::ShowMessageDialog(hWindow, L"请输入服务器名称。", L"SLink", MB_OK | MB_ICONWARNING);
        SetFocus(tState.m_hName);
        return false;
    }
    if (!tHost || tHost->empty())
    {
        ::SLink::ui::ShowMessageDialog(hWindow, L"请输入服务器地址。", L"SLink", MB_OK | MB_ICONWARNING);
        SetFocus(tState.m_hHost);
        return false;
    }
    if (!tUsername || tUsername->empty())
    {
        ::SLink::ui::ShowMessageDialog(hWindow, L"请输入用户名。", L"SLink", MB_OK | MB_ICONWARNING);
        SetFocus(tState.m_hUsername);
        return false;
    }
    if (!tInitialDirectory)
    {
        ::SLink::ui::ShowMessageDialog(hWindow, L"初始目录包含无效字符。", L"SLink", MB_OK | MB_ICONWARNING);
        SetFocus(tState.m_hInitialDirectory);
        return false;
    }
    wchar_t *pPortEnd = nullptr;
    const unsigned long nParsedPort = std::wcstoul(sPortText.c_str(), &pPortEnd, 10);
    if (sPortText.empty() || !pPortEnd || *pPortEnd != L'\0' || nParsedPort == 0 || nParsedPort > 65535UL)
    {
        ::SLink::ui::ShowMessageDialog(hWindow, L"端口必须是 1–65535 之间的数字。", L"SLink", MB_OK | MB_ICONWARNING);
        SetFocus(tState.m_hPort);
        return false;
    }

    ProfileEditResult tOutput;
    tOutput.m_tProfile = tState.m_tInitial;
    tOutput.m_tProfile.name = std::move(*tName);
    tOutput.m_tProfile.host = std::move(*tHost);
    tOutput.m_tProfile.username = std::move(*tUsername);
    tOutput.m_tProfile.initial_directory = std::move(*tInitialDirectory);
    tOutput.m_tProfile.port = static_cast<std::uint16_t>(nParsedPort);
    const auto tGroupSelection = static_cast<int>(SendMessageW(tState.m_hGroup, CB_GETCURSEL, 0, 0));
    if (tGroupSelection < 0 || static_cast<std::size_t>(tGroupSelection) > tState.m_arGroups.size())
    {
        ::SLink::ui::ShowMessageDialog(hWindow, L"请选择有效的服务器分组。", L"SLink", MB_OK | MB_ICONWARNING);
        return false;
    }
    tOutput.m_tProfile.group_id =
        tGroupSelection == 0
            ? std::nullopt
            : std::optional<std::string>(tState.m_arGroups[static_cast<std::size_t>(tGroupSelection - 1)].id);
    tOutput.m_tProfile.authentication =
        AuthenticationFromCombo(static_cast<int>(SendMessageW(tState.m_hAuthentication, CB_GETCURSEL, 0, 0)));

    switch (tOutput.m_tProfile.authentication)
    {
    case storage::AuthenticationKind::Password:
    {
        auto tPassword = SecretControlUtf8(tState.m_hPassword);
        if (!tPassword)
        {
            ShowStorageError(hWindow, L"无法读取密码。", tPassword.status());
            return false;
        }
        if (!tPassword.value().empty())
        {
            tOutput.m_tCredentialUpdate = CredentialUpdate::Password;
            tOutput.m_tPrimarySecret = std::move(tPassword).value();
        }
        else if (tState.m_bEditing && tState.m_tInitial.authentication == storage::AuthenticationKind::Password &&
                 tState.m_tInitial.credential_ref)
        {
            tOutput.m_tCredentialUpdate = CredentialUpdate::Keep;
        }
        else
        {
            tOutput.m_tCredentialUpdate = CredentialUpdate::Clear;
        }
        break;
    }
    case storage::AuthenticationKind::PrivateKey:
    {
        if (!tState.m_tSelectedPrivateKey.empty())
        {
            auto tPassphrase = SecretControlUtf8(tState.m_hPassphrase);
            if (!tPassphrase)
            {
                ShowStorageError(hWindow, L"无法读取私钥口令。", tPassphrase.status());
                return false;
            }
            tOutput.m_tCredentialUpdate = CredentialUpdate::PrivateKey;
            tOutput.m_tPrimarySecret = std::move(tState.m_tSelectedPrivateKey);
            tOutput.m_tSecondarySecret = std::move(tPassphrase).value();
        }
        else if (tState.m_bEditing && tState.m_tInitial.authentication == storage::AuthenticationKind::PrivateKey &&
                 tState.m_tInitial.credential_ref)
        {
            tOutput.m_tCredentialUpdate = CredentialUpdate::Keep;
        }
        else
        {
            ::SLink::ui::ShowMessageDialog(hWindow, L"请选择私钥文件。", L"SLink", MB_OK | MB_ICONWARNING);
            SetFocus(tState.m_hBrowsePrivateKey);
            return false;
        }
        break;
    }
    case storage::AuthenticationKind::OpenSshAgent:
    case storage::AuthenticationKind::KeyboardInteractive:
        tOutput.m_tCredentialUpdate = CredentialUpdate::Clear;
        break;
    }
    ClearProfileSecretControls(tState);
    tState.m_tResult.emplace(std::move(tOutput));
    CloseModalWindow(hWindow);
    return true;
}

LRESULT CALLBACK ProfileEditorProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    auto *pState = reinterpret_cast<TProfileEditorState *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
    if (nMessage == WM_NCCREATE)
    {
        const auto *pCreate = reinterpret_cast<const CREATESTRUCTW *>(nLparam);
        pState = static_cast<TProfileEditorState *>(pCreate->lpCreateParams);
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
    }
    if (!pState)
    {
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    if (const auto tChrome =
            HandleManagerChrome(hWindow, nMessage, nWparam, nLparam, pState->m_hHeadingFont, pState->m_nDpi))
    {
        return *tChrome;
    }
    switch (nMessage)
    {
    case WM_SIZE:
        LayoutProfileEditor(hWindow, *pState);
        return 0;
    case WM_DPICHANGED:
    {
        pState->m_nDpi = HIWORD(nWparam);
        RefreshManagerFonts(hWindow, pState->m_hFont, pState->m_hHeadingFont, pState->m_nDpi);
        const auto *pNext = reinterpret_cast<const RECT *>(nLparam);
        if (pNext)
        {
            SetWindowPos(hWindow,
                         nullptr,
                         pNext->left,
                         pNext->top,
                         pNext->right - pNext->left,
                         pNext->bottom - pNext->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
        }
        LayoutProfileEditor(hWindow, *pState);
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(nWparam) != WA_INACTIVE)
        {
            RaiseModalOwnerChain(hWindow);
        }
        break;
    case WM_CREATE:
    {
        const UINT nDpi = WindowDpi(hWindow);
        pState->m_nDpi = nDpi;
        EnableDarkWindow(hWindow);
        pState->m_hFont = CreateDialogFont(nDpi);
        pState->m_hHeadingFont = CreateDialogFont(nDpi, true, 18);
        constexpr std::array arLabels{L"名称", L"主机", L"端口", L"用户名", L"初始目录", L"分组", L"认证方式"};
        constexpr std::array<int, arLabels.size()> arLabelY{22, 67, 112, 157, 202, 247, 292};
        for (std::size_t nIndex = 0; nIndex < arLabels.size(); ++nIndex)
        {
            HWND hLabel = CreateWindowExW(0,
                                          L"STATIC",
                                          arLabels[nIndex],
                                          WS_CHILD | WS_VISIBLE,
                                          ProfileLayoutScale(20, nDpi),
                                          ProfileLayoutScale(arLabelY[nIndex], nDpi),
                                          ProfileLayoutScale(122, nDpi),
                                          Scale(24, nDpi),
                                          hWindow,
                                          nullptr,
                                          nullptr,
                                          nullptr);
            SetFont(hLabel, pState->m_hFont);
            pState->m_hLabels[nIndex] = hLabel;
        }
        const auto tCreateEdit = [&](int nId, int nY, DWORD nStyle = 0)
        {
            HWND hControl = CreateWindowExW(0,
                                            L"EDIT",
                                            L"",
                                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | nStyle,
                                            ProfileLayoutScale(150, nDpi),
                                            ProfileLayoutScale(nY, nDpi),
                                            ProfileLayoutScale(420, nDpi),
                                            Scale(27, nDpi),
                                            hWindow,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                                            nullptr,
                                            nullptr);
            SetFont(hControl, pState->m_hFont);
            return hControl;
        };
        pState->m_hName = tCreateEdit(nKNameId, 18);
        pState->m_hHost = tCreateEdit(nKHostId, 63);
        pState->m_hPort = tCreateEdit(nKPortId, 108, ES_NUMBER);
        pState->m_hUsername = tCreateEdit(nKUsernameId, 153);
        pState->m_hInitialDirectory = tCreateEdit(nKInitialDirectoryId, 198);
        pState->m_hGroup = CreateWindowExW(0,
                                           ui::selector::kClassName,
                                           L"",
                                           WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                           ProfileLayoutScale(150, nDpi),
                                           ProfileLayoutScale(243, nDpi),
                                           ProfileLayoutScale(420, nDpi),
                                           Scale(27, nDpi),
                                           hWindow,
                                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKProfileGroupId)),
                                           nullptr,
                                           nullptr);
        SetFont(pState->m_hGroup, pState->m_hFont);
        ui::detail::ApplySelfDrawnTheme(pState->m_hGroup);
        SendMessageW(pState->m_hGroup, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"未分组"));
        for (const auto &tGroup : pState->m_arGroups)
        {
            const auto tLabel = Utf8ToWide(tGroup.name);
            SendMessageW(pState->m_hGroup, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(tLabel.c_str()));
        }
        pState->m_hAuthentication = CreateWindowExW(0,
                                                    ui::selector::kClassName,
                                                    L"",
                                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                                    ProfileLayoutScale(150, nDpi),
                                                    ProfileLayoutScale(288, nDpi),
                                                    ProfileLayoutScale(420, nDpi),
                                                    Scale(27, nDpi),
                                                    hWindow,
                                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKAuthenticationId)),
                                                    nullptr,
                                                    nullptr);
        SetFont(pState->m_hAuthentication, pState->m_hFont);
        ui::detail::ApplySelfDrawnTheme(pState->m_hAuthentication);
        SendMessageW(pState->m_hAuthentication, CB_SETITEMHEIGHT, 0, Scale(24, nDpi));
        SendMessageW(pState->m_hAuthentication, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), Scale(25, nDpi));
        for (const wchar_t *pLabel : {L"密码", L"私钥", L"Windows OpenSSH Agent", L"Keyboard-interactive"})
        {
            SendMessageW(pState->m_hAuthentication, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pLabel));
        }

        pState->m_hCredentialLabel = CreateWindowExW(0,
                                                     L"STATIC",
                                                     L"密码",
                                                     WS_CHILD | WS_VISIBLE,
                                                     ProfileLayoutScale(20, nDpi),
                                                     ProfileLayoutScale(344, nDpi),
                                                     ProfileLayoutScale(250, nDpi),
                                                     Scale(23, nDpi),
                                                     hWindow,
                                                     nullptr,
                                                     nullptr,
                                                     nullptr);
        pState->m_hPassword = tCreateEdit(nKPasswordId, 340, ES_PASSWORD);
        pState->m_hPrivateKeyPath = CreateWindowExW(0,
                                                    L"EDIT",
                                                    L"",
                                                    WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | ES_READONLY,
                                                    ProfileLayoutScale(150, nDpi),
                                                    ProfileLayoutScale(340, nDpi),
                                                    ProfileLayoutScale(324, nDpi),
                                                    Scale(27, nDpi),
                                                    hWindow,
                                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKPrivateKeyPathId)),
                                                    nullptr,
                                                    nullptr);
        pState->m_hBrowsePrivateKey =
            CreateWindowExW(0,
                            L"BUTTON",
                            L"选择…",
                            WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
                            ProfileLayoutScale(482, nDpi),
                            ProfileLayoutScale(339, nDpi),
                            ProfileLayoutScale(88, nDpi),
                            Scale(29, nDpi),
                            hWindow,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKBrowsePrivateKeyId)),
                            nullptr,
                            nullptr);
        pState->m_hPassphraseLabel = CreateWindowExW(0,
                                                     L"STATIC",
                                                     L"私钥口令",
                                                     WS_CHILD,
                                                     ProfileLayoutScale(20, nDpi),
                                                     ProfileLayoutScale(388, nDpi),
                                                     ProfileLayoutScale(122, nDpi),
                                                     Scale(24, nDpi),
                                                     hWindow,
                                                     nullptr,
                                                     nullptr,
                                                     nullptr);
        pState->m_hPassphrase = tCreateEdit(nKPassphraseId, 384, ES_PASSWORD);
        for (HWND hControl : {pState->m_hCredentialLabel,
                              pState->m_hPrivateKeyPath,
                              pState->m_hBrowsePrivateKey,
                              pState->m_hPassphraseLabel})
        {
            SetFont(hControl, pState->m_hFont);
        }
        HWND hSave = CreateWindowExW(0,
                                     L"BUTTON",
                                     L"保存",
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                     ProfileLayoutScale(386, nDpi),
                                     ProfileLayoutScale(434, nDpi),
                                     ProfileLayoutScale(88, nDpi),
                                     Scale(30, nDpi),
                                     hWindow,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)),
                                     nullptr,
                                     nullptr);
        HWND hCancel = CreateWindowExW(0,
                                       L"BUTTON",
                                       L"取消",
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                       ProfileLayoutScale(482, nDpi),
                                       ProfileLayoutScale(434, nDpi),
                                       ProfileLayoutScale(88, nDpi),
                                       Scale(30, nDpi),
                                       hWindow,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)),
                                       nullptr,
                                       nullptr);
        for (HWND hControl : {hSave, hCancel})
        {
            SetFont(hControl, pState->m_hFont);
        }
        for (HWND hControl : {pState->m_hName,
                              pState->m_hHost,
                              pState->m_hPort,
                              pState->m_hUsername,
                              pState->m_hInitialDirectory,
                              pState->m_hPassword,
                              pState->m_hPrivateKeyPath,
                              pState->m_hBrowsePrivateKey,
                              pState->m_hPassphrase})
        {
            ApplyDarkControl(hControl);
        }
        ui::detail::ApplySelfDrawnTheme(pState->m_hAuthentication);
        ui::detail::ApplySelfDrawnTheme(pState->m_hGroup);
        SendMessageW(pState->m_hName, EM_SETLIMITTEXT, 256, 0);
        SendMessageW(pState->m_hHost, EM_SETLIMITTEXT, 1024, 0);
        SendMessageW(pState->m_hPort, EM_SETLIMITTEXT, 5, 0);
        SendMessageW(pState->m_hUsername, EM_SETLIMITTEXT, 256, 0);
        SendMessageW(pState->m_hInitialDirectory, EM_SETLIMITTEXT, 4096, 0);
        SendMessageW(pState->m_hPassword, EM_SETLIMITTEXT, 65535, 0);
        SendMessageW(pState->m_hPassphrase, EM_SETLIMITTEXT, 65535, 0);
        SetWindowTextW(pState->m_hName, Utf8ToWide(pState->m_tInitial.name).c_str());
        SetWindowTextW(pState->m_hHost, Utf8ToWide(pState->m_tInitial.host).c_str());
        SetWindowTextW(pState->m_hPort, std::to_wstring(pState->m_tInitial.port).c_str());
        SetWindowTextW(pState->m_hUsername, Utf8ToWide(pState->m_tInitial.username).c_str());
        SetWindowTextW(pState->m_hInitialDirectory, Utf8ToWide(pState->m_tInitial.initial_directory).c_str());
        SendMessageW(pState->m_hAuthentication,
                     CB_SETCURSEL,
                     static_cast<WPARAM>(AuthenticationComboIndex(pState->m_tInitial.authentication)),
                     0);
        int nGroupIndex = 0;
        for (std::size_t nIndex = 0; nIndex < pState->m_arGroups.size(); ++nIndex)
        {
            if (pState->m_tInitial.group_id == pState->m_arGroups[nIndex].id)
            {
                nGroupIndex = static_cast<int>(nIndex + 1);
                break;
            }
        }
        SendMessageW(pState->m_hGroup, CB_SETCURSEL, static_cast<WPARAM>(nGroupIndex), 0);
        if (pState->m_bEditing && pState->m_tInitial.authentication == storage::AuthenticationKind::PrivateKey &&
            pState->m_tInitial.credential_ref)
        {
            SetWindowTextW(pState->m_hPrivateKeyPath, L"已保存私钥");
        }
        ShowAuthenticationFields(*pState);
        SetFocus(pState->m_hName);
        return 0;
    }
    case WM_DRAWITEM:
    {
        const auto *pDraw = reinterpret_cast<const DRAWITEMSTRUCT *>(nLparam);
        if (pDraw)
        {
            if (DrawDarkComboItem(*pDraw, pState->m_hFont) ||
                DrawDialogButton(*pDraw, pState->m_hFont, pDraw->CtlID == static_cast<UINT>(IDOK)))
            {
                return TRUE;
            }
        }
        break;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN:
        return DialogControlColor(nMessage, nWparam);
    case WM_ERASEBKGND:
    {
        RECT tRect{};
        GetClientRect(hWindow, &tRect);
        FillRect(reinterpret_cast<HDC>(nWparam), &tRect, WindowBrush());
        return 1;
    }
    case WM_COMMAND:
    {
        const int nId = LOWORD(nWparam);
        if (nId == nKAuthenticationId && HIWORD(nWparam) == CBN_SELCHANGE)
        {
            ShowAuthenticationFields(*pState);
            return 0;
        }
        if (nId == nKBrowsePrivateKeyId)
        {
            std::array<wchar_t, 32768> arPath{};
            OPENFILENAMEW tDialog{sizeof(tDialog)};
            tDialog.hwndOwner = hWindow;
            tDialog.lpstrFilter = L"私钥文件\0id_*;*.pem;*.key;*\0所有文件\0*\0";
            tDialog.lpstrFile = arPath.data();
            tDialog.nMaxFile = static_cast<DWORD>(arPath.size());
            tDialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
            if (GetOpenFileNameW(&tDialog))
            {
                auto tContent = ReadPrivateKeyFile(arPath.data());
                if (!tContent)
                {
                    ShowStorageError(hWindow, L"无法读取私钥。", tContent.status());
                    return 0;
                }
                pState->m_tSelectedPrivateKey = std::move(tContent).value();
                SetWindowTextW(pState->m_hPrivateKeyPath, arPath.data());
            }
            return 0;
        }
        if (nId == IDOK)
        {
            (void)ValidateAndCloseProfileEditor(hWindow, *pState);
            return 0;
        }
        if (nId == IDCANCEL)
        {
            ClearProfileSecretControls(*pState);
            CloseModalWindow(hWindow);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        ClearProfileSecretControls(*pState);
        CloseModalWindow(hWindow);
        return 0;
    case WM_DESTROY:
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

bool RegisterProfileEditorClass(HINSTANCE instance)
{
    if (!ui::selector::RegisterClass(instance))
    {
        return false;
    }
    WNDCLASSEXW tWindowClass{sizeof(tWindowClass)};
    tWindowClass.lpfnWndProc = &ProfileEditorProc;
    tWindowClass.hInstance = instance;
    tWindowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWindowClass.hbrBackground = WindowBrush();
    tWindowClass.lpszClassName = chKProfileEditorClass;
    const ATOM tAtom = RegisterClassExW(&tWindowClass);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

std::optional<ProfileEditResult> ShowProfileEditor(HWND hOwner,
                                                   storage::ServerProfile tProfile,
                                                   bool bEditing,
                                                   std::vector<storage::ServerGroup> arGroups)
{
    HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hOwner, GWLP_HINSTANCE));
    if (!RegisterProfileEditorClass(instance))
    {
        return std::nullopt;
    }
    TProfileEditorState tState;
    tState.m_hOwner = hOwner;
    tState.m_tInitial = std::move(tProfile);
    tState.m_arGroups = std::move(arGroups);
    tState.m_bEditing = bEditing;
    const UINT nDpi = WindowDpi(hOwner);
    constexpr DWORD nProfileStyle = WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN;
    HWND hWindow = CreateWindowExW(WS_EX_DLGMODALFRAME,
                                   chKProfileEditorClass,
                                   bEditing ? L"编辑服务器" : L"新建服务器",
                                   nProfileStyle,
                                   0,
                                   0,
                                   Scale(560, nDpi),
                                   Scale(460, nDpi),
                                   hOwner,
                                   nullptr,
                                   instance,
                                   &tState);
    if (!hWindow)
    {
        return std::nullopt;
    }
    CenterWindow(hWindow, hOwner);
    RunModalWindow(hWindow, hOwner);
    return std::move(tState.m_tResult);
}

constexpr wchar_t chKServerManagerClass[] = L"SLink.ServerManager";
constexpr int nKServerListId = 4001;
constexpr int nKNewServerId = 4002;
constexpr int nKEditServerId = 4003;
constexpr int nKDeleteServerId = 4004;
constexpr int nKManageGroupsId = 4005;
constexpr int nKCloseManagerId = IDCANCEL;

// 管理器列表使用快照展示。新增、编辑和删除成功提交后重新查询仓库并通知主窗口，
// 保证三个业务页面使用同一份服务器配置来源。
struct TServerManagerState
{
    UINT m_nDpi{96};
    storage::ApplicationRepository *m_pRepository{};
    storage::Vault *m_pVault{};
    ServerProfilesChangedCallback m_tChangedCallback;
    HWND m_hList{};
    HWND m_hNewButton{};
    HWND m_hEditButton{};
    HWND m_hDeleteButton{};
    HWND m_hGroupsButton{};
    HWND m_hCloseButton{};
    HFONT m_hFont{};
    HFONT m_hHeadingFont{};
    int m_nColumnsWidth{};
    std::vector<storage::ServerProfile> m_arProfiles;
    std::vector<storage::ServerGroup> m_arGroups;
    bool m_bChanged{};

    ~TServerManagerState()
    {
        DeleteObject(m_hFont);
        DeleteObject(m_hHeadingFont);
    }
};

void LayoutServerManager(HWND hWindow, TServerManagerState &tState)
{
    if (!tState.m_hList)
    {
        return;
    }
    const UINT dpi = tState.m_nDpi;
    RECT client{};
    GetClientRect(hWindow, &client);
    const int pad = Scale(24, dpi), content = std::max(1, int(client.right) - pad * 2);
    const int nTableHeight = std::max(1, int(client.bottom) - Scale(136, dpi));
    MoveWindow(tState.m_hList, pad, Scale(64, dpi), content, nTableHeight, TRUE);
    ui::detail::SetRoundedControlRegion(tState.m_hList, content, nTableHeight, Scale(12, dpi));
    if (tState.m_nColumnsWidth != content)
    {
        tState.m_nColumnsWidth = content;
        const int nUsable = std::max(Scale(560, dpi), content - Scale(14, dpi));
        const int port = Scale(64, dpi), auth = Scale(150, dpi);
        const int flexible = nUsable - port - auth;
        const int name = flexible * 26 / 100, group = flexible * 22 / 100;
        const int nHost = flexible * 32 / 100;
        ui::table::SetColumnWidths(tState.m_hList,
                                   std::array{name, group, nHost, port, flexible - name - group - nHost, auth});
    }
    const int nFooter = client.bottom - Scale(56, dpi);
    const std::array arButtons{
        tState.m_hNewButton, tState.m_hEditButton, tState.m_hDeleteButton, tState.m_hGroupsButton};
    for (std::size_t nIndex = 0; nIndex < arButtons.size(); ++nIndex)
    {
        MoveWindow(arButtons[nIndex],
                   pad + Scale(static_cast<int>(nIndex) * 92, dpi),
                   nFooter,
                   Scale(nIndex == 3 ? 104 : 84, dpi),
                   Scale(32, dpi),
                   TRUE);
    }
    MoveWindow(
        tState.m_hCloseButton, client.right - pad - Scale(84, dpi), nFooter, Scale(84, dpi), Scale(32, dpi), TRUE);
    InvalidateRect(hWindow, nullptr, FALSE);
}

int SelectedProfileIndex(const TServerManagerState &tState)
{
    return ui::table::SelectedRow(tState.m_hList);
}

void UpdateManagerButtons(TServerManagerState &tState)
{
    const bool bSelected = SelectedProfileIndex(tState) >= 0;
    EnableWindow(tState.m_hEditButton, bSelected);
    EnableWindow(tState.m_hDeleteButton, bSelected);
}

bool RefreshProfiles(HWND hOwner, TServerManagerState &tState)
{
    auto tGroups = tState.m_pRepository->ListServerGroups();
    if (!tGroups)
    {
        ShowStorageError(hOwner, L"无法读取服务器分组。", tGroups.status());
        return false;
    }
    auto tProfiles = tState.m_pRepository->ListServerProfiles();
    if (!tProfiles)
    {
        ShowStorageError(hOwner, L"无法读取服务器配置。", tProfiles.status());
        return false;
    }
    tState.m_arProfiles = std::move(tProfiles).value();
    tState.m_arGroups = std::move(tGroups).value();
    std::ranges::sort(tState.m_arGroups,
                      [](const auto &tLeft, const auto &tRight)
                      {
                          return tLeft.sort_order != tRight.sort_order ? tLeft.sort_order < tRight.sort_order
                                                                       : tLeft.name < tRight.name;
                      });
    std::ranges::sort(tState.m_arProfiles,
                      {},
                      [](const storage::ServerProfile &tProfile)
                      {
                          return tProfile.name;
                      });
    ui::table::ClearSelection(tState.m_hList);
    ui::table::SetRowCount(tState.m_hList, tState.m_arProfiles.size(), false);
    ui::table::Refresh(tState.m_hList);
    UpdateManagerButtons(tState);
    return true;
}

void NotifyProfilesChanged(TServerManagerState &tState)
{
    tState.m_bChanged = true;
    if (tState.m_tChangedCallback)
    {
        try
        {
            tState.m_tChangedCallback();
        }
        catch (...)
        {
            ::SLink::ui::ShowMessageDialog(
                tState.m_hList, L"服务器配置已保存，但刷新主界面时发生错误。", L"SLink", MB_OK | MB_ICONWARNING);
        }
    }
}

bool CommitProfile(HWND hOwner, TServerManagerState &tState, ProfileEditResult &tEdit)
{
    const auto tOldProfile = tState.m_pRepository->FindServerProfile(tEdit.m_tProfile.id);
    if (!tOldProfile)
    {
        ShowStorageError(hOwner, L"无法读取原服务器配置。", tOldProfile.status());
        return false;
    }
    const std::optional<std::string> sOldReference =
        tOldProfile.value() ? tOldProfile.value()->credential_ref : std::nullopt;
    std::optional<storage::SecureBuffer> tRollbackSecret;
    std::optional<std::string> sWrittenReference;

    if (tEdit.m_tCredentialUpdate == CredentialUpdate::Keep)
    {
        tEdit.m_tProfile.credential_ref = sOldReference;
    }
    else if (tEdit.m_tCredentialUpdate == CredentialUpdate::Password ||
             tEdit.m_tCredentialUpdate == CredentialUpdate::PrivateKey)
    {
        if (!EnsureVaultUnlocked(hOwner, tState.m_pVault))
        {
            return false;
        }
        const std::string sCredentialReference = sOldReference.value_or("credential-" + tEdit.m_tProfile.id);
        if (sOldReference)
        {
            auto tOldSecret = tState.m_pVault->Get(*sOldReference);
            if (tOldSecret)
            {
                tRollbackSecret.emplace(std::move(tOldSecret).value());
            }
            else if (tOldSecret.status().code != storage::StorageErrc::not_found)
            {
                ShowStorageError(hOwner, L"无法读取原凭据。", tOldSecret.status());
                return false;
            }
        }
        StoredCredentialView tView;
        if (tEdit.m_tCredentialUpdate == CredentialUpdate::Password)
        {
            tView.kind = StoredCredentialKind::Password;
            tView.password = tEdit.m_tPrimarySecret.bytes();
        }
        else
        {
            tView.kind = StoredCredentialKind::PrivateKey;
            tView.private_key = tEdit.m_tPrimarySecret.bytes();
            tView.private_key_passphrase = tEdit.m_tSecondarySecret.bytes();
        }
        auto tEncoded = EncodeStoredCredential(tView);
        if (!tEncoded)
        {
            ShowStorageError(hOwner, L"无法编码凭据。", tEncoded.status());
            return false;
        }
        const auto tStored = tState.m_pVault->Put(sCredentialReference, tEncoded.value().bytes());
        tEncoded.value().clear();
        if (!tStored)
        {
            ShowStorageError(hOwner, L"无法保存加密凭据。", tStored);
            return false;
        }
        tEdit.m_tProfile.credential_ref = sCredentialReference;
        sWrittenReference = sCredentialReference;
    }
    else
    {
        tEdit.m_tProfile.credential_ref.reset();
        if (sOldReference && tState.m_pVault && !EnsureVaultUnlocked(hOwner, tState.m_pVault))
        {
            return false;
        }
    }

    const auto tSaved = tState.m_pRepository->UpsertServerProfile(tEdit.m_tProfile);
    if (!tSaved)
    {
        if (sWrittenReference && tState.m_pVault && tState.m_pVault->is_unlocked())
        {
            if (tRollbackSecret)
            {
                (void)tState.m_pVault->Put(*sWrittenReference, tRollbackSecret->bytes());
            }
            else
            {
                (void)tState.m_pVault->Remove(*sWrittenReference);
            }
        }
        ShowStorageError(hOwner, L"无法保存服务器配置。", tSaved);
        return false;
    }

    if (tEdit.m_tCredentialUpdate == CredentialUpdate::Clear && sOldReference && tState.m_pVault &&
        tState.m_pVault->is_unlocked())
    {
        const auto tRemoved = tState.m_pVault->Remove(*sOldReference);
        if (!tRemoved)
        {
            ShowStorageError(hOwner, L"服务器配置已保存，但无法清理原加密凭据。", tRemoved);
        }
    }
    tEdit.m_tPrimarySecret.clear();
    tEdit.m_tSecondarySecret.clear();
    if (tRollbackSecret)
    {
        tRollbackSecret->clear();
    }
    NotifyProfilesChanged(tState);
    return true;
}

void CreateServer(HWND hOwner, TServerManagerState &tState)
{
    storage::ServerProfile tProfile;
    tProfile.id = NewServerId();
    tProfile.port = 22;
    tProfile.authentication = storage::AuthenticationKind::Password;
    auto tEdited = ShowProfileEditor(hOwner, std::move(tProfile), false, tState.m_arGroups);
    if (tEdited && CommitProfile(hOwner, tState, *tEdited))
    {
        (void)RefreshProfiles(hOwner, tState);
    }
}

void EditSelectedServer(HWND hOwner, TServerManagerState &tState)
{
    const int nIndex = SelectedProfileIndex(tState);
    if (nIndex < 0 || static_cast<std::size_t>(nIndex) >= tState.m_arProfiles.size())
    {
        return;
    }
    auto tEdited =
        ShowProfileEditor(hOwner, tState.m_arProfiles[static_cast<std::size_t>(nIndex)], true, tState.m_arGroups);
    if (tEdited && CommitProfile(hOwner, tState, *tEdited))
    {
        (void)RefreshProfiles(hOwner, tState);
    }
}

void DeleteSelectedServer(HWND hOwner, TServerManagerState &tState)
{
    const int nIndex = SelectedProfileIndex(tState);
    if (nIndex < 0 || static_cast<std::size_t>(nIndex) >= tState.m_arProfiles.size())
    {
        return;
    }
    const auto tProfile = tState.m_arProfiles[static_cast<std::size_t>(nIndex)];
    const std::wstring sMessage =
        L"确定删除服务器“" + Utf8ToWide(tProfile.name) + L"”吗？\r\n\r\n此操作不会删除远端文件。";
    if (::SLink::ui::ShowMessageDialog(
            hOwner, sMessage.c_str(), L"删除服务器", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
    {
        return;
    }
    if (tProfile.credential_ref && tState.m_pVault && !EnsureVaultUnlocked(hOwner, tState.m_pVault))
    {
        return;
    }
    const auto tRemoved = tState.m_pRepository->RemoveServerProfile(tProfile.id);
    if (!tRemoved)
    {
        ShowStorageError(hOwner, L"无法删除服务器配置。", tRemoved);
        return;
    }
    if (tProfile.credential_ref && tState.m_pVault && tState.m_pVault->is_unlocked())
    {
        const auto tSecretRemoved = tState.m_pVault->Remove(*tProfile.credential_ref);
        if (!tSecretRemoved)
        {
            ShowStorageError(hOwner, L"服务器已删除，但无法清理对应的加密凭据。", tSecretRemoved);
        }
    }
    NotifyProfilesChanged(tState);
    (void)RefreshProfiles(hOwner, tState);
}

constexpr wchar_t chKGroupManagerClass[] = L"SLink.ServerManager.Groups";
constexpr int nKGroupListId = 5001;
constexpr int nKGroupNameId = 5002;
constexpr int nKNewGroupId = 5003;
constexpr int nKRenameGroupId = 5004;
constexpr int nKDeleteGroupId = 5005;

struct TGroupManagerState
{
    UINT m_nDpi{96};
    storage::ApplicationRepository *m_pRepository{};
    HWND m_hList{};
    HWND m_hName{};
    HWND m_hNameLabel{};
    HWND m_hRenameButton{};
    HWND m_hDeleteButton{};
    HFONT m_hFont{};
    HFONT m_hHeadingFont{};
    std::vector<storage::ServerGroup> m_arGroups;
    bool m_bChanged{};

    ~TGroupManagerState()
    {
        DeleteObject(m_hFont);
        DeleteObject(m_hHeadingFont);
    }
};

void LayoutGroupManager(HWND hWindow, TGroupManagerState &tState)
{
    if (!tState.m_hList)
    {
        return;
    }
    const UINT dpi = tState.m_nDpi;
    RECT client{};
    GetClientRect(hWindow, &client);
    const int pad = Scale(24, dpi), content = std::max(1, int(client.right) - pad * 2);
    const int nTableHeight = std::max(1, int(client.bottom) - Scale(192, dpi));
    MoveWindow(tState.m_hList, pad, Scale(64, dpi), content, nTableHeight, TRUE);
    ui::detail::SetRoundedControlRegion(tState.m_hList, content, nTableHeight, Scale(12, dpi));
    const int nFieldTop = client.bottom - Scale(112, dpi);
    MoveWindow(tState.m_hNameLabel, pad, nFieldTop + Scale(5, dpi), Scale(56, dpi), Scale(24, dpi), TRUE);
    MoveWindow(tState.m_hName,
               pad + Scale(78, dpi),
               nFieldTop + Scale(5, dpi),
               std::max(1, content - Scale(88, dpi)),
               Scale(22, dpi),
               TRUE);
    const int nFooter = client.bottom - Scale(56, dpi);
    const std::array arIds{nKNewGroupId, nKRenameGroupId, nKDeleteGroupId};
    for (std::size_t nIndex = 0; nIndex < arIds.size(); ++nIndex)
    {
        MoveWindow(GetDlgItem(hWindow, arIds[nIndex]),
                   pad + Scale(static_cast<int>(nIndex) * 92, dpi),
                   nFooter,
                   Scale(84, dpi),
                   Scale(32, dpi),
                   TRUE);
    }
    MoveWindow(GetDlgItem(hWindow, IDCANCEL),
               client.right - pad - Scale(84, dpi),
               nFooter,
               Scale(84, dpi),
               Scale(32, dpi),
               TRUE);
    InvalidateRect(hWindow, nullptr, FALSE);
}

bool RefreshGroupManager(HWND hWindow, TGroupManagerState &tState)
{
    auto tGroups = tState.m_pRepository->ListServerGroups();
    if (!tGroups)
    {
        ShowStorageError(hWindow, L"无法读取服务器分组。", tGroups.status());
        return false;
    }
    tState.m_arGroups = std::move(tGroups).value();
    std::ranges::sort(tState.m_arGroups,
                      [](const auto &tLeft, const auto &tRight)
                      {
                          return tLeft.sort_order != tRight.sort_order ? tLeft.sort_order < tRight.sort_order
                                                                       : tLeft.name < tRight.name;
                      });
    ui::table::ClearSelection(tState.m_hList);
    ui::table::SetRowCount(tState.m_hList, tState.m_arGroups.size(), false);
    ui::table::Refresh(tState.m_hList);
    EnableWindow(tState.m_hRenameButton, FALSE);
    EnableWindow(tState.m_hDeleteButton, FALSE);
    return true;
}

std::optional<std::string>
EnteredGroupName(HWND hWindow, const TGroupManagerState &tState, const std::string &sExceptId = {})
{
    std::wstring sName = WindowText(tState.m_hName);
    const auto first = sName.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos)
    {
        ::SLink::ui::ShowMessageDialog(hWindow, L"请输入分组名称。", L"SLink", MB_OK | MB_ICONWARNING);
        SetFocus(tState.m_hName);
        return std::nullopt;
    }
    sName = sName.substr(first, sName.find_last_not_of(L" \t\r\n") - first + 1);
    for (const auto &tGroup : tState.m_arGroups)
    {
        if (tGroup.id != sExceptId &&
            CompareStringOrdinal(sName.c_str(), -1, Utf8ToWide(tGroup.name).c_str(), -1, TRUE) == CSTR_EQUAL)
        {
            ::SLink::ui::ShowMessageDialog(hWindow, L"该分组名称已存在。", L"SLink", MB_OK | MB_ICONWARNING);
            SetFocus(tState.m_hName);
            return std::nullopt;
        }
    }
    auto tEncoded = WideToUtf8(sName);
    if (!tEncoded || tEncoded->empty())
    {
        ::SLink::ui::ShowMessageDialog(hWindow, L"分组名称包含无效字符。", L"SLink", MB_OK | MB_ICONWARNING);
        return std::nullopt;
    }
    return tEncoded;
}

LRESULT CALLBACK GroupManagerProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    auto *pState = reinterpret_cast<TGroupManagerState *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
    if (nMessage == WM_NCCREATE)
    {
        const auto *pCreate = reinterpret_cast<const CREATESTRUCTW *>(nLparam);
        pState = static_cast<TGroupManagerState *>(pCreate->lpCreateParams);
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
    }
    if (!pState)
    {
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }
    if (const auto tChrome =
            HandleManagerChrome(hWindow, nMessage, nWparam, nLparam, pState->m_hHeadingFont, pState->m_nDpi))
    {
        return *tChrome;
    }
    switch (nMessage)
    {
    case WM_SIZE:
        LayoutGroupManager(hWindow, *pState);
        return 0;
    case WM_DPICHANGED:
    {
        pState->m_nDpi = HIWORD(nWparam);
        RefreshManagerFonts(hWindow, pState->m_hFont, pState->m_hHeadingFont, pState->m_nDpi);
        const auto *pNext = reinterpret_cast<const RECT *>(nLparam);
        if (pNext)
        {
            SetWindowPos(hWindow,
                         nullptr,
                         pNext->left,
                         pNext->top,
                         pNext->right - pNext->left,
                         pNext->bottom - pNext->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
        }
        LayoutGroupManager(hWindow, *pState);
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(nWparam) != WA_INACTIVE)
        {
            RaiseModalOwnerChain(hWindow);
        }
        break;
    case WM_CREATE:
    {
        const UINT nDpi = WindowDpi(hWindow);
        pState->m_nDpi = nDpi;
        EnableDarkWindow(hWindow);
        pState->m_hFont = CreateDialogFont(nDpi);
        pState->m_hHeadingFont = CreateDialogFont(nDpi, true, 18);
        const auto *pCreate = reinterpret_cast<const CREATESTRUCTW *>(nLparam);
        pState->m_hList = ui::table::Create(pCreate->hInstance, hWindow, nKGroupListId, true, 0);
        MoveWindow(pState->m_hList, Scale(18, nDpi), Scale(18, nDpi), Scale(444, nDpi), Scale(238, nDpi), FALSE);
        const std::array arColumns{ui::table::Column{L"分组名称", Scale(438, nDpi), Scale(150, nDpi)}};
        ui::table::SetColumns(pState->m_hList, arColumns);
        ui::table::SetFillLastColumn(pState->m_hList, true);
        ui::table::SetTextProvider(pState->m_hList,
                                   [pState](std::size_t nRow, std::size_t)
                                   {
                                       return nRow < pState->m_arGroups.size()
                                                  ? Utf8ToWide(pState->m_arGroups[nRow].name)
                                                  : std::wstring{};
                                   });
        HWND hLabel = CreateWindowExW(0,
                                      L"STATIC",
                                      L"名称",
                                      WS_CHILD | WS_VISIBLE,
                                      Scale(18, nDpi),
                                      Scale(274, nDpi),
                                      Scale(56, nDpi),
                                      Scale(26, nDpi),
                                      hWindow,
                                      nullptr,
                                      nullptr,
                                      nullptr);
        pState->m_hName = CreateWindowExW(0,
                                          L"EDIT",
                                          L"",
                                          WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                          Scale(78, nDpi),
                                          Scale(269, nDpi),
                                          Scale(384, nDpi),
                                          Scale(28, nDpi),
                                          hWindow,
                                          reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKGroupNameId)),
                                          nullptr,
                                          nullptr);
        const auto tButton = [&](int nId, const wchar_t *pText, int nX, int nWidth)
        {
            HWND hControl = CreateWindowExW(0,
                                            L"BUTTON",
                                            pText,
                                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                            Scale(nX, nDpi),
                                            Scale(318, nDpi),
                                            Scale(nWidth, nDpi),
                                            Scale(30, nDpi),
                                            hWindow,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                                            nullptr,
                                            nullptr);
            SetFont(hControl, pState->m_hFont);
            ApplyDarkControl(hControl);
            return hControl;
        };
        tButton(nKNewGroupId, L"新建", 18, 82);
        pState->m_hRenameButton = tButton(nKRenameGroupId, L"重命名", 106, 88);
        pState->m_hDeleteButton = tButton(nKDeleteGroupId, L"删除", 200, 82);
        tButton(IDCANCEL, L"关闭", 380, 82);
        SetFont(hLabel, pState->m_hFont);
        pState->m_hNameLabel = hLabel;
        SetFont(pState->m_hList, pState->m_hFont);
        SetFont(pState->m_hName, pState->m_hFont);
        ApplyDarkControl(pState->m_hName);
        SendMessageW(pState->m_hName, EM_SETLIMITTEXT, 256, 0);
        ui::table::ApplyTheme(pState->m_hList);
        (void)RefreshGroupManager(hWindow, *pState);
        LayoutGroupManager(hWindow, *pState);
        SetFocus(pState->m_hName);
        return 0;
    }
    case WM_COMMAND:
    {
        const int nId = LOWORD(nWparam);
        if (nId == IDCANCEL)
        {
            CloseModalWindow(hWindow);
            return 0;
        }
        if (nId == nKNewGroupId || nId == nKRenameGroupId)
        {
            const int nSelected = ui::table::SelectedRow(pState->m_hList);
            if (nId == nKRenameGroupId &&
                (nSelected < 0 || static_cast<std::size_t>(nSelected) >= pState->m_arGroups.size()))
            {
                return 0;
            }
            const std::string sOldId =
                nId == nKRenameGroupId ? pState->m_arGroups[static_cast<std::size_t>(nSelected)].id : std::string{};
            auto tName = EnteredGroupName(hWindow, *pState, sOldId);
            if (!tName)
            {
                return 0;
            }
            storage::ServerGroup tGroup;
            if (nId == nKRenameGroupId)
            {
                tGroup = pState->m_arGroups[static_cast<std::size_t>(nSelected)];
            }
            else
            {
                tGroup.id = NewServerId();
                tGroup.id.replace(0, 7, "group-");
                std::int32_t nHighest = -1;
                for (const auto &tExisting : pState->m_arGroups)
                {
                    nHighest = (std::max)(nHighest, tExisting.sort_order);
                }
                if (nHighest == (std::numeric_limits<std::int32_t>::max)())
                {
                    ::SLink::ui::ShowMessageDialog(
                        hWindow, L"分组数量已达到排序上限。", L"SLink", MB_OK | MB_ICONWARNING);
                    return 0;
                }
                tGroup.sort_order = nHighest + 1;
            }
            tGroup.name = std::move(*tName);
            const auto tSaved = pState->m_pRepository->UpsertServerGroup(tGroup);
            if (!tSaved)
            {
                ShowStorageError(hWindow, L"无法保存服务器分组。", tSaved);
                return 0;
            }
            pState->m_bChanged = true;
            (void)RefreshGroupManager(hWindow, *pState);
            SetWindowTextW(pState->m_hName, L"");
            return 0;
        }
        if (nId == nKDeleteGroupId)
        {
            const int nSelected = ui::table::SelectedRow(pState->m_hList);
            if (nSelected < 0 || static_cast<std::size_t>(nSelected) >= pState->m_arGroups.size())
            {
                return 0;
            }
            const auto &tGroup = pState->m_arGroups[static_cast<std::size_t>(nSelected)];
            auto tProfiles = pState->m_pRepository->ListServerProfiles();
            if (!tProfiles)
            {
                ShowStorageError(hWindow, L"无法读取分组中的服务器。", tProfiles.status());
                return 0;
            }
            const auto tCount = std::ranges::count_if(tProfiles.value(),
                                                      [&](const auto &tProfile)
                                                      {
                                                          return tProfile.group_id == tGroup.id;
                                                      });
            const auto tPrompt = L"删除分组“" + Utf8ToWide(tGroup.name) + L"”？\r\n" + std::to_wstring(tCount) +
                                 L" 台服务器将移到“未分组”，不会被删除。";
            if (::SLink::ui::ShowMessageDialog(
                    hWindow, tPrompt.c_str(), L"删除分组", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
            {
                return 0;
            }
            const auto tRemoved = pState->m_pRepository->RemoveServerGroupAndUngroup(tGroup.id);
            if (!tRemoved)
            {
                ShowStorageError(hWindow, L"无法删除服务器分组。", tRemoved);
                return 0;
            }
            pState->m_bChanged = true;
            (void)RefreshGroupManager(hWindow, *pState);
            SetWindowTextW(pState->m_hName, L"");
            return 0;
        }
        break;
    }
    case WM_NOTIFY:
    {
        const auto *pNotification = reinterpret_cast<const NMHDR *>(nLparam);
        if (pNotification && pNotification->idFrom == nKGroupListId && pNotification->code == LVN_ITEMCHANGED)
        {
            const int nSelected = ui::table::SelectedRow(pState->m_hList);
            const bool bValid = nSelected >= 0 && static_cast<std::size_t>(nSelected) < pState->m_arGroups.size();
            EnableWindow(pState->m_hRenameButton, bValid);
            EnableWindow(pState->m_hDeleteButton, bValid);
            if (bValid)
            {
                SetWindowTextW(pState->m_hName,
                               Utf8ToWide(pState->m_arGroups[static_cast<std::size_t>(nSelected)].name).c_str());
            }
            return 0;
        }
        break;
    }
    case WM_DRAWITEM:
    {
        const auto *pDraw = reinterpret_cast<const DRAWITEMSTRUCT *>(nLparam);
        if (pDraw && DrawDialogButton(*pDraw, pState->m_hFont, pDraw->CtlID == nKNewGroupId))
        {
            return TRUE;
        }
        break;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN:
        return DialogControlColor(nMessage, nWparam);
    case WM_ERASEBKGND:
    {
        RECT tRect{};
        GetClientRect(hWindow, &tRect);
        FillRect(reinterpret_cast<HDC>(nWparam), &tRect, WindowBrush());
        return 1;
    }
    case WM_CLOSE:
        CloseModalWindow(hWindow);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

bool ShowGroupManagerDialog(HWND hOwner, storage::ApplicationRepository &tRepository)
{
    HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hOwner, GWLP_HINSTANCE));
    WNDCLASSEXW tWindowClass{sizeof(tWindowClass)};
    tWindowClass.lpfnWndProc = &GroupManagerProc;
    tWindowClass.hInstance = instance;
    tWindowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWindowClass.hbrBackground = WindowBrush();
    tWindowClass.lpszClassName = chKGroupManagerClass;
    if (!RegisterClassExW(&tWindowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        return false;
    }
    TGroupManagerState tState;
    tState.m_pRepository = &tRepository;
    const UINT nDpi = WindowDpi(hOwner);
    HWND hWindow = CreateWindowExW(WS_EX_DLGMODALFRAME,
                                   chKGroupManagerClass,
                                   L"管理服务器分组",
                                   WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                   0,
                                   0,
                                   Scale(520, nDpi),
                                   Scale(420, nDpi),
                                   hOwner,
                                   nullptr,
                                   instance,
                                   &tState);
    if (!hWindow)
    {
        return false;
    }
    CenterWindow(hWindow, hOwner);
    RunModalWindow(hWindow, hOwner);
    return tState.m_bChanged;
}

LRESULT CALLBACK ServerManagerProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
{
    auto *pState = reinterpret_cast<TServerManagerState *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
    if (nMessage == WM_NCCREATE)
    {
        const auto *pCreate = reinterpret_cast<const CREATESTRUCTW *>(nLparam);
        pState = static_cast<TServerManagerState *>(pCreate->lpCreateParams);
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
    }
    if (!pState)
    {
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    if (const auto tChrome =
            HandleManagerChrome(hWindow, nMessage, nWparam, nLparam, pState->m_hHeadingFont, pState->m_nDpi))
    {
        return *tChrome;
    }
    switch (nMessage)
    {
    case WM_SIZE:
        LayoutServerManager(hWindow, *pState);
        return 0;
    case WM_DPICHANGED:
    {
        pState->m_nDpi = HIWORD(nWparam);
        RefreshManagerFonts(hWindow, pState->m_hFont, pState->m_hHeadingFont, pState->m_nDpi);
        pState->m_nColumnsWidth = 0;
        const auto *pNext = reinterpret_cast<const RECT *>(nLparam);
        if (pNext)
        {
            SetWindowPos(hWindow,
                         nullptr,
                         pNext->left,
                         pNext->top,
                         pNext->right - pNext->left,
                         pNext->bottom - pNext->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
        }
        LayoutServerManager(hWindow, *pState);
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(nWparam) != WA_INACTIVE)
        {
            RaiseModalOwnerChain(hWindow);
        }
        break;
    case WM_CREATE:
    {
        const UINT nDpi = WindowDpi(hWindow);
        pState->m_nDpi = nDpi;
        EnableDarkWindow(hWindow);
        pState->m_hFont = CreateDialogFont(nDpi);
        pState->m_hHeadingFont = CreateDialogFont(nDpi, true, 18);
        const auto *pCreate = reinterpret_cast<const CREATESTRUCTW *>(nLparam);
        pState->m_hList = ui::table::Create(pCreate->hInstance, hWindow, nKServerListId, true, 0);
        MoveWindow(pState->m_hList, Scale(18, nDpi), Scale(18, nDpi), Scale(760, nDpi), Scale(382, nDpi), FALSE);
        const std::array arColumns{
            ui::table::Column{L"名称", Scale(135, nDpi), Scale(95, nDpi)},
            ui::table::Column{L"分组", Scale(125, nDpi), Scale(90, nDpi)},
            ui::table::Column{L"主机", Scale(165, nDpi), Scale(110, nDpi)},
            ui::table::Column{L"端口", Scale(65, nDpi), Scale(55, nDpi), ui::table::Alignment::right},
            ui::table::Column{L"用户名", Scale(105, nDpi), Scale(75, nDpi)},
            ui::table::Column{L"认证", Scale(145, nDpi), Scale(100, nDpi)}};
        ui::table::SetColumns(pState->m_hList, arColumns);
        ui::table::SetFillLastColumn(pState->m_hList, true);
        ui::table::SetTextProvider(pState->m_hList,
                                   [pState](const std::size_t nRow, const std::size_t nColumn)
                                   {
                                       if (nRow >= pState->m_arProfiles.size())
                                       {
                                           return std::wstring{};
                                       }
                                       const storage::ServerProfile &tProfile = pState->m_arProfiles[nRow];
                                       switch (nColumn)
                                       {
                                       case 0:
                                           return Utf8ToWide(tProfile.name);
                                       case 1:
                                           if (tProfile.group_id)
                                           {
                                               const auto tFound = std::ranges::find(
                                                   pState->m_arGroups, *tProfile.group_id, &storage::ServerGroup::id);
                                               if (tFound != pState->m_arGroups.end())
                                               {
                                                   return Utf8ToWide(tFound->name);
                                               }
                                           }
                                           return std::wstring(L"未分组");
                                       case 2:
                                           return Utf8ToWide(tProfile.host);
                                       case 3:
                                           return std::to_wstring(tProfile.port);
                                       case 4:
                                           return Utf8ToWide(tProfile.username);
                                       case 5:
                                           return AuthenticationName(tProfile.authentication);
                                       default:
                                           return std::wstring{};
                                       }
                                   });
        pState->m_hNewButton = CreateWindowExW(0,
                                               L"BUTTON",
                                               L"新建",
                                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                               Scale(18, nDpi),
                                               Scale(416, nDpi),
                                               Scale(88, nDpi),
                                               Scale(30, nDpi),
                                               hWindow,
                                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKNewServerId)),
                                               nullptr,
                                               nullptr);
        pState->m_hEditButton = CreateWindowExW(0,
                                                L"BUTTON",
                                                L"编辑",
                                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                Scale(114, nDpi),
                                                Scale(416, nDpi),
                                                Scale(88, nDpi),
                                                Scale(30, nDpi),
                                                hWindow,
                                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKEditServerId)),
                                                nullptr,
                                                nullptr);
        pState->m_hDeleteButton = CreateWindowExW(0,
                                                  L"BUTTON",
                                                  L"删除",
                                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                  Scale(210, nDpi),
                                                  Scale(416, nDpi),
                                                  Scale(88, nDpi),
                                                  Scale(30, nDpi),
                                                  hWindow,
                                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKDeleteServerId)),
                                                  nullptr,
                                                  nullptr);
        pState->m_hGroupsButton = CreateWindowExW(0,
                                                  L"BUTTON",
                                                  L"管理分组",
                                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                  Scale(306, nDpi),
                                                  Scale(416, nDpi),
                                                  Scale(112, nDpi),
                                                  Scale(30, nDpi),
                                                  hWindow,
                                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKManageGroupsId)),
                                                  nullptr,
                                                  nullptr);
        pState->m_hCloseButton = CreateWindowExW(0,
                                                 L"BUTTON",
                                                 L"关闭",
                                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                 Scale(690, nDpi),
                                                 Scale(416, nDpi),
                                                 Scale(88, nDpi),
                                                 Scale(30, nDpi),
                                                 hWindow,
                                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKCloseManagerId)),
                                                 nullptr,
                                                 nullptr);
        for (HWND hControl : {pState->m_hList,
                              pState->m_hNewButton,
                              pState->m_hEditButton,
                              pState->m_hDeleteButton,
                              pState->m_hGroupsButton,
                              pState->m_hCloseButton})
        {
            SetFont(hControl, pState->m_hFont);
            if (hControl != pState->m_hList)
            {
                ApplyDarkControl(hControl);
            }
        }
        ui::table::ApplyTheme(pState->m_hList);
        (void)RefreshProfiles(hWindow, *pState);
        LayoutServerManager(hWindow, *pState);
        SetFocus(pState->m_hList);
        return 0;
    }
    case WM_DRAWITEM:
    {
        const auto *pDraw = reinterpret_cast<const DRAWITEMSTRUCT *>(nLparam);
        if (pDraw && DrawDialogButton(*pDraw, pState->m_hFont, pDraw->CtlID == nKNewServerId))
        {
            return TRUE;
        }
        break;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN:
        return DialogControlColor(nMessage, nWparam);
    case WM_ERASEBKGND:
    {
        RECT tRect{};
        GetClientRect(hWindow, &tRect);
        FillRect(reinterpret_cast<HDC>(nWparam), &tRect, WindowBrush());
        return 1;
    }
    case WM_COMMAND:
        switch (LOWORD(nWparam))
        {
        case nKNewServerId:
            CreateServer(hWindow, *pState);
            return 0;
        case nKEditServerId:
            EditSelectedServer(hWindow, *pState);
            return 0;
        case nKDeleteServerId:
            DeleteSelectedServer(hWindow, *pState);
            return 0;
        case nKManageGroupsId:
            if (ShowGroupManagerDialog(hWindow, *pState->m_pRepository))
            {
                NotifyProfilesChanged(*pState);
                (void)RefreshProfiles(hWindow, *pState);
            }
            return 0;
        case nKCloseManagerId:
            CloseModalWindow(hWindow);
            return 0;
        default:
            break;
        }
        break;
    case WM_NOTIFY:
    {
        const auto *pNotification = reinterpret_cast<const NMHDR *>(nLparam);
        if (pNotification && pNotification->idFrom == nKServerListId)
        {
            if (pNotification->code == LVN_ITEMCHANGED)
            {
                UpdateManagerButtons(*pState);
                return 0;
            }
            if (pNotification->code == NM_DBLCLK)
            {
                EditSelectedServer(hWindow, *pState);
                return 0;
            }
        }
        break;
    }
    case WM_CLOSE:
        CloseModalWindow(hWindow);
        return 0;
    case WM_DESTROY:
    {
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
}

bool RegisterServerManagerClass(HINSTANCE instance)
{
    WNDCLASSEXW tWindowClass{sizeof(tWindowClass)};
    tWindowClass.lpfnWndProc = &ServerManagerProc;
    tWindowClass.hInstance = instance;
    tWindowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tWindowClass.hbrBackground = WindowBrush();
    tWindowClass.lpszClassName = chKServerManagerClass;
    const ATOM tAtom = RegisterClassExW(&tWindowClass);
    return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

} // namespace

storage::StorageResult<storage::SecureBuffer> EncodeStoredCredential(const StoredCredentialView &tCredential)
{
    struct TField
    {
        CredentialField m_tTag;
        std::span<const std::byte> m_arValue;
    };
    std::array<TField, 2> arFields{};
    std::size_t nFieldCount = 0;
    if (tCredential.kind == StoredCredentialKind::Password)
    {
        if (tCredential.password.empty() || tCredential.password.size() > nKMaximumPasswordBytes ||
            !tCredential.private_key.empty() || !tCredential.private_key_passphrase.empty())
        {
            return storage::StorageResult<storage::SecureBuffer>::Failure(InvalidCredential(L"密码凭据字段无效。"));
        }
        arFields[nFieldCount++] = {CredentialField::Password, tCredential.password};
    }
    else if (tCredential.kind == StoredCredentialKind::PrivateKey)
    {
        if (tCredential.private_key.empty() || tCredential.private_key.size() > nKMaximumPrivateKeyBytes ||
            tCredential.private_key_passphrase.size() > nKMaximumPasswordBytes || !tCredential.password.empty())
        {
            return storage::StorageResult<storage::SecureBuffer>::Failure(InvalidCredential(L"私钥凭据字段无效。"));
        }
        arFields[nFieldCount++] = {CredentialField::PrivateKey, tCredential.private_key};
        if (!tCredential.private_key_passphrase.empty())
        {
            arFields[nFieldCount++] = {CredentialField::PrivateKeyPassphrase, tCredential.private_key_passphrase};
        }
    }
    else
    {
        return storage::StorageResult<storage::SecureBuffer>::Failure(InvalidCredential(L"不支持的凭据类型。"));
    }

    std::size_t nTotal = arKCredentialMagic.size() + sizeof(std::uint16_t) + 2U;
    for (std::size_t nIndex = 0; nIndex < nFieldCount; ++nIndex)
    {
        nTotal += 1U + sizeof(std::uint32_t) + arFields[nIndex].m_arValue.size();
    }
    if (nTotal > nKMaximumCredentialBytes)
    {
        return storage::StorageResult<storage::SecureBuffer>::Failure(InvalidCredential(L"凭据数据过大。"));
    }
    try
    {
        storage::SecureBuffer tEncoded(nTotal);
        auto tDestination = tEncoded.bytes();
        std::memcpy(tDestination.data(), arKCredentialMagic.data(), arKCredentialMagic.size());
        std::size_t nCursor = arKCredentialMagic.size();
        WriteUnsigned(tDestination, nCursor, nKCredentialVersion);
        WriteUnsigned(tDestination, nCursor, static_cast<std::uint8_t>(tCredential.kind));
        WriteUnsigned(tDestination, nCursor, static_cast<std::uint8_t>(nFieldCount));
        for (std::size_t nIndex = 0; nIndex < nFieldCount; ++nIndex)
        {
            WriteUnsigned(tDestination, nCursor, static_cast<std::uint8_t>(arFields[nIndex].m_tTag));
            WriteUnsigned(tDestination, nCursor, static_cast<std::uint32_t>(arFields[nIndex].m_arValue.size()));
            if (!arFields[nIndex].m_arValue.empty())
            {
                std::memcpy(tDestination.data() + nCursor,
                            arFields[nIndex].m_arValue.data(),
                            arFields[nIndex].m_arValue.size());
                nCursor += arFields[nIndex].m_arValue.size();
            }
        }
        return storage::StorageResult<storage::SecureBuffer>::Success(std::move(tEncoded));
    }
    catch (...)
    {
        return storage::StorageResult<storage::SecureBuffer>::Failure(
            storage::StorageStatus::Error(storage::StorageErrc::backend_error, L"无法分配锁定内存来编码凭据。"));
    }
}

storage::StorageResult<DecodedStoredCredential> DecodeStoredCredential(std::span<const std::byte> arEncoded)
{
    if (arEncoded.size() < arKCredentialMagic.size() + sizeof(std::uint16_t) + 2U ||
        arEncoded.size() > nKMaximumCredentialBytes ||
        !std::equal(arKCredentialMagic.begin(), arKCredentialMagic.end(), arEncoded.begin()))
    {
        return storage::StorageResult<DecodedStoredCredential>::Failure(CorruptCredential(L"凭据容器标头无效。"));
    }
    std::size_t nCursor = arKCredentialMagic.size();
    std::uint16_t nVersion = 0;
    std::uint8_t nKindRaw = 0;
    std::uint8_t nFieldCount = 0;
    if (!ReadUnsigned(arEncoded, nCursor, nVersion) || nVersion != nKCredentialVersion ||
        !ReadUnsigned(arEncoded, nCursor, nKindRaw) || !ReadUnsigned(arEncoded, nCursor, nFieldCount) ||
        nFieldCount == 0 || nFieldCount > 2)
    {
        return storage::StorageResult<DecodedStoredCredential>::Failure(
            CorruptCredential(L"凭据容器版本或字段数量无效。"));
    }
    if (nKindRaw != static_cast<std::uint8_t>(StoredCredentialKind::Password) &&
        nKindRaw != static_cast<std::uint8_t>(StoredCredentialKind::PrivateKey))
    {
        return storage::StorageResult<DecodedStoredCredential>::Failure(CorruptCredential(L"凭据类型无效。"));
    }

    DecodedStoredCredential tResult;
    tResult.kind = static_cast<StoredCredentialKind>(nKindRaw);
    bool bHasPassword = false;
    bool bHasPrivateKey = false;
    bool bHasPassphrase = false;
    for (std::uint8_t nIndex = 0; nIndex < nFieldCount; ++nIndex)
    {
        std::uint8_t nTagRaw = 0;
        std::uint32_t length = 0;
        if (!ReadUnsigned(arEncoded, nCursor, nTagRaw) || !ReadUnsigned(arEncoded, nCursor, length) ||
            nCursor > arEncoded.size() || arEncoded.size() - nCursor < length)
        {
            return storage::StorageResult<DecodedStoredCredential>::Failure(CorruptCredential(L"凭据字段长度无效。"));
        }
        const auto tField = arEncoded.subspan(nCursor, length);
        nCursor += length;
        storage::StorageResult<storage::SecureBuffer> tCopied = CopySecure(tField);
        if (!tCopied)
        {
            return storage::StorageResult<DecodedStoredCredential>::Failure(tCopied.status());
        }
        switch (static_cast<CredentialField>(nTagRaw))
        {
        case CredentialField::Password:
            if (bHasPassword || tField.empty() || tField.size() > nKMaximumPasswordBytes)
            {
                return storage::StorageResult<DecodedStoredCredential>::Failure(
                    CorruptCredential(L"密码字段无效或重复。"));
            }
            bHasPassword = true;
            tResult.password = std::move(tCopied).value();
            break;
        case CredentialField::PrivateKey:
            if (bHasPrivateKey || tField.empty() || tField.size() > nKMaximumPrivateKeyBytes)
            {
                return storage::StorageResult<DecodedStoredCredential>::Failure(
                    CorruptCredential(L"私钥字段无效或重复。"));
            }
            bHasPrivateKey = true;
            tResult.private_key = std::move(tCopied).value();
            break;
        case CredentialField::PrivateKeyPassphrase:
            if (bHasPassphrase || tField.size() > nKMaximumPasswordBytes)
            {
                return storage::StorageResult<DecodedStoredCredential>::Failure(
                    CorruptCredential(L"私钥口令字段无效或重复。"));
            }
            bHasPassphrase = true;
            tResult.private_key_passphrase = std::move(tCopied).value();
            break;
        default:
            return storage::StorageResult<DecodedStoredCredential>::Failure(CorruptCredential(L"凭据包含未知字段。"));
        }
    }
    if (nCursor != arEncoded.size())
    {
        return storage::StorageResult<DecodedStoredCredential>::Failure(CorruptCredential(L"凭据容器包含尾随数据。"));
    }
    const bool bValidPassword =
        tResult.kind == StoredCredentialKind::Password && bHasPassword && !bHasPrivateKey && !bHasPassphrase;
    const bool bValidPrivateKey = tResult.kind == StoredCredentialKind::PrivateKey && !bHasPassword && bHasPrivateKey;
    if (!bValidPassword && !bValidPrivateKey)
    {
        return storage::StorageResult<DecodedStoredCredential>::Failure(
            CorruptCredential(L"凭据字段与凭据类型不匹配。"));
    }
    return storage::StorageResult<DecodedStoredCredential>::Success(std::move(tResult));
}

bool ShowServerManagerDialog(HWND hOwner,
                             storage::ApplicationRepository &tRepository,
                             storage::Vault *pVault,
                             ServerProfilesChangedCallback tOnProfilesChanged)
{
    if (!hOwner || !IsWindow(hOwner))
    {
        return false;
    }
    HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hOwner, GWLP_HINSTANCE));
    if (!RegisterServerManagerClass(instance))
    {
        ::SLink::ui::ShowMessageDialog(hOwner, L"无法注册服务器管理窗口。", L"SLink", MB_OK | MB_ICONERROR);
        return false;
    }
    TServerManagerState tState;
    tState.m_pRepository = &tRepository;
    tState.m_pVault = pVault;
    tState.m_tChangedCallback = std::move(tOnProfilesChanged);
    const UINT nDpi = WindowDpi(hOwner);
    HWND hWindow = CreateWindowExW(WS_EX_DLGMODALFRAME,
                                   chKServerManagerClass,
                                   L"服务器管理",
                                   WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                                   0,
                                   0,
                                   Scale(860, nDpi),
                                   Scale(540, nDpi),
                                   hOwner,
                                   nullptr,
                                   instance,
                                   &tState);
    if (!hWindow)
    {
        ::SLink::ui::ShowMessageDialog(hOwner, L"无法创建服务器管理窗口。", L"SLink", MB_OK | MB_ICONERROR);
        return false;
    }
    CenterWindow(hWindow, hOwner);
    RunModalWindow(hWindow, hOwner);
    return tState.m_bChanged;
}

} // namespace SLink::app
