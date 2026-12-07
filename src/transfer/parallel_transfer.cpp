// 文件级并行传输引擎：目录扫描作为生产者，文件工作线程作为消费者；提供背压、公平
// 父任务调度、暂停/取消、断点续传、冲突策略和父子进度汇总。
#include "transfer/transfer.hpp"

#include "core/perf_trace.hpp"

#include <windows.h>
#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace SLink::transfer {
namespace {

bool terminal_state(const TransferState state) {
    return state == TransferState::Completed || state == TransferState::Failed ||
           state == TransferState::Cancelled;
}

char folded_path_character(const char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
}

bool same_path_prefix(std::string_view left,
                      std::string_view right,
                      const bool case_insensitive) noexcept {
    if (left.size() > right.size())
        return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        const char lhs = case_insensitive ? folded_path_character(left[index]) : left[index];
        const char rhs = case_insensitive ? folded_path_character(right[index]) : right[index];
        if (lhs != rhs)
            return false;
    }
    return true;
}

bool same_endpoint(const FileUri& left, const FileUri& right) noexcept {
    if (left.scheme() != right.scheme())
        return false;
    return left.is_local() || left.authority() == right.authority();
}

bool same_path(const FileUri& left, const FileUri& right) noexcept {
    return same_endpoint(left, right) && left.path().size() == right.path().size() &&
           same_path_prefix(left.path(), right.path(), left.is_local());
}

bool target_is_descendant(const FileUri& source, const FileUri& target) noexcept {
    if (!same_endpoint(source, target) || target.path().size() <= source.path().size() ||
        !same_path_prefix(source.path(), target.path(), source.is_local())) {
        return false;
    }
    return source.path().back() == '/' || target.path()[source.path().size()] == '/';
}

void validate_transfer_paths(const TransferSpec& spec) {
    if (same_path(spec.source, spec.target)) {
        throw std::invalid_argument("Source and target paths are identical");
    }
    if (target_is_descendant(spec.source, spec.target)) {
        throw std::invalid_argument(
            "Cannot transfer a directory into itself or one of its subdirectories");
    }
}

class Sha256 {
public:
    void update(std::span<const std::byte> bytes) {
        for (const auto value : bytes) {
            block_[block_size_++] = std::to_integer<std::uint8_t>(value);
            ++byte_count_;
            if (block_size_ == block_.size()) {
                transform();
                block_size_ = 0;
            }
        }
    }

    std::array<std::uint8_t, 32> finish() {
        const auto bit_count = byte_count_ * 8;
        block_[block_size_++] = 0x80;
        if (block_size_ > 56) {
            while (block_size_ < 64)
                block_[block_size_++] = 0;
            transform();
            block_size_ = 0;
        }
        while (block_size_ < 56)
            block_[block_size_++] = 0;
        for (int shift = 56; shift >= 0; shift -= 8) {
            block_[block_size_++] = static_cast<std::uint8_t>(bit_count >> shift);
        }
        transform();

        std::array<std::uint8_t, 32> result{};
        for (std::size_t index = 0; index < state_.size(); ++index) {
            result[index * 4] = static_cast<std::uint8_t>(state_[index] >> 24);
            result[index * 4 + 1] = static_cast<std::uint8_t>(state_[index] >> 16);
            result[index * 4 + 2] = static_cast<std::uint8_t>(state_[index] >> 8);
            result[index * 4 + 3] = static_cast<std::uint8_t>(state_[index]);
        }
        return result;
    }

private:
    void transform() {
        static constexpr std::array<std::uint32_t, 64> constants{
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
            0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
            0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
            0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
            0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
            0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
            0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
            0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
            0xc67178f2};
        std::array<std::uint32_t, 64> words{};
        for (std::size_t index = 0; index < 16; ++index) {
            words[index] = (static_cast<std::uint32_t>(block_[index * 4]) << 24) |
                           (static_cast<std::uint32_t>(block_[index * 4 + 1]) << 16) |
                           (static_cast<std::uint32_t>(block_[index * 4 + 2]) << 8) |
                           block_[index * 4 + 3];
        }
        for (std::size_t index = 16; index < 64; ++index) {
            const auto s0 = std::rotr(words[index - 15], 7) ^ std::rotr(words[index - 15], 18) ^
                            (words[index - 15] >> 3);
            const auto s1 = std::rotr(words[index - 2], 17) ^ std::rotr(words[index - 2], 19) ^
                            (words[index - 2] >> 10);
            words[index] = words[index - 16] + s0 + words[index - 7] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = state_;
        for (std::size_t index = 0; index < 64; ++index) {
            const auto s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const auto choice = (e & f) ^ (~e & g);
            const auto temp1 = h + s1 + choice + constants[index] + words[index];
            const auto s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const auto majority = (a & b) ^ (a & c) ^ (b & c);
            const auto temp2 = s0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
    }

    std::array<std::uint32_t, 8> state_{0x6a09e667,
                                        0xbb67ae85,
                                        0x3c6ef372,
                                        0xa54ff53a,
                                        0x510e527f,
                                        0x9b05688c,
                                        0x1f83d9ab,
                                        0x5be0cd19};
    std::array<std::uint8_t, 64> block_{};
    std::size_t block_size_{};
    std::uint64_t byte_count_{};
};

template <typename Checkpoint>
std::array<std::uint8_t, 32> digest(IFileEndpoint& endpoint,
                                    const FileUri& uri,
                                    std::span<std::byte> buffer,
                                    Checkpoint checkpoint) {
    Sha256 hash;
    auto stream = endpoint.open_read(uri);
    for (;;) {
        checkpoint();
        const auto count = stream->read(buffer);
        if (count == 0)
            break;
        if (count > buffer.size()) {
            throw std::runtime_error("Endpoint returned an invalid digest read length");
        }
        hash.update(std::span<const std::byte>(buffer.data(), count));
    }
    return hash.finish();
}

// 续传前只读取已有长度，不能仅凭大小认定残留文件属于当前源文件。
// 校验期间不打开写流，前缀不一致或读取失败时保持目标原样，交给用户选择覆盖。
template <typename Checkpoint>
std::array<std::uint8_t, 32> prefix_digest(IFileEndpoint& endpoint,
                                           const FileUri& uri,
                                           std::uint64_t length,
                                           std::span<std::byte> buffer,
                                           Checkpoint checkpoint) {
    Sha256 hash;
    auto input = endpoint.open_read(uri);
    while (length != 0) {
        checkpoint();
        const auto available =
            static_cast<std::size_t>((std::min)(length, static_cast<std::uint64_t>(buffer.size())));
        const auto count = input->read(std::span<std::byte>(buffer).first(available));
        if (count == 0 || count > available)
            throw std::runtime_error("Resume prefix changed or returned an invalid read length");
        hash.update(std::span<const std::byte>(buffer.data(), count));
        length -= count;
    }
    return hash.finish();
}

FileUri auto_rename(IFileEndpoint& endpoint, const FileUri& target) {
    const auto name = target.filename();
    const auto dot = name.find_last_of('.');
    const auto base = dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
    const auto extension = dot == std::string::npos || dot == 0 ? std::string{} : name.substr(dot);
    for (std::size_t index = 1; index < 100000; ++index) {
        auto candidate =
            target.parent().joined(base + " (" + std::to_string(index) + ")" + extension);
        if (!endpoint.exists(candidate))
            return candidate;
    }
    throw std::runtime_error("Cannot find a free auto-rename target");
}

FileUri temporary_transfer_file(const FileUri& target) {
    static std::atomic<std::uint64_t> sequence{};
    std::random_device random;
    std::ostringstream name;
    name << ".SLink-transfer-" << std::hex << random() << random() << '-'
         << sequence.fetch_add(1, std::memory_order_relaxed) << ".tmp";
    return target.parent().joined(name.str());
}

} // namespace

class TransferManager::Impl {
public:
    static constexpr std::size_t kMaximumReadyItems = 2048;
    static constexpr std::size_t kMaximumDetailChanges = 4096;
    // 详情树只服务界面展开，不参与传输正确性。大型目录超过上限后仍继续扫描和传输，
    // 但不再为每个后续子项永久保存两份 URI 和状态字符串。
    static constexpr std::size_t kMaximumRetainedDetails = 8192;
    static constexpr std::size_t kMaximumSameServerCopies = 2;
    static constexpr auto kWorkerIdleTimeout = std::chrono::seconds(3);
    static constexpr std::size_t kDiscoveryQuantum = 64;
    static constexpr std::size_t kNoDetail = (std::numeric_limits<std::size_t>::max)();

    struct FileWork {
        FileUri source;
        FileUri target;
        FileStat metadata;
        std::size_t detail{kNoDetail};
        std::size_t aggregate_detail{kNoDetail};
        bool root{};
        // 暂停只释放执行资源，不丢弃已经确认写入的字节及自动重命名临时文件身份。
        bool prepared{};
        bool staged{};
        bool write_started{};
        bool copy_complete{};
        bool resumed{};
        std::uint64_t position{};
        std::uint64_t initial_offset{};
        FileUri actual_target;
        FileUri write_target;
    };

    struct DirectoryFrame {
        FileUri source;
        FileUri target;
        FileStat metadata;
        TransferItemId parent_id{};
        std::size_t detail{kNoDetail};
        std::vector<DirectoryEntry> entries;
        std::size_t next_entry{};
        bool root{};
        bool loaded{};
        bool prepared{};
    };

    struct DirectoryFinalize {
        FileUri source;
        FileUri target;
        std::uint32_t permissions{};
        std::size_t detail{kNoDetail};
    };

    struct CompletedFile {
        // 移动收尾只需要源版本及最终目标，不保留暂停执行态/临时路径的冗余副本。
        FileUri source;
        FileUri target;
        FileStat metadata;
    };

    struct RetiredMetadata {
        std::vector<DirectoryFrame> frames;
        std::vector<DirectoryFinalize> directories;
        std::vector<CompletedFile> files;
    };

    struct ThreadSlot {
        std::thread thread;
        bool finished{};
    };

    struct FileBuffer {
        std::unique_ptr<std::byte[]> bytes;
        std::size_t capacity{};
    };

    // 缓冲属于正在复制的文件，而非线程。等待连接租约的线程不能继续占用上一文件的缓冲。
    // 全局驻留上限32MiB（8×4MiB），闲置缓存至多16MiB；最后一个文件worker退出时清空。
    class FileBufferPool {
    public:
        static constexpr std::size_t kMaximumBytes = kMaxConcurrency * kMaxBufferBytes;
        static constexpr std::size_t kMaximumCachedBytes = 4 * kMaxBufferBytes;
        struct Lease {
            FileBufferPool& owner;
            FileBuffer buffer;
            std::size_t requested{};
            Lease(const Lease&) = delete;
            Lease& operator=(const Lease&) = delete;
            Lease(FileBufferPool& pool, FileBuffer value, std::size_t size) noexcept
                : owner(pool), buffer(std::move(value)), requested(size) {}
            ~Lease() {
                owner.Return(std::move(buffer));
            }
            std::span<std::byte> span() const noexcept {
                return {buffer.bytes.get(), requested};
            }
        };

