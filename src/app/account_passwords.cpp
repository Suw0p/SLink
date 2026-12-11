// 账户密码的按需查看与受保护的剪贴板复制。窗口列表只缓存服务器元数据，
// 显示中的密码放在 SecureBuffer，永不进入表格 Provider、窗口标题、日志或 UiSurface 文本。
#include "app/account_passwords.hpp"
#include "app/server_manager_dialog.hpp"
#include "storage/crash_reporter.h"
#include "ui/retained_ui.hpp"
#include "ui/table_control.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>
#include <windowsx.h>

namespace SLink::app
{
namespace
{
using storage::StorageErrc;
using storage::StorageStatus;
template <typename T> using Result = storage::StorageResult<T>;

StorageStatus PasswordError(StorageErrc tCode, const wchar_t *pMessage)
{
    return StorageStatus::Error(tCode, pMessage);
}
bool HasPassword(const storage::ServerProfile &tProfile)
{
    return tProfile.credential_ref && (tProfile.authentication == storage::AuthenticationKind::Password ||
                                       tProfile.authentication == storage::AuthenticationKind::KeyboardInteractive);
}
std::wstring Wide(std::string_view sText)
{
    if (sText.empty())
    {
        return {};
    }
    const auto tCount =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0);
    if (!tCount)
    {
        return L"（无效文本）";
    }
    std::wstring sValue(tCount, L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), sValue.data(), tCount);
    return sValue;
}
Result<storage::SecureBuffer> WidePassword(std::span<const std::byte> arBytes)
{
    const auto *pData = reinterpret_cast<const char *>(arBytes.data());
    const int nCount =
        arBytes.empty()
            ? 0
            : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, pData, static_cast<int>(arBytes.size()), nullptr, 0);
    if (!arBytes.empty() && !nCount)
    {
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::corrupt_data, L"密码文本编码无效，未显示或复制。"));
    }
    storage::SecureBuffer tValue((static_cast<std::size_t>(nCount) + 1) * sizeof(wchar_t));
    if (nCount)
    {
        MultiByteToWideChar(CP_UTF8,
                            MB_ERR_INVALID_CHARS,
                            pData,
                            static_cast<int>(arBytes.size()),
                            reinterpret_cast<wchar_t *>(tValue.bytes().data()),
                            nCount);
    }
    return Result<storage::SecureBuffer>::Success(std::move(tValue));
}
// 可注入的剪贴板边界用于隐藏测试；测试不会打开或改写用户的真实剪贴板。
struct TClipboardApi
{
    std::function<UINT(const wchar_t *)> m_nRegisterFormat = RegisterClipboardFormatW;
    std::function<BOOL(HWND)> m_hOpen = OpenClipboard;
    std::function<BOOL()> m_bEmpty = EmptyClipboard;
    std::function<HANDLE(UINT, HANDLE)> m_hSet = SetClipboardData;
    std::function<BOOL()> m_bClose = CloseClipboard;
    std::function<DWORD()> m_nSequence = GetClipboardSequenceNumber;
    std::function<HWND()> m_hOwner = GetClipboardOwner;
};
struct TClipboardLease
{
    HWND m_hOwner{};
    DWORD m_nSequence{};
    ULONGLONG m_tExpires{};
    void Clear(const TClipboardApi &tApi, ULONGLONG tNow, bool bForce = false)
    {
        if (!m_hOwner || (!bForce && tNow < m_tExpires))
        {
            return;
        }
        if (tApi.m_nSequence() != m_nSequence || tApi.m_hOwner() != m_hOwner)
        {
            m_hOwner = nullptr;
            return;
        }
        if (!tApi.m_hOpen(m_hOwner))
        {
            return; // 被占用时下一次定时器重试。
        }
        bool bDone = true;
        if (tApi.m_nSequence() == m_nSequence && tApi.m_hOwner() == m_hOwner)
        {
            bDone = tApi.m_bEmpty() != FALSE;
        }
        tApi.m_bClose();
        if (bDone)
        {
            m_hOwner = nullptr;
        }
    }
};
StorageStatus CopyPasswordProtected(HWND hOwner,
                                    std::span<const std::byte> arPassword,
                                    const TClipboardApi &tApi,
                                    TClipboardLease &tLease)
{
    storage::SensitiveOperationScope tSensitive;
    if (std::ranges::find(arPassword, std::byte{}) != arPassword.end())
    {
        return PasswordError(StorageErrc::unsupported, L"密码包含空字符，无法作为剪贴板文本复制。");
    }
    auto tWide = WidePassword(arPassword);
    if (!tWide)
    {
        return tWide.status();
    }
    const auto tSize = tWide.value().size();
    const auto tMemory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, tSize);
    if (!tMemory)
    {
        return PasswordError(StorageErrc::io_error, L"无法分配剪贴板内存。");
    }
    auto *pTarget = GlobalLock(tMemory);
    if (!pTarget)
    {
        GlobalFree(tMemory);
        return PasswordError(StorageErrc::io_error, L"无法访问剪贴板内存。");
    }
    std::memcpy(pTarget, tWide.value().bytes().data(), tSize);
    GlobalUnlock(tMemory);
    const auto tDiscard = [&]
    {
        if (auto *pData = GlobalLock(tMemory))
        {
            SecureZeroMemory(pData, tSize);
            GlobalUnlock(tMemory);
        }
        GlobalFree(tMemory);
    };
    const std::array arNames{
        L"CanIncludeInClipboardHistory", L"CanUploadToCloudClipboard", L"ExcludeClipboardContentFromMonitorProcessing"};
    std::array<UINT, 3> arFormats{};
    std::array<HGLOBAL, 3> arFlags{};
    struct TFlagsGuard
    {
        std::array<HGLOBAL, 3> &m_arFlags;
        ~TFlagsGuard()
        {
            for (auto tFlag : m_arFlags)
            {
                if (tFlag)
                {
                    GlobalFree(tFlag);
                }
            }
        }
    } tFlagGuard{arFlags};
    for (std::size_t nI = 0; nI < arFlags.size(); ++nI)
    {
        arFormats[nI] = tApi.m_nRegisterFormat(arNames[nI]);
        arFlags[nI] = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
        if (!arFormats[nI] || !arFlags[nI])
        {
            tDiscard();
            return PasswordError(StorageErrc::io_error, L"无法设置剪贴板隐私保护，密码未复制。");
        }
    }
    if (!tApi.m_hOpen(hOwner))
    {
        tDiscard();
        return PasswordError(StorageErrc::io_error, L"剪贴板正在使用，请重试。");
    }
    bool bCopied = tApi.m_bEmpty() != FALSE;
    // 必须先成功放入全部隐私标记，再发布密码；任何失败均不降级为普通复制。
    for (std::size_t nI = 0; nI < arFlags.size() && bCopied; ++nI)
    {
        bCopied = tApi.m_hSet(arFormats[nI], arFlags[nI]) != nullptr;
        if (bCopied)
        {
            arFlags[nI] = nullptr; // 系统取得所有权。
        }
    }
    if (bCopied)
    {
        bCopied = tApi.m_hSet(CF_UNICODETEXT, tMemory) != nullptr;
    }
    if (!bCopied)
    {
        tApi.m_bEmpty();
    }
    tApi.m_bClose();
    if (bCopied)
    {
        tLease = tApi.m_hOwner() == hOwner ? TClipboardLease{hOwner, tApi.m_nSequence(), GetTickCount64() + 30000}
                                           : TClipboardLease{};
    }
    if (!bCopied)
    {
        tDiscard();
        return PasswordError(StorageErrc::io_error, L"无法复制密码。");
    }
    return StorageStatus::Ok(); // 成功后由系统持有剪贴板数据，不再由 SLink 释放。
}

