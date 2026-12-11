#include "terminal/command_history.hpp"
#include "terminal/completion_ranking.hpp"

#include "storage/crash_reporter.h"
#include "storage/secure_buffer.h"

#include <Windows.h>
#include <sodium.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <list>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace SLink::terminal {
#ifdef SLINK_HISTORY_TEST_EPILOGUE
namespace test_hooks {
void HistoryWorkerEpilogue();
void HistorySuggestionScanned();
void HistorySuggestionCacheHit();
} // namespace test_hooks
#endif
namespace {
using storage::SecureBuffer;
using storage::SensitiveOperationScope;
using storage::StorageErrc;
using storage::StorageResult;
using storage::StorageStatus;
using Clock = std::chrono::steady_clock;
constexpr std::size_t kKeyBytes = crypto_aead_xchacha20poly1305_ietf_KEYBYTES;
constexpr std::size_t kNonceBytes = crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr std::size_t kMaximumPayload = 48 * 1024;

StorageStatus Error(StorageErrc code, const wchar_t* text) {
    return StorageStatus::Error(code, text);
}
template <class T> StorageResult<T> CancelledQuery() {
    return StorageResult<T>::Failure(
        Error(StorageErrc::locked, L"终端历史状态已变化，请重新查询。"));
}
bool IsCancelled(const CommandHistoryService::SuggestionCancellation& cancellation) noexcept {
    return cancellation && cancellation->load(std::memory_order_relaxed);
}
void Wipe(std::string& value) noexcept {
    if (!value.empty())
        sodium_memzero(value.data(), value.size());
    value.clear();
}
void Wipe(CommandHistoryItem& item) noexcept {
    Wipe(item.command);
    Wipe(item.cwd);
}
struct ItemWiper {
    CommandHistoryItem& item;
    ~ItemWiper() {
        Wipe(item);
    }
};
struct TextWiper {
    std::string& text;
    ~TextWiper() {
        Wipe(text);
    }
};
struct QueryText {
    // Enqueue may reject or replace a query without invoking its lambda. Keep
    // both dump suppression and erasure attached to the queued data itself.
    storage::SensitiveDataLease sensitive;
    std::string cwd;
    std::string text;
    void Clear() noexcept {
        Wipe(cwd);
        Wipe(text);
    }
    ~QueryText() {
        Clear();
    }
};
struct ItemsWiper {
    std::vector<CommandHistoryItem>& items;
    bool active{true};
    ~ItemsWiper() {
        if (active)
            for (auto& item : items)
                Wipe(item);
    }
};
bool ValidUtf8(std::string_view text) noexcept {
    return text.empty() || (text.size() <= static_cast<std::size_t>(INT_MAX) &&
                            MultiByteToWideChar(CP_UTF8,
                                                MB_ERR_INVALID_CHARS,
                                                text.data(),
                                                static_cast<int>(text.size()),
                                                nullptr,
                                                0) > 0);
}
// 历史界面以“一条记录一行”展示原文。拒绝换行、控制符和双向书写控制标记，
// 不因文字本身为 RTL、组合字符或 emoji 而误判。先验证 UTF-8 再顺序读取码点。
bool ValidHistoryText(std::string_view text, bool reject_leading_space = false) noexcept {
    if (!ValidUtf8(text))
        return false;
    for (std::size_t i = 0; i < text.size();) {
        const bool first = i == 0;
        auto cp = static_cast<unsigned char>(text[i++]);
        unsigned scalar = cp;
        if (cp >= 0x80) {
            const unsigned tails = cp < 0xe0 ? 1 : cp < 0xf0 ? 2 : 3;
            scalar = cp & (0x7fU >> (tails + 1));
            for (unsigned j = 0; j < tails; ++j)
                scalar = (scalar << 6) | (static_cast<unsigned char>(text[i++]) & 0x3f);
        }
        if (scalar < 0x20 || (scalar >= 0x7f && scalar <= 0x9f) || scalar == 0x2028 ||
            scalar == 0x2029 || scalar == 0x061c || scalar == 0x200e || scalar == 0x200f ||
            (scalar >= 0x202a && scalar <= 0x202e) || (scalar >= 0x2066 && scalar <= 0x2069))
            return false;
        if (first && reject_leading_space &&
            (scalar == 0x20 || scalar == 0xa0 || scalar == 0x1680 ||
             (scalar >= 0x2000 && scalar <= 0x200a) || scalar == 0x202f || scalar == 0x205f ||
             scalar == 0x3000))
            return false;
    }
    return true;
}

bool ValidContext(const HistoryContext& context) noexcept {
    return !context.server_id.empty() && context.server_id.size() <= 256 &&
           !context.target_identity.empty() && context.target_identity.size() <= 2048 &&
           context.username.size() <= 256 && !context.shell.empty() && context.shell.size() <= 64 &&
           ValidHistoryText(context.server_id) && ValidHistoryText(context.target_identity) &&
           ValidHistoryText(context.username) && ValidHistoryText(context.shell);
}

// 只把单条、可按字面理解的基础命令当作低价值历史。这里不执行 Shell 展开，
// 也不从复合命令里摘出 ls/cd：例如 `cd /work && ./run` 仍是完整业务历史。
// 分类不分配命令参数字符串，只暂存最多 16 字节的当前词并在析构时擦除。
bool IsRoutineShellCommand(std::string_view command) noexcept {
    struct Word {
        std::array<char, 16> bytes{};
        std::size_t size{};
        bool overflow{};
        ~Word() {
            sodium_memzero(bytes.data(), bytes.size());
        }
        [[nodiscard]] bool equals(std::string_view text) const noexcept {
            return !overflow && size == text.size() && std::string_view(bytes.data(), size) == text;
        }
        void append(char value) noexcept {
            if (size < bytes.size())
                bytes[size++] = value;
            else
                overflow = true;
        }
    };
    std::size_t offset{};
    bool valid = true;
    const auto next = [&]() -> std::optional<Word> {
        while (offset < command.size() && command[offset] == ' ')
            ++offset;
        if (offset == command.size())
            return {};
        Word word;
        char quote{};
        while (offset < command.size()) {
            const char value = command[offset++];
            if (!quote && value == ' ')
                break;
            if (quote == '\'') {
                if (value == '\'')
                    quote = 0;
                else
                    word.append(value);
            } else if (value == '\\') {
                if (offset == command.size()) {
                    valid = false;
                    return {};
                }
                const auto escaped = command[offset++];
                if (quote == '"' && escaped != '\\' && escaped != '"' && escaped != '$' &&
                    escaped != '`')
                    word.append('\\');
                word.append(escaped);
            } else if (value == '"') {
                quote = quote == '"' ? 0 : '"';
            } else if (!quote && value == '\'') {
                quote = '\'';
            } else if (value == '$' || value == '`' || value == '!' ||
                       (!quote &&
                        std::string_view(";&|<>(){}*?[]#").find(value) != std::string_view::npos)) {
                valid = false;
                return {};
            } else {
                word.append(value);
            }
        }
        if (quote)
            valid = false;
        return word;
    };
    const auto first = next();
    if (!valid || !first)
        return false;
    const bool directory = first->equals("cd");
    if (!directory && !first->equals("ls") && !first->equals("pwd") && !first->equals("clear"))
        return false;
    bool options_ended{}, have_directory{};
    while (const auto word = next()) {
        if (!valid)
            return false;
        if (!directory)
            continue;
        if (have_directory)
            return false;
        if (!options_ended && word->equals("--")) {
            options_ended = true;
        } else if (!options_ended && (word->equals("-L") || word->equals("-P"))) {
        } else {
            // 只支持普通 cd 导航；未知选项不猜，不误伤可能有特定含义的命令。
            if (!options_ended && word->size > 1 && word->bytes[0] == '-')
                return false;
            have_directory = true;
        }
    }
    return valid;
}

std::vector<HistoryContext> ScopeContexts(HistorySuggestionScope scope) {
    std::vector<HistoryContext> contexts;
    contexts.push_back(std::move(scope.primary));
    if (contexts.front().shell == "client-posix") {
        auto legacy = contexts.front();
        legacy.shell = "bash";
        contexts.push_back(std::move(legacy));
    }
    return contexts;
}
std::int64_t Now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
std::string Hex(std::span<const unsigned char> bytes) {
    std::string result(bytes.size() * 2, '0');
    constexpr char digits[] = "0123456789abcdef";
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        result[i * 2] = digits[bytes[i] >> 4];
        result[i * 2 + 1] = digits[bytes[i] & 15];
    }
    return result;
}
// 长度前缀避免 [ab,c] 与 [a,bc] 发生拼接歧义；带密钥散列不泄露常见命令字典。
std::string Digest(std::span<const std::byte> key,
                   std::string_view domain,
                   std::initializer_list<std::string_view> fields) {
    crypto_generichash_state state;
    crypto_generichash_init(
        &state, reinterpret_cast<const unsigned char*>(key.data()), key.size(), 32);
    crypto_generichash_update(
        &state, reinterpret_cast<const unsigned char*>(domain.data()), domain.size());
    for (auto field : fields) {
        std::array<unsigned char, 8> length{};
        for (unsigned i = 0; i < 8; ++i)
            length[i] = static_cast<unsigned char>(field.size() >> (i * 8));
        crypto_generichash_update(&state, length.data(), length.size());
        crypto_generichash_update(
            &state, reinterpret_cast<const unsigned char*>(field.data()), field.size());
    }
    std::array<unsigned char, 32> digest{};
    crypto_generichash_final(&state, digest.data(), digest.size());
    sodium_memzero(&state, sizeof(state));
    return Hex(digest);
}
std::string Namespace(std::span<const std::byte> key, const HistoryContext& context) {
    return Digest(key,
                  "namespace-v1",
                  {context.server_id, context.target_identity, context.username, context.shell});
}
std::string Dedup(std::span<const std::byte> key, const CommandHistoryItem& item) {
    return Digest(key,
                  "command-v1",
                  {item.context.server_id,
                   item.context.target_identity,
                   item.context.username,
                   item.context.shell,
                   item.cwd,
                   item.command});
}
SecureBuffer Serialize(const CommandHistoryItem& item) {
    const std::array<std::string_view, 6> fields{item.context.server_id,
                                                 item.context.target_identity,
                                                 item.context.username,
                                                 item.context.shell,
                                                 item.cwd,
                                                 item.command};
    std::size_t size = 1;
    for (auto field : fields)
        size += 4 + field.size();
    if (size > kMaximumPayload)
        throw std::length_error("history payload");
    SecureBuffer result(size);
    auto* cursor = result.bytes().data();
    *cursor++ = std::byte{1};
    for (auto field : fields) {
        const auto length = static_cast<std::uint32_t>(field.size());
        for (unsigned i = 0; i < 4; ++i)
            *cursor++ = static_cast<std::byte>((length >> (8 * i)) & 255);
        std::memcpy(cursor, field.data(), field.size());
        cursor += field.size();
    }
    return result;
}
bool Deserialize(std::span<const std::byte> bytes, CommandHistoryItem& item) {
    if (bytes.empty() || bytes.front() != std::byte{1})
        return false;
    bytes = bytes.subspan(1);
    const std::array<std::string*, 6> fields{&item.context.server_id,
                                             &item.context.target_identity,
                                             &item.context.username,
                                             &item.context.shell,
                                             &item.cwd,
                                             &item.command};
    for (auto* field : fields) {
        if (bytes.size() < 4)
            return false;
        std::size_t length = 0;
        for (unsigned i = 0; i < 4; ++i)
            length |= static_cast<std::size_t>(std::to_integer<unsigned char>(bytes[i])) << (i * 8);
        bytes = bytes.subspan(4);
        if (length > bytes.size())
            return false;
        field->assign(reinterpret_cast<const char*>(bytes.data()), length);
        bytes = bytes.subspan(length);
    }
    return bytes.empty() && ValidContext(item.context) && item.cwd.size() <= 32768 &&
           ValidHistoryText(item.cwd) &&
           item.command.size() <= CommandHistoryService::kMaximumCommandBytes &&
           ValidHistoryText(item.command);
}
struct Cipher {
    std::array<unsigned char, kNonceBytes> nonce{};
    std::vector<unsigned char> bytes;
};
Cipher
Encrypt(std::span<const std::byte> key, std::span<const std::byte> plain, std::string_view aad) {
    Cipher result;
    randombytes_buf(result.nonce.data(), result.nonce.size());
    result.bytes.resize(plain.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long length = 0;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(
            result.bytes.data(),
            &length,
            reinterpret_cast<const unsigned char*>(plain.data()),
            plain.size(),
            reinterpret_cast<const unsigned char*>(aad.data()),
            aad.size(),
            nullptr,
            result.nonce.data(),
            reinterpret_cast<const unsigned char*>(key.data())) != 0)
        throw std::runtime_error("history encrypt");
    result.bytes.resize(static_cast<std::size_t>(length));
    return result;
}
std::optional<SecureBuffer>
Decrypt(std::span<const std::byte> key, const Cipher& cipher, std::string_view aad) {
    if (cipher.bytes.size() < crypto_aead_xchacha20poly1305_ietf_ABYTES ||
        cipher.bytes.size() > kMaximumPayload + crypto_aead_xchacha20poly1305_ietf_ABYTES)
        return {};
    SecureBuffer result(cipher.bytes.size());
    unsigned long long length = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(
            reinterpret_cast<unsigned char*>(result.bytes().data()),
            &length,
            nullptr,
            cipher.bytes.data(),
            cipher.bytes.size(),
            reinterpret_cast<const unsigned char*>(aad.data()),
            aad.size(),
            cipher.nonce.data(),
            reinterpret_cast<const unsigned char*>(key.data())) != 0)
        return {};
    // SecureBuffer 分配大小不变，调用者只读取已验证的实际明文部分。
    const auto plain_size = cipher.bytes.size() - crypto_aead_xchacha20poly1305_ietf_ABYTES;
    if (length != plain_size)
        return {};
    return result;
}
// 一次扫描复用一块有界锁页空间；每条记录离开Decode前都会清零，不跨查询缓存明文。
std::optional<std::span<const std::byte>> DecryptScratch(std::span<const std::byte> key,
                                                         const Cipher& cipher,
                                                         std::string_view aad,
                                                         SecureBuffer& scratch) {
    if (cipher.bytes.size() < crypto_aead_xchacha20poly1305_ietf_ABYTES ||
        cipher.bytes.size() > kMaximumPayload + crypto_aead_xchacha20poly1305_ietf_ABYTES)
        return {};
    if (scratch.size() < cipher.bytes.size()) {
        std::size_t capacity = 4096;
        while (capacity < cipher.bytes.size())
            capacity *= 2;
        capacity = std::min(capacity, kMaximumPayload + crypto_aead_xchacha20poly1305_ietf_ABYTES);
        scratch = SecureBuffer(capacity);
    }
    unsigned long long length{};
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(
            reinterpret_cast<unsigned char*>(scratch.bytes().data()),
            &length,
            nullptr,
            cipher.bytes.data(),
            cipher.bytes.size(),
            reinterpret_cast<const unsigned char*>(aad.data()),
            aad.size(),
            cipher.nonce.data(),
            reinterpret_cast<const unsigned char*>(key.data())) != 0)
        return {};
    const auto size = cipher.bytes.size() - crypto_aead_xchacha20poly1305_ietf_ABYTES;
    if (length != size)
        return {};
    return scratch.bytes().first(size);
}
struct Row {
    std::string id, ns, server;
    std::int64_t last_used{};
    std::uint64_t count{1};
    Cipher cipher;
    bool persistent{true};
    std::string aad() const {
        return id + ns + server + ":" + std::to_string(last_used) + ":" + std::to_string(count);
    }
};
struct Statement {
    sqlite3_stmt* value{};
    Statement(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &value, nullptr) != SQLITE_OK)
            throw std::runtime_error("history SQL prepare");
    }
    ~Statement() {
        sqlite3_finalize(value);
    }
    Statement(const Statement&) = delete;
    void Text(int index, std::string_view value_text) {
        if (sqlite3_bind_text(value,
                              index,
                              value_text.data(),
                              static_cast<int>(value_text.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK)
            throw std::runtime_error("history bind");
    }
    void Blob(int index, const void* data, std::size_t size) {
        if (sqlite3_bind_blob(value, index, data, static_cast<int>(size), SQLITE_TRANSIENT) !=
            SQLITE_OK)
            throw std::runtime_error("history bind");
    }
    void Integer(int index, std::int64_t number) {
        sqlite3_bind_int64(value, index, number);
    }
    bool Next() {
        const auto rc = sqlite3_step(value);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE)
            throw std::runtime_error("history SQL step");
        return rc == SQLITE_ROW;
    }
    std::string Text(int index) const {
        const auto* data = sqlite3_column_text(value, index);
        const auto size = sqlite3_column_bytes(value, index);
        return data && size > 0 ? std::string(reinterpret_cast<const char*>(data), size)
                                : std::string{};
    }
};
void Sql(sqlite3* db, const char* text) {
    if (sqlite3_exec(db, text, nullptr, nullptr, nullptr) != SQLITE_OK)
        throw std::runtime_error("history SQL execution");
}
Row ReadRow(const Statement& statement) {
    Row row;
    // 三个索引值均为 256-bit 十六进制散列；损坏库不能先分配任意长度字符串。
    for (int column = 0; column < 3; ++column)
        if (sqlite3_column_bytes(statement.value, column) != 64)
            return row;
    row.id = statement.Text(0);
    row.ns = statement.Text(1);
    row.server = statement.Text(2);
    row.last_used = sqlite3_column_int64(statement.value, 3);
    row.count = static_cast<std::uint64_t>(
        std::max<sqlite3_int64>(1, sqlite3_column_int64(statement.value, 4)));
    const auto nonce_size = sqlite3_column_bytes(statement.value, 5);
    const auto cipher_size = sqlite3_column_bytes(statement.value, 6);
    if (nonce_size == kNonceBytes && cipher_size >= 16 && cipher_size <= kMaximumPayload + 16) {
        std::memcpy(row.cipher.nonce.data(), sqlite3_column_blob(statement.value, 5), kNonceBytes);
        const auto* begin =
            static_cast<const unsigned char*>(sqlite3_column_blob(statement.value, 6));
        row.cipher.bytes.assign(begin, begin + cipher_size);
    }
    return row;
}
constexpr const char* kSelect =
    "SELECT id,ns,server,last_used,use_count,nonce,payload FROM history";