        Lease Acquire(std::size_t size) {
            for (;;) {
                std::unique_lock lock(mutex_);
                auto best = cached_.end();
                for (auto item = cached_.begin(); item != cached_.end(); ++item)
                    if (item->bytes && item->capacity >= size &&
                        (best == cached_.end() || item->capacity < best->capacity))
                        best = item;
                if (best != cached_.end()) {
                    auto buffer = std::move(*best);
                    cached_bytes_ -= buffer.capacity;
                    *best = {};
                    return Lease(*this, std::move(buffer), size);
                }
                // 没有可复用的大块时先淘汰小块，避免混合文件大小使缓存碎片叠加到活动内存。
                if (cached_bytes_ != 0) {
                    lock.unlock();
                    ClearIdle();
                    continue;
                }
                if (size > kMaximumBytes - resident_bytes_ && retiring_bytes_ != 0) {
                    changed_.wait(lock, [&] {
                        return size <= kMaximumBytes - resident_bytes_ || retiring_bytes_ == 0;
                    });
                    continue;
                }
                if (size > kMaximumBytes - resident_bytes_)
                    throw std::runtime_error("Transfer buffer budget exhausted");
                resident_bytes_ += size; // 先预留预算；并发分配也不得突破总上限。
                peak_bytes_ = (std::max)(peak_bytes_, resident_bytes_);
                break;
            }
            try {
                auto bytes = std::make_unique_for_overwrite<std::byte[]>(size);
                return Lease(*this, {std::move(bytes), size}, size);
            } catch (...) {
                std::scoped_lock lock(mutex_);
                resident_bytes_ -= size;
                changed_.notify_all();
                throw;
            }
        }

        void ClearIdle() noexcept {
            std::array<FileBuffer, kMaxConcurrency> retired;
            std::size_t released{};
            {
                std::scoped_lock lock(mutex_);
                retired.swap(cached_);
                released = cached_bytes_;
                retiring_bytes_ += released;
                cached_bytes_ = 0;
            }
            retired = {}; // 在物理释放完成之前仍占预算，不能让并发分配突破上限。
            FinishRetiring(released);
        }

        TransferBufferStatistics Statistics() const noexcept {
            std::scoped_lock lock(mutex_);
            return {resident_bytes_, cached_bytes_, peak_bytes_};
        }

    private:
        void Return(FileBuffer buffer) noexcept {
            {
                std::scoped_lock lock(mutex_);
                const auto empty =
                    std::find_if(cached_.begin(), cached_.end(), [](const auto& item) {
                        return !item.bytes;
                    });
                if (buffer.capacity <= kMaximumCachedBytes - cached_bytes_ &&
                    empty != cached_.end()) {
                    cached_bytes_ += buffer.capacity;
                    *empty = std::move(buffer);
                    return;
                }
                retiring_bytes_ += buffer.capacity;
            }
            buffer.bytes.reset();
            FinishRetiring(buffer.capacity);
        }
        void FinishRetiring(std::size_t bytes) noexcept {
            std::scoped_lock lock(mutex_);
            resident_bytes_ -= bytes;
            retiring_bytes_ -= bytes;
            changed_.notify_all();
        }
        mutable std::mutex mutex_;
        std::condition_variable changed_;
        std::array<FileBuffer, kMaxConcurrency> cached_;
        std::size_t resident_bytes_{}, cached_bytes_{}, retiring_bytes_{}, peak_bytes_{};
    };

    struct Control {
        struct DetailChange {
            std::uint64_t revision{};
            std::size_t index{};
        };

        TransferJob job;
        bool pause_requested{};
        bool cancel_requested{};
        bool restored{};
        bool discovery_started{};
        bool discovery_active{};
        bool discovery_complete{};
        bool finalization_active{};
        bool finalization_complete{};
        bool root_skipped{};
        std::size_t active_files{};
        std::string fatal_error;
        std::shared_ptr<std::atomic_bool> cancellation_flag{
            std::make_shared<std::atomic_bool>(false)};
        std::vector<std::weak_ptr<std::atomic_bool>> endpoint_acquisitions;
        std::chrono::steady_clock::time_point last_progress_notification{};
        std::chrono::steady_clock::time_point last_discovery_notification{};
        std::deque<FileWork> ready_files;
        std::vector<DirectoryFrame> discovery_stack;
        bool discovery_initialized{};
        std::vector<DirectoryFinalize> directories;
        std::vector<CompletedFile> copied_files;
        std::size_t permissions_done{}, verified_files{}, removed_files{}, removed_directories{};
        std::vector<TransferItemProgress> details;
        std::deque<DetailChange> detail_changes;
        std::uint64_t detail_revision{};
        std::uint64_t detail_reset_revision{};
        std::uint64_t oldest_incremental_revision{};
    };

    Impl(CancellableEndpointResolver endpoint_resolver,
         const std::size_t requested_concurrency,
         const std::size_t requested_buffer,
         CleanupEndpointResolver existing_endpoint_resolver)
        : resolver(std::move(endpoint_resolver)),
          cleanup_resolver(std::move(existing_endpoint_resolver)),
          concurrency_limit(requested_concurrency),
          configured_buffer_size(
              requested_buffer == kAdaptiveBufferBytes
                  ? kAdaptiveBufferBytes
                  : std::clamp(requested_buffer, kMinBufferBytes, kMaxBufferBytes)) {
        if (!resolver) {
            throw std::invalid_argument("TransferManager requires an endpoint resolver");
        }
        if (requested_concurrency < kMinConcurrency || requested_concurrency > kMaxConcurrency) {
            throw std::out_of_range("Transfer concurrency must be between 1 and 8");
        }
    }

    ~Impl() {
        try {
            Stop();
        } catch (...) {
            std::terminate();
        }
    }

    bool active_locked(const Control& control) const noexcept {
        return control.discovery_active || control.finalization_active || control.active_files != 0;
    }

    std::shared_ptr<Control> find_locked(const TransferId id) const {
        const auto found = controls.find(id);
        if (found == controls.end()) {
            throw std::out_of_range("Unknown transfer id");
        }
        return found->second;
    }

    void register_job_locked(const std::shared_ptr<Control>& control, bool start_threads) {
        // 调度锁保证worker看不到半提交任务。所有可能抛异常的登记/通知/建线程完成后，
        // 才推进修订号；任何失败都按反序撤回，既不遗留幽灵任务，也不影响已有任务。
        if (job_revision > (std::numeric_limits<std::uint64_t>::max)() - 2)
            throw std::overflow_error("Transfer revision space is exhausted");
        const auto id = control->job.id;
        const auto [item, inserted] = controls.emplace(id, control);
        if (!inserted)
            throw std::invalid_argument("Duplicate transfer id");
        bool ordered{}, changed_record{}, notified{};
        try {
            job_order.push_back(id);
            ordered = true;
            job_changes.emplace_back(job_revision + 2, id);
            changed_record = true;
            if (observer) {
                notifications.push_back(control->job);
                notified = true;
            }
            if (start_threads)
                ensure_threads_locked();
        } catch (...) {
            if (notified)
                notifications.pop_back();
            if (changed_record)
                job_changes.pop_back();
            if (ordered)
                job_order.pop_back();
            controls.erase(item);
            throw;
        }
        job_structure_revision = job_revision + 1;
        job_revision += 2;
        while (job_changes.size() > kMaximumDetailChanges)
            job_changes.pop_front();
    }

    void ensure_threads_locked() {
        if (stopping)
            return;
        const auto reap = [](auto& slots) {
            std::erase_if(slots, [](const auto& slot) {
                if (!slot->finished ||
                    WaitForSingleObject(slot->thread.native_handle(), 0) != WAIT_OBJECT_0)
                    return false;
                slot->thread.join();
                return true;
            });
        };
        reap(discovery_workers);
        reap(workers);
        const auto start = [this](auto& slots, bool discovery) {
#ifdef SLINK_TRANSFER_TESTS
            if (rejected_thread_starts != 0) {
                --rejected_thread_starts;
                throw std::system_error(
                    std::make_error_code(std::errc::resource_unavailable_try_again));
            }
#endif
            auto slot = std::make_unique<ThreadSlot>();
            auto* raw = slot.get();
            slots.push_back(std::move(slot));
            try {
                raw->thread = std::thread([this, raw, discovery] {
                    if (discovery)
                        discovery_loop(*raw);
                    else
                        worker_loop(*raw);
                });
            } catch (...) {
                slots.pop_back();
                throw;
            }
            ++(discovery ? live_discovery_workers : live_file_workers);
        };
        // 两个发现槽允许另一台服务器/本地目录前进，同一服务器仍只扫描一个父任务。
        std::size_t discovery_demand{},
            file_demand = busy_file_workers + static_cast<std::size_t>(!metadata_cleanup.empty() ||
                                                                       !temporary_cleanup.empty());
        for (const auto& [id, control] : controls) {
            if (terminal_state(control->job.state) || control->pause_requested ||
                control->cancel_requested || !control->fatal_error.empty())
                continue;
            if (!control->discovery_complete)
                ++discovery_demand;
            file_demand += control->ready_files.size();
            if (control->discovery_complete && !control->finalization_complete &&
                !control->finalization_active && control->active_files == 0 &&
                control->ready_files.empty())
                ++file_demand;
        }
        while (live_discovery_workers < (std::min)(std::size_t(2), discovery_demand) &&
               discovery_workers.size() < 4)
            start(discovery_workers, true);
        while (live_file_workers < (std::min)(concurrency_limit, file_demand) &&
               workers.size() < kMaxConcurrency * 2)
            start(workers, false);
    }

    void queue_notification_locked(const TransferJob& snapshot) {
        job_changes.emplace_back(++job_revision, snapshot.id);
        while (job_changes.size() > kMaximumDetailChanges)
            job_changes.pop_front();
        if (observer)
            notifications.push_back(snapshot);
    }

    void dispatch_notifications() noexcept {
        {
            std::scoped_lock lock(mutex);
            if (dispatching_notifications || notifications.empty())
                return;
            dispatching_notifications = true;
        }
        for (;;) {
            TransferJob snapshot;
            std::shared_ptr<const TransferObserver> callback;
            {
                std::scoped_lock lock(mutex);
                if (notifications.empty()) {
                    dispatching_notifications = false;
                    return;
                }
                snapshot = std::move(notifications.front());
                notifications.pop_front();
                callback = observer;
            }
            if (!callback)
                continue;
            try {
                (*callback)(std::move(snapshot));
            } catch (...) {}
        }
    }

