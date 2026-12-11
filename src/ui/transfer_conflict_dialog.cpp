// 文件冲突策略对话框实现，显示友好源/目标路径并返回单次或批量应用选择。
#include "ui/transfer_conflict_dialog.hpp"

#include "ui/selector_control.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <commctrl.h>
#include <string>
#include <utility>

namespace SLink::ui
{
namespace
{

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
        return {};
    }
    std::wstring sResult(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, sInput.data(), static_cast<int>(sInput.size()), sResult.data(), length);
    return sResult;
}

class CTransferConflictDialog final
{
public:
    CTransferConflictDialog(HWND hOwner,
                            const transfer::FileUri &tSource,
                            const transfer::FileUri &tTarget,
                            std::wstring sSourceDisplay,
                            std::wstring sTargetDisplay)
        : m_hOwner(detail::RootWindowForModalOwner(hOwner)),
          m_sSource(sSourceDisplay.empty() ? FromUtf8(tSource.to_string()) : std::move(sSourceDisplay)),
          m_sTarget(sTargetDisplay.empty() ? FromUtf8(tTarget.to_string()) : std::move(sTargetDisplay)),
          m_sName(FromUtf8(tSource.filename()))
    {
    }

    std::optional<TransferConflictChoice> Run()
    {
        WNDCLASSEXW tWc{sizeof(tWc)};
        tWc.lpfnWndProc = &WindowProc;
        tWc.hInstance = GetModuleHandleW(nullptr);
        tWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tWc.hbrBackground = detail::PanelThemeBrush();
        tWc.lpszClassName = chKClassName;
        const ATOM tAtom = RegisterClassExW(&tWc);
        if (tAtom == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return std::nullopt;
        }
        if (!selector::RegisterClass(GetModuleHandleW(nullptr)))
        {
            return std::nullopt;
        }

        const UINT nDpi = detail::WindowDpi(m_hOwner);
        // 冲突信息只有三行内容和一行操作项，使用紧凑尺寸，避免信息之间出现大片空白。
        MONITORINFO tMonitor{sizeof(tMonitor)};
        GetMonitorInfoW(MonitorFromWindow(m_hOwner, MONITOR_DEFAULTTONEAREST), &tMonitor);
        const int nWidth = std::min(detail::ScaleForDpi(620, nDpi), int(tMonitor.rcWork.right - tMonitor.rcWork.left));
        const int nHeight = std::min(detail::ScaleForDpi(360, nDpi), int(tMonitor.rcWork.bottom - tMonitor.rcWork.top));
        RECT tOwnerRect{};
        GetWindowRect(m_hOwner, &tOwnerRect);
        const int nX = std::clamp(int(tOwnerRect.left + (tOwnerRect.right - tOwnerRect.left - nWidth) / 2),
                                  int(tMonitor.rcWork.left),
                                  int(tMonitor.rcWork.right) - nWidth);
        const int nY = std::clamp(int(tOwnerRect.top + (tOwnerRect.bottom - tOwnerRect.top - nHeight) / 2),
                                  int(tMonitor.rcWork.top),
                                  int(tMonitor.rcWork.bottom) - nHeight);
        m_hWindow = CreateWindowExW(WS_EX_DLGMODALFRAME,
                                    chKClassName,
                                    L"文件已存在",
                                    WS_POPUP | WS_CAPTION | WS_SYSMENU,
                                    nX,
                                    nY,
                                    nWidth,
                                    nHeight,
                                    m_hOwner,
                                    nullptr,
                                    GetModuleHandleW(nullptr),
                                    this);
        if (!m_hWindow)
        {
            return std::nullopt;
        }

        detail::ApplyPopupWindowTheme(m_hWindow);
        const bool bOwnerEnabled = m_hOwner && IsWindowEnabled(m_hOwner);
        if (bOwnerEnabled)
        {
            EnableWindow(m_hOwner, FALSE);
        }
        ShowWindow(m_hWindow, SW_SHOW);
        UpdateWindow(m_hWindow);

        MSG tMessage{};
        while (!m_bDone)
        {
            const int nRead = GetMessageW(&tMessage, nullptr, 0, 0);
            if (nRead <= 0)
            {
                if (nRead == 0)
                {
                    PostQuitMessage(static_cast<int>(tMessage.wParam));
                }
                break;
            }
            if (!IsDialogMessageW(m_hWindow, &tMessage))
            {
                TranslateMessage(&tMessage);
                DispatchMessageW(&tMessage);
            }
        }
        if (m_hWindow)
        {
            DestroyWindow(m_hWindow);
        }
        if (bOwnerEnabled)
        {
            EnableWindow(m_hOwner, TRUE);
            detail::ActivateModalOwner(m_hOwner);
        }
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        return m_bAccepted ? std::optional<TransferConflictChoice>(m_tChoice) : std::nullopt;
    }

private:
    static constexpr wchar_t chKClassName[] = L"SLink.TransferConflict";
    // IDOK and IDCANCEL are 1 and 2. Keep every child control outside that
    // range so a combo/checkbox notification cannot be mistaken for a dialog
    // action (and so Cancel is not painted as a checkbox).
    static constexpr int nKPolicyId = 1001;
    static constexpr int nKApplyAllId = 1002;
    static constexpr int nKVerifyId = 1003;

