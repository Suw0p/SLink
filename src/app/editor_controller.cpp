#include "core/logging.hpp"
// 远程编辑协调器实现：按服务器串行、跨服务器并行执行文档操作，再把结果投递回 UI。
#include "app/editor_controller.hpp"
#include "app/editor_work_scheduler.hpp"
#include "editor/gb2312_codec.hpp"
#include "ui/file_operation_dialogs.hpp"

#ifndef _WIN32
#error EditorController is a Windows-only implementation
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <commctrl.h>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace SLink::app
{
namespace
{

constexpr UINT nKDispatchMessage = WM_APP + 0x534;
constexpr std::chrono::milliseconds tKCheckpointDelay{400};
#ifdef SLINK_EDITOR_TESTS
constexpr std::chrono::milliseconds kWorkerIdleTimeout{25};
#else
constexpr std::chrono::milliseconds kWorkerIdleTimeout{3000};
#endif
constexpr wchar_t chKDispatchClass[] = L"SLink.EditorController.Dispatch.1";

// 提交前的异常还可能来自 URI/回调复制、容器扩容和页面状态更新，而不只是队列。
// 回滚对象直接内联保存无分配 lambda，避免低内存时“创建回滚本身”再次失败。
template <typename Action> class CSubmissionRollback
{
public:
    explicit CSubmissionRollback(Action tAction) noexcept : m_tAction(std::move(tAction))
    {
    }
    ~CSubmissionRollback()
    {
        Run();
    }
    void Commit() noexcept
    {
        m_bActive = false;
    }
    void Run() noexcept
    {
        if (!std::exchange(m_bActive, false))
        {
            return;
        }
        try
        {
            m_tAction();
        }
        catch (...)
        {
            // 页面已先恢复状态标记/只读位；失败的次要状态文字重绘不能二次抛出。
        }
    }
    CSubmissionRollback(const CSubmissionRollback &) = delete;
    CSubmissionRollback &operator=(const CSubmissionRollback &) = delete;

private:
    Action m_tAction;
    bool m_bActive{true};
};

std::wstring Utf8ToWide(std::string_view sText)
{
    if (sText.empty())
    {
        return {};
    }
    const int length =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0);
    if (length <= 0)
    {
        return L"Invalid UTF-8 text";
    }
    std::wstring sResult(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), sResult.data(), length);
    return sResult;
}

std::string WideToUtf8(std::wstring_view sText)
{
    if (sText.empty())
    {
        return {};
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
    {
        throw std::invalid_argument("Text is not valid Unicode");
    }
    std::string sResult(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        sText.data(),
                        static_cast<int>(sText.size()),
                        sResult.data(),
                        length,
                        nullptr,
                        nullptr);
    return sResult;
}

ui::EditorTextEncoding ToUiEncoding(editor::TextEncoding tValue)
{
    switch (tValue)
    {
    case editor::TextEncoding::Utf8:
        return ui::EditorTextEncoding::Utf8;
    case editor::TextEncoding::Utf8Bom:
        return ui::EditorTextEncoding::Utf8Bom;
    case editor::TextEncoding::Unknown8Bit:
        return ui::EditorTextEncoding::Legacy8Bit;
    case editor::TextEncoding::Gb2312:
        return ui::EditorTextEncoding::Gb2312;
    }
    return ui::EditorTextEncoding::Legacy8Bit;
}

editor::TextEncoding ToDocumentEncoding(const ui::EditorTextEncoding tValue)
{
    switch (tValue)
    {
    case ui::EditorTextEncoding::Utf8:
        return editor::TextEncoding::Utf8;
    case ui::EditorTextEncoding::Utf8Bom:
        return editor::TextEncoding::Utf8Bom;
    case ui::EditorTextEncoding::Legacy8Bit:
        return editor::TextEncoding::Unknown8Bit;
    case ui::EditorTextEncoding::Gb2312:
        return editor::TextEncoding::Gb2312;
    }
    return editor::TextEncoding::Utf8;
}

editor::EditorStatus CheckpointForSave(editor::RemoteDocument &tDocument, ui::EditorSaveRequest &tRequest)
{
    auto tStatus = tDocument.UpdateText(tRequest.content, ToDocumentEncoding(tRequest.encoding));
    if (!tStatus && tStatus.code == editor::EditorErrc::Unsupported)
    {
        // 保存编码无法表示新字符时，远端文件保持不变；最新编辑仍要写入恢复缓存。
        // 保存请求已经取消之前防抖的缓存任务，所以在此同步补记。
        if (auto tCached = tDocument.UpdateText(std::move(tRequest.content)); !tCached)
        {
            return tCached;
        }
    }
    return tStatus;
}

ui::EditorEolStyle ToUiEol(editor::EolStyle tValue)
{
    switch (tValue)
    {
    case editor::EolStyle::None:
        return ui::EditorEolStyle::None;
    case editor::EolStyle::Lf:
        return ui::EditorEolStyle::Lf;
    case editor::EolStyle::CrLf:
        return ui::EditorEolStyle::CrLf;
    case editor::EolStyle::Cr:
        return ui::EditorEolStyle::Cr;
    case editor::EolStyle::Mixed:
        return ui::EditorEolStyle::Mixed;
    }
    return ui::EditorEolStyle::None;
}

ui::EditorDocumentKind ToUiKind(editor::DocumentMode tValue)
{
    switch (tValue)
    {
    case editor::DocumentMode::Editable:
        return ui::EditorDocumentKind::Text;
    case editor::DocumentMode::ReadOnlyLarge:
        return ui::EditorDocumentKind::ReadOnlyLarge;
    case editor::DocumentMode::ReadOnlyBinary:
        return ui::EditorDocumentKind::Binary;
    }
    return ui::EditorDocumentKind::Text;
}

std::wstring DocumentTitle(const transfer::FileUri &tUri)
{
    auto tTitle = Utf8ToWide(tUri.filename());
    return tTitle.empty() ? L"(remote file)" : std::move(tTitle);
}

std::wstring OperationMessage(std::wstring_view sOperation, std::wstring_view sMessage)
{
    std::wstring sResult(sOperation);
    if (!sResult.empty())
    {
        sResult.append(L"\r\n\r\n");
    }
    sResult.append(sMessage);
    return sResult;
}

std::vector<std::byte> ReadBinaryProbe(transfer::IFileEndpoint &tEndpoint, const transfer::FileUri &tUri)
{
    auto tInput = tEndpoint.open_read(tUri);
    std::vector<std::byte> arBytes;
    arBytes.reserve(editor::RemoteEditorService::kBinaryProbeBytes);
    std::vector<std::byte> arChunk(16 * 1024);
    while (arBytes.size() < editor::RemoteEditorService::kBinaryProbeBytes)
    {
        const auto tRemaining = editor::RemoteEditorService::kBinaryProbeBytes - arBytes.size();
        const auto tRead = tInput->read(std::span<std::byte>(arChunk).first((std::min)(tRemaining, arChunk.size())));
        if (tRead == 0)
        {
            break;
        }
        if (tRead > arChunk.size() || tRead > tRemaining)
        {
            throw std::runtime_error("Endpoint returned an invalid binary probe length");
        }
        arBytes.insert(arBytes.end(), arChunk.begin(), arChunk.begin() + static_cast<std::ptrdiff_t>(tRead));
    }
    return arBytes;
}

} // namespace

struct EditorController::Impl
{
    struct TDocumentState
    {
        ui::EditorDocumentId m_tId{};
        transfer::FileUri m_tUri;
        std::string m_sLane;
        std::shared_ptr<transfer::IFileEndpoint> m_pEndpoint;
        std::unique_ptr<editor::RemoteDocument> m_pDocument;
        std::optional<editor::ConflictSnapshot> m_tConflict;
        // 仅 UI 线程访问，覆盖操作入队前可检查另存为目标是否已被打开。
        std::optional<transfer::FileUri> m_tUiSaveAsTarget;
        std::mutex mutex;
        std::atomic<std::uint64_t> m_nEditGeneration{};
        std::atomic<bool> m_bUiDirty{};
        std::atomic<bool> m_bClosing{};
        std::atomic_bool m_bReopenBackendClosed{};
        std::uint64_t m_nUiOperationSerial{}; // UI线程：与正文edit_generation独立的busy所有权。
        std::uint64_t m_nUiSaveSerial{};
        std::uint64_t m_nUiCloseSerial{};
        bool m_bUiLocationRepairPending{};
    };

    struct TOpenPayload
    {
        std::shared_ptr<TDocumentState> state;
        ui::EditorDocumentDescriptor m_tDescriptor;
        std::vector<std::byte> m_arBinaryProbe;
    };

    struct TPendingClose
    {
        std::shared_ptr<TDocumentState> state;
        std::optional<ui::EditorSaveRequest> m_tSnapshot;
        std::atomic_bool m_bCompleted{}; // 退出重试与UI回执可能并行观察确认结果。
        CloseDecision m_tDecision{CloseDecision::KeepDraft};
        std::atomic_bool m_bSaved{};
        std::atomic_bool m_bSaveConflict{};
    };

    struct TUiFailureReceipt : std::enable_shared_from_this<TUiFailureReceipt>
    {
        std::function<void()> m_tRecover; // UI接受任务前分配；失败后无需再构造完成闭包。
        std::shared_ptr<TUiFailureReceipt> m_pNext;
        std::atomic_bool m_bFinished{};
        std::atomic_bool m_tFailed{};
    };
    inline static thread_local Impl *pDeliveryOwner{};
    inline static thread_local TUiFailureReceipt *pDeliveryReceipt{};

    ui::EditorPage &m_tPage;
    editor::RemoteEditorService m_tService;
    EndpointResolver m_tEndpointResolver;
    FileActivationResolver m_tFileActivationResolver;
    SaveAsTargetResolver m_tSaveAsTargetResolver;
    CloseConfirmation m_tCloseConfirmation;
    DirectoryActivationCallback m_tDirectoryActivation;
    ConflictDiffCallback m_tConflictDiff;
    ErrorCallback m_tErrorCallback;

    DWORD m_nUiThreadId{GetCurrentThreadId()};
    HWND m_hDispatchWindow{};
    std::unique_ptr<EditorWorkScheduler> m_pScheduler;

    std::mutex m_tCompletionMutex;
    std::list<std::function<void()>> m_arCompletions;
    std::shared_ptr<TUiFailureReceipt> m_pFailureReceipts;
    std::atomic<bool> m_bStopping{};
    std::atomic<bool> m_bUiRetryScheduled{};
#ifdef SLINK_EDITOR_TESTS
    std::atomic<unsigned> m_nRejectedUiPosts{};
    std::atomic<unsigned> m_nRejectedUiCompletionBuilds{};
    std::atomic<unsigned> m_nRejectedUiCompletionNodes{};
    unsigned m_nRejectedTaskCaptures{}; // 仅UI测试线程；模拟闭包复制快照时的bad_alloc。
    unsigned m_nRejectedTeardownSnapshots{};
    unsigned m_nRejectedShutdownUiUpdate{}; // 仅测试：第N个退出UI更新后模拟bad_alloc。
    std::function<bool()> m_bReopenConfirmation;
#endif

    // Accessed on the UI thread only.
    ui::EditorDocumentId m_tNextDocumentId{1};
    std::unordered_map<ui::EditorDocumentId, std::shared_ptr<TDocumentState>> m_arDocuments;
    std::unordered_map<std::string, ui::EditorDocumentId> m_arUriIndex;
    std::unordered_set<std::string> m_arReopeningUris;
    std::unordered_map<std::string, ui::EditorDocumentId> m_arReservedSaveTargets;
    std::vector<std::shared_ptr<TPendingClose>> m_arPendingCloses;
    bool m_bPreparingShutdown{}; // UI 线程退出屏障，不能与普通编辑并行提交。

    Impl(ui::EditorPage &tEditorPage, const storage::AppPaths &tPaths, EndpointResolver tResolver)
        : m_tPage(tEditorPage), m_tService(tPaths), m_tEndpointResolver(std::move(tResolver))
    {
        if (!m_tEndpointResolver)
        {
            throw std::invalid_argument("EditorController requires an endpoint resolver");
        }
        if (m_tPage.hwnd() == nullptr || GetWindowThreadProcessId(m_tPage.hwnd(), nullptr) != m_nUiThreadId)
        {
            throw std::invalid_argument("EditorController must be created after EditorPage on its UI thread");
        }
        if (!tPaths.ContainsInternalPath(tPaths.editor_cache_dir()) ||
            !std::filesystem::is_directory(tPaths.editor_cache_dir()))
        {
            throw std::invalid_argument("Editor cache directory is not a valid AppPaths directory");
        }

        RegisterDispatchClass();
        m_hDispatchWindow = CreateWindowExW(
            0, chKDispatchClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), this);
        if (m_hDispatchWindow == nullptr)
        {
            throw std::runtime_error("Cannot create the editor UI dispatch window");
        }