void WipeUndelivered(StorageStatus&) noexcept {}
void WipeUndelivered(StorageResult<std::vector<CommandHistoryItem>>& result) noexcept {
    if (result)
        for (auto& item : result.value())
            Wipe(item);
}
void WipeUndelivered(StorageResult<CommandHistoryPage>& result) noexcept {
    if (result)
        for (auto& item : result.value().items)
            Wipe(item);
}
template <class Callback, class Value> void Deliver(Callback& callback, Value value) noexcept {
    if (callback)
        try {
            callback(std::move(value));
        } catch (...) { /* UI 回调不能终止历史线程。 */
        }
    // A missing callback must not leave the service's plaintext result buffer
    // to an ordinary free. A consumer owns any result moved into its callback.
    WipeUndelivered(value);
}
} // namespace

struct CommandHistoryService::Impl {
    sqlite3* db{};
    SecureBuffer key, queue_key;
    KeyPersistence persist_key;
    mutable std::mutex mutex;
    std::mutex shutdown_mutex;
    std::condition_variable changed;
    std::deque<std::function<void()>> jobs;
    struct WorkerRecord {
        std::jthread thread;
        HANDLE handle{};
        bool join_claimed{};
    };
    // 平凡TLS没有析构动作，Run结束后仍供该线程的其他TLS析构识别所属服务。
    // 新线程从nullptr初始化，不会把OS复用的线程ID/HANDLE误判为历史worker。
    static inline thread_local Impl* worker_owner{};
    // Run返回后仍可能执行线程本地析构。记录保留至真正退出，不能只依据running判断可join。
    std::list<WorkerRecord> workers;
    bool worker_running{}; // mutex 保护；idle退场不销毁密钥、运行期密文和数据库。
    bool stopping{};
    bool storage_paused{}; // 仅历史线程读写；提交结果不确定时禁止继续写入错误密钥。
    CommandHistoryPreferences prefs;
    StorageStatus diagnostic;
    std::uint64_t epoch{1}, policy_epoch{1}, sequence{};
    std::unordered_map<std::string, std::uint64_t> context_epochs;
    std::unordered_set<std::string> removed_servers;
    std::unordered_set<std::string> removed_persistent_servers;
    std::unordered_set<std::string> pending_cleanup_servers;
    std::optional<std::unordered_set<std::string>> pending_prune_allowed;
    std::unordered_map<std::string, std::uint64_t> tombstones;
    std::size_t queued_bytes{};
    std::unordered_map<std::string, Row> pending, runtime;
    std::size_t runtime_bytes{};
    Clock::time_point deadline{Clock::time_point::max()};
    Clock::time_point retry_not_before{Clock::time_point::min()};
    Clock::time_point cleanup_deadline{Clock::time_point::max()};
    // 查询缓存仅由历史线程访问；保留原始密文行和加密前缀，不常驻命令明文。
    struct SuggestionCache {
        std::string scope, query;
        Cipher prefix;
        std::vector<Row> rows;
        std::size_t limit{}, bytes{};
        bool complete{};
        std::uint64_t epoch{}, sequence{};
        sqlite3_int64 sql_changes{};
        Clock::time_point created;
    };
    std::vector<SuggestionCache> suggestion_cache;
    static constexpr std::size_t kSuggestionCacheBytes = 256 * 1024;
    void ClearSuggestionCache() noexcept {
        std::vector<SuggestionCache>{}.swap(suggestion_cache);
    }

