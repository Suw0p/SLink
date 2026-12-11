#include "terminal/completion_ranking.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace SLink::terminal
{
namespace
{

using TimePoint = std::chrono::steady_clock::time_point;
using Digest = CompletionRankingFeedback::Digest;

struct TDigestHash
{
    std::size_t operator()(const Digest &tDigest) const noexcept
    {
        std::size_t nResult = 1469598103934665603ULL;
        for (const auto tByte : tDigest)
        {
            nResult = (nResult ^ tByte) * 1099511628211ULL;
        }
        return nResult;
    }
};

bool ValidInputs(const HistoryContext &tContext, std::string_view sCwd, std::string_view sCommand) noexcept
{
    return !tContext.server_id.empty() && tContext.server_id.size() <= 256 && !tContext.username.empty() &&
           tContext.username.size() <= 256 && !tContext.target_identity.empty() &&
           tContext.target_identity.size() <= 4096 && !sCwd.empty() && sCwd.front() == '/' && sCwd.size() <= 32768 &&
           !sCommand.empty() && sCommand.size() <= CommandHistoryService::kMaximumCommandBytes;
}

} // namespace

std::uint8_t CompletionFrequencyWeight(std::uint64_t nUseCount) noexcept
{
    std::uint8_t nWeight{};
    // 使用次数按对数分桶并封顶，避免极高频历史永久压过其他精确匹配候选。
    while (nUseCount > 1 && nWeight < 5)
    {
        nUseCount >>= 1;
        ++nWeight;
    }
    return nWeight;
}

struct CompletionRankingFeedback::Impl
{
    struct PenaltyEntry
    {
        Digest m_tServer{}, m_tScope{};
        std::uint8_t m_nLevel{};
        TimePoint m_tExpires{}, m_tUpdated{};
    };
    struct ScopeEntry
    {
        Digest m_tServer{}, m_tLastCandidate{};
        std::uint8_t m_nStreak{};
        TimePoint m_tExpires{}, m_tUpdated{};
    };

    mutable std::mutex mutex;
    mutable std::unordered_map<Digest, PenaltyEntry, TDigestHash> m_arEntries;
    mutable std::unordered_map<Digest, ScopeEntry, TDigestHash> m_arScopes;
    Clock m_tClock;
    BCRYPT_ALG_HANDLE m_tAlgorithm{};
    DWORD m_nObjectLength{};
    std::array<unsigned char, 32> m_arSalt{};

    explicit Impl(Clock tNow) : m_tClock(std::move(tNow))
    {
        if (!m_tClock)
        {
            m_tClock = []
            {
                return std::chrono::steady_clock::now();
            };
        }
        if (BCryptOpenAlgorithmProvider(&m_tAlgorithm, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) <
            0)
        {
            return;
        }
        DWORD nReceived{};
        if (BCryptGetProperty(m_tAlgorithm,
                              BCRYPT_OBJECT_LENGTH,
                              reinterpret_cast<PUCHAR>(&m_nObjectLength),
                              sizeof(m_nObjectLength),
                              &nReceived,
                              0) < 0 ||
            nReceived != sizeof(m_nObjectLength) || m_nObjectLength == 0 || m_nObjectLength > 64 * 1024 ||
            BCryptGenRandom(
                nullptr, m_arSalt.data(), static_cast<ULONG>(m_arSalt.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        {
            BCryptCloseAlgorithmProvider(m_tAlgorithm, 0);
            m_tAlgorithm = nullptr;
        }
    }
    ~Impl()
    {
        if (m_tAlgorithm)
        {
            BCryptCloseAlgorithmProvider(m_tAlgorithm, 0);
        }
        SecureZeroMemory(m_arSalt.data(), m_arSalt.size());
    }

    std::optional<Digest> Hash(std::string_view sDomain, std::initializer_list<std::string_view> sParts) const
    {
        if (!m_tAlgorithm)
        {
            return {};
        }
        std::vector<unsigned char> arObject(m_nObjectLength);
        struct TObjectWiper
        {
            std::vector<unsigned char> &bytes;
            ~TObjectWiper()
            {
                SecureZeroMemory(bytes.data(), bytes.size());
            }
        } tWipe{arObject};
        struct THashOwner
        {
            BCRYPT_HASH_HANDLE m_tValue{};
            ~THashOwner()
            {
                if (m_tValue)
                {
                    BCryptDestroyHash(m_tValue);
                }
            }
        } tHash;
        if (BCryptCreateHash(m_tAlgorithm,
                             &tHash.m_tValue,
                             arObject.data(),
                             m_nObjectLength,
                             const_cast<PUCHAR>(m_arSalt.data()),
                             static_cast<ULONG>(m_arSalt.size()),
                             0) < 0)
        {
            return {};
        }
        const auto tAppend = [&](std::string_view sText)
        {
            std::array<unsigned char, 8> arLength{};
            for (std::size_t nIndex = 0; nIndex < arLength.size(); ++nIndex)
            {
                arLength[nIndex] = static_cast<unsigned char>(static_cast<std::uint64_t>(sText.size()) >> (nIndex * 8));
            }
            return BCryptHashData(tHash.m_tValue, arLength.data(), static_cast<ULONG>(arLength.size()), 0) >= 0 &&
                   (sText.empty() || BCryptHashData(tHash.m_tValue,
                                                    reinterpret_cast<PUCHAR>(const_cast<char *>(sText.data())),
                                                    static_cast<ULONG>(sText.size()),
                                                    0) >= 0);
        };
        if (!tAppend(sDomain))
        {
            return {};
        }
        for (const auto tPart : sParts)
        {
            if (tPart.size() > (std::numeric_limits<ULONG>::max)() || !tAppend(tPart))
            {
                return {};
            }
        }
        Digest tDigest{};
        if (BCryptFinishHash(tHash.m_tValue, tDigest.data(), static_cast<ULONG>(tDigest.size()), 0) < 0)
        {
            return {};
        }
        return tDigest;
    }

    void Prune(TimePoint tNow) const
    {
        std::erase_if(m_arEntries,
                      [tNow](const auto &tItem)
                      {
                          return tNow >= tItem.second.m_tExpires;
                      });
        std::erase_if(m_arScopes,
                      [tNow](const auto &tItem)
                      {
                          return tNow >= tItem.second.m_tExpires;
                      });
    }

    void EvictScope()
    {
        if (m_arScopes.empty())
        {
            return;
        }
        const auto tOldest = std::min_element(m_arScopes.begin(),
                                              m_arScopes.end(),
                                              [](const auto &tA, const auto &tB)
                                              {
                                                  return tA.second.m_tUpdated < tB.second.m_tUpdated;
                                              });
        const auto tScope = tOldest->first;
        m_arScopes.erase(tOldest);
        std::erase_if(m_arEntries,
                      [&](const auto &tItem)
                      {
                          return tItem.second.m_tScope == tScope;
                      });
    }
};

CompletionRankingFeedback::CompletionRankingFeedback(Clock tClock) noexcept
{
    try
    {
        m_pImpl = std::make_unique<Impl>(std::move(tClock));
    }
    catch (...)
    {
        // 临时反馈不可用只降级为普通排序，不能影响终端创建或输入。
    }
}
CompletionRankingFeedback::~CompletionRankingFeedback() = default;

CompletionRankingFeedback::Token CompletionRankingFeedback::MakeToken(const HistoryContext &tContext,
                                                                      std::string_view sCwd,
                                                                      std::string_view sCommand) const noexcept
{
    try
    {
        if (!m_pImpl || !ValidInputs(tContext, sCwd, sCommand))
        {
            return {};
        }
        std::scoped_lock tLock(m_pImpl->mutex);
        auto tServer = m_pImpl->Hash("completion-server-v1", {tContext.server_id});
        auto tScope = m_pImpl->Hash("completion-scope-v1",
                                    {tContext.server_id, tContext.username, tContext.target_identity, sCwd});
        if (!tServer || !tScope)
        {
            return {};
        }
        const auto tScopeBytes = std::string_view(reinterpret_cast<const char *>(tScope->data()), tScope->size());
        auto tCandidate = m_pImpl->Hash("completion-candidate-v1", {tScopeBytes, sCommand});
        if (!tCandidate)
        {
            return {};
        }
        return {*tServer, *tScope, *tCandidate, true};
    }
    catch (...)
    {
        return {};
    }
}

std::uint8_t CompletionRankingFeedback::Penalty(const Token &tToken) const noexcept
{
    try
    {
        if (!m_pImpl || !tToken.valid)
        {
            return 0;
        }
        std::scoped_lock tLock(m_pImpl->mutex);
        m_pImpl->Prune(m_pImpl->m_tClock());
        const auto tFound = m_pImpl->m_arEntries.find(tToken.candidate);
        if (tFound == m_pImpl->m_arEntries.end() || tFound->second.m_tScope != tToken.scope ||
            tFound->second.m_tServer != tToken.server)
        {
            return 0;
        }
        return tFound->second.m_nLevel;
    }
    catch (...)
    {
        return 0;
    }
}

std::vector<CompletionRankingFeedback::Evaluation> CompletionRankingFeedback::EvaluateBatch(
    const HistoryContext &tContext, std::string_view sCwd, std::span<const std::string_view> arCommands) const noexcept
{
    try
    {
        // 三个来源最多69项。API仍显式有界，不能被误用于整库批量保留令牌。
        if (!m_pImpl || arCommands.size() > 128)
        {
            return {};
        }
        std::vector<Evaluation> arResult(arCommands.size());
        if (arCommands.empty() || !ValidInputs(tContext, sCwd, "probe"))
        {
            return arResult;
        }
        std::scoped_lock tLock(m_pImpl->mutex);
        const auto tServer = m_pImpl->Hash("completion-server-v1", {tContext.server_id});
        const auto tScope = m_pImpl->Hash("completion-scope-v1",
                                          {tContext.server_id, tContext.username, tContext.target_identity, sCwd});
        if (!tServer || !tScope)
        {
            return {};
        }
        m_pImpl->Prune(m_pImpl->m_tClock());
        const auto tScopeBytes = std::string_view(reinterpret_cast<const char *>(tScope->data()), tScope->size());
        for (std::size_t nIndex = 0; nIndex < arCommands.size(); ++nIndex)
        {
            const auto tCommand = arCommands[nIndex];
            if (tCommand.empty() || tCommand.size() > CommandHistoryService::kMaximumCommandBytes)
            {
                continue;
            }
            const auto tCandidate = m_pImpl->Hash("completion-candidate-v1", {tScopeBytes, tCommand});
            if (!tCandidate)
            {
                continue;
            }
            auto &tEvaluated = arResult[nIndex];
            tEvaluated.token = {*tServer, *tScope, *tCandidate, true};
            const auto tFound = m_pImpl->m_arEntries.find(*tCandidate);
            if (tFound != m_pImpl->m_arEntries.end() && tFound->second.m_tServer == *tServer &&
                tFound->second.m_tScope == *tScope)
            {
                tEvaluated.penalty = tFound->second.m_nLevel;
            }
        }
        return arResult;
    }
    catch (...)
    {
        return {};
    }
}

void CompletionRankingFeedback::Reject(const Token &tToken) noexcept
{
    try
    {
        if (!m_pImpl || !m_pImpl->m_tAlgorithm || !tToken.valid)
        {
            return;
        }
        std::scoped_lock tLock(m_pImpl->mutex);
        const auto tNow = m_pImpl->m_tClock();
        m_pImpl->Prune(tNow);
        auto tFound = m_pImpl->m_arScopes.find(tToken.scope);
        if (tFound == m_pImpl->m_arScopes.end())
        {
            if (m_pImpl->m_arScopes.size() >= kMaximumScopes)
            {
                m_pImpl->EvictScope();
            }
            tFound = m_pImpl->m_arScopes.emplace(tToken.scope, Impl::ScopeEntry{}).first;
        }
        auto &tScope = tFound->second;
        tScope.m_nStreak = tScope.m_nStreak && tScope.m_tLastCandidate == tToken.candidate
                               ? (std::min)(std::uint8_t{4}, static_cast<std::uint8_t>(tScope.m_nStreak + 1))
                               : std::uint8_t{1};
        tScope.m_tServer = tToken.server;
        tScope.m_tLastCandidate = tToken.candidate;
        tScope.m_tUpdated = tNow;
        tScope.m_tExpires = tNow + kLifetime;
        if (tScope.m_nStreak < 2)
        {
            return;
        }
        auto tEntry = m_pImpl->m_arEntries.find(tToken.candidate);
        if (tEntry == m_pImpl->m_arEntries.end())
        {
            if (m_pImpl->m_arEntries.size() >= kMaximumEntries)
            {
                const auto tOldest = std::min_element(m_pImpl->m_arEntries.begin(),
                                                      m_pImpl->m_arEntries.end(),
                                                      [](const auto &tA, const auto &tB)
                                                      {
                                                          return tA.second.m_tUpdated < tB.second.m_tUpdated;
                                                      });
                m_pImpl->m_arEntries.erase(tOldest);
            }
            tEntry = m_pImpl->m_arEntries.emplace(tToken.candidate, Impl::PenaltyEntry{}).first;
        }
        auto &tPenalty = tEntry->second;
        tPenalty.m_tServer = tToken.server;
        tPenalty.m_tScope = tToken.scope;
        tPenalty.m_nLevel = (std::max)(tPenalty.m_nLevel, static_cast<std::uint8_t>(tScope.m_nStreak - 1));
        tPenalty.m_tUpdated = tNow;
        tPenalty.m_tExpires = tNow + kLifetime;
    }
    catch (...)
    {
        // 错过一次反馈优于拒绝用户输入；所有持久状态仍只包含摘要。
    }
}

void CompletionRankingFeedback::Accept(const Token &tToken) noexcept
{
    try
    {
        if (!m_pImpl || !tToken.valid)
        {
            return;
        }
        std::scoped_lock tLock(m_pImpl->mutex);
        m_pImpl->m_arEntries.erase(tToken.candidate);
        m_pImpl->m_arScopes.erase(tToken.scope);
    }
    catch (...)
    {
    }
}

void CompletionRankingFeedback::Clear() noexcept
{
    try
    {
        if (!m_pImpl)
        {
            return;
        }
        std::scoped_lock tLock(m_pImpl->mutex);
        m_pImpl->m_arEntries.clear();
        m_pImpl->m_arScopes.clear();
    }
    catch (...)
    {
    }
}

void CompletionRankingFeedback::RemoveServer(std::string_view sServerId) noexcept
{
    try
    {
        if (!m_pImpl)
        {
            return;
        }
        std::scoped_lock tLock(m_pImpl->mutex);
        const auto tServer = m_pImpl->Hash("completion-server-v1", {sServerId});
        if (!tServer)
        {
            m_pImpl->m_arEntries.clear();
            m_pImpl->m_arScopes.clear();
            return;
        }
        std::erase_if(m_pImpl->m_arEntries,
                      [&](const auto &tItem)
                      {
                          return tItem.second.m_tServer == *tServer;
                      });
        std::erase_if(m_pImpl->m_arScopes,
                      [&](const auto &tItem)
                      {
                          return tItem.second.m_tServer == *tServer;
                      });
    }
    catch (...)
    {
        Clear();
    }
}

CompletionRankingFeedback::Stats CompletionRankingFeedback::stats() const noexcept
{
    try
    {
        if (!m_pImpl)
        {
            return {};
        }
        std::scoped_lock tLock(m_pImpl->mutex);
        m_pImpl->Prune(m_pImpl->m_tClock());
        return {m_pImpl->m_arEntries.size(), m_pImpl->m_arScopes.size(), m_pImpl->m_tAlgorithm != nullptr};
    }
    catch (...)
    {
        return {};
    }
}

} // namespace SLink::terminal
