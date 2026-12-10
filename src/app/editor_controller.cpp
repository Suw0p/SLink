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

namespace SLink::app {
namespace {

constexpr UINT kDispatchMessage = WM_APP + 0x534;
constexpr std::chrono::milliseconds kCheckpointDelay{400};
#ifdef SLINK_EDITOR_TESTS
constexpr std::chrono::milliseconds kWorkerIdleTimeout{25};
#else
constexpr std::chrono::milliseconds kWorkerIdleTimeout{3000};
#endif
constexpr wchar_t kDispatchClass[] = L"SLink.EditorController.Dispatch.1";

// 提交前的异常还可能来自 URI/回调复制、容器扩容和页面状态更新，而不只是队列。
// 回滚对象直接内联保存无分配 lambda，避免低内存时“创建回滚本身”再次失败。
template <typename Action> class SubmissionRollback {
public:
    explicit SubmissionRollback(Action action) noexcept : action_(std::move(action)) {}
    ~SubmissionRollback() {
        Run();
    }
    void Commit() noexcept {
        active_ = false;
    }
    void Run() noexcept {
        if (!std::exchange(active_, false))
            return;
        try {
            action_();
        } catch (...) {
            // 页面已先恢复状态标记/只读位；失败的次要状态文字重绘不能二次抛出。
        }
    }
    SubmissionRollback(const SubmissionRollback&) = delete;
    SubmissionRollback& operator=(const SubmissionRollback&) = delete;

private:
    Action action_;
    bool active_{true};
};

std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return L"Invalid UTF-8 text";
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8,
                        MB_ERR_INVALID_CHARS,
                        text.data(),
                        static_cast<int>(text.size()),
                        result.data(),
                        length);
    return result;
}

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(CP_UTF8,
                                           WC_ERR_INVALID_CHARS,
                                           text.data(),
                                           static_cast<int>(text.size()),
                                           nullptr,
                                           0,
                                           nullptr,
                                           nullptr);
    if (length <= 0) {
        throw std::invalid_argument("Text is not valid Unicode");
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        text.data(),
                        static_cast<int>(text.size()),
                        result.data(),
                        length,
                        nullptr,
                        nullptr);
    return result;
}