    bool set_state_locked(const std::shared_ptr<Control>& control, const TransferState state) {
        if (control->job.state == state)
            return false;
        control->job.state = state;
        queue_notification_locked(control->job);
        return true;
    }

    void mark_detail_changed_locked(const std::shared_ptr<Control>& control,
                                    const std::size_t index) {
        if (control->detail_revision == (std::numeric_limits<std::uint64_t>::max)()) {
            control->detail_revision = 0;
            control->detail_changes.clear();
            control->oldest_incremental_revision = 0;
            control->detail_reset_revision = 1;
        }
        ++control->detail_revision;
        if (!control->detail_changes.empty() && control->detail_changes.back().index == index) {
            control->detail_changes.back().revision = control->detail_revision;
        } else {
            control->detail_changes.push_back({control->detail_revision, index});
        }
        while (control->detail_changes.size() > kMaximumDetailChanges) {
            control->oldest_incremental_revision = control->detail_changes.front().revision;
            control->detail_changes.pop_front();
        }
    }

    void reset_details_locked(const std::shared_ptr<Control>& control) {
        control->ready_files.clear();
        control->discovery_stack.clear();
        control->discovery_initialized = false;
        control->directories.clear();
        control->copied_files.clear();
        control->permissions_done = control->verified_files = control->removed_files =
            control->removed_directories = 0;
        control->details.clear();
        control->detail_changes.clear();
        control->discovery_started = false;
        control->discovery_active = false;
        control->discovery_complete = false;
        control->finalization_active = false;
        control->finalization_complete = false;
        control->root_skipped = false;
        control->active_files = 0;
        control->fatal_error.clear();
        control->endpoint_acquisitions.clear();
        control->job.source_is_directory = false;
        control->job.item_count = 0;
        control->job.file_count = 0;
        control->job.completed_file_count = 0;
        control->job.discovery_complete = false;
        if (control->detail_revision == (std::numeric_limits<std::uint64_t>::max)()) {
            control->detail_revision = 0;
        }
        ++control->detail_revision;
        control->detail_reset_revision = control->detail_revision;
        control->oldest_incremental_revision = 0;
    }

    std::size_t append_detail(const std::shared_ptr<Control>& control,
                              const FileUri& source,
                              const FileUri& target,
                              const TransferItemId parent_id,
                              const bool directory) {
        std::scoped_lock lock(mutex);
        ++control->job.item_count;
        if (!directory)
            ++control->job.file_count;
        if (control->details.size() >= kMaximumRetainedDetails && parent_id != 0) {
            return kNoDetail;
        }
        TransferItemProgress item;
        item.id = static_cast<TransferItemId>(control->details.size()) + 1;
        item.parent_id = parent_id;
        item.source = source;
        item.target = target;
        item.directory = directory;
        control->details.push_back(std::move(item));
        const std::size_t index = control->details.size() - 1;
        if (parent_id == 0)
            control->job.source_is_directory = directory;
        mark_detail_changed_locked(control, index);
        return index;
    }

    void set_detail_state_locked(const std::shared_ptr<Control>& control,
                                 const std::size_t index,
                                 const TransferState state,
                                 std::string error = {}) {
        if (index == kNoDetail) {
            if (state == TransferState::Completed) {
                ++control->job.completed_file_count;
            }
            return;
        }
        if (index >= control->details.size())
            return;
        auto& item = control->details[index];
        if (!item.directory && item.state == TransferState::Completed &&
            state != TransferState::Completed && control->job.completed_file_count != 0) {
            --control->job.completed_file_count;
        } else if (!item.directory && item.state != TransferState::Completed &&
                   state == TransferState::Completed) {
            ++control->job.completed_file_count;
        }
        item.state = state;
        item.error = std::move(error);
        mark_detail_changed_locked(control, index);
    }

    void set_detail_state(const std::shared_ptr<Control>& control,
                          const std::size_t index,
                          const TransferState state,
                          std::string error = {}) {
        std::scoped_lock lock(mutex);
        set_detail_state_locked(control, index, state, std::move(error));
    }

    void set_detail_target(const std::shared_ptr<Control>& control,
                           const std::size_t index,
                           const FileUri& target) {
        std::scoped_lock lock(mutex);
        if (index == kNoDetail || index >= control->details.size())
            return;
        control->details[index].target = target;
        mark_detail_changed_locked(control, index);
    }

    void add_total(const std::shared_ptr<Control>& control,
                   const std::size_t detail,
                   const std::uint64_t bytes) {
        bool notify{};
        {
            std::scoped_lock lock(mutex);
            if (bytes > (std::numeric_limits<std::uint64_t>::max)() - control->job.bytes_total) {
                throw std::overflow_error("Transfer size counter overflow");
            }
            control->job.bytes_total += bytes;
            std::size_t current = detail;
            while (current != kNoDetail && current < control->details.size()) {
                auto& item = control->details[current];
                if (bytes > (std::numeric_limits<std::uint64_t>::max)() - item.bytes_total) {
                    throw std::overflow_error("Transfer item size counter overflow");
                }
                item.bytes_total += bytes;
                mark_detail_changed_locked(control, current);
                if (item.parent_id == 0)
                    break;
                current = static_cast<std::size_t>(item.parent_id - 1);
                if (current >= control->details.size())
                    break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (control->last_discovery_notification == std::chrono::steady_clock::time_point{} ||
                now - control->last_discovery_notification >= kProgressNotificationInterval) {
                control->last_discovery_notification = now;
                queue_notification_locked(control->job);
                notify = true;
            }
        }
        if (notify) {
            changed.notify_all();
            dispatch_notifications();
        }
    }

    void add_progress(const std::shared_ptr<Control>& control,
                      const std::uint64_t bytes,
                      const std::size_t detail) {
        bool notify{};
#ifdef SLINK_ENABLE_PERF_TRACE
        std::uint64_t progress_lock_wait_us{};
#endif
        {
#ifdef SLINK_ENABLE_PERF_TRACE
            const auto lock_wait_started = std::chrono::steady_clock::now();
#endif
            std::scoped_lock lock(mutex);
#ifdef SLINK_ENABLE_PERF_TRACE
            progress_lock_wait_us =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                               std::chrono::steady_clock::now() - lock_wait_started)
                                               .count());
#endif
            if (bytes >
                (std::numeric_limits<std::uint64_t>::max)() - control->job.bytes_transferred) {
                throw std::overflow_error("Transfer progress counter overflow");
            }
            control->job.bytes_transferred += bytes;
            std::size_t current = detail;
            while (current != kNoDetail && current < control->details.size()) {
                auto& item = control->details[current];
                if (bytes > (std::numeric_limits<std::uint64_t>::max)() - item.bytes_transferred) {
                    throw std::overflow_error("Transfer item progress counter overflow");
                }
                item.bytes_transferred += bytes;
                mark_detail_changed_locked(control, current);
                if (item.parent_id == 0)
                    break;
                current = static_cast<std::size_t>(item.parent_id - 1);
                if (current >= control->details.size())
                    break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (control->last_progress_notification == std::chrono::steady_clock::time_point{} ||
                now - control->last_progress_notification >= kProgressNotificationInterval) {
                control->last_progress_notification = now;
                queue_notification_locked(control->job);
                notify = true;
            }
        }
#ifdef SLINK_ENABLE_PERF_TRACE
        core::RecordPerfSample("transfer_progress_lock_wait", progress_lock_wait_us);
#endif
        if (notify)
            dispatch_notifications();
    }

    struct Cancelled {};
    struct Paused {};
    struct Stopped {};
    struct Aborted {};
    struct DiscoveryYield {};

    void checkpoint(const std::shared_ptr<Control>& control,
                    const std::optional<std::size_t> detail = std::nullopt) {
        std::unique_lock lock(mutex);
        if (control->cancel_requested)
            throw Cancelled{};
        if (stopping)
            throw Stopped{};
        if (!control->fatal_error.empty())
            throw Aborted{};
        if (control->pause_requested) {
            (void)set_state_locked(control, TransferState::Paused);
            if (detail && *detail != kNoDetail && *detail < control->details.size()) {
                set_detail_state_locked(control, *detail, TransferState::Paused);
            }
            changed.notify_all();
            lock.unlock();
            dispatch_notifications();
            throw Paused{};
        }
        if (control->cancel_requested)
            throw Cancelled{};
        if (stopping)
            throw Stopped{};
        if (!control->fatal_error.empty())
            throw Aborted{};
        (void)set_state_locked(control, TransferState::Running);
        if (detail && *detail != kNoDetail && *detail < control->details.size() &&
            control->details[*detail].state == TransferState::Paused) {
            set_detail_state_locked(control, *detail, TransferState::Running);
        }
        lock.unlock();
        dispatch_notifications();
    }

    std::shared_ptr<IFileEndpoint> resolve_endpoint(const std::shared_ptr<Control>& control,
                                                    const FileUri& uri) {
        checkpoint(control);
        auto acquisition = std::make_shared<std::atomic_bool>(false);
        {
            std::scoped_lock lock(mutex);
            std::erase_if(control->endpoint_acquisitions, [](const auto& token) {
                return token.expired();
            });
            control->endpoint_acquisitions.push_back(acquisition);
            acquisition->store(control->pause_requested || control->cancel_requested || stopping ||
                                   !control->fatal_error.empty(),
                               std::memory_order_release);
        }
        const auto unregister = [&] {
            std::scoped_lock lock(mutex);
            std::erase_if(control->endpoint_acquisitions, [&](const auto& weak) {
                const auto token = weak.lock();
                return !token || token == acquisition;
            });
        };
        std::shared_ptr<IFileEndpoint> endpoint;
        try {
            // 获取租约与已打开写流使用不同 token：暂停可以退出连接池等待，但不会
            // 把已经确认的写入截断为“取消失败”。租约返回后立即撤销 token 的登记。
            endpoint = resolver(uri, acquisition);
        } catch (...) {
            unregister();
            checkpoint(control);
            if (acquisition->load(std::memory_order_acquire))
                throw Paused{}; // 快速暂停后又恢复，旧取消 token 也不能继续使用。
            throw;
        }
        unregister();
        checkpoint(control);
        if (acquisition->load(std::memory_order_acquire))
            throw Paused{};
        if (!endpoint || !endpoint->accepts(uri) || !endpoint->available()) {
            throw std::runtime_error(uri.is_local() ? "Local endpoint is unavailable"
                                                    : "Remote endpoint is unavailable");
        }
        return endpoint;
    }

    static void cancel_acquisitions_locked(const std::shared_ptr<Control>& control) noexcept {
        for (const auto& weak : control->endpoint_acquisitions)
            if (const auto token = weak.lock())
                token->store(true, std::memory_order_release);
    }