    ~Impl() {
        // 工厂后续分配失败时，也先停止线程，再销毁数据库与密钥。
        JoinAllWorkers();
        if (db)
            sqlite3_close_v2(db);
    }
    void Diagnostic(StorageStatus value) {
        std::lock_guard lock(mutex);
        diagnostic = std::move(value);
    }
    std::string ServerKey(std::string_view server) const {
        return Digest(queue_key.bytes(), "server-memory-v1", {server});
    }
    std::string ContextKey(const HistoryContext& context) const {
        return Namespace(queue_key.bytes(), context);
    }
    // 调用方持有mutex。这里从不join：旧线程的TLS析构可重新进入公共API。
    bool EnsureWorkerLocked() {
        if (worker_running)
            return true;
        if (stopping)
            return false;
        try {
            auto& worker = workers.emplace_back();
            try {
                worker.thread = std::jthread([this] {
                    worker_owner = this;
                    Run();
#ifdef SLINK_HISTORY_TEST_EPILOGUE
                    // 测试在Run后、OS loader-lock TLS析构前验证退出期重入。
                    test_hooks::HistoryWorkerEpilogue();
#endif
                });
            } catch (...) {
                workers.pop_back();
                throw;
            }
            worker.handle = worker.thread.native_handle();
            worker_running = true;
            return true;
        } catch (...) {
            worker_running = false;
            return false;
        }
    }
    bool IsWorkerThreadLocked() const noexcept {
        return worker_owner == this;
    }
    void ReapFinishedWorkers() {
        std::list<WorkerRecord> completed;
        {
            std::lock_guard lock(mutex);
            for (auto it = workers.begin(); it != workers.end();) {
                auto current = it++;
                if (!current->join_claimed &&
                    WaitForSingleObject(current->handle, 0) == WAIT_OBJECT_0)
                    completed.splice(completed.end(), workers, current);
            }
        }
        for (auto& worker : completed)
            worker.thread.join(); // 已确认包括TLS析构都完成；仍在锁外回收线程句柄。
    }
    struct WorkerReaper {
        Impl& owner;
        ~WorkerReaper() {
            owner.ReapFinishedWorkers();
        }
    };
    void JoinAllWorkers() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            for (auto& worker : workers)
                worker.join_claimed = true;
        }
        changed.notify_one();
        // 停止后没有新节点；其他回收只处理未claim的节点。保持登记表可见，
        // 被join线程的TLS中若重入Shutdown仍能识别自己，仅请求停止而不反向等待。
        for (auto& worker : workers)
            if (worker.thread.joinable())
                worker.thread.join();
        std::lock_guard lock(mutex);
        workers.clear();
    }
    void Finalize() {
        ClearSuggestionCache();
        if (!db)
            return;
        SensitiveOperationScope sensitive;
        try {
            FlushRows();
        } catch (...) {
            Diagnostic(Error(StorageErrc::io_error, L"终端历史未能全部保存。"));
        }
        // 不等待退避时间，退出时只补偿一次；未完成清理由下次启动 prune 兜底。
        if (!pending_cleanup_servers.empty() || pending_prune_allowed) {
            auto cleaned = CleanupOnce();
            if (!cleaned)
                Diagnostic(std::move(cleaned));
        }
        pending.clear();
        runtime.clear();
        runtime_bytes = 0;
        sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
        sqlite3_close_v2(db);
        db = nullptr;
        key = {};
        queue_key = {};
    }
    void Run() {
        constexpr auto idle_timeout = std::chrono::seconds(5);
        auto idle_deadline = Clock::now() + idle_timeout;
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lock(mutex);
                // 新批次的 500 ms deadline 可能早于先前故障的退避截止时间；
                // 等待较晚者，不能在 deadline 已过而尚不可重试时空转。
                const auto work_deadline =
                    std::min(std::max(deadline, retry_not_before), cleanup_deadline);
                const bool can_retire =
                    pending.empty() && cleanup_deadline == Clock::time_point::max();
                const auto wake =
                    can_retire ? std::min(work_deadline, idle_deadline) : work_deadline;
                changed.wait_until(lock, wake, [this] {
                    return stopping || !jobs.empty();
                });
                if (!jobs.empty()) {
                    job = std::move(jobs.front());
                    jobs.pop_front();
                } else if (stopping)
                    break;
                else if (can_retire && Clock::now() >= idle_deadline) {
                    // 只在SQLite唯一所有者线程回收pager；释放之后重新检查队列，
                    // 与同时到来的请求形成屏障，绝不遗失已接受的工作。
                    lock.unlock();
                    ClearSuggestionCache();
                    sqlite3_exec(db, "PRAGMA shrink_memory", nullptr, nullptr, nullptr);
                    sqlite3_db_release_memory(db);
                    lock.lock();
                    if (!jobs.empty() || stopping)
                        continue;
                    worker_running = false;
                    return;
                }
            }
            SensitiveOperationScope sensitive;
            try {
                if (job)
                    job();
                const auto now = Clock::now();
                if (now >= retry_not_before && (pending.size() >= 20 || now >= deadline))
                    FlushRows();
                if (now >= cleanup_deadline) {
                    auto cleaned = CleanupOnce();
                    if (!cleaned)
                        Diagnostic(std::move(cleaned));
                }
            } catch (...) {
                Diagnostic(
                    Error(StorageErrc::backend_error, L"终端历史操作失败，终端连接不受影响。"));
                // 磁盘异常后延迟重试，避免过期 deadline 令后台线程空转。
                retry_not_before = Clock::now() + std::chrono::seconds(5);
                deadline = retry_not_before;
            }
            idle_deadline = Clock::now() + idle_timeout;
        }
        Finalize();
        std::lock_guard lock(mutex);
        worker_running = false;
    }
    bool Enqueue(std::function<void()> job, std::function<void()> crowded = {}) {
        WorkerReaper reap{*this};
        {
            std::lock_guard lock(mutex);
            // 读取任务捕获少量查询文本；限制数量，避免大量迟到查询占满明文内存。
            if (stopping || jobs.size() >= 4096 || !EnsureWorkerLocked())
                return false;
            if (crowded && jobs.size() >= 64)
                jobs.push_back(std::move(crowded));
            else
                jobs.push_back(std::move(job));
        }
        changed.notify_one();
        return true;
    }
    void Write(const Row& row) {
        Statement statement(db,
                            "INSERT INTO history(id,ns,server,last_used,use_count,nonce,payload) "
                            "VALUES(?,?,?,?,?,?,?) "
                            "ON CONFLICT(id) DO UPDATE SET "
                            "last_used=excluded.last_used,use_count=excluded.use_count,"
                            "nonce=excluded.nonce,payload=excluded.payload");
        statement.Text(1, row.id);
        statement.Text(2, row.ns);
        statement.Text(3, row.server);
        statement.Integer(4, row.last_used);
        statement.Integer(5, static_cast<std::int64_t>(row.count));
        statement.Blob(6, row.cipher.nonce.data(), row.cipher.nonce.size());
        statement.Blob(7, row.cipher.bytes.data(), row.cipher.bytes.size());
        statement.Next();
    }
    bool Removed(const Row& row) const {
        return removed_persistent_servers.contains(row.server) ||
               (pending_prune_allowed && !pending_prune_allowed->contains(row.server));
    }
    void PurgeRemovedCaches() {
        std::erase_if(pending, [this](const auto& pair) {
            return Removed(pair.second);
        });
        std::erase_if(runtime, [this](const auto& pair) {
            if (!Removed(pair.second))
                return false;
            runtime_bytes -= pair.second.cipher.bytes.size();
            return true;
        });
    }
    StorageStatus CleanupOnce() {
        if (pending_cleanup_servers.empty() && !pending_prune_allowed) {
            cleanup_deadline = Clock::time_point::max();
            return StorageStatus::Ok();
        }
        try {
            if (pending_prune_allowed) {
                // 只读取加密服务器索引，不为清理而解密命令/目录。允许集合只留到扫描完成，
                // 后续新建配置仍可正常记录；已发现孤儿的散列则在本运行内保持墓碑。
                Statement servers(db, "SELECT DISTINCT server FROM history");
                while (servers.Next()) {
                    if (sqlite3_column_bytes(servers.value, 0) != 64)
                        continue;
                    auto hash = servers.Text(0);
                    if (!pending_prune_allowed->contains(hash)) {
                        removed_persistent_servers.insert(hash);
                        pending_cleanup_servers.insert(std::move(hash));
                    }
                }
                for (const auto* cache : {&pending, &runtime})
                    for (const auto& [id, row] : *cache)
                        if (!pending_prune_allowed->contains(row.server)) {
                            removed_persistent_servers.insert(row.server);
                            pending_cleanup_servers.insert(row.server);
                        }
                PurgeRemovedCaches();
                pending_prune_allowed.reset();
            }
            if (!pending_cleanup_servers.empty()) {
                Sql(db, "BEGIN IMMEDIATE");
                try {
                    for (const auto& hash : pending_cleanup_servers) {
                        Statement remove(db, "DELETE FROM history WHERE server=?");
                        remove.Text(1, hash);
                        remove.Next();
                    }
                    Sql(db, "COMMIT");
                } catch (...) {
                    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
                    throw;
                }
                pending_cleanup_servers.clear();
            }
            cleanup_deadline = Clock::time_point::max();
            return StorageStatus::Ok();
        } catch (...) {
            cleanup_deadline = Clock::now() + std::chrono::seconds(5);
            return Error(StorageErrc::io_error, L"清理服务器终端历史失败，后台将重试。");
        }
    }
    void FlushRows() {
        PurgeRemovedCaches();
        if (pending.empty()) {
            deadline = Clock::time_point::max();
            return;
        }
        if (storage_paused)
            throw std::runtime_error("history storage paused");
        Sql(db, "BEGIN IMMEDIATE");
        try {
            std::unordered_set<std::string> namespaces;
            for (const auto& [id, row] : pending) {
                Write(row);
                namespaces.insert(row.ns);
            }
            for (const auto& ns : namespaces) {
                Statement prune(db,
                                "DELETE FROM history WHERE id IN (SELECT id FROM history "
                                "WHERE ns=? ORDER BY last_used DESC,id DESC LIMIT -1 OFFSET 2000)");
                prune.Text(1, ns);
                prune.Next();
            }
            // 单独 COUNT(*) 可直接计数 B-tree；未超配额时不遍历前 20,000 条。
            // 超限时按覆盖索引从最旧端取少量待删 id，同毫秒仍保留较大的 id。
            {
                Statement count(db, "SELECT COUNT(*) FROM history");
                if (!count.Next())
                    throw std::runtime_error("history count failed");
                const auto excess =
                    sqlite3_column_int64(count.value, 0) - static_cast<std::int64_t>(kMaximumItems);
                if (excess > 0) {
                    Statement prune(db,
                                    "DELETE FROM history WHERE id IN (SELECT id FROM history "
                                    "ORDER BY last_used,id LIMIT ?)");
                    prune.Integer(1, excess);
                    prune.Next();
                }
            }
            Sql(db, "COMMIT");
            pending.clear();
            deadline = Clock::time_point::max();
            retry_not_before = Clock::time_point::min();
            if (!runtime.empty())
                BoundRuntime();
        } catch (...) {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    std::optional<Row> Get(std::string_view id) {
        if (auto found = pending.find(std::string(id)); found != pending.end())
            return found->second;
        Statement statement(
            db, "SELECT id,ns,server,last_used,use_count,nonce,payload FROM history WHERE id=?");
        statement.Text(1, id);
        if (statement.Next())
            return ReadRow(statement);
        return {};
    }
    std::optional<CommandHistoryItem> Decode(const Row& row, SecureBuffer& scratch) {
        struct ClearScratch {
            SecureBuffer& value;
            std::size_t written{};
            ~ClearScratch() {
                storage::SecureZero(value.bytes().first(std::min(written, value.size())));
            }
        } clear{scratch, row.cipher.bytes.size()};
        auto decoded = DecryptScratch(key.bytes(), row.cipher, row.aad(), scratch);
        if (!decoded) {
            Diagnostic(Error(StorageErrc::corrupt_data, L"部分终端历史无法验证，已忽略。"));
            return {};
        }
        CommandHistoryItem item;
        ItemWiper item_wiper{item};
        const auto plain_size = row.cipher.bytes.size() - crypto_aead_xchacha20poly1305_ietf_ABYTES;
        if (!Deserialize(decoded->first(plain_size), item) || Dedup(key.bytes(), item) != row.id ||
            Namespace(key.bytes(), item.context) != row.ns ||
            Digest(key.bytes(), "server-v1", {item.context.server_id}) != row.server) {
            Wipe(item);
            Diagnostic(Error(StorageErrc::corrupt_data, L"部分终端历史无法验证，已忽略。"));
            return {};
        }
        item.id = row.id;
        item.last_used = row.last_used;
        item.use_count = row.count;
        item.persistent = row.persistent;
        return item;
    }
    void BoundRuntime() {
        // 运行期历史也只保存密文；超过字节/条数/分区限额按最旧记录回收。
        std::unordered_map<std::string, std::size_t> counts;
        for (const auto& [id, row] : runtime)
            ++counts[row.ns];
        for (;;) {
            auto victim = runtime.end();
            for (auto it = runtime.begin(); it != runtime.end(); ++it) {
                const bool overflow = counts[it->second.ns] > kMaximumContextItems;
                if (!overflow && runtime.size() <= kMaximumItems &&
                    runtime_bytes <= kMaximumCacheBytes)
                    continue;
                if (victim == runtime.end() || it->second.last_used < victim->second.last_used)
                    victim = it;
            }
            if (victim == runtime.end())
                break;
            runtime_bytes -= victim->second.cipher.bytes.size();
            --counts[victim->second.ns];
            runtime.erase(victim);
        }
        // 两种保存模式共享配额，不能因为运行期间切换开关而让分区限额翻倍。
        bool overflow = false;
        {
            Statement count(db, "SELECT COUNT(*) FROM history");
            overflow =
                count.Next() && static_cast<std::size_t>(sqlite3_column_int64(count.value, 0)) +
                                        runtime.size() + pending.size() >
                                    kMaximumItems;
        }
        for (const auto& [ns, count] : counts) {
            Statement stored(db, "SELECT COUNT(*) FROM history WHERE ns=?");
            stored.Text(1, ns);
            if (stored.Next() && static_cast<std::size_t>(sqlite3_column_int64(stored.value, 0)) +
                                         count + pending.size() >
                                     kMaximumContextItems)
                overflow = true;
        }
        if (!overflow)
            return;
        struct Metadata {
            std::string id, ns;
            std::int64_t time{};
        };
        std::unordered_map<std::string, Metadata> combined;
        {
            Statement stored(db, "SELECT id,ns,last_used FROM history");
            while (stored.Next()) {
                auto id = stored.Text(0);
                combined.insert_or_assign(
                    id, Metadata{id, stored.Text(1), sqlite3_column_int64(stored.value, 2)});
            }
        }
        for (const auto* cache : {&pending, &runtime})
            for (const auto& [id, row] : *cache)
                combined.insert_or_assign(id, Metadata{id, row.ns, row.last_used});
        std::vector<Metadata> ordered;
        ordered.reserve(combined.size());
        for (auto& [id, metadata] : combined)
            ordered.push_back(std::move(metadata));
        std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
            return a.time != b.time ? a.time > b.time : a.id > b.id;
        });
        counts.clear();
        std::size_t kept = 0;
        std::vector<std::string> evicted;
        for (const auto& metadata : ordered) {
            if (kept < kMaximumItems && counts[metadata.ns] < kMaximumContextItems) {
                ++kept;
                ++counts[metadata.ns];
            } else
                evicted.push_back(metadata.id);
        }
        if (evicted.empty())
            return;
        Sql(db, "BEGIN IMMEDIATE");
        try {
            for (const auto& id : evicted) {
                Statement remove(db, "DELETE FROM history WHERE id=?");
                remove.Text(1, id);
                remove.Next();
            }
            Sql(db, "COMMIT");
        } catch (...) {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
        for (const auto& id : evicted) {
            pending.erase(id);
            if (auto found = runtime.find(id); found != runtime.end()) {
                runtime_bytes -= found->second.cipher.bytes.size();
                runtime.erase(found);
            }
        }
    }
    void Accept(CommandHistoryItem item, bool persistent) {
        ClearSuggestionCache(); // 入队sequence可先于FIFO中的本次写入变化；写入边界仍须撤销。
        ItemWiper item_wiper{item};
        if (storage_paused)
            throw std::runtime_error("history storage paused");
        const auto id = Dedup(key.bytes(), item);
        Row row;
        row.id = id;
        row.ns = Namespace(key.bytes(), item.context);
        row.server = Digest(key.bytes(), "server-v1", {item.context.server_id});
        if (Removed(row))
            return;
        row.last_used = item.last_used;
        row.persistent = persistent;
        if (auto prior = Get(id))
            row.count = std::min<std::uint64_t>(prior->count + 1, INT64_MAX);
        if (auto found = runtime.find(id); found != runtime.end())
            row.count = std::min<std::uint64_t>(found->second.count + 1, INT64_MAX);
        auto plain = Serialize(item);
        row.cipher = Encrypt(key.bytes(), plain.bytes(), row.aad());
        Wipe(item);
        if (persistent) {
            // 磁盘不可写时仍保持内存有界；不会为历史功能无限缓存新命令。
            if (pending.size() >= 128 && !pending.contains(id))
                throw std::runtime_error("history pending limit");
            pending.insert_or_assign(id, std::move(row));
            if (auto found = runtime.find(id); found != runtime.end()) {
                runtime_bytes -= found->second.cipher.bytes.size();
                runtime.erase(found);
            }
            if (deadline == Clock::time_point::max())
                deadline = Clock::now() + std::chrono::milliseconds(500);
        } else {
            if (auto found = runtime.find(id); found != runtime.end())
                runtime_bytes -= found->second.cipher.bytes.size();
            runtime_bytes += row.cipher.bytes.size();
            runtime.insert_or_assign(id, std::move(row));
            BoundRuntime();
        }
    }
    template <class Visit>
    bool
    Each(Visit visit, std::string_view ns = {}, const SuggestionCancellation& cancellation = {}) {
        if (IsCancelled(cancellation))
            return false;
        if (storage_paused)
            throw std::runtime_error("history storage paused");
        // 逐行验证/解密，仅保留一条临时明文，绝不在启动时缓存整个历史库。
        Statement statement(
            db,
            ns.empty()
                ? kSelect
                : "SELECT id,ns,server,last_used,use_count,nonce,payload FROM history WHERE ns=?");
        if (!ns.empty())
            statement.Text(1, ns);
        while (!IsCancelled(cancellation) && statement.Next()) {
            // SQLite 单次 step 和单条解密有界；取消后不再读取/解密下一条记录。
            if (IsCancelled(cancellation))
                return false;
            auto row = ReadRow(statement);
            if (Removed(row) || pending.contains(row.id) || runtime.contains(row.id))
                continue;
            visit(row);
        }
        for (const auto& [id, row] : pending) {
            if (IsCancelled(cancellation))
                return false;
            if (!Removed(row) && !runtime.contains(id))
                visit(row);
        }
        for (const auto& [id, row] : runtime) {
            if (IsCancelled(cancellation))
                return false;
            if (!Removed(row))
                visit(row);
        }
        return !IsCancelled(cancellation);
    }
    bool Current(std::uint64_t value) const {
        std::lock_guard lock(mutex);
        return value == epoch && !stopping;
    }
    std::vector<CommandHistoryItem> Suggestions(const std::vector<HistoryContext>& contexts,
                                                const std::string& cwd,
                                                const std::string& prefix,
                                                std::size_t limit,
                                                const SuggestionCancellation& cancellation) {
        if (storage_paused)
            throw std::runtime_error("history storage paused");
        std::vector<CommandHistoryItem> results;
        ItemsWiper result_wiper{results};
        SecureBuffer scratch;
        std::vector<std::string> namespaces;
        std::string scope;
        for (const auto& context : contexts) {
            namespaces.push_back(Namespace(key.bytes(), context));
            scope += namespaces.back(); // 每项固定64字符，分区顺序也属于查询身份。
        }
        scope = Digest(queue_key.bytes(), "suggestion-scope-v1", {scope, cwd});
        const auto query = Digest(queue_key.bytes(), "suggestion-query-v1", {scope, prefix});
        std::uint64_t current_epoch{}, current_sequence{};
        {
            std::lock_guard lock(mutex);
            current_epoch = epoch;
            current_sequence = sequence;
        }
        std::erase_if(suggestion_cache, [&](const auto& cached) {
            return cached.epoch != current_epoch || cached.sequence != current_sequence ||
                   cached.sql_changes != sqlite3_total_changes64(db) ||
                   Clock::now() - cached.created >= std::chrono::seconds(5);
        });
        for (const auto& cached : suggestion_cache) {
            if (cached.scope != scope || cached.limit < limit)
                continue;
            bool reusable = cached.query == query;
            if (!reusable && cached.complete) {
                auto prior = Decrypt(queue_key.bytes(), cached.prefix, "suggestion-prefix-v1");
                reusable = prior && prefix.starts_with(std::string_view(
                                        reinterpret_cast<const char*>(prior->bytes().data()),
                                        cached.prefix.bytes.size() - 16));
            }
            if (!reusable)
                continue;
            for (const auto& row : cached.rows) {
                if (IsCancelled(cancellation))
                    return {};
                auto item = Decode(row, scratch);
                if (!item)
                    continue;
                ItemWiper wipe{*item};
                if (item->command.starts_with(prefix) && item->command != prefix &&
                    results.size() < limit)
                    results.push_back(std::move(*item));
            }
#ifdef SLINK_HISTORY_TEST_EPILOGUE
            test_hooks::HistorySuggestionCacheHit();
#endif
            result_wiper.active = false;
            return results;
        }
#ifdef SLINK_HISTORY_TEST_EPILOGUE
        test_hooks::HistorySuggestionScanned();
#endif
        bool truncated{};
        const auto better = [&cwd](const CommandHistoryItem& a, const CommandHistoryItem& b) {
            if (!cwd.empty() && (a.cwd == cwd) != (b.cwd == cwd))
                return a.cwd == cwd;
            const auto a_frequency = CompletionFrequencyWeight(a.use_count);
            const auto b_frequency = CompletionFrequencyWeight(b.use_count);
            if (a_frequency != b_frequency)
                return a_frequency > b_frequency;
            if (a.last_used != b.last_used)
                return a.last_used > b.last_used;
            if (a.use_count != b.use_count)
                return a.use_count > b.use_count;
            return a.id < b.id;
        };
        for (const auto& context : contexts) {
            if (IsCancelled(cancellation))
                return {};
            const auto ns = Namespace(key.bytes(), context);
            const bool completed = Each(
                [&](const Row& row) {
                    if (row.ns != ns || IsCancelled(cancellation))
                        return;
                    auto item = Decode(row, scratch);
                    if (!item)
                        return;
                    ItemWiper item_wiper{*item};
                    if (IsCancelled(cancellation))
                        return;
                    if (!item->command.starts_with(prefix) || item->command == prefix ||
                        IsRoutineShellCommand(item->command)) {
                        Wipe(*item);
                        return;
                    }
                    const auto duplicate =
                        contexts.size() > 1
                            ? std::find_if(results.begin(),
                                           results.end(),
                                           [&](const auto& existing) {
                                               return existing.command == item->command;
                                           })
                            : results.end();
                    const bool replaced = duplicate != results.end();
                    if (replaced) {
                        if (!better(*item, *duplicate))
                            return;
                        Wipe(*duplicate);
                        *duplicate = std::move(*item);
                    } else
                        results.push_back(std::move(*item));
                    // 固定小候选集按插入顺序调整，不为每条命中重新全排序。
                    for (std::size_t i = results.size();
                         i > 1 && better(results[i - 1], results[i - 2]);
                         --i)
                        std::swap(results[i - 1], results[i - 2]);
                    // 替换跨分区重复项可能改变中间位置；只有这条路径需要完整排序。
                    if (replaced)
                        std::sort(results.begin(), results.end(), better);
                    if (results.size() > limit) {
                        truncated = true;
                        Wipe(results.back());
                        results.pop_back();
                    }
                },
                ns,
                cancellation);
            if (!completed)
                return {}; // result_wiper 擦除取消前已收集的有界候选。
        }
        // 缓存失败只降级本轮复用，不能丢弃已经找到的建议。
        try {
            SuggestionCache cached;
            cached.scope = scope;
            cached.query = query;
            cached.limit = limit;
            cached.complete = !truncated;
            cached.epoch = current_epoch;
            cached.sequence = current_sequence;
            cached.sql_changes = sqlite3_total_changes64(db);
            cached.created = Clock::now();
            cached.prefix = Encrypt(queue_key.bytes(),
                                    std::as_bytes(std::span(prefix.data(), prefix.size())),
                                    "suggestion-prefix-v1");
            cached.rows.reserve(results.size());
            cached.bytes = sizeof(SuggestionCache) + cached.scope.capacity() +
                           cached.query.capacity() + cached.prefix.bytes.capacity() +
                           cached.rows.capacity() * sizeof(Row);
            for (const auto& item : results) {
                auto row = runtime.find(item.id);
                auto saved = row != runtime.end() ? std::optional<Row>(row->second) : Get(item.id);
                if (!saved)
                    throw std::runtime_error("history cache row unavailable");
                cached.bytes += saved->cipher.bytes.capacity() + saved->id.capacity() +
                                saved->ns.capacity() + saved->server.capacity() + 3;
                if (cached.bytes > kSuggestionCacheBytes)
                    throw std::length_error("history query cache budget");
                cached.rows.push_back(std::move(*saved));
            }
            std::size_t bytes = cached.bytes;
            for (const auto& old : suggestion_cache)
                bytes += old.bytes;
            while (!suggestion_cache.empty() &&
                   (suggestion_cache.size() >= 4 || bytes > kSuggestionCacheBytes)) {
                bytes -= suggestion_cache.front().bytes;
                suggestion_cache.erase(suggestion_cache.begin());
            }
            suggestion_cache.push_back(std::move(cached));
        } catch (...) {}
        result_wiper.active = false;
        return results;
    }
    CommandHistoryPage Page(const CommandHistoryFilter& filter,
                            const std::vector<HistoryContext>& contexts,
                            const std::string& search,
                            std::size_t offset,
                            std::size_t limit) {
        // 管理查询是低频操作；先提交有界批次，使分页总数严格遵守持久化配额。
        FlushRows();
        struct Match {
            std::string id;
            std::int64_t time;
            std::uint64_t count;
        };
        std::vector<Match> matches;
        SecureBuffer scratch;
        Each([&](const Row& row) {
            auto item = Decode(row, scratch);
            if (!item)
                return;
            ItemWiper item_wiper{*item};
            const bool match =
                (contexts.empty() ||
                 std::find(contexts.begin(), contexts.end(), item->context) != contexts.end()) &&
                (filter.server_id.empty() || item->context.server_id == filter.server_id) &&
                (filter.username.empty() || item->context.username == filter.username) &&
                (filter.shell.empty() || item->context.shell == filter.shell) &&
                (search.empty() || item->command.find(search) != std::string::npos);
            if (match)
                matches.push_back({row.id, row.last_used, row.count});
            Wipe(*item);
        });
        std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
            if (a.time != b.time)
                return a.time > b.time;
            if (a.count != b.count)
                return a.count > b.count;
            return a.id < b.id;
        });
        CommandHistoryPage result;
        ItemsWiper result_wiper{result.items};
        result.total = matches.size();
        const auto start = std::min(offset, matches.size());
        const auto end =
            start + std::min(matches.size() - start, std::min<std::size_t>(limit, 100));
        for (auto i = start; i < end; ++i) {
            std::optional<Row> row;
            if (auto found = runtime.find(matches[i].id); found != runtime.end())
                row = found->second;
            else
                row = Get(matches[i].id);
            if (row)
                if (auto item = Decode(*row, scratch))
                    result.items.push_back(std::move(*item));
        }
        result_wiper.active = false;
        return result;
    }
    StorageStatus Rotate() {
        if (storage_paused)
            return Error(StorageErrc::io_error, L"历史存储提交结果不确定，请重启后重试。");
        if (!persist_key)
            return Error(StorageErrc::unsupported,
                         L"未配置历史密钥保存接口，无法安全清空全部历史。");
        SecureBuffer next(kKeyBytes), ring(kKeyBytes * 2);
        randombytes_buf(next.bytes().data(), next.size());
        std::memcpy(ring.bytes().data(), key.bytes().data(), kKeyBytes);
        std::memcpy(ring.bytes().data() + kKeyBytes, next.bytes().data(), kKeyBytes);
        // 两槽临时密钥环与库内 active_key_id 配合，使任意崩溃点均可选择正确密钥。
        auto saved = persist_key(std::string(kVaultKeyName), ring.bytes());
        if (!saved)
            return saved;
        bool committing = false;
        try {
            Sql(db, "BEGIN IMMEDIATE");
            Sql(db, "DELETE FROM history");
            Statement active(db,
                             "INSERT OR REPLACE INTO meta(key,value) VALUES('active_key_id',?)");
            active.Text(1, Digest(next.bytes(), "key-id-v1", {}));
            active.Next();
            committing = true;
            Sql(db, "COMMIT");
        } catch (...) {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            // I/O 错误可能使 COMMIT 结果不确定，不能擅自删掉新槽。重开时由库内
            // active_key_id 选择 old/new；当前实例宁可停用历史，也不带错密钥继续写。
            storage_paused = committing;
            throw;
        }
        pending.clear();
        runtime.clear();
        runtime_bytes = 0;
        pending_cleanup_servers.clear();
        pending_prune_allowed.reset();
        removed_persistent_servers.clear();
        cleanup_deadline = Clock::time_point::max();
        deadline = Clock::time_point::max();
        retry_not_before = Clock::time_point::min();
        key = std::move(next);
        saved = persist_key(std::string(kVaultKeyName), key.bytes());
        if (!saved)
            return saved; // 已逻辑清空，但旧槽未能移除；明确报错，不假称已完成密钥销毁。
        sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
        return StorageStatus::Ok();
    }
};