// 消息窗口没有可见界面，独立于模态账户窗口存活；关闭账户窗口后仍能按时清理。
class CPasswordClipboardGuardian
{
public:
    TClipboardApi m_tApi;
    TClipboardLease m_tLease;
    HWND m_hWindow{};
    ~CPasswordClipboardGuardian()
    {
        m_tLease.Clear(m_tApi, 0, true);
        if (m_hWindow)
        {
            DestroyWindow(m_hWindow);
        }
    }
    bool EnsureWindow()
    {
        if (m_hWindow)
        {
            return SetTimer(m_hWindow, 1, 1000, nullptr) != 0;
        }
        WNDCLASSW tCls{};
        tCls.hInstance = GetModuleHandleW(nullptr);
        tCls.lpfnWndProc = Proc;
        tCls.lpszClassName = L"SLink.PasswordClipboard";
        if (!RegisterClassW(&tCls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
        m_hWindow =
            CreateWindowExW(0, tCls.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, tCls.hInstance, this);
        if (!m_hWindow)
        {
            return false;
        }
        if (SetTimer(m_hWindow, 1, 1000, nullptr))
        {
            return true;
        }
        DestroyWindow(m_hWindow);
        m_hWindow = nullptr;
        return false;
    }
    static LRESULT CALLBACK Proc(HWND hHwnd, UINT nMsg, WPARAM nWp, LPARAM nLp)
    {
        auto *pSelf = reinterpret_cast<CPasswordClipboardGuardian *>(GetWindowLongPtrW(hHwnd, GWLP_USERDATA));
        if (nMsg == WM_NCCREATE)
        {
            pSelf = static_cast<CPasswordClipboardGuardian *>(reinterpret_cast<CREATESTRUCTW *>(nLp)->lpCreateParams);
            SetWindowLongPtrW(hHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
        }
        if (nMsg == WM_TIMER && pSelf)
        {
            pSelf->m_tLease.Clear(pSelf->m_tApi, GetTickCount64());
            if (!pSelf->m_tLease.m_hOwner)
            {
                KillTimer(hHwnd, 1);
            }
            return 0;
        }
        if (nMsg == WM_NCDESTROY)
        {
            KillTimer(hHwnd, 1);
            SetWindowLongPtrW(hHwnd, GWLP_USERDATA, 0);
        }
        return DefWindowProcW(hHwnd, nMsg, nWp, nLp);
    }
};
StorageStatus CopyPassword(HWND, std::span<const std::byte> arPassword)
{
    static CPasswordClipboardGuardian tGuardian;
    if (!tGuardian.EnsureWindow())
    {
        return PasswordError(StorageErrc::io_error, L"无法启动密码剪贴板保护，未复制。");
    }
    return CopyPasswordProtected(tGuardian.m_hWindow, arPassword, tGuardian.m_tApi, tGuardian.m_tLease);
}
} // namespace

Result<storage::SecureBuffer>
ReadAccountPassword(storage::ApplicationRepository &tRepository, storage::Vault &tVault, const std::string &sServerId)
{
    auto tFound = tRepository.FindServerProfile(sServerId);
    if (!tFound)
    {
        return Result<storage::SecureBuffer>::Failure(tFound.status());
    }
    if (!tFound.value())
    {
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::not_found, L"服务器配置已不存在，请重新打开账户列表。"));
    }
    const auto &tProfile = *tFound.value();
    if (!HasPassword(tProfile))
    {
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::not_found, L"此账户没有已保存的登录密码。"));
    }
    if (!tVault.is_unlocked())
    {
        return Result<storage::SecureBuffer>::Failure(PasswordError(StorageErrc::locked, L"密码库尚未解锁。"));
    }
    auto tEncoded = tVault.Get(*tProfile.credential_ref);
    if (!tEncoded)
    {
        return Result<storage::SecureBuffer>::Failure(tEncoded.status());
    }
    auto tDecoded = DecodeStoredCredential(tEncoded.value().bytes());
    tEncoded.value().clear();
    if (!tDecoded)
    {
        return Result<storage::SecureBuffer>::Failure(tDecoded.status());
    }
    if (tDecoded.value().kind != StoredCredentialKind::Password)
    {
        return Result<storage::SecureBuffer>::Failure(
            PasswordError(StorageErrc::corrupt_data, L"凭据类型与账户认证方式不匹配。"));
    }
    const auto tBytes = tDecoded.value().password.bytes();
    if (!tBytes.empty() && !MultiByteToWideChar(CP_UTF8,
                                                MB_ERR_INVALID_CHARS,
                                                reinterpret_cast<const char *>(tBytes.data()),
                                                static_cast<int>(tBytes.size()),
                                                nullptr,
                                                0))
    {
        return Result<storage::SecureBuffer>::Failure(PasswordError(StorageErrc::corrupt_data, L"密码文本编码无效。"));
    }
    return Result<storage::SecureBuffer>::Success(std::move(tDecoded.value().password));
}

