#pragma once

#include <windows.h>
#include "transfer/file_uri.hpp"
#include <shellapi.h>
#include <span>
#include <string>
#include <vector>

namespace SLink::ui::detail
{

// 文件剪贴板的窄 Win32 边界，实现在 transfer_page.cpp。测试可注入失败和虚拟剪贴板，
// 不访问用户的系统剪贴板；生产调用仍直接使用系统 API。
struct TFileClipboardApi
{
    decltype(&OpenClipboard) m_tOpen{&OpenClipboard};
    decltype(&CloseClipboard) m_tClose{&CloseClipboard};
    decltype(&EmptyClipboard) m_tEmpty{&EmptyClipboard};
    decltype(&SetClipboardData) m_tSet{&SetClipboardData};
    decltype(&GetClipboardData) m_tGet{&GetClipboardData};
    decltype(&IsClipboardFormatAvailable) m_tAvailable{&IsClipboardFormatAvailable};
    decltype(&GlobalAlloc) m_tAllocate{&GlobalAlloc};
    decltype(&GlobalFree) m_tFree{&GlobalFree};
    decltype(&GlobalLock) m_tLock{&GlobalLock};
    decltype(&GlobalUnlock) m_tUnlock{&GlobalUnlock};
    decltype(&DragQueryFileW) m_tQuery{&DragQueryFileW};
};

// 仅 SetClipboardData 成功才转交内存所有权；失败路径仍由本函数释放。
bool CopyFilePathsToClipboard(HWND hOwner,
                              std::span<const std::wstring> arPaths,
                              const TFileClipboardApi &tApi = {}) noexcept;
std::vector<transfer::FileUri> ReadClipboardFilePaths(HWND hOwner, const TFileClipboardApi &tApi = {});

} // namespace SLink::ui::detail