    static void restore_permissions_best_effort(IFileEndpoint& endpoint,
                                                const FileUri& target,
                                                const std::uint32_t permissions) noexcept {
        const auto portable_permissions = permissions & 07777U;
        if (portable_permissions == 0)
            return;
        try {
            endpoint.set_permissions(target, portable_permissions);
        } catch (...) {}
    }

    void wait_for_capacity(const std::shared_ptr<Control>& control) {
        // 每个父任务最多提前生产kMaximumReadyItems个文件工作项；背压时让出发现槽，
        // 保留帧/偏移，下次继续，不能卡住其他父任务或重复记账。
        std::unique_lock lock(mutex);
        if (control->cancel_requested)
            throw Cancelled{};
        if (stopping)
            throw Stopped{};
        if (!control->fatal_error.empty())
            throw Aborted{};
        if (control->pause_requested)
            throw Paused{};
        if (control->ready_files.size() >= kMaximumReadyItems)
            throw DiscoveryYield{}; // 不把唯一扫描槽卡在某个父任务的背压上。
    }

    void enqueue_file(const std::shared_ptr<Control>& control, FileWork work) {
        {
            std::scoped_lock lock(mutex);
            control->ready_files.push_back(std::move(work));
            // 长时间list返回时，先前等待的文件worker可能已空闲退出，按需重新唤起。
            if (live_file_workers < concurrency_limit)
                ensure_threads_locked();
        }
        changed.notify_all();
    }

    void prepare_directory(const std::shared_ptr<Control>& control, DirectoryFrame& frame) {
        checkpoint(control);
        const auto& source = frame.source;
        auto& target = frame.target;
        if (!frame.loaded) {
            {
                auto source_endpoint = resolve_endpoint(control, source);
                if (frame.metadata.kind != FileKind::Directory)
                    throw std::runtime_error("Expected a source directory");
                frame.entries = source_endpoint->list(source);
                for (const auto& entry : frame.entries) {
                    ValidateFileName(entry.name, target.is_local());
                    if (entry.uri != source.joined(entry.name))
                        throw std::runtime_error("Directory entry escaped its source directory");
                }
            }
            frame.detail = append_detail(control, source, target, frame.parent_id, true);
            set_detail_state(control, frame.detail, TransferState::Running);
            frame.loaded = true;
        }
        const auto detail = frame.detail;

        // 必须先取得源目录快照再创建目标目录。如果目标位于源目录内部，反过来的顺序
        // 会让新建目标被下一次枚举看见，最终形成无限递归复制。
        {
            auto target_endpoint = resolve_endpoint(control, target);
            if (!frame.root) {
                const auto boundary = target_endpoint->canonical(control->job.effective_target);
                const auto resolved = target_endpoint->canonical(target);
                if (!target_is_descendant(boundary, resolved))
                    throw std::runtime_error("Target directory escaped its transfer root");
            }
            if (frame.root && control->job.spec.conflict == ConflictPolicy::AutoRename) {
                if (!target_endpoint->exists(target.parent()))
                    target_endpoint->mkdir(target.parent(), true);
                for (;;) {
                    checkpoint(control);
                    if (target_endpoint->exists(target))
                        target = auto_rename(*target_endpoint, control->job.spec.target);
                    try {
                        target_endpoint->mkdir(target, false);
                        break;
                    } catch (...) {
                        if (!target_endpoint->exists(target))
                            throw;
                        target = auto_rename(*target_endpoint, control->job.spec.target);
                    }
                }
                set_detail_target(control, detail, target);
                std::scoped_lock lock(mutex);
                control->job.effective_target = target;
            } else if (target_endpoint->exists(target)) {
                if (frame.root && control->job.spec.conflict == ConflictPolicy::Skip) {
                    std::scoped_lock lock(mutex);
                    control->job.skipped = true;
                    control->root_skipped = true;
                    control->job.effective_target = target;
                    set_detail_state_locked(control, detail, TransferState::Completed);
                    frame.prepared = true;
                    frame.entries.clear();
                    return;
                }
                if (target_endpoint->stat(target).kind != FileKind::Directory) {
                    if (control->job.spec.conflict != ConflictPolicy::Overwrite) {
                        throw std::runtime_error("Directory target conflicts with a file");
                    }
                    target_endpoint->remove(target, false);
                    target_endpoint->mkdir(target, true);
                }
            } else {
                target_endpoint->mkdir(target, true);
            }
        }

        {
            std::scoped_lock lock(mutex);
            // 目录权限恢复属于正确性数据，不能和仅供 UI 展示的详情树一起截断。
            control->directories.push_back({source, target, frame.metadata.permissions, detail});
        }
        frame.prepared = true;
    }

    void scan_directories(const std::shared_ptr<Control>& control) {
        // 显式 DFS 帧保存在父任务中：深树不占 C++ 调用栈，暂停也不占唯一扫描线程。
        std::size_t consumed{};
        while (!control->discovery_stack.empty()) {
            if (consumed++ == kDiscoveryQuantum)
                throw DiscoveryYield{};
            checkpoint(control);
            auto& frame = control->discovery_stack.back();
            if (!frame.prepared)
                prepare_directory(control, frame);
            if (frame.next_entry == frame.entries.size()) {
                control->discovery_stack.pop_back();
                continue;
            }
            auto& entry = frame.entries[frame.next_entry];
            const FileUri child_target = frame.target.joined(entry.name);
            const TransferItemId child_parent_id =
                frame.detail == kNoDetail ? frame.parent_id
                                          : static_cast<TransferItemId>(frame.detail) + 1;
            if (entry.stat.kind == FileKind::Directory) {
                DirectoryFrame child;
                child.source = entry.uri;
                child.target = child_target;
                child.metadata = entry.stat;
                child.parent_id = child_parent_id;
                entry = {}; // 消费过的URI/名称立即归还，不一直保留到整个目录传完。
                ++frame.next_entry;
                if (frame.next_entry == frame.entries.size()) {
                    std::vector<DirectoryEntry>{}.swap(frame.entries);
                    frame.next_entry = 0;
                }
                control->discovery_stack.push_back(std::move(child));
                continue;
            }
            if (entry.stat.kind == FileKind::Symlink) {
                // 链接目标可能位于源树之外、形成环，或者在另一端没有等价语义。
                // 传输任务只复制真实目录和普通文件；移动任务同时标记 skipped，
                // 使收尾阶段保留源树，避免把未复制的链接随源目录一起删除。
                std::scoped_lock lock(mutex);
                control->job.skipped = true;
                entry = {};
                ++frame.next_entry;
                continue;
            }
            if (entry.stat.kind != FileKind::Regular) {
                throw std::runtime_error("Special files are not transferred");
            }
            // 背压/暂停检查必须在增加详情和总量之前，重入本帧时才不会重复记账。
            wait_for_capacity(control);
            const std::size_t child_detail =
                append_detail(control, entry.uri, child_target, child_parent_id, false);
            const std::size_t aggregate_detail =
                child_detail != kNoDetail
                    ? child_detail
                    : (child_parent_id == 0 ? kNoDetail
                                            : static_cast<std::size_t>(child_parent_id - 1));
            add_total(control, aggregate_detail, entry.stat.size);
            enqueue_file(
                control,
                {entry.uri, child_target, entry.stat, child_detail, aggregate_detail, false});
            entry = {};
            ++frame.next_entry;
        }
    }

    void discover(const std::shared_ptr<Control>& control) {
        if (control->discovery_initialized) {
            scan_directories(control);
            return;
        }
        validate_transfer_paths(control->job.spec);
        auto source_endpoint = resolve_endpoint(control, control->job.spec.source);
        if (source_endpoint->accepts(control->job.spec.target)) {
            auto canonical_spec = control->job.spec;
            canonical_spec.source = source_endpoint->canonical(canonical_spec.source);
            canonical_spec.target = source_endpoint->canonical(canonical_spec.target);
            validate_transfer_paths(canonical_spec);
            if (source_endpoint->equivalent(control->job.spec.source, control->job.spec.target))
                throw std::runtime_error("Source and target refer to the same filesystem object");
        }
        const FileStat root = source_endpoint->stat(control->job.spec.source);
        source_endpoint.reset();
        if (root.kind == FileKind::Regular) {
            wait_for_capacity(control);
            const auto detail = append_detail(
                control, control->job.spec.source, control->job.spec.target, 0, false);
            add_total(control, detail, root.size);
            enqueue_file(
                control,
                {control->job.spec.source, control->job.spec.target, root, detail, detail, true});
            return;
        }
        if (root.kind == FileKind::Symlink) {
            // 用户直接提交符号链接时也按“忽略”完成，而不是把它解析为目标文件
            // 或作为不支持类型报错。
            std::scoped_lock lock(mutex);
            control->job.skipped = true;
            control->root_skipped = true;
            return;
        }
        if (root.kind != FileKind::Directory) {
            throw std::runtime_error("Only regular files and directories can be transferred");
        }
        DirectoryFrame frame;
        frame.source = control->job.spec.source;
        frame.target = control->job.spec.target;
        frame.metadata = root;
        frame.root = true;
        control->discovery_stack.push_back(std::move(frame));
        control->discovery_initialized = true;
        scan_directories(control);
    }

    template <typename Checkpoint>
    auto
    hash_file(IFileEndpoint& endpoint, const FileUri& uri, std::size_t size, Checkpoint check) {
        auto lease = buffers.Acquire(size);
        return digest(endpoint, uri, lease.span(), check);
    }

    template <typename Checkpoint>
    auto hash_prefix(IFileEndpoint& endpoint,
                     const FileUri& uri,
                     std::uint64_t length,
                     Checkpoint check) {
        auto lease = buffers.Acquire(128 * 1024);
        return prefix_digest(endpoint, uri, length, lease.span(), check);
    }

