#pragma once

#include "core/status.hpp"

#include <memory>
#ifdef SLINK_LOCAL_TERMINAL_TESTS
#include <functional>
#include <string_view>
#endif

namespace SLink::ui
{
class TerminalControl;
}

namespace SLink::app
{

// 管理一个 Windows ConPTY 及其 cmd.exe 进程树。输入、输出分别在工作线程搬运，
// 大段粘贴或高频输出不会阻塞 UI；Stop 会终止整棵本地子进程树并回收管道句柄。
class LocalTerminalSession final
{
public:
    // 借用终端控件；必须先 Stop/销毁会话，再销毁接收输出的控件。
    explicit LocalTerminalSession(ui::TerminalControl &terminal);
    ~LocalTerminalSession();

    LocalTerminalSession(const LocalTerminalSession &) = delete;
    LocalTerminalSession &operator=(const LocalTerminalSession &) = delete;

    [[nodiscard]] Status Start();
    void Stop() noexcept;

    [[nodiscard]] ui::TerminalControl *terminal() const noexcept;

private:
#ifdef SLINK_LOCAL_TERMINAL_TESTS
    friend struct LocalTerminalSessionTestAccess;
#endif
    struct Impl;
    std::unique_ptr<Impl> m_pImpl;
};

#ifdef SLINK_LOCAL_TERMINAL_TESTS
struct LocalTerminalSessionTestAccess
{
    static void BeforeRead(LocalTerminalSession &, std::function<void()>);
    static void BeforeWrite(LocalTerminalSession &, std::function<void()>);
    static void AfterWrite(LocalTerminalSession &, std::function<void(std::string_view)>);
    static bool Stopping(const LocalTerminalSession &);
    static bool Failed(const LocalTerminalSession &);
    // 只在测试 I/O 闸门保持线程尚未退出时读取，不参与生产线程同步。
    static bool ReadPipeOpen(const LocalTerminalSession &);
    static bool WritePipeOpen(const LocalTerminalSession &);
    static bool QueueInput(LocalTerminalSession &, std::string_view, bool interrupt = false);
};
#endif

} // namespace SLink::app
