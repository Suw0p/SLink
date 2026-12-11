#pragma once

#include <cstddef>

// 开发构建使用的轻量计时器。只输出固定的操作名与耗时，不记录路径、凭据或终端内容。
#ifdef SLINK_ENABLE_PERF_TRACE

#include "core/logging.hpp"

#include <windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string_view>

namespace SLink::core
{

// 标签固定、存储固定；不能把动态路径/命令作为key，也不让诊断本身创建无限map。
namespace perf_detail
{
inline constexpr std::array labels{"transfer_progress_lock_wait",
                                   "transfer_file_work",
                                   "transfer_queue_refresh",
                                   "terminal_paint",
                                   "terminal_disconnect",
                                   "terminal_ui_output_slice",
                                   "terminal_backpressure",
                                   "terminal_close_cancel",
                                   "terminal_close_native",
                                   "terminal_close_join",
                                   "transfer_mutation"};
struct Window
{
    std::array<std::uint64_t, 256> values{};
    std::size_t count{};
    std::uint64_t samples{}, maximum{};
};
inline std::mutex mutex;
inline std::array<Window, labels.size()> windows;
inline std::uint64_t queue_peak{};
inline std::uint64_t reported_queue_peak{};
} // namespace perf_detail

struct PerfSampleSnapshot
{
    std::uint64_t samples{}, maximum{};
    std::size_t retained{};
};
inline PerfSampleSnapshot ReadPerfSamples(std::string_view label) noexcept
{
    try
    {
        std::scoped_lock lock(perf_detail::mutex);
        for (std::size_t n = 0; n < perf_detail::labels.size(); ++n)
        {
            if (label == perf_detail::labels[n])
            {
                const auto &value = perf_detail::windows[n];
                return {value.samples, value.maximum, value.count};
            }
        }
    }
    catch (...)
    {
    }
    return {};
}
inline void RecordPerfSample(const char *label, std::uint64_t microseconds) noexcept
{
    std::array<std::uint64_t, 256> values{};
    std::size_t count{};
    const char *known{};
    std::uint64_t maximum{};
    try
    {
        {
            std::scoped_lock lock(perf_detail::mutex);
            for (std::size_t n = 0; n < perf_detail::labels.size(); ++n)
            {
                if (!label || std::string_view(label) != perf_detail::labels[n])
                {
                    continue;
                }
                auto &window = perf_detail::windows[n];
                window.values[window.count++] = microseconds;
                ++window.samples;
                window.maximum = (std::max)(window.maximum, microseconds);
                if (window.samples != 1 && window.count < window.values.size() && microseconds < 100'000)
                {
                    return;
                }
                values = window.values;
                count = window.count;
                maximum = window.maximum;
                known = perf_detail::labels[n];
                if (window.count == window.values.size())
                {
                    window.count = 0;
                }
                break;
            }
        }
        if (!known)
        {
            return;
        }
        // 排序和日志输出在采样锁之外，不让日志后端拖住采样生产者。
        std::sort(values.begin(), values.begin() + count);
        LogInfo("SLinkPerf {} p50={}us p95={}us max={}us",
                known,
                values[count / 2],
                values[(count - 1) * 95 / 100],
                maximum);
    }
    catch (...)
    {
    }
}
inline void RecordTerminalQueuePeak(std::size_t bytes) noexcept
{
    try
    {
        {
            std::scoped_lock lock(perf_detail::mutex);
            if (bytes <= perf_detail::queue_peak)
            {
                return;
            }
            perf_detail::queue_peak = bytes;
            if (bytes - perf_detail::reported_queue_peak < 64U * 1024U)
            {
                return;
            }
            perf_detail::reported_queue_peak = bytes;
        }
        LogInfo("SLinkPerf terminal_output_queue_peak bytes={}", bytes);
    }
    catch (...)
    {
    }
}

// Observe只记时间戳，由业务锁保护；返回数值后在锁外Publish，避免调试输出拖住生产者。
struct PressureSample
{
    std::uint64_t microseconds{};
    bool completed{};
    void Publish() const noexcept
    {
        if (completed)
        {
            RecordPerfSample("terminal_backpressure", microseconds);
        }
    }
};
class PerfPressure final
{
public:
    PressureSample Observe(bool pressured) noexcept
    {
        const auto now = std::chrono::steady_clock::now();
        if (pressured && !m_bActive)
        {
            m_tSince = now;
            m_bActive = true;
        }
        else if (!pressured && m_bActive)
        {
            m_bActive = false;
            return {static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(now - m_tSince).count()),
                    true};
        }
        return {};
    }

private:
    bool m_bActive{};
    std::chrono::steady_clock::time_point m_tSince{};
};

class PerfScope final
{
public:
    explicit PerfScope(const char *label) noexcept : m_pLabel(label)
    {
    }
    ~PerfScope() noexcept
    {
        const auto elapsed = std::chrono::steady_clock::now() - m_tStarted;
        RecordPerfSample(
            m_pLabel,
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
    }

private:
    const char *m_pLabel;
    std::chrono::steady_clock::time_point m_tStarted{std::chrono::steady_clock::now()};
};

} // namespace SLink::core

#else

namespace SLink::core
{
inline void RecordTerminalQueuePeak(std::size_t) noexcept
{
}
struct PressureSample
{
    void Publish() const noexcept
    {
    }
};
class PerfPressure final
{
public:
    PressureSample Observe(bool) noexcept
    {
        return {};
    }
};
class PerfScope final
{
public:
    explicit PerfScope(const char *) noexcept
    {
    }
};
} // namespace SLink::core

#endif