    void copy_file(const std::shared_ptr<Control>& control,
                   IFileEndpoint& source_endpoint,
                   IFileEndpoint& target_endpoint,
                   FileWork& work) {
        FileUri target = work.prepared ? work.actual_target : work.target;
        if (!work.root) {
            const auto boundary = target_endpoint.canonical(control->job.effective_target);
            if (!target_is_descendant(boundary, target_endpoint.canonical(target)))
                throw std::runtime_error("Target file escaped its transfer root");
        }
        if (source_endpoint.accepts(target) && source_endpoint.equivalent(work.source, target))
            throw std::runtime_error("Source and target refer to the same file");
        std::uint64_t offset = work.prepared ? work.position : 0;
        if (!work.prepared && control->job.spec.conflict != ConflictPolicy::Overwrite &&
            target_endpoint.exists(target)) {
            switch (control->job.spec.conflict) {
            case ConflictPolicy::Skip: {
                add_progress(control, work.metadata.size, work.aggregate_detail);
                std::scoped_lock lock(mutex);
                if (work.detail != kNoDetail && work.detail < control->details.size()) {
                    auto& detail = control->details[work.detail];
                    detail.skipped = true;
                    mark_detail_changed_locked(control, work.detail);
                }
                control->job.skipped = true;
                return;
            }
            case ConflictPolicy::AutoRename:
                target = auto_rename(target_endpoint, target);
                set_detail_target(control, work.detail, target);
                if (work.root) {
                    std::scoped_lock lock(mutex);
                    control->job.effective_target = target;
                }
                break;
            case ConflictPolicy::Resume: {
                const auto current = target_endpoint.stat(target);
                if (current.kind != FileKind::Regular || current.size > work.metadata.size) {
                    throw std::runtime_error("Resume target is not a compatible file");
                }
                offset = current.size;
                if (offset != 0) {
                    const auto check = [this, &control, detail = work.detail] {
                        checkpoint(control, detail);
                    };
                    const auto source_prefix =
                        hash_prefix(source_endpoint, work.source, offset, check);
                    const auto target_prefix = hash_prefix(target_endpoint, target, offset, check);
                    const auto source_now = source_endpoint.stat(work.source);
                    const auto target_now = target_endpoint.stat(target);
                    if (source_now.kind != FileKind::Regular ||
                        source_now.size != work.metadata.size ||
                        source_now.modified != work.metadata.modified ||
                        target_now.kind != FileKind::Regular || target_now.size != offset ||
                        target_now.modified != current.modified || source_prefix != target_prefix)
                        throw std::runtime_error(
                            "Resume prefix mismatch or file changed; choose overwrite to restart");
                }
                add_progress(control, offset, work.aggregate_detail);
                break;
            }
            case ConflictPolicy::Overwrite:
                break;
            }
        }

        if (!work.prepared) {
            work.staged = control->job.spec.conflict == ConflictPolicy::AutoRename;
            work.actual_target = target;
            work.write_target = work.staged ? temporary_transfer_file(target) : target;
            work.position = work.initial_offset = offset;
            work.prepared = true;
        } else if (work.resumed) {
            // 暂停期间不持有句柄或连接租约。重新领取后必须确认源版本及已确认前缀，
            // 不能把外部改写的目标当作自己的续传数据，也不能再次累计已有字节。
            const auto source_now = source_endpoint.stat(work.source);
            if (source_now.kind != FileKind::Regular || source_now.size != work.metadata.size ||
                source_now.modified != work.metadata.modified)
                throw std::runtime_error("Paused transfer source or target changed");
            if (work.write_started) {
                const auto target_now = target_endpoint.stat(work.write_target);
                if (target_now.kind != FileKind::Regular || target_now.size != work.position)
                    throw std::runtime_error("Paused transfer target changed");
            }
            const auto check = [this, &control, detail = work.detail] {
                checkpoint(control, detail);
            };
            if (work.position != 0 &&
                hash_prefix(source_endpoint, work.source, work.position, check) !=
                    hash_prefix(target_endpoint, work.write_target, work.position, check))
                throw std::runtime_error("Paused transfer prefix changed");
        }
        const bool staged = work.staged;
        const FileUri& write_target = work.write_target;
        struct TemporaryGuard {
            IFileEndpoint& endpoint;
            FileUri uri;
            bool active;
            ~TemporaryGuard() {
                if (active) {
                    try {
                        endpoint.remove(uri, false);
                    } catch (...) {}
                }
            }
        } temporary{target_endpoint, write_target, staged};
        try {
            checkpoint(control, work.detail);
            const auto task_buffer_size =
                configured_buffer_size == kAdaptiveBufferBytes
                    ? TransferManager::adaptive_buffer_size(work.metadata.size)
                    : configured_buffer_size;
            if (!work.copy_complete) {
                // 两端租约已取得才借缓冲；结束/异常先归还缓冲，再由调用者释放连接。
                auto lease = buffers.Acquire(task_buffer_size);
                auto buffer = lease.span();
                auto input = source_endpoint.open_read(work.source, offset);
                auto output = target_endpoint.open_write(write_target, offset, offset == 0);
                work.write_started = true;
                output->set_cancellation_flag(control->cancellation_flag);
                try {
                    for (;;) {
                        checkpoint(control, work.detail);
                        const auto count = input->read(buffer);
                        if (count == 0)
                            break;
                        if (count > buffer.size()) {
                            throw std::runtime_error(
                                "Source endpoint returned an invalid read length");
                        }
                        output->write(std::span<const std::byte>(buffer.data(), count));
                        work.position += count;
                        add_progress(control, count, work.aggregate_detail);
                    }
                } catch (const Paused&) {
                    // 先确认所有已计数写入成功刷出，再让栈展开关闭流、归还端点租约。
                    output->flush();
                    throw;
                }
                output->flush();
                work.copy_complete = true;
            }

            checkpoint(control, work.detail);
            const auto target_stat = target_endpoint.stat(write_target);
            if (target_stat.kind != FileKind::Regular || target_stat.size != work.metadata.size) {
                throw std::runtime_error("Target size verification failed");
            }
            // 已有前缀可能在预检后被外部改写；续传必须做完整校验，不能以大小相同报成功。
            if ((control->job.spec.verify_sha256 || work.initial_offset != 0 || work.resumed) &&
                hash_file(source_endpoint,
                          work.source,
                          task_buffer_size,
                          [this, &control, detail = work.detail] {
                              checkpoint(control, detail);
                          }) != hash_file(target_endpoint,
                                          write_target,
                                          task_buffer_size,
                                          [this, &control, detail = work.detail] {
                                              checkpoint(control, detail);
                                          })) {
                throw std::runtime_error("SHA-256 verification failed");
            }
            checkpoint(control, work.detail);
            restore_permissions_best_effort(
                target_endpoint, write_target, work.metadata.permissions);
            if (staged) {
                for (;;) {
                    checkpoint(control, work.detail);
                    try {
                        target_endpoint.rename(write_target, target, false);
                        temporary.active = false;
                        break;
                    } catch (...) {
                        if (!target_endpoint.exists(target))
                            throw;
                        target = auto_rename(target_endpoint, work.target);
                    }
                }
                set_detail_target(control, work.detail, target);
                if (work.root) {
                    std::scoped_lock lock(mutex);
                    control->job.effective_target = target;
                }
            }
            if (control->job.spec.move) {
                std::scoped_lock lock(mutex);
                control->copied_files.push_back({work.source, target, work.metadata});
            }
        } catch (const Paused&) {
            temporary.active = false; // 暂停保留专属临时路径；取消/退出另行最佳努力清理。
            throw;
        }
    }

    void finalize(const std::shared_ptr<Control>& control) {
        if (!control->directories.empty()) {
            auto target_endpoint = resolve_endpoint(control, control->job.effective_target);
            while (control->permissions_done < control->directories.size()) {
                const auto& directory =
                    control
                        ->directories[control->directories.size() - 1 - control->permissions_done];
                checkpoint(control, directory.detail);
                restore_permissions_best_effort(
                    *target_endpoint, directory.target, directory.permissions);
                set_detail_state(control, directory.detail, TransferState::Completed);
                ++control->permissions_done;
            }
        }
        if (control->job.spec.move && !control->job.skipped) {
            // 先验证全部源文件仍是复制时的版本，再逐文件删除。绝不能递归删除
            // 整棵源树：扫描后新增的文件不在任务清单中，必须原样保留。
            while (control->verified_files < control->copied_files.size()) {
                const auto& copied = control->copied_files[control->verified_files];
                checkpoint(control);
                std::array<std::uint8_t, 32> target_hash;
                {
                    auto endpoint = resolve_endpoint(control, copied.target);
                    target_hash =
                        hash_file(*endpoint, copied.target, kMinBufferBytes, [this, &control] {
                            checkpoint(control);
                        });
                }
                auto endpoint = resolve_endpoint(control, copied.source);
                const auto before = endpoint->stat(copied.source);
                const auto source_hash =
                    hash_file(*endpoint, copied.source, kMinBufferBytes, [this, &control] {
                        checkpoint(control);
                    });
                const auto after = endpoint->stat(copied.source);
                if (before.kind != FileKind::Regular || before.size != copied.metadata.size ||
                    before.modified != copied.metadata.modified || before.size != after.size ||
                    before.modified != after.modified || source_hash != target_hash)
                    throw std::runtime_error(
                        "Source changed during move; source files were preserved");
                ++control->verified_files;
            }
            while (control->removed_files < control->copied_files.size()) {
                const auto& copied = control->copied_files[control->removed_files];
                checkpoint(control);
                auto endpoint = resolve_endpoint(control, copied.source);
                const auto current = endpoint->stat(copied.source);
                if (current.kind != FileKind::Regular || current.size != copied.metadata.size ||
                    current.modified != copied.metadata.modified)
                    throw std::runtime_error(
                        "Source changed before removal; remaining source files were preserved");
                endpoint->remove(copied.source, false);
                ++control->removed_files;
            }
            while (control->removed_directories < control->directories.size()) {
                const auto& directory = control->directories[control->directories.size() - 1 -
                                                             control->removed_directories];
                checkpoint(control);
                auto endpoint = resolve_endpoint(control, directory.source);
                if (!endpoint->list(directory.source).empty())
                    throw std::runtime_error(
                        "Source directory gained new entries; remaining content was preserved");
                endpoint->remove(directory.source, false);
                ++control->removed_directories;
            }
        }
    }

    void fail_job_locked(const std::shared_ptr<Control>& control, std::string error) {
        if (control->fatal_error.empty()) {
            control->fatal_error = std::move(error);
            control->job.error = control->fatal_error;
            control->cancellation_flag->store(true, std::memory_order_release);
            cancel_acquisitions_locked(control);
            for (const auto& work : control->ready_files) {
                queue_temporary_cleanup_locked(work);
                set_detail_state_locked(
                    control, work.detail, TransferState::Failed, control->fatal_error);
            }
            control->ready_files.clear();
        }
    }

    void finish_if_possible_locked(const std::shared_ptr<Control>& control) {
        if (active_locked(*control))
            return;
        if (control->cancel_requested) {
            for (std::size_t index = 0; index < control->details.size(); ++index) {
                if (!terminal_state(control->details[index].state)) {
                    set_detail_state_locked(control, index, TransferState::Cancelled);
                }
            }
            (void)set_state_locked(control, TransferState::Cancelled);
            retire_execution_metadata_locked(control);
            return;
        }
        if (stopping) {
            (void)set_state_locked(control, TransferState::Paused);
            return;
        }
        if (!control->fatal_error.empty()) {
            (void)set_state_locked(control, TransferState::Failed);
            retire_execution_metadata_locked(control);
            return;
        }
        if (control->pause_requested) {
            (void)set_state_locked(control, TransferState::Paused);
            return;
        }
        if (control->discovery_complete && control->finalization_complete) {
            control->job.buffer_bytes =
                configured_buffer_size == kAdaptiveBufferBytes
                    ? TransferManager::adaptive_buffer_size(control->job.bytes_total)
                    : configured_buffer_size;
            (void)set_state_locked(control, TransferState::Completed);
            retire_execution_metadata_locked(control);
        }
    }

