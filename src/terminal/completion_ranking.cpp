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

namespace SLink::terminal {
namespace {

using TimePoint = std::chrono::steady_clock::time_point;
using Digest = CompletionRankingFeedback::Digest;

struct DigestHash {
    std::size_t operator()(const Digest& digest) const noexcept {
        std::size_t result = 1469598103934665603ULL;
        for (const auto byte : digest)
            result = (result ^ byte) * 1099511628211ULL;
        return result;
    }
};

bool ValidInputs(const HistoryContext& context,
                 std::string_view cwd,
                 std::string_view command) noexcept {
    return !context.server_id.empty() && context.server_id.size() <= 256 &&
           !context.username.empty() && context.username.size() <= 256 &&
           !context.target_identity.empty() && context.target_identity.size() <= 4096 &&
           !cwd.empty() && cwd.front() == '/' && cwd.size() <= 32768 && !command.empty() &&
           command.size() <= CommandHistoryService::kMaximumCommandBytes;
}

} // namespace

std::uint8_t CompletionFrequencyWeight(std::uint64_t use_count) noexcept {
    std::uint8_t weight{};
    while (use_count > 1 && weight < 5) {
        use_count >>= 1;
        ++weight;
    }
    return weight;
}

struct CompletionRankingFeedback::Impl {
    struct PenaltyEntry {
        Digest server{}, scope{};
        std::uint8_t level{};
        TimePoint expires{}, updated{};
    };
    struct ScopeEntry {
        Digest server{}, last_candidate{};
        std::uint8_t streak{};
        TimePoint expires{}, updated{};
    };

    mutable std::mutex mutex;
    mutable std::unordered_map<Digest, PenaltyEntry, DigestHash> entries;
    mutable std::unordered_map<Digest, ScopeEntry, DigestHash> scopes;
    Clock clock;
    BCRYPT_ALG_HANDLE algorithm{};
    DWORD object_length{};
    std::array<unsigned char, 32> salt{};