CommandHistoryService::CommandHistoryService(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
CommandHistoryService::~CommandHistoryService() {
    Shutdown();
}

StorageResult<std::shared_ptr<CommandHistoryService>> CommandHistoryService::Open(
    const std::filesystem::path& path, storage::Vault& vault, KeyPersistence persist_key) {
    using Result = StorageResult<std::shared_ptr<CommandHistoryService>>;
    SensitiveOperationScope sensitive;
    try {
        if (sodium_init() < 0)
            return Result::Failure(Error(StorageErrc::backend_error, L"历史加密初始化失败。"));
        if (path.empty())
            return Result::Failure(Error(StorageErrc::invalid_argument, L"历史数据库路径为空。"));
        if (!path.parent_path().empty())
            std::filesystem::create_directories(path.parent_path());
        auto impl = std::make_unique<Impl>();
        if (sqlite3_open16(path.c_str(), &impl->db) != SQLITE_OK)
            return Result::Failure(Error(StorageErrc::io_error, L"无法打开终端历史数据库。"));
        // 正常加密行不超过 48 KiB；损坏数据库的超长记录应返回错误而不是占尽内存。
        sqlite3_limit(impl->db, SQLITE_LIMIT_LENGTH, 128 * 1024);
        sqlite3_limit(impl->db, SQLITE_LIMIT_SQL_LENGTH, 16 * 1024);
        sqlite3_busy_timeout(impl->db, 500);
        Sql(impl->db,
            "PRAGMA trusted_schema=OFF;PRAGMA secure_delete=ON;PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=FULL;PRAGMA cache_size=-256;PRAGMA mmap_size=0;"
            "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY,value "
            "BLOB);"
            "CREATE TABLE IF NOT EXISTS history(id TEXT PRIMARY KEY,ns TEXT NOT NULL,"
            "server TEXT NOT NULL,last_used INTEGER NOT NULL,use_count INTEGER NOT NULL,"
            "nonce BLOB NOT NULL,payload BLOB NOT NULL);"
            "CREATE INDEX IF NOT EXISTS history_ns ON history(ns,last_used);"
            "CREATE INDEX IF NOT EXISTS history_recency ON history(last_used,id);"
            "CREATE INDEX IF NOT EXISTS history_server ON history(server)");
        std::string active_id;
        {
            Statement active(impl->db, "SELECT value FROM meta WHERE key='active_key_id'");
            if (active.Next())
                active_id = active.Text(0);
        }
        bool has_rows = false;
        {
            Statement rows(impl->db, "SELECT 1 FROM history LIMIT 1");
            has_rows = rows.Next();
        }
        if (has_rows && active_id.empty())
            return Result::Failure(Error(StorageErrc::corrupt_data, L"终端历史缺少密钥标识。"));
        auto stored = vault.Get(std::string(kVaultKeyName));
        if (!stored) {
            if (stored.status().code != StorageErrc::not_found || has_rows || !active_id.empty())
                return Result::Failure(
                    Error(StorageErrc::locked, L"终端历史密钥缺失或保险库未解锁。"));
            SecureBuffer created(kKeyBytes);
            randombytes_buf(created.bytes().data(), created.size());
            auto saved = persist_key ? persist_key(std::string(kVaultKeyName), created.bytes())
                                     : vault.Put(std::string(kVaultKeyName), created.bytes());
            if (!saved)
                return Result::Failure(std::move(saved));
            impl->key = std::move(created);
        } else {
            auto secret = std::move(stored).value();
            if (secret.size() != kKeyBytes && secret.size() != kKeyBytes * 2)
                return Result::Failure(Error(StorageErrc::corrupt_data, L"终端历史密钥格式无效。"));
            std::optional<std::size_t> chosen;
            for (std::size_t offset = 0; offset < secret.size(); offset += kKeyBytes)
                if (active_id.empty() ||
                    Digest(secret.bytes().subspan(offset, kKeyBytes), "key-id-v1", {}) == active_id)
                    chosen = offset;
            if (!chosen)
                return Result::Failure(
                    Error(StorageErrc::authentication_failed, L"终端历史密钥与数据库不匹配。"));
            impl->key = SecureBuffer(kKeyBytes);
            std::memcpy(impl->key.bytes().data(), secret.bytes().data() + *chosen, kKeyBytes);
            if (secret.size() == kKeyBytes * 2 && persist_key) {
                auto saved = persist_key(std::string(kVaultKeyName), impl->key.bytes());
                if (!saved)
                    impl->diagnostic = saved;
            }
        }
        if (active_id.empty()) {
            if (has_rows)
                return Result::Failure(Error(StorageErrc::corrupt_data, L"终端历史缺少密钥标识。"));
            Statement active(impl->db, "INSERT INTO meta(key,value) VALUES('active_key_id',?)");
            active.Text(1, Digest(impl->key.bytes(), "key-id-v1", {}));
            active.Next();
        }
        impl->persist_key = std::move(persist_key);
        impl->queue_key = SecureBuffer(kKeyBytes);
        randombytes_buf(impl->queue_key.bytes().data(), impl->queue_key.size());
        auto service =
            std::shared_ptr<CommandHistoryService>(new CommandHistoryService(std::move(impl)));
        // 打开/校验密钥本身不占用常驻线程；第一次真正入队才创建历史worker。
        sqlite3_db_release_memory(service->impl_->db);
        return Result::Success(std::move(service));
    } catch (...) {
        return Result::Failure(Error(StorageErrc::io_error, L"终端历史不可用，终端连接不受影响。"));
    }
}

void CommandHistoryService::SetPreferences(CommandHistoryPreferences preferences) {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping || (impl_->prefs.enabled == preferences.enabled &&
                                impl_->prefs.persist == preferences.persist))
            return;
        impl_->prefs = preferences;
        ++impl_->epoch;
        // 已退场说明没有待落盘批次；关闭功能不应反而创建一个空闲工作线程。
        if (impl_->worker_running && impl_->jobs.size() < 4096)
            impl_->jobs.emplace_back([impl = impl_.get()] {
                // 设置只影响之后接收的命令。此前已经确认的命令按原 persist 快照落盘，
                // 运行期历史也保留；只有显式删除/清空才销毁已有历史。
                impl->FlushRows();
            });
    }
    impl_->changed.notify_one();
}
CommandHistoryPreferences CommandHistoryService::preferences() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->prefs;
}
StorageStatus CommandHistoryService::status() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->diagnostic;
}
std::uint64_t CommandHistoryService::revision() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->epoch;
}