    void retire_execution_metadata_locked(const std::shared_ptr<Control>& control) {
        if (control->discovery_stack.empty() && control->directories.empty() &&
            control->copied_files.empty())
            return;
        try {
            auto& retired = metadata_cleanup.emplace_back();
            retired.frames.swap(control->discovery_stack);
            retired.directories.swap(control->directories);
            retired.files.swap(control->copied_files);
            ensure_threads_locked();
        } catch (...) {
            // 回收调度失败不改变已确认的传输结果；残余快照最迟在退出时释放。
        }
    }

    bool can_discover_locked(const std::shared_ptr<Control>& candidate) const {
        if (terminal_state(candidate->job.state) || candidate->discovery_complete ||
            candidate->discovery_active || candidate->pause_requested ||
            candidate->cancel_requested || !candidate->fatal_error.empty() ||
            candidate->ready_files.size() >= kMaximumReadyItems)
            return false;
        const auto shares_server = [](const FileUri& a, const FileUri& b) {
            return a.is_sftp() && b.is_sftp() && a.authority() == b.authority();
        };
        for (const auto& [id, other] : controls) {
            if (!other->discovery_active)
                continue;
            const auto& a = candidate->job.spec;
            const auto& b = other->job.spec;
            if (shares_server(a.source, b.source) || shares_server(a.source, b.target) ||
                shares_server(a.target, b.source) || shares_server(a.target, b.target))
                return false;
        }
        return true;
    }

    void discovery_loop(ThreadSlot& slot) {
        // 最多两个发现槽，每个父任务/远程服务器同一时间仅由一个槽扫描；每64项轮转。
        // 文件边发现边入队，ready上限处主动让出而不是阻塞发现线程。
        for (;;) {
            std::shared_ptr<Control> control;
            {
                std::unique_lock lock(mutex);
                const bool ready = changed.wait_for(lock, kWorkerIdleTimeout, [this] {
                    if (stopping)
                        return true;
                    return std::ranges::any_of(job_order, [this](const TransferId id) {
                        const auto found = controls.find(id);
                        if (found == controls.end())
                            return false;
                        return can_discover_locked(found->second);
                    });
                });
                if (stopping || !ready) {
                    slot.finished = true;
                    --live_discovery_workers;
                    return;
                }
                for (std::size_t offset = 0; offset < job_order.size(); ++offset) {
                    const auto index = (discovery_round_robin + offset) % job_order.size();
                    const auto id = job_order[index];
                    const auto found = controls.find(id);
                    if (found == controls.end())
                        continue;
                    auto candidate = found->second;
                    if (!can_discover_locked(candidate)) {
                        continue;
                    }
                    control = std::move(candidate);
                    control->discovery_started = true;
                    control->discovery_active = true;
                    discovery_round_robin = (index + 1) % job_order.size();
                    (void)set_state_locked(control, TransferState::Running);
                    break;
                }
            }
            dispatch_notifications();

            bool paused{}, yielded{};
            try {
                discover(control);
            } catch (const Paused&) {
                paused = true;
            } catch (const DiscoveryYield&) {
                yielded = true;
            } catch (const Cancelled&) {
            } catch (const Stopped&) {
            } catch (const Aborted&) {
            } catch (const std::exception& error) {
                std::scoped_lock lock(mutex);
                fail_job_locked(control, error.what());
            } catch (...) {
                std::scoped_lock lock(mutex);
                fail_job_locked(control, "Unknown directory discovery error");
            }
            {
                std::scoped_lock lock(mutex);
                control->discovery_active = false;
                control->discovery_complete = !paused && !yielded;
                control->job.discovery_complete = control->discovery_complete;
                if (control->discovery_complete)
                    control->discovery_stack.clear();
                if (control->root_skipped && control->ready_files.empty()) {
                    control->finalization_complete = true;
                }
                finish_if_possible_locked(control);
                try {
                    ensure_threads_locked();
                } catch (const std::exception& error) {
                    fail_job_locked(control, error.what());
                }
            }
            changed.notify_all();
            dispatch_notifications();
        }
    }

    enum class WorkKind {
        None,
        File,
        Finalize
    };

    void queue_temporary_cleanup_locked(const FileWork& file) {
        // 清理不是任务正确性的前提，大量取消不能使尽力清理队列无限增长。
        if (file.prepared && file.staged && file.write_started &&
            temporary_cleanup.size() < kMaximumReadyItems)
            temporary_cleanup.push_back(file.write_target);
    }

    void cleanup_temporary(const FileUri& uri) noexcept {
        try {
            if (cleanup_resolver) {
                auto endpoint = cleanup_resolver(uri);
                if (endpoint && endpoint->accepts(uri) && endpoint->available())
                    endpoint->remove(uri, false);
                return;
            }
            // 不能因清理已取消任务而重新打开SSH或弹认证；没有可借用端点便安全跳过。
            if (uri.is_sftp())
                return;
            auto cancelled = std::make_shared<std::atomic_bool>(false);
            {
                std::scoped_lock lock(mutex);
                std::erase_if(cleanup_cancellations, [](const auto& item) {
                    return item.expired();
                });
                cleanup_cancellations.push_back(cancelled);
                cancelled->store(stopping, std::memory_order_release);
            }
            // 本地resolver保留取消预算；remove自身仍遵循端点I/O约定，不承诺协议
            // 操作严格在一秒内结束。远程清理只走上面的既有端点工厂，绝不在此建连。
            std::jthread deadline([cancelled](std::stop_token stop) {
                std::mutex timer_mutex;
                std::condition_variable_any timer_changed;
                std::unique_lock timer_lock(timer_mutex);
                timer_changed.wait_for(timer_lock, stop, std::chrono::seconds(1), [] {
                    return false;
                });
                if (!stop.stop_requested())
                    cancelled->store(true, std::memory_order_release);
            });
            auto endpoint = resolver(uri, cancelled);
            if (endpoint && endpoint->accepts(uri) && endpoint->available())
                endpoint->remove(uri, false);
        } catch (...) {}
    }

    bool can_start_file_locked(const FileWork& file) const {
        if (!file.source.is_sftp() || !file.target.is_sftp() ||
            file.source.authority() != file.target.authority()) {
            return true;
        }
        const auto found = active_same_server_copies.find(file.source.authority());
        return found == active_same_server_copies.end() || found->second < kMaximumSameServerCopies;
    }

    bool has_worker_work_locked() const {
        if (!temporary_cleanup.empty() || !metadata_cleanup.empty())
            return true;
        if (stopping)
            return true;
        for (const auto id : job_order) {
            const auto found = controls.find(id);
            if (found == controls.end())
                continue;
            const auto& control = *found->second;
            if (terminal_state(control.job.state) || control.pause_requested ||
                control.cancel_requested || !control.fatal_error.empty()) {
                continue;
            }
            if (active_file_workers < concurrency_limit && !control.ready_files.empty() &&
                can_start_file_locked(control.ready_files.front())) {
                return true;
            }
            if (control.discovery_complete && control.ready_files.empty() &&
                control.active_files == 0 && !control.finalization_active &&
                !control.finalization_complete) {
                return true;
            }
        }
        return false;
    }

    bool select_work_locked(std::shared_ptr<Control>& control, FileWork& file, WorkKind& kind) {
        // 从上次位置开始轮转父任务。文件工作受全局 concurrency_limit 限制，而目录
        // finalization 不占文件并发槽；这既避免大目录饿死小任务，也允许单任务吃满并发。
        if (job_order.empty())
            return false;
        for (std::size_t offset = 0; offset < job_order.size(); ++offset) {
            const std::size_t index = (round_robin_index + offset) % job_order.size();
            const auto found = controls.find(job_order[index]);
            if (found == controls.end())
                continue;
            auto candidate = found->second;
            if (terminal_state(candidate->job.state) || candidate->pause_requested ||
                candidate->cancel_requested || !candidate->fatal_error.empty()) {
                continue;
            }
            if (active_file_workers < concurrency_limit && !candidate->ready_files.empty()) {
                const auto& next = candidate->ready_files.front();
                const std::string same_server =
                    next.source.is_sftp() && next.target.is_sftp() &&
                            next.source.authority() == next.target.authority()
                        ? next.source.authority()
                        : std::string{};
                if (!can_start_file_locked(next)) {
                    continue;
                }
                control = std::move(candidate);
                file = std::move(control->ready_files.front());
                control->ready_files.pop_front();
                ++control->active_files;
                ++active_file_workers;
                if (!same_server.empty()) {
                    ++active_same_server_copies[same_server];
                }
                set_detail_state_locked(control, file.detail, TransferState::Running);
                kind = WorkKind::File;
                round_robin_index = (index + 1) % job_order.size();
                return true;
            }
            if (candidate->discovery_complete && candidate->ready_files.empty() &&
                candidate->active_files == 0 && !candidate->finalization_active &&
                !candidate->finalization_complete) {
                control = std::move(candidate);
                control->finalization_active = true;
                kind = WorkKind::Finalize;
                round_robin_index = (index + 1) % job_order.size();
                return true;
            }
        }
        return false;
    }

