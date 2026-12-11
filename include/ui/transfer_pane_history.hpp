#pragma once

#include "transfer/file_uri.hpp"

#include <cstddef>
#include <functional>
#include <vector>

namespace SLink::ui::detail
{

// 前进/后退是单个文件窗格的交互状态；重放路径时不追加新历史。
class TransferPaneHistory
{
public:
    // 回调返回是否接受导航请求，不代表异步目录读取已成功完成。
    using Request = std::function<bool(const transfer::FileUri &)>;

    void Reset(const transfer::FileUri &location);
    // 新导航截断前进分支；历史重放期间的同步 Record 调用会被忽略。
    void Record(const transfer::FileUri &current, const transfer::FileUri &target);
    bool Navigate(bool forward, const Request &request);

private:
    std::vector<transfer::FileUri> m_arLocations;
    std::size_t m_nIndex{};
    bool m_bReplaying{};
};

} // namespace SLink::ui::detail
