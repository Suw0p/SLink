// 终端自绘控件实现：接收网络字节、维护终端模型、DirectWrite 单元格绘制、选择/回滚、
// IME、剪贴板、鼠标协议及尺寸变更通知。
#include "ui/terminal_control.hpp"
#include "core/perf_trace.hpp"
#include "find_bar.hpp"
#include "storage/crash_reporter.h"

#include "terminal/client_command_tracker.hpp"
#include "terminal/libvterm_adapter.hpp"
#include "terminal/terminal_input.hpp"
#include "terminal/terminal_output_queue.hpp"
#include "ui/retained_ui.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <d2d1.h>
#include <deque>
#include <dwrite.h>
#include <imm.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <windowsx.h>

#pragma comment(lib, "Imm32.lib")

#ifndef SLINK_USE_LIBVTERM
#error "SLink terminal controls must be compiled with libvterm enabled"
#endif

#ifndef WM_DPICHANGED_AFTERPARENT
#define WM_DPICHANGED_AFTERPARENT 0x02E3
#endif

namespace SLink::ui {
namespace {

constexpr wchar_t kTerminalControlClass[] = L"SLink.TerminalControl";
constexpr UINT kFeedMessage = WM_APP + 0x351;
constexpr UINT kOsc52ConfirmationMessage = WM_APP + 0x353;
constexpr UINT kScheduledFeedMessage = WM_APP + 0x354;
constexpr UINT_PTR kResizeCommitTimerId = 1;
constexpr UINT_PTR kCompletionTimerId = 2;
constexpr UINT_PTR kCompletionExpiryTimerId = 3;
constexpr UINT_PTR kHiddenBufferTimerId = 4;
constexpr UINT_PTR kFeedContinueTimerId = 5;
constexpr UINT kFeedContinueMs = USER_TIMER_MINIMUM;
constexpr UINT kHiddenBufferReuseMs = 2000;
constexpr UINT kCompletionDelayMs = 150;
constexpr UINT kResizeCommitDelayMs = 120;
constexpr std::size_t kFeedSliceBytes = 16U * 1024U;
constexpr auto kFeedSliceTime = std::chrono::milliseconds(4);
constexpr std::size_t kMaximumPendingOsc52Requests = 4;
constexpr std::size_t kMaximumPendingOsc52Bytes = 256U * 1024U;
// 与SSH/ConPTY普通输入FIFO相同；读取剪贴板和转码前先约束临时存储。
constexpr std::size_t kMaximumPasteBytes = 1024U * 1024U;
template <class Character> struct TemporaryTextWiper {
    std::basic_string<Character>& text;
    ~TemporaryTextWiper() {
        if (!text.empty())
            SecureZeroMemory(text.data(), text.size() * sizeof(Character));
    }
};
COLORREF TerminalForeground() noexcept {
    return theme::TerminalForegroundColor();
}

COLORREF TerminalBackground() noexcept {
    return theme::TerminalBackgroundColor();
}

COLORREF TerminalSelectionForeground() noexcept {
    return theme::IsDark() ? RGB(245, 248, 250) : RGB(20, 20, 20);
}

COLORREF TerminalSelectionBackground() noexcept {
    return theme::kSelectedRowColor;
}

std::string WideToUtf8(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8,
                                         WC_ERR_INVALID_CHARS,
                                         value.data(),
                                         static_cast<int>(value.size()),
                                         nullptr,
                                         0,
                                         nullptr,
                                         nullptr);
    if (size <= 0) {
        return {};
    }
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        value.data(),
                        static_cast<int>(value.size()),
                        result.data(),
                        size,
                        nullptr,
                        nullptr);
    return result;
}

std::wstring CodepointText(char32_t codepoint) {
    if (codepoint == 0 || codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
        return {};
    }
    if (codepoint <= 0xFFFF) {
        return std::wstring(1, static_cast<wchar_t>(codepoint));
    }
    codepoint -= 0x10000;
    std::wstring result;
    result.push_back(static_cast<wchar_t>(0xD800 + ((codepoint >> 10) & 0x3FF)));
    result.push_back(static_cast<wchar_t>(0xDC00 + (codepoint & 0x3FF)));
    return result;
}

bool NeedsCjkFont(char32_t codepoint) noexcept {
    return (codepoint >= 0x2E80 && codepoint <= 0x4DBF) ||
           (codepoint >= 0x4E00 && codepoint <= 0x9FFF) ||
           (codepoint >= 0x3040 && codepoint <= 0x30FF) ||
           (codepoint >= 0xAC00 && codepoint <= 0xD7AF) ||
           (codepoint >= 0xF900 && codepoint <= 0xFAFF) ||
           (codepoint >= 0xFF00 && codepoint <= 0xFFEF);
}

COLORREF IndexedColor(std::uint8_t index) {
    static constexpr std::array<COLORREF, 16> colors = {
        RGB(0, 0, 0),
        RGB(205, 49, 49),
        RGB(13, 188, 121),
        RGB(229, 229, 16),
        RGB(36, 114, 200),
        RGB(188, 63, 188),
        RGB(17, 168, 205),
        RGB(229, 229, 229),
        RGB(102, 102, 102),
        RGB(241, 76, 76),
        RGB(35, 209, 139),
        RGB(245, 245, 67),
        RGB(59, 142, 234),
        RGB(214, 112, 214),
        RGB(41, 184, 219),
        RGB(255, 255, 255),
    };
    if (index < colors.size()) {
        return colors[index];
    }
    if (index < 232) {
        const int value = index - 16;
        const int red = value / 36;
        const int green = (value / 6) % 6;
        const int blue = value % 6;
        const auto channel = [](int component) {
            return component == 0 ? 0 : 55 + component * 40;
        };
        return RGB(channel(red), channel(green), channel(blue));
    }
    const int gray = 8 + (index - 232) * 10;
    return RGB(gray, gray, gray);
}

COLORREF ResolveColor(const terminal::TerminalColor& color, COLORREF default_color) {
    switch (color.kind) {
    case terminal::TerminalColor::Kind::Indexed:
        return IndexedColor(color.index);
    case terminal::TerminalColor::Kind::Rgb:
        return RGB(color.red, color.green, color.blue);
    case terminal::TerminalColor::Kind::Default:
    default:
        return default_color;
    }
}

std::optional<std::string> DecodeBase64(std::string_view encoded) {
    if (encoded.empty() || encoded.size() > 64 * 1024) {
        return std::nullopt;
    }
    static constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve(encoded.size() * 3 / 4);
    std::uint32_t accumulator = 0;
    int bits = 0;
    bool padding = false;
    for (const unsigned char character : encoded) {
        if (character == '=') {
            padding = true;
            continue;
        }
        if (character == '\r' || character == '\n' || character == ' ' || character == '\t') {
            continue;
        }
        if (padding) {
            return std::nullopt;
        }
        const std::size_t position = alphabet.find(character);
        if (position == std::string_view::npos) {
            return std::nullopt;
        }
        accumulator = (accumulator << 6) | static_cast<std::uint32_t>(position);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            result.push_back(static_cast<char>((accumulator >> bits) & 0xFF));
        }
    }
    return result;
}