    void worker_loop(ThreadSlot& slot) {
        // 工作线程只在锁内领取/更新状态，实际端点获取和文件 I/O 全部在锁外执行。
        // 完成后再汇总父任务与详情状态，observer 也始终在释放管理器锁后调用。
        for (;;) {
            std::shared_ptr<Control> control;
            FileWork file;
            WorkKind kind{WorkKind::None};
            std::optional<FileUri> cleanup;
            std::optional<RetiredMetadata> retired;
            {
                std::unique_lock lock(mutex);
                const bool ready = changed.wait_for(lock, kWorkerIdleTimeout, [this] {
                    return has_worker_work_locked();
                });
                if (!ready) {
                    slot.finished = true;
                    --live_file_workers;
                    const bool last = live_file_workers == 0;
                    lock.unlock();
                    if (last)
                        buffers.ClearIdle();
                    return;
                }
                if (!metadata_cleanup.empty()) {
                    retired.emplace(std::move(metadata_cleanup.front()));
                    metadata_cleanup.pop_front();
                } else if (!temporary_cleanup.empty()) {
                    cleanup = std::move(temporary_cleanup.front());
                    temporary_cleanup.pop_front();
                } else {
                    if (stopping) {
                        slot.finished = true;
                        --live_file_workers;
                        return;
                    }
                    if (!select_work_locked(control, file, kind))
                        continue;
                }
                ++busy_file_workers;
            }
            if (cleanup || retired) {
                if (cleanup)
                    cleanup_temporary(*cleanup);
                retired.reset(); // 大量字符串/元数据在后台且管理器锁外析构。
                {
                    std::scoped_lock lock(mutex);
                    --busy_file_workers;
                }
                changed.notify_all();
                continue;
            }
            changed.notify_all();
            dispatch_notifications();

            std::string failure;
            bool cancelled{};
            bool stopped{};
            bool paused{};
            try {
                if (kind == WorkKind::File) {
                    core::PerfScope timing("transfer_file_work");
                    std::shared_ptr<IFileEndpoint> source_endpoint;
                    std::shared_ptr<IFileEndpoint> target_endpoint;
                    // 远程到远程按 server-id 固定顺序获取两端连接。相反方向任务因此不会
                    // 各占满一端连接池后互相等待，避免连接租约死锁。
                    if (file.source.is_sftp() && file.target.is_sftp() &&
                        file.target.authority() < file.source.authority()) {
                        target_endpoint = resolve_endpoint(control, file.target);
                        source_endpoint = resolve_endpoint(control, file.source);
                    } else {
                        source_endpoint = resolve_endpoint(control, file.source);
                        target_endpoint = resolve_endpoint(control, file.target);
                    }
                    copy_file(control, *source_endpoint, *target_endpoint, file);
                } else {
                    finalize(control);
                }
            } catch (const Paused&) {
                paused = true;
            } catch (const Cancelled&) {
                cancelled = true;
            } catch (const Stopped&) {
                stopped = true;
            } catch (const Aborted&) {
            } catch (const std::exception& error) {
                failure = error.what();
            } catch (...) {
                failure = "Unknown transfer error";
            }

            {
                std::scoped_lock lock(mutex);
                --busy_file_workers;
                if (kind == WorkKind::File) {
                    --control->active_files;
                    --active_file_workers;
                    if (file.source.is_sftp() && file.target.is_sftp() &&
                        file.source.authority() == file.target.authority()) {
                        const auto found = active_same_server_copies.find(file.source.authority());
                        if (found != active_same_server_copies.end() && --found->second == 0) {
                            active_same_server_copies.erase(found);
                        }
                    }
                    const bool requeue = paused && !control->cancel_requested && !stopping &&
                                         control->fatal_error.empty();
                    if (!requeue &&
                        (cancelled || stopped || paused || !failure.empty() ||
                         control->cancel_requested || stopping || !control->fatal_error.empty()))
                        queue_temporary_cleanup_locked(file);
                    if (requeue) {
                        file.resumed = true;
                        set_detail_state_locked(control,
                                                file.detail,
                                                control->pause_requested ? TransferState::Paused
                                                                         : TransferState::Queued);
                        control->ready_files.push_front(std::move(file));
                    } else if (failure.empty() && !cancelled && !stopped && !paused &&
                               control->fatal_error.empty()) {
                        set_detail_state_locked(control, file.detail, TransferState::Completed);
                    } else if (cancelled || control->cancel_requested) {
                        set_detail_state_locked(control, file.detail, TransferState::Cancelled);
                    } else if (stopped || stopping) {
                        set_detail_state_locked(control, file.detail, TransferState::Paused);
                    } else if (!failure.empty()) {
                        set_detail_state_locked(
                            control, file.detail, TransferState::Failed, failure);
                    }
                } else {
                    control->finalization_active = false;
                    if (paused)
                        // 已删除源不再重验；暂停后必须重验每个尚未删除的源/目标，
                        // 防止暂停期间同大小/时间的内容变化复用先前的散列确认。
                        control->verified_files = control->removed_files;
                    if (failure.empty() && !cancelled && !stopped && !paused &&
                        control->fatal_error.empty()) {
                        control->finalization_complete = true;
                    }
                }
                if (!failure.empty()) {
                    fail_job_locked(control, std::move(failure));
                }
                finish_if_possible_locked(control);
            }
            changed.notify_all();
            dispatch_notifications();
        }
    }

    void SetObserver(TransferObserver callback) {
        // 分配在更换前完成，消费通知时只复制shared_ptr。接受任务之后不应再因复制
        // 大型std::function抛出bad_alloc，尤其不能穿出noexcept的dispatch入口。
        auto replacement =
            callback ? std::make_shared<const TransferObserver>(std::move(callback)) : nullptr;
        {
            std::scoped_lock lock(mutex);
            observer.swap(replacement);
            notifications.clear();
        }
        // 旧回调可能捕获会重入管理器的资源，在锁外析构。
    }

    void Stop() {
        const auto caller = std::this_thread::get_id();
        {
            std::scoped_lock lock(mutex);
            const auto owns = [caller](const auto& slots) {
                return std::ranges::any_of(slots, [caller](const auto& slot) {
                    return slot->thread.joinable() && slot->thread.get_id() == caller;
                });
            };
            if (owns(discovery_workers) || owns(workers)) {
                throw std::logic_error(
                    "TransferManager::stop cannot be called from its worker thread");
            }
        }
        std::call_once(stop_once, [this] {
            {
                std::scoped_lock lock(mutex);
                stopping = true;
                for (const auto& weak : cleanup_cancellations)
                    if (const auto cancelled = weak.lock())
                        cancelled->store(true, std::memory_order_release);
                for (auto& [id, control] : controls) {
                    (void)id;
                    if (terminal_state(control->job.state))
                        continue;
                    control->pause_requested = true;
                    for (const auto& file : control->ready_files)
                        queue_temporary_cleanup_locked(file);
                    control->cancellation_flag->store(true, std::memory_order_release);
                    cancel_acquisitions_locked(control);
                    (void)set_state_locked(control, TransferState::Paused);
                }
            }
            changed.notify_all();
            dispatch_notifications();
            for (auto& worker : discovery_workers)
                if (worker->thread.joinable())
                    worker->thread.join();
            for (auto& worker : workers) {
                if (worker->thread.joinable())
                    worker->thread.join();
            }
            buffers.ClearIdle();
            {
                std::scoped_lock lock(mutex);
                for (auto& [id, control] : controls) {
                    (void)id;
                    if (!terminal_state(control->job.state)) {
                        (void)set_state_locked(control, TransferState::Paused);
                    }
                }
            }
            dispatch_notifications();
        });
    }

    CancellableEndpointResolver resolver;
    CleanupEndpointResolver cleanup_resolver;
    std::size_t concurrency_limit;
    std::size_t configured_buffer_size;
    FileBufferPool buffers;
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    bool stopping{};
    std::once_flag stop_once;
    std::size_t active_file_workers{};
    std::size_t busy_file_workers{};
    std::unordered_map<std::string, std::size_t> active_same_server_copies;
    std::deque<FileUri> temporary_cleanup;
    std::deque<RetiredMetadata> metadata_cleanup;
    std::vector<std::weak_ptr<std::atomic_bool>> cleanup_cancellations;
    TransferId next_id{1};
    std::unordered_map<TransferId, std::shared_ptr<Control>> controls;
    std::vector<TransferId> job_order;
    std::size_t round_robin_index{};
    std::size_t discovery_round_robin{};
    std::vector<std::unique_ptr<ThreadSlot>> discovery_workers, workers;
    std::size_t live_discovery_workers{}, live_file_workers{};
#ifdef SLINK_TRANSFER_TESTS
    unsigned rejected_thread_starts{};
#endif
    std::shared_ptr<const TransferObserver> observer;
    std::deque<TransferJob> notifications;
    bool dispatching_notifications{};
    std::uint64_t job_revision{1};
    std::uint64_t job_structure_revision{1};
    std::deque<std::pair<std::uint64_t, TransferId>> job_changes;
};

TransferManager::TransferManager(EndpointResolver resolver,
                                 const std::size_t concurrency,
                                 const std::size_t buffer_bytes,
                                 CleanupEndpointResolver cleanup_resolver)
    : TransferManager(
          [resolver = std::move(resolver)](const FileUri& uri,
                                           std::shared_ptr<const std::atomic_bool>) {
              return resolver(uri);
          },
          concurrency,
          buffer_bytes,
          std::move(cleanup_resolver)) {}

TransferManager::TransferManager(CancellableEndpointResolver resolver,
                                 const std::size_t concurrency,
                                 const std::size_t buffer_bytes,
                                 CleanupEndpointResolver cleanup_resolver)
    : impl_(std::make_unique<Impl>(
          std::move(resolver), concurrency, buffer_bytes, std::move(cleanup_resolver))) {}

TransferManager::~TransferManager() = default;

std::size_t TransferManager::background_thread_count() const noexcept {
    std::scoped_lock lock(impl_->mutex);
    return impl_->live_file_workers + impl_->live_discovery_workers;
}

TransferBufferStatistics TransferManager::buffer_statistics() const noexcept {
    return impl_->buffers.Statistics();
}

#ifdef SLINK_TRANSFER_TESTS
void TransferManager::FailThreadStartsForTesting(unsigned count) {
    std::scoped_lock lock(impl_->mutex);
    impl_->rejected_thread_starts = count;
}
#endif

TransferId TransferManager::enqueue(TransferSpec spec) {
    validate_transfer_paths(spec);
    TransferId id{};
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->stopping) {
            throw std::logic_error("Cannot enqueue after TransferManager::stop");
        }
        if (impl_->next_id == 0) {
            throw std::overflow_error("Transfer id space is exhausted");
        }
        id = impl_->next_id;
        auto control = std::make_shared<Impl::Control>();
        control->job.id = id;
        control->job.effective_target = spec.target;
        control->job.spec = std::move(spec);
        impl_->register_job_locked(control, true);
        impl_->next_id = id == (std::numeric_limits<TransferId>::max)() ? 0 : id + 1;
    }
    impl_->changed.notify_all();
    impl_->dispatch_notifications();
    return id;
}

TransferId TransferManager::restore(TransferJob snapshot) {
    if (snapshot.id == 0) {
        throw std::invalid_argument("A restored transfer requires a non-zero id");
    }
    if (snapshot.state != TransferState::Paused && snapshot.state != TransferState::Failed) {
        throw std::invalid_argument("Only paused or failed transfers can be restored");
    }
    if (snapshot.bytes_total != 0 && snapshot.bytes_transferred > snapshot.bytes_total) {
        throw std::invalid_argument("Restored transfer progress exceeds its total size");
    }
    if (snapshot.effective_target == FileUri{}) {
        snapshot.effective_target = snapshot.spec.target;
    }
    validate_transfer_paths(snapshot.spec);
    const auto id = snapshot.id;
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->stopping) {
            throw std::logic_error("Cannot restore after TransferManager::stop");
        }
        if (impl_->controls.contains(id)) {
            throw std::invalid_argument("A transfer with this persistent id already exists");
        }
        auto control = std::make_shared<Impl::Control>();
        control->job = std::move(snapshot);
        control->job.id = id;
        control->restored = true;
        control->pause_requested = control->job.state == TransferState::Paused;
        impl_->register_job_locked(control, false);
        if (impl_->next_id != 0 && id >= impl_->next_id) {
            impl_->next_id = id == (std::numeric_limits<TransferId>::max)() ? 0 : id + 1;
        }
    }
    impl_->changed.notify_all();
    impl_->dispatch_notifications();
    return id;
}

