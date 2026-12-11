#include "app/command_history_dialog.hpp"
#include "ssh/network_reactor.hpp"
#include "storage/crash_reporter.h"
#include "terminal/command_history.hpp"
#include "ui/file_operation_dialogs.hpp"
#include "ui/retained_ui.hpp"
#include "ui/selector_control.hpp"
#include "ui/table_control.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>
#include <windowsx.h>

namespace SLink::app
{
namespace
{
constexpr int nKHistoryTable = 201;
constexpr int nKSearchHistory = 202;
constexpr int nKServerFilter = 203;
constexpr int nKAccountFilter = 204;
constexpr int nKShellFilter = 205;
constexpr int nKDeleteHistory = 206;
constexpr int nKClearContext = 207;
constexpr int nKClearHistory = 208;
constexpr int nKPreviousPage = 209;
constexpr int nKNextPage = 210;
constexpr UINT_PTR tKFilterTimer = 1;
constexpr std::size_t nKPageSize = 100;

std::wstring HistoryWide(std::string_view sText)
{
    if (sText.empty())
    {
        return {};
    }
    const int nSize =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0);
    if (!nSize)
    {
        return L"（无效文本）";
    }
    std::wstring sResult(nSize, L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), sResult.data(), nSize);
    return sResult;
}
std::string HistoryUtf8(HWND hEdit)
{
    const int length = GetWindowTextLengthW(hEdit);
    std::wstring sText(static_cast<std::size_t>(length) + 1, L'\0');
    const int nCopied = GetWindowTextW(hEdit, sText.data(), static_cast<int>(sText.size()));
    const int nSize =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, sText.data(), nCopied, nullptr, 0, nullptr, nullptr);
    std::string sResult(nSize, '\0');
    if (nSize)
    {
        WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, sText.data(), nCopied, sResult.data(), nSize, nullptr, nullptr);
    }
    SecureZeroMemory(sText.data(), sText.size() * sizeof(wchar_t));
    return sResult;
}
void WipeHistoryItems(std::vector<terminal::CommandHistoryItem> &arItems) noexcept
{
    for (auto &tItem : arItems)
    {
        SecureZeroMemory(tItem.command.data(), tItem.command.size());
        SecureZeroMemory(tItem.cwd.data(), tItem.cwd.size());
    }
    arItems.clear();
}
struct THistoryPageReply
{
    storage::SensitiveDataLease m_tSensitive;
    storage::StorageResult<terminal::CommandHistoryPage> m_tResult;
    explicit THistoryPageReply(storage::StorageResult<terminal::CommandHistoryPage> tValue)
        : m_tResult(std::move(tValue))
    {
    }
    ~THistoryPageReply()
    {
        if (m_tResult)
        {
            WipeHistoryItems(m_tResult.value().items);
        }
    }
};
std::wstring HistoryTimestamp(std::int64_t nMilliseconds)
{
    if (nMilliseconds <= 0)
    {
        return L"—";
    }
    // 存储时间是 Unix 毫秒；转换本地时间只影响显示，不修改排序或持久化值。
    ULARGE_INTEGER tTicks{};
    tTicks.QuadPart = static_cast<ULONGLONG>(nMilliseconds) * 10000ULL + 116444736000000000ULL;
    const FILETIME tUtc{tTicks.LowPart, tTicks.HighPart};
    FILETIME tLocal{};
    SYSTEMTIME tTime{};
    if (!FileTimeToLocalFileTime(&tUtc, &tLocal) || !FileTimeToSystemTime(&tLocal, &tTime))
    {
        return L"—";
    }
    wchar_t chText[32]{};
    swprintf_s(chText, L"%04u-%02u-%02u %02u:%02u", tTime.wYear, tTime.wMonth, tTime.wDay, tTime.wHour, tTime.wMinute);
    return chText;
}

struct TCommandHistoryDialog;
// 该指针只在 UI 线程读取/清空。工作线程只捕获 weak_ptr，绝不跨线程访问 HWND。
struct THistoryDialogTarget
{
    TCommandHistoryDialog *m_pDialog{};
};
struct TCommandHistoryDialog
{
    storage::SensitiveOperationScope m_tSensitive;
    HWND m_hOwner{}, m_tWindow{}, m_tTable{};
    HFONT m_hFont{};
    UINT m_nDpi{96};
    ui::detail::UiSurface m_tSurface;
    std::shared_ptr<terminal::CommandHistoryService> m_pHistory;
    std::shared_ptr<ssh::IUiDispatcher> m_pDispatcher;
    std::vector<CommandHistoryServerName> m_arServers;
    std::function<void()> changed;
    std::shared_ptr<THistoryDialogTarget> target = std::make_shared<THistoryDialogTarget>();
    std::vector<terminal::CommandHistoryItem> m_arItems;
    std::size_t m_nOffset{};
    std::size_t m_tTotal{};
    std::uint64_t m_nGeneration{};
    int m_nColumnsWidth{};
    bool m_bLoading{};
    bool m_bMutating{};
    bool m_bInitializing{true};
    std::wstring m_sStatus;
    // 隐藏测试替换此边界，不会展示确认窗口或操作真实历史。
    std::function<bool(const std::wstring &)> m_sConfirm;