bool WriteUtf8Clipboard(HWND owner, std::string_view utf8) {
    if (utf8.empty()) {
        return false;
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (length <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8,
                        MB_ERR_INVALID_CHARS,
                        utf8.data(),
                        static_cast<int>(utf8.size()),
                        wide.data(),
                        length);
    if (!OpenClipboard(owner)) {
        return false;
    }
    EmptyClipboard();
    const SIZE_T bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) {
        CloseClipboard();
        return false;
    }
    void* destination = GlobalLock(memory);
    if (!destination) {
        GlobalFree(memory);
        CloseClipboard();
        return false;
    }
    memcpy(destination, wide.c_str(), bytes);
    GlobalUnlock(memory);
    if (!SetClipboardData(CF_UNICODETEXT, memory)) {
        GlobalFree(memory);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

// 每个UI线程共享一个低优先级timer。所有窗口（含拖出的独立窗口）轮转消费，
// 一轮有16KiB硬字节预算与约4ms软时间片，末片/回调不可抢占。窗口只以弱标记注册。
class TerminalFeedScheduler final {
public:
    static TerminalFeedScheduler& Current() {
        static thread_local TerminalFeedScheduler scheduler;
        return scheduler;
    }
    bool Register(HWND window, std::weak_ptr<int> lifetime) noexcept {
        try {
            entries_.push_back({window, std::move(lifetime), false});
            return true;
        } catch (...) {
            return false;
        }
    }
    bool Request(HWND window) noexcept {
        const auto found = std::ranges::find(entries_, window, &Entry::window);
        if (found == entries_.end())
            return false;
        found->pending = true;
        return Arm();
    }
    void Complete(HWND window) noexcept {
        const auto found = std::ranges::find(entries_, window, &Entry::window);
        if (found != entries_.end())
            found->pending = false;
        StopIfIdle();
    }
    void Remove(HWND window) noexcept {
        const auto found = std::ranges::find(entries_, window, &Entry::window);
        if (found != entries_.end()) {
            const auto at = static_cast<std::size_t>(found - entries_.begin());
            if (at < cursor_ && cursor_)
                --cursor_;
            entries_.erase(found);
        }
        if (entries_.empty()) {
            // 不为后来打开的终端保留旧窗口注册表容量。
            std::vector<Entry>{}.swap(entries_);
            cursor_ = 0;
        }
        StopIfIdle();
    }
    TerminalFeedSchedulingStatistics Statistics() const noexcept {
        return {dispatches_, chunks_, maximum_bytes_, entries_.size(), timer_ != 0};
    }

private:
    struct Entry {
        HWND window{};
        std::weak_ptr<int> lifetime;
        bool pending{};
    };
    std::vector<Entry> entries_;
    std::size_t cursor_{};
    UINT_PTR timer_{};
    ULONGLONG due_{};
    bool running_{};
    std::uint64_t dispatches_{}, chunks_{};
    std::size_t maximum_bytes_{};

    bool Arm() noexcept {
        if (!timer_) {
            timer_ = SetTimer(nullptr, 0, kFeedContinueMs, Tick);
            due_ = GetTickCount64() + kFeedContinueMs;
        }
        return timer_ != 0;
    }
    void StopIfIdle() noexcept {
        if (std::ranges::none_of(entries_,
                                 [](const auto& e) {
                                     return e.pending;
                                 }) &&
            timer_) {
            KillTimer(nullptr, timer_);
            timer_ = 0;
        }
    }
    static void CALLBACK Tick(HWND, UINT, UINT_PTR id, DWORD) {
        Current().Run(id);
    }
    void Run(UINT_PTR id) noexcept {
        // KillTimer不撤销已生成消息；即使系统复用ID，也不能提前运行新一轮。
        if (!timer_ || timer_ != id || running_ || GetTickCount64() < due_)
            return;
        running_ = true;
        const auto deadline = std::chrono::steady_clock::now() + kFeedSliceTime;
        const auto limit = entries_.size() * 2;
        std::size_t bytes{}, visited{};
        ++dispatches_;
        while (!entries_.empty() && visited++ < limit &&
               bytes + terminal::TerminalOutputQueue::kParseBytes <= kFeedSliceBytes &&
               std::chrono::steady_clock::now() < deadline) {
            cursor_ %= entries_.size();
            const auto entry = entries_[cursor_++];
            if (!entry.pending)
                continue;
            if (entry.lifetime.expired()) {
                Complete(entry.window);
                continue;
            }
            // 消费前摘掉ready；FinishProcessingFeeds按剩余输出重新挂入，不递归派发。
            const auto current = std::ranges::find(entries_, entry.window, &Entry::window);
            if (current != entries_.end())
                current->pending = false;
            const auto take = [&] {
                if (entry.lifetime.expired())
                    return;
                bytes += static_cast<std::size_t>(
                    SendMessageW(entry.window, kScheduledFeedMessage, 0, 0));
                ++chunks_;
            };
            take();
            // 可见窗格可多取一小片，但每次仍回到轮转表，后台ANSI/协议解析不被省略。
            if (!entry.lifetime.expired() && IsWindowVisible(entry.window) &&
                bytes + terminal::TerminalOutputQueue::kParseBytes <= kFeedSliceBytes &&
                std::chrono::steady_clock::now() < deadline)
                take();
        }
        maximum_bytes_ = (std::max)(maximum_bytes_, bytes);
        running_ = false;
        if (timer_ == id)
            due_ = 0; // 只过滤新timer的迟到旧消息，不把固定timer无意降为隔次运行。
        StopIfIdle();
    }
};

} // namespace

// 控件模型和 GDI/DirectWrite 资源只由 ui_thread 修改。Feed 可跨线程调用，但只把字节
// 复制进 pending_feeds 并投递一次消息；UI 批量消费后再解析和重绘，避免高吞吐输出
// 造成每个网络包一次 WM_PAINT。回滚位置非零时新键盘输入会主动回到底部。
struct TerminalControl::Impl {
    struct TextPoint {
        std::size_t line{};
        std::size_t column{};
        friend bool operator==(const TextPoint&, const TextPoint&) = default;
    };

    // 终端队列同时承载内部 UTF-8 提示和远端传输字节。远端数据在入队时记录
    // 当前会话编码，确保编码切换前已到达的数据仍按旧编码顺序解码。
    using FeedKind = terminal::TerminalOutputQueue::Kind;
    using PendingFeed = terminal::TerminalOutputQueue::Item;

    struct Osc52WaitingControl {
        Impl* owner{};
        std::weak_ptr<int> lifetime;
    };
    // 一个 UI 线程只运行一个剪贴板确认；不同终端也不能借模态循环嵌套确认框。
    // 候补宿主同样有界且不持有控件所有权，关闭终端后弱标记会使其自动失效。
    inline static thread_local bool any_osc52_confirmation_active{};
    inline static thread_local std::array<Osc52WaitingControl, kMaximumPendingOsc52Requests>
        osc52_waiting_controls;

    HINSTANCE instance{};
    HWND hwnd{};
    DWORD ui_thread{};
    HFONT font{};
    HFONT cjk_font{};
    HDC buffer_dc{};
    HBITMAP buffer_bitmap{};
    HBITMAP buffer_previous_bitmap{};
    int buffer_width{};
    int buffer_height{};
    bool feed_timer_armed{};
    bool feed_overflow_reported{};
    std::chrono::steady_clock::time_point hidden_buffer_deadline{};
    HBRUSH background_brush{CreateSolidBrush(TerminalBackground())};
    HBRUSH caret_brush{CreateSolidBrush(RGB(92, 207, 130))};
    IDWriteTextFormat* mono_formats[2]{};
    IDWriteTextFormat* cjk_formats[2]{};
    int cell_width{8};
    int cell_height{16};
    terminal::DefaultTerminalModel model{24, 80};
    terminal::ClientCommandTracker command_tracker;
    bool client_completion_enabled{};
    bool processing_transport_output{};
    bool directory_report_source_tainted{};
    bool client_requires_remote_line{};
    std::function<void(std::string)> submitted_command;
    std::function<void(terminal::SubmittedClientCommand)> submitted_command_context;
    std::uint64_t model_generation{};
    unsigned completion_utf8_remaining{};
    InputEnqueueCallback input_callback;
    ResizeCallback resize_callback;
    std::function<void()> transport_encoding_callback;
    std::function<void(std::uint64_t)> completion_query;
    std::uint64_t completion_revision{};
    std::uint64_t suggestion_revision{};
    std::optional<storage::SensitiveOperationScope> completion_sensitive;
    std::wstring completion_suffix;
    CompletionAcceptCallback completion_accept;
    CompletionRejectCallback completion_reject;
    std::vector<CompletionSuggestion> completion_candidates;
    std::size_t completion_selected{};
    bool completion_list_open{};
    terminal::ClientCompletionReason completion_last_reason{
        terminal::ClientCompletionReason::Suspended};
    terminal::CursorPosition suggestion_cursor;
    bool ime_composing{};
    std::optional<std::pair<std::size_t, std::size_t>> pending_pty_resize;
    unsigned host_move_depth{};
    bool host_move_restore_focus{};
    bool host_move_dpi_pending{};
    UINT font_dpi{};
    std::uint64_t host_move_revision{};
    Osc52PromptCallback osc52_callback;
    // OSC 事件来自模型的同步回调；确认框必须等整批 feed 返回后才能打开，不能在
    // fallback/libvterm 尚未依序消费完字节时泵消息。远端洪泛只丢请求，不丢终端流。
    // 极少使用且最多四项；vector 空态不预分配 deque 的块/映射，耗尽后立即归还容量。
    std::vector<terminal::TerminalEvent> pending_osc52;
    std::size_t pending_osc52_bytes{};
    bool osc52_confirmation_posted{};
    bool osc52_confirmation_active{};
    bool osc52_waiting_for_confirmation{};
    bool processing_feeds{};
    std::shared_ptr<int> window_lifetime{std::make_shared<int>(0)};
    std::size_t view_offset{};
    bool selecting{};
    // 选区端点采用“包含首尾单元格”的模型。单字符选区的两个端点相同，因此需要单独
    // 记录鼠标是否真的发生过拖动，避免把普通单击误画成一个字符的选区。
    bool selection_has_extent{};
    std::uint64_t selection_history_revision{};
    POINT selection_anchor_pixel{};
    std::optional<TextPoint> selection_start;
    std::optional<TextPoint> selection_end;
    detail::FindBar find_bar;
    std::wstring last_find_query;
    bool last_find_case{};
    bool suppress_find_escape{};
    bool suppress_find_character{};
    // TranslateMessage可在多次KEYDOWN之后才派发CHAR；不能用一个被覆盖的字符闩锁。
    std::uint32_t pending_copy_characters{}, pending_paste_characters{};
    bool remote_left_down{};
    std::optional<std::pair<std::size_t, std::size_t>> last_remote_mouse_cell;
    wchar_t pending_high_surrogate{};
    terminal::TerminalSessionCodec output_codec;
    terminal::TerminalSessionCodec input_codec;
    terminal::TerminalOutputQueue output;

    Impl() {
        model.set_event_callback([this](const terminal::TerminalEvent& event) {
            OnTerminalEvent(event);
        });
    }

    ~Impl() {
        if (!completion_suffix.empty())
            SecureZeroMemory(completion_suffix.data(), completion_suffix.size() * sizeof(wchar_t));
        ReleaseBackBuffer();
        for (IDWriteTextFormat*& format : mono_formats) {
            if (format) {
                format->Release();
                format = nullptr;
            }
        }
        for (IDWriteTextFormat*& format : cjk_formats) {
            if (format) {
                format->Release();
                format = nullptr;
            }
        }
        DeleteObject(background_brush);
        DeleteObject(caret_brush);
        DeleteObject(font);
        DeleteObject(cjk_font);
    }

    bool HasPendingFeeds() const noexcept {
        return output.pending();
    }

    bool CompletionAllowed() const noexcept {
        return hwnd && !host_move_depth && IsWindowVisible(hwnd) && GetFocus() == hwnd &&
               !ime_composing && !pending_high_surrogate && !selecting && !selection_has_extent &&
               view_offset == 0 && !find_bar.visible() && !State().alternate_screen_active() &&
               State().mouse_mode() == terminal::MouseMode::None && !pending_pty_resize &&
               !State().control_sequence_incomplete() && !completion_utf8_remaining &&
               !output_codec.has_pending_input() && !HasPendingFeeds() &&
               (!client_completion_enabled || !client_requires_remote_line);
    }

    // 只擦除覆盖层所在行，不重建画布。输入/视图状态的代次变化会使迟到查询失效；
    // 普通输出只清除显示层，不产生新的输入查询，避免 Readline 重绘导致查询循环。
    void ClearCompletion(bool advance = true) {
        const auto popup = CompletionPopupBounds();
        if (hwnd)
            KillTimer(hwnd, kCompletionExpiryTimerId);
        if (hwnd && advance)
            KillTimer(hwnd, kCompletionTimerId);
        if (advance)
            ++completion_revision;
        completion_accept = {};
        completion_reject = {};
        completion_candidates.clear();
        completion_selected = 0;
        completion_list_open = false;
        if (hwnd && popup.bottom > popup.top)
            InvalidateRect(hwnd, &popup, FALSE);
        if (completion_suffix.empty())
            return;
        SecureZeroMemory(completion_suffix.data(), completion_suffix.size() * sizeof(wchar_t));
        completion_suffix.clear();
        completion_sensitive.reset();
        RECT row{0,
                 static_cast<LONG>(suggestion_cursor.row * cell_height),
                 static_cast<LONG>(ColumnCount() * cell_width),
                 static_cast<LONG>((suggestion_cursor.row + 1) * cell_height)};
        if (hwnd)
            InvalidateRect(hwnd, &row, FALSE);
    }

    void ScheduleCompletion() {
        if (hwnd)
            KillTimer(hwnd, kCompletionTimerId);
        if (completion_query && CompletionAllowed())
            SetTimer(hwnd, kCompletionTimerId, kCompletionDelayMs, nullptr);
    }

    void ArmCompletionExpiry() {
        KillTimer(hwnd, kCompletionExpiryTimerId);
        std::chrono::steady_clock::time_point expiry{};
        for (const auto& candidate : completion_candidates)
            if (candidate.expires_at != std::chrono::steady_clock::time_point{} &&
                (expiry == std::chrono::steady_clock::time_point{} ||
                 candidate.expires_at < expiry))
                expiry = candidate.expires_at;
        if (expiry != std::chrono::steady_clock::time_point{}) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
                expiry - std::chrono::steady_clock::now());
            SetTimer(hwnd,
                     kCompletionExpiryTimerId,
                     static_cast<UINT>((std::clamp)(remaining.count(), 1LL, 60000LL)),
                     nullptr);
        }
    }

    void ExpireCompletionCandidates() {
        const auto now = std::chrono::steady_clock::now();
        const auto expired = [now](const auto& candidate) {
            return candidate.expires_at != std::chrono::steady_clock::time_point{} &&
                   now >= candidate.expires_at;
        };
        // KillTimer 不移除排队消息：旧消息不能清理新批次，也不能改变它的选择。
        if (!std::ranges::any_of(completion_candidates, expired))
            return;
        const auto old_popup = CompletionPopupBounds();
        auto selected_suffix = completion_suffix;
        TemporaryTextWiper wipe{selected_suffix};
        std::erase_if(completion_candidates, expired);
        if (completion_candidates.empty()) {
            ClearCompletion(false);
        } else {
            const auto selected = std::ranges::find(
                completion_candidates, selected_suffix, &CompletionSuggestion::suffix);
            SelectCompletionCandidate(
                selected == completion_candidates.end()
                    ? 0
                    : static_cast<std::size_t>(selected - completion_candidates.begin()));
            ArmCompletionExpiry();
        }
        if (old_popup.bottom > old_popup.top)
            InvalidateRect(hwnd, &old_popup, FALSE);
    }

    terminal::ClientCompletionReason CompletionReason() const noexcept {
        if (!client_completion_enabled)
            return terminal::ClientCompletionReason::Suspended;
        if (completion_utf8_remaining || output_codec.has_pending_input() ||
            State().control_sequence_incomplete())
            return terminal::ClientCompletionReason::IncompleteOutput;
        if (client_requires_remote_line)
            return terminal::ClientCompletionReason::InternalOutput;
        return command_tracker.reason();
    }

    void ReportCompletionReason() noexcept {
        const auto reason = CompletionReason();
        if (!client_completion_enabled || reason == completion_last_reason)
            return;
        completion_last_reason = reason;
        // 只记录固定原因标识，不输出命令、目录、账号或候选内容。
#if !defined(NDEBUG) || SLINK_ENABLE_PERF_TRACE
        OutputDebugStringA("SLink completion: ");
        OutputDebugStringA(terminal::ClientCompletionReasonName(reason).data());
        OutputDebugStringA("\n");
#endif
    }

    bool SuggestionFits(std::wstring_view suffix) const {
        const auto width = terminal::InlineSuggestionColumns(suffix);
        const auto cursor = model.cursor();
        if (!width || !cursor.visible || cursor.column >= ColumnCount() ||
            *width >= ColumnCount() - cursor.column)
            return false;
        const auto* line = LineAt(ViewStart() + cursor.row);
        if (!line || line->wrapped || line->continuation ||
            cursor.column + *width > line->cells.size())
            return false;
        for (auto column = cursor.column; column < cursor.column + *width; ++column) {
            const auto& cell = line->cells[column];
            if (cell.width != 1 || (cell.codepoint != U' ' && cell.codepoint != 0))
                return false;
        }
        return true;
    }

    bool HasVisibleSuggestion() const {
        const auto cursor = model.cursor();
        if (completion_selected < completion_candidates.size()) {
            const auto expiry = completion_candidates[completion_selected].expires_at;
            if (expiry != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() >= expiry)
                return false;
        }
        return !completion_suffix.empty() && CompletionAllowed() &&
               suggestion_revision == completion_revision && cursor.row == suggestion_cursor.row &&
               cursor.column == suggestion_cursor.column && SuggestionFits(completion_suffix);
    }

    int CompletionScale(int value) const noexcept {
        return detail::ScaleForDpi(value, GetDpiForWindow(hwnd));
    }

    RECT CompletionPopupBounds() const noexcept {
        if (!hwnd || !completion_list_open || completion_candidates.empty())
            return {};
        RECT client{};
        GetClientRect(hwnd, &client);
        const auto width = (std::min)(client.right, static_cast<LONG>(CompletionScale(360)));
        const auto height = static_cast<LONG>(completion_candidates.size()) * CompletionRowHeight();
        if (client.right <= 0 || client.bottom < height)
            return {}; // 极矮窗口只保留灰字，不越过终端边界。
        const auto x = (std::clamp)(
            static_cast<LONG>(suggestion_cursor.column * cell_width), 0L, client.right - width);
        auto y = static_cast<LONG>((suggestion_cursor.row + 1) * cell_height);
        if (y + height > client.bottom)
            y = (std::max)(0L, static_cast<LONG>(suggestion_cursor.row * cell_height) - height);
        return {x, y, x + width, y + height};
    }

    int CompletionRowHeight() const noexcept {
        return (std::max)(cell_height, CompletionScale(24));
    }

    void DrawCompletionList() {
        const auto bounds = CompletionPopupBounds();
        if (!HasVisibleSuggestion() || bounds.bottom <= bounds.top)
            return;
        const auto saved = SaveDC(buffer_dc);
        const auto background =
            CreateSolidBrush(theme::IsDark() ? RGB(29, 30, 32) : RGB(248, 248, 248));
        const auto selected =
            CreateSolidBrush(theme::IsDark() ? RGB(53, 57, 63) : RGB(224, 230, 236));
        const auto pen =
            CreatePen(PS_SOLID, 1, theme::IsDark() ? RGB(68, 70, 73) : RGB(200, 202, 205));
        SelectObject(buffer_dc, background);
        SelectObject(buffer_dc, pen);
        RoundRect(buffer_dc,
                  bounds.left,
                  bounds.top,
                  bounds.right,
                  bounds.bottom,
                  CompletionScale(6),
                  CompletionScale(6));
        IntersectClipRect(
            buffer_dc, bounds.left + 1, bounds.top + 1, bounds.right - 1, bounds.bottom - 1);
        SelectObject(buffer_dc, font);
        SetBkMode(buffer_dc, TRANSPARENT);
        SetTextColor(buffer_dc, TerminalForeground());
        for (std::size_t index = 0; index < completion_candidates.size(); ++index) {
            RECT row{bounds.left + 1,
                     bounds.top + static_cast<LONG>(index) * CompletionRowHeight(),
                     bounds.right - 1,
                     bounds.top + static_cast<LONG>(index + 1) * CompletionRowHeight()};
            if (index == completion_selected)
                FillRect(buffer_dc, &row, selected);
            row.left += CompletionScale(8);
            row.right -= CompletionScale(8);
            const auto& text = completion_candidates[index].suffix;
            DrawTextW(buffer_dc,
                      text.data(),
                      static_cast<int>(text.size()),
                      &row,
                      DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        RestoreDC(buffer_dc, saved);
        DeleteObject(pen);
        DeleteObject(selected);
        DeleteObject(background);
    }

    void SelectCompletionCandidate(std::size_t index) {
        if (index >= completion_candidates.size())
            return;
        // 先完成可能失败的复制，再替换当前候选，避免留下半个接受入口。
        auto suffix = completion_candidates[index].suffix;
        TemporaryTextWiper wipe{suffix};
        auto accept = completion_candidates[index].accept;
        auto reject = completion_candidates[index].reject;
        if (!completion_suffix.empty())
            SecureZeroMemory(completion_suffix.data(), completion_suffix.size() * sizeof(wchar_t));
        completion_suffix.swap(suffix);
        completion_accept = std::move(accept);
        completion_reject = std::move(reject);
        completion_selected = index;
        RECT row{0,
                 static_cast<LONG>(suggestion_cursor.row * cell_height),
                 static_cast<LONG>(ColumnCount() * cell_width),
                 static_cast<LONG>((suggestion_cursor.row + 1) * cell_height)};
        InvalidateRect(hwnd, &row, FALSE);
        const auto popup = CompletionPopupBounds();
        InvalidateRect(hwnd, &popup, FALSE);
    }

    bool AcceptCompletion() noexcept {
        const std::weak_ptr<int> lifetime = window_lifetime;
        try {
            ProcessPendingFeeds();
            if (lifetime.expired())
                return true;
            if (!HasVisibleSuggestion())
                return false;
            storage::SensitiveOperationScope sensitive;
            auto accept = std::move(completion_accept);
            const auto revision = suggestion_revision;
            ClearCompletion(false);
            const bool accepted = accept && accept(revision);
            if (lifetime.expired())
                return true;
            if (accepted) {
                ClearCompletion();
                return true;
            }
        } catch (...) {
            if (lifetime.expired())
                return true;
            // 回调可能已经入队；异常只能吞掉按键，不能再补发方向键。
            command_tracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
            ClearCompletion();
            OutputDebugStringW(L"SLink: completion acceptance was suspended.\n");
            return true;
        }
        return false;
    }

    void DrawCompletion(ID2D1DCRenderTarget* target, ID2D1SolidColorBrush* brush) {
        if (!HasVisibleSuggestion())
            return;
        const COLORREF color = theme::IsDark() ? RGB(127, 130, 135) : RGB(122, 125, 129);
        brush->SetColor(D2D1::ColorF(
            GetRValue(color) / 255.0F, GetGValue(color) / 255.0F, GetBValue(color) / 255.0F));
        auto column = suggestion_cursor.column;
        for (const auto ch : completion_suffix) {
            const auto width = *terminal::InlineSuggestionColumns(std::wstring_view(&ch, 1));
            const auto rect =
                D2D1::RectF(static_cast<float>(column * cell_width),
                            static_cast<float>(suggestion_cursor.row * cell_height),
                            static_cast<float>((column + width) * cell_width),
                            static_cast<float>((suggestion_cursor.row + 1) * cell_height));
            target->DrawTextW(&ch,
                              1,
                              width == 2 ? cjk_formats[0] : mono_formats[0],
                              rect,
                              brush,
                              D2D1_DRAW_TEXT_OPTIONS_CLIP);
            column += width;
        }
    }

    void DrawCompletionGdi() {
        if (!HasVisibleSuggestion())
            return;
        SetTextColor(buffer_dc, theme::IsDark() ? RGB(127, 130, 135) : RGB(122, 125, 129));
        SetBkMode(buffer_dc, TRANSPARENT);
        auto column = suggestion_cursor.column;
        for (const auto ch : completion_suffix) {
            const auto width = *terminal::InlineSuggestionColumns(std::wstring_view(&ch, 1));
            const auto previous = SelectObject(buffer_dc, width == 2 ? cjk_font : font);
            const RECT rect{static_cast<LONG>(column * cell_width),
                            static_cast<LONG>(suggestion_cursor.row * cell_height),
                            static_cast<LONG>((column + width) * cell_width),
                            static_cast<LONG>((suggestion_cursor.row + 1) * cell_height)};
            ExtTextOutW(buffer_dc, rect.left, rect.top, ETO_CLIPPED, &rect, &ch, 1, nullptr);
            SelectObject(buffer_dc, previous);
            column += width;
        }
    }

    void ReleaseBackBuffer() noexcept {
        if (hwnd)
            KillTimer(hwnd, kHiddenBufferTimerId);
        hidden_buffer_deadline = {};
        if (buffer_dc && buffer_previous_bitmap) {
            SelectObject(buffer_dc, buffer_previous_bitmap);
        }
        if (buffer_bitmap) {
            DeleteObject(buffer_bitmap);
        }
        if (buffer_dc) {
            DeleteDC(buffer_dc);
        }
        buffer_dc = nullptr;
        buffer_bitmap = nullptr;
        buffer_previous_bitmap = nullptr;
        buffer_width = 0;
        buffer_height = 0;
    }

    void ScheduleOsc52Confirmation() noexcept {
        if (!hwnd || host_move_depth || processing_feeds || osc52_confirmation_active ||
            osc52_confirmation_posted || pending_osc52.empty())
            return;
        if (any_osc52_confirmation_active) {
            if (osc52_waiting_for_confirmation)
                return;
            std::size_t count{};
            for (std::size_t index = 0; index < osc52_waiting_controls.size(); ++index) {
                auto& waiting = osc52_waiting_controls[index];
                if (!waiting.owner || waiting.lifetime.expired())
                    continue;
                if (count != index)
                    osc52_waiting_controls[count] = std::move(waiting);
                ++count;
            }
            for (std::size_t index = count; index < osc52_waiting_controls.size(); ++index)
                osc52_waiting_controls[index] = {};
            if (count == osc52_waiting_controls.size()) {
                std::vector<terminal::TerminalEvent>{}.swap(pending_osc52);
                pending_osc52_bytes = 0;
                return;
            }
            osc52_waiting_controls[count] = {this, window_lifetime};
            osc52_waiting_for_confirmation = true;
            return;
        }
        osc52_confirmation_posted = PostMessageW(hwnd, kOsc52ConfirmationMessage, 0, 0) != FALSE;
        if (!osc52_confirmation_posted) {
            // 资源耗尽时安全拒绝，不能让下一次无关输入突然弹出旧确认。
            std::vector<terminal::TerminalEvent>{}.swap(pending_osc52);
            pending_osc52_bytes = 0;
            OutputDebugStringW(L"SLink: clipboard confirmation notification was not accepted.\n");
        }
    }

    void FinishProcessingFeeds() noexcept {
        processing_feeds = false;
        const bool more_feeds = output.Finish();
        if (more_feeds && hwnd) {
            if (!TerminalFeedScheduler::Current().Request(hwnd)) {
                // 注册/timer资源不足时仍保留原来的有界timer兜底，不阻止新终端创建。
                feed_timer_armed =
                    SetTimer(hwnd, kFeedContinueTimerId, kFeedContinueMs, nullptr) != 0;
                if (!feed_timer_armed && !PostMessageW(hwnd, kFeedMessage, 0, 0))
                    output.NotificationFailed();
            }
        } else {
            TerminalFeedScheduler::Current().Complete(hwnd);
            feed_overflow_reported = false;
        }
        ScheduleOsc52Confirmation();
    }

    // 队列层只负责有界取片和原子记账，不调用解析器、绘制或任何外部回调。
    bool TakePendingFeed(PendingFeed& item, bool& overflow) {
        return output.Take(item, overflow);
    }

    std::size_t ProcessPendingFeeds(bool scheduled = false) {
        core::PerfScope timing("terminal_ui_output_slice");
        if (processing_feeds)
            return 0;
        if (feed_timer_armed) {
            KillTimer(hwnd, kFeedContinueTimerId);
            feed_timer_armed = false;
        }
        processing_feeds = true;
        struct FeedScope {
            Impl* self;
            std::weak_ptr<int> lifetime;
            ~FeedScope() {
                if (!lifetime.expired())
                    self->FinishProcessingFeeds();
            }
        } scope{this, window_lifetime};
        const auto tracker_before = command_tracker.revision();
        const auto deadline = std::chrono::steady_clock::now() + kFeedSliceTime;
        std::size_t consumed{};
        unsigned items{};
        bool processed{};
        const auto byte_budget =
            scheduled ? terminal::TerminalOutputQueue::kParseBytes : kFeedSliceBytes;
        while (items < 32 && consumed < byte_budget) {
            PendingFeed item;
            bool overflow{};
            const bool has_item = TakePendingFeed(item, overflow);
            consumed += item.bytes.size() - item.offset;
            if (!has_item && !overflow)
                break;
            processed = true;
            ++items;
            if (overflow) {
                command_tracker.Suspend();
                client_requires_remote_line = true;
                completion_utf8_remaining = 0;
                output_codec.Reset();
                // 丢掉原始字节会破坏半条ANSI/OSC和多字节字符。CAN取消旧控制串，
                // 不清屏/不清历史；同一轮洪泛只提示一次，避免提示本身再次刷屏。
                FeedUtf8OnUiThread("\x18");
                if (scope.lifetime.expired())
                    return consumed;
                if (!feed_overflow_reported) {
                    feed_overflow_reported = true;
                    FeedUtf8OnUiThread("\r\n[SLink：终端输出过快，"
                                       "已丢弃最早的待绘制数据以限制内存占用。]\r\n");
                    if (scope.lifetime.expired())
                        return consumed;
                }
            }
            if (!has_item)
                break;
            if (item.kind == FeedKind::encoding_switch) {
                ClearCompletion();
                command_tracker.Suspend();
                completion_utf8_remaining = 0;
                model.discard_incomplete_text();
                // SetEncoding 会清掉旧字符集未完成的尾部。事件与传输数据使用同一
                // 队列排序，因此切换不会反向影响已经到达的旧编码字节。
                output_codec.SetEncoding(item.encoding);
                auto callback = transport_encoding_callback;
                if (callback)
                    callback();
                if (scope.lifetime.expired())
                    return consumed;
            } else {
                const auto bytes = std::string_view(item.bytes).substr(item.offset);
                if (item.kind == FeedKind::utf8) {
                    FeedUtf8OnUiThread(bytes);
                } else {
                    // 编码事件与字节保持原始顺序，即使跨多个时间片也不能串编码。
                    output_codec.SetEncoding(item.encoding);
                    if (std::string decoded = output_codec.DecodeTransport(bytes); !decoded.empty())
                        FeedUtf8OnUiThread(decoded, true);
                }
            }
            if (scope.lifetime.expired())
                return consumed;
            if (std::chrono::steady_clock::now() >= deadline)
                break;
        }

        if (processed && client_completion_enabled &&
            command_tracker.revision() != tracker_before && command_tracker.queryable())
            ScheduleCompletion();
        // 已累加真实damage，交给Windows合并WM_PAINT；不再每片强制UpdateWindow。
        return consumed;
    }

    void QueueEncodingSwitch(const terminal::TerminalEncoding encoding) {
        if (!hwnd) {
            (void)output.ChangeEncoding(encoding, false);
            return;
        }
        const bool on_ui_thread = GetCurrentThreadId() == ui_thread;
        const auto admission = output.ChangeEncoding(encoding);
        if (!admission.accepted)
            return;
        if (on_ui_thread) {
            ProcessPendingFeeds();
            return;
        }
        if (admission.notify && !PostMessageW(hwnd, kFeedMessage, 0, 0))
            output.NotificationFailed();
    }

    void QueueFeed(const FeedKind kind, const std::string_view bytes) {
        if (!hwnd || bytes.empty()) {
            return;
        }
        const bool on_ui_thread = GetCurrentThreadId() == ui_thread;
        terminal::TerminalOutputQueue::Admission admission;
        try {
            admission = output.Push(kind, bytes);
        } catch (...) {
            // Push已在自己的临界区撤销半次入队并标记重同步。这里只补UI通知；
            // 不能再清队列，否则会擦掉锁释放后其它生产者成功入队的新输出。
            if (!PostMessageW(hwnd, kFeedMessage, 0, 0))
                output.NotificationFailed();
            throw;
        }
        if (!admission.accepted)
            return;
        if (on_ui_thread) {
            ProcessPendingFeeds();
            return;
        }
        if (admission.notify && !PostMessageW(hwnd, kFeedMessage, 0, 0))
            output.NotificationFailed();
    }

    void ApplyTheme() {
        ClearCompletion();
        find_bar.ApplyTheme();
        DeleteObject(background_brush);
        background_brush = CreateSolidBrush(TerminalBackground());
        ReleaseBackBuffer();
        InvalidateRect(hwnd, nullptr, TRUE);
    }

    bool EnsureD2dResources() {
        if (!mono_formats[0]) {
            RecreateDirectWriteFormats();
        }
        return mono_formats[0] && cjk_formats[0];
    }

    void RecreateDirectWriteFormats() {
        IDWriteFactory* dwrite_factory = detail::SharedDWriteFactory();
        if (!dwrite_factory) {
            return;
        }
        for (IDWriteTextFormat*& format : mono_formats) {
            if (format) {
                format->Release();
                format = nullptr;
            }
        }
        for (IDWriteTextFormat*& format : cjk_formats) {
            if (format) {
                format->Release();
                format = nullptr;
            }
        }
        const float size =
            static_cast<float>(MulDiv(11, static_cast<int>(detail::WindowDpi(hwnd)), 72));
        for (int bold = 0; bold < 2; ++bold) {
            const DWRITE_FONT_WEIGHT weight =
                bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
            dwrite_factory->CreateTextFormat(L"Consolas",
                                             nullptr,
                                             weight,
                                             DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL,
                                             size,
                                             L"en-US",
                                             &mono_formats[bold]);
            dwrite_factory->CreateTextFormat(L"Microsoft YaHei UI",
                                             nullptr,
                                             weight,
                                             DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL,
                                             size,
                                             L"zh-CN",
                                             &cjk_formats[bold]);
        }
        for (IDWriteTextFormat* format :
             {mono_formats[0], mono_formats[1], cjk_formats[0], cjk_formats[1]}) {
            if (format) {
                format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                format->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM,
                                       static_cast<float>(cell_height),
                                       static_cast<float>(cell_height) * 0.78F);
            }
        }
    }

    bool EnsureBackBuffer(HDC reference, int width, int height) {
        width = std::max(1, width);
        height = std::max(1, height);
        if (buffer_dc && buffer_bitmap && buffer_width == width && buffer_height == height) {
            return true;
        }
        ReleaseBackBuffer();
        buffer_dc = CreateCompatibleDC(reference);
        if (!buffer_dc) {
            return false;
        }
        buffer_bitmap = CreateCompatibleBitmap(reference, width, height);
        if (!buffer_bitmap) {
            ReleaseBackBuffer();
            return false;
        }
        buffer_previous_bitmap = reinterpret_cast<HBITMAP>(SelectObject(buffer_dc, buffer_bitmap));
        buffer_width = width;
        buffer_height = height;
        return true;
    }

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            self = static_cast<Impl*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd = window;
            self->ui_thread = GetCurrentThreadId();
        }
        if (!self) {
            return DefWindowProcW(window, message, wparam, lparam);
        }
        switch (message) {
        case kOsc52ConfirmationMessage:
            self->ProcessOsc52Confirmation();
            return 0;
        case WM_CREATE:
            self->RecreateFont();
            (void)TerminalFeedScheduler::Current().Register(window, self->window_lifetime);
            return 0;
        case kScheduledFeedMessage:
            try {
                return static_cast<LRESULT>(self->ProcessPendingFeeds(true));
            } catch (...) {
                OutputDebugStringW(L"SLink: terminal output slice will be retried.\n");
                return 0;
            }
        case WM_SIZE:
            if (!self->host_move_depth) {
                const std::weak_ptr<int> lifetime = self->window_lifetime;
                self->ResizeModel(LOWORD(lparam), HIWORD(lparam));
                if (!lifetime.expired())
                    self->PlaceFindBar();
            }
            return 0;
        case WM_TIMER:
            if (wparam == kFeedContinueTimerId) {
                // KillTimer后可能仍有旧消息；空闲时不重新启动计时器。
                if (self->feed_timer_armed)
                    try {
                        self->ProcessPendingFeeds(true);
                    } catch (...) {
                        OutputDebugStringW(L"SLink: fallback output slice will be retried.\n");
                    }
                return 0;
            }
            if (wparam == kHiddenBufferTimerId) {
                // KillTimer 不移除已排队消息；旧回收消息不能释放刚重新显示/续租的画布。
                if (self->hidden_buffer_deadline != std::chrono::steady_clock::time_point{} &&
                    std::chrono::steady_clock::now() >= self->hidden_buffer_deadline) {
                    KillTimer(window, kHiddenBufferTimerId);
                    self->hidden_buffer_deadline = {};
                    if ((GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE) == 0)
                        self->ReleaseBackBuffer();
                }
                return 0;
            }
            if (wparam == kCompletionExpiryTimerId) {
                // 只撤销过期覆盖层，不在用户闲置时持续联网重验；下次输入再查询。
                self->ExpireCompletionCandidates();
                return 0;
            }
            if (wparam == kCompletionTimerId) {
                KillTimer(window, kCompletionTimerId);
                const std::weak_ptr<int> lifetime = self->window_lifetime;
                try {
                    auto callback = self->completion_query;
                    if (callback && self->CompletionAllowed())
                        callback(self->completion_revision);
                } catch (...) {
                    if (!lifetime.expired())
                        self->ClearCompletion();
                }
                return 0;
            }
            if (wparam == kResizeCommitTimerId) {
                self->CommitPendingPtyResize();
                return 0;
            }
            break;
        case WM_DPICHANGED_AFTERPARENT:
            if (self->host_move_depth) {
                self->host_move_dpi_pending = true;
                return 0;
            }
            self->RecreateFont();
            self->find_bar.ApplyTheme();
            self->PlaceFindBar();
            {
                const std::weak_ptr<int> lifetime = self->window_lifetime;
                self->ResizeFromClient();
                if (!lifetime.expired())
                    InvalidateRect(window, nullptr, TRUE);
            }
            return 0;
        case WM_PAINT:
            self->Paint();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_GETDLGCODE:
            return DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_WANTARROWS;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (self->OnKeyDown(wparam, (lparam & (LPARAM{1} << 30)) != 0)) {
                return 0;
            }
            break;
        case WM_CHAR:
            self->OnCharacter(static_cast<wchar_t>(wparam));
            return 0;
        case WM_SYSCHAR:
            self->OnSystemCharacter(static_cast<wchar_t>(wparam));
            return 0;
        case WM_SETFOCUS:
            self->ScheduleCompletion();
            InvalidateRect(window, nullptr, FALSE);
            break;
        case WM_KILLFOCUS:
            self->ClearCompletion();
            InvalidateRect(window, nullptr, FALSE);
            break;
        case WM_IME_STARTCOMPOSITION:
            self->ime_composing = true;
            self->ClearCompletion();
            break;
        case WM_IME_ENDCOMPOSITION:
            self->ime_composing = false;
            self->ScheduleCompletion();
            break;
        case WM_IME_COMPOSITION:
            if (lparam & GCS_RESULTSTR) {
                self->OnImeResult();
                return 0;
            }
            break;
        case WM_MOUSEWHEEL: {
            POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ScreenToClient(window, &point);
            self->OnMouseWheel(
                GET_WHEEL_DELTA_WPARAM(wparam), point.x, point.y, GET_KEYSTATE_WPARAM(wparam));
        }
            return 0;
        case WM_LBUTTONDOWN:
            if (self->completion_list_open) {
                const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                const auto bounds = self->CompletionPopupBounds();
                if (PtInRect(&bounds, point) && self->HasVisibleSuggestion()) {
                    try {
                        self->SelectCompletionCandidate(static_cast<std::size_t>(
                            (point.y - bounds.top) / self->CompletionRowHeight()));
                        (void)self->AcceptCompletion();
                    } catch (...) {
                        self->ClearCompletion();
                    }
                    return 0;
                }
            }
            self->ClearCompletion();
            SetFocus(window);
            {
                const std::weak_ptr<int> lifetime = self->window_lifetime;
                if (self->BeginRemoteMouse(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))) {
                    if (!lifetime.expired())
                        SetCapture(window);
                    return 0;
                }
            }
            SetCapture(window);
            self->selecting = true;
            self->selection_has_extent = false;
            self->selection_anchor_pixel = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            self->selection_start =
                self->PointFromMouse(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            self->selection_end = self->selection_start;
            self->selection_history_revision = self->State().scrollback_head_revision();
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
            if (self->OnRemoteMouseMove(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))) {
                return 0;
            }
            if (self->selecting) {
                const int x = GET_X_LPARAM(lparam);
                const int y = GET_Y_LPARAM(lparam);
                self->selection_has_extent = self->selection_has_extent ||
                                             x != self->selection_anchor_pixel.x ||
                                             y != self->selection_anchor_pixel.y;
                self->selection_end = self->PointFromMouse(x, y);
                InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (self->EndRemoteMouse(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))) {
                ReleaseCapture();
                return 0;
            }
            if (self->selecting) {
                self->selecting = false;
                const int x = GET_X_LPARAM(lparam);
                const int y = GET_Y_LPARAM(lparam);
                self->selection_has_extent = self->selection_has_extent ||
                                             x != self->selection_anchor_pixel.x ||
                                             y != self->selection_anchor_pixel.y;
                self->selection_end = self->PointFromMouse(x, y);
                ReleaseCapture();
                InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        case WM_MBUTTONDOWN:
        case WM_RBUTTONDOWN:
            SetFocus(window);
            if (self->RemoteMouseButton(message == WM_MBUTTONDOWN ? 1 : 2,
                                        GET_X_LPARAM(lparam),
                                        GET_Y_LPARAM(lparam),
                                        false)) {
                return 0;
            }
            break;
        case WM_MBUTTONUP:
        case WM_RBUTTONUP:
            if (self->RemoteMouseButton(message == WM_MBUTTONUP ? 1 : 2,
                                        GET_X_LPARAM(lparam),
                                        GET_Y_LPARAM(lparam),
                                        true)) {
                return 0;
            }
            break;
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            return TRUE;
        case kFeedMessage: {
            // UI直接Feed可能已消费第一包并安排续处理；忽略那条迟到的初始唤醒。
            if (!self->feed_timer_armed && !TerminalFeedScheduler::Current().Request(window))
                try {
                    self->ProcessPendingFeeds(true);
                } catch (...) {
                    OutputDebugStringW(L"SLink: output wake will be retried.\n");
                }
            return 0;
        }
        case WM_NCDESTROY:
            TerminalFeedScheduler::Current().Remove(window);
            self->window_lifetime.reset();
            std::vector<terminal::TerminalEvent>{}.swap(self->pending_osc52);
            self->pending_osc52_bytes = 0;
            self->osc52_confirmation_posted = false;
            self->osc52_callback = {};
            KillTimer(window, kResizeCommitTimerId);
            KillTimer(window, kHiddenBufferTimerId);
            KillTimer(window, kFeedContinueTimerId);
            self->hidden_buffer_deadline = {};
            self->feed_timer_armed = false;
            self->ClearCompletion();
            self->completion_query = {};
            self->pending_pty_resize.reset();
            self->host_move_depth = 0;
            self->host_move_restore_focus = false;
            self->host_move_dpi_pending = false;
            self->output.Shutdown();
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            self->hwnd = nullptr;
            break;
        default:
            break;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    static bool Register(HINSTANCE instance) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = &WindowProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
        // 画布自己按当前主题完整绘制，窗口类不持有可能在切换主题后过期的背景刷。
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kTerminalControlClass;
        const ATOM atom = RegisterClassExW(&wc);
        return atom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    void RecreateFont() {
        ClearCompletion();
        font_dpi = detail::WindowDpi(hwnd);
        DeleteObject(font);
        DeleteObject(cjk_font);
        LOGFONTW description{};
        description.lfHeight = -MulDiv(11, static_cast<int>(detail::WindowDpi(hwnd)), 72);
        description.lfWeight = FW_NORMAL;
        description.lfQuality = CLEARTYPE_QUALITY;
        description.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
        wcscpy_s(description.lfFaceName, L"Consolas");
        font = CreateFontIndirectW(&description);
        description.lfPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
        wcscpy_s(description.lfFaceName, L"Microsoft YaHei UI");
        cjk_font = CreateFontIndirectW(&description);

        HDC dc = GetDC(hwnd);
        const HFONT previous = reinterpret_cast<HFONT>(SelectObject(dc, font));
        SIZE size{};
        GetTextExtentPoint32W(dc, L"M", 1, &size);
        TEXTMETRICW metrics{};
        GetTextMetricsW(dc, &metrics);
        cell_width = std::max(1L, size.cx);
        cell_height = std::max(1L, metrics.tmHeight + metrics.tmExternalLeading);
        SelectObject(dc, previous);
        ReleaseDC(hwnd, dc);
        // 保持启动时加载字体，但不再先Ensure创建一遍后又立刻重复创建。
        RecreateDirectWriteFormats();
    }

    const terminal::TerminalBuffer& State() const noexcept {
#ifdef SLINK_USE_LIBVTERM
        return model.fallback_state();
#else
        return model;
#endif
    }

    std::size_t HistorySize() const noexcept {
        return State().scrollback_line_count();
    }

    const std::deque<terminal::TerminalLine>& History() const noexcept {
        return State().scrollback();
    }

    std::size_t RowCount() const noexcept {
        return model.rows();
    }

    std::size_t ColumnCount() const noexcept {
        return model.columns();
    }

    bool BracketedPaste() const noexcept {
        return State().bracketed_paste_enabled();
    }

    std::size_t ViewStart() const noexcept {
        const std::size_t history = HistorySize();
        return history >= view_offset ? history - view_offset : 0;
    }

    const terminal::TerminalLine* LineAt(std::size_t absolute_line) const {
        const std::size_t history = HistorySize();
        if (absolute_line < history) {
            return &History()[absolute_line];
        }
        const std::size_t screen_row = absolute_line - history;
        const auto& screen = model.screen();
        return screen_row < screen.size() ? &screen[screen_row] : nullptr;
    }

    bool IsSelected(std::size_t line, std::size_t column) const {
        if (!selection_has_extent || !selection_start || !selection_end ||
            selection_history_revision != State().scrollback_head_revision()) {
            return false;
        }
        TextPoint begin = *selection_start;
        TextPoint end = *selection_end;
        if (end.line < begin.line || (end.line == begin.line && end.column < begin.column)) {
            std::swap(begin, end);
        }
        if (line < begin.line || line > end.line) {
            return false;
        }
        if (begin.line == end.line) {
            return column >= begin.column && column <= end.column;
        }
        if (line == begin.line) {
            return column >= begin.column;
        }
        if (line == end.line) {
            return column <= end.column;
        }
        return true;
    }

    void Paint() {
        core::PerfScope timing("terminal_paint");
        if (!EnsureD2dResources() || !mono_formats[0] || !cjk_formats[0]) {
            PaintGdi();
            return;
        }
        model.synchronize_cursor_row();
        PAINTSTRUCT paint{};
        HDC window_dc = BeginPaint(hwnd, &paint);
        RECT client{};
        GetClientRect(hwnd, &client);
        const bool new_buffer =
            !buffer_bitmap || buffer_width != client.right || buffer_height != client.bottom;
        if (!EnsureBackBuffer(window_dc, client.right, client.bottom)) {
            EndPaint(hwnd, &paint);
            return;
        }
        const RECT dirty = new_buffer ? client : paint.rcPaint;
        // Render the complete terminal into an off-screen bitmap. Readline
        // repeatedly shifts a suffix by one cell while Backspace/Delete is
        // held; clearing and drawing directly on the window exposes those
        // intermediate frames and can leave the old final glyph behind.
        FillRect(buffer_dc, &dirty, background_brush);
        const detail::SharedDcRenderContext context =
            detail::BindSharedDcRenderTarget(buffer_dc, client);
        if (!context) {
            EndPaint(hwnd, &paint);
            return;
        }
        ID2D1DCRenderTarget* render_target = context.target;
        ID2D1SolidColorBrush* d2d_brush = context.brush;
        render_target->BeginDraw();
        render_target->SetTransform(D2D1::Matrix3x2F::Identity());
        render_target->PushAxisAlignedClip(D2D1::RectF(static_cast<float>(dirty.left),
                                                       static_cast<float>(dirty.top),
                                                       static_cast<float>(dirty.right),
                                                       static_cast<float>(dirty.bottom)),
                                           D2D1_ANTIALIAS_MODE_ALIASED);
        const COLORREF terminal_background = TerminalBackground();
        d2d_brush->SetColor(D2D1::ColorF(GetRValue(terminal_background) / 255.0F,
                                         GetGValue(terminal_background) / 255.0F,
                                         GetBValue(terminal_background) / 255.0F));
        render_target->FillRectangle(D2D1::RectF(static_cast<float>(dirty.left),
                                                 static_cast<float>(dirty.top),
                                                 static_cast<float>(dirty.right),
                                                 static_cast<float>(dirty.bottom)),
                                     d2d_brush);

        const std::size_t start = ViewStart();
        const std::size_t first_row =
            static_cast<std::size_t>(std::max(0L, dirty.top) / cell_height);
        const std::size_t last_row = std::min(
            RowCount(),
            static_cast<std::size_t>((std::max(0L, dirty.bottom) + cell_height - 1) / cell_height));

        // 第一遍只绘制背景。中文等宽字符会跨两个终端列，若在同一循环中交替绘制
        // “背景、字形”，后续单元格的背景可能覆盖前一个字形的右侧像素，选区背景下
        // 尤其明显。先完成整屏背景，再绘制所有字形，可确保宽字符不会被后续背景擦除。
        for (std::size_t row = first_row; row < last_row; ++row) {
            const std::size_t absolute_line = start + row;
            const terminal::TerminalLine* line = LineAt(absolute_line);
            if (!line) {
                continue;
            }
            const std::size_t visible_columns = std::min(ColumnCount(), line->cells.size());
            for (std::size_t column = 0; column < visible_columns; ++column) {
                const terminal::TerminalCell& cell = line->cells[column];
                // A width-zero cell is the continuation half of the wide
                // glyph immediately to its left. The leading cell already
                // paints both columns. Painting this cell's background would
                // erase the right half of the glyph.
                if (cell.width == 0) {
                    continue;
                }
                COLORREF foreground =
                    ResolveColor(cell.attributes.foreground, TerminalForeground());
                COLORREF background = ResolveColor(cell.attributes.background, terminal_background);
                if (cell.attributes.inverse) {
                    std::swap(foreground, background);
                }
                if (IsSelected(absolute_line, column)) {
                    background = TerminalSelectionBackground();
                }
                const float left = static_cast<float>(column * cell_width);
                const float top = static_cast<float>(row * cell_height);
                const int display_columns =
                    std::max(std::max<int>(1, cell.width), NeedsCjkFont(cell.codepoint) ? 2 : 1);
                const float right = static_cast<float>((column + display_columns) * cell_width);
                const float bottom = static_cast<float>((row + 1) * cell_height);
                const D2D1_RECT_F cell_rect = D2D1::RectF(left, top, right, bottom);
                if (background != terminal_background) {
                    d2d_brush->SetColor(D2D1::ColorF(GetRValue(background) / 255.0F,
                                                     GetGValue(background) / 255.0F,
                                                     GetBValue(background) / 255.0F));
                    render_target->FillRectangle(cell_rect, d2d_brush);
                }
            }
        }

        // 第二遍只绘制文字和装饰线，背景已经稳定，不再有后绘制背景覆盖宽字形的问题。
        for (std::size_t row = first_row; row < last_row; ++row) {
            const std::size_t absolute_line = start + row;
            const terminal::TerminalLine* line = LineAt(absolute_line);
            if (!line) {
                continue;
            }
            const std::size_t visible_columns = std::min(ColumnCount(), line->cells.size());
            for (std::size_t column = 0; column < visible_columns; ++column) {
                const terminal::TerminalCell& cell = line->cells[column];
                if (cell.width == 0) {
                    continue;
                }
                COLORREF foreground =
                    ResolveColor(cell.attributes.foreground, TerminalForeground());
                COLORREF background = ResolveColor(cell.attributes.background, terminal_background);
                if (cell.attributes.inverse) {
                    std::swap(foreground, background);
                }
                if (IsSelected(absolute_line, column)) {
                    foreground = TerminalSelectionForeground();
                }
                const float left = static_cast<float>(column * cell_width);
                const float top = static_cast<float>(row * cell_height);
                const int display_columns =
                    std::max(std::max<int>(1, cell.width), NeedsCjkFont(cell.codepoint) ? 2 : 1);
                const float right = static_cast<float>((column + display_columns) * cell_width);
                const float bottom = static_cast<float>((row + 1) * cell_height);
                const D2D1_RECT_F cell_rect = D2D1::RectF(left, top, right, bottom);
                const std::wstring text = CodepointText(cell.codepoint);
                if (!text.empty() && cell.codepoint != U' ') {
                    const int bold = cell.attributes.bold ? 1 : 0;
                    IDWriteTextFormat* format =
                        NeedsCjkFont(cell.codepoint) ? cjk_formats[bold] : mono_formats[bold];
                    d2d_brush->SetColor(D2D1::ColorF(GetRValue(foreground) / 255.0F,
                                                     GetGValue(foreground) / 255.0F,
                                                     GetBValue(foreground) / 255.0F));
                    render_target->DrawTextW(text.c_str(),
                                             static_cast<UINT32>(text.size()),
                                             format,
                                             cell_rect,
                                             d2d_brush,
                                             D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
                if (cell.attributes.underline) {
                    d2d_brush->SetColor(D2D1::ColorF(GetRValue(foreground) / 255.0F,
                                                     GetGValue(foreground) / 255.0F,
                                                     GetBValue(foreground) / 255.0F));
                    render_target->DrawLine(D2D1::Point2F(left, bottom - 2.0F),
                                            D2D1::Point2F(right, bottom - 2.0F),
                                            d2d_brush,
                                            1.0F);
                }
            }
        }
        DrawCompletion(render_target, d2d_brush);
        if (view_offset == 0 && model.cursor().visible && GetFocus() == hwnd) {
            const terminal::CursorPosition cursor = model.cursor();
            d2d_brush->SetColor(D2D1::ColorF(0x5ccf82));
            render_target->FillRectangle(
                D2D1::RectF(static_cast<float>(cursor.column * cell_width),
                            static_cast<float>(cursor.row * cell_height + cell_height - 2),
                            static_cast<float>((cursor.column + 1) * cell_width),
                            static_cast<float>((cursor.row + 1) * cell_height)),
                d2d_brush);
        }
        render_target->PopAxisAlignedClip();
        const HRESULT result = render_target->EndDraw();
        if (SUCCEEDED(result)) {
            DrawCompletionList();
            BitBlt(window_dc,
                   dirty.left,
                   dirty.top,
                   dirty.right - dirty.left,
                   dirty.bottom - dirty.top,
                   buffer_dc,
                   dirty.left,
                   dirty.top,
                   SRCCOPY);
        } else if (result == D2DERR_RECREATE_TARGET) {
            detail::ResetSharedDcRenderTarget();
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        EndPaint(hwnd, &paint);
    }

    void PaintGdi() {
        model.synchronize_cursor_row();
        PAINTSTRUCT paint{};
        HDC window_dc = BeginPaint(hwnd, &paint);
        RECT client{};
        GetClientRect(hwnd, &client);
        if (!EnsureBackBuffer(window_dc, client.right, client.bottom)) {
            EndPaint(hwnd, &paint);
            return;
        }
        HFONT previous_font = reinterpret_cast<HFONT>(SelectObject(buffer_dc, font));
        HFONT active_font = font;
        FillRect(buffer_dc, &client, background_brush);
        SetBkMode(buffer_dc, OPAQUE);
        const COLORREF terminal_background = TerminalBackground();

        const std::size_t start = ViewStart();
        const std::size_t visible_rows = std::min(
            RowCount(), static_cast<std::size_t>(std::max(0L, client.bottom) / cell_height));

        // GDI 备用路径同样先画完背景，避免 ETO_OPAQUE 在后续单元格中擦掉宽字形。
        for (std::size_t row = 0; row < visible_rows; ++row) {
            const std::size_t absolute_line = start + row;
            const terminal::TerminalLine* line = LineAt(absolute_line);
            if (!line) {
                continue;
            }
            const std::size_t visible_columns = std::min(ColumnCount(), line->cells.size());
            for (std::size_t column = 0; column < visible_columns; ++column) {
                const terminal::TerminalCell& cell = line->cells[column];
                if (cell.width == 0) {
                    continue;
                }
                COLORREF foreground =
                    ResolveColor(cell.attributes.foreground, TerminalForeground());
                COLORREF cell_background =
                    ResolveColor(cell.attributes.background, terminal_background);
                if (cell.attributes.inverse) {
                    std::swap(foreground, cell_background);
                }
                if (IsSelected(absolute_line, column)) {
                    cell_background = TerminalSelectionBackground();
                }
                if (cell_background == terminal_background) {
                    continue;
                }
                const int display_columns =
                    std::max(std::max<int>(1, cell.width), NeedsCjkFont(cell.codepoint) ? 2 : 1);
                RECT cell_rect{static_cast<LONG>(column * cell_width),
                               static_cast<LONG>(row * cell_height),
                               static_cast<LONG>((column + display_columns) * cell_width),
                               static_cast<LONG>((row + 1) * cell_height)};
                HBRUSH brush = CreateSolidBrush(cell_background);
                FillRect(buffer_dc, &cell_rect, brush);
                DeleteObject(brush);
            }
        }

        SetBkMode(buffer_dc, TRANSPARENT);
        for (std::size_t row = 0; row < visible_rows; ++row) {
            const std::size_t absolute_line = start + row;
            const terminal::TerminalLine* line = LineAt(absolute_line);
            if (!line) {
                continue;
            }
            const std::size_t visible_columns = std::min(ColumnCount(), line->cells.size());
            for (std::size_t column = 0; column < visible_columns; ++column) {
                const terminal::TerminalCell& cell = line->cells[column];
                if (cell.width == 0 || cell.codepoint == U' ') {
                    continue;
                }
                COLORREF foreground =
                    ResolveColor(cell.attributes.foreground, TerminalForeground());
                COLORREF cell_background =
                    ResolveColor(cell.attributes.background, terminal_background);
                if (cell.attributes.inverse) {
                    std::swap(foreground, cell_background);
                }
                if (IsSelected(absolute_line, column)) {
                    foreground = TerminalSelectionForeground();
                }
                HFONT desired_font = NeedsCjkFont(cell.codepoint) && cjk_font ? cjk_font : font;
                if (desired_font != active_font) {
                    SelectObject(buffer_dc, desired_font);
                    active_font = desired_font;
                }
                SetTextColor(buffer_dc, foreground);
                const int display_columns =
                    std::max(std::max<int>(1, cell.width), NeedsCjkFont(cell.codepoint) ? 2 : 1);
                RECT cell_rect{static_cast<LONG>(column * cell_width),
                               static_cast<LONG>(row * cell_height),
                               static_cast<LONG>((column + display_columns) * cell_width),
                               static_cast<LONG>((row + 1) * cell_height)};
                const std::wstring text = CodepointText(cell.codepoint);
                ExtTextOutW(buffer_dc,
                            cell_rect.left,
                            cell_rect.top,
                            ETO_CLIPPED,
                            &cell_rect,
                            text.c_str(),
                            static_cast<UINT>(text.size()),
                            nullptr);
            }
        }
        DrawCompletionGdi();
        if (view_offset == 0 && model.cursor().visible && GetFocus() == hwnd) {
            const terminal::CursorPosition cursor = model.cursor();
            RECT caret{static_cast<LONG>(cursor.column * cell_width),
                       static_cast<LONG>(cursor.row * cell_height + cell_height - 2),
                       static_cast<LONG>((cursor.column + 1) * cell_width),
                       static_cast<LONG>((cursor.row + 1) * cell_height)};
            FillRect(buffer_dc, &caret, caret_brush);
        }
        DrawCompletionList();
        BitBlt(window_dc, 0, 0, client.right, client.bottom, buffer_dc, 0, 0, SRCCOPY);
        SelectObject(buffer_dc, previous_font);
        EndPaint(hwnd, &paint);
    }

    void ResizeFromClient() {
        RECT client{};
        GetClientRect(hwnd, &client);
        ResizeModel(client.right, client.bottom);
    }

    void BeginHostMove() noexcept {
        if (!hwnd || host_move_depth++ != 0)
            return;
        ++host_move_revision;
        // KillTimer不撤回已经排队的消息，CommitPendingPtyResize也会检查moving。
        KillTimer(hwnd, kResizeCommitTimerId);
        pending_pty_resize.reset();
        ClearCompletion();
        try {
            if (find_bar.visible())
                find_bar.Hide(false); // 只隐藏窗口，查询文本、大小写条件和当前选区都不清空。
        } catch (...) {}
        if (GetCapture() == hwnd) {
            selecting = false;
            ReleaseCapture();
        }
        if (ime_composing) {
            // 迁移可改变输入上下文；仅取消未确认的预编辑串，不发送任何额外终端字节。
            if (const HIMC context = ImmGetContext(hwnd)) {
                ImmNotifyIME(context, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
                ImmReleaseContext(hwnd, context);
            }
            ime_composing = false;
        }
    }

    void EndHostMove(bool restore_focus) noexcept {
        if (!host_move_depth)
            return;
        host_move_restore_focus |= restore_focus;
        if (--host_move_depth)
            return;
        const bool focus = std::exchange(host_move_restore_focus, false);
        if (!hwnd)
            return;
        const HWND window = hwnd;
        const std::weak_ptr<int> lifetime = window_lifetime;
        try {
            if (std::exchange(host_move_dpi_pending, false) ||
                font_dpi != detail::WindowDpi(window)) {
                RecreateFont();
                find_bar.ApplyTheme();
            }
            PlaceFindBar();
        } catch (...) {
            OutputDebugStringW(L"SLink: terminal host move layout update was deferred.\n");
        }
        try {
            // 次要查找条布局失败不能阻止最终PTY大小提交；两部分独立收尾。
            ResizeFromClient();
            if (lifetime.expired())
                return;
            CommitPendingPtyResize();
        } catch (...) {
            OutputDebugStringW(L"SLink: terminal host move resize callback failed.\n");
        }
        // Resize回调可以关闭标签，不能越过该回调继续使用已经销毁的Impl。
        if (lifetime.expired())
            return;
        ReleaseBackBuffer();
        InvalidateRect(window, nullptr, FALSE);
        if (focus && IsWindowVisible(window))
            SetFocus(window);
        ScheduleCompletion();
        ScheduleOsc52Confirmation();
    }

    void ResizeModel(int width, int height) {
        const std::weak_ptr<int> lifetime = window_lifetime;
        if (host_move_depth)
            return;
        ClearCompletion();
        if (cell_width <= 0 || cell_height <= 0) {
            return;
        }
        // Layout changes can briefly collapse a terminal control to a few
        // pixels while its parent window or split geometry is being updated.
        // Sending that transient 1-column size to the remote PTY makes shells
        // reflow their output into one-character lines. Keep the last stable
        // grid until the control is large enough to be a usable terminal.
        constexpr std::size_t kMinimumStableColumns = 8;
        constexpr std::size_t kMinimumStableRows = 2;
        if (width < cell_width * static_cast<int>(kMinimumStableColumns) ||
            height < cell_height * static_cast<int>(kMinimumStableRows)) {
            return;
        }
        const std::size_t columns = std::max<std::size_t>(
            kMinimumStableColumns, static_cast<std::size_t>(std::max(0, width) / cell_width));
        const std::size_t rows = std::max<std::size_t>(
            kMinimumStableRows, static_cast<std::size_t>(std::max(0, height) / cell_height));
        const std::pair requested_size{rows, columns};
        if (rows == RowCount() && columns == ColumnCount()) {
            // The window may return to its original grid before the debounce
            // timer fires. In that case the queued intermediate size must not
            // be sent to the PTY after resizing has already finished.
            if (pending_pty_resize && *pending_pty_resize != requested_size) {
                KillTimer(hwnd, kResizeCommitTimerId);
                pending_pty_resize.reset();
            }
            return;
        }
        if (resize_callback) {
            // Keep the local libvterm grid and the remote PTY at the same size.
            // Resizing libvterm on every WM_SIZE while the PTY still uses the
            // old dimensions repeatedly reflows the same ANSI cells and can
            // turn styled blanks into visible colour blocks. The client area
            // itself is still repainted immediately; only grid reflow waits
            // for the final, debounced size.
            pending_pty_resize = requested_size;
            KillTimer(hwnd, kResizeCommitTimerId);
            if (SetTimer(hwnd, kResizeCommitTimerId, kResizeCommitDelayMs, nullptr) == 0) {
                CommitPendingPtyResize();
                if (lifetime.expired())
                    return;
            }
        } else {
            // 重排后旧的物理行列不再对应原文字，不能保留选区去复制另一段内容。
            selection_start.reset();
            selection_end.reset();
            selection_has_extent = selecting = false;
            model.resize(rows, columns);
            view_offset = std::min(view_offset, HistorySize());
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void CommitPendingPtyResize() {
        if (hwnd) {
            KillTimer(hwnd, kResizeCommitTimerId);
        }
        if (host_move_depth || !pending_pty_resize) {
            return;
        }
        const auto [rows, columns] = *pending_pty_resize;
        pending_pty_resize.reset();
        command_tracker.Suspend();
        ClearCompletion();
        ++model_generation;
        selection_start.reset();
        selection_end.reset();
        selection_has_extent = selecting = false;
        model.resize(rows, columns);
        view_offset = std::min(view_offset, HistorySize());
        const HWND window = hwnd;
        const std::weak_ptr<int> lifetime = window_lifetime;
        auto callback = resize_callback;
        if (callback)
            callback(rows, columns);
        if (!lifetime.expired())
            InvalidateRect(window, nullptr, FALSE);
    }

    void FeedUtf8OnUiThread(std::string_view bytes, bool remote_source = false) {
        const std::weak_ptr<int> lifetime = window_lifetime;
        struct SourceScope {
            Impl& self;
            bool previous;
            bool remote;
            std::weak_ptr<int> lifetime;
            ~SourceScope() {
                if (lifetime.expired())
                    return;
                // 控制串可跨多次Feed完成；任一内部片段都污染整帧，不能只根据
                // 最后一个BEL/ST来自远端就接收。混源piece内其余报告也保守丢弃。
                if (!self.State().control_sequence_incomplete())
                    self.directory_report_source_tainted = false;
                else if (!remote)
                    self.directory_report_source_tainted = true;
                self.processing_transport_output = previous;
            }
        } source{*this, processing_transport_output, remote_source, lifetime};
        if (!remote_source && State().control_sequence_incomplete())
            directory_report_source_tainted = true;
        processing_transport_output = remote_source;
        if (!bytes.empty())
            ClearCompletion(false);
        if (!remote_source) {
            command_tracker.Suspend(terminal::ClientCompletionReason::InternalOutput);
            client_requires_remote_line = true;
        }
        // 在换行边界核对，避免一个包中的“命令回显＋大量输出＋新提示符”覆盖回显证据。
        while (!bytes.empty()) {
            const auto newline = bytes.find('\n');
            const auto count = newline == std::string_view::npos ? bytes.size() : newline + 1;
            const auto piece = bytes.substr(0, count);
            const auto history_revision = State().scrollback_head_revision();
            model.feed(piece);
            if (history_revision != State().scrollback_head_revision()) {
                selection_start.reset();
                selection_end.reset();
                selection_has_extent = selecting = false;
                if (GetCapture() == hwnd)
                    ReleaseCapture();
            }
            ++model_generation;
            if (remote_source && piece.ends_with('\n'))
                client_requires_remote_line = false;
            for (const auto byte : piece) {
                const auto value = static_cast<unsigned char>(byte);
                if (value < 0x80) {
                    if (completion_utf8_remaining)
                        command_tracker.Suspend();
                    completion_utf8_remaining = 0;
                } else if ((value & 0xC0) == 0x80) {
                    if (completion_utf8_remaining)
                        --completion_utf8_remaining;
                    else
                        command_tracker.Suspend();
                } else {
                    if (completion_utf8_remaining)
                        command_tracker.Suspend();
                    if (value >= 0xC2 && value <= 0xDF)
                        completion_utf8_remaining = 1;
                    else if (value >= 0xE0 && value <= 0xEF)
                        completion_utf8_remaining = 2;
                    else if (value >= 0xF0 && value <= 0xF4)
                        completion_utf8_remaining = 3;
                    else {
                        completion_utf8_remaining = 0;
                        command_tracker.Suspend();
                    }
                }
            }
            if (remote_source && client_completion_enabled && !client_requires_remote_line &&
                !completion_utf8_remaining && !output_codec.has_pending_input() &&
                !State().control_sequence_incomplete()) {
                model.synchronize_cursor_row();
                try {
                    command_tracker.Observe(model.screen(),
                                            model.cursor(),
                                            State().alternate_screen_active(),
                                            State().mouse_mode() != terminal::MouseMode::None);
                    if (auto submitted = command_tracker.TakeSubmittedCommand(); submitted) {
                        auto context_callback = submitted_command_context;
                        auto callback = submitted_command;
                        if (context_callback)
                            context_callback(std::move(*submitted));
                        else if (callback)
                            callback(std::move(submitted->command));
                        if (lifetime.expired())
                            return;
                    }
                } catch (...) {
                    if (lifetime.expired())
                        return;
                    command_tracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
                    client_requires_remote_line = true;
                    OutputDebugStringW(L"SLink: client command observation was suspended.\n");
                }
            }
            bytes.remove_prefix(count);
        }
#ifdef SLINK_USE_LIBVTERM
        model.synchronize_cursor_row();
        const auto damage = model.take_damage();
#endif
        if (!remote_source) {
            // 本地状态行若已结束在全新空行，下一次远端输出可从空白开始建立命令区。
            // 否则不能把本地打印的仿提示符、再加一段远端回显，误拼成远端命令。
            const auto cursor = model.cursor();
            if (cursor.row < model.screen().size() && cursor.column == 0 &&
                std::all_of(
                    model.screen()[cursor.row].cells.begin(),
                    model.screen()[cursor.row].cells.end(),
                    [](const auto& cell) {
                        return cell.width == 1 && (cell.codepoint == 0 || cell.codepoint == U' ');
                    }))
                client_requires_remote_line = false;
        }
        if (auto response = model.take_output(); !response.empty()) {
            // Protocol replies generated by the terminal model are not user
            // input and must not pull a user away from scrollback history.
            EmitProtocolBytes(response, false);
            if (lifetime.expired())
                return;
        }
        view_offset = std::min(view_offset, HistorySize());
        ReportCompletionReason();
#ifdef SLINK_USE_LIBVTERM
        if (view_offset == 0 && !damage.full) {
            RECT client{};
            GetClientRect(hwnd, &client);
            for (const auto row : damage.rows) {
                const LONG top = static_cast<LONG>(row * cell_height);
                RECT changed{client.left, top, client.right, top + cell_height};
                InvalidateRect(hwnd, &changed, FALSE);
            }
            return;
        }
#endif
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void EmitProtocolBytes(std::string_view bytes, bool reveal_current_line = true) {
        if (input_callback && !bytes.empty()) {
            if (reveal_current_line && view_offset != 0) {
                view_offset = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            try {
                auto callback = input_callback;
                (void)callback({bytes, TerminalInputOrigin::Protocol});
            } catch (...) {
                OutputDebugStringW(L"SLink: protocol input was not accepted.\n");
            }
        }
    }

    bool EmitUserBytes(std::string_view bytes,
                       bool reveal_current_line = true,
                       std::wstring_view text = {}) {
        if (input_callback && !bytes.empty()) {
            const std::weak_ptr<int> lifetime = window_lifetime;
            // Ctrl+C必须立刻进入SSH/ConPTY输入队列，绝不能先解析最多2MiB的输出。
            // 普通输入只允许一个有预算的小片；有积压时停用当前行补全，不能把旧屏幕
            // 当作权威提示符（例如尚未解析到的密码提示）继续记录用户输入。
            if (bytes != std::string_view("\x03", 1))
                ProcessPendingFeeds();
            if (lifetime.expired())
                return false;
            const bool output_pending = HasPendingFeeds() || processing_feeds;
            ClearCompletion();
            bool queued{};
            try {
                // 认证等回调允许泵消息并关闭标签。局部副本保持回调自身有效；返回
                // 后只检查独立的弱标记，不能再解引用已经销毁的Impl。
                auto callback = input_callback;
                if (callback)
                    queued = callback({bytes, TerminalInputOrigin::User});
            } catch (...) {
                OutputDebugStringW(L"SLink: user input was not accepted.\n");
            }
            if (lifetime.expired())
                return queued;
            if (!queued) {
                command_tracker.Suspend(terminal::ClientCompletionReason::InputRejected);
                ReportCompletionReason();
                return false;
            }
            if (client_completion_enabled && output_pending) {
                command_tracker.Suspend();
                client_requires_remote_line = true;
            } else if (client_completion_enabled) {
                using Kind = terminal::ClientCommandInputKind;
                auto kind = Kind::Unsupported;
                if (!text.empty())
                    kind = Kind::Text;
                else if (bytes == "\r" || bytes == "\n")
                    kind = Kind::Submit;
                else if (bytes == "\x7f" || bytes == "\b")
                    kind = Kind::Backspace;
                else if (bytes == "\x1b[D" || bytes == "\x1bOD")
                    kind = Kind::Left;
                else if (bytes == "\x1b[C" || bytes == "\x1bOC")
                    kind = Kind::Right;
                else if (bytes == "\x1b[H" || bytes == "\x1bOH")
                    kind = Kind::Home;
                else if (bytes == "\x1b[F" || bytes == "\x1bOF")
                    kind = Kind::End;
                else if (bytes == "\x1b[3~")
                    kind = Kind::Delete;
                else if (bytes == "\x01")
                    kind = Kind::Home;
                else if (bytes == "\x05")
                    kind = Kind::End;
                else if (bytes == "\x15")
                    kind = Kind::KillToStart;
                else if (bytes == "\x17")
                    kind = Kind::BackwardKillWord;
                try {
                    command_tracker.OnInput(kind, text);
                } catch (...) {
                    command_tracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
                }
            }
            if (reveal_current_line && view_offset != 0) {
                view_offset = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            ScheduleCompletion();
            ReportCompletionReason();
            return true;
        }
        return false;
    }

    bool EmitTextInput(const std::wstring_view text, const bool reveal_current_line = true) {
        input_codec.SetEncoding(output.encoding());
        auto encoded = input_codec.EncodeText(text);
        if (!encoded) {
            ::SLink::ui::ShowMessageDialog(GetAncestor(hwnd, GA_ROOT),
                                           encoded.status().message().c_str(),
                                           L"终端字符集",
                                           MB_OK | MB_ICONWARNING);
            return false;
        }
        return EmitUserBytes(encoded.value(), reveal_current_line, text);
    }

    static int XtermModifier(bool shift, bool alt, bool control) noexcept {
        return 1 + (shift ? 1 : 0) + (alt ? 2 : 0) + (control ? 4 : 0);
    }

    void EmitCursorKey(char final, bool shift, bool alt, bool control) {
        const int modifier = XtermModifier(shift, alt, control);
        if (modifier == 1) {
            const char sequence[]{
                '\x1b', State().application_cursor_keys_enabled() ? 'O' : '[', final};
            EmitUserBytes(std::string_view(sequence, sizeof(sequence)));
            return;
        }
        std::string sequence = "\x1b[1;";
        sequence += std::to_string(modifier);
        sequence.push_back(final);
        EmitUserBytes(sequence);
    }

    void EmitTildeKey(int code, bool shift, bool alt, bool control) {
        std::string sequence = "\x1b[";
        sequence += std::to_string(code);
        const int modifier = XtermModifier(shift, alt, control);
        if (modifier != 1) {
            sequence.push_back(';');
            sequence += std::to_string(modifier);
        }
        sequence.push_back('~');
        EmitUserBytes(sequence);
    }

    void EmitFunctionKey(int number, bool shift, bool alt, bool control) {
        const int modifier = XtermModifier(shift, alt, control);
        if (number >= 1 && number <= 4) {
            const char final = static_cast<char>('P' + number - 1);
            if (modifier == 1) {
                const char sequence[]{'\x1b', 'O', final};
                EmitUserBytes(std::string_view(sequence, sizeof(sequence)));
            } else {
                std::string sequence = "\x1b[1;";
                sequence += std::to_string(modifier);
                sequence.push_back(final);
                EmitUserBytes(sequence);
            }
            return;
        }
        constexpr int codes[]{15, 17, 18, 19, 20, 21, 23, 24};
        if (number >= 5 && number <= 12) {
            EmitTildeKey(codes[number - 5], shift, alt, control);
        }
    }

    bool OnKeyDown(WPARAM key, bool repeated = false) {
        const std::weak_ptr<int> lifetime = window_lifetime;
        suppress_find_character = false;
        const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        if ((alt && key == VK_DOWN) || (key == VK_ESCAPE && !completion_suffix.empty()) ||
            (completion_list_open && (key == VK_UP || key == VK_DOWN)))
            ProcessPendingFeeds();
        if (lifetime.expired())
            return true;
        if (key == VK_DOWN && alt && !control && !shift && HasVisibleSuggestion() &&
            completion_candidates.size() > 1) {
            completion_list_open = true;
            const auto bounds = CompletionPopupBounds();
            if (bounds.bottom <= bounds.top) {
                completion_list_open = false; // 太矮时只保留灰字，不劫持看不见的列表导航。
                return true;
            }
            InvalidateRect(hwnd, &bounds, FALSE);
            return true;
        }
        if (completion_list_open && HasVisibleSuggestion() && !alt && !control && !shift &&
            (key == VK_UP || key == VK_DOWN)) {
            try {
                const auto count = completion_candidates.size();
                SelectCompletionCandidate(
                    (completion_selected + count + (key == VK_DOWN ? 1 : count - 1)) % count);
            } catch (...) {
                ClearCompletion();
            }
            return true;
        }
        if (control && shift && key == 'F' && !alt) {
            suppress_find_character = true;
            ShowFindBar();
            return true;
        }
        if (key == VK_F3 && !alt && !control && find_bar.visible() && !find_bar.query().empty()) {
            Find(find_bar.query(), shift, find_bar.match_case());
            return true;
        }
        if (key == VK_ESCAPE && find_bar.visible()) {
            suppress_find_escape = true;
            find_bar.Hide();
            return true;
        }
        if (key == VK_ESCAPE && !completion_suffix.empty() && !control && !alt && !shift) {
            // 主动拒绝只计当前可见且仍有效的一项。回调先取出，再销毁覆盖层，避免
            // 回调保留无效候选；失败仅丢反馈，不能让 Esc 落到远端重复执行。
            auto rejected = !repeated && HasVisibleSuggestion() ? std::move(completion_reject)
                                                                : CompletionRejectCallback{};
            const auto revision = suggestion_revision;
            ClearCompletion();
            suppress_find_escape = true;
            if (rejected) {
                try {
                    rejected(revision);
                } catch (...) {
                    OutputDebugStringW(L"SLink: completion rejection feedback was skipped.\n");
                }
            }
            return true;
        }
        if ((control && shift && key == 'C') || (control && key == VK_INSERT)) {
            if (key == 'C')
                ++pending_copy_characters;
            CopySelectionToClipboard();
            return true;
        }
        if ((control && shift && key == 'V') || (shift && key == VK_INSERT)) {
            if (key == 'V')
                ++pending_paste_characters;
            PasteFromClipboard();
            return true;
        }
        if (control && key == 'C' &&
            (!selection_has_extent || !selection_start || !selection_end)) {
            // TranslateMessage已安排WM_CHAR(03)。只在字符入口发送一次，避免
            // KEYDOWN与CHAR双发中断；字符入口仍绕过输出积压解析。
            return true;
        }
        if (shift && (key == VK_PRIOR || key == VK_NEXT)) {
            ClearCompletion();
            const std::size_t page = RowCount() > 1 ? RowCount() - 1 : 1;
            if (key == VK_PRIOR) {
                view_offset = std::min(HistorySize(), view_offset + page);
            } else {
                view_offset = view_offset > page ? view_offset - page : 0;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        switch (key) {
        case VK_UP:
            EmitCursorKey('A', shift, alt, control);
            return true;
        case VK_DOWN:
            EmitCursorKey('B', shift, alt, control);
            return true;
        case VK_RIGHT:
            if (!control && !shift && !alt && AcceptCompletion())
                return true;
            EmitCursorKey('C', shift, alt, control);
            return true;
        case VK_LEFT:
            EmitCursorKey('D', shift, alt, control);
            return true;
        case VK_HOME:
            EmitCursorKey('H', shift, alt, control);
            return true;
        case VK_END:
            EmitCursorKey('F', shift, alt, control);
            return true;
        case VK_INSERT:
            EmitTildeKey(2, shift, alt, control);
            return true;
        case VK_DELETE:
            EmitTildeKey(3, shift, alt, control);
            return true;
        case VK_PRIOR:
            EmitTildeKey(5, shift, alt, control);
            return true;
        case VK_NEXT:
            EmitTildeKey(6, shift, alt, control);
            return true;
        case VK_TAB:
            if (shift) {
                EmitUserBytes("\x1b[Z");
                return true;
            }
            return false;
        case VK_F1:
        case VK_F2:
        case VK_F3:
        case VK_F4:
        case VK_F5:
        case VK_F6:
        case VK_F7:
        case VK_F8:
        case VK_F9:
        case VK_F10:
        case VK_F11:
        case VK_F12:
            EmitFunctionKey(static_cast<int>(key - VK_F1 + 1), shift, alt, control);
            return true;
        default:
            return false;
        }
    }

    void OnCharacter(wchar_t character) {
        if (character == 3 && pending_copy_characters) {
            --pending_copy_characters;
            return;
        }
        if (character == 22 && pending_paste_characters) {
            --pending_paste_characters;
            return;
        }
        if (character == 6 && std::exchange(suppress_find_character, false))
            return;
        const bool control_down = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift_down = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (character == 27 && std::exchange(suppress_find_escape, false))
            return;
        if (character == 6 && control_down && shift_down)
            return;
        if (terminal::IsClipboardShortcutCharacter(character, control_down, shift_down)) {
            return;
        }
        if (character == L'\r') {
            EmitUserBytes("\r");
            return;
        }
        if (character == L'\b') {
            EmitUserBytes(std::string_view("\x7f", 1));
            return;
        }
        if (character < 0x20) {
            if (character != L'\0') {
                const char control = static_cast<char>(character);
                EmitUserBytes(std::string_view(&control, 1));
            }
            return;
        }
        std::wstring text;
        if (character >= 0xD800 && character <= 0xDBFF) {
            pending_high_surrogate = character;
            return;
        }
        if (character >= 0xDC00 && character <= 0xDFFF && pending_high_surrogate) {
            text.push_back(pending_high_surrogate);
            pending_high_surrogate = 0;
        } else {
            pending_high_surrogate = 0;
        }
        text.push_back(character);
        EmitTextInput(text);
    }

    void OnSystemCharacter(wchar_t character) {
        // AltGr is reported as Ctrl+Alt on many keyboard layouts and
        // represents a printable character rather than an xterm Meta key.
        const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (!control) {
            const std::weak_ptr<int> lifetime = window_lifetime;
            EmitUserBytes("\x1b");
            if (lifetime.expired())
                return;
        }
        OnCharacter(character);
    }

    void OnImeResult() {
        const HWND window = hwnd;
        HIMC context = ImmGetContext(window);
        if (!context) {
            return;
        }
        std::wstring text;
        {
            struct ContextScope {
                HWND window;
                HIMC context;
                ~ContextScope() {
                    ImmReleaseContext(window, context);
                }
            } scope{window, context};
            const LONG bytes = ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
            if (bytes > 0) {
                text.resize(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                ImmGetCompositionStringW(context, GCS_RESULTSTR, text.data(), bytes);
            }
        }
        // 在可能关闭标签的输入回调之前释放原窗口的IME上下文。
        if (!text.empty())
            EmitTextInput(text);
    }

    TextPoint PointFromMouse(int x, int y) const {
        const std::size_t row =
            std::min(RowCount() - 1, static_cast<std::size_t>(std::max(0, y) / cell_height));
        std::size_t column =
            std::min(ColumnCount() - 1, static_cast<std::size_t>(std::max(0, x) / cell_width));
        const std::size_t line_index = ViewStart() + row;
        // 中文等双列字符的右半部分是 width==0 的占位单元格。鼠标落在右半部分时必须
        // 回退到实际字形的起始列，否则选区端点会切进字符中间，出现只高亮/显示半个字。
        if (const terminal::TerminalLine* line = LineAt(line_index);
            line && column < line->cells.size() && line->cells[column].width == 0 && column > 0) {
            do {
                --column;
            } while (column > 0 && line->cells[column].width == 0);
        }
        return {line_index, column};
    }

    bool RemoteMouseEnabled() const noexcept {
        return view_offset == 0 && State().mouse_mode() != terminal::MouseMode::None &&
               (GetKeyState(VK_SHIFT) & 0x8000) == 0;
    }

    std::pair<std::size_t, std::size_t> MouseCell(int x, int y) const {
        const std::size_t column =
            std::min(ColumnCount(), static_cast<std::size_t>(std::max(0, x) / cell_width) + 1);
        const std::size_t row =
            std::min(RowCount(), static_cast<std::size_t>(std::max(0, y) / cell_height) + 1);
        return {column, row};
    }

    void EmitMouse(int button, int x, int y, bool release, bool motion = false) {
        const auto [column, row] = MouseCell(x, y);
        int code = button + (motion ? 32 : 0);
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            code += 16;
        }
        if ((GetKeyState(VK_MENU) & 0x8000) != 0) {
            code += 8;
        }
        if (State().sgr_mouse_encoding_enabled()) {
            std::string sequence = "\x1b[<";
            sequence += std::to_string(code);
            sequence += ';';
            sequence += std::to_string(column);
            sequence += ';';
            sequence += std::to_string(row);
            sequence += release ? 'm' : 'M';
            EmitProtocolBytes(sequence);
            return;
        }
        if (release) {
            code = 3;
        }
        const auto encoded = [](int value) {
            return static_cast<char>(std::clamp(value + 32, 32, 255));
        };
        std::string sequence{"\x1b[M", 3};
        sequence.push_back(encoded(code));
        sequence.push_back(encoded(static_cast<int>(std::min<std::size_t>(column, 223))));
        sequence.push_back(encoded(static_cast<int>(std::min<std::size_t>(row, 223))));
        EmitProtocolBytes(sequence);
    }

    bool RemoteMouseButton(int button, int x, int y, bool release) {
        if (!RemoteMouseEnabled()) {
            return false;
        }
        selection_start.reset();
        selection_end.reset();
        selection_has_extent = false;
        EmitMouse(button, x, y, release);
        return true;
    }

    bool BeginRemoteMouse(int x, int y) {
        if (!RemoteMouseEnabled()) {
            return false;
        }
        selection_start.reset();
        selection_end.reset();
        selection_has_extent = false;
        remote_left_down = true;
        last_remote_mouse_cell = MouseCell(x, y);
        const std::weak_ptr<int> lifetime = window_lifetime;
        EmitMouse(0, x, y, false);
        if (!lifetime.expired())
            InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    bool OnRemoteMouseMove(int x, int y) {
        if (!RemoteMouseEnabled()) {
            return false;
        }
        const auto mode = State().mouse_mode();
        if (mode == terminal::MouseMode::Normal ||
            (mode == terminal::MouseMode::ButtonEvent && !remote_left_down)) {
            return remote_left_down;
        }
        const auto cell = MouseCell(x, y);
        if (cell == last_remote_mouse_cell) {
            return true;
        }
        last_remote_mouse_cell = cell;
        EmitMouse(remote_left_down ? 0 : 3, x, y, false, true);
        return true;
    }

    bool EndRemoteMouse(int x, int y) {
        if (!remote_left_down) {
            return false;
        }
        remote_left_down = false;
        last_remote_mouse_cell = MouseCell(x, y);
        if (RemoteMouseEnabled()) {
            EmitMouse(0, x, y, true);
        }
        return true;
    }

    void OnMouseWheel(short delta, int x, int y, UINT keys) {
        const std::weak_ptr<int> lifetime = window_lifetime;
        ClearCompletion();
        if (delta == 0)
            return;
        // 使用事件发生时的修饰键快照；分屏转发后不能用稍后的全局 Shift 状态改派输入。
        if (view_offset == 0 && State().mouse_mode() != terminal::MouseMode::None &&
            (keys & MK_SHIFT) == 0) {
            const int steps = std::max(1, abs(delta) / WHEEL_DELTA);
            for (int index = 0; index < steps; ++index) {
                EmitMouse(delta > 0 ? 64 : 65, x, y, false);
                if (lifetime.expired())
                    return;
            }
            return;
        }
        const int lines = std::max(1, abs(delta) / WHEEL_DELTA * 3);
        if (delta > 0) {
            view_offset = std::min(HistorySize(), view_offset + static_cast<std::size_t>(lines));
        } else {
            view_offset = view_offset > static_cast<std::size_t>(lines)
                              ? view_offset - static_cast<std::size_t>(lines)
                              : 0;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void PlaceFindBar() {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int width =
            std::min(static_cast<int>(rc.right), detail::ScaleForDpi(220, detail::WindowDpi(hwnd)));
        find_bar.Place(std::max(0, static_cast<int>(rc.right) - width), 0, width);
    }

    void ShowFindBar() {
        ClearCompletion();
        // 多标签终端只在实际搜索时分配输入框和自绘资源。
        if (!find_bar.hwnd()) {
            if (!find_bar.Create(hwnd, instance, false))
                return;
            find_bar.action = [this](detail::FindBar::Action action) {
                if (action == detail::FindBar::Action::Changed ||
                    action == detail::FindBar::Action::Closed) {
                    PlaceFindBar();
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    Find(find_bar.query(),
                         action == detail::FindBar::Action::Previous,
                         find_bar.match_case());
                }
            };
        }
        find_bar.Show(false, hwnd);
        PlaceFindBar();
    }

    bool Find(std::wstring_view query, bool backwards, bool match_case = false) {
        if (query.empty()) {
            find_bar.Status(L"请输入查找内容");
            return false;
        }
        const auto less = [](TextPoint a, TextPoint b) {
            return a.line < b.line || (a.line == b.line && a.column < b.column);
        };
        const bool repeat = last_find_query == query && last_find_case == match_case &&
                            selection_has_extent && selection_start;
        TextPoint anchor = selection_start.value_or(TextPoint{ViewStart(), 0});
        last_find_query = query;
        last_find_case = match_case;
        std::wstring needle(query);
        const auto fold = [](wchar_t value) {
            return static_cast<wchar_t>(std::towlower(value));
        };
        if (!match_case)
            std::ranges::transform(needle, needle.begin(), fold);
        struct Match {
            TextPoint first, last;
        };
        std::optional<Match> chosen, wrapped;
        // KMP 只保留查询长度的映射窗口，避免超长逻辑行复制整份历史；自动折行
        // 保持匹配状态，真正换行则重置。UTF-16 单元映射回真实宽字符单元格。
        std::vector<std::size_t> prefix(needle.size());
        for (std::size_t i = 1, j = 0; i < needle.size(); ++i) {
            while (j && needle[i] != needle[j])
                j = prefix[j - 1];
            if (needle[i] == needle[j])
                ++j;
            prefix[i] = j;
        }
        std::size_t matched = 0;
        std::vector<Match> recent(needle.size());
        std::size_t next_recent = 0;
        const std::size_t total = HistorySize() + model.screen().size();
        for (std::size_t row = 0; row < total; ++row) {
            const auto* line = LineAt(row);
            if (!line)
                continue;
            if (!line->continuation) {
                matched = 0;
                next_recent = 0;
            }
            for (std::size_t col = 0; col < line->cells.size(); ++col) {
                const auto& cell = line->cells[col];
                if (cell.width == 0)
                    continue;
                for (auto value : CodepointText(cell.codepoint)) {
                    if (!match_case)
                        value = fold(value);
                    recent[next_recent] = {
                        {row, col},
                        {row,
                         std::min(line->cells.size() - 1,
                                  col + std::max(1U, unsigned(cell.width)) - 1)}};
                    next_recent = (next_recent + 1) % recent.size();
                    while (matched && needle[matched] != value)
                        matched = prefix[matched - 1];
                    if (needle[matched] == value)
                        ++matched;
                    if (matched != needle.size())
                        continue;
                    Match match{recent[next_recent].first,
                                recent[(next_recent + recent.size() - 1) % recent.size()].last};
                    // 顺序扫描时后向保留最后一个候选，前向保留第一个；同一行也可循环。
                    if (!wrapped || backwards)
                        wrapped = match;
                    const bool suitable =
                        backwards ? less(match.first, anchor) || (!repeat && match.first == anchor)
                                  : less(anchor, match.first) || (!repeat && match.first == anchor);
                    if (suitable && (!chosen || backwards))
                        chosen = match;
                    matched = prefix[matched - 1];
                }
            }
        }
        if (!chosen)
            chosen = wrapped;
        if (!chosen) {
            find_bar.Status(L"未找到", true);
            return false;
        }
        selection_start = chosen->first;
        selection_end = chosen->last;
        selection_has_extent = true;
        selection_history_revision = State().scrollback_head_revision();
        const auto history = HistorySize();
        view_offset = chosen->first.line < history ? history - chosen->first.line : 0;
        find_bar.Status(L"已定位");
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }

    std::wstring SelectedText() const {
        if (!selection_has_extent || !selection_start || !selection_end ||
            selection_history_revision != State().scrollback_head_revision()) {
            return {};
        }
        TextPoint begin = *selection_start;
        TextPoint end = *selection_end;
        if (end.line < begin.line || (end.line == begin.line && end.column < begin.column)) {
            std::swap(begin, end);
        }
        const auto total_lines = HistorySize() + model.screen().size();
        if (begin.line >= total_lines)
            return {};
        end.line = (std::min)(end.line, total_lines - 1);
        std::wstring result;
        for (std::size_t line_index = begin.line; line_index <= end.line; ++line_index) {
            const terminal::TerminalLine* line = LineAt(line_index);
            if (!line) {
                continue;
            }
            const std::size_t first = line_index == begin.line ? begin.column : 0;
            // 空历史行会压缩成0个单元格。用互斥上界，不能size()-1下溢后访问cells[0]。
            const std::size_t last = line_index == end.line && end.column < line->cells.size()
                                         ? end.column + 1
                                         : line->cells.size();
            std::wstring line_text;
            for (std::size_t column = first; column < last; ++column) {
                if (line->cells[column].width == 0) {
                    continue;
                }
                line_text += CodepointText(line->cells[column].codepoint);
            }
            const auto* next_line = LineAt(line_index + 1);
            const bool soft_wrap = next_line && next_line->continuation;
            while (!soft_wrap && !line_text.empty() && line_text.back() == L' ') {
                line_text.pop_back();
            }
            result += line_text;
            if (line_index != end.line && !soft_wrap) {
                result += L"\r\n";
            }
        }
        return result;
    }

    void CopySelectionToClipboard() noexcept {
        try {
            const std::wstring text = SelectedText();
            if (text.empty() || text.size() > (SIZE_MAX / sizeof(wchar_t)) - 1) {
                return;
            }
            const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
            HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (!memory)
                return;
            void* destination = GlobalLock(memory);
            if (!destination) {
                GlobalFree(memory);
                return;
            }
            memcpy(destination, text.c_str(), bytes);
            GlobalUnlock(memory);
            // 准备成功后才清空旧剪贴板；失败不泄漏句柄，也不让异常越过Win32窗口过程。
            if (!OpenClipboard(hwnd)) {
                GlobalFree(memory);
                return;
            }
            if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, memory))
                GlobalFree(memory);
            CloseClipboard();
        } catch (...) {
            OutputDebugStringW(L"SLink: terminal copy could not allocate selection text.\n");
        }
    }

    void PasteFromClipboard() noexcept {
        try {
            std::wstring source;
            TemporaryTextWiper wipe_source{source};
            {
                if (!OpenClipboard(hwnd))
                    return;
                struct ClipboardScope {
                    ~ClipboardScope() {
                        CloseClipboard();
                    }
                } clipboard;
                const auto data = GetClipboardData(CF_UNICODETEXT);
                if (!data)
                    return;
                const auto bytes = GlobalSize(data);
                if (bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t))
                    return;
                const auto* text = static_cast<const wchar_t*>(GlobalLock(data));
                if (!text)
                    return;
                struct TextScope {
                    HANDLE data;
                    ~TextScope() {
                        GlobalUnlock(data);
                    }
                } lock{data};
                const auto units = (std::min)(bytes / sizeof(wchar_t), kMaximumPasteBytes + 1);
                const auto* end = std::char_traits<wchar_t>::find(text, units, L'\0');
                if (!end || static_cast<std::size_t>(end - text) > kMaximumPasteBytes) {
                    OutputDebugStringW(
                        L"SLink: terminal paste exceeds the input limit or is unterminated.\n");
                    return;
                }
                source.assign(text, end);
            }
            // 不在规范化/转码或用户输入回调期间持有全局剪贴板与句柄锁。
            auto normalized = terminal::NormalizePasteLineEndings(source);
            TemporaryTextWiper wipe_normalized{normalized};
            if (normalized.empty())
                return;
            const auto encoding = output.encoding();
            const auto overhead = BracketedPaste() ? std::size_t{12} : std::size_t{};
            const auto encoded_size =
                WideCharToMultiByte(encoding == terminal::TerminalEncoding::Utf8 ? CP_UTF8 : 54936,
                                    WC_ERR_INVALID_CHARS,
                                    normalized.data(),
                                    static_cast<int>(normalized.size()),
                                    nullptr,
                                    0,
                                    nullptr,
                                    nullptr);
            if (encoded_size > 0 &&
                static_cast<std::size_t>(encoded_size) > kMaximumPasteBytes - overhead) {
                OutputDebugStringW(L"SLink: encoded terminal paste exceeds the input limit.\n");
                return;
            }
            input_codec.SetEncoding(encoding);
            auto encoded = input_codec.EncodeText(normalized);
            if (!encoded) {
                ::SLink::ui::ShowMessageDialog(GetAncestor(hwnd, GA_ROOT),
                                               encoded.status().message().c_str(),
                                               L"终端字符集",
                                               MB_OK | MB_ICONWARNING);
                return;
            }
            auto& payload = encoded.value();
            TemporaryTextWiper wipe_payload{payload};
            if (overhead) {
                payload.insert(0, "\x1b[200~");
                payload.append("\x1b[201~");
            }
            EmitUserBytes(payload, true, normalized);
        } catch (...) {
            OutputDebugStringW(L"SLink: terminal paste was rejected after allocation failure.\n");
        }
    }

    static void FinishOsc52Confirmation(Impl* current,
                                        const std::weak_ptr<int>& lifetime) noexcept {
        any_osc52_confirmation_active = false;
        if (!lifetime.expired())
            current->osc52_confirmation_active = false;
        auto waiting = std::move(osc52_waiting_controls);
        osc52_waiting_controls = {};
        // 其他终端先取得下一轮机会，防止一个持续发 OSC 的终端饿死已经等候的标签。
        for (const auto& item : waiting) {
            if (!item.owner || item.lifetime.expired())
                continue;
            item.owner->osc52_waiting_for_confirmation = false;
            item.owner->ScheduleOsc52Confirmation();
        }
        if (!lifetime.expired())
            current->ScheduleOsc52Confirmation();
    }

    void ProcessOsc52Confirmation() noexcept {
        osc52_confirmation_posted = false;
        if (host_move_depth || processing_feeds || osc52_confirmation_active ||
            pending_osc52.empty())
            return;
        if (any_osc52_confirmation_active) {
            ScheduleOsc52Confirmation();
            return;
        }
        // 回调可以泵消息，甚至关闭标签/销毁整个控件。只携带局部事件和弱生命标记
        // 越过确认边界；返回后先检查标记，绝不能再触碰已释放的 Impl。
        const std::weak_ptr<int> lifetime = window_lifetime;
        const HWND window = hwnd;
        const auto owner_revision = host_move_revision;
        osc52_confirmation_active = true;
        any_osc52_confirmation_active = true;
        struct ConfirmationScope {
            Impl* self;
            std::weak_ptr<int> lifetime;
            ~ConfirmationScope() {
                FinishOsc52Confirmation(self, lifetime);
            }
        } scope{this, lifetime};
        try {
            auto event = std::move(pending_osc52.front());
            pending_osc52.erase(pending_osc52.begin());
            pending_osc52_bytes -= event.selection.size() + event.encoded_data.size();
            if (pending_osc52.empty())
                std::vector<terminal::TerminalEvent>{}.swap(pending_osc52);
            auto callback = osc52_callback;
            bool approved{};
            if (callback) {
                approved = callback(event);
            } else {
                approved = ::SLink::ui::ShowMessageDialog(
                               GetAncestor(window, GA_ROOT),
                               L"远程服务器请求写入 Windows 剪贴板。\r\n是否允许本次操作？",
                               L"SLink · OSC 52 安全确认",
                               MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
            }
            if (lifetime.expired())
                return;
            if (approved && owner_revision != host_move_revision) {
                // 模态回调若泵消息并迁移了标签，旧宿主上的同意不能写入剪贴板。
                // 在新宿主重新确认；队列仍遵守原有项数和字节上限，满时安全拒绝。
                const auto bytes = event.selection.size() + event.encoded_data.size();
                if (pending_osc52.size() < kMaximumPendingOsc52Requests &&
                    bytes <= kMaximumPendingOsc52Bytes - pending_osc52_bytes) {
                    pending_osc52.insert(pending_osc52.begin(), std::move(event));
                    pending_osc52_bytes += bytes;
                }
                return;
            }
            if (approved) {
                const auto decoded = DecodeBase64(event.encoded_data);
                if (decoded)
                    WriteUtf8Clipboard(window, *decoded);
            }
        } catch (...) {
            // 单次拒绝/失败不能打断后续终端字节，也不能让异常穿出 Win32 回调。
            OutputDebugStringW(L"SLink: clipboard confirmation was declined after an error.\n");
        }
    }

    void OnTerminalEvent(const terminal::TerminalEvent& event) {
        if (event.type == terminal::TerminalEventType::WorkingDirectoryReport) {
            // 仅来自当前远端传输流；SLink 状态文字不能伪造目录。报告只是被动线索，
            // 不触发网络命令，也不能越过 tracker 的提示符身份/输入回显安全边界。
            if (processing_transport_output && !directory_report_source_tainted &&
                client_completion_enabled && !State().alternate_screen_active()) {
                try {
                    if (command_tracker.ObserveWorkingDirectoryReport(event.reported_host,
                                                                      event.reported_directory))
                        ClearCompletion();
                } catch (...) {
                    command_tracker.InvalidateWorkingDirectory();
                    command_tracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
                    ClearCompletion();
                    OutputDebugStringW(L"SLink: passive directory observation was skipped.\n");
                }
            }
            return;
        }
        if (event.type != terminal::TerminalEventType::Osc52ClipboardRequest ||
            event.encoded_data == "?") {
            return;
        }
        const auto bytes = event.selection.size() + event.encoded_data.size();
        if (pending_osc52.size() >= kMaximumPendingOsc52Requests ||
            bytes > kMaximumPendingOsc52Bytes - pending_osc52_bytes)
            return;
        try {
            pending_osc52.push_back(event);
            pending_osc52_bytes += bytes;
        } catch (...) {
            OutputDebugStringW(L"SLink: clipboard confirmation queue was full.\n");
        }
        // 此时通常仍在 ProcessPendingFeeds 内；统一由其收尾安排一次独立 UI 消息。
        ScheduleOsc52Confirmation();
    }
};

TerminalControl::TerminalControl() : impl_(std::make_unique<Impl>()) {}
TerminalControl::~TerminalControl() {
    if (impl_->hwnd && IsWindow(impl_->hwnd)) {
        DestroyWindow(impl_->hwnd);
    }
}

bool TerminalControl::Create(HWND parent, HINSTANCE instance, int control_id) {
    impl_->instance = instance;
    if (!Impl::Register(instance)) {
        return false;
    }
    impl_->hwnd =
        CreateWindowExW(0,
                        kTerminalControlClass,
                        L"",
                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                        0,
                        0,
                        0,
                        0,
                        parent,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(control_id)),
                        instance,
                        impl_.get());
    return impl_->hwnd != nullptr;
}

void TerminalControl::SetBounds(int x, int y, int width, int height) {
    RECT current{};
    if (GetWindowRect(impl_->hwnd, &current)) {
        MapWindowPoints(nullptr, GetParent(impl_->hwnd), reinterpret_cast<POINT*>(&current), 2);
        if (current.left == x && current.top == y && current.right - current.left == width &&
            current.bottom - current.top == height)
            return;
    }
    MoveWindow(impl_->hwnd, x, y, width, height, !impl_->host_move_depth);
}

void TerminalControl::BeginHostMove() noexcept {
    impl_->BeginHostMove();
}

void TerminalControl::EndHostMove(bool restore_focus) noexcept {
    impl_->EndHostMove(restore_focus);
}

bool TerminalControl::host_move_in_progress() const noexcept {
    return impl_->host_move_depth != 0;
}

void TerminalControl::Show(bool visible) {
    const bool already_visible = (GetWindowLongPtrW(impl_->hwnd, GWL_STYLE) & WS_VISIBLE) != 0;
    if (visible) {
        KillTimer(impl_->hwnd, kHiddenBufferTimerId);
        impl_->hidden_buffer_deadline = {};
        if (already_visible)
            return;
    }
    if (!visible) {
        impl_->ClearCompletion();
        impl_->ReleaseBackBuffer();
    }
    ShowWindow(impl_->hwnd, visible ? SW_SHOW : SW_HIDE);
    if (visible) {
        InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}

std::size_t TerminalControl::HideForPageSwitch(std::size_t buffer_budget_bytes) {
    const bool was_visible = (GetWindowLongPtrW(impl_->hwnd, GWL_STYLE) & WS_VISIBLE) != 0;
    impl_->ClearCompletion();
    // 已隐藏的标签不能因反复切页取得新租期；只保留本次离开的活动画布。
    const auto width = static_cast<std::size_t>((std::max)(0, impl_->buffer_width));
    const auto height = static_cast<std::size_t>((std::max)(0, impl_->buffer_height));
    const bool fits = width && height && width <= buffer_budget_bytes / 4 / height;
    ShowWindow(impl_->hwnd, SW_HIDE);
    if (!was_visible || !impl_->buffer_bitmap || !fits) {
        impl_->ReleaseBackBuffer();
        return 0;
    }
    impl_->hidden_buffer_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kHiddenBufferReuseMs);
    if (!SetTimer(impl_->hwnd, kHiddenBufferTimerId, kHiddenBufferReuseMs, nullptr)) {
        impl_->ReleaseBackBuffer();
        return 0;
    }
    return width * height * 4;
}

void TerminalControl::ApplyTheme() {
    impl_->ApplyTheme();
}
void TerminalControl::SetScrollbackByteLimit(const std::size_t bytes) {
    const auto previous = impl_->HistorySize();
    impl_->model.set_scrollback_byte_limit(bytes);
    if (impl_->HistorySize() != previous) {
        impl_->view_offset = std::min(impl_->view_offset, impl_->HistorySize());
        impl_->selection_start.reset();
        impl_->selection_end.reset();
        impl_->selection_has_extent = false;
        if (impl_->hwnd)
            InvalidateRect(impl_->hwnd, nullptr, FALSE);
    }
}
std::size_t TerminalControl::scrollback_bytes() const noexcept {
    return impl_->State().scrollback_bytes();
}
std::size_t TerminalControl::scrollback_byte_limit() const noexcept {
    return impl_->State().scrollback_byte_limit();
}
bool TerminalControl::has_back_buffer() const noexcept {
    return impl_->buffer_bitmap != nullptr;
}

TerminalMemoryStatistics TerminalControl::memory_statistics() const {
    TerminalMemoryStatistics result;
    for (const auto& line : impl_->model.screen())
        result.screen_cell_bytes += line.cells.storage_bytes();
    result.scrollback_bytes = scrollback_bytes();
    if (impl_->buffer_bitmap)
        result.back_buffer_bytes = static_cast<std::size_t>(impl_->buffer_width) *
                                   static_cast<std::size_t>(impl_->buffer_height) * 4;
    const auto pending = impl_->output.statistics();
    result.pending_feed_bytes = pending.bytes;
    result.pending_feed_capacity_bytes = pending.capacity_bytes;
    return result;
}

TerminalFeedSchedulingStatistics TerminalControl::feed_scheduling_statistics() {
    return TerminalFeedScheduler::Current().Statistics();
}

void TerminalControl::FeedTransportBytes(const std::string_view bytes) {
    impl_->QueueFeed(Impl::FeedKind::transport, bytes);
}

void TerminalControl::FeedUtf8(const std::string_view bytes) {
    impl_->QueueFeed(Impl::FeedKind::utf8, bytes);
}

TerminalFeedStatistics TerminalControl::pending_feed_statistics() const {
    const auto statistics = impl_->output.statistics();
    return {statistics.bytes, statistics.blocks};
}

bool TerminalControl::output_backpressured() const {
    return impl_->output.backpressured();
}

void TerminalControl::SetOutputResumeCallback(std::function<void()> callback) {
    impl_->output.SetResumeCallback(std::move(callback));
}

void TerminalControl::SetTransportEncoding(const terminal::TerminalEncoding encoding) {
    impl_->QueueEncodingSwitch(encoding);
}

void TerminalControl::SetTransportEncodingCallback(std::function<void()> callback) {
    impl_->transport_encoding_callback = std::move(callback);
}

terminal::TerminalEncoding TerminalControl::transport_encoding() const noexcept {
    return impl_->output.encoding();
}

TerminalTransportSnapshot TerminalControl::transport_snapshot() const {
    const auto snapshot = impl_->output.snapshot();
    return {snapshot.encoding, snapshot.transport_generation};
}

void TerminalControl::SetInputCallback(InputCallback callback) {
    // 兼容只观察输入的控件/测试调用者；实际会拒绝输入的生产端使用显式回执接口。
    if (!callback) {
        impl_->input_callback = {};
        return;
    }
    impl_->input_callback = [callback = std::move(callback)](TerminalInputEvent event) {
        callback(event);
        return true;
    };
}

void TerminalControl::SetInputEnqueueCallback(InputEnqueueCallback callback) {
    impl_->input_callback = std::move(callback);
}

void TerminalControl::SetResizeCallback(ResizeCallback callback) {
    impl_->resize_callback = std::move(callback);
}

void TerminalControl::SetOsc52PromptCallback(Osc52PromptCallback callback) {
    impl_->osc52_callback = std::move(callback);
}

void TerminalControl::SetCompletionQueryCallback(std::function<void(std::uint64_t)> callback) {
    impl_->ClearCompletion();
    impl_->completion_query = std::move(callback);
    impl_->ScheduleCompletion();
}

bool TerminalControl::has_completion_suggestion() const noexcept {
    return impl_->HasVisibleSuggestion();
}

std::uint64_t TerminalControl::completion_revision() const noexcept {
    return impl_->completion_revision;
}

bool TerminalControl::completion_query_allowed() const noexcept {
    return impl_->CompletionAllowed();
}

void TerminalControl::RequestCompletionQuery() {
    impl_->ScheduleCompletion();
}

void TerminalControl::EnableClientCompletion(bool enabled,
                                             std::function<void(std::string)> submitted) {
    impl_->ClearCompletion();
    impl_->command_tracker.Suspend();
    impl_->client_completion_enabled = enabled;
    impl_->submitted_command = enabled ? std::move(submitted) : std::function<void(std::string)>{};
    impl_->submitted_command_context = {};
    if (!enabled)
        impl_->command_tracker.InvalidateWorkingDirectory();
    if (enabled) {
        const std::weak_ptr<int> lifetime = impl_->window_lifetime;
        impl_->ProcessPendingFeeds();
        if (lifetime.expired())
            return;
        impl_->model.synchronize_cursor_row();
        if (!impl_->client_requires_remote_line)
            try {
                impl_->command_tracker.Observe(impl_->model.screen(),
                                               impl_->model.cursor(),
                                               impl_->State().alternate_screen_active(),
                                               impl_->State().mouse_mode() !=
                                                   terminal::MouseMode::None);
            } catch (...) {
                impl_->command_tracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
            }
    }
}

void TerminalControl::EnableClientCompletionWithContext(
    bool enabled, std::function<void(terminal::SubmittedClientCommand)> submitted) {
    const std::weak_ptr<int> lifetime = impl_->window_lifetime;
    EnableClientCompletion(enabled);
    if (!lifetime.expired() && enabled)
        impl_->submitted_command_context = std::move(submitted);
}

void TerminalControl::SetCompletionVerifiedHomeDirectory(std::string_view home) {
    const auto before = impl_->command_tracker.working_directory().revision;
    if (home.empty())
        impl_->command_tracker.InvalidateWorkingDirectory();
    else
        impl_->command_tracker.SetVerifiedHomeDirectory(home);
    if (impl_->command_tracker.working_directory().revision != before) {
        impl_->ClearCompletion();
        impl_->ScheduleCompletion();
    }
}

terminal::WorkingDirectorySnapshot TerminalControl::completion_working_directory() const {
    return impl_->command_tracker.working_directory();
}

void TerminalControl::ResetClientCompletionSession() {
    impl_->ClearCompletion();
    impl_->command_tracker.Reset();
    impl_->client_requires_remote_line = true;
}

std::optional<TerminalCompletionSnapshot> TerminalControl::CaptureClientCompletion() {
    const std::weak_ptr<int> lifetime = impl_->window_lifetime;
    impl_->ProcessPendingFeeds();
    if (lifetime.expired())
        return std::nullopt;
    if (!impl_->client_completion_enabled || !impl_->CompletionAllowed())
        return std::nullopt;
    auto prefix = impl_->command_tracker.QueryPrefix();
    if (!prefix || prefix->empty())
        return std::nullopt;
    TemporaryTextWiper wipe{*prefix};
    const auto output = impl_->output.snapshot();
    if (output.pending) {
        SecureZeroMemory(prefix->data(), prefix->size() * sizeof(wchar_t));
        return std::nullopt;
    }
    TerminalCompletionSnapshot result;
    result.prefix = *prefix;
    SecureZeroMemory(prefix->data(), prefix->size() * sizeof(wchar_t));
    result.input_revision = impl_->completion_revision;
    result.output_generation = output.output_generation;
    result.model_generation = impl_->model_generation;
    result.tracker_revision = impl_->command_tracker.revision();
    result.transport = {output.encoding, output.transport_generation};
    result.cursor = impl_->model.cursor();
    result.directory = impl_->command_tracker.working_directory();
    result.rows = impl_->RowCount();
    result.columns = impl_->ColumnCount();
    return result;
}

bool TerminalControl::TryAcceptClientCompletion(
    const TerminalCompletionSnapshot& expected,
    std::wstring_view suffix,
    const std::function<bool(std::string_view)>& enqueue) {
    bool accepted{};
    const std::weak_ptr<int> lifetime = impl_->window_lifetime;
    try {
        const auto current = CaptureClientCompletion();
        if (lifetime.expired())
            return false;
        if (!current || !enqueue || !impl_->SuggestionFits(suffix) ||
            current->prefix != expected.prefix ||
            current->input_revision != expected.input_revision ||
            current->output_generation != expected.output_generation ||
            current->model_generation != expected.model_generation ||
            current->tracker_revision != expected.tracker_revision ||
            current->directory != expected.directory ||
            current->transport.generation != expected.transport.generation ||
            current->transport.encoding != expected.transport.encoding ||
            current->cursor.row != expected.cursor.row ||
            current->cursor.column != expected.cursor.column || current->rows != expected.rows ||
            current->columns != expected.columns)
            return false;
        impl_->input_codec.SetEncoding(current->transport.encoding);
        auto encoded = impl_->input_codec.EncodeText(suffix);
        if (!encoded || encoded.value().empty())
            return false;
        TemporaryTextWiper wipe{encoded.value()};
        try {
            accepted = impl_->output.TryEnqueueInput({expected.transport.encoding,
                                                      expected.transport.generation,
                                                      expected.output_generation,
                                                      false},
                                                     [&] {
                                                         return enqueue(encoded.value());
                                                     });
        } catch (...) {
            accepted = false;
        }
        SecureZeroMemory(encoded.value().data(), encoded.value().size());
        if (accepted) {
            // 已提交不能再报告失败/补发Right；记账异常只停用当前行并清除敏感暂存。
            try {
                impl_->command_tracker.OnInput(terminal::ClientCommandInputKind::Text, suffix);
            } catch (...) {
                impl_->command_tracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
            }
            impl_->ClearCompletion();
        }
        return accepted;
    } catch (...) {
        if (lifetime.expired())
            return accepted;
        impl_->command_tracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
        impl_->ClearCompletion();
        return accepted;
    }
}

bool TerminalControl::SetCompletionSuggestion(std::wstring suffix,
                                              std::uint64_t expected_revision,
                                              std::wstring_view expected_prefix,
                                              CompletionAcceptCallback accept,
                                              CompletionRejectCallback reject) {
    // 网络输出与查询结果使用不同消息入口；先消费已到达的字节，避免把建议绘制在
    // 旧光标上。输入代次仍必须一致，关闭/切换/继续输入后的旧结果一律丢弃。
    const std::weak_ptr<int> lifetime = impl_->window_lifetime;
    impl_->ProcessPendingFeeds();
    if (lifetime.expired()) {
        if (!suffix.empty())
            SecureZeroMemory(suffix.data(), suffix.size() * sizeof(wchar_t));
        return false;
    }
    if (suffix.empty() || !accept || expected_revision != impl_->completion_revision ||
        !impl_->CompletionAllowed() || !impl_->SuggestionFits(suffix)) {
        if (!suffix.empty())
            SecureZeroMemory(suffix.data(), suffix.size() * sizeof(wchar_t));
        return false;
    }
    if (!expected_prefix.empty()) {
        // 屏幕是本机命令区的一致性检查；这里不宣称知道远端 Readline 内部状态。
        // 网络回显尚未到齐或后台输出改变了光标所在行时，宁可不显示旧建议。
        const auto columns = terminal::InlineSuggestionColumns(expected_prefix);
        const auto cursor = impl_->model.cursor();
        const auto* line = impl_->LineAt(impl_->ViewStart() + cursor.row);
        bool matches = columns && *columns <= cursor.column && line;
        auto column = matches ? cursor.column - *columns : 0;
        for (const auto ch : expected_prefix) {
            if (!matches || column >= line->cells.size() || line->cells[column].codepoint != ch) {
                matches = false;
                break;
            }
            column += *terminal::InlineSuggestionColumns(std::wstring_view(&ch, 1));
        }
        if (!matches) {
            SecureZeroMemory(suffix.data(), suffix.size() * sizeof(wchar_t));
            return false;
        }
    }
    impl_->input_codec.SetEncoding(transport_encoding());
    auto encoded = impl_->input_codec.EncodeText(suffix);
    if (!encoded) {
        SecureZeroMemory(suffix.data(), suffix.size() * sizeof(wchar_t));
        return false;
    }
    SecureZeroMemory(encoded.value().data(), encoded.value().size());
    impl_->ClearCompletion(false);
    impl_->completion_sensitive.emplace();
    impl_->suggestion_revision = expected_revision;
    impl_->suggestion_cursor = impl_->model.cursor();
    impl_->completion_suffix = std::move(suffix);
    impl_->completion_accept = std::move(accept);
    impl_->completion_reject = std::move(reject);
    const auto cursor = impl_->suggestion_cursor;
    RECT row{0,
             static_cast<LONG>(cursor.row * impl_->cell_height),
             static_cast<LONG>(impl_->ColumnCount() * impl_->cell_width),
             static_cast<LONG>((cursor.row + 1) * impl_->cell_height)};
    InvalidateRect(impl_->hwnd, &row, FALSE);
    return true;
}

bool TerminalControl::SetCompletionSuggestions(std::vector<CompletionSuggestion> candidates,
                                               std::uint64_t expected_revision,
                                               std::wstring_view expected_prefix) {
    const std::weak_ptr<int> lifetime = impl_->window_lifetime;
    impl_->ProcessPendingFeeds();
    if (lifetime.expired())
        return false;
    // 迟到批次不得清掉新代次的建议；同代次的新批次则完整替换旧显示（包括空结果）。
    if (expected_revision != impl_->completion_revision)
        return false;
    auto selected_suffix = impl_->completion_suffix;
    TemporaryTextWiper wipe_selected{selected_suffix};
    const auto list_open = impl_->completion_list_open;
    impl_->ClearCompletion(false);
    std::vector<CompletionSuggestion> valid;
    valid.reserve((std::min)(candidates.size(), std::size_t{5}));
    impl_->input_codec.SetEncoding(transport_encoding());
    for (auto& candidate : candidates) {
        // 后续校验补位即便挤满前五项，也为用户已选中的候选保留一个位置。
        if (valid.size() == 5 && candidate.suffix != selected_suffix)
            continue;
        if (!candidate.accept || !CanDisplayCompletionSuggestion(candidate.suffix) ||
            (candidate.expires_at != std::chrono::steady_clock::time_point{} &&
             std::chrono::steady_clock::now() >= candidate.expires_at))
            continue;
        if (std::ranges::any_of(valid, [&](const auto& item) {
                return item.suffix == candidate.suffix;
            }))
            continue;
        if (valid.size() == 5)
            valid.back() = std::move(candidate);
        else
            valid.push_back(std::move(candidate));
    }
    if (valid.empty() || !SetCompletionSuggestion(valid.front().suffix,
                                                  expected_revision,
                                                  expected_prefix,
                                                  valid.front().accept,
                                                  valid.front().reject))
        return false;
    impl_->completion_candidates = std::move(valid);
    // 路径校验完成后补位，不把用户已选中的普通候选跳回第一项。
    const auto retained = std::ranges::find(
        impl_->completion_candidates, selected_suffix, &CompletionSuggestion::suffix);
    impl_->completion_list_open = list_open;
    if (retained != impl_->completion_candidates.end())
        impl_->SelectCompletionCandidate(
            static_cast<std::size_t>(retained - impl_->completion_candidates.begin()));
    const auto popup = impl_->CompletionPopupBounds();
    if (popup.bottom > popup.top)
        InvalidateRect(hwnd(), &popup, FALSE);
    impl_->ArmCompletionExpiry();
    return true;
}

bool TerminalControl::CanDisplayCompletionSuggestion(std::wstring_view suffix) const noexcept {
    try {
        if (suffix.empty() || !impl_->CompletionAllowed() || !impl_->SuggestionFits(suffix))
            return false;
        terminal::TerminalSessionCodec codec;
        codec.SetEncoding(transport_encoding());
        auto encoded = codec.EncodeText(suffix);
        if (!encoded)
            return false;
        TemporaryTextWiper wipe{encoded.value()};
        return !encoded.value().empty();
    } catch (...) {
        return false;
    }
}

std::size_t TerminalControl::completion_candidate_count() const noexcept {
    return impl_->completion_candidates.size();
}

bool TerminalControl::completion_candidates_visible() const noexcept {
    const auto bounds = impl_->CompletionPopupBounds();
    return impl_->HasVisibleSuggestion() && bounds.bottom > bounds.top;
}

terminal::ClientCompletionReason TerminalControl::client_completion_reason() const noexcept {
    return impl_->CompletionReason();
}

void TerminalControl::ClearCompletionSuggestion() {
    impl_->ClearCompletion();
}

void TerminalControl::CopySelection() {
    impl_->CopySelectionToClipboard();
}
std::wstring TerminalControl::SelectionText() const {
    return impl_->SelectedText();
}
void TerminalControl::PasteClipboard() {
    impl_->PasteFromClipboard();
}
bool TerminalControl::FindNext(std::wstring_view query, bool backwards, bool match_case) {
    return impl_->Find(query, backwards, match_case);
}
void TerminalControl::ShowFindBar() {
    impl_->ShowFindBar();
}
HWND TerminalControl::hwnd() const noexcept {
    return impl_->hwnd;
}
std::size_t TerminalControl::rows() const noexcept {
    return impl_->RowCount();
}
std::size_t TerminalControl::columns() const noexcept {
    return impl_->ColumnCount();
}

} // namespace SLink::ui
