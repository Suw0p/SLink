#pragma once

#include "terminal/command_history.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace SLink::terminal
{

// 只由真正 Record 的 use_count 计算：1次为0，2..3次为1，4..7次为2，最高5。
// 分桶限制旧高频命令的无限优势，同桶仍按最近使用时间排序。
[[nodiscard]] std::uint8_t CompletionFrequencyWeight(std::uint64_t use_count) noexcept;

// 所有候选来源共用同一临时反馈；仅保留本进程随机盐的摘要，不额外保存命令/目录明文。
// 接受建议只恢复惩罚，不增加使用次数；真实提交后的 Record 才增加数据库已有计数。
class CompletionRankingFeedback final
{
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    using Digest = std::array<unsigned char, 32>;
    static constexpr std::size_t kMaximumEntries = 1024;
    static constexpr std::size_t kMaximumScopes = 128;
    static constexpr auto kLifetime = std::chrono::minutes(5);

    struct Token
    {
        Digest server{}, scope{}, candidate{};
        bool valid{};
    };
    struct Stats
    {
        std::size_t entries{}, scopes{};
        bool enabled{};
    };
    struct Evaluation
    {
        Token token;
        std::uint8_t penalty{};
    };

    explicit CompletionRankingFeedback(Clock clock = {}) noexcept;
    ~CompletionRankingFeedback();
    CompletionRankingFeedback(const CompletionRankingFeedback &) = delete;
    CompletionRankingFeedback &operator=(const CompletionRankingFeedback &) = delete;

    // cwd 未知或摘要服务不可用时返回 invalid：不把不同未知目录混成同一拒绝范围。
    [[nodiscard]] Token
    MakeToken(const HistoryContext &context, std::string_view cwd, std::string_view command) const noexcept;
    [[nodiscard]] std::uint8_t Penalty(const Token &token) const noexcept;
    // 同一轮共享身份/目录摘要，并且只清理一次过期反馈。结果与输入逐项对应；
    // 无效命令得到 invalid/0，资源不可用时整批返回空，调用方降级为普通排序。
    [[nodiscard]] std::vector<Evaluation> EvaluateBatch(const HistoryContext &context,
                                                        std::string_view cwd,
                                                        std::span<const std::string_view> commands) const noexcept;
    // 调用方只在主动、非repeat且有可见建议的Esc上调用。不同候选会断开连续拒绝计数。
    void Reject(const Token &token) noexcept;
    // 接受成功或真实提交观察后调用；只清除本候选惩罚，并中断该目录的连续拒绝序列。
    void Accept(const Token &token) noexcept;
    void Clear() noexcept;
    void RemoveServer(std::string_view server_id) noexcept;
    [[nodiscard]] Stats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_pImpl;
};

} // namespace SLink::terminal
