#pragma once

#include "terminal/client_command_tracker.hpp"
#include "terminal/terminal_buffer.hpp"
#include "terminal/terminal_session_codec.hpp"

#include <windows.h>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace SLink::ui
{

enum class TerminalInputOrigin
{
    User,
    Protocol,
};

struct TerminalInputEvent
{
    std::string_view bytes;
    TerminalInputOrigin origin{TerminalInputOrigin::User};
};

struct TerminalTransportSnapshot
{
    terminal::TerminalEncoding encoding{terminal::TerminalEncoding::Utf8};
    std::uint64_t generation{};
};

struct TerminalFeedStatistics
{
    std::size_t pending_bytes{}, pending_blocks{};
};

// UI线程诊断：仅统计已知自有载荷，不冒充libvterm/字体/分配器或整个进程的总内存。
struct TerminalMemoryStatistics
{
    std::size_t screen_cell_bytes{}, scrollback_bytes{}, back_buffer_bytes{};
    std::size_t pending_feed_bytes{}, pending_feed_capacity_bytes{};
};

struct TerminalFeedSchedulingStatistics
{
    std::uint64_t dispatches{}, chunks{};
    std::size_t maximum_dispatch_bytes{}, registered_controls{};
    bool timer_active{};
};

// 候选绑定到当前本机命令区及已到达输出；不是远端 Readline 的权威快照。
struct TerminalCompletionSnapshot
{
    std::wstring prefix;
    std::uint64_t input_revision{}, output_generation{}, model_generation{}, tracker_revision{};
    TerminalTransportSnapshot transport;
    terminal::CursorPosition cursor;
    terminal::WorkingDirectorySnapshot directory;
    std::size_t rows{}, columns{};
    ~TerminalCompletionSnapshot()
    {
        if (!prefix.empty())
        {
            SecureZeroMemory(prefix.data(), prefix.size() * sizeof(wchar_t));
        }
        if (!directory.path.empty())
        {
            SecureZeroMemory(directory.path.data(), directory.path.size());
        }
    }
};

class TerminalControl final
{
public:
    using InputCallback = std::function<void(TerminalInputEvent)>;
    using InputEnqueueCallback = std::function<bool(TerminalInputEvent)>;
    using ResizeCallback = std::function<void(std::size_t rows, std::size_t columns)>;
    // 只提交一次本地核对后的候选。false 表示未入输入队列，保留原生右方向键。
    // 回调应自行处理提交后的异常；控件捕获未处理异常时吞掉该按键，避免重复输入。
    using CompletionAcceptCallback = std::function<bool(std::uint64_t)>;
    // 仅主动按 Esc 且候选仍可见时调用；失焦、重绘、换页和按键自动重复不算拒绝。
    using CompletionRejectCallback = std::function<void(std::uint64_t)>;
    struct CompletionSuggestion
    {
        std::wstring suffix;
        CompletionAcceptCallback accept;
        CompletionRejectCallback reject;
        // 远端路径只在本轮短租期内展示；普通命令不设置截止时间。
        std::chrono::steady_clock::time_point expires_at{};
        CompletionSuggestion(std::wstring_view text,
                             CompletionAcceptCallback callback,
                             CompletionRejectCallback dismissed = {})
            : suffix(text), accept(std::move(callback)), reject(std::move(dismissed))
        {
        }
        CompletionSuggestion(CompletionSuggestion &&other) noexcept
        {
            suffix.swap(other.suffix);
            accept = std::move(other.accept);
            reject = std::move(other.reject);
            expires_at = other.expires_at;
        }
        CompletionSuggestion &operator=(CompletionSuggestion &&other) noexcept
        {
            if (this != &other)
            {
                Wipe();
                suffix.swap(other.suffix);
                accept = std::move(other.accept);
                reject = std::move(other.reject);
                expires_at = other.expires_at;
            }
            return *this;
        }
        CompletionSuggestion(const CompletionSuggestion &) = delete;
        CompletionSuggestion &operator=(const CompletionSuggestion &) = delete;
        ~CompletionSuggestion()
        {
            Wipe();
        }

    private:
        void Wipe() noexcept
        {
            if (!suffix.empty())
            {
                SecureZeroMemory(suffix.data(), suffix.size() * sizeof(wchar_t));
            }
            suffix.clear();
        }
    };
    // 只有用户明确同意把解码后的 OSC 52 内容写入 Windows 剪贴板时才返回 true。
    // 整批终端字节解析完成后异步确认，同一 UI 线程的不同终端也串行展示。
    // 未设置回调时控件自行显示确认框。
    // 回调可继续泵消息或关闭控件；远端读取剪贴板的请求始终拒绝。
    using Osc52PromptCallback = std::function<bool(const terminal::TerminalEvent &)>;

    TerminalControl();
    ~TerminalControl();

    TerminalControl(const TerminalControl &) = delete;
    TerminalControl &operator=(const TerminalControl &) = delete;

    bool Create(HWND parent, HINSTANCE instance, int control_id);
    void SetBounds(int x, int y, int width, int height);
    // 原HWND跨宿主迁移：保留模型、编解码器、输入/输出队列与搜索条件，临时收起浮层。
    // 必须在UI线程成对调用；失败回滚原parent后同样End。支持嵌套，只提交最终PTY尺寸。
    void BeginHostMove() noexcept;
    void EndHostMove(bool restore_focus = false) noexcept;
    [[nodiscard]] bool host_move_in_progress() const noexcept;
    void Show(bool visible);
    // 模块切换只短暂复用原活动画布，返回实际保留字节；普通隐藏标签仍应调用 Show(false)。
    // 调用方分配总预算，超额或设置回收计时器失败时立即释放，不改变终端模型/连接。
    [[nodiscard]] std::size_t HideForPageSwitch(std::size_t buffer_budget_bytes);
    void ApplyTheme();
    // 只限制回滚，不修改当前屏幕和 SSH/PTY 尺寸；必须在 UI 线程调用。
    void SetScrollbackByteLimit(std::size_t bytes);
    [[nodiscard]] std::size_t scrollback_bytes() const noexcept;
    [[nodiscard]] std::size_t scrollback_byte_limit() const noexcept;
    [[nodiscard]] bool has_back_buffer() const noexcept;
    [[nodiscard]] TerminalMemoryStatistics memory_statistics() const;
    [[nodiscard]] static TerminalFeedSchedulingStatistics feed_scheduling_statistics();

    // SSH 等远端传输字节先按当前会话编码解码；SLink 自己生成的 UTF-8 提示必须使用
    // FeedUtf8，避免在 GB18030 会话中被重复转码。两者均可从非 UI 线程调用。
    void FeedTransportBytes(std::string_view bytes);
    void FeedUtf8(std::string_view bytes);
    [[nodiscard]] TerminalFeedStatistics pending_feed_statistics() const;
    // 生产者只查询水位，不等待UI；停止读取新数据时仍须处理输入、保活和取消。
    [[nodiscard]] bool output_backpressured() const;
    // UI线程注册/清空；低水位和shutdown在队列锁外调用，只允许唤醒后台等待。
    void SetOutputResumeCallback(std::function<void()> callback);
    void SetTransportEncoding(terminal::TerminalEncoding encoding);
    // 在 UI 线程消费编码切换事件后通知会话；不等待 SSH 或改变已有 Unicode 内容。
    void SetTransportEncodingCallback(std::function<void()> callback);
    [[nodiscard]] terminal::TerminalEncoding transport_encoding() const noexcept;
    [[nodiscard]] TerminalTransportSnapshot transport_snapshot() const;
    void SetInputCallback(InputCallback callback);
    // 生产输入链路必须回报是否已原子入队；拒绝/异常不推进命令跟踪器。
    void SetInputEnqueueCallback(InputEnqueueCallback callback);
    void SetResizeCallback(ResizeCallback callback);
    void SetOsc52PromptCallback(Osc52PromptCallback callback);

    // 以下补全接口只在 UI 线程使用。查询回调仅在活动画布空闲 150ms 后触发；控制器
    // 仍须确认 Shell 正处于主提示符。建议只是覆盖层，绝不写入模型、回滚或剪贴板。
    void SetCompletionQueryCallback(std::function<void(std::uint64_t)> callback);
    [[nodiscard]] std::uint64_t completion_revision() const noexcept;
    [[nodiscard]] bool completion_query_allowed() const noexcept;
    void RequestCompletionQuery();
    void EnableClientCompletion(bool enabled, std::function<void(std::string)> submitted = {});
    void EnableClientCompletionWithContext(bool enabled,
                                           std::function<void(terminal::SubmittedClientCommand)> submitted);
    void SetCompletionVerifiedHomeDirectory(std::string_view home);
    [[nodiscard]] terminal::WorkingDirectorySnapshot completion_working_directory() const;
    // 仅连接/重连建立新身份时调用；编码、清空历史和开关只失效当前行。
    void ResetClientCompletionSession();
    [[nodiscard]] std::optional<TerminalCompletionSnapshot> CaptureClientCompletion();
    // enqueue 必须只复制到有界输入队列，异常须保证未入队；不得重入窗口/等待网络/唤醒。
    // 返回成功后由调用者在锁外唤醒，避免后缀与紧随的 Enter 跨通道乱序。
    bool TryAcceptClientCompletion(const TerminalCompletionSnapshot &expected,
                                   std::wstring_view suffix,
                                   const std::function<bool(std::string_view)> &enqueue);
    bool SetCompletionSuggestion(std::wstring suffix,
                                 std::uint64_t expected_revision,
                                 std::wstring_view expected_prefix,
                                 CompletionAcceptCallback accept,
                                 CompletionRejectCallback reject = {});
    // 默认灰字；Alt+Down 展开最多 5 项。Enter/Tab 始终保留原生终端行为。
    // 同代次批次完整替换旧建议（空批次也会清除）；旧代次一律忽略，不影响新建议。
    bool SetCompletionSuggestions(std::vector<CompletionSuggestion> candidates,
                                  std::uint64_t expected_revision,
                                  std::wstring_view expected_prefix);
    [[nodiscard]] std::size_t completion_candidate_count() const noexcept;
    // UI线程的无副作用资格检查，不消费输出、不修改快照/候选。
    [[nodiscard]] bool CanDisplayCompletionSuggestion(std::wstring_view suffix) const noexcept;
    [[nodiscard]] bool completion_candidates_visible() const noexcept;
    [[nodiscard]] terminal::ClientCompletionReason client_completion_reason() const noexcept;
    void ClearCompletionSuggestion();
    [[nodiscard]] bool has_completion_suggestion() const noexcept;

    void CopySelection();
    [[nodiscard]] std::wstring SelectionText() const;
    void PasteClipboard();
    // 搜索当前屏幕及有上限的回滚缓冲区，选中结果并滚动到可见区域；重复调用会从
    // 当前匹配之后继续，并在末尾循环一次。
    bool FindNext(std::wstring_view query, bool backwards = false, bool match_case = false);
    void ShowFindBar();
    HWND hwnd() const noexcept;
    std::size_t rows() const noexcept;
    std::size_t columns() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_pImpl;
};

} // namespace SLink::ui