bool CommandHistoryService::IsRecordable(std::string_view command) noexcept {
    // 内容按用户原文保留；前导空白是显式“不收集”手势，不猜测参数是否敏感。
    return !command.empty() && command.size() <= kMaximumCommandBytes &&
           ValidHistoryText(command, true) && !IsRoutineShellCommand(command);
}

bool CommandHistoryService::Record(HistoryContext context,
                                   std::string cwd,
                                   std::string command,
                                   StatusCallback done) {
    Impl::WorkerReaper reap{*impl_};
    SensitiveOperationScope sensitive;
    TextWiper cwd_wiper{cwd}, command_wiper{command};
    if (!ValidContext(context) || cwd.size() > 32768 || !ValidHistoryText(cwd) ||
        !IsRecordable(command)) {
        Wipe(command);
        Wipe(cwd);
        if (!done) {
            std::lock_guard lock(impl_->mutex);
            return !impl_->stopping; // 被过滤的导航命令没有回调，也没有理由唤醒历史worker。
        }
        return impl_->Enqueue([done = std::move(done)]() mutable {
            Deliver(done, StorageStatus::Ok());
        });
    }
    try {
        struct Packet {
            Cipher cipher;
            std::string context, server;
            std::uint64_t policy{}, generation{}, sequence{};
            std::int64_t time{};
            bool persistent{};
        };
        auto packet = std::make_shared<Packet>();
        CommandHistoryItem item;
        ItemWiper item_wiper{item};
        item.context = std::move(context);
        // Copy before wiping the parameter, including its SSO bytes; a move
        // leaves the source size zero without proving its inline bytes erased.
        item.cwd = cwd;
        item.command = command;
        Wipe(cwd);
        Wipe(command);
        auto plain = Serialize(item);
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping || !impl_->prefs.enabled ||
            impl_->removed_servers.contains(impl_->ServerKey(item.context.server_id))) {
            Wipe(item);
            if (impl_->stopping || (done && impl_->jobs.size() >= 4096))
                return false;
            if (done) {
                if (!impl_->EnsureWorkerLocked())
                    return false;
                impl_->jobs.emplace_back([done = std::move(done)]() mutable {
                    Deliver(done, StorageStatus::Ok());
                });
                impl_->changed.notify_one();
            }
            return true;
        }
        packet->context = impl_->ContextKey(item.context);
        packet->server = impl_->ServerKey(item.context.server_id);
        packet->policy = impl_->policy_epoch;
        packet->generation = impl_->context_epochs[packet->context];
        packet->sequence = ++impl_->sequence;
        packet->time = Now();
        packet->persistent = impl_->prefs.persist;
        packet->cipher = Encrypt(impl_->queue_key.bytes(), plain.bytes(), "queued-history-v1");
        Wipe(item);
        const auto bytes = packet->cipher.bytes.size();
        if (impl_->jobs.size() >= 4096 || impl_->queued_bytes + bytes > kMaximumCacheBytes ||
            !impl_->EnsureWorkerLocked()) {
            impl_->diagnostic =
                Error(StorageErrc::backend_error, L"终端历史队列已满，已跳过本条记录。");
            return false;
        }
        impl_->jobs.emplace_back(
            [impl = impl_.get(), packet, done = std::move(done), bytes]() mutable {
                StorageStatus result;
                try {
                    std::unique_lock guard(impl->mutex);
                    impl->queued_bytes -= bytes;
                    const bool current =
                        packet->policy == impl->policy_epoch &&
                        packet->generation == impl->context_epochs[packet->context] &&
                        !impl->removed_servers.contains(packet->server);
                    if (!current) {
                        guard.unlock();
                        Deliver(done, StorageStatus::Ok());
                        return;
                    }
                    auto decoded =
                        Decrypt(impl->queue_key.bytes(), packet->cipher, "queued-history-v1");
                    CommandHistoryItem decoded_item;
                    ItemWiper decoded_wiper{decoded_item};
                    if (!decoded ||
                        !Deserialize(decoded->bytes().first(packet->cipher.bytes.size() - 16),
                                     decoded_item))
                        throw std::runtime_error("history queue decode");
                    decoded_item.last_used = packet->time;
                    const auto id = Dedup(impl->key.bytes(), decoded_item);
                    const auto tombstone = impl->tombstones.find(id);
                    const bool deleted = tombstone != impl->tombstones.end() &&
                                         packet->sequence <= tombstone->second;
                    guard.unlock();
                    if (!deleted)
                        impl->Accept(std::move(decoded_item), packet->persistent);
                    else
                        Wipe(decoded_item);
                } catch (...) {
                    result =
                        Error(StorageErrc::io_error, L"未能保存终端历史，本次终端操作不受影响。");
                    impl->Diagnostic(result);
                }
                Deliver(done, std::move(result));
            });
        impl_->queued_bytes += bytes;
        impl_->changed.notify_one();
        return true;
    } catch (...) {
        Wipe(command);
        Wipe(cwd);
        impl_->Diagnostic(Error(StorageErrc::backend_error, L"终端历史采集失败。"));
        return false;
    }
}

