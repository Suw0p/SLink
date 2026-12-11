#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <type_traits>
#include <utility>

namespace SLink::ui::detail
{

// notify 只能发送异步通知，不得执行回调或重入本互斥锁，并静态限定为 noexcept。
// 入队与通知共用短锁，确保通知失败的任务不会先被消费者取走；只撤回本次任务，
// 把捕获对象移回函数参数，在离开互斥区后再析构，保留其他待处理任务。
template <class Notify>
bool EnqueueUiTask(std::mutex &tMutex,
                   std::deque<std::function<void()>> &arTasks,
                   std::function<void()> tCallback,
                   Notify &&tNotify)
{
    static_assert(std::is_nothrow_invocable_r_v<bool, Notify &>);
    if (!tCallback)
    {
        return false;
    }
    bool bAccepted{};
    {
        std::scoped_lock tLock(tMutex);
        arTasks.push_back(std::move(tCallback));
        bAccepted = tNotify();
        if (!bAccepted)
        {
            tCallback = std::move(arTasks.back());
            arTasks.pop_back();
        }
    }
    return bAccepted;
}

} // namespace SLink::ui::detail
