#pragma once

#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <string>

namespace SLink::app {

// 最多四个后台工作线程；同一服务器按入队到期顺序串行，不同服务器可并行。
// "control" 是缓存恢复专用的排他队列，避免恢复扫描与缓存写入并发。
// DLL_THREAD_DETACH/TLS析构只允许快速停止请求，不得等待或调用可能创建线程的入队路径。
class EditorWorkScheduler final {
public:
    using ErrorHandler = std::function<void(std::exception_ptr)>;

    // 首次任务才建立线程；空闲后退出，后续任务自动重建。idle_timeout 是内部资源策略，
    // 不对应用户设置；仍有延迟任务时至少保留一个线程等到其到期。
    explicit EditorWorkScheduler(std::size_t maximum_workers,
                                 ErrorHandler on_error,
                                 std::chrono::milliseconds idle_timeout = std::chrono::seconds(3));
    ~EditorWorkScheduler();
    EditorWorkScheduler(const EditorWorkScheduler&) = delete;
    EditorWorkScheduler& operator=(const EditorWorkScheduler&) = delete;

    // true 表示任务已被接受；停止/空任务返回 false。接受前的资源分配失败抛异常，
    // 调用方必须回滚自己的业务状态；接受后的扩容失败只报告，不影响已接受任务。
    bool
    Enqueue(std::string lane, std::function<void()> action, std::chrono::milliseconds delay = {});
    // 同一 key 只保留最新一个未执行任务，用于逐文档缓存防抖，不影响普通保存任务顺序。
    bool EnqueueLatest(std::string lane,
                       std::string key,
                       std::function<void()> action,
                       std::chrono::milliseconds delay = {});
    void CancelLatest(const std::string& key);
    // 外部调用等待线程完全退出；worker/错误回调中调用只请求停止，随后外部Stop仍完成join。
    // 调度器必须由拥有者线程销毁，不可在它自己的工作回调内析构。
    void Stop();
    // 当前仍运行/等待工作的线程数，不含已经结束但尚待join的句柄。
    // 慢TLS退出可暂占最多同等数量的有限收尾槽，不增加任务并发；全部收尾槽均阻塞
    // 且没有活动worker时，新任务会在接受前快速报资源不足，避免阻塞UI或无界创建线程。
    [[nodiscard]] std::size_t worker_count() const noexcept;
    [[nodiscard]] std::size_t pending_count() const;
#if defined(SLINK_EDITOR_TESTS) || defined(SLINK_EDITOR_SCHEDULER_TEST_EPILOGUE)
    // 独立测试的线程创建故障注入；只拒绝尚未接受任务所需的线程，不丢弃既有任务。
    void FailWorkerStartsForTesting(unsigned count);
#endif

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace SLink::app