bool CommandHistoryService::Suggest(HistoryContext context,
                                    std::string cwd,
                                    std::string prefix,
                                    ItemsCallback done,
                                    std::size_t limit,
                                    SuggestionCancellation cancellation) {
    TextWiper cwd_wiper{cwd}, prefix_wiper{prefix};
    return SuggestContexts(
        {std::move(context)}, cwd, prefix, std::move(done), limit, std::move(cancellation));
}
bool CommandHistoryService::Suggest(HistorySuggestionScope scope,
                                    std::string cwd,
                                    std::string prefix,
                                    ItemsCallback done,
                                    std::size_t limit,
                                    SuggestionCancellation cancellation) {
    TextWiper cwd_wiper{cwd}, prefix_wiper{prefix};
    return SuggestContexts(ScopeContexts(std::move(scope)),
                           cwd,
                           prefix,
                           std::move(done),
                           limit,
                           std::move(cancellation));
}
bool CommandHistoryService::SuggestContexts(std::vector<HistoryContext> contexts,
                                            const std::string& cwd,
                                            const std::string& prefix,
                                            ItemsCallback done,
                                            std::size_t limit,
                                            SuggestionCancellation cancellation) {
    if (IsCancelled(cancellation) || contexts.empty() ||
        !std::all_of(contexts.begin(), contexts.end(), ValidContext) || cwd.size() > 32768 ||
        prefix.size() > kMaximumCommandBytes) {
        return impl_->Enqueue(
            [done = std::move(done), cancellation = std::move(cancellation)]() mutable {
                if (IsCancelled(cancellation))
                    Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
                else
                    Deliver(done, StorageResult<std::vector<CommandHistoryItem>>::Success({}));
            });
    }
    std::uint64_t epoch;
    {
        std::lock_guard lock(impl_->mutex);
        epoch = impl_->epoch;
    }
    auto crowded = [impl = impl_.get(), done, epoch, cancellation]() mutable {
        if (!IsCancelled(cancellation) && impl->Current(epoch))
            Deliver(done, StorageResult<std::vector<CommandHistoryItem>>::Success({}));
        else
            Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
    };
    auto query = std::make_shared<QueryText>();
    query->cwd = cwd;
    query->text = prefix;
    return impl_->Enqueue(
        [impl = impl_.get(),
         contexts = std::move(contexts),
         query = std::move(query),
         done = std::move(done),
         cancellation = std::move(cancellation),
         epoch,
         limit]() mutable {
            using Result = StorageResult<std::vector<CommandHistoryItem>>;
            try {
                if (IsCancelled(cancellation) || !impl->Current(epoch)) {
                    query->Clear();
                    Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
                    return;
                }
                bool allowed;
                {
                    std::lock_guard lock(impl->mutex);
                    allowed =
                        impl->prefs.enabled && !impl->removed_servers.contains(
                                                   impl->ServerKey(contexts.front().server_id));
                }
                std::vector<CommandHistoryItem> items;
                ItemsWiper items_wiper{items};
                if (allowed && !query->text.empty() && query->text.size() <= kMaximumCommandBytes)
                    items = impl->Suggestions(
                        contexts,
                        query->cwd,
                        query->text,
                        std::clamp<std::size_t>(limit, 1, kMaximumSuggestionCandidates),
                        cancellation);
                query->Clear();
                if (IsCancelled(cancellation) || !impl->Current(epoch)) {
                    for (auto& item : items)
                        Wipe(item);
                    Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
                    return;
                }
                Deliver(done, Result::Success(std::move(items)));
            } catch (...) {
                query->Clear();
                if (!IsCancelled(cancellation) && impl->Current(epoch))
                    Deliver(done,
                            Result::Failure(
                                Error(StorageErrc::backend_error, L"终端历史建议不可用。")));
                else
                    Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
            }
        },
        std::move(crowded));
}
bool CommandHistoryService::List(std::optional<HistoryContext> context,
                                 std::string search,
                                 ItemsCallback done,
                                 std::size_t limit) {
    TextWiper search_wiper{search};
    std::vector<HistoryContext> contexts;
    if (context)
        contexts.push_back(std::move(*context));
    return ListContexts(std::move(contexts), search, std::move(done), limit);
}
bool CommandHistoryService::List(HistorySuggestionScope scope,
                                 std::string search,
                                 ItemsCallback done,
                                 std::size_t limit) {
    TextWiper search_wiper{search};
    return ListContexts(ScopeContexts(std::move(scope)), search, std::move(done), limit);
}
bool CommandHistoryService::ListContexts(std::vector<HistoryContext> contexts,
                                         const std::string& search,
                                         ItemsCallback done,
                                         std::size_t limit) {
    if (search.size() > kMaximumCommandBytes ||
        !std::all_of(contexts.begin(), contexts.end(), ValidContext)) {
        return impl_->Enqueue([done = std::move(done)]() mutable {
            Deliver(done,
                    StorageResult<std::vector<CommandHistoryItem>>::Failure(
                        Error(StorageErrc::invalid_argument, L"终端历史筛选条件无效。")));
        });
    }
    const auto epoch = revision();
    auto crowded = [impl = impl_.get(), done, epoch]() mutable {
        if (impl->Current(epoch))
            Deliver(done,
                    StorageResult<std::vector<CommandHistoryItem>>::Failure(
                        Error(StorageErrc::backend_error, L"终端历史正在处理记录，请稍后重试。")));
        else
            Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
    };
    auto query = std::make_shared<QueryText>();
    query->text = search;
    return impl_->Enqueue(
        [impl = impl_.get(),
         contexts = std::move(contexts),
         query = std::move(query),
         done = std::move(done),
         limit,
         epoch]() mutable {
            using Result = StorageResult<std::vector<CommandHistoryItem>>;
            try {
                if (!impl->Current(epoch)) {
                    query->Clear();
                    Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
                    return;
                }
                auto page =
                    impl->Page({}, contexts, query->text, 0, std::min<std::size_t>(limit, 100));
                ItemsWiper items_wiper{page.items};
                query->Clear();
                if (!impl->Current(epoch)) {
                    for (auto& item : page.items)
                        Wipe(item);
                    Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
                    return;
                }
                Deliver(done, Result::Success(std::move(page.items)));
            } catch (...) {
                query->Clear();
                if (impl->Current(epoch))
                    Deliver(
                        done,
                        Result::Failure(Error(StorageErrc::backend_error, L"无法读取终端历史。")));
                else
                    Deliver(done, CancelledQuery<std::vector<CommandHistoryItem>>());
            }
        },
        std::move(crowded));
}
bool CommandHistoryService::ListPage(CommandHistoryFilter filter,
                                     std::string search,
                                     std::size_t offset,
                                     std::size_t limit,
                                     PageCallback done) {
    TextWiper search_wiper{search};
    if (search.size() > kMaximumCommandBytes || filter.server_id.size() > 256 ||
        filter.username.size() > 256 || filter.shell.size() > 64) {
        Wipe(search);
        return impl_->Enqueue([done = std::move(done)]() mutable {
            Deliver(done,
                    StorageResult<CommandHistoryPage>::Failure(
                        Error(StorageErrc::invalid_argument, L"终端历史筛选条件无效。")));
        });
    }
    const auto epoch = revision();
    auto crowded = [impl = impl_.get(), done, epoch]() mutable {
        if (impl->Current(epoch))
            Deliver(done,
                    StorageResult<CommandHistoryPage>::Failure(
                        Error(StorageErrc::backend_error, L"终端历史正在处理记录，请稍后重试。")));
        else
            Deliver(done, CancelledQuery<CommandHistoryPage>());
    };
    auto query = std::make_shared<QueryText>();
    query->text = search;
    return impl_->Enqueue(
        [impl = impl_.get(),
         filter = std::move(filter),
         query = std::move(query),
         offset,
         limit,
         done = std::move(done),
         epoch]() mutable {
            using Result = StorageResult<CommandHistoryPage>;
            try {
                if (!impl->Current(epoch)) {
                    query->Clear();
                    Deliver(done, CancelledQuery<CommandHistoryPage>());
                    return;
                }
                auto page = impl->Page(
                    filter, {}, query->text, offset, std::clamp<std::size_t>(limit, 1, 100));
                ItemsWiper items_wiper{page.items};
                query->Clear();
                if (!impl->Current(epoch)) {
                    for (auto& item : page.items)
                        Wipe(item);
                    Deliver(done, CancelledQuery<CommandHistoryPage>());
                    return;
                }
                Deliver(done, Result::Success(std::move(page)));
            } catch (...) {
                query->Clear();
                if (impl->Current(epoch))
                    Deliver(
                        done,
                        Result::Failure(Error(StorageErrc::backend_error, L"无法读取终端历史。")));
                else
                    Deliver(done, CancelledQuery<CommandHistoryPage>());
            }
        },
        std::move(crowded));
}

