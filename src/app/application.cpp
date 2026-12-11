#include "core/logging.hpp"
// 应用组合根：初始化便携路径、数据库、凭据库、UI、SSH/SFTP 控制器和传输调度器，
// 并集中定义启动失败及退出时的资源销毁顺序。
#include "app/account_passwords.hpp"
#include "app/application.hpp"
#include "app/command_history_dialog.hpp"
#include "app/completion_validation_service.hpp"

#include "app/editor_controller.hpp"
#include "app/file_session_controller.hpp"
#include "app/firewall_helper.hpp"
#include "app/interactive_auth.hpp"
#include "app/port_forward_controller.hpp"
#include "app/server_manager_dialog.hpp"
#include "app/terminal_session_controller.hpp"
#include "app/transfer_persistence_coordinator.hpp"
#include "app/transfer_session_pool.hpp"
#include "storage/app_paths.h"
#include "storage/application_repository.h"
#include "storage/crash_reporter.h"
#include "storage/rotating_log.h"
#include "storage/state_store.h"
#include "storage/vault.h"
#include "terminal/cached_path_completion.hpp"
#include "terminal/command_history.hpp"
#include "transfer/file_uri.hpp"
#include "transfer/local_endpoint.hpp"
#include "transfer/transfer.hpp"
#include "ui/background_executor.hpp"
#include "ui/editor_page.hpp"
#include "ui/file_operation_dialogs.hpp"
#include "ui/local_shortcut.hpp"
#include "ui/main_window.hpp"
#include "ui/port_forward_page.hpp"
#include "ui/terminal_control.hpp"
#include "ui/terminal_page.hpp"
#include "ui/terminal_workspace.hpp"
#include "ui/theme.hpp"
#include "ui/transfer_page.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <commctrl.h>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <objbase.h>
#include <optional>
#include <shlobj.h>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#pragma comment(lib, "Comctl32.lib")
#pragma comment(lib, "Ole32.lib")

namespace SLink::app
{
namespace
{

constexpr int nKStartupFailureExitCode = 1;
constexpr std::string_view sKLocalHostServerId = "local://host";

std::string WideToUtf8(std::wstring_view sText);

transfer::FileUri DesktopDirectoryUri()
{
    PWSTR pDesktopBuffer = nullptr;
    const HRESULT tResult = SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &pDesktopBuffer);
    // 原生缓冲必须先接管；后续字符串分配失败时仍由同一作用域释放。
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> pDesktop(pDesktopBuffer, &CoTaskMemFree);
    if (SUCCEEDED(tResult) && pDesktop && *pDesktop)
    {
        const std::wstring sPath(pDesktop.get());
        return transfer::FileUri::local(WideToUtf8(sPath));
    }
    return transfer::FileUri::local("/");
}

std::wstring WindowsErrorText(const wchar_t *pContext, DWORD nError)
{
    wchar_t *pSystemMessage = nullptr;
    const DWORD nSystemLength =
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr,
                       nError,
                       0,
                       reinterpret_cast<wchar_t *>(&pSystemMessage),
                       0,
                       nullptr);
    // 即便构造上下文或追加系统文字时抛出 bad_alloc，也不能泄漏 LocalAlloc 缓冲。
    const std::unique_ptr<wchar_t, decltype(&LocalFree)> pSystemOwner(pSystemMessage, &LocalFree);
    std::wstring sMessage(pContext);
    sMessage.append(L"\r\n\r\n");
    if (nSystemLength && pSystemOwner)
    {
        sMessage.append(pSystemOwner.get(), nSystemLength);
    }
    else
    {
        sMessage.append(L"Windows 错误：");
        sMessage.append(std::to_wstring(nError));
    }
    while (!sMessage.empty() && (sMessage.back() == L'\r' || sMessage.back() == L'\n'))
    {
        sMessage.pop_back();
    }
    return sMessage;
}