        try
        {
            m_pScheduler = std::make_unique<EditorWorkScheduler>(
                4,
                [this](std::exception_ptr tFailure)
                {
                    try
                    {
                        std::rethrow_exception(tFailure);
                    }
                    catch (const std::exception &tError)
                    {
                        ReportErrorAsync(L"编辑器后台任务", tError.what());
                    }
                    catch (...)
                    {
                        ReportErrorAsync(L"编辑器后台任务", "Unknown background error");
                    }
                },
                kWorkerIdleTimeout);
            BindPageCallbacks();
        }
        catch (...)
        {
            UnbindPageCallbacks();
            DestroyWindow(m_hDispatchWindow);
            m_hDispatchWindow = nullptr;
            throw;
        }
    }

    ~Impl()
    {
        m_bStopping.store(true, std::memory_order_release);
        UnbindPageCallbacks();
        // 正常退出已由PrepareForShutdown完成可失败快照。异常/直接析构先停止生产者，
        // 再逐文档最佳努力保存；不复制pending集合或同时物化所有未保存正文。
        m_pScheduler->Stop();
        for (const auto &tItem : m_arPendingCloses)
        {
            try
            {
                (void)CompleteClose(*tItem);
            }
            catch (...)
            {
                core::LogWarn(L"SLink: pending editor close could not finish; existing draft retained.\n");
            }
        }
        for (const auto &[id, state] : m_arDocuments)
        {
            if (state->m_bClosing.load(std::memory_order_acquire))
            {
                continue; // pending_closes 已持有这份快照，不能在关闭后重复 UpdateText。
            }
            try
            {
                TPendingClose tItem;
                tItem.state = state;
#ifdef SLINK_EDITOR_TESTS
                if (m_nRejectedTeardownSnapshots && state->m_bUiDirty.load())
                {
                    --m_nRejectedTeardownSnapshots;
                    throw std::bad_alloc();
                }
#endif
                if (state->m_bUiDirty.load(std::memory_order_acquire))
                {
                    tItem.m_tSnapshot = m_tPage.DocumentSnapshot(id);
                }
                if (!state->m_bUiDirty.load(std::memory_order_acquire) || tItem.m_tSnapshot)
                {
                    (void)CompleteClose(tItem);
                }
            }
            catch (...)
            {
                // 不能因最后一次快照OOM触发noexcept析构terminate；既有草稿不删除。
                core::LogWarn(L"SLink: latest editor snapshot unavailable during teardown; "
                              L"existing draft retained.\n");
            }
        }
        m_arPendingCloses.clear();
        m_arDocuments.clear();
        m_arUriIndex.clear();

        std::shared_ptr<TUiFailureReceipt> pReceipts;
        // MSVC的空list也要分配sentinel；收尾不构造临时容器，闭包逐个移出后锁外释放。
        for (;;)
        {
            std::function<void()> tAbandoned;
            {
                std::scoped_lock tLock(m_tCompletionMutex);
                if (m_arCompletions.empty())
                {
                    break;
                }
                tAbandoned = std::move(m_arCompletions.front());
                m_arCompletions.pop_front();
            }
        }
        {
            std::scoped_lock tLock(m_tCompletionMutex);
            pReceipts = std::move(m_pFailureReceipts);
        }
        while (pReceipts)
        {
            auto tCurrent = std::move(pReceipts);
            pReceipts = std::move(tCurrent->m_pNext); // 锁外迭代释放，避免长链递归析构。
        }
        if (m_hDispatchWindow != nullptr)
        {
            DestroyWindow(m_hDispatchWindow);
            m_hDispatchWindow = nullptr;
        }
    }

    static LRESULT CALLBACK DispatchWindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        if (nMessage == WM_NCCREATE)
        {
            const auto *pCreate = reinterpret_cast<const CREATESTRUCTW *>(nLparam);
            auto *pSelf = static_cast<Impl *>(pCreate->lpCreateParams);
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
        }
        auto *pSelf = reinterpret_cast<Impl *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == nKDispatchMessage && pSelf != nullptr)
        {
            pSelf->DrainCompletions();
            return 0;
        }
        if (nMessage == WM_NCDESTROY)
        {
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    static void RegisterDispatchClass()
    {
        static std::once_flag tOnce;
        static DWORD nRegistrationError{};
        std::call_once(tOnce,
                       []
                       {
                           WNDCLASSEXW tType{};
                           tType.cbSize = sizeof(tType);
                           tType.lpfnWndProc = &DispatchWindowProc;
                           tType.hInstance = GetModuleHandleW(nullptr);
                           tType.lpszClassName = chKDispatchClass;
                           if (RegisterClassExW(&tType) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
                           {
                               nRegistrationError = GetLastError();
                           }
                       });
        if (nRegistrationError != ERROR_SUCCESS)
        {
            throw std::runtime_error("Cannot register the editor UI dispatch window");
        }
    }

    void BindPageCallbacks()
    {
        m_tPage.SetFileActivationCallback(
            [this](ui::EditorFileActivation tActivation)
            {
                OnFileActivated(std::move(tActivation));
            });
        m_tPage.SetSaveRequestedCallback(
            [this](ui::EditorSaveRequest tRequest)
            {
                OnSave(std::move(tRequest));
            });
        m_tPage.SetEncodingChangedCallback(
            [this](ui::EditorSaveRequest tRequest)
            {
                OnEncodingChanged(std::move(tRequest));
            });
        m_tPage.SetOverwriteRequestedCallback(
            [this](ui::EditorSaveRequest tRequest)
            {
                OnOverwrite(std::move(tRequest));
            });
        m_tPage.SetSaveAsRequestedCallback(
            [this](ui::EditorSaveRequest tRequest)
            {
                OnSaveAs(std::move(tRequest));
            });
        m_tPage.SetDiffRequestedCallback(
            [this](ui::EditorDocumentId tId)
            {
                OnDiff(tId);
            });
        m_tPage.SetChangesRequestedCallback(
            [this](ui::EditorDocumentId tId)
            {
                OnChanges(tId);
            });
        m_tPage.SetCloseRequestedCallback(
            [this](ui::EditorDocumentId tId, bool bDirty)
            {
                OnClose(tId, bDirty);
            });
        m_tPage.SetDocumentChangedCallback(
            [this](ui::EditorDocumentId tId)
            {
                OnDocumentChanged(tId);
            });
    }

    void UnbindPageCallbacks()
    {
        m_tPage.SetFileActivationCallback({});
        m_tPage.SetSaveRequestedCallback({});
        m_tPage.SetEncodingChangedCallback({});
        m_tPage.SetOverwriteRequestedCallback({});
        m_tPage.SetSaveAsRequestedCallback({});
        m_tPage.SetDiffRequestedCallback({});
        m_tPage.SetChangesRequestedCallback({});
        m_tPage.SetCloseRequestedCallback({});
        m_tPage.SetDocumentChangedCallback({});
    }

    static std::string LaneFor(const transfer::FileUri &tUri)
    {
        return tUri.is_sftp() ? "sftp:" + tUri.authority() : "local";
    }

    template <typename Action, typename Recovery = std::nullptr_t>
    bool Enqueue(std::string_view sLane,
                 Action &&tAction,
                 std::chrono::milliseconds tDelay = {},
                 Recovery &&tRecovery = nullptr) noexcept
    {
        std::shared_ptr<TUiFailureReceipt> pReceipt;
        try
        {
            if constexpr (!std::is_same_v<std::remove_cvref_t<Recovery>, std::nullptr_t>)
            {
                pReceipt = std::make_shared<TUiFailureReceipt>();
                pReceipt->m_tRecover = std::forward<Recovery>(tRecovery);
                std::scoped_lock tLock(m_tCompletionMutex);
                pReceipt->m_pNext = std::move(m_pFailureReceipts);
                m_pFailureReceipts = pReceipt;
            }
            auto tWrapped = [this, pReceipt, tAction = std::forward<Action>(tAction)]() mutable
            {
                const auto tPreviousOwner = pDeliveryOwner;
                auto *pPreviousReceipt = pDeliveryReceipt;
                pDeliveryOwner = this;
                pDeliveryReceipt = pReceipt.get();
                try
                {
                    tAction();
                }
                catch (...)
                {
                    // 包括进入PostToUi之前的lambda捕获副本分配失败。
                    if (!pReceipt)
                    {
                        pDeliveryOwner = tPreviousOwner;
                        pDeliveryReceipt = pPreviousReceipt;
                        throw;
                    }
                    pReceipt->m_tFailed.store(true, std::memory_order_relaxed);
                }
                pDeliveryOwner = tPreviousOwner;
                pDeliveryReceipt = pPreviousReceipt;
                if (pReceipt)
                {
                    pReceipt->m_bFinished.store(true, std::memory_order_release);
                    NotifyCompletions();
                }
            };
            if (!m_bStopping.load(std::memory_order_acquire) &&
                m_pScheduler->Enqueue(std::string(sLane), std::move(tWrapped), tDelay))
            {
                return true;
            }
        }
        catch (...)
        {
        }
        if (pReceipt)
        {
            std::scoped_lock tLock(m_tCompletionMutex);
            for (auto *pItem = &m_pFailureReceipts; *pItem; pItem = &(*pItem)->m_pNext)
            {
                if (*pItem == pReceipt)
                {
                    *pItem = std::move(pReceipt->m_pNext);
                    break;
                }
            }
        }
        // 所有业务入口都必须处理 false，恢复 saving/closing/索引后才能再次操作。
        // 错误回调允许弹出模态窗口，因此回滚之前不在这里回调 UI。
        return false;
    }

    template <typename Action>
    bool EnqueueLatest(std::string_view sLane,
                       std::string_view sKey,
                       Action &&tAction,
                       std::chrono::milliseconds tDelay = {}) noexcept
    {
        try
        {
            return !m_bStopping.load(std::memory_order_acquire) &&
                   m_pScheduler->EnqueueLatest(
                       std::string(sLane), std::string(sKey), std::forward<Action>(tAction), tDelay);
        }
        catch (...)
        {
            return false;
        }
    }

    template <typename Factory, typename Recovery = std::nullptr_t>
    bool EnqueueBuilt(std::string_view sLane, Factory &&tFactory, Recovery &&tRecovery = nullptr) noexcept
    {
        try
        {
#ifdef SLINK_EDITOR_TESTS
            if (m_nRejectedTaskCaptures != 0)
            {
                --m_nRejectedTaskCaptures;
                throw std::bad_alloc();
            }
#endif
            // 必须在catch范围内创建闭包：捕获vector、URI或std::function本身也会分配。
            return Enqueue(sLane, std::forward<Factory>(tFactory)(), {}, std::forward<Recovery>(tRecovery));
        }
        catch (...)
        {
            return false;
        }
    }

    void ReportSubmissionFailure(std::wstring_view sOperation)
    {
        ReportError(sOperation, L"无法启动编辑器后台任务，操作未执行；内容已保留，请稍后重试。");
    }

    template <typename Action> void PostToUi(Action &&tAction)
    {
        if (m_bStopping.load(std::memory_order_acquire))
        {
            return;
        }
        try
        {
#ifdef SLINK_EDITOR_TESTS
            if (ConsumeFailure(m_nRejectedUiCompletionBuilds))
            {
                throw std::bad_alloc();
            }
#endif
            const auto tReceipt = pDeliveryOwner == this && pDeliveryReceipt ? pDeliveryReceipt->shared_from_this()
                                                                             : std::shared_ptr<TUiFailureReceipt>{};
            std::function<void()> tCompletion(
                [tReceipt, tAction = std::forward<Action>(tAction)]() mutable
                {
                    try
                    {
                        tAction();
                    }
                    catch (...)
                    {
                        if (!tReceipt)
                        {
                            throw;
                        }
                        tReceipt->m_tFailed.store(true, std::memory_order_relaxed);
                    }
                });
            {
                std::scoped_lock tLock(m_tCompletionMutex);
                if (m_bStopping.load(std::memory_order_relaxed))
                {
                    return;
                }
#ifdef SLINK_EDITOR_TESTS
                if (ConsumeFailure(m_nRejectedUiCompletionNodes))
                {
                    throw std::bad_alloc();
                }
#endif
                m_arCompletions.push_back(std::move(tCompletion));
            }
        }
        catch (...)
        {
            if (pDeliveryOwner != this || !pDeliveryReceipt)
            {
                throw;
            }
            pDeliveryReceipt->m_tFailed.store(true, std::memory_order_relaxed);
        }
        NotifyCompletions();
    }

#ifdef SLINK_EDITOR_TESTS
    static bool ConsumeFailure(std::atomic<unsigned> &nRemaining) noexcept
    {
        auto tValue = nRemaining.load(std::memory_order_relaxed);
        while (tValue)
        {
            if (nRemaining.compare_exchange_weak(tValue, tValue - 1, std::memory_order_relaxed))
            {
                return true;
            }
        }
        return false;
    }
#endif

    bool TryNotifyCompletions() noexcept
    {
#ifdef SLINK_EDITOR_TESTS
        auto tRemaining = m_nRejectedUiPosts.load(std::memory_order_relaxed);
        while (tRemaining != 0)
        {
            if (m_nRejectedUiPosts.compare_exchange_weak(tRemaining, tRemaining - 1, std::memory_order_relaxed))
            {
                return false;
            }
        }
#endif
        return PostMessageW(m_hDispatchWindow, nKDispatchMessage, 0, 0) != FALSE;
    }

    void NotifyCompletions() noexcept
    {
        if (m_bStopping.load(std::memory_order_acquire) || TryNotifyCompletions())
        {
            return;
        }
        // 通知失败不等于业务取消：保留结果，否则loading/saving/closing会永远悬挂。
        // 只借用既有调度器合并重试；成功或退出即停止，不创建新线程/空闲轮询。
        if (m_bUiRetryScheduled.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        try
        {
            const bool bAccepted = m_pScheduler->EnqueueLatest(
                "ui-wake",
                "ui-wake",
                [this]
                {
                    m_bUiRetryScheduled.store(false, std::memory_order_release);
                    if (m_bStopping.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    bool bPending{};
                    {
                        std::scoped_lock tLock(m_tCompletionMutex);
                        bPending = !m_arCompletions.empty();
                        for (auto tItem = m_pFailureReceipts; tItem && !bPending; tItem = tItem->m_pNext)
                        {
                            bPending = tItem->m_bFinished.load(std::memory_order_acquire);
                        }
                    }
                    if (bPending)
                    {
                        NotifyCompletions();
                    }
                },
                std::chrono::milliseconds(20));
            if (!bAccepted)
            {
                m_bUiRetryScheduled.store(false, std::memory_order_release);
            }
        }
        catch (...)
        {
            m_bUiRetryScheduled.store(false, std::memory_order_release);
            // 低内存时仍不丢结果；后续任何新完成通知都能排空同一队列，且错误汇报
            // 不递归调用PostToUi，避免调度器错误回调再次自旋。
            core::LogWarn(L"SLink: editor completion notification retry unavailable.\n");
        }
    }

    void DrainCompletions()
    {
        std::size_t nReadyCount{};
        std::shared_ptr<TUiFailureReceipt> pFinished;
        {
            std::scoped_lock tLock(m_tCompletionMutex);
            nReadyCount = m_arCompletions.size();
            for (auto *pItem = &m_pFailureReceipts; *pItem;)
            {
                if ((*pItem)->m_bFinished.load(std::memory_order_acquire))
                {
                    auto tCurrent = std::move(*pItem);
                    *pItem = std::move(tCurrent->m_pNext);
                    tCurrent->m_pNext = std::move(pFinished);
                    pFinished = std::move(tCurrent);
                }
                else
                {
                    pItem = &(*pItem)->m_pNext;
                }
            }
        }
        for (std::size_t nIndex = 0; nIndex < nReadyCount; ++nIndex)
        {
            std::function<void()> tCompletion;
            {
                std::scoped_lock tLock(m_tCompletionMutex);
                if (m_arCompletions.empty())
                {
                    break;
                }
                tCompletion = std::move(m_arCompletions.front());
                m_arCompletions.pop_front();
            }
            try
            {
                tCompletion();
            }
            catch (const std::exception &tError)
            {
                try
                {
                    ReportError(L"编辑器界面", Utf8ToWide(tError.what()));
                }
                catch (...)
                {
                }
            }
            catch (...)
            {
                try
                {
                    ReportError(L"编辑器界面", L"发生未知错误。");
                }
                catch (...)
                {
                }
            }
        }
        while (pFinished)
        {
            auto tCurrent = std::move(pFinished);
            pFinished = std::move(tCurrent->m_pNext);
            if (!tCurrent->m_tFailed.load(std::memory_order_relaxed))
            {
                continue;
            }
            try
            {
                tCurrent->m_tRecover();
            }
            catch (...)
            {
                core::LogWarn(L"SLink: editor operation recovery message was unavailable.\n");
            }
        }
    }

    auto RecoverDocumentOperation(const std::shared_ptr<TDocumentState> &pState,
                                  bool bTakeSaving = true,
                                  bool bTakeClosing = false)
    {
        const auto tSerial = ++pState->m_nUiOperationSerial;
        if (bTakeSaving)
        {
            pState->m_nUiSaveSerial = tSerial;
        }
        if (bTakeClosing)
        {
            pState->m_nUiCloseSerial = tSerial;
        }
        return [this, pState, tSerial, bTakeSaving, bTakeClosing]
        {
            if (!IsCurrent(pState))
            {
                return;
            }
            const bool bOwnSave = bTakeSaving && pState->m_nUiSaveSerial == tSerial;
            const bool bOwnClose = bTakeClosing && pState->m_nUiCloseSerial == tSerial;
            if (!bOwnSave && !bOwnClose)
            {
                return;
            }
            if (bOwnClose)
            {
                pState->m_bClosing.store(false, std::memory_order_release);
                try
                {
                    m_tPage.SetDocumentClosing(pState->m_tId, false);
                }
                catch (...)
                {
                }
            }
            // SaveAs可能已提交远端，但UI结果尚未物化。先修复已确认的URI归属，不能让
            // 下次“保存”在旧标签身份下继续向另一个后端文件写入。
            bool bLocationRepaired = true;
            if (bOwnSave)
            {
                pState->m_bUiLocationRepairPending = true;
                if (!pState->m_bClosing.load() && !m_bPreparingShutdown)
                {
                    bLocationRepaired = RepairConfirmedLocation(pState);
                }
                try
                {
                    m_tPage.SetDocumentSaving(pState->m_tId, false);
                }
                catch (...)
                {
                }
                ReleaseSaveTarget(pState);
            }
            pState->m_bUiDirty.store(m_tPage.DocumentDirty(pState->m_tId), std::memory_order_release);
            if (m_bPreparingShutdown || pState->m_bClosing.load())
            {
                return; // 退出/后来的关闭拥有readonly，不用旧保存回执撤销它。
            }
            ReportError(L"编辑器操作未能完成回执",
                        bLocationRepaired ? L"内容已保留，请检查远端结果后重试。"
                                          : L"内容已保留；文件身份暂未恢复，请稍后重新保存。");
        };
    }

    bool RepairConfirmedLocation(const std::shared_ptr<TDocumentState> &pState) noexcept
    try
    {
        if (!pState->m_pDocument)
        {
            return false;
        }
        // 调用时对应操作已完成且仍持有busy串号，不能有另一个SaveAs/Close写URI。
        // 检查点只更新正文，不改URI；这里不为慢缓存IO获取state->mutex而阻塞UI。
        auto tUri = pState->m_pDocument->uri();
        auto tKey = tUri.to_string();
        auto tTitle = DocumentTitle(tUri);
        auto tServer = tUri.is_sftp() ? tUri.authority() : std::string{};
        auto tPath = Utf8ToWide(tUri.path());
        m_arUriIndex.insert_or_assign(tKey, pState->m_tId);
        std::erase_if(m_arUriIndex,
                      [&](const auto &tEntry)
                      {
                          return tEntry.second == pState->m_tId && tEntry.first != tKey;
                      });
        pState->m_tUri = std::move(tUri);
        m_tPage.SetDocumentLocation(pState->m_tId, std::move(tTitle), std::move(tServer), std::move(tPath));
        pState->m_bUiLocationRepairPending = false;
        return true;
    }
    catch (...)
    {
        return false;
    }

    auto RecoverCloseOperation(const std::shared_ptr<TPendingClose> &pPending)
    {
        // 关闭在同lane的旧保存之后执行，因此一旦被接受，也接管其最终saving收尾；
        // 拒收入队时OnClose回滚两个串号，仍由旧保存的receipt负责。
        const auto tRecover = RecoverDocumentOperation(pPending->state, true, true);
        const auto tSerial = pPending->state->m_nUiCloseSerial;
        return [this, pPending, tRecover, tSerial]
        {
            std::erase(m_arPendingCloses, pPending);
            const auto &tState = pPending->state;
            if (!IsCurrent(tState) || tState->m_nUiCloseSerial != tSerial)
            {
                return;
            }
            if (pPending->m_bCompleted)
            {
                std::erase_if(m_arUriIndex,
                              [&](const auto &tEntry)
                              {
                                  return tEntry.second == tState->m_tId;
                              });
                m_arDocuments.erase(tState->m_tId);
                m_tPage.CloseDocument(tState->m_tId);
                return;
            }
            tRecover();
        };
    }

    bool IsCurrent(const std::shared_ptr<TDocumentState> &pState) const
    {
        const auto tItem = m_arDocuments.find(pState->m_tId);
        return tItem != m_arDocuments.end() && tItem->second == pState;
    }

    void ReportError(std::wstring_view sOperation, std::wstring_view sMessage)
    {
        if (m_tErrorCallback)
        {
            m_tErrorCallback(sOperation, sMessage);
            return;
        }
        const auto tText = OperationMessage(sOperation, sMessage);
        ::SLink::ui::ShowMessageDialog(m_tPage.hwnd(), tText.c_str(), L"SLink", MB_OK | MB_ICONERROR);
    }

    void ReportErrorAsync(std::wstring sOperation, std::string sMessage)
    {
        PostToUi(
            [this, tOperation = std::move(sOperation), tMessage = std::move(sMessage)]
            {
                ReportError(tOperation, Utf8ToWide(tMessage));
            });
    }

    std::shared_ptr<transfer::IFileEndpoint> ResolveEndpoint(const transfer::FileUri &tUri)
    {
        auto tEndpoint = m_tEndpointResolver(tUri);
        if (!tEndpoint || !tEndpoint->accepts(tUri) || !tEndpoint->available())
        {
            throw std::runtime_error("No connected file endpoint accepts the requested URI");
        }
        return tEndpoint;
    }

    ui::EditorDocumentDescriptor Describe(const std::shared_ptr<TDocumentState> &pState,
                                          const editor::RemoteDocument &tDocument,
                                          bool bDirty = false) const
    {
        ui::EditorDocumentDescriptor tResult;
        const auto &tDocumentUri = tDocument.uri();
        tResult.id = pState->m_tId;
        tResult.title = DocumentTitle(tDocumentUri);
        tResult.server_id = tDocumentUri.is_sftp() ? tDocumentUri.authority() : "local://host";
        tResult.remote_path = Utf8ToWide(tDocumentUri.path());
        tResult.shared_content = tDocument.SharedText();
        const std::weak_ptr<TDocumentState> pWeak = pState;
        tResult.reload_content = [pWeak]
        {
            const auto tCurrent = pWeak.lock();
            if (!tCurrent || tCurrent->m_bClosing.load())
            {
                throw std::runtime_error("Editor document has been closed");
            }
            // UI只读本地冷快照；不能等待持有文档锁的后台网络/关闭任务。
            std::unique_lock tLock(tCurrent->mutex, std::try_to_lock);
            if (!tLock.owns_lock())
            {
                throw std::runtime_error("Editor snapshot is busy; retry shortly");
            }
            if (!tCurrent->m_pDocument || tCurrent->m_bClosing.load())
            {
                throw std::runtime_error("Editor document is unavailable");
            }
            return tCurrent->m_pDocument->SharedText();
        };
        tResult.release_clean_content = [pWeak]
        {
            const auto tCurrent = pWeak.lock();
            if (!tCurrent || tCurrent->m_bUiDirty.load() || tCurrent->m_bClosing.load())
            {
                return false;
            }
            std::unique_lock tLock(tCurrent->mutex, std::try_to_lock);
            return tLock.owns_lock() && tCurrent->m_pDocument && tCurrent->m_pDocument->ReleaseCleanText();
        };
        tResult.encoding = ToUiEncoding(tDocument.encoding());
        tResult.eol = ToUiEol(tDocument.eol());
        tResult.kind = ToUiKind(tDocument.mode());
        tResult.read_only = tDocument.mode() != editor::DocumentMode::Editable;
        tResult.dirty = bDirty;
        return tResult;
    }

    void Open(transfer::FileUri tUri, bool bReopenExisting = false)
    {
        if (GetCurrentThreadId() != m_nUiThreadId)
        {
            PostToUi(
                [this, tUri = std::move(tUri), bReopenExisting]() mutable
                {
                    Open(std::move(tUri), bReopenExisting);
                });
            return;
        }
        if (m_bPreparingShutdown)
        {
            return;
        }
        const auto tKey = tUri.to_string();
        if (m_arReopeningUris.contains(tKey))
        {
            return;
        }
        if (const auto tFound = m_arUriIndex.find(tKey); tFound != m_arUriIndex.end())
        {
            const auto tId = tFound->second;
            // 尚在首次加载时不重复排队；已显示的文件再次从列表打开才重新读取。
            // 普通标签切换只读本地缓存；显式重新打开即使冷缓存坏了也允许重读源文件。
            // 原UI/文档身份保留到后续关闭与入队均成功，未保存内容仍走原确认流程。
            (void)m_tPage.ActivateDocument(tId);
            if (!bReopenExisting)
            {
                return;
            }
            const auto tState = m_arDocuments.find(tId);
            if (tState == m_arDocuments.end() || tState->second->m_bClosing.load(std::memory_order_acquire))
            {
                return;
            }
            if (m_tPage.DocumentSaving(tId))
            {
                ReportError(L"重新打开文件", L"文件正在保存，请等待保存结束后再重新打开。");
                return;
            }
            // 模态确认会继续分发后台恢复等UI消息；不能跨消息循环持有map迭代器。
            const auto tPrevious = tState->second;
            const auto tGeneration = tPrevious->m_nEditGeneration.load(std::memory_order_acquire);
            const bool bDiscardLocalChanges = tPrevious->m_bUiDirty.load(std::memory_order_acquire);
            const auto tConfirmReopen = [&]
            {
#ifdef SLINK_EDITOR_TESTS
                if (m_bReopenConfirmation)
                {
                    return m_bReopenConfirmation();
                }
#endif
                return ::SLink::ui::ShowMessageDialog(
                           m_tPage.hwnd(),
                           L"此文件有未保存的本地修改。重新读取远端文件会丢弃这些修改，"
                           L"且不会上传或覆盖远端文件。\r\n\r\n确定丢弃本地修改并重新打开吗？",
                           L"重新打开文件",
                           MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
            };
            if (bDiscardLocalChanges && !tConfirmReopen())
            {
                return;
            }
            const auto tCurrentIndex = m_arUriIndex.find(tKey);
            const auto tCurrentState = m_arDocuments.find(tId);
            if (m_bPreparingShutdown || m_arReopeningUris.contains(tKey) || tCurrentIndex == m_arUriIndex.end() ||
                tCurrentIndex->second != tId || tCurrentState == m_arDocuments.end() ||
                tCurrentState->second != tPrevious || tPrevious->m_bClosing.load(std::memory_order_acquire) ||
                m_tPage.DocumentSaving(tId) ||
                tPrevious->m_nEditGeneration.load(std::memory_order_acquire) != tGeneration)
            {
                return; // 确认期间已关闭/替换/重新编辑，旧确认不能再丢弃当前文档。
            }
            const auto tPreviousCloseSerial = tPrevious->m_nUiCloseSerial;
            CSubmissionRollback tRollback(
                [&]
                {
                    tPrevious->m_nUiCloseSerial = tPreviousCloseSerial;
                    m_arReopeningUris.erase(tKey);
                    tPrevious->m_bClosing.store(false, std::memory_order_release);
                    m_tPage.SetDocumentClosing(tId, false);
                });
            // 先分配集合节点，再冻结正文；任一后续捕获/入队失败都保留旧标签。
            m_arReopeningUris.insert(tKey);
            tPrevious->m_bClosing.store(true, std::memory_order_release);
            tPrevious->m_bReopenBackendClosed.store(false, std::memory_order_release);
            tPrevious->m_nEditGeneration.fetch_add(1, std::memory_order_acq_rel);
            m_tPage.SetDocumentClosing(tId, true);
            const auto tRecoverReopen = RecoverDocumentOperation(tPrevious, false, true);
            const auto tReopenSerial = tPrevious->m_nUiCloseSerial;
            if (!EnqueueBuilt(
                    tPrevious->m_sLane,
                    [&]
                    {
                        return [this, tPrevious, tUri = std::move(tUri), tKey, bDiscardLocalChanges]() mutable
                        {
                            editor::EditorStatus tClosed;
                            {
                                std::scoped_lock tLock(tPrevious->mutex);
                                if (tPrevious->m_pDocument)
                                {
                                    tClosed = bDiscardLocalChanges ? tPrevious->m_pDocument->DiscardChanges()
                                                                   : tPrevious->m_pDocument->Close();
                                }
                            }
                            tPrevious->m_bReopenBackendClosed.store(tClosed.ok(), std::memory_order_release);
                            PostToUi(
                                [this, tPrevious, tUri = std::move(tUri), tKey, tClosed]() mutable
                                {
                                    m_arReopeningUris.erase(tKey);
                                    if (!IsCurrent(tPrevious))
                                    {
                                        return;
                                    }
                                    if (!tClosed)
                                    {
                                        tPrevious->m_bClosing.store(false, std::memory_order_release);
                                        m_tPage.SetDocumentClosing(tPrevious->m_tId, false);
                                        ReportError(L"重新打开文件", Utf8ToWide(tClosed.message));
                                        return;
                                    }
                                    m_arUriIndex.erase(tKey);
                                    m_arDocuments.erase(tPrevious->m_tId);
                                    m_tPage.CloseDocument(tPrevious->m_tId);
                                    Open(std::move(tUri));
                                });
                        };
                    },
                    [this,
                     tPrevious,
                     tKey,
                     tUri = tPrevious->m_tUri,
                     tRecover = tRecoverReopen,
                     tReopenSerial]() mutable
                    {
                        m_arReopeningUris.erase(tKey);
                        if (!IsCurrent(tPrevious) || tPrevious->m_nUiCloseSerial != tReopenSerial)
                        {
                            return;
                        }
                        if (tPrevious->m_bReopenBackendClosed.load(std::memory_order_acquire))
                        {
                            m_arUriIndex.erase(tKey);
                            m_arDocuments.erase(tPrevious->m_tId);
                            m_tPage.CloseDocument(tPrevious->m_tId);
                            Open(std::move(tUri));
                        }
                        else
                        {
                            tRecover();
                        }
                    }))
            {
                tRollback.Run();
                ReportSubmissionFailure(L"重新打开文件");
            }
            else
            {
                tRollback.Commit();
            }
            return;
        }

        if (m_arReservedSaveTargets.contains(tKey))
        {
            ReportError(L"打开文件", L"此文件正在被另存为，请等待保存结束后再打开。");
            return;
        }

        auto tState = std::make_shared<TDocumentState>();
        tState->m_tId = m_tNextDocumentId++;
        tState->m_tUri = std::move(tUri);
        tState->m_sLane = LaneFor(tState->m_tUri);
        CSubmissionRollback tRollback(
            [&]
            {
                m_arUriIndex.erase(tKey);
                m_arDocuments.erase(tState->m_tId);
            });
        m_arDocuments.emplace(tState->m_tId, tState);
        m_arUriIndex.emplace(tKey, tState->m_tId);

        if (!Enqueue(
                tState->m_sLane,
                [this, tState]
                {
                    try
                    {
                        auto tEndpoint = ResolveEndpoint(tState->m_tUri);
                        auto tOpened = m_tService.Open(tEndpoint, tState->m_tUri);
                        if (!tOpened)
                        {
                            throw std::runtime_error(tOpened.status().message);
                        }

                        auto tPayload = std::make_shared<TOpenPayload>();
                        tPayload->state = tState;
                        {
                            std::scoped_lock tLock(tState->mutex);
                            tState->m_pEndpoint = std::move(tEndpoint);
                            tState->m_pDocument = std::move(tOpened).value();
                            tState->m_bUiDirty.store(tState->m_pDocument->dirty(), std::memory_order_release);
                            tPayload->m_tDescriptor =
                                Describe(tState, *tState->m_pDocument, tState->m_pDocument->dirty());
                            if (tState->m_pDocument->mode() == editor::DocumentMode::ReadOnlyBinary)
                            {
                                tPayload->m_arBinaryProbe = ReadBinaryProbe(*tState->m_pEndpoint, tState->m_tUri);
                            }
                        }
                        PostToUi(
                            [this, tPayload]
                            {
                                if (!IsCurrent(tPayload->state))
                                {
                                    return;
                                }
                                if (tPayload->m_tDescriptor.kind == ui::EditorDocumentKind::Binary)
                                {
                                    m_tPage.OpenBinaryDocument(std::move(tPayload->m_tDescriptor),
                                                               tPayload->m_arBinaryProbe);
                                }
                                else
                                {
                                    m_tPage.OpenDocument(std::move(tPayload->m_tDescriptor));
                                }
                            });
                    }
                    catch (const std::exception &tError)
                    {
                        const auto tMessage = std::string(tError.what());
                        PostToUi(
                            [this, tState, tMessage]
                            {
                                if (IsCurrent(tState))
                                {
                                    m_arUriIndex.erase(tState->m_tUri.to_string());
                                    m_arDocuments.erase(tState->m_tId);
                                }
                                ReportError(L"打开远程文件", Utf8ToWide(tMessage));
                            });
                    }
                },
                {},
                [this, tState, tKey]
                {
                    if (!IsCurrent(tState))
                    {
                        return;
                    }
                    m_arUriIndex.erase(tKey);
                    m_arDocuments.erase(tState->m_tId);
                    ReportError(L"打开文件回执失败", L"文件尚未打开，请稍后重新打开。");
                }))
        {
            tRollback.Run();
            ReportSubmissionFailure(L"打开文件");
        }
        else
        {
            tRollback.Commit();
        }
    }

    void RecoverUnsaved()
    {
        if (!Enqueue(
                "control",
                [this]
                {
                    auto tEntries = m_tService.RecoverableDocuments();
                    if (!tEntries)
                    {
                        ReportErrorAsync(L"恢复未保存文件", tEntries.status().message);
                        return;
                    }
                    for (const auto &tEntry : tEntries.value())
                    {
                        try
                        {
                            auto tEndpoint = m_tEndpointResolver(tEntry.uri);
                            // Recovery is attempted incrementally as file sessions
                            // become available. Cache entries for other, currently
                            // disconnected servers remain untouched and are not
                            // reported as errors.
                            if (!tEndpoint || !tEndpoint->accepts(tEntry.uri) || !tEndpoint->available())
                            {
                                continue;
                            }
                            auto tRecovered = m_tService.Recover(tEndpoint, tEntry);
                            if (!tRecovered)
                            {
                                throw std::runtime_error(tRecovered.status().message);
                            }
                            auto tDocument = std::shared_ptr<editor::RemoteDocument>(std::move(tRecovered).value());
                            auto tEndpointCopy = std::move(tEndpoint);
                            const auto tUri = tEntry.uri;
                            PostToUi(
                                [this, tDocument = std::move(tDocument), tEndpoint = std::move(tEndpointCopy), tUri]
                                {
                                    const auto tKey = tUri.to_string();
                                    if (const auto tFound = m_arUriIndex.find(tKey); tFound != m_arUriIndex.end())
                                    {
                                        m_tPage.ActivateDocument(tFound->second);
                                        return;
                                    }
                                    auto tState = std::make_shared<TDocumentState>();
                                    tState->m_tId = m_tNextDocumentId++;
                                    tState->m_tUri = tUri;
                                    tState->m_sLane = LaneFor(tState->m_tUri);
                                    tState->m_pEndpoint = tEndpoint;
                                    tState->m_pDocument =
                                        std::make_unique<editor::RemoteDocument>(std::move(*tDocument));
                                    tState->m_bUiDirty.store(true, std::memory_order_release);
                                    auto tDescriptor = Describe(tState, *tState->m_pDocument, true);
                                    m_arDocuments.emplace(tState->m_tId, tState);
                                    m_arUriIndex.emplace(tKey, tState->m_tId);
                                    m_tPage.OpenDocument(std::move(tDescriptor));
                                });
                        }
                        catch (const std::exception &tError)
                        {
                            ReportErrorAsync(L"恢复未保存文件", tError.what());
                        }
                    }
                }))
        {
            ReportSubmissionFailure(L"恢复未保存文件");
        }
    }

    // 重连仅替换连接端点，不重载文档内容；未保存文本与原始保存基线必须保留。
    void RebindEndpoint(std::string sServerId, std::shared_ptr<transfer::IFileEndpoint> pEndpoint)
    {
        if (GetCurrentThreadId() != m_nUiThreadId)
        {
            PostToUi(
                [this, tServerId = std::move(sServerId), tEndpoint = std::move(pEndpoint)]() mutable
                {
                    RebindEndpoint(std::move(tServerId), std::move(tEndpoint));
                });
            return;
        }
        if (sServerId.empty() || !pEndpoint)
        {
            return;
        }

        // 一个端点可能对应多个已打开标签。在 UI 线程拍快照，再按文档
        // 工作队列顺序替换，使重连前已排队的缓存更新不会与端点切换并发。
        std::vector<std::shared_ptr<TDocumentState>> arMatching;
        arMatching.reserve(m_arDocuments.size());
        for (const auto &[id, state] : m_arDocuments)
        {
            (void)id;
            if (state && state->m_tUri.is_sftp() && state->m_tUri.authority() == sServerId &&
                !state->m_bClosing.load(std::memory_order_acquire))
            {
                arMatching.push_back(state);
            }
        }
        for (const auto &tState : arMatching)
        {
            if (!Enqueue(tState->m_sLane,
                         [this, tState, pEndpoint]
                         {
                             editor::EditorStatus tStatus;
                             {
                                 std::scoped_lock tLock(tState->mutex);
                                 if (!tState->m_pDocument || tState->m_bClosing.load(std::memory_order_acquire))
                                 {
                                     return;
                                 }
                                 tStatus = tState->m_pDocument->RebindEndpoint(pEndpoint);
                                 if (tStatus)
                                 {
                                     tState->m_pEndpoint = pEndpoint;
                                 }
                             }
                             if (!tStatus)
                             {
                                 ReportErrorAsync(L"恢复远程编辑连接", tStatus.message);
                             }
                         }))
            {
                ReportSubmissionFailure(L"恢复远程编辑连接");
            }
        }
    }

    void OnFileActivated(ui::EditorFileActivation tActivation)
    {
        if (tActivation.entry.directory || tActivation.entry.local_shortcut)
        {
            if (m_tDirectoryActivation)
            {
                m_tDirectoryActivation(tActivation);
            }
            return;
        }
        try
        {
            std::optional<transfer::FileUri> tUri;
            if (m_tFileActivationResolver)
            {
                tUri = m_tFileActivationResolver(tActivation);
            }
            else
            {
                auto tDirectory = WideToUtf8(tActivation.directory);
                auto tName = WideToUtf8(tActivation.entry.name);
                tUri = transfer::FileUri::sftp(tActivation.server_id, tDirectory).joined(tName);
            }
            if (tUri)
            {
                Open(std::move(*tUri), true);
            }
        }
        catch (const std::exception &tError)
        {
            ReportError(L"打开远程文件", Utf8ToWide(tError.what()));
        }
    }

    void OnDocumentChanged(ui::EditorDocumentId tId)
    {
        const auto tFound = m_arDocuments.find(tId);
        if (tFound == m_arDocuments.end() || tFound->second->m_bClosing.load(std::memory_order_acquire) ||
            m_bPreparingShutdown)
        {
            return;
        }
        auto tState = tFound->second;
        tState->m_bUiDirty.store(m_tPage.DocumentDirty(tId), std::memory_order_release);
        const auto tGeneration = tState->m_nEditGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (!EnqueueLatest(
                tState->m_sLane,
                "checkpoint:" + std::to_string(tId),
                [this, tState, tId, tGeneration]
                {
                    if (tState->m_bClosing.load(std::memory_order_acquire) ||
                        tState->m_nEditGeneration.load(std::memory_order_acquire) != tGeneration)
                    {
                        return;
                    }
                    PostToUi(
                        [this, tState, tId, tGeneration]
                        {
                            if (tState->m_bClosing.load(std::memory_order_acquire) ||
                                tState->m_nEditGeneration.load(std::memory_order_acquire) != tGeneration)
                            {
                                return;
                            }
                            auto tText = m_tPage.DocumentText(tId);
                            if (!tText)
                            {
                                return;
                            }
                            if (!EnqueueLatest(tState->m_sLane,
                                               "checkpoint:" + std::to_string(tId),
                                               [this, tState, tGeneration, tText = std::move(*tText)]() mutable
                                               {
                                                   if (tState->m_bClosing.load(std::memory_order_acquire) ||
                                                       tState->m_nEditGeneration.load(std::memory_order_acquire) !=
                                                           tGeneration)
                                                   {
                                                       return;
                                                   }
                                                   editor::EditorStatus tStatus;
                                                   bool bDirty = true;
                                                   {
                                                       std::scoped_lock tLock(tState->mutex);
                                                       if (!tState->m_pDocument)
                                                       {
                                                           return;
                                                       }
                                                       tStatus = tState->m_pDocument->UpdateText(std::move(tText));
                                                       bDirty = tState->m_pDocument->dirty();
                                                   }
                                                   if (!tStatus)
                                                   {
                                                       ReportErrorAsync(L"保存编辑器恢复缓存", tStatus.message);
                                                   }
                                                   else
                                                   {
                                                       PostToUi(
                                                           [this, tState, tGeneration, bDirty]
                                                           {
                                                               if (!IsCurrent(tState) || tState->m_bClosing.load() ||
                                                                   tState->m_nEditGeneration.load() != tGeneration ||
                                                                   m_bPreparingShutdown)
                                                               {
                                                                   return;
                                                               }
                                                               tState->m_bUiDirty.store(bDirty);
                                                               if (m_tPage.DocumentDirty(tState->m_tId) != bDirty)
                                                               {
                                                                   m_tPage.SetDocumentDirty(tState->m_tId, bDirty);
                                                               }
                                                           });
                                                   }
                                               }))
                            {
                                ReportSubmissionFailure(L"保存编辑器恢复缓存");
                            }
                        });
                },
                tKCheckpointDelay))
        {
            ReportSubmissionFailure(L"保存编辑器恢复缓存");
        }
    }

    bool ReserveSaveTarget(const std::shared_ptr<TDocumentState> &pState, const transfer::FileUri &tTarget)
    {
        const auto tKey = tTarget.to_string();
        const auto tOpened = m_arUriIndex.find(tKey);
        const auto tReserved = m_arReservedSaveTargets.find(tKey);
        if ((tOpened != m_arUriIndex.end() && tOpened->second != pState->m_tId) ||
            (tReserved != m_arReservedSaveTargets.end() && tReserved->second != pState->m_tId) ||
            m_arReopeningUris.contains(tKey))
        {
            ReportError(L"另存为", L"目标文件已在其他标签打开或正在处理，请先关闭该文件或选择其他名称。");
            return false;
        }
        m_arReservedSaveTargets[tKey] = pState->m_tId;
        return true;
    }

    void ReleaseSaveTarget(const std::shared_ptr<TDocumentState> &pState)
    {
        std::erase_if(m_arReservedSaveTargets,
                      [&](const auto &tItem)
                      {
                          return tItem.second == pState->m_tId;
                      });
    }

    void FinishSave(const std::shared_ptr<TDocumentState> &pState,
                    std::uint64_t nGeneration,
                    const std::optional<ui::EditorDocumentDescriptor> &tLocation = std::nullopt)
    {
        if (tLocation)
        {
            m_tPage.SetDocumentLocation(pState->m_tId, tLocation->title, tLocation->server_id, tLocation->remote_path);
        }
        pState->m_tUiSaveAsTarget.reset();
        m_tPage.ClearDocumentConflict(pState->m_tId);
        // 网络往返期间可以继续输入。旧保存结果只能确认旧版本，绝不能覆盖
        // 当前正文、设置新保存点，或清掉新编辑的 dirty/恢复缓存。
        if (pState->m_nEditGeneration.load(std::memory_order_acquire) == nGeneration)
        {
            pState->m_bUiDirty.store(false, std::memory_order_release);
            m_tPage.MarkDocumentSaved(pState->m_tId);
        }
        else
        {
            m_tPage.SetDocumentSaving(pState->m_tId, false);
            OnDocumentChanged(pState->m_tId);
        }
    }

    void OnSave(ui::EditorSaveRequest tRequest)
    {
        const auto tFound = m_arDocuments.find(tRequest.id);
        if (tFound == m_arDocuments.end())
        {
            return;
        }
        auto tState = tFound->second;
        if (tState->m_bClosing.load(std::memory_order_acquire) || m_bPreparingShutdown ||
            m_tPage.DocumentSaving(tState->m_tId))
        {
            return;
        }
        if (tState->m_bUiLocationRepairPending && !RepairConfirmedLocation(tState))
        {
            ReportError(L"保存文件", L"文件身份尚未恢复，内容已保留，请稍后重试。");
            return;
        }
        const auto tPreviousSaveSerial = tState->m_nUiSaveSerial;
        CSubmissionRollback tRollback(
            [&]
            {
                tState->m_nUiSaveSerial = tPreviousSaveSerial;
                tState->m_bUiDirty.store(m_tPage.DocumentDirty(tState->m_tId), std::memory_order_release);
                m_tPage.SetDocumentSaving(tState->m_tId, false);
            });
        const auto tGeneration = tState->m_nEditGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        tState->m_bUiDirty.store(true, std::memory_order_release);
        m_tPage.SetDocumentSaving(tRequest.id, true);

        if (!Enqueue(
                tState->m_sLane,
                [this, tState, tGeneration, tRequest = std::move(tRequest)]() mutable
                {
                    editor::EditorStatus tUpdate;
                    std::optional<editor::SaveResult> tSaved;
                    editor::EditorStatus tFailure;
                    {
                        std::scoped_lock tLock(tState->mutex);
                        if (!tState->m_pDocument || tState->m_bClosing.load(std::memory_order_acquire))
                        {
                            return;
                        }
                        tUpdate = CheckpointForSave(*tState->m_pDocument, tRequest);
                        if (tUpdate)
                        {
                            auto tResult = tState->m_pDocument->Save();
                            if (tResult)
                            {
                                tSaved = std::move(tResult).value();
                                tState->m_tConflict = tSaved->conflict;
                            }
                            else
                            {
                                tFailure = tResult.status();
                            }
                        }
                    }

                    PostToUi(
                        [this,
                         tState,
                         tGeneration,
                         tUpdate = std::move(tUpdate),
                         tSaved = std::move(tSaved),
                         tFailure = std::move(tFailure)]
                        {
                            if (!IsCurrent(tState))
                            {
                                return;
                            }
                            if (!tUpdate)
                            {
                                m_tPage.SetDocumentSaving(tState->m_tId, false);
                                ReportError(L"保存远程文件", Utf8ToWide(tUpdate.message));
                                return;
                            }
                            if (!tSaved)
                            {
                                m_tPage.SetDocumentSaving(tState->m_tId, false);
                                ReportError(L"保存远程文件", Utf8ToWide(tFailure.message));
                                return;
                            }
                            if (tSaved->outcome == editor::SaveOutcome::Conflict)
                            {
                                tState->m_tUiSaveAsTarget.reset();
                                m_tPage.SetDocumentSaving(tState->m_tId, false);
                                m_tPage.SetDocumentConflict(tState->m_tId,
                                                            L"远端文件已变化；请选择查看差异、覆盖或另存为。");
                                return;
                            }
                            FinishSave(tState, tGeneration);
                        });
                },
                {},
                RecoverDocumentOperation(tState)))
        {
            tRollback.Run();
            ReportSubmissionFailure(L"保存文件");
        }
        else
        {
            tRollback.Commit();
        }
    }

    void OnEncodingChanged(ui::EditorSaveRequest tRequest)
    {
        const auto tFound = m_arDocuments.find(tRequest.id);
        if (tFound == m_arDocuments.end() || tFound->second->m_bClosing.load(std::memory_order_acquire) ||
            m_bPreparingShutdown)
        {
            return;
        }
        auto tState = tFound->second;
        const auto tGeneration = tState->m_nEditGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        tState->m_bUiDirty.store(true, std::memory_order_release);
        if (!Enqueue(tState->m_sLane,
                     [this, tState, tGeneration, tRequest = std::move(tRequest)]() mutable
                     {
                         editor::EditorStatus tStatus;
                         bool bDirty = true;
                         {
                             std::scoped_lock tLock(tState->mutex);
                             if (!tState->m_pDocument || tState->m_bClosing.load(std::memory_order_acquire))
                             {
                                 return;
                             }
                             tStatus = tState->m_pDocument->UpdateText(std::move(tRequest.content),
                                                                       ToDocumentEncoding(tRequest.encoding));
                             bDirty = tState->m_pDocument->dirty();
                         }
                         if (!tStatus)
                         {
                             ReportErrorAsync(L"切换文件编码", tStatus.message);
                         }
                         else
                         {
                             PostToUi(
                                 [this, tState, tGeneration, bDirty]
                                 {
                                     if (!IsCurrent(tState) || tState->m_bClosing.load() ||
                                         tState->m_nEditGeneration.load() != tGeneration || m_bPreparingShutdown)
                                     {
                                         return;
                                     }
                                     tState->m_bUiDirty.store(bDirty);
                                     m_tPage.SetDocumentDirty(tState->m_tId, bDirty);
                                 });
                         }
                     }))
        {
            ReportSubmissionFailure(L"切换文件编码");
        }
    }

    void OnOverwrite(ui::EditorSaveRequest tRequest)
    {
        const auto tFound = m_arDocuments.find(tRequest.id);
        if (tFound == m_arDocuments.end())
        {
            return;
        }
        auto tState = tFound->second;
        if (tState->m_bClosing.load(std::memory_order_acquire) || m_bPreparingShutdown ||
            m_tPage.DocumentSaving(tState->m_tId))
        {
            return;
        }
        auto tTarget = tState->m_tUiSaveAsTarget;
        auto tOldUri = tState->m_tUri;
        if (tTarget && !ReserveSaveTarget(tState, *tTarget))
        {
            return;
        }
        // 预检查和目标冲突提示可运行模态消息循环；只回滚本次真正取得的预留。
        const auto tPreviousSaveSerial = tState->m_nUiSaveSerial;
        CSubmissionRollback tRollback(
            [&]
            {
                tState->m_nUiSaveSerial = tPreviousSaveSerial;
                ReleaseSaveTarget(tState);
                tState->m_bUiDirty.store(m_tPage.DocumentDirty(tState->m_tId), std::memory_order_release);
                m_tPage.SetDocumentSaving(tState->m_tId, false);
            });
        const auto tGeneration = tState->m_nEditGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        tState->m_bUiDirty.store(true, std::memory_order_release);
        m_tPage.SetDocumentSaving(tRequest.id, true);
        if (!Enqueue(
                tState->m_sLane,
                [this,
                 tState,
                 tOldUri = std::move(tOldUri),
                 tTarget = std::move(tTarget),
                 tGeneration,
                 tRequest = std::move(tRequest)]() mutable
                {
                    editor::EditorStatus tUpdate;
                    std::optional<editor::SaveResult> tSaved;
                    editor::EditorStatus tFailure;
                    std::optional<ui::EditorDocumentDescriptor> tDescriptor;
                    transfer::FileUri tNewUri;
                    {
                        std::scoped_lock tLock(tState->mutex);
                        if (!tState->m_pDocument || tState->m_bClosing.load(std::memory_order_acquire))
                        {
                            PostToUi(
                                [this, tState]
                                {
                                    ReleaseSaveTarget(tState);
                                });
                            return;
                        }
                        tUpdate = CheckpointForSave(*tState->m_pDocument, tRequest);
                        if (tUpdate)
                        {
                            editor::EditorResult<editor::SaveResult> tResult =
                                tTarget ? tState->m_pDocument->SaveAs(*tTarget, true)
                                        : tState->m_pDocument->Save(editor::SaveMode::OverwriteRemote);
                            if (tResult)
                            {
                                tSaved = std::move(tResult).value();
                                tState->m_tConflict.reset();
                                tNewUri = tState->m_pDocument->uri();
                                tDescriptor = Describe(tState, *tState->m_pDocument, false);
                            }
                            else
                            {
                                tFailure = tResult.status();
                            }
                        }
                    }
                    PostToUi(
                        [this,
                         tState,
                         tOldUri,
                         tGeneration,
                         tNewUri = std::move(tNewUri),
                         tDescriptor = std::move(tDescriptor),
                         tUpdate = std::move(tUpdate),
                         tSaved = std::move(tSaved),
                         tFailure = std::move(tFailure)]() mutable
                        {
                            ReleaseSaveTarget(tState);
                            if (!IsCurrent(tState))
                            {
                                return;
                            }
                            if (!tUpdate || !tSaved)
                            {
                                m_tPage.SetDocumentSaving(tState->m_tId, false);
                                ReportError(L"覆盖远端文件", Utf8ToWide(!tUpdate ? tUpdate.message : tFailure.message));
                                return;
                            }
                            if (tNewUri != tOldUri)
                            {
                                m_arUriIndex.erase(tOldUri.to_string());
                                m_arUriIndex[tNewUri.to_string()] = tState->m_tId;
                                tState->m_tUri = tNewUri;
                            }
                            FinishSave(tState, tGeneration, tDescriptor);
                        });
                },
                {},
                RecoverDocumentOperation(tState)))
        {
            tRollback.Run();
            ReportSubmissionFailure(L"覆盖文件");
        }
        else
        {
            tRollback.Commit();
        }
    }

    void OnSaveAs(ui::EditorSaveRequest tRequest)
    {
        const auto tFound = m_arDocuments.find(tRequest.id);
        if (tFound == m_arDocuments.end())
        {
            return;
        }
        if (!m_tSaveAsTargetResolver)
        {
            ReportError(L"远程另存为", L"尚未配置远程目标路径选择器，本次未写入远端。");
            return;
        }
        auto tState = tFound->second;
        if (tState->m_bClosing.load(std::memory_order_acquire) || m_bPreparingShutdown ||
            m_tPage.DocumentSaving(tState->m_tId))
        {
            return;
        }
        auto tTarget = m_tSaveAsTargetResolver(tState->m_tUri);
        if (!tTarget)
        {
            return;
        }
        // 路径选择器可能泵消息并启动同文档的另一笔保存/关闭；外层尚未取得状态所有权，
        // 必须先重验，不能用外层的“回滚”撤销已经接受的内层操作。
        if (!IsCurrent(tState) || tState->m_bClosing.load(std::memory_order_acquire) || m_bPreparingShutdown ||
            m_tPage.DocumentSaving(tState->m_tId))
        {
            return;
        }
        auto tOldUri = tState->m_tUri;
        if (!ReserveSaveTarget(tState, *tTarget))
        {
            return;
        }
        const auto tPreviousSaveSerial = tState->m_nUiSaveSerial;
        CSubmissionRollback tRollback(
            [&]
            {
                tState->m_nUiSaveSerial = tPreviousSaveSerial;
                ReleaseSaveTarget(tState);
                tState->m_bUiDirty.store(m_tPage.DocumentDirty(tState->m_tId), std::memory_order_release);
                m_tPage.SetDocumentSaving(tState->m_tId, false);
            });
        const auto tGeneration = tState->m_nEditGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        tState->m_bUiDirty.store(true, std::memory_order_release);
        m_tPage.SetDocumentSaving(tRequest.id, true);
        if (!Enqueue(
                tState->m_sLane,
                [this,
                 tState,
                 tOldUri = std::move(tOldUri),
                 tGeneration,
                 tTarget = std::move(*tTarget),
                 tRequest = std::move(tRequest)]() mutable
                {
                    editor::EditorStatus tUpdate;
                    std::optional<editor::SaveResult> tSaved;
                    editor::EditorStatus tFailure;
                    std::optional<ui::EditorDocumentDescriptor> tDescriptor;
                    transfer::FileUri tNewUri;
                    {
                        std::scoped_lock tLock(tState->mutex);
                        if (!tState->m_pDocument || tState->m_bClosing.load(std::memory_order_acquire))
                        {
                            PostToUi(
                                [this, tState]
                                {
                                    ReleaseSaveTarget(tState);
                                });
                            return;
                        }
                        tUpdate = CheckpointForSave(*tState->m_pDocument, tRequest);
                        if (tUpdate)
                        {
                            auto tResult = tState->m_pDocument->SaveAs(tTarget, false);
                            if (tResult)
                            {
                                tSaved = std::move(tResult).value();
                                tState->m_tConflict = tSaved->conflict;
                                if (tSaved->outcome == editor::SaveOutcome::Saved)
                                {
                                    tNewUri = tState->m_pDocument->uri();
                                    tDescriptor = Describe(tState, *tState->m_pDocument, false);
                                }
                            }
                            else
                            {
                                tFailure = tResult.status();
                            }
                        }
                    }
                    PostToUi(
                        [this,
                         tState,
                         tOldUri,
                         tGeneration,
                         tSelectedTarget = tTarget,
                         tNewUri = std::move(tNewUri),
                         tUpdate = std::move(tUpdate),
                         tSaved = std::move(tSaved),
                         tFailure = std::move(tFailure),
                         tDescriptor = std::move(tDescriptor)]() mutable
                        {
                            ReleaseSaveTarget(tState);
                            if (!IsCurrent(tState))
                            {
                                return;
                            }
                            if (!tUpdate || !tSaved)
                            {
                                m_tPage.SetDocumentSaving(tState->m_tId, false);
                                ReportError(L"远程另存为", Utf8ToWide(!tUpdate ? tUpdate.message : tFailure.message));
                                return;
                            }
                            if (tSaved->outcome == editor::SaveOutcome::Conflict)
                            {
                                tState->m_tUiSaveAsTarget = tSelectedTarget;
                                m_tPage.SetDocumentSaving(tState->m_tId, false);
                                m_tPage.SetDocumentConflict(tState->m_tId,
                                                            L"另存为目标已存在；请选择其他名称，或确认覆盖后重试。");
                                return;
                            }
                            m_arUriIndex.erase(tOldUri.to_string());
                            m_arUriIndex[tNewUri.to_string()] = tState->m_tId;
                            tState->m_tUri = tNewUri;
                            FinishSave(tState, tGeneration, tDescriptor);
                        });
                },
                {},
                RecoverDocumentOperation(tState)))
        {
            tRollback.Run();
            ReportSubmissionFailure(L"另存为");
        }
        else
        {
            tRollback.Commit();
        }
    }

    static std::string ChangeReport(std::string original,
                                    editor::TextEncoding tOriginalEncoding,
                                    std::string current,
                                    editor::TextEncoding tCurrentEncoding)
    {
        const auto tUnicode = [](std::string &sText, editor::TextEncoding tEncoding)
        {
            if (tEncoding == editor::TextEncoding::Unknown8Bit)
            {
                if (auto tDecoded = editor::DecodeGb2312(sText))
                {
                    sText = std::move(*tDecoded);
                }
                else
                {
                    sText = WideToUtf8(Utf8ToWide(sText));
                }
            }
        };
        tUnicode(original, tOriginalEncoding);
        tUnicode(current, tCurrentEncoding);
        constexpr std::size_t nLimit = 2U * 1024U * 1024U;
        bool bTruncated = false;
        const auto lines = [&](std::string_view sText)
        {
            auto tSize = std::min(sText.size(), nLimit);
            while (tSize < sText.size() && tSize > 0 && (static_cast<unsigned char>(sText[tSize]) & 0xc0U) == 0x80U)
            {
                --tSize;
            }
            bTruncated |= tSize != sText.size();
            sText = sText.substr(0, tSize);
            std::vector<std::string_view> arResult;
            while (!sText.empty() && arResult.size() < 100000)
            {
                const auto tEnd = sText.find('\n');
                auto tLine = sText.substr(0, tEnd);
                if (!tLine.empty() && tLine.back() == '\r')
                {
                    tLine.remove_suffix(1);
                }
                arResult.push_back(tLine);
                if (tEnd == std::string_view::npos)
                {
                    sText = {};
                    break;
                }
                sText.remove_prefix(tEnd + 1);
            }
            bTruncated |= !sText.empty();
            return arResult;
        };
        const auto before = lines(original), after = lines(current);
        std::string sOutput = "原版本：上次打开/成功保存的内容\n当前版本：本次编辑快照（不会写入原文件）\n"
                              "- 原始行号 | 删除/修改前\n+ 当前行号 | 新增/修改后\n\n";
        const auto tEncodingName = [](editor::TextEncoding tEncoding)
        {
            return tEncoding == editor::TextEncoding::Utf8      ? "UTF-8"
                   : tEncoding == editor::TextEncoding::Utf8Bom ? "UTF-8 BOM"
                   : tEncoding == editor::TextEncoding::Gb2312  ? "GB2312"
                                                                : "原始 8 位";
        };
        sOutput +=
            std::string("编码：") + tEncodingName(tOriginalEncoding) + " → " + tEncodingName(tCurrentEncoding) + "\n\n";
        // 先剥离公共首尾；空白行被改成一个字符时，后续正文绝不能被当成差异。
        std::size_t prefix = 0, old_end = before.size(), new_end = after.size();
        while (prefix < old_end && prefix < new_end && before[prefix] == after[prefix])
        {
            ++prefix;
        }
        while (old_end > prefix && new_end > prefix && before[old_end - 1] == after[new_end - 1])
        {
            --old_end;
            --new_end;
        }
        const int old_count = static_cast<int>(old_end - prefix);
        const int new_count = static_cast<int>(new_end - prefix);
        std::vector<char> arEdits;
        // Myers 最短编辑路径不依赖“最近的空行”猜测。限制距离、比较次数和轨迹内存，
        // 大面积重写时明确退化为中间差异块，而不是让 UI 等待无界 LCS。
        constexpr int nMaximumDistance = 256;
        constexpr std::size_t nMaximumComparisons = 1000000;
        const int nDistanceLimit = std::min(nMaximumDistance, old_count + new_count);
        const int nOffset = nDistanceLimit + 1;
        std::vector<int> arFurthest(static_cast<std::size_t>(nDistanceLimit * 2 + 3), 0);
        std::vector<std::vector<int>> arTrace;
        std::size_t nComparisons = 0;
        int nDistance = -1;
        if (std::abs(old_count - new_count) <= nDistanceLimit)
        {
            for (int nD = 0; nD <= nDistanceLimit && nComparisons < nMaximumComparisons; ++nD)
            {
                arTrace.push_back(arFurthest);
                for (int nK = -nD; nK <= nD && nComparisons < nMaximumComparisons; nK += 2)
                {
                    ++nComparisons;
                    int nX = nK == -nD || (nK != nD && arFurthest[nOffset + nK - 1] < arFurthest[nOffset + nK + 1])
                                 ? arFurthest[nOffset + nK + 1]
                                 : arFurthest[nOffset + nK - 1] + 1;
                    int nY = nX - nK;
                    while (nX < old_count && nY < new_count && nComparisons < nMaximumComparisons)
                    {
                        ++nComparisons;
                        if (before[prefix + nX] != after[prefix + nY])
                        {
                            break;
                        }
                        ++nX;
                        ++nY;
                    }
                    arFurthest[nOffset + nK] = nX;
                    if (nX == old_count && nY == new_count)
                    {
                        nDistance = nD;
                        break;
                    }
                }
                if (nDistance >= 0)
                {
                    break;
                }
            }
        }
        if (nDistance >= 0)
        {
            int x = old_count, y = new_count;
            for (int nD = nDistance; nD >= 0; --nD)
            {
                const auto &tPrevious = arTrace[nD];
                const int nK = x - y;
                const int nPreviousK =
                    nK == -nD || (nK != nD && tPrevious[nOffset + nK - 1] < tPrevious[nOffset + nK + 1]) ? nK + 1
                                                                                                         : nK - 1;
                const int nPreviousX = tPrevious[nOffset + nPreviousK];
                const int nPreviousY = nPreviousX - nPreviousK;
                while (x > nPreviousX && y > nPreviousY)
                {
                    arEdits.push_back('=');
                    --x;
                    --y;
                }
                if (nD > 0)
                {
                    if (x == nPreviousX)
                    {
                        arEdits.push_back('+');
                        --y;
                    }
                    else
                    {
                        arEdits.push_back('-');
                        --x;
                    }
                }
            }
            std::reverse(arEdits.begin(), arEdits.end());
        }
        else
        {
            sOutput += "[变更较大，以下按连续差异块显示；相同首尾已省略]\n";
            arEdits.insert(arEdits.end(), old_count, '-');
            arEdits.insert(arEdits.end(), new_count, '+');
        }
        const auto tAppend = [&](char chSign, std::size_t nLine, std::string_view sValue)
        {
            if (sOutput.size() + sValue.size() + 32 > nLimit)
            {
                bTruncated = true;
                return false;
            }
            sOutput += chSign;
            sOutput += " " + std::to_string(nLine + 1) + " | ";
            sOutput += sValue;
            sOutput += '\n';
            return true;
        };
        const bool bChanged = old_count != 0 || new_count != 0;
        std::size_t i = prefix, j = prefix;
        bool bInHunk = false;
        for (const char chEdit : arEdits)
        {
            if (chEdit == '=')
            {
                ++i;
                ++j;
                bInHunk = false;
                continue;
            }
            if (!bInHunk)
            {
                sOutput += "@@ 原始行 " + std::to_string(i + 1) + " / 当前行 " + std::to_string(j + 1) + " @@\n";
                bInHunk = true;
            }
            if (chEdit == '-')
            {
                if (!tAppend('-', i, before[i]))
                {
                    break;
                }
                ++i;
            }
            else
            {
                if (!tAppend('+', j, after[j]))
                {
                    break;
                }
                ++j;
            }
        }
        if (!bChanged)
        {
            sOutput += original == current && tOriginalEncoding == tCurrentEncoding
                           ? "没有内容差异。\n"
                           : "文本行相同；编码或换行符有变化。\n";
        }
        if (bTruncated)
        {
            sOutput += "\n[差异视图已按大小/行数上限截断，原文件和编辑内容不受影响]\n";
        }
        return sOutput;
    }

    void OnChanges(ui::EditorDocumentId tId)
    {
        const auto tFound = m_arDocuments.find(tId);
        if (tFound == m_arDocuments.end() || tFound->second->m_bClosing.load() || m_bPreparingShutdown ||
            m_tPage.DocumentSaving(tId))
        {
            return;
        }
        auto tSnapshot = m_tPage.DocumentSnapshot(tId);
        if (!tSnapshot)
        {
            return;
        }
        auto tState = tFound->second;
        const auto tGeneration = tState->m_nEditGeneration.load(std::memory_order_acquire);
        if (!Enqueue(tState->m_sLane,
                     [this, tState, tGeneration, tSnapshot = std::move(*tSnapshot)]() mutable
                     {
                         auto tOriginal = editor::EditorResult<editor::OriginalDocumentText>::Failure(
                             editor::EditorStatus::Error(editor::EditorErrc::InvalidArgument, "Missing document"));
                         {
                             std::scoped_lock tLock(tState->mutex);
                             if (!tState->m_pDocument || tState->m_bClosing.load() ||
                                 tState->m_nEditGeneration.load() != tGeneration)
                             {
                                 return;
                             }
                             tOriginal = tState->m_pDocument->OriginalText();
                         }
                         if (!tOriginal)
                         {
                             ReportErrorAsync(L"查看改动",
                                              "此恢复草稿缺少原始快照，无法准确比较；现有内容保持不变。请勿把服"
                                              "务器当前内容当作原版本。");
                             return;
                         }
                         auto tReport = ChangeReport(std::move(tOriginal.value().text),
                                                     tOriginal.value().encoding,
                                                     std::move(tSnapshot.content),
                                                     ToDocumentEncoding(tSnapshot.encoding));
                         PostToUi(
                             [this, tState, tGeneration, tReport = std::move(tReport)]() mutable
                             {
                                 if (!IsCurrent(tState) || tState->m_bClosing.load() || m_bPreparingShutdown ||
                                     tState->m_nEditGeneration.load() != tGeneration ||
                                     m_tPage.DocumentSaving(tState->m_tId) ||
                                     m_tPage.active_document() != tState->m_tId)
                                 {
                                     return;
                                 }
                                 if (!m_tPage.ShowChangesView(L"改动 · " + m_tPage.DocumentDisplayName(tState->m_tId),
                                                              std::move(tReport)))
                                 {
                                     ReportError(L"查看改动", L"无法创建对比窗口，当前编辑内容保持不变。");
                                 }
                             });
                     }))
        {
            ReportSubmissionFailure(L"查看改动");
        }
    }

    void OnDiff(ui::EditorDocumentId tId)
    {
        const auto tFound = m_arDocuments.find(tId);
        if (tFound == m_arDocuments.end() || tFound->second->m_bClosing.load() || m_bPreparingShutdown ||
            m_tPage.DocumentSaving(tId))
        {
            return;
        }
        auto tState = tFound->second;
        const auto tGeneration = tState->m_nEditGeneration.load(std::memory_order_acquire);
        // 保存持有同一把文档锁并执行网络 I/O；UI 只排队，绝不等待该锁。
        if (!Enqueue(tState->m_sLane,
                     [this, tState, tGeneration]
                     {
                         std::optional<editor::ConflictSnapshot> tSnapshot;
                         {
                             std::scoped_lock tLock(tState->mutex);
                             if (!tState->m_pDocument || tState->m_bClosing.load() ||
                                 tState->m_nEditGeneration.load() != tGeneration)
                             {
                                 return;
                             }
                             tSnapshot = tState->m_tConflict;
                         }
                         if (!tSnapshot)
                         {
                             return;
                         }
                         PostToUi(
                             [this, tState, tGeneration, tSnapshot = std::move(*tSnapshot)]
                             {
                                 if (!IsCurrent(tState) || tState->m_bClosing.load() || m_bPreparingShutdown ||
                                     tState->m_nEditGeneration.load() != tGeneration ||
                                     m_tPage.DocumentSaving(tState->m_tId) ||
                                     m_tPage.active_document() != tState->m_tId)
                                 {
                                     return;
                                 }
                                 ShowConflictDiff(tState, tSnapshot);
                             });
                     }))
        {
            ReportSubmissionFailure(L"查看远端差异");
        }
    }

    void ShowConflictDiff(const std::shared_ptr<TDocumentState> &pState, const editor::ConflictSnapshot &tSnapshot)
    {
        if (m_tConflictDiff)
        {
            m_tConflictDiff(pState->m_tId, pState->m_tUri, tSnapshot);
            return;
        }
        std::wstring sMessage = L"已检测到远端版本变化。";
        if (tSnapshot.remote_missing)
        {
            sMessage = L"远端文件已被删除。";
        }
        else if (tSnapshot.remote_too_large)
        {
            sMessage = L"远端版本超过 20 MB，未载入差异内容。";
        }
        else if (tSnapshot.remote_is_binary)
        {
            sMessage = L"远端版本为二进制内容，不能进行文本差异比较。";
        }
        else
        {
            sMessage.append(L"\r\n本地字符数：");
            sMessage.append(std::to_wstring(tSnapshot.local_text.size()));
            sMessage.append(L"\r\n远端字符数：");
            sMessage.append(std::to_wstring(tSnapshot.remote_text.size()));
        }
        ::SLink::ui::ShowMessageDialog(m_tPage.hwnd(), sMessage.c_str(), L"远端差异", MB_OK | MB_ICONINFORMATION);
    }

    // 后台按用户决策分别处理丢弃、保存和保留草稿；保存冲突/失败不能强制关闭标签。
    // bClose=false 用于退出预检，只完成内容处理，待所有文档决策成功后统一关闭。
    static editor::EditorStatus CompleteClose(TPendingClose &tPending, bool bClose = true)
    try
    {
        std::scoped_lock tLock(tPending.state->mutex);
        if (tPending.m_bCompleted || !tPending.state->m_pDocument)
        {
            return editor::EditorStatus::Ok();
        }
        auto &tDocument = *tPending.state->m_pDocument;
        if (tPending.m_tDecision == CloseDecision::Discard)
        {
            auto tStatus = tDocument.DiscardChanges();
            tPending.m_bCompleted = tStatus.ok();
            return tStatus;
        }
        if (tPending.m_tSnapshot)
        {
            auto tStatus =
                tDocument.UpdateText(tPending.m_tSnapshot->content, ToDocumentEncoding(tPending.m_tSnapshot->encoding));
            // GB2312 无法表达新字符不应妨碍保留 Unicode 恢复副本。
            if (!tStatus && tStatus.code == editor::EditorErrc::Unsupported)
            {
                tStatus = tDocument.UpdateText(tPending.m_tSnapshot->content);
            }
            if (!tStatus)
            {
                return tStatus;
            }
        }
        if (tPending.m_tDecision == CloseDecision::Save)
        {
            auto tResult = tDocument.Save();
            if (!tResult)
            {
                return tResult.status();
            }
            tPending.state->m_tConflict = tResult.value().conflict;
            tPending.m_bSaveConflict = tResult.value().outcome == editor::SaveOutcome::Conflict;
            if (tPending.m_bSaveConflict)
            {
                return editor::EditorStatus::Error(editor::EditorErrc::InvalidArgument,
                                                   "Remote file changed; saving was cancelled");
            }
            tPending.m_bSaved = true;
        }
        if (!bClose)
        {
            return editor::EditorStatus::Ok();
        }
        auto tStatus = tDocument.Close();
        tPending.m_bCompleted = tStatus.ok();
        return tStatus;
    }
    catch (const std::exception &tError)
    {
        return editor::EditorStatus::Error(editor::EditorErrc::IoError, tError.what());
    }
    catch (...)
    {
        return editor::EditorStatus::Error(editor::EditorErrc::IoError, "Cannot preserve editor snapshot");
    }

    CloseDecision ChooseClose(ui::EditorDocumentId tId, const transfer::FileUri &tUri)
    {
        if (m_tCloseConfirmation)
        {
            return m_tCloseConfirmation(tUri);
        }
        const auto tChoice = ui::ShowUnsavedFileDialog(m_tPage.hwnd(), m_tPage.DocumentDisplayName(tId));
        return tChoice == ui::UnsavedFileChoice::Save        ? CloseDecision::Save
               : tChoice == ui::UnsavedFileChoice::Discard   ? CloseDecision::Discard
               : tChoice == ui::UnsavedFileChoice::KeepDraft ? CloseDecision::KeepDraft
                                                             : CloseDecision::Cancel;
    }

    void OnClose(ui::EditorDocumentId tId, bool bDirty)
    {
        const auto tFound = m_arDocuments.find(tId);
        if (tFound == m_arDocuments.end())
        {
            m_tPage.CloseDocument(tId);
            return;
        }
        auto tState = tFound->second;
        if (tState->m_bClosing.load(std::memory_order_acquire) || m_bPreparingShutdown)
        {
            return;
        }
        const auto tDecision = bDirty ? ChooseClose(tState->m_tId, tState->m_tUri) : CloseDecision::Discard;
        if (tDecision == CloseDecision::Cancel || !IsCurrent(tState) || tState->m_bClosing.load() ||
            m_bPreparingShutdown)
        {
            return;
        }

        auto tPending = std::make_shared<TPendingClose>();
        tPending->state = tState;
        tPending->m_tDecision = tDecision;
        if (bDirty && tDecision != CloseDecision::Discard)
        {
            tPending->m_tSnapshot = m_tPage.DocumentSnapshot(tId);
        }
        if (bDirty && tDecision != CloseDecision::Discard && !tPending->m_tSnapshot)
        {
            ReportError(L"保留未保存内容", L"无法读取正文快照，标签已保留。");
            return;
        }
        const bool bWasSaving = m_tPage.DocumentSaving(tId);
        const auto tPreviousSaveSerial = tState->m_nUiSaveSerial;
        const auto tPreviousCloseSerial = tState->m_nUiCloseSerial;
        CSubmissionRollback tRollback(
            [&]
            {
                tState->m_nUiSaveSerial = tPreviousSaveSerial;
                tState->m_nUiCloseSerial = tPreviousCloseSerial;
                std::erase(m_arPendingCloses, tPending);
                tState->m_bClosing.store(false, std::memory_order_release);
                try
                {
                    m_tPage.SetDocumentClosing(tId, false);
                }
                catch (...)
                {
                }
                // 用户仍可在保存中关闭；若本次关闭拒收，先前已接受的保存仍拥有saving。
                m_tPage.SetDocumentSaving(tId, bWasSaving);
            });
        m_arPendingCloses.push_back(tPending);
        tState->m_bClosing.store(true, std::memory_order_release);
        tState->m_nEditGeneration.fetch_add(1, std::memory_order_acq_rel);
        m_pScheduler->CancelLatest("checkpoint:" + std::to_string(tId));
        // 不先撤掉唯一的可见正文。临时只读保证提交快照与最终移除的是同一版本。
        m_tPage.SetDocumentClosing(tId, true);
        if (tDecision == CloseDecision::Save)
        {
            m_tPage.SetDocumentSaving(tId, true);
        }

        if (!EnqueueBuilt(
                tState->m_sLane,
                [&]
                {
                    return [this, tPending]
                    {
                        const auto tStatus = CompleteClose(*tPending);
                        PostToUi(
                            [this, tPending, tStatus]
                            {
                                std::erase(m_arPendingCloses, tPending);
                                const auto &tState = tPending->state;
                                if (!IsCurrent(tState))
                                {
                                    return;
                                }
                                if (tStatus)
                                {
                                    m_arUriIndex.erase(tState->m_tUri.to_string());
                                    m_arDocuments.erase(tState->m_tId);
                                    m_tPage.CloseDocument(tState->m_tId);
                                }
                                else
                                {
                                    tState->m_bClosing.store(false, std::memory_order_release);
                                    m_tPage.SetDocumentSaving(tState->m_tId, false);
                                    m_tPage.SetDocumentClosing(tState->m_tId, false);
                                    if (tPending->m_bSaveConflict)
                                    {
                                        m_tPage.SetDocumentConflict(
                                            tState->m_tId, L"远端文件已变化；关闭已取消，请查看差异、覆盖或另存为。");
                                    }
                                    else
                                    {
                                        ReportError(L"关闭文件失败，修改仍保留", Utf8ToWide(tStatus.message));
                                    }
                                }
                            });
                    };
                },
                RecoverCloseOperation(tPending)))
        {
            tRollback.Run();
            ReportSubmissionFailure(L"关闭文件");
        }
        else
        {
            tRollback.Commit();
        }
    }

    void PrepareForShutdown(std::function<void(bool)> bCompleted)
    {
        if (m_bPreparingShutdown)
        {
            bCompleted(false);
            return;
        }
        try
        {
            const auto tOnce = std::make_shared<std::atomic_bool>(false);
            auto tOriginal = bCompleted;
            bCompleted = [tOnce, tOriginal = std::move(tOriginal)](bool bAllowed)
            {
                if (!tOnce->exchange(true, std::memory_order_acq_rel))
                {
                    tOriginal(bAllowed);
                }
            };
        }
        catch (...)
        {
            bCompleted(false);
            return;
        }
        std::vector<std::shared_ptr<TPendingClose>> arSnapshots;
        CSubmissionRollback tRollback(
            [&]
            {
                m_bPreparingShutdown = false;
                for (const auto &tItem : arSnapshots)
                {
                    if (!IsCurrent(tItem->state))
                    {
                        continue;
                    }
                    try
                    {
                        m_tPage.SetDocumentClosing(tItem->state->m_tId, false);
                    }
                    catch (...)
                    {
                        // 每个文档都必须解冻；一个状态栏分配失败不能阻止剩余标签恢复。
                    }
                }
                bCompleted(false);
            });
        try
        {
            m_bPreparingShutdown = true;
            // 模态确认期间仍会消费异步完成消息，不能持有 unordered_map 的迭代器。
            std::vector<std::shared_ptr<TDocumentState>> arCandidates;
            for (const auto &[id, state] : m_arDocuments)
            {
                arCandidates.push_back(state);
            }
            std::sort(arCandidates.begin(),
                      arCandidates.end(),
                      [](const auto &tA, const auto &tB)
                      {
                          return tA->m_tId < tB->m_tId;
                      });
            for (const auto &tState : arCandidates)
            {
                if (!IsCurrent(tState) || tState->m_bClosing.load(std::memory_order_acquire))
                {
                    continue;
                }
                const auto tId = tState->m_tId;
                auto tItem = std::make_shared<TPendingClose>();
                tItem->state = tState;
                const bool bDirty = m_tPage.DocumentDirty(tId);
                tItem->m_tDecision = bDirty ? ChooseClose(tState->m_tId, tState->m_tUri) : CloseDecision::Discard;
                if (tItem->m_tDecision == CloseDecision::Cancel)
                {
                    tRollback.Run();
                    return;
                }
                if (bDirty && tItem->m_tDecision != CloseDecision::Discard)
                {
                    tItem->m_tSnapshot = m_tPage.DocumentSnapshot(tId);
                    if (!tItem->m_tSnapshot)
                    {
                        tRollback.Run();
                        ReportError(L"退出已取消", L"无法读取正文快照，窗口已保留。");
                        return;
                    }
                }
                arSnapshots.push_back(std::move(tItem));
            }
            // 所有选择确认后才冻结正文；取消任何一个确认都不提前删除其他文件草稿。
            for (const auto &tItem : arSnapshots)
            {
                tItem->state->m_nEditGeneration.fetch_add(1);
                tItem->state->m_nUiCloseSerial = ++tItem->state->m_nUiOperationSerial;
                m_pScheduler->CancelLatest("checkpoint:" + std::to_string(tItem->state->m_tId));
                m_tPage.SetDocumentClosing(tItem->state->m_tId, true);
            }
            // 先完成保存/保留草稿；这些操作失败时不执行其它文件的“放弃”。
            auto tClosingSnapshots = m_arPendingCloses;
            if (!EnqueueBuilt(
                    "control",
                    [&]
                    {
                        return [this, arSnapshots, tClosingSnapshots, bCompleted]
                        {
                            auto tStatus = editor::EditorStatus::Ok();
                            try
                            {
                                for (const auto &tItem : arSnapshots)
                                {
                                    if (tItem->m_tDecision == CloseDecision::Discard)
                                    {
                                        continue;
                                    }
                                    const auto tCurrent = CompleteClose(*tItem, false);
                                    if (!tCurrent && tStatus)
                                    {
                                        tStatus = tCurrent;
                                    }
                                }
                                // 单标签关闭失败的 UI 回调可能尚未消费，不能因此放行退出。
                                // 该标签仍有 readonly UI 快照；其缓存失败由下面的检查直接报告。
                                for (const auto &tItem : tClosingSnapshots)
                                {
                                    const auto tCurrent = CompleteClose(*tItem, false);
                                    if (!tCurrent && tStatus)
                                    {
                                        tStatus = tCurrent;
                                    }
                                }
                                if (tStatus)
                                {
                                    for (const auto &tItem : arSnapshots)
                                    {
                                        if (tItem->m_tDecision != CloseDecision::Discard)
                                        {
                                            continue;
                                        }
                                        const auto tCurrent = CompleteClose(*tItem);
                                        if (!tCurrent)
                                        {
                                            tStatus = tCurrent;
                                            break;
                                        }
                                    }
                                }
                            }
                            catch (const std::exception &tError)
                            {
                                tStatus = editor::EditorStatus::Error(editor::EditorErrc::IoError, tError.what());
                            }
                            PostToUi(
                                [this, arSnapshots, bCompleted, tStatus]
                                {
                                    CSubmissionRollback tCompletion(
                                        [&]
                                        {
                                            m_bPreparingShutdown = false;
                                            for (const auto &tItem : arSnapshots)
                                            {
                                                if (!IsCurrent(tItem->state))
                                                {
                                                    continue;
                                                }
                                                tItem->state->m_bClosing.store(false, std::memory_order_release);
                                                try
                                                {
                                                    m_tPage.SetDocumentClosing(tItem->state->m_tId, false);
                                                }
                                                catch (...)
                                                {
                                                }
                                            }
                                            bCompleted(false);
                                        });
                                    for (const auto &tItem : arSnapshots)
                                    {
                                        const auto &tState = tItem->state;
                                        if (tItem->m_bCompleted)
                                        {
                                            tState->m_bClosing.store(true);
                                            m_arUriIndex.erase(tState->m_tUri.to_string());
                                            m_arDocuments.erase(tState->m_tId);
                                            m_tPage.CloseDocument(tState->m_tId);
                                        }
                                        else
                                        {
                                            if (tItem->m_bSaved)
                                            {
                                                tState->m_bUiDirty.store(false);
                                                m_tPage.MarkDocumentSaved(tState->m_tId);
                                            }
                                            m_tPage.SetDocumentClosing(tState->m_tId, false);
                                            if (tItem->m_bSaveConflict)
                                            {
                                                m_tPage.SetDocumentConflict(tState->m_tId,
                                                                            L"远端文件已变化；退出已取消，请查"
                                                                            L"看差异、覆盖或另存为。");
                                            }
                                        }
#ifdef SLINK_EDITOR_TESTS
                                        if (m_nRejectedShutdownUiUpdate != 0 && --m_nRejectedShutdownUiUpdate == 0)
                                        {
                                            throw std::bad_alloc();
                                        }
#endif
                                    }
                                    if (!tStatus)
                                    {
                                        ReportError(L"退出已取消：文件操作未完成", Utf8ToWide(tStatus.message));
                                    }
                                    // 成功分支也先交出本次完成权，再回调宿主，防止宿主异常重复完成。
                                    m_bPreparingShutdown = false;
                                    tCompletion.Commit();
                                    bCompleted(tStatus.ok());
                                });
                        };
                    },
                    [this, arSnapshots, bCompleted]
                    {
                        m_bPreparingShutdown = false;
                        for (const auto &tItem : arSnapshots)
                        {
                            const auto &tState = tItem->state;
                            if (!IsCurrent(tState))
                            {
                                continue;
                            }
                            if (tItem->m_bCompleted)
                            {
                                std::erase_if(m_arUriIndex,
                                              [&](const auto &tEntry)
                                              {
                                                  return tEntry.second == tState->m_tId;
                                              });
                                m_arDocuments.erase(tState->m_tId);
                                m_tPage.CloseDocument(tState->m_tId);
                                continue;
                            }
                            tState->m_bClosing.store(false, std::memory_order_release);
                            try
                            {
                                m_tPage.SetDocumentSaving(tState->m_tId, false);
                            }
                            catch (...)
                            {
                            }
                            try
                            {
                                m_tPage.SetDocumentClosing(tState->m_tId, false);
                            }
                            catch (...)
                            {
                            }
                        }
                        bCompleted(false);
                    }))
            {
                // 后台退出屏障没有被接受：不能丢掉回调或把窗口永远留在只读状态。
                tRollback.Run();
                ReportSubmissionFailure(L"退出已取消");
            }
            else
            {
                tRollback.Commit();
            }
        }
        catch (...)
        {
            // 任务 lambda 捕获快照/回调时也会分配，必须覆盖进入 Enqueue 之前的失败。
            tRollback.Run();
            ReportSubmissionFailure(L"退出已取消");
        }
    }
};

EditorController::EditorController(ui::EditorPage &tPage,
                                   const storage::AppPaths &tPaths,
                                   EndpointResolver tEndpointResolver)
    : m_pImpl(std::make_unique<Impl>(tPage, tPaths, std::move(tEndpointResolver)))
{
}

EditorController::~EditorController() = default;

void EditorController::PrepareForShutdown(std::function<void(bool)> bCompleted)
{
    m_pImpl->PrepareForShutdown(std::move(bCompleted));
}

void EditorController::Open(transfer::FileUri tUri)
{
    m_pImpl->Open(std::move(tUri));
}

void EditorController::RecoverUnsaved()
{
    m_pImpl->RecoverUnsaved();
}

void EditorController::RebindEndpoint(std::string sServerId, std::shared_ptr<transfer::IFileEndpoint> pEndpoint)
{
    m_pImpl->RebindEndpoint(std::move(sServerId), std::move(pEndpoint));
}

void EditorController::SetFileActivationResolver(FileActivationResolver tResolver)
{
    m_pImpl->m_tFileActivationResolver = std::move(tResolver);
}

void EditorController::SetSaveAsTargetResolver(SaveAsTargetResolver tResolver)
{
    m_pImpl->m_tSaveAsTargetResolver = std::move(tResolver);
}

void EditorController::SetCloseConfirmation(CloseConfirmation tConfirmation)
{
    m_pImpl->m_tCloseConfirmation = std::move(tConfirmation);
}

void EditorController::SetDirectoryActivationCallback(DirectoryActivationCallback tCallback)
{
    m_pImpl->m_tDirectoryActivation = std::move(tCallback);
}

void EditorController::SetConflictDiffCallback(ConflictDiffCallback tCallback)
{
    m_pImpl->m_tConflictDiff = std::move(tCallback);
}

void EditorController::SetErrorCallback(ErrorCallback tCallback)
{
    m_pImpl->m_tErrorCallback = std::move(tCallback);
}

std::size_t EditorController::document_count() const noexcept
{
    return m_pImpl->m_arDocuments.size();
}

#ifdef SLINK_EDITOR_TESTS
void EditorControllerTestAccess::FailUiPosts(EditorController &tController, unsigned nCount)
{
    tController.m_pImpl->m_nRejectedUiPosts.store(nCount, std::memory_order_release);
}

void EditorControllerTestAccess::FailUiCompletionAllocations(EditorController &tController,
                                                             unsigned nCount,
                                                             bool bQueueNode)
{
    (bQueueNode ? tController.m_pImpl->m_nRejectedUiCompletionNodes
                : tController.m_pImpl->m_nRejectedUiCompletionBuilds)
        .store(nCount, std::memory_order_release);
}

void EditorControllerTestAccess::FailTeardownSnapshots(EditorController &tController, unsigned nCount)
{
    tController.m_pImpl->m_nRejectedTeardownSnapshots = nCount;
}

void EditorControllerTestAccess::SetReopenConfirmation(EditorController &tController, std::function<bool()> bConfirm)
{
    tController.m_pImpl->m_bReopenConfirmation = std::move(bConfirm);
}

void EditorControllerTestAccess::Reopen(EditorController &tController, transfer::FileUri tUri)
{
    tController.m_pImpl->Open(std::move(tUri), true);
}

std::size_t EditorControllerTestAccess::PendingUiTasks(const EditorController &tController)
{
    std::scoped_lock tLock(tController.m_pImpl->m_tCompletionMutex);
    auto tCount = tController.m_pImpl->m_arCompletions.size();
    for (auto tReceipt = tController.m_pImpl->m_pFailureReceipts; tReceipt; tReceipt = tReceipt->m_pNext)
    {
        ++tCount;
    }
    return tCount;
}

bool EditorControllerTestAccess::RetryScheduled(const EditorController &tController)
{
    return tController.m_pImpl->m_bUiRetryScheduled.load(std::memory_order_acquire);
}

void EditorControllerTestAccess::FailWorkerStarts(EditorController &tController, unsigned nCount)
{
    tController.m_pImpl->m_pScheduler->FailWorkerStartsForTesting(nCount);
}

void EditorControllerTestAccess::FailTaskCaptures(EditorController &tController, unsigned nCount)
{
    tController.m_pImpl->m_nRejectedTaskCaptures = nCount;
}

void EditorControllerTestAccess::FailShutdownUiUpdate(EditorController &tController, unsigned nUpdate)
{
    tController.m_pImpl->m_nRejectedShutdownUiUpdate = nUpdate;
}

std::size_t EditorControllerTestAccess::WorkerCount(const EditorController &tController)
{
    return tController.m_pImpl->m_pScheduler->worker_count();
}

void EditorControllerTestAccess::RequestDiff(EditorController &tController, ui::EditorDocumentId tId)
{
    tController.m_pImpl->OnDiff(tId);
}
#endif

} // namespace SLink::app