bool CommandHistoryService::Delete(std::vector<std::string> ids, StatusCallback done) {
    Impl::WorkerReaper reap{*impl_};
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping || impl_->jobs.size() >= 4096 || !impl_->EnsureWorkerLocked())
            return false;
        ++impl_->epoch;
        for (const auto& id : ids)
            impl_->tombstones[id] = impl_->sequence;
        impl_->jobs.emplace_back(
            [impl = impl_.get(), ids = std::move(ids), done = std::move(done)]() mutable {
                impl->ClearSuggestionCache();
                StorageStatus status;
                try {
                    Sql(impl->db, "BEGIN IMMEDIATE");
                    for (const auto& id : ids) {
                        Statement remove(impl->db, "DELETE FROM history WHERE id=?");
                        remove.Text(1, id);
                        remove.Next();
                    }
                    Sql(impl->db, "COMMIT");
                    for (const auto& id : ids) {
                        impl->pending.erase(id);
                        if (auto found = impl->runtime.find(id); found != impl->runtime.end()) {
                            impl->runtime_bytes -= found->second.cipher.bytes.size();
                            impl->runtime.erase(found);
                        }
                    }
                    // FIFO 屏障之前的采集此时已全部处理；无需永久积累逐记录墓碑。
                    {
                        std::lock_guard lock(impl->mutex);
                        for (const auto& id : ids)
                            impl->tombstones.erase(id);
                    }
                } catch (...) {
                    sqlite3_exec(impl->db, "ROLLBACK", nullptr, nullptr, nullptr);
                    status = Error(StorageErrc::io_error, L"删除终端历史失败。");
                    impl->Diagnostic(status);
                }
                Deliver(done, std::move(status));
            });
    }
    impl_->changed.notify_one();
    return true;
}
bool CommandHistoryService::Clear(std::optional<HistoryContext> context, StatusCallback done) {
    std::optional<std::vector<HistoryContext>> contexts;
    if (context)
        contexts = std::vector<HistoryContext>{std::move(*context)};
    return ClearContexts(std::move(contexts), std::move(done));
}
bool CommandHistoryService::Clear(HistorySuggestionScope scope, StatusCallback done) {
    return ClearContexts(ScopeContexts(std::move(scope)), std::move(done));
}
bool CommandHistoryService::ClearContexts(std::optional<std::vector<HistoryContext>> contexts,
                                          StatusCallback done) {
    Impl::WorkerReaper reap{*impl_};
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping || impl_->jobs.size() >= 4096 || !impl_->EnsureWorkerLocked())
            return false;
        ++impl_->epoch;
        if (contexts)
            for (const auto& context : *contexts)
                ++impl_->context_epochs[impl_->ContextKey(context)];
        else
            ++impl_->policy_epoch;
        impl_->jobs.emplace_back(
            [impl = impl_.get(), contexts = std::move(contexts), done = std::move(done)]() mutable {
                impl->ClearSuggestionCache();
                StorageStatus status;
                try {
                    if (!contexts)
                        status = impl->Rotate();
                    else {
                        std::vector<std::string> namespaces;
                        for (const auto& context : *contexts)
                            namespaces.push_back(Namespace(impl->key.bytes(), context));
                        Sql(impl->db, "BEGIN IMMEDIATE");
                        try {
                            for (const auto& ns : namespaces) {
                                Statement remove(impl->db, "DELETE FROM history WHERE ns=?");
                                remove.Text(1, ns);
                                remove.Next();
                            }
                            Sql(impl->db, "COMMIT");
                        } catch (...) {
                            try {
                                Sql(impl->db, "ROLLBACK");
                            } catch (...) {}
                            throw;
                        }
                        const auto includes = [&](const auto& pair) {
                            return std::find(namespaces.begin(),
                                             namespaces.end(),
                                             pair.second.ns) != namespaces.end();
                        };
                        std::erase_if(impl->pending, includes);
                        std::erase_if(impl->runtime, [&](const auto& pair) {
                            if (!includes(pair))
                                return false;
                            impl->runtime_bytes -= pair.second.cipher.bytes.size();
                            return true;
                        });
                    }
                } catch (...) {
                    status = Error(StorageErrc::io_error, L"清空终端历史失败。");
                }
                if (!status)
                    impl->Diagnostic(status);
                Deliver(done, std::move(status));
            });
    }
    impl_->changed.notify_one();
    return true;
}
bool CommandHistoryService::RemoveServer(std::string server_id, StatusCallback done) {
    Impl::WorkerReaper reap{*impl_};
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping)
            return false;
        // 即使队列拒绝清理请求，已删除配置的旧终端也不能继续产生历史；调用方可重试
        // 被拒绝的清理，下一次启动 PruneServers 仍会按配置集合补偿。
        impl_->removed_servers.insert(impl_->ServerKey(server_id));
        ++impl_->epoch;
        if (impl_->jobs.size() >= 4096 || !impl_->EnsureWorkerLocked())
            return false;
        impl_->jobs.emplace_back([impl = impl_.get(),
                                  server_id = std::move(server_id),
                                  done = std::move(done)]() mutable {
            StorageStatus status;
            try {
                const auto server = Digest(impl->key.bytes(), "server-v1", {server_id});
                impl->removed_persistent_servers.insert(server);
                impl->pending_cleanup_servers.insert(server);
                impl->PurgeRemovedCaches();
                status = impl->CleanupOnce();
            } catch (...) {
                impl->cleanup_deadline = Clock::now() + std::chrono::seconds(5);
                status = Error(StorageErrc::io_error, L"清理服务器终端历史失败，后台将重试。");
            }
            if (!status)
                impl->Diagnostic(status);
            Deliver(done, std::move(status));
        });
    }
    impl_->changed.notify_one();
    return true;
}
bool CommandHistoryService::PruneServers(std::vector<std::string> valid_server_ids,
                                         StatusCallback done) {
    Impl::WorkerReaper reap{*impl_};
    for (const auto& id : valid_server_ids)
        if (id.empty() || id.size() > 256 || !ValidUtf8(id)) {
            return impl_->Enqueue([done = std::move(done)]() mutable {
                Deliver(done, Error(StorageErrc::invalid_argument, L"服务器历史清理集合无效。"));
            });
        }
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping || impl_->jobs.size() >= 4096 || !impl_->EnsureWorkerLocked())
            return false;
        ++impl_->epoch;
        impl_->jobs.emplace_back([impl = impl_.get(),
                                  ids = std::move(valid_server_ids),
                                  done = std::move(done)]() mutable {
            StorageStatus status;
            try {
                std::unordered_set<std::string> allowed;
                allowed.reserve(ids.size());
                for (const auto& id : ids)
                    allowed.insert(Digest(impl->key.bytes(), "server-v1", {id}));
                impl->pending_prune_allowed = std::move(allowed);
                status = impl->CleanupOnce();
            } catch (...) {
                impl->cleanup_deadline = Clock::now() + std::chrono::seconds(5);
                status = Error(StorageErrc::io_error, L"清理服务器终端历史失败，后台将重试。");
            }
            if (!status)
                impl->Diagnostic(status);
            Deliver(done, std::move(status));
        });
    }
    impl_->changed.notify_one();
    return true;
}
bool CommandHistoryService::Flush(StatusCallback done) {
    return impl_->Enqueue([impl = impl_.get(), done = std::move(done)]() mutable {
        StorageStatus status;
        try {
            impl->FlushRows();
            status = impl->CleanupOnce();
            if (!status)
                impl->Diagnostic(status);
        } catch (...) {
            status = Error(StorageErrc::io_error, L"保存终端历史失败。");
            impl->Diagnostic(status);
        }
        Deliver(done, std::move(status));
    });
}
void CommandHistoryService::Shutdown() {
    if (!impl_)
        return;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->IsWorkerThreadLocked()) {
            impl_->stopping = true;
            ++impl_->epoch;
            impl_->changed.notify_one();
            return; // worker/TLS只请求停止，不能等待正在join自己的所有者线程。
        }
    }
    std::lock_guard shutdown_lock(impl_->shutdown_mutex);
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping = true;
        ++impl_->epoch;
    }
    impl_->JoinAllWorkers();
    // 从未创建worker，或worker已因空闲退场时，也必须完成数据库/密钥的最终销毁。
    impl_->Finalize();
}
} // namespace SLink::terminal