    TCommandHistoryDialog(HWND hParent,
                          std::shared_ptr<terminal::CommandHistoryService> pService,
                          std::shared_ptr<ssh::IUiDispatcher> pUi,
                          std::vector<CommandHistoryServerName> arNames,
                          std::function<void()> tOnChanged)
        : m_hOwner(ui::detail::RootWindowForModalOwner(hParent)), m_pHistory(std::move(pService)),
          m_pDispatcher(std::move(pUi)), m_arServers(std::move(arNames)), changed(std::move(tOnChanged))
    {
        target->m_pDialog = this;
        m_sConfirm = [this](const std::wstring &sMessage)
        {
            return ui::ShowMessageDialog(
                       m_tWindow, sMessage.c_str(), L"命令历史", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES;
        };
    }
    ~TCommandHistoryDialog()
    {
        target->m_pDialog = nullptr;
        if (m_tWindow)
        {
            DestroyWindow(m_tWindow);
        }
        WipeHistoryItems(m_arItems);
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
    }
    int Scale(int nN) const
    {
        return ui::detail::ScaleForDpi(nN, m_nDpi);
    }
    std::wstring ServerName(const std::string &sId) const
    {
        const auto tFound = std::ranges::find(m_arServers, sId, &CommandHistoryServerName::id);
        return tFound == m_arServers.end() ? L"已移除的服务器" : tFound->name;
    }
    terminal::CommandHistoryFilter Filter() const
    {
        terminal::CommandHistoryFilter tFilter;
        const auto tSelected = SendDlgItemMessageW(m_tWindow, nKServerFilter, CB_GETCURSEL, 0, 0);
        if (tSelected > 0 && static_cast<std::size_t>(tSelected) <= m_arServers.size())
        {
            tFilter.server_id = m_arServers[static_cast<std::size_t>(tSelected) - 1].id;
        }
        tFilter.username = HistoryUtf8(GetDlgItem(m_tWindow, nKAccountFilter));
        tFilter.shell = HistoryUtf8(GetDlgItem(m_tWindow, nKShellFilter));
        return tFilter;
    }
    const terminal::CommandHistoryItem *Selected() const
    {
        const int nRow = ui::table::SelectedRow(m_tTable);
        return nRow >= 0 && static_cast<std::size_t>(nRow) < m_arItems.size() ? &m_arItems[nRow] : nullptr;
    }
    void Close()
    {
        if (!m_tWindow)
        {
            return;
        }
        target->m_pDialog = nullptr;
        ++m_nGeneration;
        ui::detail::PrepareModalWindowClose(m_tWindow);
        DestroyWindow(m_tWindow);
    }
    void RequestPage(bool bFirst = false)
    {
        if (!m_tWindow || !m_pHistory || m_bMutating)
        {
            return;
        }
        KillTimer(m_tWindow, tKFilterTimer);
        if (bFirst)
        {
            m_nOffset = 0;
        }
        const auto tRequest = ++m_nGeneration;
        const auto tRevision = m_pHistory->revision();
        m_bLoading = true;
        m_sStatus = L"正在读取…";
        Layout();
        const auto tWeak = std::weak_ptr(target);
        const auto tUi = m_pDispatcher;
        const bool bAccepted = m_pHistory->ListPage(
            Filter(),
            HistoryUtf8(GetDlgItem(m_tWindow, nKSearchHistory)),
            m_nOffset,
            nKPageSize,
            [tWeak, tUi, tRequest, tRevision](auto tResult) mutable
            {
                if (tWeak.expired())
                {
                    if (tResult)
                    {
                        WipeHistoryItems(tResult.value().items);
                    }
                    return;
                }
                auto tReply = std::make_shared<THistoryPageReply>(std::move(tResult));
                tUi->post(
                    [tWeak, tRequest, tRevision, tReply = std::move(tReply)]() mutable
                    {
                        const auto tAlive = tWeak.lock();
                        if (!tAlive || !tAlive->m_pDialog)
                        {
                            return;
                        }
                        auto &tSelf = *tAlive->m_pDialog;
                        if (!tSelf.m_tWindow || tSelf.m_nGeneration != tRequest)
                        {
                            return; // 过滤、翻页或关闭后的迟到结果不能覆盖当前列表。
                        }
                        if (tSelf.m_pHistory->revision() != tRevision)
                        {
                            tSelf.RequestPage(true); // 删除/清空后的旧页不能重新显示已移除的正文。
                            return;
                        }
                        tSelf.m_bLoading = false;
                        if (!tReply->m_tResult)
                        {
                            tSelf.m_sStatus = L"读取历史失败，请重新筛选或重新打开窗口。";
                            WipeHistoryItems(tSelf.m_arItems);
                            tSelf.m_nOffset = 0;
                            tSelf.m_tTotal = 0;
                        }
                        else
                        {
                            auto &tPage = tReply->m_tResult.value();
                            tSelf.m_tTotal = tPage.total;
                            if (tSelf.m_nOffset && tSelf.m_nOffset >= tSelf.m_tTotal)
                            {
                                tSelf.m_nOffset = tSelf.m_tTotal ? ((tSelf.m_tTotal - 1) / nKPageSize) * nKPageSize : 0;
                                tSelf.RequestPage();
                                return; // 其他窗口删除了末页数据，回到仍然存在的最后一页。
                            }
                            WipeHistoryItems(tSelf.m_arItems);
                            tSelf.m_arItems = std::move(tPage.items);
                            tSelf.m_sStatus.clear();
                        }
                        ui::table::SetRowCount(tSelf.m_tTable, tSelf.m_arItems.size(), false);
                        ui::table::ClearSelection(tSelf.m_tTable);
                        ui::table::Refresh(tSelf.m_tTable);
                        tSelf.Layout();
                    });
            });
        if (!bAccepted)
        {
            m_bLoading = false;
            m_sStatus = L"历史正在处理其他操作，请稍后重新筛选。";
            WipeHistoryItems(m_arItems);
            m_tTotal = m_nOffset = 0;
            ui::table::SetRowCount(m_tTable, 0, false);
            ui::table::ClearSelection(m_tTable);
            Layout();
        }
    }
    void Mutation(std::function<bool(terminal::CommandHistoryService::StatusCallback)> bStart)
    {
        if (m_bMutating || m_bLoading || !m_tWindow)
        {
            return;
        }
        ++m_nGeneration;
        m_bMutating = true;
        m_sStatus = L"正在更新…";
        Layout();
        const auto tWeak = std::weak_ptr(target);
        const auto tUi = m_pDispatcher;
        // 必须先同步失效采集，再调用 Delete/Clear：存储层会在入口提升自己的代次，
        // 若等异步完成才挡旧 H，期间迟到的确认会被当成“删除后新命令”重新入队。
        const auto tInvalidated = changed;
        try
        {
            if (tInvalidated)
            {
                tInvalidated();
            }
        }
        catch (...)
        {
            const auto tAlive = tWeak.lock();
            if (tAlive && tAlive->m_pDialog)
            {
                auto &tSelf = *tAlive->m_pDialog;
                tSelf.m_bMutating = false;
                tSelf.m_sStatus = L"无法更新历史采集状态，本次操作未执行。";
                tSelf.Layout();
            }
            return;
        }
        // 应用回调可能关闭管理窗口；不得继续调用捕获旧 this 的 start。
        const auto tAlive = tWeak.lock();
        if (!tAlive || !tAlive->m_pDialog || !tAlive->m_pDialog->m_tWindow)
        {
            return;
        }
        const bool bAccepted = bStart(
            [tWeak, tUi](auto tResult)
            {
                tUi->post(
                    [tWeak, tResult = std::move(tResult)]
                    {
                        const auto tAlive = tWeak.lock();
                        if (!tAlive || !tAlive->m_pDialog)
                        {
                            return;
                        }
                        auto &tSelf = *tAlive->m_pDialog;
                        tSelf.m_bMutating = false;
                        if (tResult)
                        {
                            tSelf.RequestPage(true);
                        }
                        else
                        {
                            // 跨 Vault/SQLite 的清空可能已逻辑完成但密钥精简失败，不能声称
                            // 数据一定未变，也不能继续把旧缓存当成当前结果显示。
                            tSelf.m_sStatus = L"操作未完全完成，请重新筛选核对后重试。";
                            WipeHistoryItems(tSelf.m_arItems);
                            tSelf.m_tTotal = tSelf.m_nOffset = 0;
                            ui::table::SetRowCount(tSelf.m_tTable, 0, false);
                            ui::table::ClearSelection(tSelf.m_tTable);
                            tSelf.Layout();
                        }
                    });
            });
        if (!bAccepted)
        {
            m_bMutating = false;
            m_sStatus = L"历史正在处理其他操作，本次请求未接收，请稍后重试。";
            Layout();
        }
    }
    void DeleteSelected()
    {
        if (m_bLoading || m_bMutating)
        {
            return;
        }
        std::vector<std::string> arIds;
        for (const int nRow : ui::table::SelectedRows(m_tTable))
        {
            if (nRow >= 0 && static_cast<std::size_t>(nRow) < m_arItems.size())
            {
                arIds.push_back(m_arItems[nRow].id);
            }
        }
        if (arIds.empty() ||
            !m_sConfirm(L"删除选中的 " + std::to_wstring(arIds.size()) + L" 条命令历史？此操作不可撤销。"))
        {
            return;
        }
        Mutation(
            [this, tIds = std::move(arIds)](auto tDone) mutable
            {
                return m_pHistory->Delete(std::move(tIds), std::move(tDone));
            });
    }
    void ClearSelectedContext()
    {
        if (m_bLoading || m_bMutating)
        {
            return;
        }
        const auto *pSelected = Selected();
        if (!pSelected)
        {
            return;
        }
        auto tContext = pSelected->context;
        if (tContext.shell == "bash")
        {
            tContext.shell = "client-posix";
        }
        const auto tLabel = ServerName(tContext.server_id) + L" · " + HistoryWide(tContext.username) + L" · " +
                            HistoryWide(tContext.shell);
        if (!m_sConfirm(L"清空该连接身份的客户端历史和旧版 Bash 历史？\n" + tLabel +
                        L"\n其他服务器和账号的历史不受影响。"))
        {
            return;
        }
        Mutation(
            [this, tContext](auto tDone)
            {
                return m_pHistory->Clear(terminal::HistorySuggestionScope{tContext}, std::move(tDone));
            });
    }
    void ClearAll()
    {
        if (m_bLoading || m_bMutating ||
            !m_sConfirm(L"清空全部命令历史？已保存与仅本次运行的历史都会删除，此操作不可撤销。"))
        {
            return;
        }
        Mutation(
            [this](auto tDone)
            {
                return m_pHistory->Clear({}, std::move(tDone));
            });
    }
    void Action(int nId)
    {
        if (nId == IDCANCEL)
        {
            Close();
        }
        else if (nId == nKDeleteHistory)
        {
            DeleteSelected();
        }
        else if (nId == nKClearContext)
        {
            ClearSelectedContext();
        }
        else if (nId == nKClearHistory)
        {
            ClearAll();
        }
        else if (!m_bLoading && !m_bMutating && nId == nKPreviousPage && m_nOffset)
        {
            m_nOffset = m_nOffset >= nKPageSize ? m_nOffset - nKPageSize : 0;
            RequestPage();
        }
        else if (!m_bLoading && !m_bMutating && nId == nKNextPage && m_nOffset + m_arItems.size() < m_tTotal)
        {
            m_nOffset += nKPageSize;
            RequestPage();
        }
    }
    bool Fonts(UINT nNext)
    {
        const auto tReplacement = ui::detail::CreateUiFont(nNext, 10);
        if (!tReplacement)
        {
            return false;
        }
        m_nDpi = nNext;
        for (int nId : {nKHistoryTable,
                        nKSearchHistory,
                        nKServerFilter,
                        nKAccountFilter,
                        nKShellFilter,
                        nKDeleteHistory,
                        nKClearContext,
                        nKClearHistory,
                        nKPreviousPage,
                        nKNextPage,
                        IDCANCEL})
        {
            SendDlgItemMessageW(m_tWindow, nId, WM_SETFONT, reinterpret_cast<WPARAM>(tReplacement), FALSE);
        }
        m_nColumnsWidth = 0;
        if (m_hFont)
        {
            DeleteObject(m_hFont);
        }
        m_hFont = tReplacement;
        return true;
    }
    void Layout()
    {
        if (!m_tWindow || !m_tTable)
        {
            return;
        }
        RECT rc{};
        GetClientRect(m_tWindow, &rc);
        const int width = rc.right, height = rc.bottom, pad = Scale(24), gap = Scale(8);
        const auto tPlace = [&](int nId, int nX, int nY, int nW, int nH)
        {
            MoveWindow(GetDlgItem(m_tWindow, nId), nX, nY, std::max(1, nW), std::max(1, nH), TRUE);
        };
        const int nContent = std::max(1, width - pad * 2);
        // 宽窗口共用一行工具栏，窄窗口才换成两行；不让提示性文字占据正文高度。
        const bool bOneRow = width >= Scale(760);
        const int nSearchWidth = bOneRow ? nContent * 40 / 100 : nContent;
        const int nFilterWidth =
            std::max(1, bOneRow ? (nContent - nSearchWidth - gap * 3) / 3 : (nContent - gap * 2) / 3);
        const int nFilterLeft = bOneRow ? pad + nSearchWidth + gap : pad;
        const int nFilterTop = Scale(bOneRow ? 54 : 98);
        tPlace(nKSearchHistory, pad + Scale(11), Scale(59), nSearchWidth - Scale(22), Scale(25));
        tPlace(nKServerFilter, nFilterLeft, nFilterTop, nFilterWidth, Scale(34));
        tPlace(nKAccountFilter,
               nFilterLeft + nFilterWidth + gap + Scale(10),
               nFilterTop + Scale(5),
               nFilterWidth - Scale(20),
               Scale(25));
        tPlace(nKShellFilter,
               nFilterLeft + (nFilterWidth + gap) * 2 + Scale(10),
               nFilterTop + Scale(5),
               nFilterWidth - Scale(20),
               Scale(25));
        const bool bNarrow = width < Scale(700);
        const bool bCompact = width < Scale(470);
        const int nFooter = height - Scale(bCompact ? 152 : bNarrow ? 112 : 70);
        const int nTableTop = Scale(bOneRow ? 100 : 144);
        const int nTableHeight = std::max(1, nFooter - nTableTop);
        tPlace(nKHistoryTable, pad, nTableTop, nContent, nTableHeight);
        ui::detail::SetRoundedControlRegion(m_tTable, nContent, nTableHeight, Scale(12));
        if (m_nColumnsWidth != nContent)
        {
            m_nColumnsWidth = nContent;
            // 正常宽度不再默认横向溢出；窄窗口保留必要最小列宽，仍可横向查看完整字段。
            const int nUsable = std::max(Scale(820), nContent - Scale(14));
            // Shell/时间/次数/保存是短字段，保留足够的文字与内边距；其余空间给长字段。
            const int shell = Scale(64), recent = Scale(128), count = Scale(64), saved = Scale(90);
            const int flexible = nUsable - shell - recent - count - saved;
            const int command = flexible * 40 / 100, server = flexible * 20 / 100;
            const int nAccount = flexible * 15 / 100;
            const int nDirectory = flexible - command - server - nAccount;
            ui::table::SetColumnWidths(m_tTable,
                                       std::array{command, server, nAccount, shell, nDirectory, recent, count, saved});
        }
        const int nButtonTop = nFooter + Scale(8);
        tPlace(nKPreviousPage, pad, nButtonTop, Scale(32), Scale(32));
        tPlace(nKNextPage, pad + Scale(38), nButtonTop, Scale(32), Scale(32));
        const int nActionsTop = bNarrow ? nButtonTop + Scale(38) : nButtonTop;
        const int nStart = bNarrow ? pad : width - pad - Scale(400);
        tPlace(nKDeleteHistory, nStart, nActionsTop, Scale(92), Scale(32));
        tPlace(nKClearContext, nStart + Scale(100), nActionsTop, Scale(112), Scale(32));
        tPlace(nKClearHistory,
               bCompact ? pad : nStart + Scale(220),
               bCompact ? nActionsTop + Scale(38) : nActionsTop,
               Scale(92),
               Scale(32));
        tPlace(IDCANCEL,
               bNarrow ? width - pad - Scale(72) : nStart + Scale(328),
               bCompact ? nActionsTop + Scale(38) : nActionsTop,
               Scale(72),
               Scale(32));
        const bool bIdle = !m_bLoading && !m_bMutating;
        EnableWindow(GetDlgItem(m_tWindow, nKDeleteHistory), bIdle && Selected());
        EnableWindow(GetDlgItem(m_tWindow, nKClearContext), bIdle && Selected());
        EnableWindow(GetDlgItem(m_tWindow, nKClearHistory), bIdle);
        EnableWindow(GetDlgItem(m_tWindow, nKPreviousPage), bIdle && m_nOffset > 0);
        EnableWindow(GetDlgItem(m_tWindow, nKNextPage), bIdle && m_nOffset + m_arItems.size() < m_tTotal);
        for (int nId : {nKSearchHistory, nKServerFilter, nKAccountFilter, nKShellFilter})
        {
            EnableWindow(GetDlgItem(m_tWindow, nId), !m_bMutating);
        }
        m_tSurface.ClearElements();
        const auto tRect = [](int nL, int nT, int nR, int nB)
        {
            return ui::detail::UiRect(float(nL), float(nT), float(nR), float(nB));
        };
        m_tSurface.Add({.role = ui::detail::UiRole::card, .bounds = tRect(0, 0, width, height)});
        m_tSurface.Add({.role = ui::detail::UiRole::section_heading,
                        .bounds = tRect(pad, Scale(7), width - Scale(50), Scale(42)),
                        .text = L"命令历史"});
        m_tSurface.Add({.id = IDCANCEL,
                        .role = ui::detail::UiRole::tab_close,
                        .bounds = tRect(width - Scale(42), Scale(8), width - Scale(10), Scale(40)),
                        .icon = ui::detail::UiIcon::close});
        m_tSurface.Add({.role = ui::detail::UiRole::input_field,
                        .bounds = tRect(pad, Scale(54), pad + nSearchWidth, Scale(88)),
                        .outlined = true});
        for (int nI : {1, 2})
        {
            m_tSurface.Add({.role = ui::detail::UiRole::input_field,
                            .bounds = tRect(nFilterLeft + (nFilterWidth + gap) * nI,
                                            nFilterTop,
                                            nFilterLeft + (nFilterWidth + gap) * nI + nFilterWidth,
                                            nFilterTop + Scale(34)),
                            .outlined = true});
        }
        const auto tPageLabel = std::to_wstring(m_tTotal ? m_nOffset + 1 : 0) + L"–" +
                                std::to_wstring(m_nOffset + m_arItems.size()) + L" / " + std::to_wstring(m_tTotal);
        m_tSurface.Add(
            {.role = ui::detail::UiRole::muted,
             .bounds =
                 tRect(pad + Scale(80), nButtonTop, bNarrow ? width - pad : nStart - Scale(8), nButtonTop + Scale(32)),
             .text = tPageLabel});
        if (!m_sStatus.empty() || m_arItems.empty())
        {
            m_tSurface.Add({.role = ui::detail::UiRole::muted,
                            .bounds = tRect(pad, height - Scale(26), width - pad, height - Scale(6)),
                            .text = !m_sStatus.empty() ? m_sStatus : L"没有匹配的命令历史"});
        }
        InvalidateRect(m_tWindow, nullptr, FALSE);
    }
    bool Create(HINSTANCE instance)
    {
        if (!m_pHistory || !m_pDispatcher || !ui::selector::RegisterClass(instance))
        {
            return false;
        }
        WNDCLASSW tCls{};
        tCls.lpfnWndProc = Proc;
        tCls.hInstance = instance;
        tCls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        tCls.lpszClassName = L"SLink.CommandHistory";
        if (!RegisterClassW(&tCls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
        m_tWindow = CreateWindowExW(0,
                                    tCls.lpszClassName,
                                    L"命令历史",
                                    WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN,
                                    0,
                                    0,
                                    Scale(1040),
                                    Scale(620),
                                    m_hOwner,
                                    nullptr,
                                    instance,
                                    this);
        if (!m_tWindow || !Fonts(ui::detail::WindowDpi(m_tWindow)))
        {
            return false;
        }
        Fit(true);
        ui::detail::ApplyPopupWindowTheme(m_tWindow);
        m_bInitializing = false;
        RequestPage(true);
        return true;
    }
    void Fit(bool bCenter)
    {
        MONITORINFO tMonitor{sizeof(tMonitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(m_hOwner ? m_hOwner : m_tWindow, MONITOR_DEFAULTTONEAREST), &tMonitor))
        {
            return;
        }
        RECT tAnchor{};
        if (!GetWindowRect(bCenter ? m_hOwner : m_tWindow, &tAnchor))
        {
            tAnchor = tMonitor.rcWork;
        }
        const int nWidth = std::min(Scale(1040), int(tMonitor.rcWork.right - tMonitor.rcWork.left));
        const int nHeight = std::min(Scale(620), int(tMonitor.rcWork.bottom - tMonitor.rcWork.top));
        const int nX = bCenter ? tAnchor.left + (tAnchor.right - tAnchor.left - nWidth) / 2 : tAnchor.left;
        const int nY = bCenter ? tAnchor.top + (tAnchor.bottom - tAnchor.top - nHeight) / 2 : tAnchor.top;
        SetWindowPos(m_tWindow,
                     nullptr,
                     std::clamp(nX, int(tMonitor.rcWork.left), int(tMonitor.rcWork.right) - nWidth),
                     std::clamp(nY, int(tMonitor.rcWork.top), int(tMonitor.rcWork.bottom) - nHeight),
                     nWidth,
                     nHeight,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        Layout();
    }
    void Run()
    {
        const auto tPrevious = GetFocus();
        const bool bEnabled = m_hOwner && IsWindowEnabled(m_hOwner);
        struct TOwnerGuard
        {
            HWND m_hOwner{};
            bool m_bEnabled{};
            ~TOwnerGuard()
            {
                if (m_bEnabled && IsWindow(m_hOwner))
                {
                    EnableWindow(m_hOwner, TRUE);
                }
            }
        } tGuard{m_hOwner, bEnabled};
        if (bEnabled)
        {
            EnableWindow(m_hOwner, FALSE);
        }
        ShowWindow(m_tWindow, SW_SHOW);
        SetFocus(GetDlgItem(m_tWindow, nKSearchHistory));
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
                    Close();
                    continue;
                }
                if (tMsg.wParam == VK_DELETE && tMsg.hwnd == m_tTable)
                {
                    DeleteSelected();
                    continue;
                }
                if (tMsg.wParam == 'F' && (GetKeyState(VK_CONTROL) & 0x8000))
                {
                    SetFocus(GetDlgItem(m_tWindow, nKSearchHistory));
                    SendDlgItemMessageW(m_tWindow, nKSearchHistory, EM_SETSEL, 0, -1);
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
            Close();
        }
        if (bEnabled && IsWindow(m_hOwner) && !bQuit)
        {
            ui::detail::ActivateModalOwner(m_hOwner);
            if (IsWindow(tPrevious))
            {
                SetFocus(tPrevious);
            }
        }
        if (bQuit)
        {
            PostQuitMessage(nCode);
        }
    }
    static LRESULT CALLBACK Proc(HWND hHwnd, UINT nMessage, WPARAM nWp, LPARAM nLp)
    {
        auto *pSelf = reinterpret_cast<TCommandHistoryDialog *>(GetWindowLongPtrW(hHwnd, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            pSelf = static_cast<TCommandHistoryDialog *>(reinterpret_cast<CREATESTRUCTW *>(nLp)->lpCreateParams);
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
                pSelf->m_tTable = ui::table::Create(GetModuleHandleW(nullptr), hHwnd, nKHistoryTable);
                if (!pSelf->m_tTable)
                {
                    return -1;
                }
                ui::table::SetColumns(pSelf->m_tTable,
                                      std::array<ui::table::Column, 8>{{{L"命令", 360},
                                                                        {L"服务器", 150},
                                                                        {L"账号", 110},
                                                                        {L"Shell", 76},
                                                                        {L"目录", 220},
                                                                        {L"最近使用", 150},
                                                                        {L"次数", 70},
                                                                        {L"保存", 80}}});
                ui::table::SetTextProvider(pSelf->m_tTable,
                                           [pSelf](auto tRow, auto tColumn)
                                           {
                                               if (tRow >= pSelf->m_arItems.size())
                                               {
                                                   return std::wstring{};
                                               }
                                               const auto &tItem = pSelf->m_arItems[tRow];
                                               switch (tColumn)
                                               {
                                               case 0:
                                                   return HistoryWide(tItem.command);
                                               case 1:
                                                   return pSelf->ServerName(tItem.context.server_id);
                                               case 2:
                                                   return HistoryWide(tItem.context.username);
                                               case 3:
                                                   return HistoryWide(tItem.context.shell);
                                               case 4:
                                                   return HistoryWide(tItem.cwd);
                                               case 5:
                                                   return HistoryTimestamp(tItem.last_used);
                                               case 6:
                                                   return std::to_wstring(tItem.use_count);
                                               default:
                                                   return std::wstring(tItem.persistent ? L"持久" : L"本次");
                                               }
                                           });
                for (int nId : {nKSearchHistory, nKAccountFilter, nKShellFilter})
                {
                    const auto tEdit = CreateWindowExW(0,
                                                       L"EDIT",
                                                       L"",
                                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                                       0,
                                                       0,
                                                       0,
                                                       0,
                                                       hHwnd,
                                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(nId)),
                                                       nullptr,
                                                       nullptr);
                    if (!tEdit)
                    {
                        return -1;
                    }
                    SendMessageW(tEdit, EM_SETLIMITTEXT, nId == nKSearchHistory ? 512 : 256, 0);
                    SendMessageW(tEdit,
                                 EM_SETCUEBANNER,
                                 TRUE,
                                 reinterpret_cast<LPARAM>(nId == nKSearchHistory   ? L"搜索命令"
                                                          : nId == nKAccountFilter ? L"账号"
                                                                                   : L"Shell"));
                    ui::detail::ApplySelfDrawnTheme(tEdit);
                }
                const auto tSelector = CreateWindowExW(0,
                                                       ui::selector::kClassName,
                                                       L"",
                                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                                       0,
                                                       0,
                                                       0,
                                                       0,
                                                       hHwnd,
                                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(nKServerFilter)),
                                                       nullptr,
                                                       nullptr);
                if (!tSelector)
                {
                    return -1;
                }
                SendMessageW(tSelector, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"全部服务器"));
                for (const auto &tServer : pSelf->m_arServers)
                {
                    SendMessageW(tSelector, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(tServer.name.c_str()));
                }
                SendMessageW(tSelector, CB_SETCURSEL, 0, 0);
                for (auto [id, text] : std::array<std::pair<int, const wchar_t *>, 6>{{{nKDeleteHistory, L"删除选中"},
                                                                                       {nKClearContext, L"清空分区"},
                                                                                       {nKClearHistory, L"清空全部"},
                                                                                       {nKPreviousPage, L"‹"},
                                                                                       {nKNextPage, L"›"},
                                                                                       {IDCANCEL, L"关闭"}}})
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
                }
                return 0;
            }
            case WM_COMMAND:
            {
                const int nId = LOWORD(nWp);
                if (!pSelf->m_bInitializing &&
                    ((HIWORD(nWp) == EN_CHANGE &&
                      (nId == nKSearchHistory || nId == nKAccountFilter || nId == nKShellFilter)) ||
                     (HIWORD(nWp) == CBN_SELCHANGE && nId == nKServerFilter)))
                {
                    // 立即失效旧回调，避免输入后 150ms 内旧结果覆盖新的筛选意图。
                    ++pSelf->m_nGeneration;
                    pSelf->m_bLoading = true;
                    pSelf->m_sStatus = L"正在筛选…";
                    SetTimer(hHwnd, tKFilterTimer, 150, nullptr);
                    pSelf->Layout(); // 防抖等待期间也不能误删旧筛选中的选中项。
                    return 0;
                }
                if (HIWORD(nWp) == BN_CLICKED)
                {
                    pSelf->Action(nId);
                    return 0;
                }
                break;
            }
            case WM_TIMER:
                if (nWp == tKFilterTimer)
                {
                    pSelf->RequestPage(true);
                    return 0;
                }
                break;
            case WM_NOTIFY:
                if (reinterpret_cast<NMHDR *>(nLp)->hwndFrom == pSelf->m_tTable &&
                    reinterpret_cast<NMHDR *>(nLp)->code == LVN_ITEMCHANGED)
                {
                    pSelf->Layout();
                }
                return 0;
            case WM_SIZE:
                pSelf->m_tSurface.Resize(LOWORD(nLp), HIWORD(nLp));
                if (nWp != SIZE_MINIMIZED)
                {
                    pSelf->Layout();
                }
                return 0;
            case WM_DPICHANGED:
            {
                const auto *pRect = reinterpret_cast<RECT *>(nLp);
                SetWindowPos(hHwnd,
                             nullptr,
                             pRect->left,
                             pRect->top,
                             pRect->right - pRect->left,
                             pRect->bottom - pRect->top,
                             SWP_NOACTIVATE | SWP_NOZORDER);
                pSelf->Fonts(HIWORD(nWp));
                pSelf->m_tSurface.DpiChanged();
                pSelf->Fit(false);
                return 0;
            }
            case WM_CTLCOLORSTATIC:
            case WM_CTLCOLOREDIT:
                SetBkColor(reinterpret_cast<HDC>(nWp), ui::theme::kWindowColor);
                SetTextColor(reinterpret_cast<HDC>(nWp), ui::theme::kTextColor);
                return reinterpret_cast<LRESULT>(ui::detail::WindowThemeBrush());
            case WM_DRAWITEM:
            {
                const auto *pDraw = reinterpret_cast<DRAWITEMSTRUCT *>(nLp);
                if (pDraw && pDraw->CtlType == ODT_BUTTON)
                {
                    ui::detail::DrawSelfDrawnButton(*pDraw, false);
                    return TRUE;
                }
                break;
            }
            case WM_PAINT:
            {
                PAINTSTRUCT tPaint{};
                const auto tDc = BeginPaint(hHwnd, &tPaint);
                RECT tRc{};
                GetClientRect(hHwnd, &tRc);
                pSelf->m_tSurface.PaintTo(tDc, tRc, ui::detail::UiColor(ui::theme::kPanelColor));
                EndPaint(hHwnd, &tPaint);
                return 0;
            }
            case WM_PRINTCLIENT:
            {
                RECT tRc{};
                GetClientRect(hHwnd, &tRc);
                pSelf->m_tSurface.PaintTo(reinterpret_cast<HDC>(nWp), tRc, ui::detail::UiColor(ui::theme::kPanelColor));
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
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
                if (auto tId = pSelf->m_tSurface.PointerUp({GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)}))
                {
                    pSelf->Action(*tId);
                }
                return 0;
            case WM_NCHITTEST:
            {
                POINT tPoint{GET_X_LPARAM(nLp), GET_Y_LPARAM(nLp)};
                ScreenToClient(hHwnd, &tPoint);
                RECT tRc{};
                GetClientRect(hHwnd, &tRc);
                if (tPoint.y < pSelf->Scale(42) && tPoint.x < tRc.right - pSelf->Scale(48))
                {
                    return HTCAPTION;
                }
                break;
            }
            case WM_CLOSE:
                pSelf->Close();
                return 0;
            case WM_NCDESTROY:
                pSelf->target->m_pDialog = nullptr;
                pSelf->m_tWindow = nullptr;
                WipeHistoryItems(pSelf->m_arItems);
                SetWindowLongPtrW(hHwnd, GWLP_USERDATA, 0);
                break;
            }
        }
        catch (...)
        {
            // Win32 边界禁止异常逃逸，也不把命令正文或存储错误细节写入日志。
            if (nMessage == WM_CREATE)
            {
                return -1;
            }
            return 0;
        }
        return DefWindowProcW(hHwnd, nMessage, nWp, nLp);
    }
};
} // namespace

void ShowCommandHistoryDialog(HWND hOwner,
                              std::shared_ptr<terminal::CommandHistoryService> pHistory,
                              std::shared_ptr<ssh::IUiDispatcher> pDispatcher,
                              std::vector<CommandHistoryServerName> arServers,
                              std::function<void()> tHistoryChanged)
{
    TCommandHistoryDialog tDialog(
        hOwner, std::move(pHistory), std::move(pDispatcher), std::move(arServers), std::move(tHistoryChanged));
    if (tDialog.Create(GetModuleHandleW(nullptr)))
    {
        tDialog.Run();
    }
    else
    {
        ui::ShowMessageDialog(hOwner, L"无法打开命令历史管理窗口。", L"命令历史", MB_OK | MB_ICONERROR);
    }
}
} // namespace SLink::app
