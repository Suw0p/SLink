#pragma once

#include "terminal/terminal_buffer.hpp"
#include "terminal/working_directory.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace SLink::terminal
{

enum class ClientCommandInputKind
{
    Text,
    Backspace,
    Delete,
    Left,
    Right,
    Home,
    End,
    KillToStart,
    BackwardKillWord,
    Submit,
    Unsupported,
};

// 仅描述本机观察状态，不携带前缀、路径或密码。诊断可记录固定标识，不记录输入正文。
enum class ClientCompletionReason : std::uint8_t
{
    Ready,
    EmptyLine,
    WaitingForEcho,
    CursorNotAtEnd,
    UnknownPrompt,
    AlternateScreen,
    MouseTracking,
    WrappedLine,
    SensitivePrompt,
    UnsupportedEditing,
    IdentityChanged,
    InputTooLarge,
    InvalidText,
    Submitted,
    OutputChanged,
    ResourceFailure,
    Suspended,
    InputRejected,
    InternalOutput,
    IncompleteOutput,
};

[[nodiscard]] std::string_view ClientCompletionReasonName(ClientCompletionReason reason) noexcept;

// 保守的纯客户端 Unix 命令行观察器，提示符/回显只是启发式判断，不是远端权威状态。
// 仅在用户输入已成功入队后调用 OnInput，协议响应不参与命令跟踪。
// Observe 直接核对终端屏幕，不另建 ANSI 解析器；预测必须等真实回显后才能补全。
class ClientCommandTracker final
{
public:
    static constexpr std::size_t kMaximumCommandBytes = 8 * 1024;

    ClientCommandTracker();
    ~ClientCommandTracker();
    ClientCommandTracker(const ClientCommandTracker &) = delete;
    ClientCommandTracker &operator=(const ClientCommandTracker &) = delete;
    ClientCommandTracker(ClientCommandTracker &&) noexcept;
    ClientCommandTracker &operator=(ClientCommandTracker &&) noexcept;

    void OnInput(ClientCommandInputKind kind, std::wstring_view text = {});
    // Observe after decoded output is applied, including at LF boundaries when a
    // batch contains both the final input echo and the following prompt.
    void Observe(std::span<const TerminalLine> screen,
                 CursorPosition cursor,
                 bool alternate_screen = false,
                 bool mouse_tracking = false);

    // Nonempty, fully echoed, single-physical-line input with the cursor at EOL.
    [[nodiscard]] bool queryable() const noexcept;
    [[nodiscard]] std::optional<std::wstring> QueryPrefix() const;
    [[nodiscard]] std::uint64_t revision() const noexcept;
    [[nodiscard]] ClientCompletionReason reason() const noexcept;
    // UTF-8; only released after Submit, matching echo, and a new empty prompt.
    // This is an observed submission, not proof of execution/success/HISTCONTROL.
    // No password/token argument filtering is performed on ordinary commands.
    [[nodiscard]] std::optional<std::string> TakeSubmittedLine();
    // 命令与提交前目录一起交付，不能在新提示符出现后用执行后的目录回填。
    [[nodiscard]] std::optional<SubmittedClientCommand> TakeSubmittedCommand();
    [[nodiscard]] const WorkingDirectorySnapshot &working_directory() const noexcept;
    void SetVerifiedHomeDirectory(std::string_view home);
    // 仅处理当前远端输出中已经存在的目录声明，不注入命令。OSC7未知身份先暂存；
    // 633/1337无host时要求已有身份；输入期矛盾报告撤销旧目录，不跨提交重放；
    // 执行期报告等匹配空prompt才应用，较新的即时报告会撤销旧暂存。
    // 任何报告都不能解除身份锁或使未知输入变为可采集状态。
    bool ObserveWorkingDirectoryReport(std::string_view host, std::string_view path);
    // 关闭补全期间不观察输出，重新启用前必须作废旧目录，但保留现有身份锁。
    void InvalidateWorkingDirectory() noexcept;

    // Pause this physical input line and discard undelivered records. A mere
    // redraw of the same empty prompt cannot resume unsupported editing.
    void Suspend(ClientCompletionReason reason = ClientCompletionReason::Suspended) noexcept;
    // Use on reconnect/explicit restart; also releases an identity-change lock.
    void Reset() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_pImpl;
};

} // namespace SLink::terminal
