#include "terminal/cached_path_completion.hpp"

#include <algorithm>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace SLink::terminal {
namespace {
constexpr std::size_t kMaximumPathBytes = 4096;

void WipeText(std::string& text) noexcept {
    volatile char* data = text.empty() ? nullptr : text.data();
    for (std::size_t i = 0; i < text.size(); ++i)
        data[i] = 0;
    text.clear();
}

struct TextWiper {
    std::string& text;
    ~TextWiper() {
        WipeText(text);
    }
};

struct SuggestionsWiper {
    std::vector<std::string>& commands;
    bool released{};
    ~SuggestionsWiper() {
        if (!released)
            for (auto& command : commands)
                WipeText(command);
    }
};

bool ValidText(std::string_view text) noexcept {
    for (std::size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        std::uint32_t scalar = first;
        std::size_t tails{};
        if (first >= 0xc2 && first <= 0xdf) {
            scalar &= 0x1f;
            tails = 1;
        } else if (first >= 0xe0 && first <= 0xef) {
            scalar &= 0x0f;
            tails = 2;
        } else if (first >= 0xf0 && first <= 0xf4) {
            scalar &= 0x07;
            tails = 3;
        } else if (first >= 0x80) {
            return false;
        }
        if (tails > text.size() - i)
            return false;
        const auto count = tails;
        while (tails--) {
            const auto tail = static_cast<unsigned char>(text[i++]);
            if ((tail & 0xc0) != 0x80)
                return false;
            scalar = (scalar << 6) | (tail & 0x3f);
        }
        if ((count == 1 && scalar < 0x80) || (count == 2 && scalar < 0x800) ||
            (count == 3 && scalar < 0x10000) || scalar > 0x10ffff ||
            (scalar >= 0xd800 && scalar <= 0xdfff) || scalar < 0x20 ||
            (scalar >= 0x7f && scalar <= 0x9f) || scalar == 0x2028 || scalar == 0x2029 ||
            scalar == 0x061c || scalar == 0x200e || scalar == 0x200f ||
            (scalar >= 0x202a && scalar <= 0x202e) || (scalar >= 0x2066 && scalar <= 0x2069))
            return false;
    }
    return true;
}

bool ValidIdentity(const HistoryContext& value) noexcept {
    return !value.server_id.empty() && value.server_id.size() <= 256 &&
           !value.target_identity.empty() && value.target_identity.size() <= 2048 &&
           !value.username.empty() && value.username.size() <= 256 && ValidText(value.server_id) &&
           ValidText(value.target_identity) && ValidText(value.username);
}

std::string IdentityKey(const HistoryContext& value) {
    std::string result = value.server_id;
    result += '\0';
    result += value.target_identity;
    result += '\0';
    result += value.username;
    return result;
}

// 不做词法消除 '..'：符号链接后的 '..' 可能与简单字符串归一化指向不同目录。
// 只接受已经规范的 POSIX 绝对路径，也不把 Windows 的 /C:/ 路径当作 POSIX home。
std::optional<std::string> DirectoryPath(std::string_view path) {
    if (path.empty() || path.front() != '/' || path.starts_with("//") ||
        path.size() > kMaximumPathBytes || !ValidText(path) ||
        path.find_first_of("\\:") != path.npos)
        return std::nullopt;
    while (path.size() > 1 && path.back() == '/')
        path.remove_suffix(1);
    std::size_t begin = 1;
    while (begin < path.size()) {
        const auto end = path.find('/', begin);
        const auto part = path.substr(begin, end == path.npos ? path.npos : end - begin);
        if (part.empty() || part == "." || part == "..")
            return std::nullopt;
        if (end == path.npos)
            break;
        begin = end + 1;
    }
    return std::string(path);
}

bool SafeName(std::string_view name) noexcept {
    return !name.empty() && name != "." && name != ".." && name.size() <= kMaximumPathBytes &&
           name.find('/') == name.npos && ValidText(name);
}

std::string EscapeName(std::string_view name) {
    std::string result;
    result.reserve(name.size());
    for (const unsigned char ch : name) {
        // 在未引用 token 中，ASCII 非单词字符必须转义，绝不让文件名注入 Shell 语法。
        if (ch < 0x80 && !((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                           (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.'))
            result += '\\';
        result += static_cast<char>(ch);
    }
    return result;
}

struct LiteralWord {
    std::string text;
    char open_quote{};
    bool expand_home{};

    LiteralWord() = default;
    LiteralWord(const LiteralWord&) = delete;
    LiteralWord& operator=(const LiteralWord&) = delete;
    LiteralWord(LiteralWord&& other) noexcept {
        *this = std::move(other);
    }
    LiteralWord& operator=(LiteralWord&& other) noexcept {
        if (this == &other)
            return *this;
        WipeText(text);
        const auto original_size = other.text.size();
        text = std::move(other.text);
        // SSO move 可使源 size==0，却仍留有命令片段。容量足够时重开原逻辑范围，
        // resize 只填零且不分配；长串转移了堆所有权，目标析构负责擦除其缓冲区。
        if (other.text.size() < original_size && other.text.capacity() >= original_size)
            other.text.resize(original_size, '\0');
        WipeText(other.text);
        open_quote = std::exchange(other.open_quote, '\0');
        expand_home = std::exchange(other.expand_home, false);
        return *this;
    }
    ~LiteralWord() {
        WipeText(text);
    }
};

// 这里只理解字面单词，不执行 Shell 展开。保留未闭合引号，方便逐字符输入时补后缀；
// 未引用操作符、变量、通配符和命令替换均拒绝，不从复杂命令中提取“看起来像”的路径。
std::optional<std::vector<LiteralWord>> LiteralWords(std::string_view input) {
    std::vector<LiteralWord> words;
    words.reserve(2); // 本调用只需命令首词与末参数，绝不保留中间密码等参数副本。
    LiteralWord word;
    bool started{};
    bool escaped{};
    for (const char ch : input) {
        if (!started && word.text.capacity() < input.size())
            word.text.reserve(input.size()); // 一次预留，避免明文逐字符扩容遗留副本。
        if (escaped) {
            if (word.open_quote == '"' && ch != '$' && ch != '`' && ch != '"' && ch != '\\')
                word.text += '\\';
            word.text += ch;
            escaped = false;
            continue;
        }
        if (word.open_quote == '\'') {
            if (ch == '\'')
                word.open_quote = 0;
            else
                word.text += ch;
            continue;
        }
        if (ch == '\\') {
            if (word.text.find('/') == word.text.npos)
                word.expand_home = false;
            started = true;
            escaped = true;
            continue;
        }
        if (word.open_quote == '"') {
            if (ch == '"')
                word.open_quote = 0;
            else if (ch == '$' || ch == '`' || ch == '!')
                return std::nullopt;
            else
                word.text += ch;
            continue;
        }
        if (ch == '\'' || ch == '"') {
            if (word.text.find('/') == word.text.npos)
                word.expand_home = false;
            started = true;
            word.open_quote = ch;
        } else if (ch == ' ') {
            if (started) {
                if (words.size() < 2)
                    words.push_back(std::move(word));
                else
                    words.back() = std::move(word);
                word = {};
                started = false;
            }
        } else {
            if (std::string_view("`$;&|<>(){}[]*?!#").find(ch) != std::string_view::npos)
                return std::nullopt;
            if (!started && ch == '~')
                word.expand_home = true;
            started = true;
            word.text += ch;
        }
    }
    if (escaped)
        return std::nullopt;
    if (started || (!input.empty() && input.back() == ' ')) {
        if (words.size() < 2)
            words.push_back(std::move(word));
        else
            words.back() = std::move(word);
    }
    if (words.empty() || words.front().text.empty())
        return std::nullopt;
    return words;
}

std::string EscapeLiteralSuffix(std::string_view suffix, char quote) {
    std::string result;
    for (const unsigned char ch : suffix) {
        if (quote == '\'') {
            if (ch == '\'')
                result += "'\\''";
            else
                result += static_cast<char>(ch);
        } else if (quote == '"') {
            if (ch == '!')
                result += "\"\\!\""; // 历史展开在双引号中也可能启用，转到未引用段转义。
            else {
                if (ch == '$' || ch == '`' || ch == '"' || ch == '\\')
                    result += '\\';
                result += static_cast<char>(ch);
            }
        } else {
            if (ch < 0x80 &&
                !((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.' || ch == '/'))
                result += '\\';
            result += static_cast<char>(ch);
        }
    }
    if (quote)
        result += quote;
    return result;
}

// 仅用于挑选缓存候选。真正的 '..' 必须交给远端 realpath/stat，不能在此宣称等价。
std::optional<std::string> LookupDirectory(std::string_view base, std::string_view relative) {
    auto normalized_base = DirectoryPath(base);
    if (!normalized_base)
        return std::nullopt;
    std::string lookup = std::move(*normalized_base);
    if (lookup.back() != '/')
        lookup += '/';
    lookup += relative;
    if (lookup.size() > kMaximumPathBytes || !ValidText(lookup) ||
        lookup.find_first_of("\\:") != lookup.npos)
        return std::nullopt;
    std::vector<std::string_view> components;
    for (std::size_t begin = 1; begin < lookup.size();) {
        const auto slash = lookup.find('/', begin);
        const auto part = std::string_view(lookup).substr(
            begin, slash == lookup.npos ? lookup.npos : slash - begin);
        if (part == "..") {
            if (!components.empty())
                components.pop_back();
        } else if (!part.empty() && part != ".")
            components.push_back(part);
        if (slash == lookup.npos)
            break;
        begin = slash + 1;
    }
    std::string result = "/";
    for (const auto component : components) {
        if (result.size() > 1)
            result += '/';
        result += component;
    }
    return result;
}
} // namespace

struct CachedPathCompletion::Impl {
    struct Name {
        std::string text;
        bool directory{};
    };
    struct Snapshot {
        std::vector<Name> names;
        TimePoint updated;
        std::size_t bytes{};
    };
    struct Session {
        std::string server_id, home;
        std::uint64_t generation{};
        TimePoint began;
        std::unordered_map<std::string, std::shared_ptr<const Snapshot>> directories;
    };
    mutable std::mutex mutex;
    mutable std::unordered_map<std::string, Session> sessions;
    Clock clock;
    std::uint64_t next_generation{};
    mutable std::uint64_t revision{1};

    explicit Impl(Clock value) : clock(std::move(value)) {
        if (!clock)
            clock = [] {
                return std::chrono::steady_clock::now();
            };
    }

    CachedPathCompletionStats Stats() const noexcept {
        CachedPathCompletionStats result;
        result.sessions = sessions.size();
        for (const auto& [key, session] : sessions) {
            (void)key;
            for (const auto& [path, snapshot] : session.directories) {
                (void)path;
                ++result.directories;
                result.entries += snapshot->names.size();
                result.payload_bytes += snapshot->bytes;
            }
        }
        return result;
    }

    void Prune(TimePoint now) const {
        for (auto& [key, session] : sessions) {
            (void)key;
            if (std::erase_if(session.directories, [now](const auto& item) {
                    return now - item.second->updated >= kLifetime;
                }))
                ++revision;
        }
    }

    bool EvictOldestDirectory() const {
        Session* oldest_session{};
        std::string_view oldest_path;
        TimePoint oldest = TimePoint::max();
        for (auto& [key, session] : sessions) {
            (void)key;
            for (const auto& [path, snapshot] : session.directories)
                if (!oldest_session || snapshot->updated < oldest) {
                    oldest_session = &session;
                    oldest_path = path;
                    oldest = snapshot->updated;
                }
        }
        if (!oldest_session)
            return false;
        oldest_session->directories.erase(std::string(oldest_path));
        ++revision;
        return true;
    }
};

CachedPathCompletion::CachedPathCompletion(Clock clock)
    : impl_(std::make_unique<Impl>(std::move(clock))) {}
CachedPathCompletion::~CachedPathCompletion() = default;

std::uint64_t CachedPathCompletion::BeginSession(HistoryContext identity,
                                                 std::string verified_home) noexcept {
    try {
        if (!ValidIdentity(identity))
            return 0;
        auto home = DirectoryPath(verified_home);
        if (!home) {
            InvalidateServer(identity.server_id);
            return 0;
        }
        auto key = IdentityKey(identity);
        Impl::Session session;
        session.server_id = identity.server_id;
        session.home = std::move(*home);
        session.began = impl_->clock();
        std::scoped_lock lock(impl_->mutex);
        ++impl_->revision;
        std::erase_if(impl_->sessions, [&](const auto& item) {
            return item.second.server_id == identity.server_id;
        });
        while (impl_->sessions.size() >= kMaximumSessions) {
            const auto oldest = std::min_element(
                impl_->sessions.begin(), impl_->sessions.end(), [](const auto& a, const auto& b) {
                    return a.second.began < b.second.began;
                });
            impl_->sessions.erase(oldest);
        }
        if (impl_->next_generation == (std::numeric_limits<std::uint64_t>::max)()) {
            impl_->sessions.clear();
            impl_->next_generation = 0;
        }
        session.generation = ++impl_->next_generation;
        const auto generation = session.generation;
        impl_->sessions.emplace(std::move(key), std::move(session));
        return generation;
    } catch (...) {
        InvalidateServer(identity.server_id);
        return 0;
    }
}

void CachedPathCompletion::EndSession(const HistoryContext& identity,
                                      std::uint64_t generation) noexcept {
    try {
        std::scoped_lock lock(impl_->mutex);
        if (std::erase_if(impl_->sessions, [&](const auto& item) {
                return item.second.generation == generation &&
                       item.second.server_id == identity.server_id;
            }))
            ++impl_->revision;
    } catch (...) {}
}

void CachedPathCompletion::InvalidateServer(std::string_view server_id) noexcept {
    try {
        std::scoped_lock lock(impl_->mutex);
        if (std::erase_if(impl_->sessions, [&](const auto& item) {
                return item.second.server_id == server_id;
            }))
            ++impl_->revision;
    } catch (...) {}
}

void CachedPathCompletion::Clear() noexcept {
    try {
        std::scoped_lock lock(impl_->mutex);
        ++impl_->revision;
        impl_->sessions.clear();
    } catch (...) {}
}

void CachedPathCompletion::StoreDirectory(
    const HistoryContext& identity,
    std::uint64_t generation,
    const transfer::FileUri& directory,
    std::span<const transfer::DirectoryEntry> entries) noexcept {
    try {
        auto path = DirectoryPath(directory.path());
        if (!generation || !ValidIdentity(identity) || !directory.is_sftp() ||
            directory.authority() != identity.server_id || !path)
            return;
        auto snapshot = std::make_shared<Impl::Snapshot>();
        snapshot->updated = impl_->clock();
        snapshot->bytes = path->size();
        // 仅保存已有枚举结果的有界视图，先按确定顺序挑选，再复制明文名称。即使远端
        // 枚举顺序变化，超过预算时也保留相同条目；8000项目录不再截断在前512项。
        struct NameView {
            std::string_view text;
            bool directory{};
        };
        const auto order = [](const NameView& a, const NameView& b) {
            return a.directory != b.directory ? a.directory > b.directory : a.text < b.text;
        };
        std::set<NameView, decltype(order)> selected(order);
        for (const auto& entry : entries) {
            if (!SafeName(entry.name) ||
                (entry.stat.kind != transfer::FileKind::Directory &&
                 entry.stat.kind != transfer::FileKind::Regular) ||
                !entry.uri.is_sftp() || entry.uri.authority() != identity.server_id)
                continue;
            const auto slash = entry.uri.path().rfind('/');
            const auto parent = DirectoryPath(entry.uri.path().substr(0, slash == 0 ? 1 : slash));
            if (!parent || *parent != *path || entry.uri.path().substr(slash + 1) != entry.name)
                continue;
            const bool is_directory = entry.stat.kind == transfer::FileKind::Directory;
            const auto duplicate = selected.find({entry.name, !is_directory});
            if (duplicate != selected.end()) {
                if (!is_directory)
                    continue;
                selected.erase(duplicate); // 异常重复名称按既有规则优先保留目录。
            }
            selected.insert({entry.name, is_directory});
            if (selected.size() > kMaximumEntries)
                selected.erase(std::prev(selected.end()));
        }
        snapshot->names.reserve(selected.size());
        for (const auto& name : selected) {
            if (name.text.size() > kMaximumPayloadBytes - snapshot->bytes)
                continue;
            snapshot->bytes += name.text.size();
            snapshot->names.push_back({std::string(name.text), name.directory});
        }
        const auto key = IdentityKey(identity);
        std::scoped_lock lock(impl_->mutex);
        impl_->Prune(snapshot->updated);
        auto found = impl_->sessions.find(key);
        if (found == impl_->sessions.end() || found->second.generation != generation)
            return;
        ++impl_->revision;
        found->second.directories.erase(*path);
        auto total = impl_->Stats();
        while (total.directories >= kMaximumDirectories ||
               total.entries + snapshot->names.size() > kMaximumEntries ||
               total.payload_bytes + snapshot->bytes > kMaximumPayloadBytes) {
            if (!impl_->EvictOldestDirectory())
                return;
            total = impl_->Stats();
        }
        found->second.directories.emplace(std::move(*path), std::move(snapshot));
    } catch (...) {}
}

std::vector<std::string> CachedPathCompletion::Suggest(const HistoryContext& identity,
                                                       std::string_view prefix,
                                                       std::size_t limit) const noexcept {
    try {
        if (!limit || !ValidIdentity(identity) || prefix.empty() ||
            prefix.size() > CommandHistoryService::kMaximumCommandBytes || !ValidText(prefix) ||
            prefix.find_first_of("\\\"'`$;&|<>(){}[]*?!#\t\r\n") != prefix.npos)
            return {};
        const auto token_begin = prefix.rfind(' ');
        const auto begin = token_begin == prefix.npos ? 0 : token_begin + 1;
        const auto token = prefix.substr(begin);
        if (!token.starts_with('/') && !token.starts_with("~/"))
            return {};
        const auto slash = token.rfind('/');
        const auto directory_prefix = token.substr(0, slash + 1);
        const auto name_prefix = token.substr(slash + 1);
        const auto first_space = prefix.find(' ');
        const auto command_name = prefix.substr(0, first_space);
        const bool directories_only =
            command_name == "cd" || command_name == "pushd" || command_name == "rmdir";
        std::shared_ptr<const Impl::Snapshot> snapshot;
        {
            const auto key = IdentityKey(identity);
            const auto now = impl_->clock();
            std::scoped_lock lock(impl_->mutex);
            impl_->Prune(now);
            const auto session = impl_->sessions.find(key);
            if (session == impl_->sessions.end())
                return {};
            std::string lookup(directory_prefix);
            if (lookup.starts_with("~/"))
                lookup.replace(0, 1, session->second.home == "/" ? "" : session->second.home);
            auto directory = DirectoryPath(lookup);
            if (!directory)
                return {};
            const auto found = session->second.directories.find(*directory);
            if (found == session->second.directories.end())
                return {};
            snapshot = found->second;
        }
        std::vector<std::string> result;
        SuggestionsWiper wipe_results{result};
        limit = (std::min)(limit, kMaximumSuggestionCandidates);
        result.reserve(limit);
        for (const auto& name : snapshot->names) {
            if ((directories_only && !name.directory) || !name.text.starts_with(name_prefix) ||
                (name.text.starts_with('.') && !name_prefix.starts_with('.')))
                continue;
            auto escaped_name = EscapeName(name.text);
            TextWiper wipe_name{escaped_name};
            const auto command_size =
                begin + directory_prefix.size() + escaped_name.size() + (name.directory ? 1 : 0);
            if (command_size > CommandHistoryService::kMaximumCommandBytes)
                continue;
            std::string command;
            TextWiper wipe_command{command};
            command.reserve(command_size);
            command.append(prefix.substr(0, begin));
            command += directory_prefix;
            command += escaped_name;
            if (name.directory)
                command += '/';
            if (command.size() > prefix.size() && command.starts_with(prefix) &&
                command.size() <= CommandHistoryService::kMaximumCommandBytes)
                result.push_back(command);
            if (result.size() == limit)
                break;
        }
        wipe_results.released = true;
        return result;
    } catch (...) {
        return {};
    }
}

std::vector<std::string> CachedPathCompletion::Suggest(const HistoryContext& identity,
                                                       std::string_view prefix,
                                                       std::string_view absolute_cwd,
                                                       std::size_t limit) const noexcept {
    try {
        if (!limit || !ValidIdentity(identity) || prefix.empty() || prefix.front() == ' ' ||
            prefix.size() > CommandHistoryService::kMaximumCommandBytes || !ValidText(prefix))
            return {};
        const auto words = LiteralWords(prefix);
        if (!words)
            return {};
        const auto& word = words->back();
        const auto& token = word.text;
        const bool program = words->size() == 1;
        const bool directories_only = words->front().text == "cd" ||
                                      words->front().text == "pushd" ||
                                      words->front().text == "rmdir";
        const bool home_path = token.starts_with("~/") && word.expand_home;
        const bool absolute = token.starts_with('/');
        if (program && !absolute && !home_path && !token.starts_with("./") &&
            !token.starts_with("../"))
            return {};
        if (token.starts_with('~') && !home_path)
            return {};
        const auto slash = token.rfind('/');
        const auto directory_prefix =
            slash == token.npos ? std::string_view{} : std::string_view(token).substr(0, slash + 1);
        const auto name_prefix =
            std::string_view(token).substr(slash == token.npos ? 0 : slash + 1);
        std::shared_ptr<const Impl::Snapshot> snapshot;
        {
            const auto key = IdentityKey(identity);
            const auto now = impl_->clock();
            std::scoped_lock lock(impl_->mutex);
            impl_->Prune(now);
            const auto session = impl_->sessions.find(key);
            if (session == impl_->sessions.end())
                return {};
            std::optional<std::string> directory;
            if (absolute)
                directory = DirectoryPath(directory_prefix);
            else if (home_path)
                directory = LookupDirectory(session->second.home, directory_prefix.substr(2));
            else
                directory = LookupDirectory(absolute_cwd, directory_prefix);
            if (!directory)
                return {};
            const auto found = session->second.directories.find(*directory);
            if (found == session->second.directories.end())
                return {};
            snapshot = found->second;
        }
        std::vector<std::string> result;
        SuggestionsWiper wipe_results{result};
        limit = (std::min)(limit, kMaximumSuggestionCandidates);
        result.reserve(limit);
        for (const auto& name : snapshot->names) {
            if ((directories_only && !name.directory) || (program && name.directory) ||
                (!program && (token.starts_with('-') ||
                              (directory_prefix.empty() && name.text.starts_with('-')))) ||
                !name.text.starts_with(name_prefix) ||
                (name.text.starts_with('.') && !name_prefix.starts_with('.')))
                continue;
            std::string suffix = name.text.substr(name_prefix.size());
            TextWiper wipe_suffix{suffix};
            if (name.directory)
                suffix += '/';
            auto escaped_suffix = EscapeLiteralSuffix(suffix, word.open_quote);
            TextWiper wipe_escaped{escaped_suffix};
            if (prefix.size() + escaped_suffix.size() > CommandHistoryService::kMaximumCommandBytes)
                continue;
            std::string command;
            TextWiper wipe_command{command};
            command.reserve(prefix.size() + escaped_suffix.size());
            command.append(prefix);
            command += escaped_suffix;
            if (command.size() > prefix.size() &&
                command.size() <= CommandHistoryService::kMaximumCommandBytes)
                result.push_back(command);
            if (result.size() == limit)
                break;
        }
        wipe_results.released = true;
        return result;
    } catch (...) {
        return {};
    }
}

CachedPathCompletionStats CachedPathCompletion::stats() const noexcept {
    try {
        const auto now = impl_->clock();
        std::scoped_lock lock(impl_->mutex);
        impl_->Prune(now);
        return impl_->Stats();
    } catch (...) {
        return {};
    }
}

std::uint64_t CachedPathCompletion::revision() const noexcept {
    try {
        const auto now = impl_->clock();
        std::scoped_lock lock(impl_->mutex);
        impl_->Prune(now);
        return impl_->revision;
    } catch (...) {
        return 0;
    }
}

} // namespace SLink::terminal
