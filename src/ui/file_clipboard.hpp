#pragma once

#include <windows.h>
#include "transfer/file_uri.hpp"
#include <shellapi.h>
#include <span>
#include <string>
#include <vector>

namespace SLink::ui::detail {

// 文件剪贴板的窄 Win32 边界，实现在 transfer_page.cpp。测试可注入失败和虚拟剪贴板，
// 不访问用户的系统剪贴板；生产调用仍直接使用系统 API。
struct FileClipboardApi {
    decltype(&OpenClipboard) open{&OpenClipboard};
    decltype(&CloseClipboard) close{&CloseClipboard};
    decltype(&EmptyClipboard) empty{&EmptyClipboard};
    decltype(&SetClipboardData) set{&SetClipboardData};
    decltype(&GetClipboardData) get{&GetClipboardData};
    decltype(&IsClipboardFormatAvailable) available{&IsClipboardFormatAvailable};
    decltype(&GlobalAlloc) allocate{&GlobalAlloc};
    decltype(&GlobalFree) free{&GlobalFree};
    decltype(&GlobalLock) lock{&GlobalLock};
    decltype(&GlobalUnlock) unlock{&GlobalUnlock};
    decltype(&DragQueryFileW) query{&DragQueryFileW};
};

bool CopyFilePathsToClipboard(HWND owner,
                              std::span<const std::wstring> paths,
                              const FileClipboardApi& api = {}) noexcept;
std::vector<transfer::FileUri> ReadClipboardFilePaths(HWND owner, const FileClipboardApi& api = {});

} // namespace SLink::ui::detail