ui::EditorTextEncoding ToUiEncoding(editor::TextEncoding value) {
    switch (value) {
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

editor::TextEncoding ToDocumentEncoding(const ui::EditorTextEncoding value) {
    switch (value) {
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

editor::EditorStatus CheckpointForSave(editor::RemoteDocument& document,
                                       ui::EditorSaveRequest& request) {
    auto status = document.UpdateText(request.content, ToDocumentEncoding(request.encoding));
    if (!status && status.code == editor::EditorErrc::Unsupported) {
        // 保存编码无法表示新字符时，远端文件保持不变；最新编辑仍要写入恢复缓存。
        // 保存请求已经取消之前防抖的缓存任务，所以在此同步补记。
        if (auto cached = document.UpdateText(std::move(request.content)); !cached)
            return cached;
    }
    return status;
}

ui::EditorEolStyle ToUiEol(editor::EolStyle value) {
    switch (value) {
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

ui::EditorDocumentKind ToUiKind(editor::DocumentMode value) {
    switch (value) {
    case editor::DocumentMode::Editable:
        return ui::EditorDocumentKind::Text;
    case editor::DocumentMode::ReadOnlyLarge:
        return ui::EditorDocumentKind::ReadOnlyLarge;
    case editor::DocumentMode::ReadOnlyBinary:
        return ui::EditorDocumentKind::Binary;
    }
    return ui::EditorDocumentKind::Text;
}

std::wstring DocumentTitle(const transfer::FileUri& uri) {
    auto title = Utf8ToWide(uri.filename());
    return title.empty() ? L"(remote file)" : std::move(title);
}

std::wstring OperationMessage(std::wstring_view operation, std::wstring_view message) {
    std::wstring result(operation);
    if (!result.empty()) {
        result.append(L"\r\n\r\n");
    }
    result.append(message);
    return result;
}

std::vector<std::byte> ReadBinaryProbe(transfer::IFileEndpoint& endpoint,
                                       const transfer::FileUri& uri) {
    auto input = endpoint.open_read(uri);
    std::vector<std::byte> bytes;
    bytes.reserve(editor::RemoteEditorService::kBinaryProbeBytes);
    std::vector<std::byte> chunk(16 * 1024);
    while (bytes.size() < editor::RemoteEditorService::kBinaryProbeBytes) {
        const auto remaining = editor::RemoteEditorService::kBinaryProbeBytes - bytes.size();
        const auto read =
            input->read(std::span<std::byte>(chunk).first((std::min)(remaining, chunk.size())));
        if (read == 0) {
            break;
        }
        if (read > chunk.size() || read > remaining) {
            throw std::runtime_error("Endpoint returned an invalid binary probe length");
        }
        bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(read));
    }
    return bytes;
}

} // namespace

struct EditorController::Impl {
    struct DocumentState {
        ui::EditorDocumentId id{};
        transfer::FileUri uri;
        std::string lane;
        std::shared_ptr<transfer::IFileEndpoint> endpoint;
        std::unique_ptr<editor::RemoteDocument> document;
        std::optional<editor::ConflictSnapshot> conflict;
        // 仅 UI 线程访问，覆盖操作入队前可检查另存为目标是否已被打开。
        std::optional<transfer::FileUri> ui_save_as_target;
        std::mutex mutex;
        std::atomic<std::uint64_t> edit_generation{};
        std::atomic<bool> ui_dirty{};
        std::atomic<bool> closing{};
        std::atomic_bool reopen_backend_closed{};
        std::uint64_t ui_operation_serial{}; // UI线程：与正文edit_generation独立的busy所有权。
        std::uint64_t ui_save_serial{}, ui_close_serial{};
        bool ui_location_repair_pending{};
    };

    struct OpenPayload {
        std::shared_ptr<DocumentState> state;
        ui::EditorDocumentDescriptor descriptor;
        std::vector<std::byte> binary_probe;
    };

    struct PendingClose {
        std::shared_ptr<DocumentState> state;
        std::optional<ui::EditorSaveRequest> snapshot;
        std::atomic_bool completed{}; // 退出重试与UI回执可能并行观察确认结果。
        CloseDecision decision{CloseDecision::KeepDraft};
        std::atomic_bool saved{}, save_conflict{};
    };

    struct UiFailureReceipt : std::enable_shared_from_this<UiFailureReceipt> {
        std::function<void()> recover; // UI接受任务前分配；失败后无需再构造完成闭包。
        std::shared_ptr<UiFailureReceipt> next;
        std::atomic_bool finished{}, failed{};
    };
    inline static thread_local Impl* delivery_owner{};
    inline static thread_local UiFailureReceipt* delivery_receipt{};

    ui::EditorPage& page;
    editor::RemoteEditorService service;
    EndpointResolver endpoint_resolver;
    FileActivationResolver file_activation_resolver;
    SaveAsTargetResolver save_as_target_resolver;
    CloseConfirmation close_confirmation;
    DirectoryActivationCallback directory_activation;
    ConflictDiffCallback conflict_diff;
    ErrorCallback error_callback;

    DWORD ui_thread_id{GetCurrentThreadId()};
    HWND dispatch_window{};
    std::unique_ptr<EditorWorkScheduler> scheduler;

    std::mutex completion_mutex;
    std::list<std::function<void()>> completions;
    std::shared_ptr<UiFailureReceipt> failure_receipts;
    std::atomic<bool> stopping{};
    std::atomic<bool> ui_retry_scheduled{};
#ifdef SLINK_EDITOR_TESTS
    std::atomic<unsigned> rejected_ui_posts{};
    std::atomic<unsigned> rejected_ui_completion_builds{}, rejected_ui_completion_nodes{};
    unsigned rejected_task_captures{}; // 仅UI测试线程；模拟闭包复制快照时的bad_alloc。
    unsigned rejected_teardown_snapshots{};
    unsigned rejected_shutdown_ui_update{}; // 仅测试：第N个退出UI更新后模拟bad_alloc。
    std::function<bool()> reopen_confirmation;
#endif

    // Accessed on the UI thread only.
    ui::EditorDocumentId next_document_id{1};
    std::unordered_map<ui::EditorDocumentId, std::shared_ptr<DocumentState>> documents;
    std::unordered_map<std::string, ui::EditorDocumentId> uri_index;
    std::unordered_set<std::string> reopening_uris;
    std::unordered_map<std::string, ui::EditorDocumentId> reserved_save_targets;
    std::vector<std::shared_ptr<PendingClose>> pending_closes;
    bool preparing_shutdown{}; // UI 线程退出屏障，不能与普通编辑并行提交。

    Impl(ui::EditorPage& editor_page, const storage::AppPaths& paths, EndpointResolver resolver)
        : page(editor_page), service(paths), endpoint_resolver(std::move(resolver)) {
        if (!endpoint_resolver) {
            throw std::invalid_argument("EditorController requires an endpoint resolver");
        }
        if (page.hwnd() == nullptr ||
            GetWindowThreadProcessId(page.hwnd(), nullptr) != ui_thread_id) {
            throw std::invalid_argument(
                "EditorController must be created after EditorPage on its UI thread");
        }
        if (!paths.ContainsInternalPath(paths.editor_cache_dir()) ||
            !std::filesystem::is_directory(paths.editor_cache_dir())) {
            throw std::invalid_argument("Editor cache directory is not a valid AppPaths directory");
        }

        RegisterDispatchClass();
        dispatch_window = CreateWindowExW(0,
                                          kDispatchClass,
                                          L"",
                                          0,
                                          0,
                                          0,
                                          0,
                                          0,
                                          HWND_MESSAGE,
                                          nullptr,
                                          GetModuleHandleW(nullptr),
                                          this);
        if (dispatch_window == nullptr) {
            throw std::runtime_error("Cannot create the editor UI dispatch window");
        }

        try {
            scheduler = std::make_unique<EditorWorkScheduler>(
                4,
                [this](std::exception_ptr failure) {
                    try {
                        std::rethrow_exception(failure);
                    } catch (const std::exception& error) {
                        ReportErrorAsync(L"编辑器后台任务", error.what());
                    } catch (...) {
                        ReportErrorAsync(L"编辑器后台任务", "Unknown background error");
                    }
                },
                kWorkerIdleTimeout);
            BindPageCallbacks();
        } catch (...) {
            UnbindPageCallbacks();
            DestroyWindow(dispatch_window);
            dispatch_window = nullptr;
            throw;
        }
    }

    ~Impl() {
        stopping.store(true, std::memory_order_release);
        UnbindPageCallbacks();
        // 正常退出已由PrepareForShutdown完成可失败快照。异常/直接析构先停止生产者，
        // 再逐文档最佳努力保存；不复制pending集合或同时物化所有未保存正文。
        scheduler->Stop();
        for (const auto& item : pending_closes) {
            try {
                (void)CompleteClose(*item);
            } catch (...) {
                OutputDebugStringW(
                    L"SLink: pending editor close could not finish; existing draft retained.\n");
            }
        }
        for (const auto& [id, state] : documents) {
            if (state->closing.load(std::memory_order_acquire))
                continue; // pending_closes 已持有这份快照，不能在关闭后重复 UpdateText。
            try {
                PendingClose item;
                item.state = state;
#ifdef SLINK_EDITOR_TESTS
                if (rejected_teardown_snapshots && state->ui_dirty.load()) {
                    --rejected_teardown_snapshots;
                    throw std::bad_alloc();
                }
#endif
                if (state->ui_dirty.load(std::memory_order_acquire))
                    item.snapshot = page.DocumentSnapshot(id);
                if (!state->ui_dirty.load(std::memory_order_acquire) || item.snapshot)
                    (void)CompleteClose(item);
            } catch (...) {
                // 不能因最后一次快照OOM触发noexcept析构terminate；既有草稿不删除。
                OutputDebugStringW(L"SLink: latest editor snapshot unavailable during teardown; "
                                   L"existing draft retained.\n");
            }
        }
        pending_closes.clear();
        documents.clear();
        uri_index.clear();

        std::shared_ptr<UiFailureReceipt> receipts;
        // MSVC的空list也要分配sentinel；收尾不构造临时容器，闭包逐个移出后锁外释放。
        for (;;) {
            std::function<void()> abandoned;
            {
                std::scoped_lock lock(completion_mutex);
                if (completions.empty())
                    break;
                abandoned = std::move(completions.front());
                completions.pop_front();
            }
        }
        {
            std::scoped_lock lock(completion_mutex);
            receipts = std::move(failure_receipts);
        }
        while (receipts) {
            auto current = std::move(receipts);
            receipts = std::move(current->next); // 锁外迭代释放，避免长链递归析构。
        }
        if (dispatch_window != nullptr) {
            DestroyWindow(dispatch_window);
            dispatch_window = nullptr;
        }
    }

    static LRESULT CALLBACK DispatchWindowProc(HWND window,
                                               UINT message,
                                               WPARAM wparam,
                                               LPARAM lparam) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            auto* self = static_cast<Impl*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == kDispatchMessage && self != nullptr) {
            self->DrainCompletions();
            return 0;
        }
        if (message == WM_NCDESTROY) {
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    static void RegisterDispatchClass() {
        static std::once_flag once;
        static DWORD registration_error{};
        std::call_once(once, [] {
            WNDCLASSEXW type{};
            type.cbSize = sizeof(type);
            type.lpfnWndProc = &DispatchWindowProc;
            type.hInstance = GetModuleHandleW(nullptr);
            type.lpszClassName = kDispatchClass;
            if (RegisterClassExW(&type) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
                registration_error = GetLastError();
            }
        });
        if (registration_error != ERROR_SUCCESS) {
            throw std::runtime_error("Cannot register the editor UI dispatch window");
        }
    }

    void BindPageCallbacks() {
        page.SetFileActivationCallback([this](ui::EditorFileActivation activation) {
            OnFileActivated(std::move(activation));
        });
        page.SetSaveRequestedCallback([this](ui::EditorSaveRequest request) {
            OnSave(std::move(request));
        });
        page.SetEncodingChangedCallback([this](ui::EditorSaveRequest request) {
            OnEncodingChanged(std::move(request));
        });
        page.SetOverwriteRequestedCallback([this](ui::EditorSaveRequest request) {
            OnOverwrite(std::move(request));
        });
        page.SetSaveAsRequestedCallback([this](ui::EditorSaveRequest request) {
            OnSaveAs(std::move(request));
        });
        page.SetDiffRequestedCallback([this](ui::EditorDocumentId id) {
            OnDiff(id);
        });
        page.SetChangesRequestedCallback([this](ui::EditorDocumentId id) {
            OnChanges(id);
        });
        page.SetCloseRequestedCallback([this](ui::EditorDocumentId id, bool dirty) {
            OnClose(id, dirty);
        });
        page.SetDocumentChangedCallback([this](ui::EditorDocumentId id) {
            OnDocumentChanged(id);
        });
    }

    void UnbindPageCallbacks() {
        page.SetFileActivationCallback({});
        page.SetSaveRequestedCallback({});
        page.SetEncodingChangedCallback({});
        page.SetOverwriteRequestedCallback({});
        page.SetSaveAsRequestedCallback({});
        page.SetDiffRequestedCallback({});
        page.SetChangesRequestedCallback({});
        page.SetCloseRequestedCallback({});
        page.SetDocumentChangedCallback({});
    }

    static std::string LaneFor(const transfer::FileUri& uri) {
        return uri.is_sftp() ? "sftp:" + uri.authority() : "local";
    }

    template <typename Action, typename Recovery = std::nullptr_t>
    bool Enqueue(std::string_view lane,
                 Action&& action,
                 std::chrono::milliseconds delay = {},
                 Recovery&& recovery = nullptr) noexcept {
        std::shared_ptr<UiFailureReceipt> receipt;
        try {
            if constexpr (!std::is_same_v<std::remove_cvref_t<Recovery>, std::nullptr_t>) {
                receipt = std::make_shared<UiFailureReceipt>();
                receipt->recover = std::forward<Recovery>(recovery);
                std::scoped_lock lock(completion_mutex);
                receipt->next = std::move(failure_receipts);
                failure_receipts = receipt;
            }
            auto wrapped = [this, receipt, action = std::forward<Action>(action)]() mutable {
                const auto previous_owner = delivery_owner;
                auto* previous_receipt = delivery_receipt;
                delivery_owner = this;
                delivery_receipt = receipt.get();
                try {
                    action();
                } catch (...) {
                    // 包括进入PostToUi之前的lambda捕获副本分配失败。
                    if (!receipt) {
                        delivery_owner = previous_owner;
                        delivery_receipt = previous_receipt;
                        throw;
                    }
                    receipt->failed.store(true, std::memory_order_relaxed);
                }
                delivery_owner = previous_owner;
                delivery_receipt = previous_receipt;
                if (receipt) {
                    receipt->finished.store(true, std::memory_order_release);
                    NotifyCompletions();
                }
            };
            if (!stopping.load(std::memory_order_acquire) &&
                scheduler->Enqueue(std::string(lane), std::move(wrapped), delay))
                return true;
        } catch (...) {}
        if (receipt) {
            std::scoped_lock lock(completion_mutex);
            for (auto* item = &failure_receipts; *item; item = &(*item)->next)
                if (*item == receipt) {
                    *item = std::move(receipt->next);
                    break;
                }
        }
        // 所有业务入口都必须处理 false，恢复 saving/closing/索引后才能再次操作。
        // 错误回调允许弹出模态窗口，因此回滚之前不在这里回调 UI。
        return false;
    }

    template <typename Action>
    bool EnqueueLatest(std::string_view lane,
                       std::string_view key,
                       Action&& action,
                       std::chrono::milliseconds delay = {}) noexcept {
        try {
            return !stopping.load(std::memory_order_acquire) &&
                   scheduler->EnqueueLatest(
                       std::string(lane), std::string(key), std::forward<Action>(action), delay);
        } catch (...) {
            return false;
        }
    }

    template <typename Factory, typename Recovery = std::nullptr_t>
    bool
    EnqueueBuilt(std::string_view lane, Factory&& factory, Recovery&& recovery = nullptr) noexcept {
        try {
#ifdef SLINK_EDITOR_TESTS
            if (rejected_task_captures != 0) {
                --rejected_task_captures;
                throw std::bad_alloc();
            }
#endif
            // 必须在catch范围内创建闭包：捕获vector、URI或std::function本身也会分配。
            return Enqueue(
                lane, std::forward<Factory>(factory)(), {}, std::forward<Recovery>(recovery));
        } catch (...) {
            return false;
        }
    }

    void ReportSubmissionFailure(std::wstring_view operation) {
        ReportError(operation, L"无法启动编辑器后台任务，操作未执行；内容已保留，请稍后重试。");
    }

    template <typename Action> void PostToUi(Action&& action) {
        if (stopping.load(std::memory_order_acquire)) {
            return;
        }
        try {
#ifdef SLINK_EDITOR_TESTS
            if (ConsumeFailure(rejected_ui_completion_builds))
                throw std::bad_alloc();
#endif
            const auto receipt = delivery_owner == this && delivery_receipt
                                     ? delivery_receipt->shared_from_this()
                                     : std::shared_ptr<UiFailureReceipt>{};
            std::function<void()> completion(
                [receipt, action = std::forward<Action>(action)]() mutable {
                    try {
                        action();
                    } catch (...) {
                        if (!receipt)
                            throw;
                        receipt->failed.store(true, std::memory_order_relaxed);
                    }
                });
            {
                std::scoped_lock lock(completion_mutex);
                if (stopping.load(std::memory_order_relaxed)) {
                    return;
                }
#ifdef SLINK_EDITOR_TESTS
                if (ConsumeFailure(rejected_ui_completion_nodes))
                    throw std::bad_alloc();
#endif
                completions.push_back(std::move(completion));
            }
        } catch (...) {
            if (delivery_owner != this || !delivery_receipt)
                throw;
            delivery_receipt->failed.store(true, std::memory_order_relaxed);
        }
        NotifyCompletions();
    }

#ifdef SLINK_EDITOR_TESTS
    static bool ConsumeFailure(std::atomic<unsigned>& remaining) noexcept {
        auto value = remaining.load(std::memory_order_relaxed);
        while (value)
            if (remaining.compare_exchange_weak(value, value - 1, std::memory_order_relaxed))
                return true;
        return false;
    }
#endif

    bool TryNotifyCompletions() noexcept {
#ifdef SLINK_EDITOR_TESTS
        auto remaining = rejected_ui_posts.load(std::memory_order_relaxed);
        while (remaining != 0)
            if (rejected_ui_posts.compare_exchange_weak(
                    remaining, remaining - 1, std::memory_order_relaxed))
                return false;
#endif
        return PostMessageW(dispatch_window, kDispatchMessage, 0, 0) != FALSE;
    }

    void NotifyCompletions() noexcept {
        if (stopping.load(std::memory_order_acquire) || TryNotifyCompletions())
            return;
        // 通知失败不等于业务取消：保留结果，否则loading/saving/closing会永远悬挂。
        // 只借用既有调度器合并重试；成功或退出即停止，不创建新线程/空闲轮询。
        if (ui_retry_scheduled.exchange(true, std::memory_order_acq_rel))
            return;
        try {
            const bool accepted = scheduler->EnqueueLatest(
                "ui-wake",
                "ui-wake",
                [this] {
                    ui_retry_scheduled.store(false, std::memory_order_release);
                    if (stopping.load(std::memory_order_acquire))
                        return;
                    bool pending{};
                    {
                        std::scoped_lock lock(completion_mutex);
                        pending = !completions.empty();
                        for (auto item = failure_receipts; item && !pending; item = item->next)
                            pending = item->finished.load(std::memory_order_acquire);
                    }
                    if (pending)
                        NotifyCompletions();
                },
                std::chrono::milliseconds(20));
            if (!accepted)
                ui_retry_scheduled.store(false, std::memory_order_release);
        } catch (...) {
            ui_retry_scheduled.store(false, std::memory_order_release);
            // 低内存时仍不丢结果；后续任何新完成通知都能排空同一队列，且错误汇报
            // 不递归调用PostToUi，避免调度器错误回调再次自旋。
            OutputDebugStringW(L"SLink: editor completion notification retry unavailable.\n");
        }
    }

    void DrainCompletions() {
        std::size_t ready_count{};
        std::shared_ptr<UiFailureReceipt> finished;
        {
            std::scoped_lock lock(completion_mutex);
            ready_count = completions.size();
            for (auto* item = &failure_receipts; *item;) {
                if ((*item)->finished.load(std::memory_order_acquire)) {
                    auto current = std::move(*item);
                    *item = std::move(current->next);
                    current->next = std::move(finished);
                    finished = std::move(current);
                } else {
                    item = &(*item)->next;
                }
            }
        }
        for (std::size_t index = 0; index < ready_count; ++index) {
            std::function<void()> completion;
            {
                std::scoped_lock lock(completion_mutex);
                if (completions.empty())
                    break;
                completion = std::move(completions.front());
                completions.pop_front();
            }
            try {
                completion();
            } catch (const std::exception& error) {
                try {
                    ReportError(L"编辑器界面", Utf8ToWide(error.what()));
                } catch (...) {}
            } catch (...) {
                try {
                    ReportError(L"编辑器界面", L"发生未知错误。");
                } catch (...) {}
            }
        }
        while (finished) {
            auto current = std::move(finished);
            finished = std::move(current->next);
            if (!current->failed.load(std::memory_order_relaxed))
                continue;
            try {
                current->recover();
            } catch (...) {
                OutputDebugStringW(L"SLink: editor operation recovery message was unavailable.\n");
            }
        }
    }

    auto RecoverDocumentOperation(const std::shared_ptr<DocumentState>& state,
                                  bool take_saving = true,
                                  bool take_closing = false) {
        const auto serial = ++state->ui_operation_serial;
        if (take_saving)
            state->ui_save_serial = serial;
        if (take_closing)
            state->ui_close_serial = serial;
        return [this, state, serial, take_saving, take_closing] {
            if (!IsCurrent(state))
                return;
            const bool own_save = take_saving && state->ui_save_serial == serial;
            const bool own_close = take_closing && state->ui_close_serial == serial;
            if (!own_save && !own_close)
                return;
            if (own_close) {
                state->closing.store(false, std::memory_order_release);
                try {
                    page.SetDocumentClosing(state->id, false);
                } catch (...) {}
            }
            // SaveAs可能已提交远端，但UI结果尚未物化。先修复已确认的URI归属，不能让
            // 下次“保存”在旧标签身份下继续向另一个后端文件写入。
            bool location_repaired = true;
            if (own_save) {
                state->ui_location_repair_pending = true;
                if (!state->closing.load() && !preparing_shutdown)
                    location_repaired = RepairConfirmedLocation(state);
                try {
                    page.SetDocumentSaving(state->id, false);
                } catch (...) {}
                ReleaseSaveTarget(state);
            }
            state->ui_dirty.store(page.DocumentDirty(state->id), std::memory_order_release);
            if (preparing_shutdown || state->closing.load())
                return; // 退出/后来的关闭拥有readonly，不用旧保存回执撤销它。
            ReportError(L"编辑器操作未能完成回执",
                        location_repaired ? L"内容已保留，请检查远端结果后重试。"
                                          : L"内容已保留；文件身份暂未恢复，请稍后重新保存。");
        };
    }

    bool RepairConfirmedLocation(const std::shared_ptr<DocumentState>& state) noexcept try {
        if (!state->document)
            return false;
        // 调用时对应操作已完成且仍持有busy串号，不能有另一个SaveAs/Close写URI。
        // 检查点只更新正文，不改URI；这里不为慢缓存IO获取state->mutex而阻塞UI。
        auto uri = state->document->uri();
        auto key = uri.to_string();
        auto title = DocumentTitle(uri);
        auto server = uri.is_sftp() ? uri.authority() : std::string{};
        auto path = Utf8ToWide(uri.path());
        uri_index.insert_or_assign(key, state->id);
        std::erase_if(uri_index, [&](const auto& entry) {
            return entry.second == state->id && entry.first != key;
        });
        state->uri = std::move(uri);
        page.SetDocumentLocation(state->id, std::move(title), std::move(server), std::move(path));
        state->ui_location_repair_pending = false;
        return true;
    } catch (...) {
        return false;
    }

    auto RecoverCloseOperation(const std::shared_ptr<PendingClose>& pending) {
        // 关闭在同lane的旧保存之后执行，因此一旦被接受，也接管其最终saving收尾；
        // 拒收入队时OnClose回滚两个串号，仍由旧保存的receipt负责。
        const auto recover = RecoverDocumentOperation(pending->state, true, true);
        const auto serial = pending->state->ui_close_serial;
        return [this, pending, recover, serial] {
            std::erase(pending_closes, pending);
            const auto& state = pending->state;
            if (!IsCurrent(state) || state->ui_close_serial != serial)
                return;
            if (pending->completed) {
                std::erase_if(uri_index, [&](const auto& entry) {
                    return entry.second == state->id;
                });
                documents.erase(state->id);
                page.CloseDocument(state->id);
                return;
            }
            recover();
        };
    }

    bool IsCurrent(const std::shared_ptr<DocumentState>& state) const {
        const auto item = documents.find(state->id);
        return item != documents.end() && item->second == state;
    }

    void ReportError(std::wstring_view operation, std::wstring_view message) {
        if (error_callback) {
            error_callback(operation, message);
            return;
        }
        const auto text = OperationMessage(operation, message);
        ::SLink::ui::ShowMessageDialog(page.hwnd(), text.c_str(), L"SLink", MB_OK | MB_ICONERROR);
    }

    void ReportErrorAsync(std::wstring operation, std::string message) {
        PostToUi([this, operation = std::move(operation), message = std::move(message)] {
            ReportError(operation, Utf8ToWide(message));
        });
    }

    std::shared_ptr<transfer::IFileEndpoint> ResolveEndpoint(const transfer::FileUri& uri) {
        auto endpoint = endpoint_resolver(uri);
        if (!endpoint || !endpoint->accepts(uri) || !endpoint->available()) {
            throw std::runtime_error("No connected file endpoint accepts the requested URI");
        }
        return endpoint;
    }

    ui::EditorDocumentDescriptor Describe(const std::shared_ptr<DocumentState>& state,
                                          const editor::RemoteDocument& document,
                                          bool dirty = false) const {
        ui::EditorDocumentDescriptor result;
        const auto& document_uri = document.uri();
        result.id = state->id;
        result.title = DocumentTitle(document_uri);
        result.server_id = document_uri.is_sftp() ? document_uri.authority() : "local://host";
        result.remote_path = Utf8ToWide(document_uri.path());
        result.shared_content = document.SharedText();
        const std::weak_ptr<DocumentState> weak = state;
        result.reload_content = [weak] {
            const auto current = weak.lock();
            if (!current || current->closing.load())
                throw std::runtime_error("Editor document has been closed");
            // UI只读本地冷快照；不能等待持有文档锁的后台网络/关闭任务。
            std::unique_lock lock(current->mutex, std::try_to_lock);
            if (!lock.owns_lock())
                throw std::runtime_error("Editor snapshot is busy; retry shortly");
            if (!current->document || current->closing.load())
                throw std::runtime_error("Editor document is unavailable");
            return current->document->SharedText();
        };
        result.release_clean_content = [weak] {
            const auto current = weak.lock();
            if (!current || current->ui_dirty.load() || current->closing.load())
                return false;
            std::unique_lock lock(current->mutex, std::try_to_lock);
            return lock.owns_lock() && current->document && current->document->ReleaseCleanText();
        };
        result.encoding = ToUiEncoding(document.encoding());
        result.eol = ToUiEol(document.eol());
        result.kind = ToUiKind(document.mode());
        result.read_only = document.mode() != editor::DocumentMode::Editable;
        result.dirty = dirty;
        return result;
    }

    void Open(transfer::FileUri uri, bool reopen_existing = false) {
        if (GetCurrentThreadId() != ui_thread_id) {
            PostToUi([this, uri = std::move(uri), reopen_existing]() mutable {
                Open(std::move(uri), reopen_existing);
            });
            return;
        }
        if (preparing_shutdown)
            return;
        const auto key = uri.to_string();
        if (reopening_uris.contains(key)) {
            return;
        }
        if (const auto found = uri_index.find(key); found != uri_index.end()) {
            const auto id = found->second;
            // 尚在首次加载时不重复排队；已显示的文件再次从列表打开才重新读取。
            // 普通标签切换只读本地缓存；显式重新打开即使冷缓存坏了也允许重读源文件。
            // 原UI/文档身份保留到后续关闭与入队均成功，未保存内容仍走原确认流程。
            (void)page.ActivateDocument(id);
            if (!reopen_existing)
                return;
            const auto state = documents.find(id);
            if (state == documents.end() ||
                state->second->closing.load(std::memory_order_acquire)) {
                return;
            }
            if (page.DocumentSaving(id)) {
                ReportError(L"重新打开文件", L"文件正在保存，请等待保存结束后再重新打开。");
                return;
            }
            // 模态确认会继续分发后台恢复等UI消息；不能跨消息循环持有map迭代器。
            const auto previous = state->second;
            const auto generation = previous->edit_generation.load(std::memory_order_acquire);
            const bool discard_local_changes = previous->ui_dirty.load(std::memory_order_acquire);
            const auto confirm_reopen = [&] {
#ifdef SLINK_EDITOR_TESTS
                if (reopen_confirmation)
                    return reopen_confirmation();
#endif
                return ::SLink::ui::ShowMessageDialog(
                           page.hwnd(),
                           L"此文件有未保存的本地修改。重新读取远端文件会丢弃这些修改，"
                           L"且不会上传或覆盖远端文件。\r\n\r\n确定丢弃本地修改并重新打开吗？",
                           L"重新打开文件",
                           MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
            };
            if (discard_local_changes && !confirm_reopen()) {
                return;
            }
            const auto current_index = uri_index.find(key);
            const auto current_state = documents.find(id);
            if (preparing_shutdown || reopening_uris.contains(key) ||
                current_index == uri_index.end() || current_index->second != id ||
                current_state == documents.end() || current_state->second != previous ||
                previous->closing.load(std::memory_order_acquire) || page.DocumentSaving(id) ||
                previous->edit_generation.load(std::memory_order_acquire) != generation)
                return; // 确认期间已关闭/替换/重新编辑，旧确认不能再丢弃当前文档。
            const auto previous_close_serial = previous->ui_close_serial;
            SubmissionRollback rollback([&] {
                previous->ui_close_serial = previous_close_serial;
                reopening_uris.erase(key);
                previous->closing.store(false, std::memory_order_release);
                page.SetDocumentClosing(id, false);
            });
            // 先分配集合节点，再冻结正文；任一后续捕获/入队失败都保留旧标签。
            reopening_uris.insert(key);
            previous->closing.store(true, std::memory_order_release);
            previous->reopen_backend_closed.store(false, std::memory_order_release);
            previous->edit_generation.fetch_add(1, std::memory_order_acq_rel);
            page.SetDocumentClosing(id, true);
            const auto recover_reopen = RecoverDocumentOperation(previous, false, true);
            const auto reopen_serial = previous->ui_close_serial;
            if (!EnqueueBuilt(
                    previous->lane,
                    [&] {
                        return [this,
                                previous,
                                uri = std::move(uri),
                                key,
                                discard_local_changes]() mutable {
                            editor::EditorStatus closed;
                            {
                                std::scoped_lock lock(previous->mutex);
                                if (previous->document) {
                                    closed = discard_local_changes
                                                 ? previous->document->DiscardChanges()
                                                 : previous->document->Close();
                                }
                            }
                            previous->reopen_backend_closed.store(closed.ok(),
                                                                  std::memory_order_release);
                            PostToUi([this, previous, uri = std::move(uri), key, closed]() mutable {
                                reopening_uris.erase(key);
                                if (!IsCurrent(previous))
                                    return;
                                if (!closed) {
                                    previous->closing.store(false, std::memory_order_release);
                                    page.SetDocumentClosing(previous->id, false);
                                    ReportError(L"重新打开文件", Utf8ToWide(closed.message));
                                    return;
                                }
                                uri_index.erase(key);
                                documents.erase(previous->id);
                                page.CloseDocument(previous->id);
                                Open(std::move(uri));
                            });
                        };
                    },
                    [this,
                     previous,
                     key,
                     uri = previous->uri,
                     recover = recover_reopen,
                     reopen_serial]() mutable {
                        reopening_uris.erase(key);
                        if (!IsCurrent(previous) || previous->ui_close_serial != reopen_serial)
                            return;
                        if (previous->reopen_backend_closed.load(std::memory_order_acquire)) {
                            uri_index.erase(key);
                            documents.erase(previous->id);
                            page.CloseDocument(previous->id);
                            Open(std::move(uri));
                        } else {
                            recover();
                        }
                    })) {
                rollback.Run();
                ReportSubmissionFailure(L"重新打开文件");
            } else
                rollback.Commit();
            return;
        }

        if (reserved_save_targets.contains(key)) {
            ReportError(L"打开文件", L"此文件正在被另存为，请等待保存结束后再打开。");
            return;
        }

        auto state = std::make_shared<DocumentState>();
        state->id = next_document_id++;
        state->uri = std::move(uri);
        state->lane = LaneFor(state->uri);
        SubmissionRollback rollback([&] {
            uri_index.erase(key);
            documents.erase(state->id);
        });
        documents.emplace(state->id, state);
        uri_index.emplace(key, state->id);

        if (!Enqueue(
                state->lane,
                [this, state] {
                    try {
                        auto endpoint = ResolveEndpoint(state->uri);
                        auto opened = service.Open(endpoint, state->uri);
                        if (!opened) {
                            throw std::runtime_error(opened.status().message);
                        }

                        auto payload = std::make_shared<OpenPayload>();
                        payload->state = state;
                        {
                            std::scoped_lock lock(state->mutex);
                            state->endpoint = std::move(endpoint);
                            state->document = std::move(opened).value();
                            state->ui_dirty.store(state->document->dirty(),
                                                  std::memory_order_release);
                            payload->descriptor =
                                Describe(state, *state->document, state->document->dirty());
                            if (state->document->mode() == editor::DocumentMode::ReadOnlyBinary) {
                                payload->binary_probe =
                                    ReadBinaryProbe(*state->endpoint, state->uri);
                            }
                        }
                        PostToUi([this, payload] {
                            if (!IsCurrent(payload->state)) {
                                return;
                            }
                            if (payload->descriptor.kind == ui::EditorDocumentKind::Binary) {
                                page.OpenBinaryDocument(std::move(payload->descriptor),
                                                        payload->binary_probe);
                            } else {
                                page.OpenDocument(std::move(payload->descriptor));
                            }
                        });
                    } catch (const std::exception& error) {
                        const auto message = std::string(error.what());
                        PostToUi([this, state, message] {
                            if (IsCurrent(state)) {
                                uri_index.erase(state->uri.to_string());
                                documents.erase(state->id);
                            }
                            ReportError(L"打开远程文件", Utf8ToWide(message));
                        });
                    }
                },
                {},
                [this, state, key] {
                    if (!IsCurrent(state))
                        return;
                    uri_index.erase(key);
                    documents.erase(state->id);
                    ReportError(L"打开文件回执失败", L"文件尚未打开，请稍后重新打开。");
                })) {
            rollback.Run();
            ReportSubmissionFailure(L"打开文件");
        } else
            rollback.Commit();
    }

    void RecoverUnsaved() {
        if (!Enqueue("control", [this] {
                auto entries = service.RecoverableDocuments();
                if (!entries) {
                    ReportErrorAsync(L"恢复未保存文件", entries.status().message);
                    return;
                }
                for (const auto& entry : entries.value()) {
                    try {
                        auto endpoint = endpoint_resolver(entry.uri);
                        // Recovery is attempted incrementally as file sessions
                        // become available. Cache entries for other, currently
                        // disconnected servers remain untouched and are not
                        // reported as errors.
                        if (!endpoint || !endpoint->accepts(entry.uri) || !endpoint->available()) {
                            continue;
                        }
                        auto recovered = service.Recover(endpoint, entry);
                        if (!recovered) {
                            throw std::runtime_error(recovered.status().message);
                        }
                        auto document =
                            std::shared_ptr<editor::RemoteDocument>(std::move(recovered).value());
                        auto endpoint_copy = std::move(endpoint);
                        const auto uri = entry.uri;
                        PostToUi([this,
                                  document = std::move(document),
                                  endpoint = std::move(endpoint_copy),
                                  uri] {
                            const auto key = uri.to_string();
                            if (const auto found = uri_index.find(key); found != uri_index.end()) {
                                page.ActivateDocument(found->second);
                                return;
                            }
                            auto state = std::make_shared<DocumentState>();
                            state->id = next_document_id++;
                            state->uri = uri;
                            state->lane = LaneFor(state->uri);
                            state->endpoint = endpoint;
                            state->document =
                                std::make_unique<editor::RemoteDocument>(std::move(*document));
                            state->ui_dirty.store(true, std::memory_order_release);
                            auto descriptor = Describe(state, *state->document, true);
                            documents.emplace(state->id, state);
                            uri_index.emplace(key, state->id);
                            page.OpenDocument(std::move(descriptor));
                        });
                    } catch (const std::exception& error) {
                        ReportErrorAsync(L"恢复未保存文件", error.what());
                    }
                }
            }))
            ReportSubmissionFailure(L"恢复未保存文件");
    }

    void RebindEndpoint(std::string server_id, std::shared_ptr<transfer::IFileEndpoint> endpoint) {
        if (GetCurrentThreadId() != ui_thread_id) {
            PostToUi(
                [this, server_id = std::move(server_id), endpoint = std::move(endpoint)]() mutable {
                    RebindEndpoint(std::move(server_id), std::move(endpoint));
                });
            return;
        }
        if (server_id.empty() || !endpoint) {
            return;
        }

        // 一个端点可能对应多个已打开标签。在 UI 线程拍快照，再按文档
        // 工作队列顺序替换，使重连前已排队的缓存更新不会与端点切换并发。
        std::vector<std::shared_ptr<DocumentState>> matching;
        matching.reserve(documents.size());
        for (const auto& [id, state] : documents) {
            (void)id;
            if (state && state->uri.is_sftp() && state->uri.authority() == server_id &&
                !state->closing.load(std::memory_order_acquire)) {
                matching.push_back(state);
            }
        }
        for (const auto& state : matching) {
            if (!Enqueue(state->lane, [this, state, endpoint] {
                    editor::EditorStatus status;
                    {
                        std::scoped_lock lock(state->mutex);
                        if (!state->document || state->closing.load(std::memory_order_acquire)) {
                            return;
                        }
                        status = state->document->RebindEndpoint(endpoint);
                        if (status) {
                            state->endpoint = endpoint;
                        }
                    }
                    if (!status) {
                        ReportErrorAsync(L"恢复远程编辑连接", status.message);
                    }
                }))
                ReportSubmissionFailure(L"恢复远程编辑连接");
        }
    }

    void OnFileActivated(ui::EditorFileActivation activation) {
        if (activation.entry.directory || activation.entry.local_shortcut) {
            if (directory_activation) {
                directory_activation(activation);
            }
            return;
        }
        try {
            std::optional<transfer::FileUri> uri;
            if (file_activation_resolver) {
                uri = file_activation_resolver(activation);
            } else {
                auto directory = WideToUtf8(activation.directory);
                auto name = WideToUtf8(activation.entry.name);
                uri = transfer::FileUri::sftp(activation.server_id, directory).joined(name);
            }
            if (uri) {
                Open(std::move(*uri), true);
            }
        } catch (const std::exception& error) {
            ReportError(L"打开远程文件", Utf8ToWide(error.what()));
        }
    }

    void OnDocumentChanged(ui::EditorDocumentId id) {
        const auto found = documents.find(id);
        if (found == documents.end() || found->second->closing.load(std::memory_order_acquire) ||
            preparing_shutdown) {
            return;
        }
        auto state = found->second;
        state->ui_dirty.store(page.DocumentDirty(id), std::memory_order_release);
        const auto generation = state->edit_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (!EnqueueLatest(
                state->lane,
                "checkpoint:" + std::to_string(id),
                [this, state, id, generation] {
                    if (state->closing.load(std::memory_order_acquire) ||
                        state->edit_generation.load(std::memory_order_acquire) != generation) {
                        return;
                    }
                    PostToUi([this, state, id, generation] {
                        if (state->closing.load(std::memory_order_acquire) ||
                            state->edit_generation.load(std::memory_order_acquire) != generation) {
                            return;
                        }
                        auto text = page.DocumentText(id);
                        if (!text) {
                            return;
                        }
                        if (!EnqueueLatest(
                                state->lane,
                                "checkpoint:" + std::to_string(id),
                                [this, state, generation, text = std::move(*text)]() mutable {
                                    if (state->closing.load(std::memory_order_acquire) ||
                                        state->edit_generation.load(std::memory_order_acquire) !=
                                            generation) {
                                        return;
                                    }
                                    editor::EditorStatus status;
                                    bool dirty = true;
                                    {
                                        std::scoped_lock lock(state->mutex);
                                        if (!state->document) {
                                            return;
                                        }
                                        status = state->document->UpdateText(std::move(text));
                                        dirty = state->document->dirty();
                                    }
                                    if (!status) {
                                        ReportErrorAsync(L"保存编辑器恢复缓存", status.message);
                                    } else {
                                        PostToUi([this, state, generation, dirty] {
                                            if (!IsCurrent(state) || state->closing.load() ||
                                                state->edit_generation.load() != generation ||
                                                preparing_shutdown)
                                                return;
                                            state->ui_dirty.store(dirty);
                                            if (page.DocumentDirty(state->id) != dirty)
                                                page.SetDocumentDirty(state->id, dirty);
                                        });
                                    }
                                }))
                            ReportSubmissionFailure(L"保存编辑器恢复缓存");
                    });
                },
                kCheckpointDelay))
            ReportSubmissionFailure(L"保存编辑器恢复缓存");
    }

    bool ReserveSaveTarget(const std::shared_ptr<DocumentState>& state,
                           const transfer::FileUri& target) {
        const auto key = target.to_string();
        const auto opened = uri_index.find(key);
        const auto reserved = reserved_save_targets.find(key);
        if ((opened != uri_index.end() && opened->second != state->id) ||
            (reserved != reserved_save_targets.end() && reserved->second != state->id) ||
            reopening_uris.contains(key)) {
            ReportError(L"另存为",
                        L"目标文件已在其他标签打开或正在处理，请先关闭该文件或选择其他名称。");
            return false;
        }
        reserved_save_targets[key] = state->id;
        return true;
    }

    void ReleaseSaveTarget(const std::shared_ptr<DocumentState>& state) {
        std::erase_if(reserved_save_targets, [&](const auto& item) {
            return item.second == state->id;
        });
    }

    void FinishSave(const std::shared_ptr<DocumentState>& state,
                    std::uint64_t generation,
                    const std::optional<ui::EditorDocumentDescriptor>& location = std::nullopt) {
        if (location) {
            page.SetDocumentLocation(
                state->id, location->title, location->server_id, location->remote_path);
        }
        state->ui_save_as_target.reset();
        page.ClearDocumentConflict(state->id);
        // 网络往返期间可以继续输入。旧保存结果只能确认旧版本，绝不能覆盖
        // 当前正文、设置新保存点，或清掉新编辑的 dirty/恢复缓存。
        if (state->edit_generation.load(std::memory_order_acquire) == generation) {
            state->ui_dirty.store(false, std::memory_order_release);
            page.MarkDocumentSaved(state->id);
        } else {
            page.SetDocumentSaving(state->id, false);
            OnDocumentChanged(state->id);
        }
    }

    void OnSave(ui::EditorSaveRequest request) {
        const auto found = documents.find(request.id);
        if (found == documents.end()) {
            return;
        }
        auto state = found->second;
        if (state->closing.load(std::memory_order_acquire) || preparing_shutdown ||
            page.DocumentSaving(state->id)) {
            return;
        }
        if (state->ui_location_repair_pending && !RepairConfirmedLocation(state)) {
            ReportError(L"保存文件", L"文件身份尚未恢复，内容已保留，请稍后重试。");
            return;
        }
        const auto previous_save_serial = state->ui_save_serial;
        SubmissionRollback rollback([&] {
            state->ui_save_serial = previous_save_serial;
            state->ui_dirty.store(page.DocumentDirty(state->id), std::memory_order_release);
            page.SetDocumentSaving(state->id, false);
        });
        const auto generation = state->edit_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        state->ui_dirty.store(true, std::memory_order_release);
        page.SetDocumentSaving(request.id, true);

        if (!Enqueue(
                state->lane,
                [this, state, generation, request = std::move(request)]() mutable {
                    editor::EditorStatus update;
                    std::optional<editor::SaveResult> saved;
                    editor::EditorStatus failure;
                    {
                        std::scoped_lock lock(state->mutex);
                        if (!state->document || state->closing.load(std::memory_order_acquire)) {
                            return;
                        }
                        update = CheckpointForSave(*state->document, request);
                        if (update) {
                            auto result = state->document->Save();
                            if (result) {
                                saved = std::move(result).value();
                                state->conflict = saved->conflict;
                            } else {
                                failure = result.status();
                            }
                        }
                    }

                    PostToUi([this,
                              state,
                              generation,
                              update = std::move(update),
                              saved = std::move(saved),
                              failure = std::move(failure)] {
                        if (!IsCurrent(state)) {
                            return;
                        }
                        if (!update) {
                            page.SetDocumentSaving(state->id, false);
                            ReportError(L"保存远程文件", Utf8ToWide(update.message));
                            return;
                        }
                        if (!saved) {
                            page.SetDocumentSaving(state->id, false);
                            ReportError(L"保存远程文件", Utf8ToWide(failure.message));
                            return;
                        }
                        if (saved->outcome == editor::SaveOutcome::Conflict) {
                            state->ui_save_as_target.reset();
                            page.SetDocumentSaving(state->id, false);
                            page.SetDocumentConflict(
                                state->id, L"远端文件已变化；请选择查看差异、覆盖或另存为。");
                            return;
                        }
                        FinishSave(state, generation);
                    });
                },
                {},
                RecoverDocumentOperation(state))) {
            rollback.Run();
            ReportSubmissionFailure(L"保存文件");
        } else
            rollback.Commit();
    }

    void OnEncodingChanged(ui::EditorSaveRequest request) {
        const auto found = documents.find(request.id);
        if (found == documents.end() || found->second->closing.load(std::memory_order_acquire) ||
            preparing_shutdown) {
            return;
        }
        auto state = found->second;
        const auto generation = state->edit_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        state->ui_dirty.store(true, std::memory_order_release);
        if (!Enqueue(
                state->lane, [this, state, generation, request = std::move(request)]() mutable {
                    editor::EditorStatus status;
                    bool dirty = true;
                    {
                        std::scoped_lock lock(state->mutex);
                        if (!state->document || state->closing.load(std::memory_order_acquire))
                            return;
                        status = state->document->UpdateText(std::move(request.content),
                                                             ToDocumentEncoding(request.encoding));
                        dirty = state->document->dirty();
                    }
                    if (!status)
                        ReportErrorAsync(L"切换文件编码", status.message);
                    else
                        PostToUi([this, state, generation, dirty] {
                            if (!IsCurrent(state) || state->closing.load() ||
                                state->edit_generation.load() != generation || preparing_shutdown)
                                return;
                            state->ui_dirty.store(dirty);
                            page.SetDocumentDirty(state->id, dirty);
                        });
                }))
            ReportSubmissionFailure(L"切换文件编码");
    }

    void OnOverwrite(ui::EditorSaveRequest request) {
        const auto found = documents.find(request.id);
        if (found == documents.end()) {
            return;
        }
        auto state = found->second;
        if (state->closing.load(std::memory_order_acquire) || preparing_shutdown ||
            page.DocumentSaving(state->id)) {
            return;
        }
        auto target = state->ui_save_as_target;
        auto old_uri = state->uri;
        if (target && !ReserveSaveTarget(state, *target))
            return;
        // 预检查和目标冲突提示可运行模态消息循环；只回滚本次真正取得的预留。
        const auto previous_save_serial = state->ui_save_serial;
        SubmissionRollback rollback([&] {
            state->ui_save_serial = previous_save_serial;
            ReleaseSaveTarget(state);
            state->ui_dirty.store(page.DocumentDirty(state->id), std::memory_order_release);
            page.SetDocumentSaving(state->id, false);
        });
        const auto generation = state->edit_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        state->ui_dirty.store(true, std::memory_order_release);
        page.SetDocumentSaving(request.id, true);
        if (!Enqueue(
                state->lane,
                [this,
                 state,
                 old_uri = std::move(old_uri),
                 target = std::move(target),
                 generation,
                 request = std::move(request)]() mutable {
                    editor::EditorStatus update;
                    std::optional<editor::SaveResult> saved;
                    editor::EditorStatus failure;
                    std::optional<ui::EditorDocumentDescriptor> descriptor;
                    transfer::FileUri new_uri;
                    {
                        std::scoped_lock lock(state->mutex);
                        if (!state->document || state->closing.load(std::memory_order_acquire)) {
                            PostToUi([this, state] {
                                ReleaseSaveTarget(state);
                            });
                            return;
                        }
                        update = CheckpointForSave(*state->document, request);
                        if (update) {
                            editor::EditorResult<editor::SaveResult> result =
                                target ? state->document->SaveAs(*target, true)
                                       : state->document->Save(editor::SaveMode::OverwriteRemote);
                            if (result) {
                                saved = std::move(result).value();
                                state->conflict.reset();
                                new_uri = state->document->uri();
                                descriptor = Describe(state, *state->document, false);
                            } else {
                                failure = result.status();
                            }
                        }
                    }
                    PostToUi([this,
                              state,
                              old_uri,
                              generation,
                              new_uri = std::move(new_uri),
                              descriptor = std::move(descriptor),
                              update = std::move(update),
                              saved = std::move(saved),
                              failure = std::move(failure)]() mutable {
                        ReleaseSaveTarget(state);
                        if (!IsCurrent(state)) {
                            return;
                        }
                        if (!update || !saved) {
                            page.SetDocumentSaving(state->id, false);
                            ReportError(L"覆盖远端文件",
                                        Utf8ToWide(!update ? update.message : failure.message));
                            return;
                        }
                        if (new_uri != old_uri) {
                            uri_index.erase(old_uri.to_string());
                            uri_index[new_uri.to_string()] = state->id;
                            state->uri = new_uri;
                        }
                        FinishSave(state, generation, descriptor);
                    });
                },
                {},
                RecoverDocumentOperation(state))) {
            rollback.Run();
            ReportSubmissionFailure(L"覆盖文件");
        } else
            rollback.Commit();
    }

    void OnSaveAs(ui::EditorSaveRequest request) {
        const auto found = documents.find(request.id);
        if (found == documents.end()) {
            return;
        }
        if (!save_as_target_resolver) {
            ReportError(L"远程另存为", L"尚未配置远程目标路径选择器，本次未写入远端。");
            return;
        }
        auto state = found->second;
        if (state->closing.load(std::memory_order_acquire) || preparing_shutdown ||
            page.DocumentSaving(state->id))
            return;
        auto target = save_as_target_resolver(state->uri);
        if (!target) {
            return;
        }
        // 路径选择器可能泵消息并启动同文档的另一笔保存/关闭；外层尚未取得状态所有权，
        // 必须先重验，不能用外层的“回滚”撤销已经接受的内层操作。
        if (!IsCurrent(state) || state->closing.load(std::memory_order_acquire) ||
            preparing_shutdown || page.DocumentSaving(state->id))
            return;
        auto old_uri = state->uri;
        if (!ReserveSaveTarget(state, *target))
            return;
        const auto previous_save_serial = state->ui_save_serial;
        SubmissionRollback rollback([&] {
            state->ui_save_serial = previous_save_serial;
            ReleaseSaveTarget(state);
            state->ui_dirty.store(page.DocumentDirty(state->id), std::memory_order_release);
            page.SetDocumentSaving(state->id, false);
        });
        const auto generation = state->edit_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        state->ui_dirty.store(true, std::memory_order_release);
        page.SetDocumentSaving(request.id, true);
        if (!Enqueue(
                state->lane,
                [this,
                 state,
                 old_uri = std::move(old_uri),
                 generation,
                 target = std::move(*target),
                 request = std::move(request)]() mutable {
                    editor::EditorStatus update;
                    std::optional<editor::SaveResult> saved;
                    editor::EditorStatus failure;
                    std::optional<ui::EditorDocumentDescriptor> descriptor;
                    transfer::FileUri new_uri;
                    {
                        std::scoped_lock lock(state->mutex);
                        if (!state->document || state->closing.load(std::memory_order_acquire)) {
                            PostToUi([this, state] {
                                ReleaseSaveTarget(state);
                            });
                            return;
                        }
                        update = CheckpointForSave(*state->document, request);
                        if (update) {
                            auto result = state->document->SaveAs(target, false);
                            if (result) {
                                saved = std::move(result).value();
                                state->conflict = saved->conflict;
                                if (saved->outcome == editor::SaveOutcome::Saved) {
                                    new_uri = state->document->uri();
                                    descriptor = Describe(state, *state->document, false);
                                }
                            } else {
                                failure = result.status();
                            }
                        }
                    }
                    PostToUi([this,
                              state,
                              old_uri,
                              generation,
                              selected_target = target,
                              new_uri = std::move(new_uri),
                              update = std::move(update),
                              saved = std::move(saved),
                              failure = std::move(failure),
                              descriptor = std::move(descriptor)]() mutable {
                        ReleaseSaveTarget(state);
                        if (!IsCurrent(state)) {
                            return;
                        }
                        if (!update || !saved) {
                            page.SetDocumentSaving(state->id, false);
                            ReportError(L"远程另存为",
                                        Utf8ToWide(!update ? update.message : failure.message));
                            return;
                        }
                        if (saved->outcome == editor::SaveOutcome::Conflict) {
                            state->ui_save_as_target = selected_target;
                            page.SetDocumentSaving(state->id, false);
                            page.SetDocumentConflict(
                                state->id, L"另存为目标已存在；请选择其他名称，或确认覆盖后重试。");
                            return;
                        }
                        uri_index.erase(old_uri.to_string());
                        uri_index[new_uri.to_string()] = state->id;
                        state->uri = new_uri;
                        FinishSave(state, generation, descriptor);
                    });
                },
                {},
                RecoverDocumentOperation(state))) {
            rollback.Run();
            ReportSubmissionFailure(L"另存为");
        } else
            rollback.Commit();
    }

    static std::string ChangeReport(std::string original,
                                    editor::TextEncoding original_encoding,
                                    std::string current,
                                    editor::TextEncoding current_encoding) {
        const auto unicode = [](std::string& text, editor::TextEncoding encoding) {
            if (encoding == editor::TextEncoding::Unknown8Bit) {
                if (auto decoded = editor::DecodeGb2312(text))
                    text = std::move(*decoded);
                else
                    text = WideToUtf8(Utf8ToWide(text));
            }
        };
        unicode(original, original_encoding);
        unicode(current, current_encoding);
        constexpr std::size_t limit = 2U * 1024U * 1024U;
        bool truncated = false;
        const auto lines = [&](std::string_view text) {
            auto size = std::min(text.size(), limit);
            while (size < text.size() && size > 0 &&
                   (static_cast<unsigned char>(text[size]) & 0xc0U) == 0x80U)
                --size;
            truncated |= size != text.size();
            text = text.substr(0, size);
            std::vector<std::string_view> result;
            while (!text.empty() && result.size() < 100000) {
                const auto end = text.find('\n');
                auto line = text.substr(0, end);
                if (!line.empty() && line.back() == '\r')
                    line.remove_suffix(1);
                result.push_back(line);
                if (end == std::string_view::npos) {
                    text = {};
                    break;
                }
                text.remove_prefix(end + 1);
            }
            truncated |= !text.empty();
            return result;
        };
        const auto before = lines(original), after = lines(current);
        std::string output =
            "原版本：上次打开/成功保存的内容\n当前版本：本次编辑快照（不会写入原文件）\n"
            "- 原始行号 | 删除/修改前\n+ 当前行号 | 新增/修改后\n\n";
        const auto encoding_name = [](editor::TextEncoding encoding) {
            return encoding == editor::TextEncoding::Utf8      ? "UTF-8"
                   : encoding == editor::TextEncoding::Utf8Bom ? "UTF-8 BOM"
                   : encoding == editor::TextEncoding::Gb2312  ? "GB2312"
                                                               : "原始 8 位";
        };
        output += std::string("编码：") + encoding_name(original_encoding) + " → " +
                  encoding_name(current_encoding) + "\n\n";
        // 先剥离公共首尾；空白行被改成一个字符时，后续正文绝不能被当成差异。
        std::size_t prefix = 0, old_end = before.size(), new_end = after.size();
        while (prefix < old_end && prefix < new_end && before[prefix] == after[prefix])
            ++prefix;
        while (old_end > prefix && new_end > prefix && before[old_end - 1] == after[new_end - 1]) {
            --old_end;
            --new_end;
        }
        const int old_count = static_cast<int>(old_end - prefix);
        const int new_count = static_cast<int>(new_end - prefix);
        std::vector<char> edits;
        // Myers 最短编辑路径不依赖“最近的空行”猜测。限制距离、比较次数和轨迹内存，
        // 大面积重写时明确退化为中间差异块，而不是让 UI 等待无界 LCS。
        constexpr int maximum_distance = 256;
        constexpr std::size_t maximum_comparisons = 1000000;
        const int distance_limit = std::min(maximum_distance, old_count + new_count);
        const int offset = distance_limit + 1;
        std::vector<int> furthest(static_cast<std::size_t>(distance_limit * 2 + 3), 0);
        std::vector<std::vector<int>> trace;
        std::size_t comparisons = 0;
        int distance = -1;
        if (std::abs(old_count - new_count) <= distance_limit) {
            for (int d = 0; d <= distance_limit && comparisons < maximum_comparisons; ++d) {
                trace.push_back(furthest);
                for (int k = -d; k <= d && comparisons < maximum_comparisons; k += 2) {
                    ++comparisons;
                    int x =
                        k == -d || (k != d && furthest[offset + k - 1] < furthest[offset + k + 1])
                            ? furthest[offset + k + 1]
                            : furthest[offset + k - 1] + 1;
                    int y = x - k;
                    while (x < old_count && y < new_count && comparisons < maximum_comparisons) {
                        ++comparisons;
                        if (before[prefix + x] != after[prefix + y])
                            break;
                        ++x;
                        ++y;
                    }
                    furthest[offset + k] = x;
                    if (x == old_count && y == new_count) {
                        distance = d;
                        break;
                    }
                }
                if (distance >= 0)
                    break;
            }
        }
        if (distance >= 0) {
            int x = old_count, y = new_count;
            for (int d = distance; d >= 0; --d) {
                const auto& previous = trace[d];
                const int k = x - y;
                const int previous_k =
                    k == -d || (k != d && previous[offset + k - 1] < previous[offset + k + 1])
                        ? k + 1
                        : k - 1;
                const int previous_x = previous[offset + previous_k];
                const int previous_y = previous_x - previous_k;
                while (x > previous_x && y > previous_y) {
                    edits.push_back('=');
                    --x;
                    --y;
                }
                if (d > 0) {
                    if (x == previous_x) {
                        edits.push_back('+');
                        --y;
                    } else {
                        edits.push_back('-');
                        --x;
                    }
                }
            }
            std::reverse(edits.begin(), edits.end());
        } else {
            output += "[变更较大，以下按连续差异块显示；相同首尾已省略]\n";
            edits.insert(edits.end(), old_count, '-');
            edits.insert(edits.end(), new_count, '+');
        }
        const auto append = [&](char sign, std::size_t line, std::string_view value) {
            if (output.size() + value.size() + 32 > limit) {
                truncated = true;
                return false;
            }
            output += sign;
            output += " " + std::to_string(line + 1) + " | ";
            output += value;
            output += '\n';
            return true;
        };
        const bool changed = old_count != 0 || new_count != 0;
        std::size_t i = prefix, j = prefix;
        bool in_hunk = false;
        for (const char edit : edits) {
            if (edit == '=') {
                ++i;
                ++j;
                in_hunk = false;
                continue;
            }
            if (!in_hunk) {
                output += "@@ 原始行 " + std::to_string(i + 1) + " / 当前行 " +
                          std::to_string(j + 1) + " @@\n";
                in_hunk = true;
            }
            if (edit == '-') {
                if (!append('-', i, before[i]))
                    break;
                ++i;
            } else {
                if (!append('+', j, after[j]))
                    break;
                ++j;
            }
        }
        if (!changed)
            output += original == current && original_encoding == current_encoding
                          ? "没有内容差异。\n"
                          : "文本行相同；编码或换行符有变化。\n";
        if (truncated)
            output += "\n[差异视图已按大小/行数上限截断，原文件和编辑内容不受影响]\n";
        return output;
    }

    void OnChanges(ui::EditorDocumentId id) {
        const auto found = documents.find(id);
        if (found == documents.end() || found->second->closing.load() || preparing_shutdown ||
            page.DocumentSaving(id))
            return;
        auto snapshot = page.DocumentSnapshot(id);
        if (!snapshot)
            return;
        auto state = found->second;
        const auto generation = state->edit_generation.load(std::memory_order_acquire);
        if (!Enqueue(
                state->lane, [this, state, generation, snapshot = std::move(*snapshot)]() mutable {
                    auto original = editor::EditorResult<editor::OriginalDocumentText>::Failure(
                        editor::EditorStatus::Error(editor::EditorErrc::InvalidArgument,
                                                    "Missing document"));
                    {
                        std::scoped_lock lock(state->mutex);
                        if (!state->document || state->closing.load() ||
                            state->edit_generation.load() != generation)
                            return;
                        original = state->document->OriginalText();
                    }
                    if (!original) {
                        ReportErrorAsync(
                            L"查看改动",
                            "此恢复草稿缺少原始快照，无法准确比较；现有内容保持不变。请勿把服"
                            "务器当前内容当作原版本。");
                        return;
                    }
                    auto report = ChangeReport(std::move(original.value().text),
                                               original.value().encoding,
                                               std::move(snapshot.content),
                                               ToDocumentEncoding(snapshot.encoding));
                    PostToUi([this, state, generation, report = std::move(report)]() mutable {
                        if (!IsCurrent(state) || state->closing.load() || preparing_shutdown ||
                            state->edit_generation.load() != generation ||
                            page.DocumentSaving(state->id) || page.active_document() != state->id)
                            return;
                        if (!page.ShowChangesView(L"改动 · " + page.DocumentDisplayName(state->id),
                                                  std::move(report)))
                            ReportError(L"查看改动", L"无法创建对比窗口，当前编辑内容保持不变。");
                    });
                }))
            ReportSubmissionFailure(L"查看改动");
    }

    void OnDiff(ui::EditorDocumentId id) {
        const auto found = documents.find(id);
        if (found == documents.end() || found->second->closing.load() || preparing_shutdown ||
            page.DocumentSaving(id)) {
            return;
        }
        auto state = found->second;
        const auto generation = state->edit_generation.load(std::memory_order_acquire);
        // 保存持有同一把文档锁并执行网络 I/O；UI 只排队，绝不等待该锁。
        if (!Enqueue(state->lane, [this, state, generation] {
                std::optional<editor::ConflictSnapshot> snapshot;
                {
                    std::scoped_lock lock(state->mutex);
                    if (!state->document || state->closing.load() ||
                        state->edit_generation.load() != generation)
                        return;
                    snapshot = state->conflict;
                }
                if (!snapshot)
                    return;
                PostToUi([this, state, generation, snapshot = std::move(*snapshot)] {
                    if (!IsCurrent(state) || state->closing.load() || preparing_shutdown ||
                        state->edit_generation.load() != generation ||
                        page.DocumentSaving(state->id) || page.active_document() != state->id)
                        return;
                    ShowConflictDiff(state, snapshot);
                });
            }))
            ReportSubmissionFailure(L"查看远端差异");
    }

    void ShowConflictDiff(const std::shared_ptr<DocumentState>& state,
                          const editor::ConflictSnapshot& snapshot) {
        if (conflict_diff) {
            conflict_diff(state->id, state->uri, snapshot);
            return;
        }
        std::wstring message = L"已检测到远端版本变化。";
        if (snapshot.remote_missing) {
            message = L"远端文件已被删除。";
        } else if (snapshot.remote_too_large) {
            message = L"远端版本超过 20 MB，未载入差异内容。";
        } else if (snapshot.remote_is_binary) {
            message = L"远端版本为二进制内容，不能进行文本差异比较。";
        } else {
            message.append(L"\r\n本地字符数：");
            message.append(std::to_wstring(snapshot.local_text.size()));
            message.append(L"\r\n远端字符数：");
            message.append(std::to_wstring(snapshot.remote_text.size()));
        }
        ::SLink::ui::ShowMessageDialog(
            page.hwnd(), message.c_str(), L"远端差异", MB_OK | MB_ICONINFORMATION);
    }

    static editor::EditorStatus CompleteClose(PendingClose& pending, bool close = true) try {
        std::scoped_lock lock(pending.state->mutex);
        if (pending.completed || !pending.state->document)
            return editor::EditorStatus::Ok();
        auto& document = *pending.state->document;
        if (pending.decision == CloseDecision::Discard) {
            auto status = document.DiscardChanges();
            pending.completed = status.ok();
            return status;
        }
        if (pending.snapshot) {
            auto status = document.UpdateText(pending.snapshot->content,
                                              ToDocumentEncoding(pending.snapshot->encoding));
            // GB2312 无法表达新字符不应妨碍保留 Unicode 恢复副本。
            if (!status && status.code == editor::EditorErrc::Unsupported)
                status = document.UpdateText(pending.snapshot->content);
            if (!status)
                return status;
        }
        if (pending.decision == CloseDecision::Save) {
            auto result = document.Save();
            if (!result)
                return result.status();
            pending.state->conflict = result.value().conflict;
            pending.save_conflict = result.value().outcome == editor::SaveOutcome::Conflict;
            if (pending.save_conflict)
                return editor::EditorStatus::Error(editor::EditorErrc::InvalidArgument,
                                                   "Remote file changed; saving was cancelled");
            pending.saved = true;
        }
        if (!close)
            return editor::EditorStatus::Ok();
        auto status = document.Close();
        pending.completed = status.ok();
        return status;
    } catch (const std::exception& error) {
        return editor::EditorStatus::Error(editor::EditorErrc::IoError, error.what());
    } catch (...) {
        return editor::EditorStatus::Error(editor::EditorErrc::IoError,
                                           "Cannot preserve editor snapshot");
    }

    CloseDecision ChooseClose(ui::EditorDocumentId id, const transfer::FileUri& uri) {
        if (close_confirmation)
            return close_confirmation(uri);
        const auto choice = ui::ShowUnsavedFileDialog(page.hwnd(), page.DocumentDisplayName(id));
        return choice == ui::UnsavedFileChoice::Save        ? CloseDecision::Save
               : choice == ui::UnsavedFileChoice::Discard   ? CloseDecision::Discard
               : choice == ui::UnsavedFileChoice::KeepDraft ? CloseDecision::KeepDraft
                                                            : CloseDecision::Cancel;
    }

    void OnClose(ui::EditorDocumentId id, bool dirty) {
        const auto found = documents.find(id);
        if (found == documents.end()) {
            page.CloseDocument(id);
            return;
        }
        auto state = found->second;
        if (state->closing.load(std::memory_order_acquire) || preparing_shutdown)
            return;
        const auto decision = dirty ? ChooseClose(state->id, state->uri) : CloseDecision::Discard;
        if (decision == CloseDecision::Cancel || !IsCurrent(state) || state->closing.load() ||
            preparing_shutdown)
            return;

        auto pending = std::make_shared<PendingClose>();
        pending->state = state;
        pending->decision = decision;
        if (dirty && decision != CloseDecision::Discard)
            pending->snapshot = page.DocumentSnapshot(id);
        if (dirty && decision != CloseDecision::Discard && !pending->snapshot) {
            ReportError(L"保留未保存内容", L"无法读取正文快照，标签已保留。");
            return;
        }
        const bool was_saving = page.DocumentSaving(id);
        const auto previous_save_serial = state->ui_save_serial;
        const auto previous_close_serial = state->ui_close_serial;
        SubmissionRollback rollback([&] {
            state->ui_save_serial = previous_save_serial;
            state->ui_close_serial = previous_close_serial;
            std::erase(pending_closes, pending);
            state->closing.store(false, std::memory_order_release);
            try {
                page.SetDocumentClosing(id, false);
            } catch (...) {}
            // 用户仍可在保存中关闭；若本次关闭拒收，先前已接受的保存仍拥有saving。
            page.SetDocumentSaving(id, was_saving);
        });
        pending_closes.push_back(pending);
        state->closing.store(true, std::memory_order_release);
        state->edit_generation.fetch_add(1, std::memory_order_acq_rel);
        scheduler->CancelLatest("checkpoint:" + std::to_string(id));
        // 不先撤掉唯一的可见正文。临时只读保证提交快照与最终移除的是同一版本。
        page.SetDocumentClosing(id, true);
        if (decision == CloseDecision::Save)
            page.SetDocumentSaving(id, true);

        if (!EnqueueBuilt(
                state->lane,
                [&] {
                    return [this, pending] {
                        const auto status = CompleteClose(*pending);
                        PostToUi([this, pending, status] {
                            std::erase(pending_closes, pending);
                            const auto& state = pending->state;
                            if (!IsCurrent(state))
                                return;
                            if (status) {
                                uri_index.erase(state->uri.to_string());
                                documents.erase(state->id);
                                page.CloseDocument(state->id);
                            } else {
                                state->closing.store(false, std::memory_order_release);
                                page.SetDocumentSaving(state->id, false);
                                page.SetDocumentClosing(state->id, false);
                                if (pending->save_conflict)
                                    page.SetDocumentConflict(
                                        state->id,
                                        L"远端文件已变化；关闭已取消，请查看差异、覆盖或另存为。");
                                else
                                    ReportError(L"关闭文件失败，修改仍保留",
                                                Utf8ToWide(status.message));
                            }
                        });
                    };
                },
                RecoverCloseOperation(pending))) {
            rollback.Run();
            ReportSubmissionFailure(L"关闭文件");
        } else
            rollback.Commit();
    }

    void PrepareForShutdown(std::function<void(bool)> completed) {
        if (preparing_shutdown) {
            completed(false);
            return;
        }
        try {
            const auto once = std::make_shared<std::atomic_bool>(false);
            auto original = completed;
            completed = [once, original = std::move(original)](bool allowed) {
                if (!once->exchange(true, std::memory_order_acq_rel))
                    original(allowed);
            };
        } catch (...) {
            completed(false);
            return;
        }
        std::vector<std::shared_ptr<PendingClose>> snapshots;
        SubmissionRollback rollback([&] {
            preparing_shutdown = false;
            for (const auto& item : snapshots) {
                if (!IsCurrent(item->state))
                    continue;
                try {
                    page.SetDocumentClosing(item->state->id, false);
                } catch (...) {
                    // 每个文档都必须解冻；一个状态栏分配失败不能阻止剩余标签恢复。
                }
            }
            completed(false);
        });
        try {
            preparing_shutdown = true;
            // 模态确认期间仍会消费异步完成消息，不能持有 unordered_map 的迭代器。
            std::vector<std::shared_ptr<DocumentState>> candidates;
            for (const auto& [id, state] : documents)
                candidates.push_back(state);
            std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
                return a->id < b->id;
            });
            for (const auto& state : candidates) {
                if (!IsCurrent(state) || state->closing.load(std::memory_order_acquire))
                    continue;
                const auto id = state->id;
                auto item = std::make_shared<PendingClose>();
                item->state = state;
                const bool dirty = page.DocumentDirty(id);
                item->decision =
                    dirty ? ChooseClose(state->id, state->uri) : CloseDecision::Discard;
                if (item->decision == CloseDecision::Cancel) {
                    rollback.Run();
                    return;
                }
                if (dirty && item->decision != CloseDecision::Discard) {
                    item->snapshot = page.DocumentSnapshot(id);
                    if (!item->snapshot) {
                        rollback.Run();
                        ReportError(L"退出已取消", L"无法读取正文快照，窗口已保留。");
                        return;
                    }
                }
                snapshots.push_back(std::move(item));
            }
            // 所有选择确认后才冻结正文；取消任何一个确认都不提前删除其他文件草稿。
            for (const auto& item : snapshots) {
                item->state->edit_generation.fetch_add(1);
                item->state->ui_close_serial = ++item->state->ui_operation_serial;
                scheduler->CancelLatest("checkpoint:" + std::to_string(item->state->id));
                page.SetDocumentClosing(item->state->id, true);
            }
            // 先完成保存/保留草稿；这些操作失败时不执行其它文件的“放弃”。
            auto closing_snapshots = pending_closes;
            if (!EnqueueBuilt(
                    "control",
                    [&] {
                        return [this, snapshots, closing_snapshots, completed] {
                            auto status = editor::EditorStatus::Ok();
                            try {
                                for (const auto& item : snapshots) {
                                    if (item->decision == CloseDecision::Discard)
                                        continue;
                                    const auto current = CompleteClose(*item, false);
                                    if (!current && status)
                                        status = current;
                                }
                                // 单标签关闭失败的 UI 回调可能尚未消费，不能因此放行退出。
                                // 该标签仍有 readonly UI 快照；其缓存失败由下面的检查直接报告。
                                for (const auto& item : closing_snapshots) {
                                    const auto current = CompleteClose(*item, false);
                                    if (!current && status)
                                        status = current;
                                }
                                if (status) {
                                    for (const auto& item : snapshots) {
                                        if (item->decision != CloseDecision::Discard)
                                            continue;
                                        const auto current = CompleteClose(*item);
                                        if (!current) {
                                            status = current;
                                            break;
                                        }
                                    }
                                }
                            } catch (const std::exception& error) {
                                status = editor::EditorStatus::Error(editor::EditorErrc::IoError,
                                                                     error.what());
                            }
                            PostToUi([this, snapshots, completed, status] {
                                SubmissionRollback completion([&] {
                                    preparing_shutdown = false;
                                    for (const auto& item : snapshots) {
                                        if (!IsCurrent(item->state))
                                            continue;
                                        item->state->closing.store(false,
                                                                   std::memory_order_release);
                                        try {
                                            page.SetDocumentClosing(item->state->id, false);
                                        } catch (...) {}
                                    }
                                    completed(false);
                                });
                                for (const auto& item : snapshots) {
                                    const auto& state = item->state;
                                    if (item->completed) {
                                        state->closing.store(true);
                                        uri_index.erase(state->uri.to_string());
                                        documents.erase(state->id);
                                        page.CloseDocument(state->id);
                                    } else {
                                        if (item->saved) {
                                            state->ui_dirty.store(false);
                                            page.MarkDocumentSaved(state->id);
                                        }
                                        page.SetDocumentClosing(state->id, false);
                                        if (item->save_conflict)
                                            page.SetDocumentConflict(
                                                state->id,
                                                L"远端文件已变化；退出已取消，请查"
                                                L"看差异、覆盖或另存为。");
                                    }
#ifdef SLINK_EDITOR_TESTS
                                    if (rejected_shutdown_ui_update != 0 &&
                                        --rejected_shutdown_ui_update == 0)
                                        throw std::bad_alloc();
#endif
                                }
                                if (!status)
                                    ReportError(L"退出已取消：文件操作未完成",
                                                Utf8ToWide(status.message));
                                // 成功分支也先交出本次完成权，再回调宿主，防止宿主异常重复完成。
                                preparing_shutdown = false;
                                completion.Commit();
                                completed(status.ok());
                            });
                        };
                    },
                    [this, snapshots, completed] {
                        preparing_shutdown = false;
                        for (const auto& item : snapshots) {
                            const auto& state = item->state;
                            if (!IsCurrent(state))
                                continue;
                            if (item->completed) {
                                std::erase_if(uri_index, [&](const auto& entry) {
                                    return entry.second == state->id;
                                });
                                documents.erase(state->id);
                                page.CloseDocument(state->id);
                                continue;
                            }
                            state->closing.store(false, std::memory_order_release);
                            try {
                                page.SetDocumentSaving(state->id, false);
                            } catch (...) {}
                            try {
                                page.SetDocumentClosing(state->id, false);
                            } catch (...) {}
                        }
                        completed(false);
                    })) {
                // 后台退出屏障没有被接受：不能丢掉回调或把窗口永远留在只读状态。
                rollback.Run();
                ReportSubmissionFailure(L"退出已取消");
            } else
                rollback.Commit();
        } catch (...) {
            // 任务 lambda 捕获快照/回调时也会分配，必须覆盖进入 Enqueue 之前的失败。
            rollback.Run();
            ReportSubmissionFailure(L"退出已取消");
        }
    }
};

EditorController::EditorController(ui::EditorPage& page,
                                   const storage::AppPaths& paths,
                                   EndpointResolver endpoint_resolver)
    : impl_(std::make_unique<Impl>(page, paths, std::move(endpoint_resolver))) {}

EditorController::~EditorController() = default;

void EditorController::PrepareForShutdown(std::function<void(bool)> completed) {
    impl_->PrepareForShutdown(std::move(completed));
}

void EditorController::Open(transfer::FileUri uri) {
    impl_->Open(std::move(uri));
}

void EditorController::RecoverUnsaved() {
    impl_->RecoverUnsaved();
}

void EditorController::RebindEndpoint(std::string server_id,
                                      std::shared_ptr<transfer::IFileEndpoint> endpoint) {
    impl_->RebindEndpoint(std::move(server_id), std::move(endpoint));
}

void EditorController::SetFileActivationResolver(FileActivationResolver resolver) {
    impl_->file_activation_resolver = std::move(resolver);
}

void EditorController::SetSaveAsTargetResolver(SaveAsTargetResolver resolver) {
    impl_->save_as_target_resolver = std::move(resolver);
}

void EditorController::SetCloseConfirmation(CloseConfirmation confirmation) {
    impl_->close_confirmation = std::move(confirmation);
}

void EditorController::SetDirectoryActivationCallback(DirectoryActivationCallback callback) {
    impl_->directory_activation = std::move(callback);
}

void EditorController::SetConflictDiffCallback(ConflictDiffCallback callback) {
    impl_->conflict_diff = std::move(callback);
}

void EditorController::SetErrorCallback(ErrorCallback callback) {
    impl_->error_callback = std::move(callback);
}

std::size_t EditorController::document_count() const noexcept {
    return impl_->documents.size();
}

#ifdef SLINK_EDITOR_TESTS
void EditorControllerTestAccess::FailUiPosts(EditorController& controller, unsigned count) {
    controller.impl_->rejected_ui_posts.store(count, std::memory_order_release);
}

void EditorControllerTestAccess::FailUiCompletionAllocations(EditorController& controller,
                                                             unsigned count,
                                                             bool queue_node) {
    (queue_node ? controller.impl_->rejected_ui_completion_nodes
                : controller.impl_->rejected_ui_completion_builds)
        .store(count, std::memory_order_release);
}

void EditorControllerTestAccess::FailTeardownSnapshots(EditorController& controller,
                                                       unsigned count) {
    controller.impl_->rejected_teardown_snapshots = count;
}

void EditorControllerTestAccess::SetReopenConfirmation(EditorController& controller,
                                                       std::function<bool()> confirm) {
    controller.impl_->reopen_confirmation = std::move(confirm);
}

void EditorControllerTestAccess::Reopen(EditorController& controller, transfer::FileUri uri) {
    controller.impl_->Open(std::move(uri), true);
}

std::size_t EditorControllerTestAccess::PendingUiTasks(const EditorController& controller) {
    std::scoped_lock lock(controller.impl_->completion_mutex);
    auto count = controller.impl_->completions.size();
    for (auto receipt = controller.impl_->failure_receipts; receipt; receipt = receipt->next)
        ++count;
    return count;
}

bool EditorControllerTestAccess::RetryScheduled(const EditorController& controller) {
    return controller.impl_->ui_retry_scheduled.load(std::memory_order_acquire);
}

void EditorControllerTestAccess::FailWorkerStarts(EditorController& controller, unsigned count) {
    controller.impl_->scheduler->FailWorkerStartsForTesting(count);
}

void EditorControllerTestAccess::FailTaskCaptures(EditorController& controller, unsigned count) {
    controller.impl_->rejected_task_captures = count;
}

void EditorControllerTestAccess::FailShutdownUiUpdate(EditorController& controller,
                                                      unsigned update) {
    controller.impl_->rejected_shutdown_ui_update = update;
}

std::size_t EditorControllerTestAccess::WorkerCount(const EditorController& controller) {
    return controller.impl_->scheduler->worker_count();
}

void EditorControllerTestAccess::RequestDiff(EditorController& controller,
                                             ui::EditorDocumentId id) {
    controller.impl_->OnDiff(id);
}
#endif

} // namespace SLink::app