void ShowStartupFailure(const std::wstring &sDetail)
{
    ::SLink::ui::ShowMessageDialog(
        nullptr, sDetail.c_str(), L"SLink 无法启动", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

std::wstring HResultText(HRESULT tResult)
{
    wchar_t chBuffer[16]{};
    swprintf_s(chBuffer, L"0x%08lX", static_cast<unsigned long>(tResult));
    return chBuffer;
}

bool InitializeDpiAwareness()
{
    using SetProcessDpiAwarenessContextFn = BOOL(WINAPI *)(DPI_AWARENESS_CONTEXT);
    const auto tSetProcessDpi = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"));
    if (!tSetProcessDpi)
    {
        // Windows 10/11 always exports this function. Keeping a graceful
        // fallback makes diagnostic builds usable on older hosts.
        return true;
    }
    if (tSetProcessDpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
    {
        return true;
    }
    // A manifest or an embedding host may have established DPI awareness
    // before wWinMain. ERROR_ACCESS_DENIED is success for our purposes.
    return GetLastError() == ERROR_ACCESS_DENIED;
}

bool ProbeApplicationDirectoryWritable(const std::filesystem::path &sApplicationDirectory, std::wstring &sErrorMessage)
{
    const std::filesystem::path sProbe =
        sApplicationDirectory / (L".SLink-root-write-probe-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                 std::to_wstring(GetTickCount64()));
    HANDLE hFile = CreateFileW(sProbe.c_str(),
                               GENERIC_WRITE,
                               0,
                               nullptr,
                               CREATE_NEW,
                               FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY,
                               nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        sErrorMessage =
            WindowsErrorText((L"应用程序目录不可写：\r\n" + sApplicationDirectory.wstring()).c_str(), GetLastError());
        return false;
    }

    constexpr char chKProbe[] = "SLink portable write probe";
    DWORD nBytesWritten = 0;
    const BOOL bWriteResult =
        WriteFile(hFile, chKProbe, static_cast<DWORD>(sizeof(chKProbe) - 1), &nBytesWritten, nullptr);
    const BOOL bFlushResult = bWriteResult ? FlushFileBuffers(hFile) : FALSE;
    DWORD nWriteError = bWriteResult && bFlushResult ? ERROR_SUCCESS : GetLastError();
    if (bWriteResult && bFlushResult && nBytesWritten != sizeof(chKProbe) - 1)
    {
        nWriteError = ERROR_WRITE_FAULT;
    }
    CloseHandle(hFile);

    const BOOL bDeleteResult = DeleteFileW(sProbe.c_str());
    const DWORD nDeleteError = bDeleteResult ? ERROR_SUCCESS : GetLastError();
    if (!bWriteResult || !bFlushResult || nBytesWritten != sizeof(chKProbe) - 1)
    {
        if (!bDeleteResult)
        {
            sErrorMessage = WindowsErrorText(L"便携目录写入检测失败，且探测文件无法删除", nDeleteError);
        }
        else
        {
            sErrorMessage = WindowsErrorText(L"无法写入便携应用程序目录", nWriteError);
        }
        return false;
    }
    if (!bDeleteResult)
    {
        sErrorMessage = WindowsErrorText(L"便携目录探测文件无法删除", nDeleteError);
        return false;
    }
    return true;
}

std::wstring Utf8ToWide(std::string_view sInput)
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

std::string WideToUtf8(std::wstring_view sInput)
{
    if (sInput.empty())
    {
        return {};
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, sInput.data(), static_cast<int>(sInput.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
    {
        return {};
    }
    std::string sResult(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        sInput.data(),
                        static_cast<int>(sInput.size()),
                        sResult.data(),
                        length,
                        nullptr,
                        nullptr);
    return sResult;
}

class CComApartment final
{
public:
    bool Initialize()
    {
        m_tResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        m_bInitialized = SUCCEEDED(m_tResult);
        return m_bInitialized;
    }

    ~CComApartment()
    {
        if (m_bInitialized)
        {
            CoUninitialize();
        }
    }

    HRESULT result() const noexcept
    {
        return m_tResult;
    }

private:
    HRESULT m_tResult{E_UNEXPECTED};
    bool m_bInitialized{};
};

std::wstring FormatFileSize(const std::uint64_t nBytes)
{
    constexpr std::uint64_t nKKilobyte = 1024;
    constexpr std::uint64_t nKMegabyte = 1024 * nKKilobyte;
    constexpr std::uint64_t nKGigabyte = 1024 * nKMegabyte;
    if (nBytes >= nKGigabyte)
    {
        return std::to_wstring(nBytes / nKGigabyte) + L" GB";
    }
    if (nBytes >= nKMegabyte)
    {
        return std::to_wstring(nBytes / nKMegabyte) + L" MB";
    }
    if (nBytes >= nKKilobyte)
    {
        return std::to_wstring(nBytes / nKKilobyte) + L" KB";
    }
    return std::to_wstring(nBytes) + L" B";
}

std::wstring FormatModifiedTime(const std::chrono::system_clock::time_point tValue)
{
    const std::time_t tRaw = std::chrono::system_clock::to_time_t(tValue);
    std::tm tLocal{};
    if (localtime_s(&tLocal, &tRaw) != 0)
    {
        return {};
    }
    wchar_t chBuffer[32]{};
    if (wcsftime(chBuffer, std::size(chBuffer), L"%Y-%m-%d %H:%M", &tLocal) == 0)
    {
        return {};
    }
    return chBuffer;
}

std::wstring FormatPermissions(const std::uint32_t nPermissions)
{
    if (nPermissions == 0)
    {
        return L"—";
    }
    const std::uint32_t nMode = nPermissions & 0777U;
    std::wstring sText(9, L'-');
    static constexpr std::array<wchar_t, 3> arSymbols{L'r', L'w', L'x'};
    for (std::size_t nIndex = 0; nIndex < sText.size(); ++nIndex)
    {
        const std::uint32_t nBit = 1U << (8U - static_cast<unsigned>(nIndex));
        if ((nMode & nBit) != 0)
        {
            sText[nIndex] = arSymbols[nIndex % arSymbols.size()];
        }
    }
    return sText;
}

transfer::ConflictPolicy FromRecoveryConflict(const storage::TransferRecoveryConflictPolicy tValue)
{
    switch (tValue)
    {
    case storage::TransferRecoveryConflictPolicy::Overwrite:
        return transfer::ConflictPolicy::Overwrite;
    case storage::TransferRecoveryConflictPolicy::Skip:
        return transfer::ConflictPolicy::Skip;
    case storage::TransferRecoveryConflictPolicy::AutoRename:
        return transfer::ConflictPolicy::AutoRename;
    case storage::TransferRecoveryConflictPolicy::Resume:
        return transfer::ConflictPolicy::Resume;
    }
    return transfer::ConflictPolicy::Overwrite;
}

bool IsTerminalTransferState(const transfer::TransferState tState)
{
    return tState == transfer::TransferState::Completed || tState == transfer::TransferState::Failed ||
           tState == transfer::TransferState::Cancelled;
}

} // namespace

// 成员声明顺序也表达所有权。业务控制器在 MainWindow 仍有效时停止，传输/编辑端点
// 在 FileSessionController 前释放，最后再关闭 Vault、state.db 和便携日志。
// 以下映射只保存运行期租约和页面关系，不作为第二套持久化来源。
struct Application::Impl
{
    ~Impl()
    {
        // 启动中途抛异常也可能直接析构Impl，而不经过Run末尾的Shutdown。
        // 成员倒序会先销毁会话控制器、再销毁Page；此时禁止视图注销再次回调旧控制器。
        m_pAuthenticationStopping->store(true, std::memory_order_release);
        if (m_pTerminalWorkspace)
        {
            m_pTerminalWorkspace->SetClosingCallback({});
            m_pTerminalWorkspace->SetCreatedCallback({});
        }
        // 异常退出不能依赖成员倒序：后声明的端点map/锁会早于编辑器析构。
        // 显式停止这些生产者，确保仍在执行的resolver不会访问已释放的依赖。
        m_pLocalEditorDirectoryExecutor.reset();
        m_pEditorController.reset();
        const auto tBestEffort = [](auto &&tStage) noexcept
        {
            try
            {
                tStage();
            }
            catch (...)
            {
                core::LogWarn(L"SLink: shutdown stage failed; continuing cleanup.\n");
            }
        };
        tBestEffort(
            [&]
            {
                StopFileProducers();
            });
        tBestEffort(
            [&]
            {
                CloseFileSessions();
            });
        tBestEffort(
            [&]
            {
                StopPortForwarding();
            });
        tBestEffort(
            [&]
            {
                StopTerminalAndFlushStorage();
            });
    }

    std::unique_ptr<storage::AppPaths> m_pPaths;
    std::unique_ptr<storage::StateStore> m_pStateStore;
    std::unique_ptr<storage::ApplicationRepository> m_pRepository;
    std::unique_ptr<storage::Vault> m_pVault;
    std::unique_ptr<storage::RotatingLog> m_pLog;
    // 注册不拥有 log；它必须晚于业务线程、早于日志后端销毁。
    core::CLogSinkRegistration m_tLogRegistration;
    std::unique_ptr<ui::TerminalWorkspace> m_pTerminalWorkspace;
    std::unique_ptr<ui::MainWindow> m_pMainWindow;
    std::shared_ptr<ssh::IUiDispatcher> m_pUiDispatcher;
    std::shared_ptr<std::atomic_bool> m_pAuthenticationStopping = std::make_shared<std::atomic_bool>(false);
    std::shared_ptr<terminal::CommandHistoryService> m_pCommandHistory;
    bool m_bCommandHistoryUnavailable{};
    std::shared_ptr<terminal::CachedPathCompletion> m_pCachedPaths;
    std::shared_ptr<CompletionValidationService> m_pCompletionValidation;
    terminal::CommandHistoryPreferences m_tCommandHistoryPreferences;
    std::unique_ptr<TerminalSessionController> m_pTerminalSessions;
    std::unique_ptr<PortForwardController> m_pPortForwards;
    std::unique_ptr<FirewallHelperClient> m_pFirewallHelper;
    std::unordered_map<std::string, storage::PortForwardRecord> m_arPortForwardRecords;
    std::unique_ptr<FileSessionController> m_pFileSessions;
    std::unique_ptr<TransferSessionPool> m_pTransferSessions;
    std::shared_ptr<transfer::LocalEndpoint> m_pLocalEndpoint;
    std::unique_ptr<ui::detail::BackgroundExecutor> m_pLocalEditorDirectoryExecutor;
    std::shared_ptr<transfer::TransferManager> m_pTransferManager;
    std::unique_ptr<EditorController> m_pEditorController;
    mutable std::mutex m_tEndpointsMutex;
    std::unordered_map<std::string, std::shared_ptr<transfer::IFileEndpoint>> m_arRemoteEndpoints;
    std::unordered_map<std::string, std::string> m_arRemoteInitialDirectories;
    std::unordered_map<std::string, storage::ServerProfile> m_arServerProfiles;
    mutable std::mutex m_tServerProfilesMutex;
    std::timed_mutex m_tTransferAuthenticationMutex;
    std::unordered_map<ui::TransferPaneId, std::string> m_arTransferPaneServers;
    std::unordered_map<ui::TransferPaneId, bool> m_arTransferPaneOwnsConsumer;
    std::unordered_map<ui::TransferPaneId, ssh::ReactorTaskHandle> m_arTransferDirectoryTasks;
    std::unordered_set<std::string> m_arTransferServerLeases;
    std::unordered_map<std::string, ui::TransferPaneId> m_arPendingTransferServers;
    std::unordered_set<std::string> m_arEditorServerConsumers;
    std::unordered_map<std::string, std::vector<std::function<void(Status)>>> m_arEditorServerWaiters;
    std::string m_sActiveEditorServerId;
    std::uint64_t m_nEditorDirectoryGeneration{};
    std::shared_ptr<std::atomic_uint64_t> m_pEditorDirectoryEpoch{std::make_shared<std::atomic_uint64_t>(0)};

    std::uint64_t NextEditorDirectoryGeneration()
    {
        const auto tGeneration = ++m_nEditorDirectoryGeneration;
        m_pEditorDirectoryEpoch->store(tGeneration, std::memory_order_release);
        return tGeneration;
    }
    struct TEditorNavigationHistory
    {
        std::vector<transfer::FileUri> m_arLocations;
        std::size_t m_nIndex{};
    };
    std::unordered_map<std::string, TEditorNavigationHistory> m_arEditorNavigationHistory;
    std::unique_ptr<TransferPersistenceCoordinator> m_pTransferPersistence;

    bool InitializePortableState(ui::theme::Mode &tConfiguredTheme)
    {
        // 存储初始化必须先于窗口：路径是所有数据文件的唯一信任根，主题要在首帧前应用。
        auto tPathsResult = storage::AppPaths::InitializeForCurrentExecutable();
        if (!tPathsResult)
        {
            ShowStartupFailure(L"便携数据目录初始化失败。\r\n\r\n" + tPathsResult.status().message +
                               L"\r\n\r\n程序不会回退写入 AppData、TEMP 或注册表。");
            return false;
        }
        m_pPaths = std::make_unique<storage::AppPaths>(std::move(tPathsResult).value());
        if (!m_pPaths->ContainsInternalPath(m_pPaths->vault_database()) ||
            !m_pPaths->ContainsInternalPath(m_pPaths->data_dir() / L"vault.key"))
        {
            ShowStartupFailure(L"凭据库或密钥路径指向程序目录之外，已停止启动。\r\n\r\n"
                               L"请检查 data\\vault.db 和 data\\vault.key 的符号链接或目录配置。");
            return false;
        }
        // 先取得便携凭据库的生命周期独占锁。第二实例必须在写日志、初始化数据库
        // 或解锁密钥之前退出，不能以“没有凭据库”的降级状态继续覆盖同目录数据。
        auto tOpenedVault = storage::Vault::Open(m_pPaths->vault_database());
        if (tOpenedVault)
        {
            m_pVault = std::move(tOpenedVault).value();
        }
        else if (storage::Vault::IsSupported() || tOpenedVault.status().code != storage::StorageErrc::unsupported)
        {
            ShowStartupFailure(L"无法打开程序目录下的加密凭据库 data\\vault.db。\r\n\r\n" +
                               tOpenedVault.status().message);
            return false;
        }
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, m_pPaths->executable_path().c_str(), nullptr);

        const auto tCrashReporterStatus = storage::CrashReporter::Install(*m_pPaths);
        if (!tCrashReporterStatus)
        {
            ShowStartupFailure(L"无法在程序目录的 logs\\crash 下启用崩溃报告。\r\n\r\n" + tCrashReporterStatus.message +
                               L"\r\n\r\n程序不会回退写入 TEMP、AppData 或其他目录。");
            return false;
        }

        std::wstring sWriteError;
        if (!ProbeApplicationDirectoryWritable(m_pPaths->application_dir(), sWriteError))
        {
            ShowStartupFailure(sWriteError + L"\r\n\r\n请将整个应用目录移动到可写位置后重新启动。"
                                             L"程序不会在 C 盘其他目录创建替代数据。");
            return false;
        }

        auto tOpenedLog = storage::RotatingLog::Open(*m_pPaths);
        if (!tOpenedLog)
        {
            ShowStartupFailure(L"无法在程序目录的 logs 下创建运行日志。\r\n\r\n" + tOpenedLog.status().message +
                               L"\r\n\r\n程序不会回退写入 TEMP、AppData 或其他目录。");
            return false;
        }
        m_pLog = std::move(tOpenedLog).value();
        m_tLogRegistration = core::CLogSinkRegistration(
            [](void *pContext, std::string_view sRecord) noexcept
            {
                try
                {
                    (void)static_cast<storage::RotatingLog *>(pContext)->WriteRecord(sRecord);
                }
                catch (...)
                {
                    // 日志本身失败不能递归记录或打断退出；下次记录仍可尝试写入。
                }
            },
            m_pLog.get());
        core::LogInfo("SLink startup");

        auto tOpenedStore = storage::StateStore::Open(m_pPaths->state_database());
        if (!tOpenedStore)
        {
            ShowStartupFailure(L"无法打开程序目录下的 data\\state.db。\r\n\r\n" + tOpenedStore.status().message);
            return false;
        }
        m_pStateStore = std::move(tOpenedStore).value();

        auto tOpenedRepository = storage::ApplicationRepository::Open(*m_pStateStore);
        if (!tOpenedRepository)
        {
            ShowStartupFailure(L"无法初始化服务器配置仓储。\r\n\r\n" + tOpenedRepository.status().message);
            return false;
        }
        m_pRepository = std::move(tOpenedRepository).value();

        tConfiguredTheme = ui::theme::Mode::Dark;
        const auto tThemeSetting = m_pRepository->GetSetting("appearance_theme");
        if (tThemeSetting && tThemeSetting.value() && *tThemeSetting.value() == "light")
        {
            tConfiguredTheme = ui::theme::Mode::Light;
        }
        ui::theme::SetMode(tConfiguredTheme);
        auto tProfiles = m_pRepository->ListServerProfiles();
        if (!tProfiles)
        {
            ShowStartupFailure(L"无法读取 data\\state.db 中的服务器配置。\r\n\r\n" + tProfiles.status().message);
            return false;
        }
        for (auto &tProfile : tProfiles.value())
        {
            m_arServerProfiles.emplace(tProfile.id, std::move(tProfile));
        }

        if (m_pVault)
        {
            if (const auto tUnlocked = m_pVault->UnlockPortable(); !tUnlocked)
            {
                ShowStartupFailure(L"无法初始化程序目录下的便携凭据库。\r\n\r\n" + tUnlocked.message);
                return false;
            }
        }
        return true;
    }

    std::shared_ptr<terminal::CommandHistoryService> EnsureCommandHistory(bool bManagement = false)
    {
        if (m_pCommandHistory)
        {
            return m_pCommandHistory;
        }
        if (m_bCommandHistoryUnavailable || (!bManagement && !m_tCommandHistoryPreferences.enabled) || !m_pVault ||
            !m_pPaths || m_pAuthenticationStopping->load(std::memory_order_acquire) ||
            !m_pPaths->ContainsInternalPath(m_pPaths->terminal_history_database()))
        {
            return {};
        }
        // 只在首个可采集会话或用户打开历史管理时初始化；空载不加载数据库、密钥和线程。
        auto tOpened =
            terminal::CommandHistoryService::Open(m_pPaths->terminal_history_database(),
                                                  *m_pVault,
                                                  [this](std::string sKey, std::span<const std::byte> arSecret)
                                                  {
                                                      return m_pVault->Put(std::move(sKey), arSecret);
                                                  });
        if (!tOpened)
        {
            m_bCommandHistoryUnavailable = true;
            if (m_pLog)
            {
                core::LogWarn("Terminal command history unavailable; terminal remains enabled");
            }
            return {};
        }
        m_pCommandHistory = std::move(tOpened).value();
        m_pCommandHistory->SetPreferences(m_tCommandHistoryPreferences);
        std::vector<std::string> arConfiguredServers;
        arConfiguredServers.reserve(m_arServerProfiles.size());
        for (const auto &[id, profile] : m_arServerProfiles)
        {
            (void)profile;
            arConfiguredServers.push_back(id);
        }
        (void)m_pCommandHistory->PruneServers(
            std::move(arConfiguredServers),
            [this](auto tStatus)
            {
                if (!tStatus && m_pLog)
                {
                    core::LogWarn("Terminal history orphan cleanup deferred; retry remains scheduled");
                }
            });
        return m_pCommandHistory;
    }

    std::shared_ptr<transfer::IFileEndpoint> EndpointFor(const transfer::FileUri &tUri) const
    {
        if (tUri.is_local())
        {
            return m_pLocalEndpoint;
        }
        if (m_pFileSessions)
        {
            if (auto tEndpoint = m_pFileSessions->EndpointFor(tUri))
            {
                return tEndpoint;
            }
        }
        std::scoped_lock tLock(m_tEndpointsMutex);
        const auto tFound = m_arRemoteEndpoints.find(tUri.authority());
        return tFound == m_arRemoteEndpoints.end() ? nullptr : tFound->second;
    }

    Result<std::shared_ptr<transfer::IFileEndpoint>> OpenTransferConnection(std::string_view sServerId,
                                                                            ssh::OperationCancelled tCancelled)
    {
        const auto tShouldCancel = [tStopping = m_pAuthenticationStopping, tCancelled = std::move(tCancelled)]
        {
            return tStopping->load(std::memory_order_acquire) || (tCancelled && tCancelled());
        };
        if (tShouldCancel())
        {
            return Status{ErrorCode::cancelled, L"传输连接已取消。"};
        }
        if (!m_pFileSessions)
        {
            return Status{ErrorCode::unsupported, L"SFTP 文件会话控制器尚未初始化。"};
        }
        storage::ServerProfile tProfile;
        {
            std::scoped_lock tLock(m_tServerProfilesMutex);
            const auto tFound = m_arServerProfiles.find(std::string(sServerId));
            if (tFound == m_arServerProfiles.end())
            {
                return Status{ErrorCode::not_found, L"服务器配置已不存在。"};
            }
            tProfile = tFound->second;
        }

        // Vault 访问和未保存密码提示串行执行，防止并行扩容连接时弹出多次认证交互。
        // SecureBuffer 随后移动到独立连接，认证结束即由 FileSessionController 清零。
        auto tAuthentication = [this, &tProfile, &tShouldCancel]() -> Result<FileSessionAuthentication>
        {
            std::unique_lock tAuthenticationLock(m_tTransferAuthenticationMutex, std::defer_lock);
            // 等其他服务器认证时也要能响应当前文件暂停/取消，不能卡在无期限 mutex 等待。
            while (!tShouldCancel())
            {
                if (tAuthenticationLock.try_lock_for(std::chrono::milliseconds(20)))
                {
                    if (tShouldCancel())
                    {
                        break;
                    }
                    return FileAuthenticationFor(tProfile, true, tShouldCancel);
                }
            }
            return Status{ErrorCode::cancelled, L"传输认证已取消。"};
        }();
        if (!tAuthentication)
        {
            return tAuthentication.status();
        }
        return m_pFileSessions->OpenDedicated(
            std::move(tProfile), std::move(tAuthentication).value(), FileHostKeyPolicy::require_known, tShouldCancel);
    }

    void RestoreTransferJobs()
    {
        // 从 state.db 只恢复排队、暂停和失败的父任务。目录子项不落库，恢复后由
        // TransferManager 重新扫描；无效 URI 或策略记录会被拒绝并从恢复集合清理。
        if (!m_pRepository || !m_pTransferManager)
        {
            return;
        }
        auto tRecords = m_pRepository->ListTransferRecovery();
        if (!tRecords)
        {
            ShowOperationError(L"无法恢复传输任务", {ErrorCode::io_error, tRecords.status().message});
            return;
        }

        std::size_t nRejected = 0;
        for (const auto &tRecord : tRecords.value())
        {
            try
            {
                auto tSource = transfer::FileUri::parse(tRecord.source_uri);
                auto tTarget = transfer::FileUri::parse(tRecord.target_uri);
                auto tEffective = transfer::FileUri::parse(tRecord.effective_target_uri);
                if (tTarget.scheme() != tEffective.scheme() || tTarget.authority() != tEffective.authority())
                {
                    throw std::invalid_argument("Recovery target endpoint does not match");
                }

                auto tConflict = FromRecoveryConflict(tRecord.conflict);
                // A non-empty partial destination must continue at the actual
                // effective target, including an automatically renamed target.
                if (tRecord.bytes_transferred != 0)
                {
                    tTarget = tEffective;
                    tConflict = transfer::ConflictPolicy::Resume;
                }

                transfer::TransferJob tJob;
                tJob.id = tRecord.id;
                tJob.spec = {std::move(tSource), std::move(tTarget), tConflict, tRecord.move, tRecord.verify_sha256};
                tJob.effective_target = std::move(tEffective);
                tJob.state = tRecord.state == storage::TransferRecoveryState::Failed ? transfer::TransferState::Failed
                                                                                     : transfer::TransferState::Paused;
                tJob.bytes_transferred = tRecord.bytes_transferred;
                tJob.bytes_total = tRecord.bytes_total;
                tJob.error = tRecord.error;
                (void)m_pTransferManager->restore(std::move(tJob));
            }
            catch (...)
            {
                ++nRejected;
                (void)m_pRepository->RemoveTransferRecovery(tRecord.id);
            }
        }

        if (nRejected != 0 && m_pMainWindow)
        {
            const std::wstring sMessage =
                L"有 " + std::to_wstring(nRejected) + L" 条传输恢复记录无效，已安全移除；其他任务仍可继续。";
            ::SLink::ui::ShowMessageDialog(
                m_pMainWindow->hwnd(), sMessage.c_str(), L"传输恢复", MB_OK | MB_ICONWARNING);
        }
    }

    bool TransferJobUsesServer(const transfer::TransferJob &tJob, std::string_view sServerId) const
    {
        if (IsTerminalTransferState(tJob.state))
        {
            return false;
        }
        return (tJob.spec.source.is_sftp() && tJob.spec.source.authority() == sServerId) ||
               (tJob.spec.target.is_sftp() && tJob.spec.target.authority() == sServerId);
    }

    void MaybeReleaseTransferLease(std::string_view sServerId)
    {
        const std::string sId(sServerId);
        if (!m_pFileSessions)
        {
            return;
        }
        for (const auto &[pane_id, pane_server] : m_arTransferPaneServers)
        {
            (void)pane_id;
            if (pane_server == sId)
            {
                return;
            }
        }
        if (m_pTransferManager)
        {
            for (const auto &tJob : m_pTransferManager->jobs())
            {
                if (TransferJobUsesServer(tJob, sId))
                {
                    return;
                }
            }
        }

        if (m_pTransferSessions)
        {
            m_pTransferSessions->CloseServer(sId);
        }
        if (!m_arTransferServerLeases.contains(sId))
        {
            return;
        }
        m_arTransferServerLeases.erase(sId);
        m_pFileSessions->Close(sId);
        if (m_pFileSessions->consumer_count(sId) == 0)
        {
            std::scoped_lock tLock(m_tEndpointsMutex);
            m_arRemoteEndpoints.erase(sId);
            m_arRemoteInitialDirectories.erase(sId);
        }
    }

    Status EnsureVaultUnlocked()
    {
        if (!m_pVault)
        {
            return {ErrorCode::unsupported, L"当前构建没有可用的 libsodium 凭据库。"};
        }
        if (m_pVault->is_unlocked())
        {
            return Status::ok();
        }
        const auto tUnlocked = m_pVault->UnlockPortable();
        if (!tUnlocked)
        {
            return {ErrorCode::io_error, tUnlocked.message};
        }
        return Status::ok();
    }

    ssh::KeyboardResponseCallback KeyboardResponder(const storage::ServerProfile &tProfile,
                                                    ssh::OperationCancelled tExternalCancelled = {},
                                                    std::function<HWND()> hOwnerResolver = {}) const
    {
        const auto tDispatcher = m_pUiDispatcher;
        const HWND hOwner = m_pMainWindow ? m_pMainWindow->hwnd() : nullptr;
        const std::wstring sServerName = Utf8ToWide(tProfile.name);
        return [tDispatcher,
                hOwner,
                sServerName,
                tStopping = m_pAuthenticationStopping,
                tOwnerResolver = std::move(hOwnerResolver),
                tExternalCancelled = std::move(tExternalCancelled)](
                   const std::string_view sName,
                   const std::string_view sInstruction,
                   const std::span<const ssh::KeyboardPrompt> arPrompts,
                   const ssh::AuthenticationCancelled &tCancelled) -> Result<std::vector<std::string>>
        {
            const auto tCancel = [tStopping, tCancelled, tExternalCancelled]
            {
                return tStopping->load(std::memory_order_acquire) || (tCancelled && tCancelled()) ||
                       (tExternalCancelled && tExternalCancelled());
            };
            if (!tDispatcher || tCancel())
            {
                return Status{ErrorCode::cancelled, L"keyboard-interactive 认证窗口已不可用。"};
            }
            auto tState = std::make_shared<InteractiveAuthRequest>();
            std::vector<ssh::KeyboardPrompt> arPromptCopy(arPrompts.begin(), arPrompts.end());
            const std::wstring sTitle = sServerName.empty() ? L"SSH keyboard-interactive" : L"认证 " + sServerName;
            const std::wstring sNameText = Utf8ToWide(sName);
            const std::wstring sInstructionText = Utf8ToWide(sInstruction);
            try
            {
                tDispatcher->post(
                    [tState,
                     hOwner,
                     sTitle,
                     sNameText,
                     sInstructionText,
                     tCancel,
                     tOwnerResolver,
                     tPromptCopy = std::move(arPromptCopy)]() mutable
                    {
                        std::vector<std::string> arResponses;
                        try
                        {
                            arResponses.reserve(tPromptCopy.size());
                            Status tFailure = Status::ok();
                            for (const auto &tPrompt : tPromptCopy)
                            {
                                // 只有UI线程访问Workspace；每个问题真正显示时解析现宿主，
                                // 不沿用终端在主窗口开始连接时的旧owner。
                                const HWND hPromptOwner = tOwnerResolver ? tOwnerResolver() : hOwner;
                                if (tCancel() || tState->abandoned() || !IsWindow(hPromptOwner))
                                {
                                    tFailure = {ErrorCode::cancelled, L"交互认证已取消。"};
                                    break;
                                }
                                std::wstring sDescription;
                                if (!sNameText.empty())
                                {
                                    sDescription += sNameText + L"\r\n";
                                }
                                if (!sInstructionText.empty())
                                {
                                    sDescription += sInstructionText + L"\r\n";
                                }
                                sDescription += Utf8ToWide(tPrompt.text);
                                auto tValue =
                                    ui::ShowCredentialPrompt(hPromptOwner,
                                                             sTitle,
                                                             std::move(sDescription),
                                                             !tPrompt.echo,
                                                             {},
                                                             [tState, tCancel, tOwnerResolver]
                                                             {
                                                                 return tCancel() || tState->abandoned() ||
                                                                        (tOwnerResolver && !IsWindow(tOwnerResolver()));
                                                             });
                                if (!tValue)
                                {
                                    tFailure = {ErrorCode::cancelled,
                                                L"用户取消了 keyboard-interactive "
                                                L"认证。"};
                                    break;
                                }
                                try
                                {
                                    arResponses.push_back(WideToUtf8(*tValue));
                                }
                                catch (...)
                                {
                                    if (!tValue->empty())
                                    {
                                        SecureZeroMemory(tValue->data(), tValue->size() * sizeof(wchar_t));
                                    }
                                    throw;
                                }
                                if (!tValue->empty())
                                {
                                    SecureZeroMemory(tValue->data(), tValue->size() * sizeof(wchar_t));
                                }
                            }
                            if (tFailure)
                            {
                                tState->Complete(std::move(arResponses));
                            }
                            else
                            {
                                for (auto &tResponse : arResponses)
                                {
                                    if (!tResponse.empty())
                                    {
                                        SecureZeroMemory(tResponse.data(), tResponse.size());
                                    }
                                }
                                tState->Complete(std::move(tFailure));
                            }
                        }
                        catch (...)
                        {
                            for (auto &tResponse : arResponses)
                            {
                                if (!tResponse.empty())
                                {
                                    SecureZeroMemory(tResponse.data(), tResponse.size());
                                }
                            }
                            tState->Complete(Status{ErrorCode::io_error, L"无法完成交互认证窗口操作。"});
                        }
                    });
            }
            catch (...)
            {
                return Status{ErrorCode::io_error, L"无法调度 keyboard-interactive 认证窗口。"};
            }

            return tState->Wait(tCancel);
        };
    }

    Result<TerminalAuthentication> AuthenticationFor(const storage::ServerProfile &tProfile,
                                                     bool bAllowInteraction = true,
                                                     ssh::OperationCancelled tCancelled = {},
                                                     std::function<HWND()> hOwnerResolver = {})
    {
        // 把 credential_ref 解析为一次性终端认证对象。Vault 解密结果移动进 SecureBuffer，
        // 格式错误或用户取消都在进入 Reactor 前返回。
        TerminalAuthentication tResult;
        if (m_pAuthenticationStopping->load(std::memory_order_acquire) || (tCancelled && tCancelled()))
        {
            return Status{ErrorCode::cancelled, L"认证已取消。"};
        }
        tResult.username = tProfile.username;
        switch (tProfile.authentication)
        {
        case storage::AuthenticationKind::OpenSshAgent:
            tResult.mode = TerminalAuthentication::Mode::open_ssh_agent;
            return std::move(tResult);
        case storage::AuthenticationKind::KeyboardInteractive:
            if (!bAllowInteraction)
            {
                return Status{ErrorCode::unsupported, L"后台补全不执行交互认证。"};
            }
            tResult.mode = TerminalAuthentication::Mode::keyboard_interactive;
            tResult.keyboard_respond = KeyboardResponder(tProfile, tCancelled, hOwnerResolver);
            return std::move(tResult);
        case storage::AuthenticationKind::Password:
        case storage::AuthenticationKind::PrivateKey:
            break;
        }

        if (tProfile.credential_ref)
        {
            if (const auto tUnlocked = EnsureVaultUnlocked(); !tUnlocked)
            {
                return tUnlocked;
            }
            auto tEncoded = m_pVault->Get(*tProfile.credential_ref);
            if (!tEncoded)
            {
                return Status{ErrorCode::authentication_failed, tEncoded.status().message};
            }
            auto tDecoded = DecodeStoredCredential(tEncoded.value().bytes());
            tEncoded.value().clear();
            if (!tDecoded)
            {
                return Status{ErrorCode::authentication_failed, tDecoded.status().message};
            }
            auto tCredential = std::move(tDecoded).value();
            if (tProfile.authentication == storage::AuthenticationKind::Password)
            {
                if (tCredential.kind != StoredCredentialKind::Password)
                {
                    return Status{ErrorCode::authentication_failed, L"服务器认证方式与加密凭据类型不匹配。"};
                }
                tResult.mode = TerminalAuthentication::Mode::password;
                tResult.secret = std::move(tCredential.password);
                return std::move(tResult);
            }
            if (tCredential.kind != StoredCredentialKind::PrivateKey || tCredential.private_key.empty())
            {
                return Status{ErrorCode::authentication_failed, L"服务器认证方式与加密私钥凭据不匹配。"};
            }
            tResult.mode = TerminalAuthentication::Mode::private_key;
            tResult.private_key = std::move(tCredential.private_key);
            tResult.private_key_passphrase = std::move(tCredential.private_key_passphrase);
            return std::move(tResult);
        }

        if (tProfile.authentication == storage::AuthenticationKind::PrivateKey)
        {
            return Status{ErrorCode::authentication_failed,
                          L"该服务器没有关联加密私钥。请在“设置 → "
                          L"服务器管理”中保存私钥。"};
        }

        if (!bAllowInteraction)
        {
            return Status{ErrorCode::authentication_failed, L"后台补全没有可用的已保存凭据。"};
        }

        const HWND hPromptOwner = hOwnerResolver ? hOwnerResolver() : m_pMainWindow->hwnd();
        if (!IsWindow(hPromptOwner))
        {
            return Status{ErrorCode::cancelled, L"终端窗口已关闭，认证已取消。"};
        }
        auto tPassword =
            ui::ShowCredentialPrompt(hPromptOwner,
                                     L"连接 " + Utf8ToWide(tProfile.name),
                                     L"请输入 " + Utf8ToWide(tProfile.username) + L"@" + Utf8ToWide(tProfile.host) +
                                         L" 的 SSH 密码。\r\n此密码仅用于本次连接，不会保存。",
                                     true,
                                     {},
                                     [tStopping = m_pAuthenticationStopping, tCancelled, hOwnerResolver]
                                     {
                                         // 只在弹窗的UI计时器检查标签寿命，不把Workspace访问带到认证线程。
                                         return tStopping->load(std::memory_order_acquire) ||
                                                (tCancelled && tCancelled()) ||
                                                (hOwnerResolver && !IsWindow(hOwnerResolver()));
                                     });
        if (!tPassword)
        {
            return Status{ErrorCode::cancelled, L"用户取消了密码输入。"};
        }
        std::string sPasswordUtf8;
        try
        {
            sPasswordUtf8 = WideToUtf8(*tPassword);
        }
        catch (...)
        {
            if (!tPassword->empty())
            {
                SecureZeroMemory(tPassword->data(), tPassword->size() * sizeof(wchar_t));
            }
            return Status{ErrorCode::io_error, L"无法转换临时密码。"};
        }
        if (!tPassword->empty())
        {
            SecureZeroMemory(tPassword->data(), tPassword->size() * sizeof(wchar_t));
        }
        try
        {
            tResult.secret = storage::SecureBuffer(sPasswordUtf8.size());
        }
        catch (...)
        {
            if (!sPasswordUtf8.empty())
            {
                SecureZeroMemory(sPasswordUtf8.data(), sPasswordUtf8.size());
            }
            return Status{ErrorCode::io_error, L"无法分配锁定内存保存临时密码。"};
        }
        if (!sPasswordUtf8.empty())
        {
            std::memcpy(tResult.secret.bytes().data(), sPasswordUtf8.data(), sPasswordUtf8.size());
            SecureZeroMemory(sPasswordUtf8.data(), sPasswordUtf8.size());
        }
        tResult.mode = TerminalAuthentication::Mode::password;
        return std::move(tResult);
    }

    Result<FileSessionAuthentication> FileAuthenticationFor(const storage::ServerProfile &tProfile,
                                                            bool bAllowInteraction = true,
                                                            ssh::OperationCancelled tCancelled = {})
    {
        auto tTerminal = AuthenticationFor(tProfile, bAllowInteraction, std::move(tCancelled));
        if (!tTerminal)
        {
            return tTerminal.status();
        }
        auto tValue = std::move(tTerminal).value();
        switch (tValue.mode)
        {
        case TerminalAuthentication::Mode::password:
            return FileSessionAuthentication{FilePasswordAuthentication{std::move(tValue.secret)}};
        case TerminalAuthentication::Mode::private_key:
            return FileSessionAuthentication{FilePrivateKeyAuthentication{
                {}, std::move(tValue.private_key), std::move(tValue.private_key_passphrase)}};
        case TerminalAuthentication::Mode::open_ssh_agent:
            return FileSessionAuthentication{FileAgentAuthentication{}};
        case TerminalAuthentication::Mode::keyboard_interactive:
            return FileSessionAuthentication{FileKeyboardInteractiveAuthentication{std::move(tValue.keyboard_respond)}};
        }
        return Status{ErrorCode::unsupported, L"未知的 SSH 认证方式。"};
    }

    bool
    ConfirmHostKey(const storage::ServerProfile &tProfile, const ssh::HostKeyInfo &tKey, HWND hOwner = nullptr) const
    {
        const std::wstring sText = L"这是首次连接到该服务器：\r\n\r\n" + Utf8ToWide(tProfile.name) + L"\r\n" +
                                   Utf8ToWide(tProfile.host) + L":" + std::to_wstring(tProfile.port) +
                                   L"\r\n\r\n算法：" + Utf8ToWide(tKey.algorithm) + L"\r\nSHA-256 指纹：\r\n" +
                                   Utf8ToWide(tKey.sha256_fingerprint) +
                                   L"\r\n\r\n仅在你已经通过可信渠道核对指纹后选择“是”。";
        return ::SLink::ui::ShowMessageDialog(hOwner ? hOwner : m_pMainWindow->hwnd(),
                                              sText.c_str(),
                                              L"确认 SSH 主机密钥",
                                              MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
    }

    void ShowOperationError(std::wstring_view sTitle, const Status &tStatus) const
    {
        if (tStatus.code() == ErrorCode::cancelled || !m_pMainWindow)
        {
            return;
        }
        ::SLink::ui::ShowMessageDialog(
            m_pMainWindow->hwnd(), tStatus.message().c_str(), std::wstring(sTitle).c_str(), MB_OK | MB_ICONERROR);
    }

    using FileOpenCompletion = std::function<void(Status, std::shared_ptr<ssh::ReactorEndpoint>, std::string)>;

    void OpenFileSessionAttempt(storage::ServerProfile tProfile,
                                const FileHostKeyPolicy tPolicy,
                                FileOpenCompletion tCompletion)
    {
        // 每次尝试都重新从 Vault 取得凭据。首次 unknown host key 由上层确认后以
        // accept_new 重试；mismatch 没有自动覆盖路径。
        if (!m_pFileSessions)
        {
            tCompletion({ErrorCode::unsupported, L"SFTP 文件会话控制器尚未初始化。"}, nullptr, {});
            return;
        }
        auto tAuthentication = FileAuthenticationFor(tProfile);
        if (!tAuthentication)
        {
            tCompletion(tAuthentication.status(), nullptr, {});
            return;
        }
        // Keep the profile used by the completion separate from the value
        // passed to AsyncOpen. Function argument evaluation order is not
        // guaranteed; capturing `profile = std::move(profile)` in the lambda
        // from the same call could move its strings before AsyncOpen received
        // its copy, producing an empty id/host/username for SFTP only.
        auto tCompletionProfile = tProfile;
        (void)m_pFileSessions->AsyncOpen(
            std::move(tProfile),
            std::move(tAuthentication).value(),
            tPolicy,
            [this, tProfile = std::move(tCompletionProfile), tPolicy, tCompletion = std::move(tCompletion)](
                FileSessionOpenResult tResult) mutable
            {
                if (tPolicy == FileHostKeyPolicy::require_known && tResult.host_key_confirmation_required())
                {
                    if (ConfirmHostKey(tProfile, *tResult.host_key))
                    {
                        OpenFileSessionAttempt(
                            std::move(tProfile), FileHostKeyPolicy::accept_new, std::move(tCompletion));
                    }
                    else
                    {
                        tCompletion(
                            {ErrorCode::host_key_rejected, L"首次连接的主机密钥未获确认，连接已取消。"}, nullptr, {});
                    }
                    return;
                }
                if (tResult.status && tResult.endpoint)
                {
                    std::scoped_lock tLock(m_tEndpointsMutex);
                    m_arRemoteEndpoints[tProfile.id] = tResult.endpoint;
                    m_arRemoteInitialDirectories[tProfile.id] = tResult.initial_directory;
                }
                tCompletion(
                    std::move(tResult.status), std::move(tResult.endpoint), std::move(tResult.initial_directory));
            });
    }

    void OpenTransferServer(std::string sServerId, std::optional<ui::TransferPaneId> tExistingPane = std::nullopt)
    {
        // 防止同一服务器被连续双击并发打开。第一次成功连接保留服务器级传输租约，
        // 后续每个可见窗格另持消费者，使关闭窗格不会中断排队或活动传输。
        if (sServerId == sKLocalHostServerId)
        {
            if (m_pMainWindow)
            {
                m_pMainWindow->transfer_page().AddLocalPane(L"本地主机");
            }
            return;
        }
        const auto tFound = m_arServerProfiles.find(sServerId);
        if (tFound == m_arServerProfiles.end() || !m_pMainWindow)
        {
            return;
        }
        if (m_arPendingTransferServers.contains(sServerId))
        {
            return;
        }
        const auto tProfile = tFound->second;
        const ui::TransferPaneId tPaneId =
            tExistingPane ? *tExistingPane
                          : m_pMainWindow->transfer_page().AddPendingRemotePane(Utf8ToWide(tProfile.name), tProfile.id);
        m_arPendingTransferServers.emplace(sServerId, tPaneId);
        m_pMainWindow->transfer_page().SetPaneViewState(
            tPaneId, {ui::ViewPhase::Connecting, L"正在连接服务器…", ui::ViewRecoveryAction::None});
        OpenFileSessionAttempt(
            tProfile,
            FileHostKeyPolicy::require_known,
            [this, tServerId = std::move(sServerId), tProfile, tPaneId](
                Status tStatus, std::shared_ptr<ssh::ReactorEndpoint> pEndpoint, std::string sInitialDirectory)
            {
                const auto tPending = m_arPendingTransferServers.find(tServerId);
                if (tPending == m_arPendingTransferServers.end() || tPending->second != tPaneId || !m_pMainWindow ||
                    !m_pMainWindow->transfer_page().pane_location(tPaneId))
                {
                    if (tStatus && pEndpoint && m_pFileSessions)
                    {
                        m_pFileSessions->Close(tServerId);
                    }
                    return;
                }
                m_arPendingTransferServers.erase(tPending);
                const auto tShowError = [&](const Status &tError)
                {
                    const bool bManage = tError.code() == ErrorCode::authentication_failed ||
                                         tError.code() == ErrorCode::host_key_rejected ||
                                         tError.code() == ErrorCode::invalid_argument ||
                                         !m_arServerProfiles.contains(tServerId);
                    m_pMainWindow->transfer_page().SetPaneViewState(
                        tPaneId,
                        {ui::ViewPhase::Error,
                         tError.message().empty() ? L"无法连接服务器" : tError.message(),
                         bManage ? ui::ViewRecoveryAction::ManageServer : ui::ViewRecoveryAction::Retry});
                };
                if (!tStatus || !pEndpoint)
                {
                    tShowError(tStatus);
                    return;
                }
                const auto tCurrent = m_arServerProfiles.find(tProfile.id);
                if (tCurrent == m_arServerProfiles.end() ||
                    !storage::SameConnectionParameters(tCurrent->second, tProfile))
                {
                    if (m_pFileSessions)
                    {
                        m_pFileSessions->Close(tProfile.id);
                    }
                    tShowError({ErrorCode::conflict, L"连接期间服务器配置发生变化，请重新打开。"});
                    return;
                }
                if (!m_pMainWindow->transfer_page().BindPaneEndpoint(
                        tPaneId,
                        std::move(pEndpoint),
                        transfer::FileUri::sftp(tProfile.id, std::move(sInitialDirectory))))
                {
                    if (m_pFileSessions)
                    {
                        m_pFileSessions->Close(tProfile.id);
                    }
                    tShowError({ErrorCode::io_error, L"无法加载远程文件面板。"});
                    return;
                }
                m_arTransferPaneServers[tPaneId] = tProfile.id;
                // The first successful open for a server becomes an
                // application-level transfer lease. It remains connected
                // until TransferManager has stopped at shutdown, so closing
                // the last visible pane cannot invalidate an active or queued
                // transfer. Later pane opens own an additional consumer.
                m_arTransferPaneOwnsConsumer[tPaneId] = !m_arTransferServerLeases.insert(tProfile.id).second;
            });
    }

    void CloseTransferPane(const ui::TransferPaneId tPaneId)
    {
        const auto tDirectoryTask = m_arTransferDirectoryTasks.find(tPaneId);
        if (tDirectoryTask != m_arTransferDirectoryTasks.end())
        {
            tDirectoryTask->second.cancel();
            m_arTransferDirectoryTasks.erase(tDirectoryTask);
        }
        for (auto tPending = m_arPendingTransferServers.begin(); tPending != m_arPendingTransferServers.end();
             ++tPending)
        {
            if (tPending->second == tPaneId)
            {
                m_arPendingTransferServers.erase(tPending);
                break;
            }
        }
        const auto tFound = m_arTransferPaneServers.find(tPaneId);
        if (tFound == m_arTransferPaneServers.end() || !m_pFileSessions)
        {
            return;
        }
        const std::string sServerId = tFound->second;
        m_arTransferPaneServers.erase(tFound);
        const auto tOwnership = m_arTransferPaneOwnsConsumer.find(tPaneId);
        const bool bOwnsConsumer = tOwnership != m_arTransferPaneOwnsConsumer.end() && tOwnership->second;
        if (tOwnership != m_arTransferPaneOwnsConsumer.end())
        {
            m_arTransferPaneOwnsConsumer.erase(tOwnership);
        }
        if (bOwnsConsumer)
        {
            m_pFileSessions->Close(sServerId);
        }
        if (m_pFileSessions->consumer_count(sServerId) == 0)
        {
            std::scoped_lock tLock(m_tEndpointsMutex);
            m_arRemoteEndpoints.erase(sServerId);
            m_arRemoteInitialDirectories.erase(sServerId);
        }
        MaybeReleaseTransferLease(sServerId);
    }

    void InvalidateSharedFileSession(const std::string &sServerId)
    {
        // FileSessionController 的 consumer 计数只对活连接有意义。一旦 I/O 已经
        // 证实共享会话损坏，同时丢弃应用层所有“已持有”标记，避免新
        // 会话被旧面板的 Close 误减计数。可见旧面板仍保留，用户重新打开
        // 服务器时会取得新消费者。
        m_arEditorServerConsumers.erase(sServerId);
        m_arTransferServerLeases.erase(sServerId);
        for (const auto &[pane_id, pane_server_id] : m_arTransferPaneServers)
        {
            if (pane_server_id == sServerId)
            {
                m_arTransferPaneOwnsConsumer[pane_id] = false;
            }
        }
        if (m_pFileSessions)
        {
            m_pFileSessions->Invalidate(sServerId);
        }
        std::scoped_lock tLock(m_tEndpointsMutex);
        m_arRemoteEndpoints.erase(sServerId);
        m_arRemoteInitialDirectories.erase(sServerId);
    }

    static bool IsRecoverableEditorSessionFailure(const Status &tStatus) noexcept
    {
        switch (tStatus.code())
        {
        case ErrorCode::not_found:
        case ErrorCode::io_error:
        case ErrorCode::network_error:
        case ErrorCode::protocol_error:
            return true;
        default:
            return false;
        }
    }

    void ShowEditorDirectoryError(const Status &tStatus)
    {
        if (!m_pMainWindow)
        {
            return;
        }
        const bool bManage =
            tStatus.code() == ErrorCode::authentication_failed || tStatus.code() == ErrorCode::host_key_rejected ||
            (!m_arServerProfiles.contains(m_sActiveEditorServerId) && m_sActiveEditorServerId != sKLocalHostServerId);
        m_pMainWindow->editor_page().SetDirectoryState(
            {ui::ViewPhase::Error,
             tStatus.message().empty() ? L"无法读取目录" : tStatus.message(),
             bManage ? ui::ViewRecoveryAction::ManageServer : ui::ViewRecoveryAction::Retry});
    }

    void RetryEditorDirectory()
    {
        if (m_sActiveEditorServerId.empty())
        {
            return;
        }
        const auto tFound = m_arEditorNavigationHistory.find(m_sActiveEditorServerId);
        if (tFound == m_arEditorNavigationHistory.end() || tFound->second.m_arLocations.empty())
        {
            LoadEditorInitialDirectory(m_sActiveEditorServerId);
            return;
        }
        LoadEditorDirectory(m_sActiveEditorServerId, tFound->second.m_arLocations[tFound->second.m_nIndex], false);
    }

    void EnsureEditorServer(std::string sServerId, std::function<void(Status)> tCompletion)
    {
        // 编辑器按服务器共享一个文件会话消费者。连接中的重复请求合并到 waiters，
        // 连接完成后一次性唤醒，避免同时打开多个文件时重复认证。
        if (sServerId == sKLocalHostServerId)
        {
            tCompletion(Status::ok());
            return;
        }
        if (m_arEditorServerConsumers.contains(sServerId))
        {
            // keepalive 会在底层淘汰断线会话，但应用层的编辑器消费者
            // 标记不能因此就视为连接仍存在。用控制器索引做无阻塞校验，
            // 记录已消失时立即进入下方的正常重连流程。
            const auto tProbe = transfer::FileUri::sftp(sServerId, "/");
            if (m_pFileSessions && m_pFileSessions->EndpointFor(tProbe))
            {
                tCompletion(Status::ok());
                return;
            }
            InvalidateSharedFileSession(sServerId);
        }
        if (auto tWaiting = m_arEditorServerWaiters.find(sServerId); tWaiting != m_arEditorServerWaiters.end())
        {
            tWaiting->second.push_back(std::move(tCompletion));
            return;
        }
        const auto tProfile = m_arServerProfiles.find(sServerId);
        if (tProfile == m_arServerProfiles.end())
        {
            tCompletion({ErrorCode::not_found, L"服务器配置已不存在。"});
            return;
        }
        m_arEditorServerWaiters[sServerId].push_back(std::move(tCompletion));
        OpenFileSessionAttempt(
            tProfile->second,
            FileHostKeyPolicy::require_known,
            [this, sServerId](Status tStatus, std::shared_ptr<ssh::ReactorEndpoint> pEndpoint, std::string) mutable
            {
                auto tWaiting = m_arEditorServerWaiters.find(sServerId);
                if (tStatus && pEndpoint)
                {
                    m_arEditorServerConsumers.insert(sServerId);
                    if (m_pEditorController)
                    {
                        m_pEditorController->RebindEndpoint(sServerId, pEndpoint);
                        m_pEditorController->RecoverUnsaved();
                    }
                }
                std::vector<std::function<void(Status)>> arCallbacks;
                if (tWaiting != m_arEditorServerWaiters.end())
                {
                    arCallbacks = std::move(tWaiting->second);
                    m_arEditorServerWaiters.erase(tWaiting);
                }
                for (auto &tCallback : arCallbacks)
                {
                    tCallback(tStatus);
                }
            });
    }

    void PresentEditorDirectory(const std::string &sServerId,
                                const transfer::FileUri &tDirectory,
                                std::vector<transfer::DirectoryEntry> arDirectoryEntries,
                                const std::uint64_t nGeneration)
    {
        if (!m_pMainWindow || nGeneration != m_nEditorDirectoryGeneration || sServerId != m_sActiveEditorServerId)
        {
            return;
        }
        std::vector<ui::EditorFileEntry> arEntries;
        if (tDirectory.parent() != tDirectory)
        {
            ui::EditorFileEntry tParent;
            tParent.name = L"..";
            tParent.status = L"上级目录";
            tParent.directory = true;
            arEntries.push_back(std::move(tParent));
        }
        arEntries.reserve(arEntries.size() + arDirectoryEntries.size());
        for (const auto &tItem : arDirectoryEntries)
        {
            if (tItem.name.empty() || tItem.name.front() == '.')
            {
                continue;
            }
            const bool bIsDirectory = tItem.stat.kind == transfer::FileKind::Directory;
            ui::EditorFileEntry tEntry;
            tEntry.name = Utf8ToWide(tItem.name);
            tEntry.size = bIsDirectory ? std::wstring{} : FormatFileSize(tItem.stat.size);
            tEntry.modified = FormatModifiedTime(tItem.stat.modified);
            tEntry.directory = bIsDirectory;
            tEntry.local_shortcut = tDirectory.is_local() && ui::local_shortcut::IsShortcutName(tEntry.name);
            if (tEntry.local_shortcut)
            {
                tEntry.status = L"快捷方式";
                tEntry.icon_path = Utf8ToWide(tItem.uri.path());
            }
            else
            {
                switch (tItem.stat.kind)
                {
                case transfer::FileKind::Directory:
                    tEntry.status = L"文件夹";
                    break;
                case transfer::FileKind::Regular:
                    tEntry.status = L"文件";
                    break;
                case transfer::FileKind::Symlink:
                    tEntry.status = L"符号链接";
                    break;
                case transfer::FileKind::Other:
                    tEntry.status = L"其他";
                    break;
                }
            }
            tEntry.permissions = FormatPermissions(tItem.stat.permissions);
            tEntry.owner = Utf8ToWide(tItem.stat.owner);
            arEntries.push_back(std::move(tEntry));
        }
        m_pMainWindow->editor_page().SetRemotePath(Utf8ToWide(tDirectory.path()));
        m_pMainWindow->editor_page().SetFileEntries(std::move(arEntries));
    }

    void LoadEditorDirectoryConnected(const std::string &sServerId,
                                      transfer::FileUri tDirectory,
                                      const std::uint64_t nGeneration,
                                      const bool bReconnectAllowed = true)
    {
        if (!m_pFileSessions || !m_pMainWindow)
        {
            return;
        }
        const std::string sRequestedUri = tDirectory.to_string();
        (void)m_pFileSessions->AsyncList(
            std::move(tDirectory),
            [this, sServerId, nGeneration, sRequestedUri, bReconnectAllowed](FileDirectoryListResult tResult)
            {
                if (nGeneration != m_nEditorDirectoryGeneration || sServerId != m_sActiveEditorServerId ||
                    tResult.directory.to_string() != sRequestedUri)
                {
                    return;
                }
                if (!tResult.status)
                {
                    if (bReconnectAllowed && IsRecoverableEditorSessionFailure(tResult.status))
                    {
                        // 目录请求是最早能确认端点已失效的地方。强制淘汰旧
                        // 会话并只重试一次；连续失败直接报错，防止离线时循环建连。
                        auto tRetryDirectory = std::move(tResult.directory);
                        InvalidateSharedFileSession(sServerId);
                        EnsureEditorServer(
                            sServerId,
                            [this, sServerId, nGeneration, tRetryDirectory = std::move(tRetryDirectory)](
                                Status tStatus) mutable
                            {
                                if (nGeneration != m_nEditorDirectoryGeneration || sServerId != m_sActiveEditorServerId)
                                {
                                    return;
                                }
                                if (!tStatus)
                                {
                                    ShowEditorDirectoryError(tStatus);
                                    return;
                                }
                                LoadEditorDirectoryConnected(sServerId, std::move(tRetryDirectory), nGeneration, false);
                            });
                        return;
                    }
                    ShowEditorDirectoryError(tResult.status);
                    return;
                }
                PresentEditorDirectory(sServerId, tResult.directory, std::move(tResult.entries), nGeneration);
            });
    }

    void LoadLocalEditorDirectory(transfer::FileUri tDirectory, const std::uint64_t nGeneration)
    {
        if (!m_pMainWindow || !m_pLocalEndpoint || !m_pLocalEditorDirectoryExecutor)
        {
            return;
        }
        const auto tEndpoint = m_pLocalEndpoint;
        const auto tEpoch = m_pEditorDirectoryEpoch;
        const std::string sServerId(sKLocalHostServerId);
        const bool bSubmitted = m_pLocalEditorDirectoryExecutor->SubmitLatest(
            "editor-directory",
            [this, tEndpoint, tEpoch, sServerId, tDirectory = std::move(tDirectory), nGeneration]() mutable
            {
                if (tEpoch->load(std::memory_order_acquire) != nGeneration)
                {
                    return;
                }
                std::vector<transfer::DirectoryEntry> arEntries;
                std::wstring sError;
                try
                {
                    arEntries = tEndpoint->list(tDirectory);
                }
                catch (const std::exception &tException)
                {
                    sError = Utf8ToWide(tException.what());
                }
                catch (...)
                {
                    sError = L"读取本地目录时发生未知错误。";
                }
                if (tEpoch->load(std::memory_order_acquire) != nGeneration || !m_pMainWindow)
                {
                    return;
                }
                m_pMainWindow->PostUiTask(
                    [this,
                     sServerId,
                     tDirectory = std::move(tDirectory),
                     tEntries = std::move(arEntries),
                     tError = std::move(sError),
                     nGeneration]() mutable
                    {
                        if (nGeneration != m_nEditorDirectoryGeneration || sServerId != m_sActiveEditorServerId)
                        {
                            return;
                        }
                        if (!tError.empty())
                        {
                            ShowEditorDirectoryError({ErrorCode::io_error, std::move(tError)});
                            return;
                        }
                        PresentEditorDirectory(sServerId, tDirectory, std::move(tEntries), nGeneration);
                    });
            });
        if (!bSubmitted)
        {
            ShowEditorDirectoryError({ErrorCode::io_error, L"本地目录后台执行器已停止。"});
        }
    }

    void RecordEditorNavigation(const std::string &sServerId, const transfer::FileUri &tDirectory)
    {
        auto &tHistory = m_arEditorNavigationHistory[sServerId];
        if (!tHistory.m_arLocations.empty() && tHistory.m_arLocations[tHistory.m_nIndex] == tDirectory)
        {
            return;
        }
        if (tHistory.m_nIndex + 1 < tHistory.m_arLocations.size())
        {
            tHistory.m_arLocations.erase(tHistory.m_arLocations.begin() +
                                             static_cast<std::ptrdiff_t>(tHistory.m_nIndex + 1),
                                         tHistory.m_arLocations.end());
        }
        tHistory.m_arLocations.push_back(tDirectory);
        tHistory.m_nIndex = tHistory.m_arLocations.size() - 1;
    }

    void ResetEditorNavigation(const std::string &sServerId, const transfer::FileUri &tDirectory)
    {
        auto &tHistory = m_arEditorNavigationHistory[sServerId];
        tHistory.m_arLocations = {tDirectory};
        tHistory.m_nIndex = 0;
    }

    void NavigateEditorHistory(const bool bForward)
    {
        const auto tFound = m_arEditorNavigationHistory.find(m_sActiveEditorServerId);
        if (tFound == m_arEditorNavigationHistory.end() || tFound->second.m_arLocations.empty())
        {
            return;
        }
        auto &tHistory = tFound->second;
        const std::size_t nTarget =
            bForward ? tHistory.m_nIndex + 1
                     : (tHistory.m_nIndex == 0 ? tHistory.m_arLocations.size() : tHistory.m_nIndex - 1);
        if (nTarget >= tHistory.m_arLocations.size())
        {
            return;
        }
        tHistory.m_nIndex = nTarget;
        LoadEditorDirectory(m_sActiveEditorServerId, tHistory.m_arLocations[nTarget], false);
    }

    void
    LoadEditorDirectory(const std::string &sServerId, transfer::FileUri tDirectory, const bool bRecordHistory = true)
    {
        // 本地目录交给单线程文件工作池；远端目录先确保共享 SFTP 会话，再由 Reactor
        // 枚举。editor_directory_generation 会丢弃服务器/路径切换前的迟到结果。
        if (bRecordHistory)
        {
            RecordEditorNavigation(sServerId, tDirectory);
        }
        m_sActiveEditorServerId = sServerId;
        const std::uint64_t nGeneration = NextEditorDirectoryGeneration();
        if (m_pMainWindow)
        {
            m_pMainWindow->editor_page().SetRemotePath(Utf8ToWide(tDirectory.path()));
            m_pMainWindow->editor_page().SetDirectoryState(
                {ui::ViewPhase::Loading, L"正在加载目录…", ui::ViewRecoveryAction::None});
        }
        if (sServerId == sKLocalHostServerId && tDirectory.is_local())
        {
            LoadLocalEditorDirectory(std::move(tDirectory), nGeneration);
            return;
        }
        EnsureEditorServer(sServerId,
                           [this, sServerId, tDirectory = std::move(tDirectory), nGeneration](Status tStatus) mutable
                           {
                               if (nGeneration != m_nEditorDirectoryGeneration || sServerId != m_sActiveEditorServerId)
                               {
                                   return;
                               }
                               if (!tStatus)
                               {
                                   ShowEditorDirectoryError(tStatus);
                                   return;
                               }
                               LoadEditorDirectoryConnected(sServerId, std::move(tDirectory), nGeneration);
                           });
    }

    void LoadEditorInitialDirectory(std::string sServerId)
    {
        m_sActiveEditorServerId = sServerId;
        const std::uint64_t nGeneration = NextEditorDirectoryGeneration();
        if (m_pMainWindow)
        {
            m_pMainWindow->editor_page().SetRemotePath({});
            m_pMainWindow->editor_page().SetDirectoryState(
                {ui::ViewPhase::Connecting, L"正在连接服务器…", ui::ViewRecoveryAction::None});
        }
        if (sServerId == sKLocalHostServerId)
        {
            auto tDirectory = DesktopDirectoryUri();
            ResetEditorNavigation(sServerId, tDirectory);
            if (m_pMainWindow)
            {
                m_pMainWindow->editor_page().SetRemotePath(Utf8ToWide(tDirectory.path()));
            }
            LoadLocalEditorDirectory(std::move(tDirectory), nGeneration);
            return;
        }
        // Keep the lookup argument independent from the callback capture.
        // Function argument evaluation order is unspecified; moving the same
        // string into the lambda in this call could otherwise empty the ID
        // before EnsureEditorServer performs its profile lookup.
        const std::string sRequestedServerId = sServerId;
        EnsureEditorServer(sRequestedServerId,
                           [this, tServerId = std::move(sServerId), nGeneration](Status tStatus) mutable
                           {
                               if (nGeneration != m_nEditorDirectoryGeneration || tServerId != m_sActiveEditorServerId)
                               {
                                   return;
                               }
                               if (!tStatus)
                               {
                                   ShowEditorDirectoryError(tStatus);
                                   return;
                               }
                               std::string sInitialDirectory = "/";
                               {
                                   std::scoped_lock tLock(m_tEndpointsMutex);
                                   const auto tFound = m_arRemoteInitialDirectories.find(tServerId);
                                   if (tFound != m_arRemoteInitialDirectories.end() && !tFound->second.empty())
                                   {
                                       sInitialDirectory = tFound->second;
                                   }
                               }
                               auto tDirectory = transfer::FileUri::sftp(tServerId, std::move(sInitialDirectory));
                               ResetEditorNavigation(tServerId, tDirectory);
                               m_pMainWindow->editor_page().SetRemotePath(Utf8ToWide(tDirectory.path()));
                               LoadEditorDirectoryConnected(tServerId, std::move(tDirectory), nGeneration);
                           });
    }

    std::vector<const storage::ServerProfile *> SortedProfiles() const
    {
        std::vector<const storage::ServerProfile *> arResult;
        arResult.reserve(m_arServerProfiles.size());
        for (const auto &[id, profile] : m_arServerProfiles)
        {
            (void)id;
            arResult.push_back(&profile);
        }
        std::ranges::sort(arResult,
                          {},
                          [](const storage::ServerProfile *pProfile)
                          {
                              return pProfile->name;
                          });
        return arResult;
    }

    void RefreshProfileViews()
    {
        // 按名称排序内存快照，一次性重建页面的服务器选项和共享侧栏。共享侧栏只展示
        // 远端配置；本地主机的终端和文件传输能力继续保留在各页面内部。
        if (!m_pMainWindow)
        {
            return;
        }
        auto tStoredGroups = m_pRepository->ListServerGroups();
        if (!tStoredGroups)
        {
            ::SLink::ui::ShowMessageDialog(m_pMainWindow->hwnd(),
                                           tStoredGroups.status().message.c_str(),
                                           L"无法读取服务器分组",
                                           MB_OK | MB_ICONERROR);
            return;
        }
        const auto tProfiles = SortedProfiles();
        auto &tTerminal = m_pMainWindow->terminal_page();
        tTerminal.ClearServers();
        tTerminal.AddServer(std::string(sKLocalHostServerId), L"本地主机", L"CMD", true);
        std::vector<ui::ServerSidebarItem> arSharedServers;
        std::vector<ui::ServerSidebarGroup> arSharedGroups;
        std::vector<ui::TransferServerOption> arTransferServers;
        std::vector<ui::EditorServerOption> arEditorServers;
        arSharedServers.reserve(tProfiles.size());
        arSharedGroups.reserve(tStoredGroups.value().size());
        for (const auto &tGroup : tStoredGroups.value())
        {
            arSharedGroups.push_back({tGroup.id, Utf8ToWide(tGroup.name), tGroup.sort_order});
        }
        arTransferServers.reserve(tProfiles.size() + 1);
        arEditorServers.reserve(tProfiles.size() + 1);
        arTransferServers.push_back({std::string(sKLocalHostServerId), L"本地主机", true});
        arEditorServers.push_back({std::string(sKLocalHostServerId), L"本地主机", true});
        for (const auto *pProfile : tProfiles)
        {
            tTerminal.AddServer(pProfile->id, Utf8ToWide(pProfile->name), Utf8ToWide(pProfile->name));
            arSharedServers.push_back({pProfile->id, Utf8ToWide(pProfile->name), false, pProfile->group_id});
            arTransferServers.push_back({pProfile->id, Utf8ToWide(pProfile->name), false});
            arEditorServers.push_back({pProfile->id, Utf8ToWide(pProfile->name), false});
        }
        m_pMainWindow->SetServerSidebarItems(std::move(arSharedGroups), std::move(arSharedServers));
        m_pMainWindow->transfer_page().SetServerOptions(std::move(arTransferServers));
        m_pMainWindow->editor_page().SetServers(std::move(arEditorServers));
    }

    void ReloadProfiles()
    {
        // 服务器管理器提交后重新读取仓库。已删除配置从页面列表移除；活动会话不在此
        // 同步强制断开，而由页面关闭或控制器生命周期安全释放。
        if (!m_pRepository)
        {
            return;
        }
        auto tProfiles = m_pRepository->ListServerProfiles();
        if (!tProfiles)
        {
            ::SLink::ui::ShowMessageDialog(m_pMainWindow ? m_pMainWindow->hwnd() : nullptr,
                                           tProfiles.status().message.c_str(),
                                           L"无法重新加载服务器配置",
                                           MB_OK | MB_ICONERROR);
            return;
        }
        std::unordered_map<std::string, storage::ServerProfile> arReplacement;
        for (auto &tProfile : tProfiles.value())
        {
            arReplacement.emplace(tProfile.id, std::move(tProfile));
        }
        std::vector<std::string> arChangedServers;
        for (const auto &[id, old_profile] : m_arServerProfiles)
        {
            const auto tReplacementProfile = arReplacement.find(id);
            if (tReplacementProfile == arReplacement.end() && m_pCommandHistory)
            {
                const bool bAccepted = m_pCommandHistory->RemoveServer(
                    id,
                    [this](auto tStatus)
                    {
                        if (!tStatus && m_pLog)
                        {
                            core::LogWarn("Terminal history server cleanup deferred; retry remains scheduled");
                        }
                    });
                if (!bAccepted && m_pLog)
                {
                    core::LogWarn("Terminal history cleanup queue unavailable; startup prune will retry");
                }
                if (m_pTerminalSessions)
                {
                    m_pTerminalSessions->RevokeCommandHistory(id);
                }
            }
            if (tReplacementProfile == arReplacement.end() ||
                !storage::SameConnectionParameters(old_profile, tReplacementProfile->second))
            {
                arChangedServers.push_back(id);
            }
        }
        // 缓存撤销独立于当前页面和consumer登记，禁止旧配置的迟到连接/枚举重新填充。
        for (const auto &tServerId : arChangedServers)
        {
            if (m_pCompletionValidation)
            {
                m_pCompletionValidation->InvalidateServer(tServerId);
            }
            if (m_pTerminalSessions)
            {
                m_pTerminalSessions->InvalidateCompletionValidation(tServerId);
            }
            if (m_pCachedPaths)
            {
                m_pCachedPaths->InvalidateServer(tServerId);
            }
            if (m_pFileSessions)
            {
                m_pFileSessions->InvalidateCompletionCache(tServerId);
            }
        }
        if (m_pMainWindow && m_pFileSessions)
        {
            for (const auto &tServerId : arChangedServers)
            {
                std::vector<ui::TransferPaneId> arPaneIds;
                for (const auto &[pane_id, pane_server] : m_arTransferPaneServers)
                {
                    if (pane_server == tServerId)
                    {
                        arPaneIds.push_back(pane_id);
                    }
                }
                for (const auto tPaneId : arPaneIds)
                {
                    m_pMainWindow->transfer_page().ClosePane(tPaneId);
                }
                if (m_arEditorServerConsumers.erase(tServerId) != 0)
                {
                    m_pFileSessions->Close(tServerId);
                }
                if (m_arTransferServerLeases.erase(tServerId) != 0)
                {
                    m_pFileSessions->Close(tServerId);
                }
                {
                    std::scoped_lock tLock(m_tEndpointsMutex);
                    m_arRemoteEndpoints.erase(tServerId);
                    m_arRemoteInitialDirectories.erase(tServerId);
                }
                if (m_sActiveEditorServerId == tServerId)
                {
                    m_sActiveEditorServerId.clear();
                    NextEditorDirectoryGeneration();
                    m_pMainWindow->editor_page().SetFileEntries({});
                }
                m_arEditorNavigationHistory.erase(tServerId);
            }
        }
        {
            std::scoped_lock tLock(m_tServerProfilesMutex);
            m_arServerProfiles = std::move(arReplacement);
        }
        RefreshProfileViews();
    }

    void OpenServerManager()
    {
        if (!m_pMainWindow || !m_pRepository)
        {
            return;
        }
        (void)ShowServerManagerDialog(m_pMainWindow->hwnd(),
                                      *m_pRepository,
                                      m_pVault.get(),
                                      [this]
                                      {
                                          ReloadProfiles();
                                      });
        ReloadProfiles();
    }

    void ConnectServer(std::string_view sServerId, ui::TerminalTabId tTabId)
    {
        auto *pTab = m_pTerminalWorkspace ? m_pTerminalWorkspace->FindTab(tTabId) : nullptr;
        auto *pPane = pTab ? pTab->control.get() : nullptr;
        if (!pPane || !m_pTerminalSessions)
        {
            return;
        }
        m_pMainWindow->terminal_page().RevealTab(tTabId);
        if (sServerId == sKLocalHostServerId)
        {
            m_pTerminalSessions->ConnectLocalCmd(*pPane);
            return;
        }
        const auto tProfile = m_arServerProfiles.find(std::string(sServerId));
        if (tProfile == m_arServerProfiles.end())
        {
            return;
        }
        m_pTerminalSessions->Connect(*pPane, tProfile->second);
    }

    void DisconnectPane(ui::TerminalTabId tTabId)
    {
        if (!m_pTerminalSessions || !m_pMainWindow || !m_pTerminalWorkspace)
        {
            return;
        }
        if (auto *pTab = m_pTerminalWorkspace->FindTab(tTabId); pTab && pTab->control)
        {
            m_pTerminalSessions->Disconnect(*pTab->control);
        }
    }

    void ShowPortForwardStorageError(std::wstring_view sAction, const storage::StorageStatus &tStatus)
    {
        ::SLink::ui::ShowMessageDialog(m_pMainWindow ? m_pMainWindow->hwnd() : nullptr,
                                       (std::wstring(sAction) + L"\r\n\r\n" + tStatus.message).c_str(),
                                       L"端口转发配置",
                                       MB_OK | MB_ICONERROR);
    }

    static std::string PortForwardIdentity(std::string_view sBindAddress, std::uint16_t nLocalPort)
    {
        return std::string(sBindAddress) + ":" + std::to_string(nLocalPort);
    }

    void ApplyConfirmedFirewallCleanups(std::vector<FirewallRuleIdentity> arConfirmed)
    {
        if (!m_pRepository || arConfirmed.empty())
        {
            return;
        }
        for (const auto &tRule : arConfirmed)
        {
            const auto tRemoved = m_pRepository->RemoveFirewallRule(tRule.session_id, tRule.local_port);
            if (!tRemoved)
            {
                ShowPortForwardStorageError(L"无法删除已确认清理的防火墙恢复记录。", tRemoved);
            }
        }
        // 旧会话的清理回执不能关闭同端口的新会话开关；仍有恢复记录时保持原状态。
        const auto tRemaining = m_pRepository->ListFirewallRules();
        if (!tRemaining)
        {
            return;
        }
        for (const auto &tRule : arConfirmed)
        {
            if (std::ranges::any_of(tRemaining.value(),
                                    [&](const auto &tPending)
                                    {
                                        return tPending.local_port == tRule.local_port;
                                    }))
            {
                continue;
            }
            const auto tFound = m_arPortForwardRecords.find(PortForwardIdentity("0.0.0.0", tRule.local_port));
            if (tFound == m_arPortForwardRecords.end())
            {
                continue;
            }
            tFound->second.firewall_enabled = false;
            (void)m_pRepository->UpsertPortForward(tFound->second);
            if (m_pMainWindow)
            {
                m_pMainWindow->port_forward_page().SetFirewallRuleState("0.0.0.0", tRule.local_port, false, true);
            }
        }
    }

    void ResetPersistedFirewallFlags()
    {
        if (!m_pRepository)
        {
            return;
        }
        for (auto &[identity, record] : m_arPortForwardRecords)
        {
            (void)identity;
            if (!record.firewall_enabled)
            {
                continue;
            }
            record.firewall_enabled = false;
            (void)m_pRepository->UpsertPortForward(record);
        }
    }

    void
    UpdatePortForwardEntry(const storage::PortForwardRecord &tRecord, PortForwardState tState, std::wstring sMessage)
    {
        if (!m_pMainWindow)
        {
            return;
        }
        ui::PortForwardEntry tEntry;
        tEntry.bind_address = tRecord.bind_address;
        tEntry.local_port = tRecord.local_port;
        tEntry.local_endpoint = Utf8ToWide(tRecord.bind_address) + L":" + std::to_wstring(tRecord.local_port);
        tEntry.target_endpoint = Utf8ToWide(tRecord.target_address) + L":" + std::to_wstring(tRecord.target_port);
        tEntry.process = std::move(sMessage);
        tEntry.running = tState == PortForwardState::running;
        tEntry.failed = tState == PortForwardState::failed;
        tEntry.proxy_enabled = tRecord.proxy_enabled;
        tEntry.lan_listener = tRecord.bind_address == "0.0.0.0";
        tEntry.firewall_open = tRecord.firewall_enabled;
        m_pMainWindow->port_forward_page().UpsertEntry(std::move(tEntry));
    }

    void StartPortForward(std::string_view sBindAddress, std::uint16_t nLocalPort)
    {
        const std::string sIdentity = PortForwardIdentity(sBindAddress, nLocalPort);
        const auto tFound = m_arPortForwardRecords.find(sIdentity);
        if (tFound == m_arPortForwardRecords.end() || !tFound->second.proxy_enabled || !m_pPortForwards)
        {
            return;
        }
        const auto tRecord = tFound->second;
        UpdatePortForwardEntry(tRecord, PortForwardState::starting, L"正在启动本机监听...");
        TcpForwardSpec tSpec;
        tSpec.bind_address = tRecord.bind_address;
        tSpec.local_port = tRecord.local_port;
        tSpec.target_address = tRecord.target_address;
        tSpec.target_port = tRecord.target_port;
        m_pPortForwards->Start(std::move(tSpec),
                               [this, sIdentity](PortForwardUpdate tUpdate)
                               {
                                   const auto tCurrent = m_arPortForwardRecords.find(sIdentity);
                                   if (tCurrent == m_arPortForwardRecords.end())
                                   {
                                       return;
                                   }
                                   if (tUpdate.state == PortForwardState::stopped && tCurrent->second.proxy_enabled)
                                   {
                                       return;
                                   }
                                   if (tUpdate.state == PortForwardState::failed)
                                   {
                                       tCurrent->second.proxy_enabled = false;
                                       tCurrent->second.firewall_enabled = false;
                                       if (m_pRepository)
                                       {
                                           (void)m_pRepository->UpsertPortForward(tCurrent->second);
                                       }
                                   }
                                   std::wstring sMessage = std::move(tUpdate.message);
                                   if (tUpdate.state == PortForwardState::stopped)
                                   {
                                       sMessage = L"已关闭";
                                   }
                                   UpdatePortForwardEntry(tCurrent->second, tUpdate.state, std::move(sMessage));
                               });
    }

    bool SetProxyEnabled(std::string_view sBindAddress, std::uint16_t nLocalPort, bool bEnabled)
    {
        // 先调整持久化意图，再启动/停止实际监听。同一端口另一监听地址正在运行时先
        // 关闭它，但保留两条配置；控制器回调负责更新最终运行状态。
        const std::string sIdentity = PortForwardIdentity(sBindAddress, nLocalPort);
        const auto tFound = m_arPortForwardRecords.find(sIdentity);
        if (tFound == m_arPortForwardRecords.end() || !m_pRepository)
        {
            return false;
        }

        if (bEnabled)
        {
            // Windows 不能同时绑定 0.0.0.0:port 和 127.0.0.1:port，因此配置可以并存，
            // 但运行状态必须互斥。
            if (m_pPortForwards)
            {
                m_pPortForwards->Stop(nLocalPort);
            }
            for (auto &[other_identity, other] : m_arPortForwardRecords)
            {
                if (other_identity == sIdentity || other.local_port != nLocalPort || !other.proxy_enabled)
                {
                    continue;
                }
                other.proxy_enabled = false;
                other.firewall_enabled = false;
                const auto tStopped = m_pRepository->UpsertPortForward(other);
                if (!tStopped)
                {
                    ShowPortForwardStorageError(L"无法关闭同端口的另一个代理。", tStopped);
                    return false;
                }
                if (m_pFirewallHelper && other.bind_address == "0.0.0.0")
                {
                    m_pFirewallHelper->SetRule(nLocalPort, false);
                }
                if (m_pMainWindow)
                {
                    m_pMainWindow->port_forward_page().SetProxyState(
                        other.bind_address, nLocalPort, false, false, false, L"已关闭");
                    m_pMainWindow->port_forward_page().SetFirewallRuleState(
                        other.bind_address, nLocalPort, false, true);
                }
            }
        }
        auto tReplacement = tFound->second;
        tReplacement.proxy_enabled = bEnabled;
        if (!bEnabled)
        {
            tReplacement.firewall_enabled = false;
        }
        const auto tSaved = m_pRepository->UpsertPortForward(tReplacement);
        if (!tSaved)
        {
            ShowPortForwardStorageError(L"无法保存代理开关状态。", tSaved);
            if (m_pMainWindow)
            {
                m_pMainWindow->port_forward_page().SetProxyState(tFound->second.bind_address,
                                                                 nLocalPort,
                                                                 tFound->second.proxy_enabled,
                                                                 tFound->second.proxy_enabled,
                                                                 false,
                                                                 tFound->second.proxy_enabled ? L"运行中" : L"已关闭");
            }
            return false;
        }
        tFound->second = tReplacement;
        if (bEnabled)
        {
            StartPortForward(tFound->second.bind_address, nLocalPort);
        }
        else
        {
            if (m_pFirewallHelper && tFound->second.bind_address == "0.0.0.0")
            {
                m_pFirewallHelper->SetRule(nLocalPort, false);
            }
            if (m_pPortForwards)
            {
                m_pPortForwards->Stop(nLocalPort);
            }
            if (m_pMainWindow)
            {
                m_pMainWindow->port_forward_page().SetProxyState(
                    tFound->second.bind_address, nLocalPort, false, false, false, L"已关闭");
                m_pMainWindow->port_forward_page().SetFirewallRuleState(
                    tFound->second.bind_address, nLocalPort, false, true);
            }
        }
        return true;
    }

    void DeletePortForward(std::string_view sBindAddress, std::uint16_t nLocalPort)
    {
        const std::string sIdentity = PortForwardIdentity(sBindAddress, nLocalPort);
        const auto tFound = m_arPortForwardRecords.find(sIdentity);
        if (tFound == m_arPortForwardRecords.end() || !m_pRepository)
        {
            return;
        }
        (void)SetProxyEnabled(sBindAddress, nLocalPort, false);
        const auto tRemoved = m_pRepository->RemovePortForward(std::string(sBindAddress), nLocalPort);
        if (!tRemoved)
        {
            ShowPortForwardStorageError(L"无法删除端口转发配置。", tRemoved);
            return;
        }
        m_arPortForwardRecords.erase(sIdentity);
        if (m_pMainWindow)
        {
            m_pMainWindow->port_forward_page().RemoveEntry(sBindAddress, nLocalPort);
        }
    }

    void StopFileProducers()
    {
        if (m_pCachedPaths)
        {
            m_pCachedPaths->SetExpiryCallback({});
        }
        if (m_pMainWindow)
        {
            m_pMainWindow->SetIdleMaintenance({});
        }
        if (m_pMainWindow)
        {
            m_pMainWindow->transfer_page().ShutdownShellDrags();
        }
        // 先停止会产生新文件/SFTP 工作的上层对象。EditorController 先停止编辑线程，
        // TransferManager 随后等待全部传输工作线程退出，连接池此后不会再收到新租约。
        m_pLocalEditorDirectoryExecutor.reset();
        m_pEditorController.reset();
        // TransferPage 持有另一份 shared_ptr，reset 本成员并不等于停止线程。
        // 最后一批暂停快照必须在持久化线程/连接池仍存活时完成。
        if (m_pTransferManager)
        {
            m_pTransferManager->stop();
            m_pTransferManager->set_observer({});
        }
        if (m_pMainWindow)
        {
            m_pMainWindow->transfer_page().SetTransferManager({});
        }
        if (m_pMainWindow)
        {
            m_pMainWindow->transfer_page().ReleaseFileEndpoints();
        }
        m_pTransferManager.reset();
        // TransferManager 析构会发出最后的暂停快照；等它停止后再刷新并关闭持久化线程。
        if (m_pTransferPersistence)
        {
            m_pTransferPersistence->Stop();
            m_pTransferPersistence.reset();
        }
        if (m_pTransferSessions)
        {
            m_pTransferSessions->Shutdown();
            m_pTransferSessions.reset();
        }
    }

    void CloseFileSessions()
    {
        // 关闭页面持有的共享文件会话消费者，取消仍在枚举目录的 Reactor 任务，
        // 再清空端点快照；顺序相反会让回调访问已经释放的页面/端点关系。
        if (m_pMainWindow)
        {
            m_pMainWindow->transfer_page().ResetRemotePanes();
        }
        if (m_pFileSessions)
        {
            for (const auto &tServerId : m_arEditorServerConsumers)
            {
                m_pFileSessions->Close(tServerId);
            }
            for (const auto &tServerId : m_arTransferServerLeases)
            {
                m_pFileSessions->Close(tServerId);
            }
        }
        m_arEditorServerConsumers.clear();
        m_arTransferServerLeases.clear();
        m_arEditorServerWaiters.clear();
        m_arTransferPaneServers.clear();
        m_arTransferPaneOwnsConsumer.clear();
        for (const auto &[pane_id, task] : m_arTransferDirectoryTasks)
        {
            (void)pane_id;
            task.cancel();
        }
        m_arTransferDirectoryTasks.clear();
        m_arPendingTransferServers.clear();
        {
            std::scoped_lock tLock(m_tEndpointsMutex);
            m_arRemoteEndpoints.clear();
            m_arRemoteInitialDirectories.clear();
        }
        if (m_pFileSessions)
        {
            m_pFileSessions->Shutdown();
            m_pFileSessions.reset();
        }
        m_pLocalEndpoint.reset();
    }

    void StopPortForwarding()
    {
        // 先停止普通端口代理，再通知管理员辅助进程删除防火墙规则。只有辅助进程
        // 确认清理成功才删除恢复记录，异常失败的记录留给下次启动继续处理。
        if (m_pPortForwards)
        {
            m_pPortForwards->Shutdown();
            m_pPortForwards.reset();
        }
        if (m_pFirewallHelper)
        {
            (void)m_pFirewallHelper->Shutdown();
            // 退出时 UI 队列可能不再分发；同步领取同一批明确回执，绝不按状态清空记录。
            ApplyConfirmedFirewallCleanups(m_pFirewallHelper->TakeConfirmedCleanups());
            m_pFirewallHelper.reset();
        }
        ResetPersistedFirewallFlags();
    }

    void StopTerminalAndFlushStorage()
    {
        // 终端 Reactor 是最后一批网络生产者。全部停止后释放 Dispatcher，保证之后
        // 不再有后台线程向主窗口投递任务。
        if (m_pTerminalSessions)
        {
            m_pTerminalSessions->Shutdown();
            m_pTerminalSessions.reset();
        }
        if (m_pTerminalWorkspace)
        {
            m_pTerminalWorkspace->SetClosingCallback({});
            m_pTerminalWorkspace->SetCreatedCallback({});
            m_pTerminalWorkspace->ShutdownViews();
        }
        // 校验连接独立于终端和文件页；等待其工厂退出后才能锁定凭据库。
        if (m_pCompletionValidation)
        {
            m_pCompletionValidation->Shutdown();
            m_pCompletionValidation.reset();
        }
        // 历史队列可能正在加密/批量提交或轮换专用密钥，必须在 Vault 加锁和
        // Dispatcher 释放前 join。Shutdown 会冲刷最终批次，不遗留后台线程。
        if (m_pCommandHistory)
        {
            m_pCommandHistory->Shutdown();
            m_pCommandHistory.reset();
        }
        m_pUiDispatcher.reset();
        // 最后清零 Vault 密钥并刷新数据库/日志。持久化对象晚于所有业务线程关闭，
        // 避免退出尾部回调写入已经关闭的后端。
        if (m_pVault)
        {
            m_pVault->Lock();
        }
        if (m_pRepository)
        {
            m_pRepository->Flush();
        }
        if (m_pLog)
        {
            m_tLogRegistration.Reset();
            (void)m_pLog->Flush();
            m_pLog.reset();
        }
    }

    // 窗口和 Repository 就绪后恢复外观、共享侧栏及编辑器显示偏好。
    // 变更回调先保存设置，再让页面提交显示状态，避免保存失败后界面与下次启动不一致。
    // 回调只借用 Impl，不拥有其生命周期；窗口随应用退出销毁，不能脱离 Impl 单独长期保留。
    void ConfigureWindowPreferences(ui::theme::Mode tConfiguredTheme)
    {
        auto *pApplicationState = this;
        this->m_pMainWindow->SetThemePreference(
            tConfiguredTheme,
            [pApplicationState](const ui::theme::Mode tMode)
            {
                if (!pApplicationState->m_pRepository || !pApplicationState->m_pMainWindow)
                {
                    return false;
                }
                const auto tSaved = pApplicationState->m_pRepository->SetSetting(
                    "appearance_theme", tMode == ui::theme::Mode::Light ? "light" : "dark");
                if (!tSaved)
                {
                    ::SLink::ui::ShowMessageDialog(pApplicationState->m_pMainWindow->hwnd(),
                                                   (L"无法保存主题设置。\r\n\r\n" + tSaved.message).c_str(),
                                                   L"SLink",
                                                   MB_OK | MB_ICONERROR);
                    return false;
                }
                return true;
            });
        std::vector<std::string> arCollapsedGroups;
        if (auto tStored = this->m_pRepository->GetSetting("server_sidebar_collapsed_groups");
            tStored && tStored.value())
        {
            std::string_view sIds = *tStored.value();
            while (!sIds.empty())
            {
                const auto tComma = sIds.find(',');
                const auto tId = sIds.substr(0, tComma);
                if (!tId.empty())
                {
                    arCollapsedGroups.emplace_back(tId);
                }
                if (tComma == std::string_view::npos)
                {
                    break;
                }
                sIds.remove_prefix(tComma + 1);
            }
        }
        this->m_pMainWindow->SetCollapsedServerGroups(
            std::move(arCollapsedGroups),
            [pApplicationState](const std::vector<std::string> &arIds)
            {
                std::string sSerialized;
                for (const auto &tId : arIds)
                {
                    if (!sSerialized.empty())
                    {
                        sSerialized += ',';
                    }
                    sSerialized += tId;
                }
                const auto tSaved = pApplicationState->m_pRepository->SetSetting("server_sidebar_collapsed_groups",
                                                                                 std::move(sSerialized));
                if (!tSaved)
                {
                    ::SLink::ui::ShowMessageDialog(pApplicationState->m_pMainWindow->hwnd(),
                                                   (L"无法保存服务器分组展开状态。\r\n\r\n" + tSaved.message).c_str(),
                                                   L"SLink",
                                                   MB_OK | MB_ICONERROR);
                }
                return tSaved.ok();
            });
        bool bServerSidebarUngrouped = false;
        if (auto tStored = this->m_pRepository->GetSetting("server_sidebar_ungrouped"); tStored && tStored.value())
        {
            bServerSidebarUngrouped = *tStored.value() == "true";
        }
        this->m_pMainWindow->SetServerUngroupedPreference(
            bServerSidebarUngrouped,
            [pApplicationState](const bool bUngrouped)
            {
                const auto tSaved = pApplicationState->m_pRepository->SetSetting("server_sidebar_ungrouped",
                                                                                 bUngrouped ? "true" : "false");
                if (!tSaved)
                {
                    ::SLink::ui::ShowMessageDialog(pApplicationState->m_pMainWindow->hwnd(),
                                                   (L"无法保存服务器列表显示设置。\r\n\r\n" + tSaved.message).c_str(),
                                                   L"SLink",
                                                   MB_OK | MB_ICONERROR);
                }
                return tSaved.ok();
            });
        bool bEditorWordWrap = false;
        if (auto tStored = this->m_pRepository->GetSetting("editor_word_wrap"); tStored && tStored.value())
        {
            bEditorWordWrap = *tStored.value() == "true";
        }
        this->m_pMainWindow->SetEditorWordWrapPreference(
            bEditorWordWrap,
            [pApplicationState](bool bEnabled)
            {
                const auto tSaved =
                    pApplicationState->m_pRepository->SetSetting("editor_word_wrap", bEnabled ? "true" : "false");
                if (!tSaved)
                {
                    ::SLink::ui::ShowMessageDialog(pApplicationState->m_pMainWindow->hwnd(),
                                                   (L"无法保存编辑器自动换行设置。\r\n\r\n" + tSaved.message).c_str(),
                                                   L"SLink",
                                                   MB_OK | MB_ICONERROR);
                }
                return tSaved.ok();
            });
    }

    // 在设置仓储和 UI 投递桥就绪后绑定历史开关、历史管理入口；此处不主动打开历史数据库。
    // 真正的服务仍由 EnsureCommandHistory 按需创建，历史不可用不能影响普通终端连接。
    void ConfigureCommandHistory()
    {
        auto *pApplicationState = this;
        // 历史是独立可降级能力，打不开时不能中断普通 SSH 或反复弹窗。只输出固定
        // 诊断，不把命令、目录和任何认证材料拼进日志。
        for (const auto &[key, destination] :
             std::array{std::pair{"terminal_history_suggestions", &this->m_tCommandHistoryPreferences.enabled},
                        std::pair{"terminal_history_persistence", &this->m_tCommandHistoryPreferences.persist}})
        {
            const auto tSaved = this->m_pRepository->GetSetting(key);
            if (!tSaved)
            {
                *destination = false; // 读错不能被当作“缺少键”，避免把用户关闭的采集静默打开。
                if (this->m_pLog)
                {
                    core::LogWarn("Terminal history setting unavailable; disabled safely");
                }
            }
            else if (tSaved.value())
            {
                *destination = *tSaved.value() != "false";
            }
        }
        this->m_pMainWindow->SetCommandHistoryPreferences(
            this->m_tCommandHistoryPreferences.enabled,
            this->m_tCommandHistoryPreferences.persist,
            [pApplicationState](bool bEnabled, bool bPersist)
            {
                const auto tPrevious = pApplicationState->m_tCommandHistoryPreferences;
                if (bEnabled != tPrevious.enabled && !pApplicationState->m_pRepository->SetSetting(
                                                         "terminal_history_suggestions", bEnabled ? "true" : "false"))
                {
                    return false;
                }
                if (bPersist != tPrevious.persist && !pApplicationState->m_pRepository->SetSetting(
                                                         "terminal_history_persistence", bPersist ? "true" : "false"))
                {
                    if (bEnabled != tPrevious.enabled)
                    {
                        (void)pApplicationState->m_pRepository->SetSetting("terminal_history_suggestions",
                                                                           tPrevious.enabled ? "true" : "false");
                    }
                    return false;
                }
                pApplicationState->m_tCommandHistoryPreferences = {bEnabled, bPersist};
                pApplicationState->m_bCommandHistoryUnavailable = false;
                if (pApplicationState->m_pCommandHistory)
                {
                    pApplicationState->m_pCommandHistory->SetPreferences({bEnabled, bPersist});
                }
                if (pApplicationState->m_pTerminalSessions)
                {
                    pApplicationState->m_pTerminalSessions->InvalidateCommandSuggestions();
                }
                return true;
            });
        this->m_pMainWindow->SetCommandHistoryManagerCallback(
            [pApplicationState]
            {
                auto tHistory = pApplicationState->EnsureCommandHistory(true);
                std::vector<CommandHistoryServerName> arServers;
                for (const auto *pProfile : pApplicationState->SortedProfiles())
                {
                    arServers.push_back({pProfile->id, Utf8ToWide(pProfile->name)});
                }
                ShowCommandHistoryDialog(pApplicationState->m_pMainWindow->hwnd(),
                                         std::move(tHistory),
                                         pApplicationState->m_pUiDispatcher,
                                         std::move(arServers),
                                         [pApplicationState]
                                         {
                                             if (pApplicationState->m_pTerminalSessions)
                                             {
                                                 pApplicationState->m_pTerminalSessions->InvalidateCommandSuggestions(
                                                     true);
                                             }
                                         });
            });
    }

    // 在窗口、凭据库及 UI 投递桥就绪后按依赖顺序创建网络控制器，不主动连接服务器。
    // 文件浏览控制器提供共享浏览/编辑会话；传输池按需建立独立连接；远程终端各自拥有 Reactor。
    // 回调借用 Impl，退出时必须先设置停止标记并停止控制器，再释放被引用的窗口与仓储。
    void CreateNetworkControllers()
    {
        auto *pApplicationState = this;
        this->m_pCachedPaths = std::make_shared<terminal::CachedPathCompletion>();
        this->m_pMainWindow->SetIdleMaintenance(
            [tCache = this->m_pCachedPaths]
            {
                tCache->CollectExpired();
                return tCache->next_expiry();
            });
        this->m_pCachedPaths->SetExpiryCallback(
            [pApplicationState, tDispatcher = this->m_pUiDispatcher, tStopping = this->m_pAuthenticationStopping](
                auto tDeadline)
            {
                if (tStopping->load(std::memory_order_acquire))
                {
                    return;
                }
                tDispatcher->post(
                    [pApplicationState, tStopping, tDeadline]
                    {
                        if (!tStopping->load(std::memory_order_acquire) && pApplicationState->m_pMainWindow)
                        {
                            pApplicationState->m_pMainWindow->ScheduleIdleMaintenance(tDeadline);
                        }
                    });
            });
        this->m_pFileSessions = std::make_unique<FileSessionController>(
            this->m_pUiDispatcher, this->m_pPaths->known_hosts(), this->m_pCachedPaths);
        this->m_pTransferSessions = std::make_unique<TransferSessionPool>(
            [pApplicationState](std::string_view sServerId, ssh::OperationCancelled tCancelled)
            {
                return pApplicationState->OpenTransferConnection(sServerId, std::move(tCancelled));
            });
        this->RefreshProfileViews();
        this->m_pTerminalSessions = std::make_unique<TerminalSessionController>(
            this->m_pMainWindow->hwnd(),
            this->m_pUiDispatcher,
            this->m_pPaths->known_hosts(),
            [pApplicationState](ui::TerminalControl &tControl, const storage::ServerProfile &tProfile)
            {
                const auto tId = pApplicationState->m_pTerminalWorkspace->TabIdFor(tControl);
                auto tOwner =
                    [pApplicationState, tId, tStopping = pApplicationState->m_pAuthenticationStopping]() -> HWND
                {
                    if (tStopping->load(std::memory_order_acquire) || !pApplicationState->m_pTerminalWorkspace)
                    {
                        return nullptr;
                    }
                    return pApplicationState->m_pTerminalWorkspace->OwnerFor(tId);
                };
                return pApplicationState->AuthenticationFor(tProfile, true, {}, std::move(tOwner));
            },
            [pApplicationState](
                ui::TerminalControl &tControl, const storage::ServerProfile &tProfile, const ssh::HostKeyInfo &tKey)
            {
                const HWND hOwner = pApplicationState->m_pTerminalWorkspace->OwnerFor(tControl);
                return IsWindow(hOwner) && pApplicationState->ConfirmHostKey(tProfile, tKey, hOwner);
            });
        this->m_pTerminalSessions->SetStateCallback(
            [pApplicationState](ui::TerminalControl &tPane, ui::ViewState tState)
            {
                if (pApplicationState->m_pMainWindow)
                {
                    pApplicationState->m_pTerminalWorkspace->UpdateState(tPane, std::move(tState));
                }
            });
        this->m_pTerminalSessions->SetCommandHistoryServiceProvider(
            [pApplicationState]
            {
                return pApplicationState->EnsureCommandHistory();
            });
        this->m_pTerminalSessions->SetCachedPathCompletion(this->m_pCachedPaths);
        this->m_pCompletionValidation = std::make_shared<CompletionValidationService>(
            this->m_pUiDispatcher,
            [pApplicationState](const CompletionValidationIdentity &tIdentity,
                                const CompletionValidationCancellation &tCancellation)
                -> Result<std::unique_ptr<ICompletionMetadataConnection>>
            {
                if (pApplicationState->m_pAuthenticationStopping->load(std::memory_order_acquire) ||
                    (tCancellation && tCancellation->load(std::memory_order_acquire)))
                {
                    return Status{ErrorCode::cancelled, L"后台补全校验已取消。"};
                }
                {
                    std::scoped_lock tLock(pApplicationState->m_tServerProfilesMutex);
                    const auto tCurrent = pApplicationState->m_arServerProfiles.find(tIdentity.profile.id);
                    if (tCurrent == pApplicationState->m_arServerProfiles.end() ||
                        !storage::SameConnectionParameters(tCurrent->second, tIdentity.profile))
                    {
                        return Status{ErrorCode::invalid_argument, L"后台补全配置快照已失效。"};
                    }
                }
                // false 禁止缺少密码、私钥口令和 MFA 时弹窗；不复用终端的瞬时明文。
                auto tAuthentication = pApplicationState->FileAuthenticationFor(tIdentity.profile, false);
                if (!tAuthentication)
                {
                    return tAuthentication.status();
                }
                return OpenCompletionMetadataConnection(tIdentity,
                                                        std::move(tAuthentication).value(),
                                                        pApplicationState->m_pPaths->known_hosts(),
                                                        tCancellation);
            });
        this->m_pTerminalSessions->SetCompletionValidationService(this->m_pCompletionValidation);
        this->m_pPortForwards = std::make_unique<PortForwardController>(this->m_pUiDispatcher);
    }

    // 依赖已创建的转发控制器、UI 投递桥和配置仓储，绑定转发页并恢复监听配置。
    // UI 只发出请求；辅助进程回执再驱动规则状态与持久化，不能把进程 running 当作清理成功。
    void ConfigurePortForwarding()
    {
        auto *pApplicationState = this;
        // 只有辅助进程确认规则已清理后才删除恢复记录，确保异常退出后仍能补偿处理残留规则。
        auto &tPortForwardPage = this->m_pMainWindow->port_forward_page();
        this->m_pFirewallHelper = std::make_unique<FirewallHelperClient>(
            this->m_pUiDispatcher,
            [pApplicationState](FirewallHelperUpdate tUpdate)
            {
                if (!pApplicationState->m_pMainWindow)
                {
                    return;
                }
                ui::FirewallHelperUiState tUiState = ui::FirewallHelperUiState::off;
                switch (tUpdate.state)
                {
                case FirewallHelperState::off:
                    tUiState = ui::FirewallHelperUiState::off;
                    break;
                case FirewallHelperState::starting:
                    tUiState = ui::FirewallHelperUiState::starting;
                    break;
                case FirewallHelperState::running:
                    tUiState = ui::FirewallHelperUiState::running;
                    break;
                case FirewallHelperState::stopping:
                    tUiState = ui::FirewallHelperUiState::stopping;
                    break;
                case FirewallHelperState::error:
                    tUiState = ui::FirewallHelperUiState::error;
                    break;
                }
                // running/off 只描述辅助进程，不证明任何规则已删除。
                pApplicationState->m_pMainWindow->port_forward_page().SetFirewallHelperState(
                    tUiState, std::move(tUpdate.message));
            },
            [pApplicationState](FirewallRuleUpdate tUpdate)
            {
                if (tUpdate.succeeded && pApplicationState->m_pRepository)
                {
                    const auto tFound = std::ranges::find_if(pApplicationState->m_arPortForwardRecords,
                                                             [&](const auto &tItem)
                                                             {
                                                                 return tItem.second.bind_address == "0.0.0.0" &&
                                                                        tItem.second.local_port == tUpdate.local_port;
                                                             });
                    if (tFound != pApplicationState->m_arPortForwardRecords.end())
                    {
                        tFound->second.firewall_enabled = tUpdate.enabled;
                        (void)pApplicationState->m_pRepository->UpsertPortForward(tFound->second);
                    }
                    if (tUpdate.enabled)
                    {
                        (void)pApplicationState->m_pRepository->UpsertFirewallRule(
                            {tUpdate.session_id, tUpdate.local_port, tUpdate.rule_name});
                    }
                    else if (!tUpdate.session_id.empty())
                    {
                        (void)pApplicationState->m_pRepository->RemoveFirewallRule(tUpdate.session_id,
                                                                                   tUpdate.local_port);
                    }
                }
                if (pApplicationState->m_pMainWindow)
                {
                    pApplicationState->m_pMainWindow->port_forward_page().SetFirewallRuleState(
                        "0.0.0.0", tUpdate.local_port, tUpdate.enabled, tUpdate.succeeded, std::move(tUpdate.message));
                }
            },
            [pApplicationState]
            {
                std::vector<FirewallRuleIdentity> arPending;
                const auto tRules = pApplicationState->m_pRepository->ListFirewallRules();
                if (tRules)
                {
                    for (const auto &tRule : tRules.value())
                    {
                        arPending.push_back({tRule.session_id, tRule.local_port});
                    }
                }
                return arPending;
            },
            [pApplicationState]
            {
                if (pApplicationState->m_pFirewallHelper)
                {
                    pApplicationState->ApplyConfirmedFirewallCleanups(
                        pApplicationState->m_pFirewallHelper->TakeConfirmedCleanups());
                }
            });
        tPortForwardPage.SetFirewallHelperRequestedCallback(
            [pApplicationState](bool bEnabled)
            {
                if (pApplicationState->m_pFirewallHelper)
                {
                    pApplicationState->m_pFirewallHelper->SetEnabled(bEnabled);
                }
            });
        tPortForwardPage.SetFirewallRuleRequestedCallback(
            [pApplicationState](std::string sBindAddress, std::uint16_t nLocalPort, bool bEnabled)
            {
                if (sBindAddress == "0.0.0.0" && pApplicationState->m_pFirewallHelper)
                {
                    pApplicationState->m_pFirewallHelper->SetRule(nLocalPort, bEnabled);
                }
            });
        tPortForwardPage.SetStartRequestedCallback(
            [pApplicationState](ui::PortForwardRequest tRequest)
            {
                if (!pApplicationState->m_pRepository)
                {
                    return;
                }
                const std::string sIdentity =
                    pApplicationState->PortForwardIdentity(tRequest.bind_address, tRequest.local_port);
                const auto tExisting = pApplicationState->m_arPortForwardRecords.find(sIdentity);
                if (tExisting != pApplicationState->m_arPortForwardRecords.end() && tExisting->second.proxy_enabled)
                {
                    (void)pApplicationState->SetProxyEnabled(tRequest.bind_address, tRequest.local_port, false);
                }
                storage::PortForwardRecord tRecord;
                tRecord.local_port = tRequest.local_port;
                tRecord.bind_address = std::move(tRequest.bind_address);
                tRecord.target_address = std::move(tRequest.target_address);
                tRecord.target_port = tRequest.target_port;
                tRecord.proxy_enabled = false;
                tRecord.firewall_enabled = false;
                const auto tSaved = pApplicationState->m_pRepository->UpsertPortForward(tRecord);
                if (!tSaved)
                {
                    pApplicationState->ShowPortForwardStorageError(L"无法保存端口转发配置。", tSaved);
                    return;
                }
                pApplicationState->m_arPortForwardRecords[sIdentity] = tRecord;
                pApplicationState->UpdatePortForwardEntry(tRecord, PortForwardState::stopped, L"已关闭");
            });
        tPortForwardPage.SetProxyRequestedCallback(
            [pApplicationState](std::string sBindAddress, std::uint16_t nLocalPort, bool bEnabled)
            {
                (void)pApplicationState->SetProxyEnabled(sBindAddress, nLocalPort, bEnabled);
            });
        tPortForwardPage.SetDeleteRequestedCallback(
            [pApplicationState](std::string sBindAddress, std::uint16_t nLocalPort)
            {
                pApplicationState->DeletePortForward(sBindAddress, nLocalPort);
            });

        // 恢复端口转发配置。代理开关可以恢复，但同一端口只允许启动一个监听地址；防火墙
        // 权限绝不静默恢复，必须由用户显式启动管理员辅助进程后重新开启。
        auto tPersistedForwards = this->m_pRepository->ListPortForwards();
        if (!tPersistedForwards)
        {
            this->ShowPortForwardStorageError(L"无法加载端口转发配置。", tPersistedForwards.status());
        }
        else
        {
            std::unordered_set<std::uint16_t> arEnabledPorts;
            for (auto tRecord : tPersistedForwards.value())
            {
                // 防火墙权限与规则不自动恢复。持久化清理记录保留到提权进程确认删除，
                // 但页面开关始终从关闭状态开始。
                if (tRecord.firewall_enabled)
                {
                    tRecord.firewall_enabled = false;
                    (void)this->m_pRepository->UpsertPortForward(tRecord);
                }
                if (tRecord.proxy_enabled && !arEnabledPorts.insert(tRecord.local_port).second)
                {
                    tRecord.proxy_enabled = false;
                    (void)this->m_pRepository->UpsertPortForward(tRecord);
                }
                const std::string sIdentity = this->PortForwardIdentity(tRecord.bind_address, tRecord.local_port);
                this->m_arPortForwardRecords[sIdentity] = tRecord;
                this->UpdatePortForwardEntry(
                    tRecord, PortForwardState::stopped, tRecord.proxy_enabled ? L"等待启动..." : L"已关闭");
            }
            for (const auto &[identity, record] : this->m_arPortForwardRecords)
            {
                (void)identity;
                if (record.proxy_enabled)
                {
                    this->StartPortForward(record.bind_address, record.local_port);
                }
            }
        }
        const auto tPendingFirewall = this->m_pRepository->ListFirewallRules();
        if (tPendingFirewall && !tPendingFirewall.value().empty())
        {
            tPortForwardPage.SetFirewallHelperState(ui::FirewallHelperUiState::off,
                                                    L"检测到 " + std::to_wstring(tPendingFirewall.value().size()) +
                                                        L" 条待清理防火墙规则");
        }
    }

    // 连接控制器就绪后才开放终端激活、标签关闭和服务器管理操作。
    // 页面传递 server-id 与稳定 tab-id；认证、主机密钥确认和会话生命周期仍由应用层协调。
    void BindServerActions()
    {
        auto *pApplicationState = this;
        auto &tTerminal = this->m_pMainWindow->terminal_page();
        // 配置提交后刷新三个模块共用的服务器视图，不让页面维护独立的配置副本。
        tTerminal.SetServerActivatedCallback(
            [pApplicationState](std::string_view sServerId, ui::TerminalTabId tTabId)
            {
                pApplicationState->ConnectServer(sServerId, tTabId);
            });
        tTerminal.SetPaneClosingCallback(
            [pApplicationState](ui::TerminalTabId tTabId)
            {
                pApplicationState->DisconnectPane(tTabId);
            });
        this->m_pMainWindow->SetServerManagerCallback(
            [pApplicationState]
            {
                pApplicationState->OpenServerManager();
            });
        this->m_pMainWindow->SetAccountPasswordsCallback(
            [pApplicationState]
            {
                if (pApplicationState->m_pRepository && pApplicationState->m_pVault)
                {
                    ShowAccountPasswordsDialog(pApplicationState->m_pMainWindow->hwnd(),
                                               *pApplicationState->m_pRepository,
                                               *pApplicationState->m_pVault);
                }
            });
    }

    // 文件会话、传输连接池和配置仓储就绪后创建文件级调度器，并恢复持久化父任务。
    // 本地端点也供编辑器使用，所以必须先于 ConfigureEditor 创建；退出时顺序反过来。
    void ConfigureTransfers()
    {
        auto *pApplicationState = this;
        // TransferPage 自带一个可关闭的本地窗格；启动时不恢复远程面板。远程文件工作项
        // 通过 TransferSessionPool 租用独立 SFTP 连接，本地工作项复用无状态 LocalEndpoint。
        auto &tTransfer = this->m_pMainWindow->transfer_page();
        tTransfer.ResetRemotePanes();

        this->m_pLocalEndpoint = std::make_shared<transfer::LocalEndpoint>();
        this->m_pLocalEditorDirectoryExecutor = std::make_unique<ui::detail::BackgroundExecutor>(1);
        this->m_pTransferManager = std::make_shared<transfer::TransferManager>(
            [pApplicationState](const transfer::FileUri &tUri, std::shared_ptr<const std::atomic_bool> pCancellation)
            {
                if (tUri.is_local())
                {
                    return std::shared_ptr<transfer::IFileEndpoint>(pApplicationState->m_pLocalEndpoint);
                }
                if (!pApplicationState->m_pTransferSessions)
                {
                    return std::shared_ptr<transfer::IFileEndpoint>{};
                }
                return pApplicationState->m_pTransferSessions->Acquire(tUri, std::move(pCancellation));
            },
            transfer::TransferManager::kDefaultConcurrency,
            transfer::TransferManager::kAdaptiveBufferBytes,
            [pApplicationState](const transfer::FileUri &tUri)
            {
                // 暂存清理只借已有浏览/编辑端点；取消任务不能为删临时文件重新认证或建连。
                auto tEndpoint = pApplicationState->EndpointFor(tUri);
                return tEndpoint && tEndpoint->available() ? tEndpoint : nullptr;
            });
        this->m_pTransferPersistence = std::make_unique<TransferPersistenceCoordinator>(*this->m_pRepository);
        this->m_pTransferPersistence->Start();
        // observer 可能从传输工作线程触发：这里只合并最新父任务快照并唤醒专用持久化线程；
        // 涉及页面和会话租约的操作仍必须再次投递回主窗口线程。
        this->m_pTransferManager->set_observer(
            [pApplicationState](transfer::TransferJob tSnapshot)
            {
                if (pApplicationState->m_pMainWindow)
                {
                    pApplicationState->m_pMainWindow->transfer_page().NotifyQueueChanged();
                }
                if (pApplicationState->m_pTransferPersistence)
                {
                    pApplicationState->m_pTransferPersistence->Queue(tSnapshot);
                }
                if (!IsTerminalTransferState(tSnapshot.state) || !pApplicationState->m_pMainWindow)
                {
                    return;
                }
                std::vector<std::string> arServers;
                if (tSnapshot.spec.source.is_sftp())
                {
                    arServers.push_back(tSnapshot.spec.source.authority());
                }
                if (tSnapshot.spec.target.is_sftp() &&
                    (arServers.empty() || arServers.front() != tSnapshot.spec.target.authority()))
                {
                    arServers.push_back(tSnapshot.spec.target.authority());
                }
                if (!arServers.empty())
                {
                    pApplicationState->m_pMainWindow->PostUiTask(
                        [pApplicationState, tServers = std::move(arServers)]
                        {
                            for (const auto &tServerId : tServers)
                            {
                                pApplicationState->MaybeReleaseTransferLease(tServerId);
                            }
                        });
                }
            });
        this->RestoreTransferJobs();
        tTransfer.SetTransferManager(this->m_pTransferManager);
        tTransfer.SetShellDragResolver(
            [pApplicationState](const transfer::FileUri &tUri, std::shared_ptr<const std::atomic_bool> pCancellation)
            {
                if (!pApplicationState->m_pTransferSessions)
                {
                    return std::shared_ptr<transfer::IFileEndpoint>{};
                }
                return pApplicationState->m_pTransferSessions->Acquire(tUri, std::move(pCancellation));
            });
        tTransfer.SetOpenRemoteSessionCallback(
            [pApplicationState](std::string sServerId)
            {
                pApplicationState->OpenTransferServer(std::move(sServerId));
            });
        tTransfer.SetPaneClosedCallback(
            [pApplicationState](ui::TransferPaneId tPaneId)
            {
                pApplicationState->CloseTransferPane(tPaneId);
            });
        tTransfer.SetPaneActionCallback(
            [pApplicationState](ui::TransferPaneId tPaneId, ui::ViewRecoveryAction tAction)
            {
                if (tAction == ui::ViewRecoveryAction::ManageServer)
                {
                    pApplicationState->OpenServerManager();
                    return;
                }
                if (tAction != ui::ViewRecoveryAction::Retry || !pApplicationState->m_pMainWindow)
                {
                    return;
                }
                if (const auto tConnected = pApplicationState->m_arTransferPaneServers.find(tPaneId);
                    tConnected != pApplicationState->m_arTransferPaneServers.end())
                {
                    const auto tProbe = transfer::FileUri::sftp(tConnected->second, "/");
                    if (!pApplicationState->m_pFileSessions || !pApplicationState->m_pFileSessions->EndpointFor(tProbe))
                    {
                        pApplicationState->OpenTransferServer(tConnected->second, tPaneId);
                        return;
                    }
                    (void)pApplicationState->m_pMainWindow->transfer_page().RefreshPane(tPaneId);
                    return;
                }
                const auto tLocation = pApplicationState->m_pMainWindow->transfer_page().pane_location(tPaneId);
                if (tLocation && tLocation->is_sftp())
                {
                    pApplicationState->OpenTransferServer(tLocation->authority(), tPaneId);
                }
            });
        // 文件面板的远程目录枚举必须经 FileSessionController 所属 Reactor。每个 pane 只
        // 保留最新任务句柄；新请求先取消旧任务，完成回调再核对 task-id，防止旧目录覆盖
        // 用户刚刚进入的新路径。
        tTransfer.SetAsyncDirectoryList(
            [pApplicationState](ui::TransferPaneId tPaneId,
                                std::shared_ptr<transfer::IFileEndpoint> /*endpoint*/,
                                transfer::FileUri tLocation,
                                ui::TransferPage::DirectoryListCompletion tCompletion)
            {
                if (!pApplicationState->m_pFileSessions)
                {
                    tCompletion({}, L"SFTP 文件会话已关闭。");
                    return;
                }
                const auto tExisting = pApplicationState->m_arTransferDirectoryTasks.find(tPaneId);
                if (tExisting != pApplicationState->m_arTransferDirectoryTasks.end())
                {
                    tExisting->second.cancel();
                    pApplicationState->m_arTransferDirectoryTasks.erase(tExisting);
                }
                auto tTaskId = std::make_shared<ssh::ReactorTaskId>(0);
                auto tTask = pApplicationState->m_pFileSessions->AsyncList(
                    std::move(tLocation),
                    [pApplicationState, tPaneId, tTaskId, tCompletion = std::move(tCompletion)](
                        FileDirectoryListResult tResult) mutable
                    {
                        const auto tActive = pApplicationState->m_arTransferDirectoryTasks.find(tPaneId);
                        if (tActive != pApplicationState->m_arTransferDirectoryTasks.end() &&
                            tActive->second.id() == *tTaskId)
                        {
                            pApplicationState->m_arTransferDirectoryTasks.erase(tActive);
                        }
                        if (!tResult.status)
                        {
                            if (pApplicationState->IsRecoverableEditorSessionFailure(tResult.status))
                            {
                                pApplicationState->InvalidateSharedFileSession(tResult.directory.authority());
                            }
                            tCompletion({}, tResult.status.message());
                            return;
                        }
                        tCompletion(std::move(tResult.entries), {});
                    });
                *tTaskId = tTask.id();
                pApplicationState->m_arTransferDirectoryTasks.insert_or_assign(tPaneId, std::move(tTask));
            });
    }

    // 本地端点、文件会话和 UI 页面就绪后创建编辑协调器，绑定导航、保存及关闭确认。
    // 页面收集服务器/路径/文件选择；协调器负责后台缓存与保存，不把后台 I/O 放回 UI 线程。
    void ConfigureEditor()
    {
        auto *pApplicationState = this;
        // 目录和 .lnk 在应用层解析成 FileUri，普通文件才交给文档控制器打开。
        this->m_pEditorController =
            std::make_unique<EditorController>(this->m_pMainWindow->editor_page(),
                                               *this->m_pPaths,
                                               [pApplicationState](const transfer::FileUri &tUri)
                                               {
                                                   return pApplicationState->EndpointFor(tUri);
                                               });
        this->m_pMainWindow->SetCloseRequestCallback(
            [pApplicationState](auto tCompleted)
            {
                pApplicationState->m_pEditorController->PrepareForShutdown(std::move(tCompleted));
            });
        this->m_pEditorController->SetFileActivationResolver(
            [pApplicationState](const ui::EditorFileActivation &tActivation) -> std::optional<transfer::FileUri>
            {
                if (tActivation.entry.directory)
                {
                    return std::nullopt;
                }
                if (tActivation.server_id == sKLocalHostServerId)
                {
                    return transfer::FileUri::local(WideToUtf8(tActivation.directory))
                        .joined(WideToUtf8(tActivation.entry.name));
                }
                const auto tFound = pApplicationState->m_arServerProfiles.find(tActivation.server_id);
                if (tFound == pApplicationState->m_arServerProfiles.end())
                {
                    return std::nullopt;
                }
                return transfer::FileUri::sftp(tFound->second.id, WideToUtf8(tActivation.directory))
                    .joined(WideToUtf8(tActivation.entry.name));
            });
        this->m_pEditorController->SetDirectoryActivationCallback(
            [pApplicationState](const ui::EditorFileActivation &tActivation)
            {
                const bool bLocal = tActivation.server_id == sKLocalHostServerId;
                if (!bLocal && !pApplicationState->m_arServerProfiles.contains(tActivation.server_id))
                {
                    return;
                }
                if (bLocal && tActivation.entry.local_shortcut)
                {
                    const auto tShortcutUri = transfer::FileUri::local(WideToUtf8(tActivation.directory))
                                                  .joined(WideToUtf8(tActivation.entry.name));
                    const auto tTarget = ui::local_shortcut::Resolve(Utf8ToWide(tShortcutUri.path()));
                    if (tTarget.kind == ui::local_shortcut::TargetKind::this_pc)
                    {
                        pApplicationState->LoadEditorDirectory(tActivation.server_id, transfer::FileUri::local("/"));
                    }
                    else if (tTarget.kind == ui::local_shortcut::TargetKind::directory)
                    {
                        pApplicationState->LoadEditorDirectory(tActivation.server_id,
                                                               transfer::FileUri::local(WideToUtf8(tTarget.path)));
                    }
                    else if (tTarget.kind == ui::local_shortcut::TargetKind::file &&
                             pApplicationState->m_pEditorController)
                    {
                        pApplicationState->m_pEditorController->Open(
                            transfer::FileUri::local(WideToUtf8(tTarget.path)));
                    }
                    return;
                }
                auto tDirectory =
                    bLocal ? transfer::FileUri::local(WideToUtf8(tActivation.directory))
                           : transfer::FileUri::sftp(tActivation.server_id, WideToUtf8(tActivation.directory));
                if (tActivation.entry.name == L"..")
                {
                    tDirectory = tDirectory.parent();
                }
                else
                {
                    tDirectory = tDirectory.joined(WideToUtf8(tActivation.entry.name));
                }
                pApplicationState->LoadEditorDirectory(tActivation.server_id, std::move(tDirectory));
            });
        this->m_pMainWindow->editor_page().SetServerChangedCallback(
            [pApplicationState](std::string sServerId)
            {
                if (sServerId != sKLocalHostServerId && !pApplicationState->m_arServerProfiles.contains(sServerId))
                {
                    pApplicationState->RefreshProfileViews();
                    return;
                }
                pApplicationState->LoadEditorInitialDirectory(std::move(sServerId));
            });
        this->m_pMainWindow->editor_page().SetPathChangedCallback(
            [pApplicationState](std::string sServerId, std::wstring sPath)
            {
                const bool bLocal = sServerId == sKLocalHostServerId;
                if (!bLocal && !pApplicationState->m_arServerProfiles.contains(sServerId))
                {
                    pApplicationState->RefreshProfileViews();
                    return;
                }
                const std::string sRequestedPath = WideToUtf8(sPath);
                pApplicationState->LoadEditorDirectory(
                    sServerId,
                    bLocal ? transfer::FileUri::local(sRequestedPath.empty() ? "/" : sRequestedPath)
                           : transfer::FileUri::sftp(sServerId, sRequestedPath.empty() ? "/" : sRequestedPath));
            });
        this->m_pMainWindow->editor_page().SetHistoryNavigationCallback(
            [pApplicationState](const bool bForward)
            {
                pApplicationState->NavigateEditorHistory(bForward);
            });
        this->m_pMainWindow->editor_page().SetViewActionCallback(
            [pApplicationState](ui::ViewRecoveryAction tAction)
            {
                if (tAction == ui::ViewRecoveryAction::Retry)
                {
                    pApplicationState->RetryEditorDirectory();
                }
                else if (tAction == ui::ViewRecoveryAction::ManageServer)
                {
                    pApplicationState->OpenServerManager();
                }
            });
        // 保存、冲突差异和另存为仍由应用层协调：UI 只收集目标路径，文档服务执行冲突检查
        // 与原子写回。差异预览限制两侧大小，避免一次冲突复制过多文本到 Scintilla。
        this->m_pEditorController->SetSaveAsTargetResolver(
            [pApplicationState](const transfer::FileUri &tCurrent) -> std::optional<transfer::FileUri>
            {
                if (!pApplicationState->m_pMainWindow || !tCurrent.is_sftp())
                {
                    return std::nullopt;
                }
                auto tValue = ui::ShowCredentialPrompt(pApplicationState->m_pMainWindow->hwnd(),
                                                       L"远程另存为",
                                                       L"请输入同一服务器上的完整远程路径：",
                                                       false,
                                                       Utf8ToWide(tCurrent.path()));
                if (!tValue || tValue->empty())
                {
                    return std::nullopt;
                }
                return tCurrent.with_path(WideToUtf8(*tValue));
            });
        this->m_pEditorController->SetConflictDiffCallback(
            [pApplicationState](ui::EditorDocumentId tSourceId,
                                const transfer::FileUri &tUri,
                                const editor::ConflictSnapshot &tSnapshot)
            {
                if (!pApplicationState->m_pMainWindow)
                {
                    return;
                }
                if (tSnapshot.remote_missing || tSnapshot.remote_too_large || tSnapshot.remote_is_binary)
                {
                    std::wstring sMessage = tSnapshot.remote_missing     ? L"远端文件已被删除，无法生成文本差异。"
                                            : tSnapshot.remote_too_large ? L"远端文件超过 20 MB，未载入差异内容。"
                                                                         : L"远端文件是二进制内容，无法生成文本差异。";
                    ::SLink::ui::ShowMessageDialog(pApplicationState->m_pMainWindow->hwnd(),
                                                   sMessage.c_str(),
                                                   L"查看远端差异",
                                                   MB_OK | MB_ICONINFORMATION);
                    return;
                }

                constexpr std::size_t nKMaximumSideBytes = 2U * 1024U * 1024U;
                const auto tAppendSide =
                    [nKMaximumSideBytes](std::string &sOutput, std::string_view sLabel, const std::string &sText)
                {
                    sOutput.append(sLabel);
                    sOutput.push_back('\n');
                    const std::size_t nCount = std::min(sText.size(), nKMaximumSideBytes);
                    sOutput.append(sText.data(), nCount);
                    if (nCount != 0 && sOutput.back() != '\n')
                    {
                        sOutput.push_back('\n');
                    }
                    if (sText.size() > nCount)
                    {
                        sOutput.append("... [内容过大，差异视图已截断]\n");
                    }
                };
                std::string sComparison;
                sComparison.reserve(std::min(tSnapshot.local_text.size(), nKMaximumSideBytes) +
                                    std::min(tSnapshot.remote_text.size(), nKMaximumSideBytes) + 256);
                tAppendSide(sComparison, "===== 当前编辑缓存 =====", tSnapshot.local_text);
                tAppendSide(sComparison, "===== 服务器当前版本 =====", tSnapshot.remote_text);

                ui::EditorDocumentDescriptor tDocument;
                tDocument.id = (std::uint64_t{1} << 63U) | tSourceId;
                tDocument.title = L"差异 · " + Utf8ToWide(tUri.filename());
                tDocument.server_id = tUri.is_sftp() ? tUri.authority() : std::string(sKLocalHostServerId);
                tDocument.remote_path = L"本地缓存 ↔ " + Utf8ToWide(tUri.path());
                tDocument.content = std::move(sComparison);
                tDocument.encoding = ui::EditorTextEncoding::Utf8;
                tDocument.eol = ui::EditorEolStyle::Lf;
                tDocument.kind = ui::EditorDocumentKind::Text;
                tDocument.read_only = true;
                pApplicationState->m_pMainWindow->editor_page().OpenDocument(std::move(tDocument));
            });
    }

    // 两个模块各自初始化完成后再接通“传输页打开编辑器”，避免绑定时引用尚未创建的控制器。
    // 异步回调不拥有 Impl；文件会话与编辑器均在应用退出的受控清理顺序内停止。
    void BindTransferEditor()
    {
        auto *pApplicationState = this;
        auto &tTransfer = this->m_pMainWindow->transfer_page();
        // 从文件传输页发起远程编辑时，先确保该服务器的共享文件会话已建立，再切换页面、
        // 加载父目录并打开文档；这样编辑器不会拿到尚未连接或即将销毁的端点。
        tTransfer.SetRemoteEditCallback(
            [pApplicationState](const transfer::FileUri &tUri)
            {
                if (!pApplicationState->m_pEditorController || !pApplicationState->m_pMainWindow || !tUri.is_sftp())
                {
                    return;
                }
                const auto tProfile = pApplicationState->m_arServerProfiles.find(tUri.authority());
                if (tProfile == pApplicationState->m_arServerProfiles.end())
                {
                    return;
                }
                pApplicationState->EnsureEditorServer(
                    tUri.authority(),
                    [pApplicationState, tUri](Status tStatus)
                    {
                        if (!tStatus)
                        {
                            pApplicationState->ShowOperationError(L"无法打开远程编辑器", tStatus);
                            return;
                        }
                        std::vector<ui::EditorServerOption> arServers;
                        arServers.push_back({std::string(sKLocalHostServerId), L"本地主机", true});
                        for (const auto *pItem : pApplicationState->SortedProfiles())
                        {
                            arServers.push_back({pItem->id, Utf8ToWide(pItem->name), false});
                        }
                        pApplicationState->m_pMainWindow->editor_page().SetServers(std::move(arServers),
                                                                                   tUri.authority());
                        pApplicationState->m_pMainWindow->SelectServerSidebarItem(tUri.authority());
                        pApplicationState->m_pMainWindow->ShowPage(ui::MainPage::Editor);
                        pApplicationState->LoadEditorDirectory(tUri.authority(), tUri.parent());
                        pApplicationState->m_pEditorController->Open(tUri);
                    });
            });
    }

    void Shutdown()
    {
        // 必须先唤醒等待 UI 的认证任务，再 join 任何业务/Reactor 线程。
        m_pAuthenticationStopping->store(true, std::memory_order_release);
        // 退出协调只表达依赖顺序：先停生产者，再关文件会话、代理和终端，最后刷库。
        if (m_pLog)
        {
            core::LogInfo("SLink shutdown");
        }
        StopFileProducers();
        CloseFileSessions();
        StopPortForwarding();
        StopTerminalAndFlushStorage();
    }
};

Application::Application() : m_pImpl(std::make_unique<Impl>())
{
}
Application::~Application() = default;

int Application::Run(HINSTANCE instance, int nShowCommand)
{
    // 先建立进程级 Windows 运行环境，后续 UI 和 Shell 操作才能安全初始化。
    // DPI 必须在创建任何 HWND 前设置；COM STA 是 Shell 图标、快捷方式和文件对话框的
    // 基础；通用控件类也必须先注册。任一步失败都直接终止，避免进入半初始化 UI。
    if (!InitializeDpiAwareness())
    {
        ShowStartupFailure(WindowsErrorText(L"无法启用 Per-Monitor V2 高 DPI 模式", GetLastError()));
        return nKStartupFailureExitCode;
    }

    // COM apartment 覆盖整个消息循环与退出清理，不能在拆分初始化函数时缩短它的作用域。
    CComApartment tCom;
    if (!tCom.Initialize())
    {
        ShowStartupFailure(L"无法初始化 COM 单线程单元。\r\n\r\nHRESULT: " + HResultText(tCom.result()));
        return nKStartupFailureExitCode;
    }

    INITCOMMONCONTROLSEX tCommonControls{sizeof(tCommonControls)};
    tCommonControls.dwICC = ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES | ICC_TAB_CLASSES | ICC_PROGRESS_CLASS;
    if (!InitCommonControlsEx(&tCommonControls))
    {
        ShowStartupFailure(WindowsErrorText(L"无法初始化 Windows 通用控件", GetLastError()));
        return nKStartupFailureExitCode;
    }

    // 再准备便携路径、崩溃诊断、运行日志、配置仓储和 Vault，并读取初始主题及服务器列表。
    // 运行日志写 logs 下的轮转文件，不写数据库；失败时不创建窗口，也不退回写入系统目录。
    ui::theme::Mode tConfiguredTheme{};
    if (!m_pImpl->InitializePortableState(tConfiguredTheme))
    {
        return nKStartupFailureExitCode;
    }

    // 创建共享终端工作区和主窗口；所有页面仍随窗口初始化，不把控件创建延后到首次使用。
    // 有效 HWND 是后台完成通知的投递目标，必须先于 UI 投递桥和各网络控制器存在。
    m_pImpl->m_pTerminalWorkspace = std::make_unique<ui::TerminalWorkspace>();
    m_pImpl->m_pMainWindow = std::make_unique<ui::MainWindow>();
    if (!m_pImpl->m_pMainWindow->SetTerminalWorkspace(*m_pImpl->m_pTerminalWorkspace))
    {
        ShowStartupFailure(L"无法初始化终端工作区。");
        m_pImpl->m_pMainWindow.reset();
        return nKStartupFailureExitCode;
    }
    if (!m_pImpl->m_pMainWindow->Create(instance, nShowCommand))
    {
        ShowStartupFailure(WindowsErrorText(L"无法创建 SLink 主窗口", GetLastError()));
        m_pImpl->m_pMainWindow.reset();
        return nKStartupFailureExitCode;
    }

    auto *pMainWindow = m_pImpl->m_pMainWindow.get();
    // 显示偏好只依赖窗口与仓储；历史管理入口还需要下面建立的 UI 投递桥。
    m_pImpl->ConfigureWindowPreferences(tConfiguredTheme);

    m_pImpl->m_pUiDispatcher = std::make_shared<ssh::FunctionUiDispatcher>(
        [pMainWindow](std::function<void()> tCallback)
        {
            if (!pMainWindow->PostUiTask(std::move(tCallback)))
            {
                core::LogWarn(L"SLink: UI task notification was not accepted.\n");
            }
        });
    m_pImpl->ConfigureCommandHistory();

    // 先建立共用网络能力，再绑定消费它们的页面操作；配置恢复不会替用户自动打开远程终端。
    m_pImpl->CreateNetworkControllers();

    m_pImpl->ConfigurePortForwarding();

    m_pImpl->BindServerActions();

    // 传输初始化提供本地文件端点，编辑器随后复用；最后才接通跨模块的“打开编辑”操作。
    m_pImpl->ConfigureTransfers();

    m_pImpl->ConfigureEditor();

    m_pImpl->BindTransferEditor();

    // 所有依赖和回调就绪后才进入消息循环，Run 这里只表达装配顺序，不承载各模块的绑定细节。
    // 循环结束后先由 Shutdown 停止后台任务、Reactor、代理和辅助进程并刷新存储，再销毁窗口。
    // 配置仓储和 Vault 最后释放，保证生产者退出期间仍可完成草稿、任务恢复信息等收尾写入。
    const int nExitCode = m_pImpl->m_pMainWindow->RunMessageLoop();
    m_pImpl->Shutdown();
    m_pImpl->m_pMainWindow.reset();
    m_pImpl->m_pRepository.reset();
    m_pImpl->m_pStateStore.reset();
    m_pImpl->m_pVault.reset();
    return nExitCode;
}

} // namespace SLink::app
