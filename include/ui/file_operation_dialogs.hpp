#pragma once

#include <windows.h>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace SLink::ui {

// 文件操作对话框只收集并验证用户输入，不执行文件 I/O；调用方负责在对应端点线程
// 应用权限、重命名或递归操作。
struct PermissionDialogResult {
    std::uint32_t permissions{};
    bool recursive{};
};

std::optional<PermissionDialogResult> ShowPermissionDialog(HWND owner,
                                                           std::wstring item_name,
                                                           std::uint32_t current_permissions,
                                                           bool directory);

std::optional<std::wstring>
ShowRenameDialog(HWND owner, std::wstring current_name, bool local_path);

// 认证输入与普通操作弹窗共用主题外壳；仅返回输入，不鉴权、不保存，也不执行命令。
// password=true 时使用系统掩码编辑框；取消轮询用于在连接/程序退出时关闭等待窗口。
std::optional<std::wstring> ShowCredentialPrompt(HWND owner,
                                                 std::wstring title,
                                                 std::wstring prompt,
                                                 bool password = true,
                                                 std::wstring initial_value = {},
                                                 std::function<bool()> cancelled = {});

enum class UnsavedFileChoice {
    Cancel,
    Save,
    Discard,
    KeepDraft
};
// 只返回用户决策；保存、清理草稿等操作仍由编辑控制器执行。
UnsavedFileChoice ShowUnsavedFileDialog(HWND owner, std::wstring document_label);
// 程序内 OK/YESNO 提示框，保留返回值与默认按钮语义；其他按钮类型由系统安全兜底。
int ShowMessageDialog(HWND owner, const wchar_t* message, const wchar_t* title, UINT flags);

} // namespace SLink::ui