namespace
{
constexpr int nKAccountList = 6300, tKReveal = 6301, tKCopy = 6302;

struct TAccountPasswordDialog
{
    storage::SensitiveOperationScope m_tSensitive;
    HWND m_hOwner{}, m_tWindow{}, m_tList{};
    storage::ApplicationRepository &m_tRepository;
    storage::Vault &m_tVault;
    std::vector<storage::ServerProfile> m_arProfiles;
    ui::detail::UiSurface m_tSurface, m_tRevealSurface;
    HFONT m_hFont{};
    UINT m_nDpi{};
    storage::SecureBuffer m_tShown;
    bool m_bRevealed{};
    RECT m_tPasswordBounds{};
    int m_nColumnsWidth{};
    std::wstring m_sStatus;
    std::function<StorageStatus(std::span<const std::byte>)> m_arCopySink;

    TAccountPasswordDialog(HWND hParent, storage::ApplicationRepository &tRepo, storage::Vault &tSecrets)
        : m_hOwner(ui::detail::RootWindowForModalOwner(hParent)), m_tRepository(tRepo), m_tVault(tSecrets)
    {
        m_arCopySink = [this](auto tBytes)
        {
            return CopyPassword(m_tWindow, tBytes);
        };
    }
    ~TAccountPasswordDialog()
    {
        if (m_tWindow)
        {
            DestroyWindow(m_tWindow);
        }
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
    }
    int Scale(int nN) const
    {
        return ui::detail::ScaleForDpi(nN, m_nDpi ? m_nDpi : 96);
    }
    const storage::ServerProfile *Selected() const
    {
        const int nRow = ui::table::SelectedRow(m_tList);
        return nRow >= 0 && static_cast<std::size_t>(nRow) < m_arProfiles.size() ? &m_arProfiles[nRow] : nullptr;
    }
    void Hide()
    {
        const bool bWasRevealed = m_bRevealed;
        m_tShown = {}; // SecureBuffer::clear 只清零；移动空缓冲还会解锁并释放这段临时内存。
        m_bRevealed = false;
        if (m_tWindow)
        {
            SetWindowTextW(GetDlgItem(m_tWindow, tKReveal), L"显示密码");
            Layout();
            if (bWasRevealed)
            {
                RedrawWindow(
                    m_tWindow, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN | RDW_NOERASE);
            }
        }
    }
    void Reveal()
    {
        if (m_bRevealed)
        {
            Hide();
            return;
        }
        const auto *pProfile = Selected();
        if (!pProfile)
        {
            return;
        }
        auto tPassword = ReadAccountPassword(m_tRepository, m_tVault, pProfile->id);
        if (!tPassword)
        {
            m_sStatus = tPassword.status().message;
            Layout();
            return;
        }
        auto tText = WidePassword(tPassword.value().bytes());
        tPassword.value().clear();
        if (!tText)
        {
            m_sStatus = tText.status().message;
            Layout();
            return;
        }
        m_tShown = std::move(tText).value();
        m_bRevealed = true;
        m_sStatus.clear();
        SetWindowTextW(GetDlgItem(m_tWindow, tKReveal), L"隐藏密码");
        Layout();
    }
    void Copy()
    {
        const auto *pProfile = Selected();
        if (!pProfile)
        {
            return;
        }
        auto tPassword = ReadAccountPassword(m_tRepository, m_tVault, pProfile->id);
        if (!tPassword)
        {
            m_sStatus = tPassword.status().message;
        }
        else
        {
            const auto tCopied = m_arCopySink(tPassword.value().bytes());
            tPassword.value().clear();
            m_sStatus = tCopied ? L"已复制 · 30 秒后清理，不影响随后复制的内容" : tCopied.message;
        }
        Layout();
    }
    void CloseWindow()
    {
        ui::detail::PrepareModalWindowClose(m_tWindow);
        DestroyWindow(m_tWindow);
    }
    void RequestClose()
    {
        Hide();
        CloseWindow();
    }
    bool Fonts(UINT nNextDpi)
    {
        const auto tNext = ui::detail::CreateUiFont(nNextDpi, 10);
        if (!tNext)
        {
            return false;
        }
        m_nDpi = nNextDpi;
        m_nColumnsWidth = 0; // 字体/DPI 变化后由 Layout 按可用宽度重新分配。
        SendMessageW(m_tList, WM_SETFONT, reinterpret_cast<WPARAM>(tNext), FALSE);
        for (int nId : {tKReveal, tKCopy, IDCANCEL})
        {
            SendMessageW(GetDlgItem(m_tWindow, nId), WM_SETFONT, reinterpret_cast<WPARAM>(tNext), FALSE);
        }
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        m_hFont = tNext;
        return true;
    }
    void Layout()
    {
        if (!m_tWindow || !m_nDpi)
        {
            return;
        }
        RECT rc{};
        GetClientRect(m_tWindow, &rc);
        const int width = rc.right, height = rc.bottom, pad = Scale(24);
        // 为密码栏、说明及操作区预留固定高度；屏幕工作区较小时优先压缩列表。
        const int nListBottom = std::max(Scale(58), height - Scale(180));
        const int nListWidth = std::max(1, width - pad * 2);
        const int nListHeight = std::max(1, nListBottom - Scale(56));
        MoveWindow(m_tList, pad, Scale(56), nListWidth, nListHeight, TRUE);
        ui::detail::SetRoundedControlRegion(m_tList, nListWidth, nListHeight, Scale(12));
        if (m_nColumnsWidth != nListWidth)
        {
            m_nColumnsWidth = nListWidth;
            const int usable = std::max(Scale(160), nListWidth - Scale(14));
            const int name = usable * 25 / 100, host = usable * 31 / 100;
            const int nUser = usable * 22 / 100;
            ui::table::SetColumnWidths(m_tList, std::array{name, host, nUser, usable - name - host - nUser});
        }
        m_tPasswordBounds = {
            pad + Scale(14), nListBottom + Scale(44), width - pad - Scale(48), nListBottom + Scale(88)};
        MoveWindow(GetDlgItem(m_tWindow, tKReveal),
                   width - pad - Scale(36),
                   nListBottom + Scale(48),
                   Scale(36),
                   Scale(36),
                   TRUE);
        const int nFooter = height - Scale(48);
        MoveWindow(GetDlgItem(m_tWindow, tKCopy), width - pad - Scale(200), nFooter, Scale(112), Scale(34), TRUE);
        MoveWindow(GetDlgItem(m_tWindow, IDCANCEL), width - pad - Scale(80), nFooter, Scale(80), Scale(34), TRUE);
        const auto *pSelected = Selected();
        const bool bHas = pSelected && HasPassword(*pSelected);
        EnableWindow(GetDlgItem(m_tWindow, tKReveal), bHas);
        EnableWindow(GetDlgItem(m_tWindow, tKCopy), bHas);
        m_tSurface.ClearElements();
        const auto tRect = [](int nL, int nT, int nR, int nB)
        {
            return ui::detail::UiRect(float(nL), float(nT), float(nR), float(nB));
        };
        m_tSurface.Add({.role = ui::detail::UiRole::card, .bounds = tRect(0, 0, width, height)});
        m_tSurface.Add({.role = ui::detail::UiRole::section_heading,
                        .bounds = tRect(pad, Scale(8), width - Scale(50), Scale(43)),
                        .text = L"账户密码"});
        m_tSurface.Add({.id = IDCANCEL,
                        .role = ui::detail::UiRole::tab_close,
                        .bounds = tRect(width - Scale(42), Scale(8), width - Scale(10), Scale(40)),
                        .icon = ui::detail::UiIcon::close});
        m_tSurface.Add({.role = ui::detail::UiRole::label,
                        .bounds = tRect(pad, nListBottom + Scale(12), width - pad, nListBottom + Scale(36)),
                        .text = L"登录密码"});
        m_tSurface.Add({.role = ui::detail::UiRole::input_field,
                        .bounds = tRect(pad, nListBottom + Scale(44), width - pad, nListBottom + Scale(88)),
                        .outlined = true});
        if (!m_bRevealed)
        {
            std::wstring sLabel = !pSelected ? L"选择一个账户"
                                  : bHas     ? L"••••••••"
                                  : pSelected->authentication == storage::AuthenticationKind::PrivateKey ? L"私钥认证"
                                  : pSelected->authentication == storage::AuthenticationKind::OpenSshAgent
                                      ? L"OpenSSH Agent"
                                      : L"未保存密码";
            m_tSurface.Add(
                {.role = ui::detail::UiRole::muted,
                 .bounds = tRect(
                     m_tPasswordBounds.left, m_tPasswordBounds.top, m_tPasswordBounds.right, m_tPasswordBounds.bottom),
                 .text = std::move(sLabel)});
        }
        m_tSurface.Add({.role = ui::detail::UiRole::muted,
                        .bounds = tRect(pad, nListBottom + Scale(96), width - pad, nFooter - Scale(8)),
                        .text = m_sStatus.empty()
                                    ? (m_arProfiles.empty() ? L"暂无已保存的服务器账户"
                                                            : L"离开窗口自动隐藏 · 复制内容约 30 秒后清理")
                                    : m_sStatus});
        m_tRevealSurface.ClearElements();
        m_tRevealSurface.Add({.role = ui::detail::UiRole::icon_button,
                              .bounds = tRect(0, 0, Scale(36), Scale(36)),
                              .icon = m_bRevealed ? ui::detail::UiIcon::eye_off : ui::detail::UiIcon::eye,
                              .selected = m_bRevealed,
                              .enabled = bHas});
        InvalidateRect(m_tWindow, nullptr, FALSE);
        InvalidateRect(GetDlgItem(m_tWindow, tKReveal), nullptr, FALSE);
    }
    void Paint(HDC hDc, RECT tRc)
    {
        m_tSurface.PaintTo(hDc, tRc, ui::detail::UiColor(ui::theme::kPanelColor));
        if (m_bRevealed && !m_tShown.empty())
        {
            const auto tPrevious = SelectObject(hDc, m_hFont);
            SetBkMode(hDc, TRANSPARENT);
            SetTextColor(hDc, ui::theme::kTextColor);
            auto tBounds = m_tPasswordBounds;
            DrawTextW(hDc,
                      reinterpret_cast<const wchar_t *>(m_tShown.bytes().data()),
                      static_cast<int>(m_tShown.size() / sizeof(wchar_t) - 1),
                      &tBounds,
                      DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(hDc, tPrevious);
        }
    }
    bool Create(HINSTANCE instance)
    {
        auto tRows = m_tRepository.ListServerProfiles();
        if (!tRows)
        {
            m_sStatus = tRows.status().message;
            return false;
        }
        m_arProfiles = std::move(tRows).value();
        std::ranges::sort(m_arProfiles,
                          [](const auto &tA, const auto &tB)
                          {
                              return tA.name < tB.name || (tA.name == tB.name && tA.id < tB.id);
                          });
        WNDCLASSW tCls{};
        tCls.lpfnWndProc = Proc;
        tCls.hInstance = instance;
        tCls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tCls.lpszClassName = L"SLink.AccountPasswords";
        if (!RegisterClassW(&tCls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
        m_tWindow = CreateWindowExW(0,
                                    tCls.lpszClassName,
                                    L"账户密码",
                                    WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                    0,
                                    0,
                                    Scale(760),
                                    Scale(520),
                                    m_hOwner,
                                    nullptr,
                                    instance,
                                    this);
        if (!m_tWindow)
        {
            return false;
        }
        if (!Fonts(ui::detail::WindowDpi(m_tWindow)))
        {
            return false;
        }
        Fit(true);
        ui::detail::ApplyPopupWindowTheme(m_tWindow);
        ui::table::SetRowCount(m_tList, m_arProfiles.size(), false);
        if (!m_arProfiles.empty())
        {
            ui::table::SelectRow(m_tList, 0);
        }
        Layout();
        return true;
    }
    void Fit(bool bCenter)
    {
        MONITORINFO tInfo{sizeof(tInfo)};
        GetMonitorInfoW(MonitorFromWindow(m_hOwner ? m_hOwner : m_tWindow, MONITOR_DEFAULTTONEAREST), &tInfo);
        RECT tAnchor{};
        if (!GetWindowRect(bCenter ? m_hOwner : m_tWindow, &tAnchor))
        {
            tAnchor = tInfo.rcWork;
        }
        const int nWidth = std::min(Scale(760), int(tInfo.rcWork.right - tInfo.rcWork.left));
        const int nHeight = std::min(Scale(520), int(tInfo.rcWork.bottom - tInfo.rcWork.top - Scale(16)));
        const int nX = bCenter ? tAnchor.left + (tAnchor.right - tAnchor.left - nWidth) / 2 : tAnchor.left;
        const int nY = bCenter ? tAnchor.top + (tAnchor.bottom - tAnchor.top - nHeight) / 2 : tAnchor.top;
        SetWindowPos(m_tWindow,
                     nullptr,
                     std::clamp(nX, int(tInfo.rcWork.left), int(tInfo.rcWork.right) - nWidth),
                     std::clamp(nY, int(tInfo.rcWork.top), int(tInfo.rcWork.bottom) - nHeight),
                     nWidth,
                     nHeight,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        Layout();
    }
    void Run()
    {
        const HWND hPrevious = GetFocus();
        const bool bEnabled = m_hOwner && IsWindowEnabled(m_hOwner);
        struct TRestoreOwner
        {
            HWND m_hOwner;
            bool m_bEnabled;
            ~TRestoreOwner()
            {
                if (m_bEnabled && IsWindow(m_hOwner))
                {
                    EnableWindow(m_hOwner, TRUE);
                }
            }
        } tRestore{m_hOwner, bEnabled};
        if (bEnabled)
        {
            EnableWindow(m_hOwner, FALSE);
        }
        ShowWindow(m_tWindow, SW_SHOW);
        SetFocus(m_tList);
        MSG tMsg{};
        bool bQuit = false;
        int nCode{};
        while (m_tWindow)
        {
            const int nRead = GetMessageW(&tMsg, nullptr, 0, 0);
            if (nRead <= 0)
            {
                bQuit = nRead == 0;
                nCode = static_cast<int>(tMsg.wParam);
                break;
            }
            if (tMsg.message == WM_KEYDOWN && (tMsg.hwnd == m_tWindow || IsChild(m_tWindow, tMsg.hwnd)))
            {
                if (tMsg.wParam == VK_ESCAPE)
                {
                    SendMessageW(m_tWindow, WM_CLOSE, 0, 0);
                    continue;
                }
                if (tMsg.wParam == VK_RETURN && tMsg.hwnd == m_tList)
                {
                    SendMessageW(m_tWindow, WM_COMMAND, MAKEWPARAM(tKReveal, BN_CLICKED), 0);
                    continue;
                }
            }
            if (!IsDialogMessageW(m_tWindow, &tMsg))
            {
                TranslateMessage(&tMsg);
                DispatchMessageW(&tMsg);
            }
        }
        if (bEnabled && IsWindow(m_hOwner))
        {
            EnableWindow(m_hOwner, TRUE);
        }
        if (m_tWindow)
        {
            DestroyWindow(m_tWindow);
        }
        if (bEnabled && IsWindow(m_hOwner) && !bQuit)
        {
            ui::detail::ActivateModalOwner(m_hOwner);
            if (IsWindow(hPrevious))
            {
                SetFocus(hPrevious);
            }
        }
        if (bQuit)
        {
            PostQuitMessage(nCode);
        }
    }
    static LRESULT CALLBACK Proc(HWND hHwnd, UINT nMessage, WPARAM nWp, LPARAM nLp)
    {
        auto *pSelf = reinterpret_cast<TAccountPasswordDialog *>(GetWindowLongPtrW(hHwnd, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            pSelf = static_cast<TAccountPasswordDialog *>(reinterpret_cast<CREATESTRUCTW *>(nLp)->lpCreateParams);
            pSelf->m_tWindow = hHwnd;
            SetWindowLongPtrW(hHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
        }
        if (!pSelf)
        {
            return DefWindowProcW(hHwnd, nMessage, nWp, nLp);
        }
        try
        {
            switch (nMessage)
            {
            case WM_CREATE:
            {
                if (!pSelf->m_tSurface.Initialize(hHwnd))
                {
                    return -1;
                }
                pSelf->m_tList = ui::table::Create(GetModuleHandleW(nullptr), hHwnd, nKAccountList, true);
                if (!pSelf->m_tList)
                {
                    return -1;
                }
                ui::table::SetColumns(pSelf->m_tList,
                                      std::array<ui::table::Column, 4>{
                                          {{L"服务器", 180}, {L"主机", 220}, {L"用户名", 150}, {L"认证", 140}}});
                ui::table::SetTextProvider(
                    pSelf->m_tList,
                    [pSelf](auto tRow, auto tCol)
                    {
                        if (tRow >= pSelf->m_arProfiles.size())
                        {
                            return std::wstring{};
                        }
                        const auto &tP = pSelf->m_arProfiles[tRow];
                        if (tCol == 0)
                        {
                            return Wide(tP.name);
                        }
                        if (tCol == 1)
                        {
                            return Wide(tP.host) + L":" + std::to_wstring(tP.port);
                        }
                        if (tCol == 2)
                        {
                            return Wide(tP.username);
                        }
                        return std::wstring(tP.authentication == storage::AuthenticationKind::PrivateKey     ? L"私钥"
                                            : tP.authentication == storage::AuthenticationKind::OpenSshAgent ? L"Agent"
                                            : HasPassword(tP) ? L"已保存密码"
                                                              : L"未保存密码");
                    });
                for (auto [id, text] : std::array<std::pair<int, const wchar_t *>, 3>{
                         {{tKReveal, L"显示密码"}, {tKCopy, L"复制密码"}, {IDCANCEL, L"关闭"}}})
                {
                    const auto tButton = CreateWindowExW(0,
                                                         L"BUTTON",
                                                         text,
                                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                                         0,
                                                         0,
                                                         0,
                                                         0,
                                                         hHwnd,
                                                         reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                                         nullptr,
                                                         nullptr);
                    if (!tButton)
                    {
                        return -1;
                    }
                    ui::detail::ApplySelfDrawnTheme(tButton);
                    if (id == tKReveal && !pSelf->m_tRevealSurface.Initialize(tButton))
                    {
                        return -1;
                    }
                }
                return 0;
            }
            case WM_NOTIFY:
                if (reinterpret_cast<NMHDR *>(nLp)->hwndFrom == pSelf->m_tList &&
                    reinterpret_cast<NMHDR *>(nLp)->code == LVN_ITEMCHANGED)
                {
                    pSelf->m_sStatus.clear();
                    pSelf->Hide();
                    return 0;
                }
                break;
            case WM_COMMAND:
                if (HIWORD(nWp) == BN_CLICKED)
                {
                    switch (LOWORD(nWp))
                    {
                    case tKReveal:
                        pSelf->Reveal();
                        break;
                    case tKCopy:
                        pSelf->Copy();
                        break;
                    case IDCANCEL:
                        pSelf->RequestClose();
                        break;
                    }
                    return 0;
                }
                break;
            case WM_ACTIVATE:
                if (LOWORD(nWp) == WA_INACTIVE)
                {
                    pSelf->Hide();
                }
                return 0;
            case WM_SHOWWINDOW:
                if (!nWp)
                {
                    pSelf->Hide();
                }
                break;
            case WM_SIZE:
                pSelf->m_tSurface.Resize(LOWORD(nLp), HIWORD(nLp));
                if (nWp == SIZE_MINIMIZED)
                {
                    pSelf->Hide();
                }
                else
                {
                    pSelf->Layout();
                }
                return 0;
            case WM_DPICHANGED:
            {
                const auto *pRc = reinterpret_cast<RECT *>(nLp);
                pSelf->Hide();
                SetWindowPos(hHwnd,
                             nullptr,
                             pRc->left,
                             pRc->top,
                             pRc->right - pRc->left,
                             pRc->bottom - pRc->top,
                             SWP_NOACTIVATE | SWP_NOZORDER);
                pSelf->Fonts(HIWORD(nWp));
                pSelf->m_tSurface.DpiChanged();
                pSelf->m_tRevealSurface.DpiChanged();
                pSelf->Fit(false);
                return 0;
            }
            case WM_PAINT:
            {
                PAINTSTRUCT tPaint{};
                const auto tDc = BeginPaint(hHwnd, &tPaint);
                RECT tRc{};
                GetClientRect(hHwnd, &tRc);
                pSelf->Paint(tDc, tRc);
                EndPaint(hHwnd, &tPaint);
                return 0;
            }
            case WM_PRINTCLIENT:
            {
                RECT tRc{};
                GetClientRect(hHwnd, &tRc);
                pSelf->Paint(reinterpret_cast<HDC>(nWp), tRc);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_DRAWITEM:
            {
                const auto *pDraw = reinterpret_cast<DRAWITEMSTRUCT *>(nLp);
                if (pDraw && pDraw->CtlType == ODT_BUTTON)
                {
                    if (pDraw->CtlID == tKReveal)
                    {
                        pSelf->m_tRevealSurface.PaintTo(
                            pDraw->hDC, pDraw->rcItem, ui::detail::UiColor(ui::theme::kPanelAltColor));
                        if (pDraw->itemState & ODS_FOCUS)
                        {
                            auto tRc = pDraw->rcItem;
                            InflateRect(&tRc, -2, -2);
                            DrawFocusRect(pDraw->hDC, &tRc);
                        }
                    }
                    else
                    {
                        ui::detail::DrawSelfDrawnButton(*pDraw, false);
                    }
                    return TRUE;
                }
                break;
            }
            case WM_MOUSEMOVE:
                pSelf->m_tSurface.PointerMove({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)});
                return 0;
            case WM_MOUSELEAVE:
                pSelf->m_tSurface.PointerLeave();
                return 0;
            case WM_LBUTTONDOWN:
                pSelf->m_tSurface.PointerDown({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)});
                return 0;
            case WM_LBUTTONUP:
                if (auto tId = pSelf->m_tSurface.PointerUp({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)});
                    tId && *tId == IDCANCEL)
                {
                    pSelf->RequestClose();
                }
                return 0;
            case WM_NCHITTEST:
            {
                POINT tP{GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)};
                ScreenToClient(hHwnd, &tP);
                RECT tRc{};
                GetClientRect(hHwnd, &tRc);
                if (tP.y < pSelf->Scale(42) && tP.x < tRc.right - pSelf->Scale(48))
                {
                    return HTCAPTION;
                }
                break;
            }
            case WM_CLOSE:
                pSelf->RequestClose();
                return 0;
            case WM_NCDESTROY:
                pSelf->m_tShown = {};
                pSelf->m_bRevealed = false;
                pSelf->m_tWindow = nullptr;
                SetWindowLongPtrW(hHwnd, GWLP_USERDATA, 0);
                break;
            }
        }
        catch (...)
        {
            pSelf->m_tShown = {};
            pSelf->m_bRevealed = false;
            if (nMessage == WM_CREATE)
            {
                return -1;
            }
            try
            {
                pSelf->m_sStatus = L"操作未完成：可用内存不足或发生内部错误。";
                pSelf->Layout();
            }
            catch (...)
            {
                InvalidateRect(hHwnd, nullptr, FALSE);
            }
            return 0;
        }
        return DefWindowProcW(hHwnd, nMessage, nWp, nLp);
    }
};
} // namespace

void ShowAccountPasswordsDialog(HWND hOwner, storage::ApplicationRepository &tRepository, storage::Vault &tVault)
{
    storage::SensitiveOperationScope tSensitive; // 也覆盖可能发生的密码库自动解锁。
    try
    {
        if (!tVault.is_unlocked())
        {
            const auto tUnlocked = tVault.UnlockPortable();
            if (!tUnlocked)
            {
                ui::ShowMessageDialog(hOwner, tUnlocked.message.c_str(), L"账户密码", MB_OK | MB_ICONERROR);
                return;
            }
        }
        TAccountPasswordDialog tDialog(hOwner, tRepository, tVault);
        if (!tDialog.Create(GetModuleHandleW(nullptr)))
        {
            ui::ShowMessageDialog(hOwner,
                                  tDialog.m_sStatus.empty() ? L"无法打开账户密码窗口。" : tDialog.m_sStatus.c_str(),
                                  L"SLink",
                                  MB_OK | MB_ICONERROR);
            return;
        }
        tDialog.Run();
    }
    catch (...)
    {
        // 不允许密码库/锁页内存分配异常越过主窗口回调边界；模态对象先析构清理明文。
        ui::ShowMessageDialog(hOwner, L"无法完成账户密码操作，请稍后重试。", L"账户密码", MB_OK | MB_ICONERROR);
    }
}
} // namespace SLink::app