void TransferManager::pause(const TransferId id) {
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->stopping)
            return;
        const auto control = impl_->find_locked(id);
        if (terminal_state(control->job.state))
            return;
        control->pause_requested = true;
        Impl::cancel_acquisitions_locked(control);
        (void)impl_->set_state_locked(control, TransferState::Paused);
    }
    impl_->changed.notify_all();
    impl_->dispatch_notifications();
}

void TransferManager::resume(const TransferId id) {
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->stopping) {
            throw std::logic_error("Cannot resume after TransferManager::stop");
        }
        const auto control = impl_->find_locked(id);
        if (terminal_state(control->job.state))
            return;
        if (control->restored) {
            control->job.bytes_transferred = 0;
            control->job.bytes_total = 0;
            control->job.buffer_bytes = 0;
            control->job.skipped = false;
            control->job.error.clear();
            control->job.effective_target = control->job.spec.target;
            control->last_progress_notification = {};
            control->last_discovery_notification = {};
            control->restored = false;
            impl_->reset_details_locked(control);
        }
        control->pause_requested = false;
        (void)impl_->set_state_locked(
            control, control->discovery_started ? TransferState::Running : TransferState::Queued);
        impl_->ensure_threads_locked();
    }
    impl_->changed.notify_all();
    impl_->dispatch_notifications();
}

void TransferManager::cancel(const TransferId id) {
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->stopping)
            return;
        const auto control = impl_->find_locked(id);
        if (terminal_state(control->job.state))
            return;
        control->cancel_requested = true;
        control->cancellation_flag->store(true, std::memory_order_release);
        Impl::cancel_acquisitions_locked(control);
        for (const auto& work : control->ready_files) {
            impl_->queue_temporary_cleanup_locked(work);
            impl_->set_detail_state_locked(control, work.detail, TransferState::Cancelled);
        }
        control->ready_files.clear();
        impl_->finish_if_possible_locked(control);
    }
    impl_->changed.notify_all();
    impl_->dispatch_notifications();
}

void TransferManager::retry(const TransferId id) {
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->stopping) {
            throw std::logic_error("Cannot retry after TransferManager::stop");
        }
        const auto control = impl_->find_locked(id);
        if (control->job.state != TransferState::Failed &&
            control->job.state != TransferState::Cancelled) {
            throw std::logic_error("Only failed or cancelled transfers can be retried");
        }
        control->pause_requested = false;
        control->cancel_requested = false;
        control->restored = false;
        control->cancellation_flag = std::make_shared<std::atomic_bool>(false);
        control->job.bytes_transferred = 0;
        control->job.bytes_total = 0;
        control->job.buffer_bytes = 0;
        control->job.skipped = false;
        control->job.error.clear();
        control->job.effective_target = control->job.spec.target;
        control->last_progress_notification = {};
        control->last_discovery_notification = {};
        impl_->reset_details_locked(control);
        (void)impl_->set_state_locked(control, TransferState::Queued);
        impl_->ensure_threads_locked();
    }
    impl_->changed.notify_all();
    impl_->dispatch_notifications();
}

std::size_t TransferManager::clear_terminal() {
    std::size_t removed{};
    {
        std::scoped_lock lock(impl_->mutex);
        for (auto item = impl_->controls.begin(); item != impl_->controls.end();) {
            const auto& control = item->second;
            if (!terminal_state(control->job.state) || impl_->active_locked(*control)) {
                ++item;
                continue;
            }
            if (control->job.state == TransferState::Failed) {
                (void)impl_->set_state_locked(control, TransferState::Cancelled);
            }
            item = impl_->controls.erase(item);
            ++removed;
        }
        std::erase_if(impl_->job_order, [this](const TransferId id) {
            return !impl_->controls.contains(id);
        });
        if (removed)
            impl_->job_structure_revision = ++impl_->job_revision;
        if (!impl_->job_order.empty()) {
            impl_->round_robin_index %= impl_->job_order.size();
        } else {
            impl_->round_robin_index = 0;
        }
    }
    if (removed != 0) {
        impl_->changed.notify_all();
        impl_->dispatch_notifications();
    }
    return removed;
}

void TransferManager::set_observer(TransferObserver observer) {
    impl_->SetObserver(std::move(observer));
}

void TransferManager::stop() {
    impl_->Stop();
}

void TransferManager::set_concurrency(const std::size_t concurrency) {
    if (concurrency < kMinConcurrency || concurrency > kMaxConcurrency) {
        throw std::out_of_range("Transfer concurrency must be between 1 and 8");
    }
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->stopping) {
            throw std::logic_error("Cannot change concurrency after TransferManager::stop");
        }
        impl_->concurrency_limit = concurrency;
        if (!impl_->controls.empty())
            impl_->ensure_threads_locked();
    }
    impl_->changed.notify_all();
}

std::size_t TransferManager::concurrency() const noexcept {
    std::scoped_lock lock(impl_->mutex);
    return impl_->concurrency_limit;
}

std::optional<TransferJob> TransferManager::get(const TransferId id) const {
    std::scoped_lock lock(impl_->mutex);
    const auto found = impl_->controls.find(id);
    if (found == impl_->controls.end())
        return std::nullopt;
    return found->second->job;
}

std::vector<TransferJob> TransferManager::jobs() const {
    std::vector<TransferJob> result;
    {
        std::scoped_lock lock(impl_->mutex);
        result.reserve(impl_->controls.size());
        for (const auto& [id, control] : impl_->controls) {
            (void)id;
            result.push_back(control->job);
        }
    }
    std::ranges::sort(result, {}, &TransferJob::id);
    return result;
}

TransferJobSnapshot TransferManager::job_snapshot(const std::uint64_t after_revision) const {
    TransferJobSnapshot result;
    {
        std::scoped_lock lock(impl_->mutex);
        result.revision = impl_->job_revision;
        if (after_revision == result.revision)
            return result;
        result.reset =
            after_revision == 0 || after_revision > result.revision ||
            after_revision < impl_->job_structure_revision ||
            (!impl_->job_changes.empty() && after_revision < impl_->job_changes.front().first - 1);
        if (result.reset) {
            result.items.reserve(impl_->controls.size());
            for (const auto& [id, control] : impl_->controls)
                result.items.push_back(control->job);
        } else {
            std::unordered_set<TransferId> ids;
            for (auto it = impl_->job_changes.rbegin();
                 it != impl_->job_changes.rend() && it->first > after_revision;
                 ++it)
                ids.insert(it->second);
            result.items.reserve(ids.size());
            for (const auto id : ids) {
                if (const auto found = impl_->controls.find(id); found != impl_->controls.end())
                    result.items.push_back(found->second->job);
            }
        }
    }
    // 排序只依赖快照，不让全部传输工作线程为 UI 排序等待全局锁。
    std::ranges::sort(result.items, {}, &TransferJob::id);
    return result;
}

TransferDetailSnapshot TransferManager::details(const TransferId id,
                                                const std::uint64_t after_revision) const {
    // 大目录分块复制详情，在块之间放开全局锁，让暂停/取消及其他文件的进度更新通过。
    // revision 固定为读取开始时的水位；块内若看到更新值，下次增量仍会再次覆盖它，
    // 因而不会把尚未读取的变化错误地标记成已消费。重试导致拓扑重置时重新取快照。
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::shared_ptr<Impl::Control> control;
        TransferDetailSnapshot result;
        std::vector<std::size_t> indices;
        indices.reserve(Impl::kMaximumDetailChanges);
        std::uint64_t reset_revision{};
        std::size_t count{};
        {
            std::scoped_lock lock(impl_->mutex);
            control = impl_->find_locked(id);
            result.revision = control->detail_revision;
            if (after_revision == result.revision)
                return result;
            reset_revision = control->detail_reset_revision;
            result.reset = after_revision == 0 || after_revision > result.revision ||
                           after_revision < reset_revision ||
                           after_revision < control->oldest_incremental_revision;
            count = control->details.size();
            if (!result.reset)
                for (const auto& change : control->detail_changes)
                    if (change.revision > after_revision && change.index < count)
                        indices.push_back(change.index);
        }
        if (!result.reset) {
            std::ranges::sort(indices);
            indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
            count = indices.size();
        }
        result.items.reserve(count);
        bool restarted{};
        constexpr std::size_t kCopyChunkItems = 64;
        for (std::size_t offset = 0; offset < count; offset += kCopyChunkItems) {
            std::scoped_lock lock(impl_->mutex);
            if (control->detail_reset_revision != reset_revision) {
                restarted = true;
                break;
            }
            for (auto item = offset; item < (std::min)(count, offset + kCopyChunkItems); ++item)
                result.items.push_back(control->details[result.reset ? item : indices[item]]);
        }
        if (!restarted)
            return result;
    }
    // 极端快速连续重试时退回一次原子复制，避免 UI 调用无限重试。
    std::scoped_lock lock(impl_->mutex);
    const auto found = impl_->controls.find(id);
    if (found == impl_->controls.end()) {
        throw std::out_of_range("Unknown transfer id");
    }
    const auto& control = found->second;
    TransferDetailSnapshot result;
    result.revision = control->detail_revision;
    if (after_revision == result.revision)
        return result;
    const bool requires_reset = after_revision == 0 ||
                                after_revision < control->detail_reset_revision ||
                                after_revision < control->oldest_incremental_revision;
    if (requires_reset) {
        result.reset = true;
        result.items = control->details;
        return result;
    }
    std::unordered_set<std::size_t> emitted;
    for (const auto& change : control->detail_changes) {
        if (change.revision <= after_revision || !emitted.insert(change.index).second ||
            change.index >= control->details.size()) {
            continue;
        }
        result.items.push_back(control->details[change.index]);
    }
    return result;
}

bool TransferManager::wait(const TransferId id, const std::chrono::milliseconds timeout) const {
    std::unique_lock lock(impl_->mutex);
    const auto found = impl_->controls.find(id);
    if (found == impl_->controls.end())
        return false;
    // 等待期间容器可能清空/重排，必须持有任务本身，不能捕获迭代器。
    const auto control = found->second;
    return impl_->changed.wait_for(lock, timeout, [&] {
        return terminal_state(control->job.state);
    });
}

} // namespace SLink::transfer