    static LRESULT CALLBACK WindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        auto *pSelf = reinterpret_cast<CTransferConflictDialog *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            const auto *pCreate = reinterpret_cast<CREATESTRUCTW *>(nLparam);
            pSelf = static_cast<CTransferConflictDialog *>(pCreate->lpCreateParams);
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
            pSelf->m_hWindow = hWindow;
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }

        switch (nMessage)
        {
        case WM_ERASEBKGND:
        {
            RECT tClient{};
            GetClientRect(hWindow, &tClient);
            FillRect(reinterpret_cast<HDC>(nWparam), &tClient, detail::PanelThemeBrush());
            return 1;
        }
        case WM_PAINT:
        case WM_PRINTCLIENT:
        {
            PAINTSTRUCT tPaint{};
            const auto tDc = nMessage == WM_PAINT ? BeginPaint(hWindow, &tPaint) : reinterpret_cast<HDC>(nWparam);
            RECT tClient{};
            GetClientRect(hWindow, &tClient);
            FillRect(tDc, &tClient, detail::PanelThemeBrush());
            if (nMessage == WM_PAINT)
            {
                EndPaint(hWindow, &tPaint);
            }
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(nWparam) != WA_INACTIVE)
            {
                detail::RaiseOwnedWindowGroup(hWindow);
            }
            return 0;
        case WM_CREATE:
            pSelf->CreateControls();
            return 0;
        case WM_SIZE:
            pSelf->Layout();
            return 0;
        case WM_DPICHANGED:
        {
            const auto *pBounds = reinterpret_cast<RECT *>(nLparam);
            SetWindowPos(hWindow,
                         nullptr,
                         pBounds->left,
                         pBounds->top,
                         pBounds->right - pBounds->left,
                         pBounds->bottom - pBounds->top,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            pSelf->RefreshFont(HIWORD(nWparam));
            pSelf->Layout();
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(nWparam) == nKApplyAllId || LOWORD(nWparam) == nKVerifyId)
            {
                if (HIWORD(nWparam) != BN_CLICKED)
                {
                    return 0;
                }
                const HWND hCheckbox = LOWORD(nWparam) == nKApplyAllId ? pSelf->m_hApplyAll : pSelf->m_hVerify;
                detail::SetSelfDrawnCheckboxChecked(hCheckbox, !detail::SelfDrawnCheckboxChecked(hCheckbox));
                return 0;
            }
            if (LOWORD(nWparam) == IDOK)
            {
                pSelf->Accept();
                return 0;
            }
            if (LOWORD(nWparam) == IDCANCEL)
            {
                pSelf->Cancel();
                return 0;
            }
            break;
        case WM_DRAWITEM:
        {
            const auto *pDraw = reinterpret_cast<const DRAWITEMSTRUCT *>(nLparam);
            if (pDraw &&
                (detail::DrawSelfDrawnComboItem(*pDraw) ||
                 detail::DrawSelfDrawnButton(
                     *pDraw, pDraw->CtlID == IDOK, pDraw->CtlID == nKApplyAllId || pDraw->CtlID == nKVerifyId)))
            {
                return TRUE;
            }
            break;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORLISTBOX:
        {
            const HDC hDc = reinterpret_cast<HDC>(nWparam);
            const bool bLabel =
                std::ranges::find(pSelf->m_hLabels, reinterpret_cast<HWND>(nLparam)) != pSelf->m_hLabels.end();
            SetTextColor(hDc, bLabel ? theme::kMutedTextColor : detail::kTextColor);
            SetBkColor(hDc, detail::kPanelColor);
            return reinterpret_cast<LRESULT>(detail::PanelThemeBrush());
        }
        case WM_CLOSE:
            pSelf->Cancel();
            return 0;
        case WM_DESTROY:
            pSelf->m_bDone = true;
            pSelf->m_hWindow = nullptr;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    HWND MakeStatic(const wchar_t *pText, int nX, int nY, int nWidth, int nHeight)
    {
        return CreateWindowExW(0,
                               L"STATIC",
                               pText,
                               WS_CHILD | WS_VISIBLE | SS_LEFT,
                               nX,
                               nY,
                               nWidth,
                               nHeight,
                               m_hWindow,
                               nullptr,
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    HWND MakePathStatic(const wchar_t *pText, int nX, int nY, int nWidth, int nHeight)
    {
        return CreateWindowExW(0,
                               L"EDIT",
                               pText,
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_READONLY | ES_AUTOHSCROLL,
                               nX,
                               nY,
                               nWidth,
                               nHeight,
                               m_hWindow,
                               nullptr,
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    void CreateControls()
    {
        const UINT nDpi = detail::WindowDpi(m_hWindow);
        m_nLayoutDpi = nDpi;
        const auto tS = [nDpi](int nValue)
        {
            return detail::ScaleForDpi(nValue, nDpi);
        };
        // 系统标题已说明冲突，不再重复一条说明 tag；路径保留全文，可选择和横向回看。
        m_hLabels[0] = MakeStatic(L"名称", 0, 0, 0, 0);
        m_hLabels[1] = MakeStatic(L"目标", 0, 0, 0, 0);
        m_hLabels[2] = MakeStatic(L"来源", 0, 0, 0, 0);
        m_hLabels[3] = MakeStatic(L"处理方式", 0, 0, 0, 0);
        m_hNameControl = MakePathStatic(m_sName.c_str(), 0, 0, 0, 0);
        m_tTargetControl = MakePathStatic(m_sTarget.c_str(), 0, 0, 0, 0);
        m_tSourceControl = MakePathStatic(m_sSource.c_str(), 0, 0, 0, 0);
        m_hPolicy = CreateWindowExW(0,
                                    selector::kClassName,
                                    L"",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                    tS(92),
                                    tS(148),
                                    tS(210),
                                    tS(28),
                                    m_hWindow,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKPolicyId)),
                                    GetModuleHandleW(nullptr),
                                    nullptr);
        for (const wchar_t *pText : {L"覆盖", L"跳过", L"重命名"})
        {
            SendMessageW(m_hPolicy, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pText));
        }
        SendMessageW(m_hPolicy, CB_SETCURSEL, 0, 0);
        m_hApplyAll = MakeButton(L"应用到全部", nKApplyAllId, 24, 198, 124, 30);
        m_hVerify = MakeButton(L"SHA-256 校验", nKVerifyId, 164, 198, 140, 30);
        // 主操作按钮靠右对齐，并与上方内容保持适度分隔。
        MakeButton(L"确定", IDOK, 362, 238, 90, 34);
        MakeButton(L"取消", IDCANCEL, 464, 238, 90, 34);
        m_hFont = detail::CreateUiFont(nDpi, 10);
        EnumChildWindows(
            m_hWindow,
            [](HWND hChild, LPARAM nValue) -> BOOL
            {
                detail::ApplySelfDrawnTheme(hChild);
                detail::SetControlFont(hChild, reinterpret_cast<HFONT>(nValue));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(m_hFont));
        Layout();
    }

    void RefreshFont(UINT nDpi)
    {
        const auto tReplacement = detail::CreateUiFont(nDpi, 10);
        if (!tReplacement)
        {
            return;
        }
        EnumChildWindows(
            m_hWindow,
            [](HWND hChild, LPARAM nFont) -> BOOL
            {
                detail::SetControlFont(hChild, reinterpret_cast<HFONT>(nFont));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(tReplacement));
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        m_hFont = tReplacement;
        m_nLayoutDpi = nDpi;
    }

    void Layout()
    {
        if (!m_hPolicy)
        {
            return;
        }
        const auto s = [this](int nValue)
        {
            return detail::ScaleForDpi(nValue, m_nLayoutDpi ? m_nLayoutDpi : detail::WindowDpi(m_hWindow));
        };
        RECT tRc{};
        GetClientRect(m_hWindow, &tRc);
        const int pad = s(24), content_left = s(92);
        const int nContentWidth = std::max(1, int(tRc.right) - content_left - pad);
        for (std::size_t nIndex = 0; nIndex < 3; ++nIndex)
        {
            const int nTop = s(20 + int(nIndex) * 40);
            MoveWindow(m_hLabels[nIndex], pad, nTop, s(60), s(28), TRUE);
        }
        MoveWindow(m_hNameControl, content_left, s(24), nContentWidth, s(26), TRUE);
        MoveWindow(m_tTargetControl, content_left, s(64), nContentWidth, s(26), TRUE);
        MoveWindow(m_tSourceControl, content_left, s(104), nContentWidth, s(26), TRUE);
        MoveWindow(m_hLabels[3], pad, s(152), s(68), s(28), TRUE);
        MoveWindow(m_hPolicy, content_left, s(148), std::min(s(210), nContentWidth), s(36), TRUE);
        const int nCheckboxWidth = std::max(1, (int(tRc.right) - pad * 2 - s(16)) / 2);
        MoveWindow(m_hApplyAll, pad, s(198), std::min(s(124), nCheckboxWidth), s(30), TRUE);
        MoveWindow(m_hVerify,
                   pad + std::min(s(124), nCheckboxWidth) + s(16),
                   s(198),
                   std::min(s(150), nCheckboxWidth),
                   s(30),
                   TRUE);
        const int nButtonWidth = std::min(s(88), std::max(1, (int(tRc.right) - pad * 2 - s(8)) / 2));
        const int nFooter = tRc.bottom - pad - s(36);
        MoveWindow(
            GetDlgItem(m_hWindow, IDOK), tRc.right - pad - nButtonWidth * 2 - s(8), nFooter, nButtonWidth, s(36), TRUE);
        MoveWindow(GetDlgItem(m_hWindow, IDCANCEL), tRc.right - pad - nButtonWidth, nFooter, nButtonWidth, s(36), TRUE);
        InvalidateRect(m_hWindow, nullptr, FALSE);
    }

    HWND MakeButton(const wchar_t *pText, int nId, int nX, int nY, int nWidth, int nHeight) const
    {
        const UINT nDpi = detail::WindowDpi(m_hWindow);
        const auto tS = [nDpi](int nValue)
        {
            return detail::ScaleForDpi(nValue, nDpi);
        };
        return CreateWindowExW(0,
                               L"BUTTON",
                               pText,
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                               tS(nX),
                               tS(nY),
                               tS(nWidth),
                               tS(nHeight),
                               m_hWindow,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                               GetModuleHandleW(nullptr),
                               nullptr);
    }

    void Accept()
    {
        const LRESULT nSelected = SendMessageW(m_hPolicy, CB_GETCURSEL, 0, 0);
        m_tChoice.policy = nSelected == 1   ? transfer::ConflictPolicy::Skip
                           : nSelected == 2 ? transfer::ConflictPolicy::AutoRename
                                            : transfer::ConflictPolicy::Overwrite;
        m_tChoice.apply_all = detail::SelfDrawnCheckboxChecked(m_hApplyAll);
        m_tChoice.verify_sha256 = detail::SelfDrawnCheckboxChecked(m_hVerify);
        m_bAccepted = true;
        detail::PrepareModalWindowClose(m_hWindow);
        DestroyWindow(m_hWindow);
    }

    void Cancel()
    {
        m_bAccepted = false;
        detail::PrepareModalWindowClose(m_hWindow);
        DestroyWindow(m_hWindow);
    }

    HWND m_hOwner{};
    HWND m_hWindow{};
    HWND m_hPolicy{};
    HWND m_hApplyAll{};
    HWND m_hVerify{};
    std::array<HWND, 4> m_hLabels{};
    HWND m_hNameControl{}, m_tTargetControl{}, m_tSourceControl{};
    HFONT m_hFont{};
    UINT m_nLayoutDpi{};
    std::wstring m_sSource;
    std::wstring m_sTarget;
    std::wstring m_sName;
    TransferConflictChoice m_tChoice;
    bool m_bAccepted{};
    bool m_bDone{};
};

} // namespace

std::optional<TransferConflictChoice> ShowTransferConflictDialog(const HWND hOwner,
                                                                 const transfer::FileUri &tSource,
                                                                 const transfer::FileUri &tTarget,
                                                                 std::wstring sSourceDisplay,
                                                                 std::wstring sTargetDisplay)
{
    return CTransferConflictDialog(hOwner, tSource, tTarget, std::move(sSourceDisplay), std::move(sTargetDisplay))
        .Run();
}

} // namespace SLink::ui
