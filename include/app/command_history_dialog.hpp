#pragma once

#include <windows.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace SLink::terminal
{
class CommandHistoryService;
}
namespace SLink::ssh
{
class IUiDispatcher;
}

namespace SLink::app
{

// 只传显示名，不让管理窗口持有服务器凭据或可变的配置仓储。
struct CommandHistoryServerName
{
    std::string id;
    std::wstring name;
};

// 仅在用户主动点击设置页入口时打开；history_changed 在 UI 线程通知提示失效。
void ShowCommandHistoryDialog(HWND owner,
                              std::shared_ptr<terminal::CommandHistoryService> history,
                              std::shared_ptr<ssh::IUiDispatcher> dispatcher,
                              std::vector<CommandHistoryServerName> servers,
                              std::function<void()> history_changed = {});

} // namespace SLink::app