    explicit Impl(Clock now) : clock(std::move(now)) {
        if (!clock)
            clock = [] {
                return std::chrono::steady_clock::now();
            };
        if (BCryptOpenAlgorithmProvider(
                &algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0)
            return;
        DWORD received{};
        if (BCryptGetProperty(algorithm,
                              BCRYPT_OBJECT_LENGTH,
                              reinterpret_cast<PUCHAR>(&object_length),
                              sizeof(object_length),
                              &received,
                              0) < 0 ||
            received != sizeof(object_length) || object_length == 0 || object_length > 64 * 1024 ||
            BCryptGenRandom(nullptr,
                            salt.data(),
                            static_cast<ULONG>(salt.size()),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
            BCryptCloseAlgorithmProvider(algorithm, 0);
            algorithm = nullptr;
        }
    }
    ~Impl() {
        if (algorithm)
            BCryptCloseAlgorithmProvider(algorithm, 0);
        SecureZeroMemory(salt.data(), salt.size());
    }

    std::optional<Digest> Hash(std::string_view domain,
                               std::initializer_list<std::string_view> parts) const {
        if (!algorithm)
            return {};
        std::vector<unsigned char> object(object_length);
        struct ObjectWiper {
            std::vector<unsigned char>& bytes;
            ~ObjectWiper() {
                SecureZeroMemory(bytes.data(), bytes.size());
            }
        } wipe{object};
        struct HashOwner {
            BCRYPT_HASH_HANDLE value{};
            ~HashOwner() {
                if (value)
                    BCryptDestroyHash(value);
            }
        } hash;
        if (BCryptCreateHash(algorithm,
                             &hash.value,
                             object.data(),
                             object_length,
                             const_cast<PUCHAR>(salt.data()),
                             static_cast<ULONG>(salt.size()),
                             0) < 0)
            return {};
        const auto append = [&](std::string_view text) {
            std::array<unsigned char, 8> length{};
            for (std::size_t index = 0; index < length.size(); ++index)
                length[index] = static_cast<unsigned char>(
                    static_cast<std::uint64_t>(text.size()) >> (index * 8));
            return BCryptHashData(
                       hash.value, length.data(), static_cast<ULONG>(length.size()), 0) >= 0 &&
                   (text.empty() ||
                    BCryptHashData(hash.value,
                                   reinterpret_cast<PUCHAR>(const_cast<char*>(text.data())),
                                   static_cast<ULONG>(text.size()),
                                   0) >= 0);
        };
        if (!append(domain))
            return {};
        for (const auto part : parts)
            if (part.size() > (std::numeric_limits<ULONG>::max)() || !append(part))
                return {};
        Digest digest{};
        if (BCryptFinishHash(hash.value, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
            return {};
        return digest;
    }

    void Prune(TimePoint now) const {
        std::erase_if(entries, [now](const auto& item) {
            return now >= item.second.expires;
        });
        std::erase_if(scopes, [now](const auto& item) {
            return now >= item.second.expires;
        });
    }

    void EvictScope() {
        if (scopes.empty())
            return;
        const auto oldest =
            std::min_element(scopes.begin(), scopes.end(), [](const auto& a, const auto& b) {
                return a.second.updated < b.second.updated;
            });
        const auto scope = oldest->first;
        scopes.erase(oldest);
        std::erase_if(entries, [&](const auto& item) {
            return item.second.scope == scope;
        });
    }
};

CompletionRankingFeedback::CompletionRankingFeedback(Clock clock) noexcept {
    try {
        impl_ = std::make_unique<Impl>(std::move(clock));
    } catch (...) {
        // 临时反馈不可用只降级为普通排序，不能影响终端创建或输入。
    }
}
CompletionRankingFeedback::~CompletionRankingFeedback() = default;

CompletionRankingFeedback::Token CompletionRankingFeedback::MakeToken(
    const HistoryContext& context, std::string_view cwd, std::string_view command) const noexcept {
    try {
        if (!impl_ || !ValidInputs(context, cwd, command))
            return {};
        std::scoped_lock lock(impl_->mutex);
        auto server = impl_->Hash("completion-server-v1", {context.server_id});
        auto scope =
            impl_->Hash("completion-scope-v1",
                        {context.server_id, context.username, context.target_identity, cwd});
        if (!server || !scope)
            return {};
        const auto scope_bytes =
            std::string_view(reinterpret_cast<const char*>(scope->data()), scope->size());
        auto candidate = impl_->Hash("completion-candidate-v1", {scope_bytes, command});
        if (!candidate)
            return {};
        return {*server, *scope, *candidate, true};
    } catch (...) {
        return {};
    }
}

std::uint8_t CompletionRankingFeedback::Penalty(const Token& token) const noexcept {
    try {
        if (!impl_ || !token.valid)
            return 0;
        std::scoped_lock lock(impl_->mutex);
        impl_->Prune(impl_->clock());
        const auto found = impl_->entries.find(token.candidate);
        if (found == impl_->entries.end() || found->second.scope != token.scope ||
            found->second.server != token.server)
            return 0;
        return found->second.level;
    } catch (...) {
        return 0;
    }
}

std::vector<CompletionRankingFeedback::Evaluation> CompletionRankingFeedback::EvaluateBatch(
    const HistoryContext& context,
    std::string_view cwd,
    std::span<const std::string_view> commands) const noexcept {
    try {
        // 三个来源最多69项。API仍显式有界，不能被误用于整库批量保留令牌。
        if (!impl_ || commands.size() > 128)
            return {};
        std::vector<Evaluation> result(commands.size());
        if (commands.empty() || !ValidInputs(context, cwd, "probe"))
            return result;
        std::scoped_lock lock(impl_->mutex);
        const auto server = impl_->Hash("completion-server-v1", {context.server_id});
        const auto scope =
            impl_->Hash("completion-scope-v1",
                        {context.server_id, context.username, context.target_identity, cwd});
        if (!server || !scope)
            return {};
        impl_->Prune(impl_->clock());
        const auto scope_bytes =
            std::string_view(reinterpret_cast<const char*>(scope->data()), scope->size());
        for (std::size_t index = 0; index < commands.size(); ++index) {
            const auto command = commands[index];
            if (command.empty() || command.size() > CommandHistoryService::kMaximumCommandBytes)
                continue;
            const auto candidate = impl_->Hash("completion-candidate-v1", {scope_bytes, command});
            if (!candidate)
                continue;
            auto& evaluated = result[index];
            evaluated.token = {*server, *scope, *candidate, true};
            const auto found = impl_->entries.find(*candidate);
            if (found != impl_->entries.end() && found->second.server == *server &&
                found->second.scope == *scope)
                evaluated.penalty = found->second.level;
        }
        return result;
    } catch (...) {
        return {};
    }
}

void CompletionRankingFeedback::Reject(const Token& token) noexcept {
    try {
        if (!impl_ || !impl_->algorithm || !token.valid)
            return;
        std::scoped_lock lock(impl_->mutex);
        const auto now = impl_->clock();
        impl_->Prune(now);
        auto found = impl_->scopes.find(token.scope);
        if (found == impl_->scopes.end()) {
            if (impl_->scopes.size() >= kMaximumScopes)
                impl_->EvictScope();
            found = impl_->scopes.emplace(token.scope, Impl::ScopeEntry{}).first;
        }
        auto& scope = found->second;
        scope.streak =
            scope.streak && scope.last_candidate == token.candidate
                ? (std::min)(std::uint8_t{4}, static_cast<std::uint8_t>(scope.streak + 1))
                : std::uint8_t{1};
        scope.server = token.server;
        scope.last_candidate = token.candidate;
        scope.updated = now;
        scope.expires = now + kLifetime;
        if (scope.streak < 2)
            return;
        auto entry = impl_->entries.find(token.candidate);
        if (entry == impl_->entries.end()) {
            if (impl_->entries.size() >= kMaximumEntries) {
                const auto oldest = std::min_element(
                    impl_->entries.begin(), impl_->entries.end(), [](const auto& a, const auto& b) {
                        return a.second.updated < b.second.updated;
                    });
                impl_->entries.erase(oldest);
            }
            entry = impl_->entries.emplace(token.candidate, Impl::PenaltyEntry{}).first;
        }
        auto& penalty = entry->second;
        penalty.server = token.server;
        penalty.scope = token.scope;
        penalty.level = (std::max)(penalty.level, static_cast<std::uint8_t>(scope.streak - 1));
        penalty.updated = now;
        penalty.expires = now + kLifetime;
    } catch (...) {
        // 错过一次反馈优于拒绝用户输入；所有持久状态仍只包含摘要。
    }
}

void CompletionRankingFeedback::Accept(const Token& token) noexcept {
    try {
        if (!impl_ || !token.valid)
            return;
        std::scoped_lock lock(impl_->mutex);
        impl_->entries.erase(token.candidate);
        impl_->scopes.erase(token.scope);
    } catch (...) {}
}

void CompletionRankingFeedback::Clear() noexcept {
    try {
        if (!impl_)
            return;
        std::scoped_lock lock(impl_->mutex);
        impl_->entries.clear();
        impl_->scopes.clear();
    } catch (...) {}
}

void CompletionRankingFeedback::RemoveServer(std::string_view server_id) noexcept {
    try {
        if (!impl_)
            return;
        std::scoped_lock lock(impl_->mutex);
        const auto server = impl_->Hash("completion-server-v1", {server_id});
        if (!server) {
            impl_->entries.clear();
            impl_->scopes.clear();
            return;
        }
        std::erase_if(impl_->entries, [&](const auto& item) {
            return item.second.server == *server;
        });
        std::erase_if(impl_->scopes, [&](const auto& item) {
            return item.second.server == *server;
        });
    } catch (...) {
        Clear();
    }
}

CompletionRankingFeedback::Stats CompletionRankingFeedback::stats() const noexcept {
    try {
        if (!impl_)
            return {};
        std::scoped_lock lock(impl_->mutex);
        impl_->Prune(impl_->clock());
        return {impl_->entries.size(), impl_->scopes.size(), impl_->algorithm != nullptr};
    } catch (...) {
        return {};
    }
}

} // namespace SLink::terminal
