#pragma once

#include <string>

namespace SLink::ui
{

// 页面内短生命周期的展示状态；不写入数据库，也不代表服务器的全局在线状态。
enum class ViewPhase
{
    Idle,
    Connecting,
    Loading,
    Ready,
    Empty,
    Disconnected,
    Error,
};

enum class ViewRecoveryAction
{
    None,
    Retry,
    ManageServer,
};

// 描述单个内容区的反馈与恢复入口；恢复操作由页面按原服务器/路径执行，
// 不能用此展示状态推断后台连接生命周期或触发隐式重连。
struct ViewState
{
    ViewPhase phase{ViewPhase::Idle};
    std::wstring message;
    ViewRecoveryAction action{ViewRecoveryAction::None};
};

} // namespace SLink::ui
