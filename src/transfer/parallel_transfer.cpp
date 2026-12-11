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

namespace SLink::transfer
{
namespace
{

bool TerminalState(const TransferState tState)
{
    return tState == TransferState::Completed || tState == TransferState::Failed || tState == TransferState::Cancelled;
}

char FoldedPathCharacter(const char chValue) noexcept
{
    return chValue >= 'A' && chValue <= 'Z' ? static_cast<char>(chValue - 'A' + 'a') : chValue;
}

bool SamePathPrefix(std::string_view sLeft, std::string_view sRight, const bool bCaseInsensitive) noexcept
{
    if (sLeft.size() > sRight.size())
    {
        return false;
    }
    for (std::size_t nIndex = 0; nIndex < sLeft.size(); ++nIndex)
    {
        const char chLhs = bCaseInsensitive ? FoldedPathCharacter(sLeft[nIndex]) : sLeft[nIndex];
        const char chRhs = bCaseInsensitive ? FoldedPathCharacter(sRight[nIndex]) : sRight[nIndex];
        if (chLhs != chRhs)
        {
            return false;
        }
    }
    return true;
}

bool same_endpoint(const FileUri &tLeft, const FileUri &tRight) noexcept
{
    if (tLeft.scheme() != tRight.scheme())
    {
        return false;
    }
    return tLeft.is_local() || tLeft.authority() == tRight.authority();
}

bool SamePath(const FileUri &tLeft, const FileUri &tRight) noexcept
{
    return same_endpoint(tLeft, tRight) && tLeft.path().size() == tRight.path().size() &&
           SamePathPrefix(tLeft.path(), tRight.path(), tLeft.is_local());
}

bool target_is_descendant(const FileUri &tSource, const FileUri &tTarget) noexcept
{
    if (!same_endpoint(tSource, tTarget) || tTarget.path().size() <= tSource.path().size() ||
        !SamePathPrefix(tSource.path(), tTarget.path(), tSource.is_local()))
    {
        return false;
    }
    return tSource.path().back() == '/' || tTarget.path()[tSource.path().size()] == '/';
}

void ValidateTransferPaths(const TransferSpec &tSpec)
{
    if (SamePath(tSpec.source, tSpec.target))
    {
        throw std::invalid_argument("Source and target paths are identical");
    }
    if (target_is_descendant(tSpec.source, tSpec.target))
    {
        throw std::invalid_argument("Cannot transfer a directory into itself or one of its subdirectories");
    }
}

class CSha256
{
public:
    void Update(std::span<const std::byte> arBytes)
    {
        for (const auto tValue : arBytes)
        {
            m_arBlock[m_nBlockSize++] = std::to_integer<std::uint8_t>(tValue);
            ++m_nByteCount;
            if (m_nBlockSize == m_arBlock.size())
            {
                Transform();
                m_nBlockSize = 0;
            }
        }
    }

    std::array<std::uint8_t, 32> Finish()
    {
        const auto tBitCount = m_nByteCount * 8;
        m_arBlock[m_nBlockSize++] = 0x80;
        if (m_nBlockSize > 56)
        {
            while (m_nBlockSize < 64)
            {
                m_arBlock[m_nBlockSize++] = 0;
            }
            Transform();
            m_nBlockSize = 0;
        }
        while (m_nBlockSize < 56)
        {
            m_arBlock[m_nBlockSize++] = 0;
        }
        for (int nShift = 56; nShift >= 0; nShift -= 8)
        {
            m_arBlock[m_nBlockSize++] = static_cast<std::uint8_t>(tBitCount >> nShift);
        }
        Transform();

        std::array<std::uint8_t, 32> arResult{};
        for (std::size_t nIndex = 0; nIndex < m_arState.size(); ++nIndex)
        {
            arResult[nIndex * 4] = static_cast<std::uint8_t>(m_arState[nIndex] >> 24);
            arResult[nIndex * 4 + 1] = static_cast<std::uint8_t>(m_arState[nIndex] >> 16);
            arResult[nIndex * 4 + 2] = static_cast<std::uint8_t>(m_arState[nIndex] >> 8);
            arResult[nIndex * 4 + 3] = static_cast<std::uint8_t>(m_arState[nIndex]);
        }
        return arResult;
    }

private:
    void Transform()
    {
        static constexpr std::array<std::uint32_t, 64> arConstants{
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        std::array<std::uint32_t, 64> arWords{};
        for (std::size_t nIndex = 0; nIndex < 16; ++nIndex)
        {
            arWords[nIndex] = (static_cast<std::uint32_t>(m_arBlock[nIndex * 4]) << 24) |
                              (static_cast<std::uint32_t>(m_arBlock[nIndex * 4 + 1]) << 16) |
                              (static_cast<std::uint32_t>(m_arBlock[nIndex * 4 + 2]) << 8) | m_arBlock[nIndex * 4 + 3];
        }
        for (std::size_t nIndex = 16; nIndex < 64; ++nIndex)
        {
            const auto tS0 =
                std::rotr(arWords[nIndex - 15], 7) ^ std::rotr(arWords[nIndex - 15], 18) ^ (arWords[nIndex - 15] >> 3);
            const auto tS1 =
                std::rotr(arWords[nIndex - 2], 17) ^ std::rotr(arWords[nIndex - 2], 19) ^ (arWords[nIndex - 2] >> 10);
            arWords[nIndex] = arWords[nIndex - 16] + tS0 + arWords[nIndex - 7] + tS1;
        }
        auto [a, b, c, d, e, f, g, h] = m_arState;
        for (std::size_t nIndex = 0; nIndex < 64; ++nIndex)
        {
            const auto tS1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const auto tChoice = (e & f) ^ (~e & g);
            const auto tTemp1 = h + tS1 + tChoice + arConstants[nIndex] + arWords[nIndex];
            const auto tS0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const auto tMajority = (a & b) ^ (a & c) ^ (b & c);
            const auto tTemp2 = tS0 + tMajority;
            h = g;
            g = f;
            f = e;
            e = d + tTemp1;
            d = c;
            c = b;
            b = a;
            a = tTemp1 + tTemp2;
        }
        m_arState[0] += a;
        m_arState[1] += b;
        m_arState[2] += c;
        m_arState[3] += d;
        m_arState[4] += e;
        m_arState[5] += f;
        m_arState[6] += g;
        m_arState[7] += h;
    }

    std::array<std::uint32_t, 8> m_arState{
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<std::uint8_t, 64> m_arBlock{};
    std::size_t m_nBlockSize{};
    std::uint64_t m_nByteCount{};
};

template <typename Checkpoint>
std::array<std::uint8_t, 32>
Digest(IFileEndpoint &tEndpoint, const FileUri &tUri, std::span<std::byte> arBuffer, Checkpoint tCheckpoint)
{
    CSha256 tHash;
    auto tStream = tEndpoint.open_read(tUri);
    for (;;)
    {
        tCheckpoint();
        const auto tCount = tStream->read(arBuffer);
        if (tCount == 0)
        {
            break;
        }
        if (tCount > arBuffer.size())
        {
            throw std::runtime_error("Endpoint returned an invalid digest read length");
        }
        tHash.Update(std::span<const std::byte>(arBuffer.data(), tCount));
    }
    return tHash.Finish();
}

// 续传前只读取已有长度，不能仅凭大小认定残留文件属于当前源文件。
// 校验期间不打开写流，前缀不一致或读取失败时保持目标原样，交给用户选择覆盖。
template <typename Checkpoint>
std::array<std::uint8_t, 32> PrefixDigest(IFileEndpoint &tEndpoint,
                                          const FileUri &tUri,
                                          std::uint64_t length,
                                          std::span<std::byte> arBuffer,
                                          Checkpoint tCheckpoint)
{
    CSha256 tHash;
    auto tInput = tEndpoint.open_read(tUri);
    while (length != 0)
    {
        tCheckpoint();
        const auto tAvailable =
            static_cast<std::size_t>((std::min)(length, static_cast<std::uint64_t>(arBuffer.size())));
        const auto tCount = tInput->read(std::span<std::byte>(arBuffer).first(tAvailable));
        if (tCount == 0 || tCount > tAvailable)
        {
            throw std::runtime_error("Resume prefix changed or returned an invalid read length");
        }
        tHash.Update(std::span<const std::byte>(arBuffer.data(), tCount));
        length -= tCount;
    }
    return tHash.Finish();
}

FileUri auto_rename(IFileEndpoint &tEndpoint, const FileUri &tTarget)
{
    const auto tName = tTarget.filename();
    const auto tDot = tName.find_last_of('.');
    const auto tBase = tDot == std::string::npos || tDot == 0 ? tName : tName.substr(0, tDot);
    const auto tExtension = tDot == std::string::npos || tDot == 0 ? std::string{} : tName.substr(tDot);
    for (std::size_t nIndex = 1; nIndex < 100000; ++nIndex)
    {
        auto tCandidate = tTarget.parent().joined(tBase + " (" + std::to_string(nIndex) + ")" + tExtension);
        if (!tEndpoint.exists(tCandidate))
        {
            return tCandidate;
        }
    }
    throw std::runtime_error("Cannot find a free auto-rename target");
}

FileUri TemporaryTransferFile(const FileUri &tTarget)
{
    static std::atomic<std::uint64_t> nSequence{};
    std::random_device tRandom;
    std::ostringstream tName;
    tName << ".SLink-transfer-" << std::hex << tRandom() << tRandom() << '-'
          << nSequence.fetch_add(1, std::memory_order_relaxed) << ".tmp";
    return tTarget.parent().joined(tName.str());
}

} // namespace

class TransferManager::Impl
{
public:
    static constexpr std::size_t nKMaximumReadyItems = 2048;
    static constexpr std::size_t nKMaximumDetailChanges = 4096;
    // 详情树只服务界面展开，不参与传输正确性。大型目录超过上限后仍继续扫描和传输，
    // 但不再为每个后续子项永久保存两份 URI 和状态字符串。
    static constexpr std::size_t nKMaximumRetainedDetails = 8192;
    static constexpr std::size_t nKMaximumSameServerCopies = 2;
    static constexpr auto tKWorkerIdleTimeout = std::chrono::seconds(3);
    static constexpr std::size_t nKDiscoveryQuantum = 64;
    static constexpr std::size_t nKNoDetail = (std::numeric_limits<std::size_t>::max)();

    struct TFileWork
    {
        FileUri m_tSource;
        FileUri m_tTarget;
        FileStat m_tMetadata;
        std::size_t m_nDetail{nKNoDetail};
        std::size_t m_nAggregateDetail{nKNoDetail};
        bool m_bRoot{};
        // 暂停只释放执行资源，不丢弃已经确认写入的字节及自动重命名临时文件身份。
        bool m_bPrepared{};
        bool m_bStaged{};
        bool m_bWriteStarted{};
        bool m_bCopyComplete{};
        bool m_bResumed{};
        std::uint64_t position{};
        std::uint64_t m_nInitialOffset{};
        FileUri m_tActualTarget;
        FileUri m_tWriteTarget;
    };

    struct TDirectoryFrame
    {
        FileUri m_tSource;
        FileUri m_tTarget;
        FileStat m_tMetadata;
        TransferItemId m_tParentId{};
        std::size_t m_nDetail{nKNoDetail};
        std::vector<DirectoryEntry> m_arEntries;
        std::size_t m_nNextEntry{};
        bool m_bRoot{};
        bool m_bLoaded{};
        bool m_bPrepared{};
    };

    struct TDirectoryFinalize
    {
        FileUri m_tSource;
        FileUri m_tTarget;
        std::uint32_t m_nPermissions{};
        std::size_t m_nDetail{nKNoDetail};
    };

    struct TCompletedFile
    {
        // 移动收尾只需要源版本及最终目标，不保留暂停执行态/临时路径的冗余副本。
        FileUri m_tSource;
        FileUri m_tTarget;
        FileStat m_tMetadata;
    };

    struct TRetiredMetadata
    {
        std::vector<TDirectoryFrame> m_arFrames;
        std::vector<TDirectoryFinalize> m_arDirectories;
        std::vector<TCompletedFile> m_arFiles;
    };

    struct ThreadSlot
    {
        std::thread m_tThread;
        bool m_bFinished{};
    };

    struct FileBuffer
    {
        std::unique_ptr<std::byte[]> m_pBytes;
        std::size_t m_nCapacity{};
    };

    // 缓冲属于正在复制的文件，而非线程。等待连接租约的线程不能继续占用上一文件的缓冲。
    // 全局驻留上限32MiB（8×4MiB），闲置缓存至多16MiB；最后一个文件worker退出时清空。
    class CFileBufferPool
    {
    public:
        static constexpr std::size_t nKMaximumBytes = kMaxConcurrency * kMaxBufferBytes;
        static constexpr std::size_t nKMaximumCachedBytes = 4 * kMaxBufferBytes;
        struct TLease
        {
            CFileBufferPool &m_tOwner;
            FileBuffer m_tBuffer;
            std::size_t m_nRequested{};
            TLease(const TLease &) = delete;
            TLease &operator=(const TLease &) = delete;
            TLease(CFileBufferPool &tPool, FileBuffer tValue, std::size_t nSize) noexcept
                : m_tOwner(tPool), m_tBuffer(std::move(tValue)), m_nRequested(nSize)
            {
            }
            ~TLease()
            {
                m_tOwner.Return(std::move(m_tBuffer));
            }
            std::span<std::byte> Span() const noexcept
            {
                return {m_tBuffer.m_pBytes.get(), m_nRequested};
            }
        };

        TLease Acquire(std::size_t nSize)
        {
            for (;;)
            {
                std::unique_lock tLock(mutex_);
                auto tBest = m_arCached.end();
                for (auto tItem = m_arCached.begin(); tItem != m_arCached.end(); ++tItem)
                {
                    if (tItem->m_pBytes && tItem->m_nCapacity >= nSize &&
                        (tBest == m_arCached.end() || tItem->m_nCapacity < tBest->m_nCapacity))
                    {
                        tBest = tItem;
                    }
                }
                if (tBest != m_arCached.end())
                {
                    auto tBuffer = std::move(*tBest);
                    m_nCachedBytes -= tBuffer.m_nCapacity;
                    *tBest = {};
                    return TLease(*this, std::move(tBuffer), nSize);
                }
                // 没有可复用的大块时先淘汰小块，避免混合文件大小使缓存碎片叠加到活动内存。
                if (m_nCachedBytes != 0)
                {
                    tLock.unlock();
                    ClearIdle();
                    continue;
                }
                if (nSize > nKMaximumBytes - m_nResidentBytes && m_nRetiringBytes != 0)
                {
                    changed_.wait(tLock,
                                  [&]
                                  {
                                      return nSize <= nKMaximumBytes - m_nResidentBytes || m_nRetiringBytes == 0;
                                  });
                    continue;
                }
                if (nSize > nKMaximumBytes - m_nResidentBytes)
                {
                    throw std::runtime_error("Transfer buffer budget exhausted");
                }
                m_nResidentBytes += nSize; // 先预留预算；并发分配也不得突破总上限。
                m_nPeakBytes = (std::max)(m_nPeakBytes, m_nResidentBytes);
                break;
            }
            try
            {
                auto tBytes = std::make_unique_for_overwrite<std::byte[]>(nSize);
                return TLease(*this, {std::move(tBytes), nSize}, nSize);
            }
            catch (...)
            {
                std::scoped_lock tLock(mutex_);
                m_nResidentBytes -= nSize;
                changed_.notify_all();
                throw;
            }
        }

        void ClearIdle() noexcept
        {
            std::array<FileBuffer, kMaxConcurrency> arRetired;
            std::size_t nReleased{};
            {
                std::scoped_lock tLock(mutex_);
                arRetired.swap(m_arCached);
                nReleased = m_nCachedBytes;
                m_nRetiringBytes += nReleased;
                m_nCachedBytes = 0;
            }
            arRetired = {}; // 在物理释放完成之前仍占预算，不能让并发分配突破上限。
            FinishRetiring(nReleased);
        }

        TransferBufferStatistics Statistics() const noexcept
        {
            std::scoped_lock tLock(mutex_);
            return {m_nResidentBytes, m_nCachedBytes, m_nPeakBytes};
        }

    private:
        void Return(FileBuffer tBuffer) noexcept
        {
            {
                std::scoped_lock tLock(mutex_);
                const auto tEmpty = std::find_if(m_arCached.begin(),
                                                 m_arCached.end(),
                                                 [](const auto &tItem)
                                                 {
                                                     return !tItem.m_pBytes;
                                                 });
                if (tBuffer.m_nCapacity <= nKMaximumCachedBytes - m_nCachedBytes && tEmpty != m_arCached.end())
                {
                    m_nCachedBytes += tBuffer.m_nCapacity;
                    *tEmpty = std::move(tBuffer);
                    return;
                }
                m_nRetiringBytes += tBuffer.m_nCapacity;
            }
            tBuffer.m_pBytes.reset();
            FinishRetiring(tBuffer.m_nCapacity);
        }
        void FinishRetiring(std::size_t nBytes) noexcept
        {
            std::scoped_lock tLock(mutex_);
            m_nResidentBytes -= nBytes;
            m_nRetiringBytes -= nBytes;
            changed_.notify_all();
        }
        mutable std::mutex mutex_;
        std::condition_variable changed_;
        std::array<FileBuffer, kMaxConcurrency> m_arCached;
        std::size_t m_nResidentBytes{};
        std::size_t m_nCachedBytes{};
        std::size_t m_nRetiringBytes{};
        std::size_t m_nPeakBytes{};
    };

    struct TControl
    {
        struct TDetailChange
        {
            std::uint64_t m_nRevision{};
            std::size_t m_nIndex{};
        };

        TransferJob m_tJob;
        bool m_bPauseRequested{};
        bool m_bCancelRequested{};
        bool m_bRestored{};
        bool m_bDiscoveryStarted{};
        bool m_bDiscoveryActive{};
        bool m_bDiscoveryComplete{};
        bool m_bFinalizationActive{};
        bool m_bFinalizationComplete{};
        bool m_bRootSkipped{};
        std::size_t m_nActiveFiles{};
        std::string m_sFatalError;
        std::shared_ptr<std::atomic_bool> m_pCancellationFlag{std::make_shared<std::atomic_bool>(false)};
        std::vector<std::weak_ptr<std::atomic_bool>> m_arEndpointAcquisitions;
        std::chrono::steady_clock::time_point m_tLastProgressNotification{};
        std::chrono::steady_clock::time_point m_tLastDiscoveryNotification{};
        std::deque<TFileWork> m_arReadyFiles;
        std::vector<TDirectoryFrame> m_arDiscoveryStack;
        bool m_bDiscoveryInitialized{};
        std::vector<TDirectoryFinalize> m_arDirectories;
        std::vector<TCompletedFile> m_arCopiedFiles;
        std::size_t m_nPermissionsDone{};
        std::size_t m_nVerifiedFiles{};
        std::size_t m_nRemovedFiles{};
        std::size_t m_nRemovedDirectories{};
        std::vector<TransferItemProgress> m_arDetails;
        std::deque<TDetailChange> m_arDetailChanges;
        std::uint64_t m_nDetailRevision{};
        std::uint64_t m_nDetailResetRevision{};
        std::uint64_t m_nOldestIncrementalRevision{};
    };

    Impl(CancellableEndpointResolver tEndpointResolver,
         const std::size_t nRequestedConcurrency,
         const std::size_t nRequestedBuffer,
         CleanupEndpointResolver tExistingEndpointResolver)
        : m_tResolver(std::move(tEndpointResolver)), m_tCleanupResolver(std::move(tExistingEndpointResolver)),
          m_nConcurrencyLimit(nRequestedConcurrency),
          m_nConfiguredBufferSize(nRequestedBuffer == kAdaptiveBufferBytes
                                      ? kAdaptiveBufferBytes
                                      : std::clamp(nRequestedBuffer, kMinBufferBytes, kMaxBufferBytes))
    {
        if (!m_tResolver)
        {
            throw std::invalid_argument("TransferManager requires an endpoint resolver");
        }
        if (nRequestedConcurrency < kMinConcurrency || nRequestedConcurrency > kMaxConcurrency)
        {
            throw std::out_of_range("Transfer concurrency must be between 1 and 8");
        }
    }

    ~Impl()
    {
        try
        {
            Stop();
        }
        catch (...)
        {
            std::terminate();
        }
    }

    bool active_locked(const TControl &tControl) const noexcept
    {
        return tControl.m_bDiscoveryActive || tControl.m_bFinalizationActive || tControl.m_nActiveFiles != 0;
    }

    std::shared_ptr<TControl> find_locked(const TransferId tId) const
    {
        const auto tFound = m_arControls.find(tId);
        if (tFound == m_arControls.end())
        {
            throw std::out_of_range("Unknown transfer id");
        }
        return tFound->second;
    }

    void register_job_locked(const std::shared_ptr<TControl> &pControl, bool bStartThreads)
    {
        // 调度锁保证worker看不到半提交任务。所有可能抛异常的登记/通知/建线程完成后，
        // 才推进修订号；任何失败都按反序撤回，既不遗留幽灵任务，也不影响已有任务。
        if (m_nJobRevision > (std::numeric_limits<std::uint64_t>::max)() - 2)
        {
            throw std::overflow_error("Transfer revision space is exhausted");
        }
        const auto tId = pControl->m_tJob.id;
        const auto [item, inserted] = m_arControls.emplace(tId, pControl);
        if (!inserted)
        {
            throw std::invalid_argument("Duplicate transfer id");
        }
        bool ordered{}, changed_record{}, notified{};
        try
        {
            m_arJobOrder.push_back(tId);
            ordered = true;
            m_arJobChanges.emplace_back(m_nJobRevision + 2, tId);
            changed_record = true;
            if (m_pObserver)
            {
                m_arNotifications.push_back(pControl->m_tJob);
                notified = true;
            }
            if (bStartThreads)
            {
                ensure_threads_locked();
            }
        }
        catch (...)
        {
            if (notified)
            {
                m_arNotifications.pop_back();
            }
            if (changed_record)
            {
                m_arJobChanges.pop_back();
            }
            if (ordered)
            {
                m_arJobOrder.pop_back();
            }
            m_arControls.erase(item);
            throw;
        }
        m_nJobStructureRevision = m_nJobRevision + 1;
        m_nJobRevision += 2;
        while (m_arJobChanges.size() > nKMaximumDetailChanges)
        {
            m_arJobChanges.pop_front();
        }
    }

    void ensure_threads_locked()
    {
        if (m_bStopping)
        {
            return;
        }
        const auto tReap = [](auto &tSlots)
        {
            std::erase_if(tSlots,
                          [](const auto &tSlot)
                          {
                              if (!tSlot->m_bFinished ||
                                  WaitForSingleObject(tSlot->m_tThread.native_handle(), 0) != WAIT_OBJECT_0)
                              {
                                  return false;
                              }
                              tSlot->m_tThread.join();
                              return true;
                          });
        };
        tReap(m_arDiscoveryWorkers);
        tReap(m_tWorkers);
        const auto tStart = [this](auto &tSlots, bool bDiscovery)
        {
#ifdef SLINK_TRANSFER_TESTS
            if (m_nRejectedThreadStarts != 0)
            {
                --m_nRejectedThreadStarts;
                throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
            }
#endif
            auto tSlot = std::make_unique<ThreadSlot>();
            auto *pRaw = tSlot.get();
            tSlots.push_back(std::move(tSlot));
            try
            {
                pRaw->m_tThread = std::thread(
                    [this, pRaw, bDiscovery]
                    {
                        if (bDiscovery)
                        {
                            DiscoveryLoop(*pRaw);
                        }
                        else
                        {
                            WorkerLoop(*pRaw);
                        }
                    });
            }
            catch (...)
            {
                tSlots.pop_back();
                throw;
            }
            ++(bDiscovery ? m_nLiveDiscoveryWorkers : m_nLiveFileWorkers);
        };
        // 两个发现槽允许另一台服务器/本地目录前进，同一服务器仍只扫描一个父任务。
        std::size_t discovery_demand{},
            file_demand =
                busy_file_workers + static_cast<std::size_t>(!metadata_cleanup.empty() || !temporary_cleanup.empty());
        for (const auto &[id, control] : m_arControls)
        {
            if (TerminalState(control->m_tJob.state) || control->m_bPauseRequested || control->m_bCancelRequested ||
                !control->m_sFatalError.empty())
            {
                continue;
            }
            if (!control->m_bDiscoveryComplete)
            {
                ++discovery_demand;
            }
            file_demand += control->m_arReadyFiles.size();
            if (control->m_bDiscoveryComplete && !control->m_bFinalizationComplete && !control->m_bFinalizationActive &&
                control->m_nActiveFiles == 0 && control->m_arReadyFiles.empty())
            {
                ++file_demand;
            }
        }
        while (m_nLiveDiscoveryWorkers < (std::min)(std::size_t(2), discovery_demand) &&
               m_arDiscoveryWorkers.size() < 4)
        {
            tStart(m_arDiscoveryWorkers, true);
        }
        while (m_nLiveFileWorkers < (std::min)(m_nConcurrencyLimit, file_demand) &&
               m_tWorkers.size() < kMaxConcurrency * 2)
        {
            tStart(m_tWorkers, false);
        }
    }

    void queue_notification_locked(const TransferJob &tSnapshot)
    {
        m_arJobChanges.emplace_back(++m_nJobRevision, tSnapshot.id);
        while (m_arJobChanges.size() > nKMaximumDetailChanges)
        {
            m_arJobChanges.pop_front();
        }
        if (m_pObserver)
        {
            m_arNotifications.push_back(tSnapshot);
        }
    }

    void DispatchNotifications() noexcept
    {
        {
            std::scoped_lock tLock(mutex);
            if (m_bDispatchingNotifications || m_arNotifications.empty())
            {
                return;
            }
            m_bDispatchingNotifications = true;
        }
        for (;;)
        {
            TransferJob tSnapshot;
            std::shared_ptr<const TransferObserver> pCallback;
            {
                std::scoped_lock tLock(mutex);
                if (m_arNotifications.empty())
                {
                    m_bDispatchingNotifications = false;
                    return;
                }
                tSnapshot = std::move(m_arNotifications.front());
                m_arNotifications.pop_front();
                pCallback = m_pObserver;
            }
            if (!pCallback)
            {
                continue;
            }
            try
            {
                (*pCallback)(std::move(tSnapshot));
            }
            catch (...)
            {
            }
        }
    }

    bool set_state_locked(const std::shared_ptr<TControl> &pControl, const TransferState tState)
    {
        if (pControl->m_tJob.state == tState)
        {
            return false;
        }
        pControl->m_tJob.state = tState;
        queue_notification_locked(pControl->m_tJob);
        return true;
    }

    void mark_detail_changed_locked(const std::shared_ptr<TControl> &pControl, const std::size_t nIndex)
    {
        if (pControl->m_nDetailRevision == (std::numeric_limits<std::uint64_t>::max)())
        {
            pControl->m_nDetailRevision = 0;
            pControl->m_arDetailChanges.clear();
            pControl->m_nOldestIncrementalRevision = 0;
            pControl->m_nDetailResetRevision = 1;
        }
        ++pControl->m_nDetailRevision;
        if (!pControl->m_arDetailChanges.empty() && pControl->m_arDetailChanges.back().m_nIndex == nIndex)
        {
            pControl->m_arDetailChanges.back().m_nRevision = pControl->m_nDetailRevision;
        }
        else
        {
            pControl->m_arDetailChanges.push_back({pControl->m_nDetailRevision, nIndex});
        }
        while (pControl->m_arDetailChanges.size() > nKMaximumDetailChanges)
        {
            pControl->m_nOldestIncrementalRevision = pControl->m_arDetailChanges.front().m_nRevision;
            pControl->m_arDetailChanges.pop_front();
        }
    }

    void reset_details_locked(const std::shared_ptr<TControl> &pControl)
    {
        pControl->m_arReadyFiles.clear();
        pControl->m_arDiscoveryStack.clear();
        pControl->m_bDiscoveryInitialized = false;
        pControl->m_arDirectories.clear();
        pControl->m_arCopiedFiles.clear();
        pControl->m_nPermissionsDone = pControl->m_nVerifiedFiles = pControl->m_nRemovedFiles =
            pControl->m_nRemovedDirectories = 0;
        pControl->m_arDetails.clear();
        pControl->m_arDetailChanges.clear();
        pControl->m_bDiscoveryStarted = false;
        pControl->m_bDiscoveryActive = false;
        pControl->m_bDiscoveryComplete = false;
        pControl->m_bFinalizationActive = false;
        pControl->m_bFinalizationComplete = false;
        pControl->m_bRootSkipped = false;
        pControl->m_nActiveFiles = 0;
        pControl->m_sFatalError.clear();
        pControl->m_arEndpointAcquisitions.clear();
        pControl->m_tJob.source_is_directory = false;
        pControl->m_tJob.item_count = 0;
        pControl->m_tJob.file_count = 0;
        pControl->m_tJob.completed_file_count = 0;
        pControl->m_tJob.discovery_complete = false;
        if (pControl->m_nDetailRevision == (std::numeric_limits<std::uint64_t>::max)())
        {
            pControl->m_nDetailRevision = 0;
        }
        ++pControl->m_nDetailRevision;
        pControl->m_nDetailResetRevision = pControl->m_nDetailRevision;
        pControl->m_nOldestIncrementalRevision = 0;
    }

    std::size_t append_detail(const std::shared_ptr<TControl> &pControl,
                              const FileUri &tSource,
                              const FileUri &tTarget,
                              const TransferItemId tParentId,
                              const bool bDirectory)
    {
        std::scoped_lock tLock(mutex);
        ++pControl->m_tJob.item_count;
        if (!bDirectory)
        {
            ++pControl->m_tJob.file_count;
        }
        if (pControl->m_arDetails.size() >= nKMaximumRetainedDetails && tParentId != 0)
        {
            return nKNoDetail;
        }
        TransferItemProgress tItem;
        tItem.id = static_cast<TransferItemId>(pControl->m_arDetails.size()) + 1;
        tItem.parent_id = tParentId;
        tItem.source = tSource;
        tItem.target = tTarget;
        tItem.directory = bDirectory;
        pControl->m_arDetails.push_back(std::move(tItem));
        const std::size_t nIndex = pControl->m_arDetails.size() - 1;
        if (tParentId == 0)
        {
            pControl->m_tJob.source_is_directory = bDirectory;
        }
        mark_detail_changed_locked(pControl, nIndex);
        return nIndex;
    }

    void set_detail_state_locked(const std::shared_ptr<TControl> &pControl,
                                 const std::size_t nIndex,
                                 const TransferState tState,
                                 std::string sError = {})
    {
        if (nIndex == nKNoDetail)
        {
            if (tState == TransferState::Completed)
            {
                ++pControl->m_tJob.completed_file_count;
            }
            return;
        }
        if (nIndex >= pControl->m_arDetails.size())
        {
            return;
        }
        auto &tItem = pControl->m_arDetails[nIndex];
        if (!tItem.directory && tItem.state == TransferState::Completed && tState != TransferState::Completed &&
            pControl->m_tJob.completed_file_count != 0)
        {
            --pControl->m_tJob.completed_file_count;
        }
        else if (!tItem.directory && tItem.state != TransferState::Completed && tState == TransferState::Completed)
        {
            ++pControl->m_tJob.completed_file_count;
        }
        tItem.state = tState;
        tItem.error = std::move(sError);
        mark_detail_changed_locked(pControl, nIndex);
    }

    void SetDetailState(const std::shared_ptr<TControl> &pControl,
                        const std::size_t nIndex,
                        const TransferState tState,
                        std::string sError = {})
    {
        std::scoped_lock tLock(mutex);
        set_detail_state_locked(pControl, nIndex, tState, std::move(sError));
    }

    void SetDetailTarget(const std::shared_ptr<TControl> &pControl, const std::size_t nIndex, const FileUri &tTarget)
    {
        std::scoped_lock tLock(mutex);
        if (nIndex == nKNoDetail || nIndex >= pControl->m_arDetails.size())
        {
            return;
        }
        pControl->m_arDetails[nIndex].target = tTarget;
        mark_detail_changed_locked(pControl, nIndex);
    }

    void AddTotal(const std::shared_ptr<TControl> &pControl, const std::size_t nDetail, const std::uint64_t nBytes)
    {
        bool bNotify{};
        {
            std::scoped_lock tLock(mutex);
            if (nBytes > (std::numeric_limits<std::uint64_t>::max)() - pControl->m_tJob.bytes_total)
            {
                throw std::overflow_error("Transfer size counter overflow");
            }
            pControl->m_tJob.bytes_total += nBytes;
            std::size_t nCurrent = nDetail;
            while (nCurrent != nKNoDetail && nCurrent < pControl->m_arDetails.size())
            {
                auto &tItem = pControl->m_arDetails[nCurrent];
                if (nBytes > (std::numeric_limits<std::uint64_t>::max)() - tItem.bytes_total)
                {
                    throw std::overflow_error("Transfer item size counter overflow");
                }
                tItem.bytes_total += nBytes;
                mark_detail_changed_locked(pControl, nCurrent);
                if (tItem.parent_id == 0)
                {
                    break;
                }
                nCurrent = static_cast<std::size_t>(tItem.parent_id - 1);
                if (nCurrent >= pControl->m_arDetails.size())
                {
                    break;
                }
            }
            const auto tNow = std::chrono::steady_clock::now();
            if (pControl->m_tLastDiscoveryNotification == std::chrono::steady_clock::time_point{} ||
                tNow - pControl->m_tLastDiscoveryNotification >= kProgressNotificationInterval)
            {
                pControl->m_tLastDiscoveryNotification = tNow;
                queue_notification_locked(pControl->m_tJob);
                bNotify = true;
            }
        }
        if (bNotify)
        {
            changed.notify_all();
            DispatchNotifications();
        }
    }

    void AddProgress(const std::shared_ptr<TControl> &pControl, const std::uint64_t nBytes, const std::size_t nDetail)
    {
        bool bNotify{};
#ifdef SLINK_ENABLE_PERF_TRACE
        std::uint64_t progress_lock_wait_us{};
#endif
        {
#ifdef SLINK_ENABLE_PERF_TRACE
            const auto lock_wait_started = std::chrono::steady_clock::now();
#endif
            std::scoped_lock tLock(mutex);
#ifdef SLINK_ENABLE_PERF_TRACE
            progress_lock_wait_us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                                   std::chrono::steady_clock::now() - lock_wait_started)
                                                                   .count());
#endif
            if (nBytes > (std::numeric_limits<std::uint64_t>::max)() - pControl->m_tJob.bytes_transferred)
            {
                throw std::overflow_error("Transfer progress counter overflow");
            }
            pControl->m_tJob.bytes_transferred += nBytes;
            std::size_t nCurrent = nDetail;
            while (nCurrent != nKNoDetail && nCurrent < pControl->m_arDetails.size())
            {
                auto &tItem = pControl->m_arDetails[nCurrent];
                if (nBytes > (std::numeric_limits<std::uint64_t>::max)() - tItem.bytes_transferred)
                {
                    throw std::overflow_error("Transfer item progress counter overflow");
                }
                tItem.bytes_transferred += nBytes;
                mark_detail_changed_locked(pControl, nCurrent);
                if (tItem.parent_id == 0)
                {
                    break;
                }
                nCurrent = static_cast<std::size_t>(tItem.parent_id - 1);
                if (nCurrent >= pControl->m_arDetails.size())
                {
                    break;
                }
            }
            const auto tNow = std::chrono::steady_clock::now();
            if (pControl->m_tLastProgressNotification == std::chrono::steady_clock::time_point{} ||
                tNow - pControl->m_tLastProgressNotification >= kProgressNotificationInterval)
            {
                pControl->m_tLastProgressNotification = tNow;
                queue_notification_locked(pControl->m_tJob);
                bNotify = true;
            }
        }
#ifdef SLINK_ENABLE_PERF_TRACE
        core::RecordPerfSample("transfer_progress_lock_wait", progress_lock_wait_us);
#endif
        if (bNotify)
        {
            DispatchNotifications();
        }
    }

    struct TCancelled
    {
    };
    struct TPaused
    {
    };
    struct TStopped
    {
    };
    struct TAborted
    {
    };
    struct TDiscoveryYield
    {
    };

    void checkpoint(const std::shared_ptr<TControl> &pControl, const std::optional<std::size_t> nDetail = std::nullopt)
    {
        std::unique_lock tLock(mutex);
        if (pControl->m_bCancelRequested)
        {
            throw TCancelled{};
        }
        if (m_bStopping)
        {
            throw TStopped{};
        }
        if (!pControl->m_sFatalError.empty())
        {
            throw TAborted{};
        }
        if (pControl->m_bPauseRequested)
        {
            (void)set_state_locked(pControl, TransferState::Paused);
            if (nDetail && *nDetail != nKNoDetail && *nDetail < pControl->m_arDetails.size())
            {
                set_detail_state_locked(pControl, *nDetail, TransferState::Paused);
            }
            changed.notify_all();
            tLock.unlock();
            DispatchNotifications();
            throw TPaused{};
        }
        if (pControl->m_bCancelRequested)
        {
            throw TCancelled{};
        }
        if (m_bStopping)
        {
            throw TStopped{};
        }
        if (!pControl->m_sFatalError.empty())
        {
            throw TAborted{};
        }
        (void)set_state_locked(pControl, TransferState::Running);
        if (nDetail && *nDetail != nKNoDetail && *nDetail < pControl->m_arDetails.size() &&
            pControl->m_arDetails[*nDetail].state == TransferState::Paused)
        {
            set_detail_state_locked(pControl, *nDetail, TransferState::Running);
        }
        tLock.unlock();
        DispatchNotifications();
    }

    std::shared_ptr<IFileEndpoint> resolve_endpoint(const std::shared_ptr<TControl> &pControl, const FileUri &tUri)
    {
        checkpoint(pControl);
        auto tAcquisition = std::make_shared<std::atomic_bool>(false);
        {
            std::scoped_lock tLock(mutex);
            std::erase_if(pControl->m_arEndpointAcquisitions,
                          [](const auto &tToken)
                          {
                              return tToken.expired();
                          });
            pControl->m_arEndpointAcquisitions.push_back(tAcquisition);
            tAcquisition->store(pControl->m_bPauseRequested || pControl->m_bCancelRequested || m_bStopping ||
                                    !pControl->m_sFatalError.empty(),
                                std::memory_order_release);
        }
        const auto tUnregister = [&]
        {
            std::scoped_lock tLock(mutex);
            std::erase_if(pControl->m_arEndpointAcquisitions,
                          [&](const auto &tWeak)
                          {
                              const auto tToken = tWeak.lock();
                              return !tToken || tToken == tAcquisition;
                          });
        };
        std::shared_ptr<IFileEndpoint> pEndpoint;
        try
        {
            // 获取租约与已打开写流使用不同 token：暂停可以退出连接池等待，但不会
            // 把已经确认的写入截断为“取消失败”。租约返回后立即撤销 token 的登记。
            pEndpoint = m_tResolver(tUri, tAcquisition);
        }
        catch (...)
        {
            tUnregister();
            checkpoint(pControl);
            if (tAcquisition->load(std::memory_order_acquire))
            {
                throw TPaused{}; // 快速暂停后又恢复，旧取消 token 也不能继续使用。
            }
            throw;
        }
        tUnregister();
        checkpoint(pControl);
        if (tAcquisition->load(std::memory_order_acquire))
        {
            throw TPaused{};
        }
        if (!pEndpoint || !pEndpoint->accepts(tUri) || !pEndpoint->available())
        {
            throw std::runtime_error(tUri.is_local() ? "Local endpoint is unavailable"
                                                     : "Remote endpoint is unavailable");
        }
        return pEndpoint;
    }

    static void cancel_acquisitions_locked(const std::shared_ptr<TControl> &pControl) noexcept
    {
        for (const auto &tWeak : pControl->m_arEndpointAcquisitions)
        {
            if (const auto tToken = tWeak.lock())
            {
                tToken->store(true, std::memory_order_release);
            }
        }
    }

    static void RestorePermissionsBestEffort(IFileEndpoint &tEndpoint,
                                             const FileUri &tTarget,
                                             const std::uint32_t nPermissions) noexcept
    {
        const auto tPortablePermissions = nPermissions & 07777U;
        if (tPortablePermissions == 0)
        {
            return;
        }
        try
        {
            tEndpoint.set_permissions(tTarget, tPortablePermissions);
        }
        catch (...)
        {
        }
    }

    void WaitForCapacity(const std::shared_ptr<TControl> &pControl)
    {
        // 每个父任务最多提前生产kMaximumReadyItems个文件工作项；背压时让出发现槽，
        // 保留帧/偏移，下次继续，不能卡住其他父任务或重复记账。
        std::unique_lock tLock(mutex);
        if (pControl->m_bCancelRequested)
        {
            throw TCancelled{};
        }
        if (m_bStopping)
        {
            throw TStopped{};
        }
        if (!pControl->m_sFatalError.empty())
        {
            throw TAborted{};
        }
        if (pControl->m_bPauseRequested)
        {
            throw TPaused{};
        }
        if (pControl->m_arReadyFiles.size() >= nKMaximumReadyItems)
        {
            throw TDiscoveryYield{}; // 不把唯一扫描槽卡在某个父任务的背压上。
        }
    }

    void EnqueueFile(const std::shared_ptr<TControl> &pControl, TFileWork tWork)
    {
        {
            std::scoped_lock tLock(mutex);
            pControl->m_arReadyFiles.push_back(std::move(tWork));
            // 长时间list返回时，先前等待的文件worker可能已空闲退出，按需重新唤起。
            if (m_nLiveFileWorkers < m_nConcurrencyLimit)
            {
                ensure_threads_locked();
            }
        }
        changed.notify_all();
    }

    void PrepareDirectory(const std::shared_ptr<TControl> &pControl, TDirectoryFrame &tFrame)
    {
        checkpoint(pControl);
        const auto &tSource = tFrame.m_tSource;
        auto &tTarget = tFrame.m_tTarget;
        if (!tFrame.m_bLoaded)
        {
            {
                auto tSourceEndpoint = resolve_endpoint(pControl, tSource);
                if (tFrame.m_tMetadata.kind != FileKind::Directory)
                {
                    throw std::runtime_error("Expected a source directory");
                }
                tFrame.m_arEntries = tSourceEndpoint->list(tSource);
                for (const auto &tEntry : tFrame.m_arEntries)
                {
                    ValidateFileName(tEntry.name, tTarget.is_local());
                    if (tEntry.uri != tSource.joined(tEntry.name))
                    {
                        throw std::runtime_error("Directory entry escaped its source directory");
                    }
                }
            }
            tFrame.m_nDetail = append_detail(pControl, tSource, tTarget, tFrame.m_tParentId, true);
            SetDetailState(pControl, tFrame.m_nDetail, TransferState::Running);
            tFrame.m_bLoaded = true;
        }
        const auto tDetail = tFrame.m_nDetail;

        // 必须先取得源目录快照再创建目标目录。如果目标位于源目录内部，反过来的顺序
        // 会让新建目标被下一次枚举看见，最终形成无限递归复制。
        {
            auto tTargetEndpoint = resolve_endpoint(pControl, tTarget);
            if (!tFrame.m_bRoot)
            {
                const auto tBoundary = tTargetEndpoint->canonical(pControl->m_tJob.effective_target);
                const auto tResolved = tTargetEndpoint->canonical(tTarget);
                if (!target_is_descendant(tBoundary, tResolved))
                {
                    throw std::runtime_error("Target directory escaped its transfer root");
                }
            }
            if (tFrame.m_bRoot && pControl->m_tJob.spec.conflict == ConflictPolicy::AutoRename)
            {
                if (!tTargetEndpoint->exists(tTarget.parent()))
                {
                    tTargetEndpoint->mkdir(tTarget.parent(), true);
                }
                for (;;)
                {
                    checkpoint(pControl);
                    if (tTargetEndpoint->exists(tTarget))
                    {
                        tTarget = auto_rename(*tTargetEndpoint, pControl->m_tJob.spec.target);
                    }
                    try
                    {
                        tTargetEndpoint->mkdir(tTarget, false);
                        break;
                    }
                    catch (...)
                    {
                        if (!tTargetEndpoint->exists(tTarget))
                        {
                            throw;
                        }
                        tTarget = auto_rename(*tTargetEndpoint, pControl->m_tJob.spec.target);
                    }
                }
                SetDetailTarget(pControl, tDetail, tTarget);
                std::scoped_lock tLock(mutex);
                pControl->m_tJob.effective_target = tTarget;
            }
            else if (tTargetEndpoint->exists(tTarget))
            {
                if (tFrame.m_bRoot && pControl->m_tJob.spec.conflict == ConflictPolicy::Skip)
                {
                    std::scoped_lock tLock(mutex);
                    pControl->m_tJob.skipped = true;
                    pControl->m_bRootSkipped = true;
                    pControl->m_tJob.effective_target = tTarget;
                    set_detail_state_locked(pControl, tDetail, TransferState::Completed);
                    tFrame.m_bPrepared = true;
                    tFrame.m_arEntries.clear();
                    return;
                }
                if (tTargetEndpoint->stat(tTarget).kind != FileKind::Directory)
                {
                    if (pControl->m_tJob.spec.conflict != ConflictPolicy::Overwrite)
                    {
                        throw std::runtime_error("Directory target conflicts with a file");
                    }
                    tTargetEndpoint->remove(tTarget, false);
                    tTargetEndpoint->mkdir(tTarget, true);
                }
            }
            else
            {
                tTargetEndpoint->mkdir(tTarget, true);
            }
        }

        {
            std::scoped_lock tLock(mutex);
            // 目录权限恢复属于正确性数据，不能和仅供 UI 展示的详情树一起截断。
            pControl->m_arDirectories.push_back({tSource, tTarget, tFrame.m_tMetadata.permissions, tDetail});
        }
        tFrame.m_bPrepared = true;
    }

    void ScanDirectories(const std::shared_ptr<TControl> &pControl)
    {
        // 显式 DFS 帧保存在父任务中：深树不占 C++ 调用栈，暂停也不占唯一扫描线程。
        std::size_t nConsumed{};
        while (!pControl->m_arDiscoveryStack.empty())
        {
            if (nConsumed++ == nKDiscoveryQuantum)
            {
                throw TDiscoveryYield{};
            }
            checkpoint(pControl);
            auto &tFrame = pControl->m_arDiscoveryStack.back();
            if (!tFrame.m_bPrepared)
            {
                PrepareDirectory(pControl, tFrame);
            }
            if (tFrame.m_nNextEntry == tFrame.m_arEntries.size())
            {
                pControl->m_arDiscoveryStack.pop_back();
                continue;
            }
            auto &tEntry = tFrame.m_arEntries[tFrame.m_nNextEntry];
            const FileUri tChildTarget = tFrame.m_tTarget.joined(tEntry.name);
            const TransferItemId tChildParentId =
                tFrame.m_nDetail == nKNoDetail ? tFrame.m_tParentId : static_cast<TransferItemId>(tFrame.m_nDetail) + 1;
            if (tEntry.stat.kind == FileKind::Directory)
            {
                TDirectoryFrame tChild;
                tChild.m_tSource = tEntry.uri;
                tChild.m_tTarget = tChildTarget;
                tChild.m_tMetadata = tEntry.stat;
                tChild.m_tParentId = tChildParentId;
                tEntry = {}; // 消费过的URI/名称立即归还，不一直保留到整个目录传完。
                ++tFrame.m_nNextEntry;
                if (tFrame.m_nNextEntry == tFrame.m_arEntries.size())
                {
                    std::vector<DirectoryEntry>{}.swap(tFrame.m_arEntries);
                    tFrame.m_nNextEntry = 0;
                }
                pControl->m_arDiscoveryStack.push_back(std::move(tChild));
                continue;
            }
            if (tEntry.stat.kind == FileKind::Symlink)
            {
                // 链接目标可能位于源树之外、形成环，或者在另一端没有等价语义。
                // 传输任务只复制真实目录和普通文件；移动任务同时标记 skipped，
                // 使收尾阶段保留源树，避免把未复制的链接随源目录一起删除。
                std::scoped_lock tLock(mutex);
                pControl->m_tJob.skipped = true;
                tEntry = {};
                ++tFrame.m_nNextEntry;
                continue;
            }
            if (tEntry.stat.kind != FileKind::Regular)
            {
                throw std::runtime_error("Special files are not transferred");
            }
            // 背压/暂停检查必须在增加详情和总量之前，重入本帧时才不会重复记账。
            WaitForCapacity(pControl);
            const std::size_t nChildDetail = append_detail(pControl, tEntry.uri, tChildTarget, tChildParentId, false);
            const std::size_t nAggregateDetail =
                nChildDetail != nKNoDetail
                    ? nChildDetail
                    : (tChildParentId == 0 ? nKNoDetail : static_cast<std::size_t>(tChildParentId - 1));
            AddTotal(pControl, nAggregateDetail, tEntry.stat.size);
            EnqueueFile(pControl, {tEntry.uri, tChildTarget, tEntry.stat, nChildDetail, nAggregateDetail, false});
            tEntry = {};
            ++tFrame.m_nNextEntry;
        }
    }

    void Discover(const std::shared_ptr<TControl> &pControl)
    {
        if (pControl->m_bDiscoveryInitialized)
        {
            ScanDirectories(pControl);
            return;
        }
        ValidateTransferPaths(pControl->m_tJob.spec);
        auto tSourceEndpoint = resolve_endpoint(pControl, pControl->m_tJob.spec.source);
        if (tSourceEndpoint->accepts(pControl->m_tJob.spec.target))
        {
            auto tCanonicalSpec = pControl->m_tJob.spec;
            tCanonicalSpec.source = tSourceEndpoint->canonical(tCanonicalSpec.source);
            tCanonicalSpec.target = tSourceEndpoint->canonical(tCanonicalSpec.target);
            ValidateTransferPaths(tCanonicalSpec);
            if (tSourceEndpoint->equivalent(pControl->m_tJob.spec.source, pControl->m_tJob.spec.target))
            {
                throw std::runtime_error("Source and target refer to the same filesystem object");
            }
        }
        const FileStat tRoot = tSourceEndpoint->stat(pControl->m_tJob.spec.source);
        tSourceEndpoint.reset();
        if (tRoot.kind == FileKind::Regular)
        {
            WaitForCapacity(pControl);
            const auto tDetail =
                append_detail(pControl, pControl->m_tJob.spec.source, pControl->m_tJob.spec.target, 0, false);
            AddTotal(pControl, tDetail, tRoot.size);
            EnqueueFile(pControl,
                        {pControl->m_tJob.spec.source, pControl->m_tJob.spec.target, tRoot, tDetail, tDetail, true});
            return;
        }
        if (tRoot.kind == FileKind::Symlink)
        {
            // 用户直接提交符号链接时也按“忽略”完成，而不是把它解析为目标文件
            // 或作为不支持类型报错。
            std::scoped_lock tLock(mutex);
            pControl->m_tJob.skipped = true;
            pControl->m_bRootSkipped = true;
            return;
        }
        if (tRoot.kind != FileKind::Directory)
        {
            throw std::runtime_error("Only regular files and directories can be transferred");
        }
        TDirectoryFrame tFrame;
        tFrame.m_tSource = pControl->m_tJob.spec.source;
        tFrame.m_tTarget = pControl->m_tJob.spec.target;
        tFrame.m_tMetadata = tRoot;
        tFrame.m_bRoot = true;
        pControl->m_arDiscoveryStack.push_back(std::move(tFrame));
        pControl->m_bDiscoveryInitialized = true;
        ScanDirectories(pControl);
    }

    template <typename Checkpoint>
    auto HashFile(IFileEndpoint &tEndpoint, const FileUri &tUri, std::size_t nSize, Checkpoint tCheck)
    {
        auto tLease = m_tBuffers.Acquire(nSize);
        return Digest(tEndpoint, tUri, tLease.Span(), tCheck);
    }

    template <typename Checkpoint>
    auto HashPrefix(IFileEndpoint &tEndpoint, const FileUri &tUri, std::uint64_t length, Checkpoint tCheck)
    {
        auto tLease = m_tBuffers.Acquire(128 * 1024);
        return PrefixDigest(tEndpoint, tUri, length, tLease.Span(), tCheck);
    }

    void copy_file(const std::shared_ptr<TControl> &pControl,
                   IFileEndpoint &tSourceEndpoint,
                   IFileEndpoint &tTargetEndpoint,
                   TFileWork &tWork)
    {
        FileUri tTarget = tWork.m_bPrepared ? tWork.m_tActualTarget : tWork.m_tTarget;
        if (!tWork.m_bRoot)
        {
            const auto tBoundary = tTargetEndpoint.canonical(pControl->m_tJob.effective_target);
            if (!target_is_descendant(tBoundary, tTargetEndpoint.canonical(tTarget)))
            {
                throw std::runtime_error("Target file escaped its transfer root");
            }
        }
        if (tSourceEndpoint.accepts(tTarget) && tSourceEndpoint.equivalent(tWork.m_tSource, tTarget))
        {
            throw std::runtime_error("Source and target refer to the same file");
        }
        std::uint64_t nOffset = tWork.m_bPrepared ? tWork.position : 0;
        if (!tWork.m_bPrepared && pControl->m_tJob.spec.conflict != ConflictPolicy::Overwrite &&
            tTargetEndpoint.exists(tTarget))
        {
            switch (pControl->m_tJob.spec.conflict)
            {
            case ConflictPolicy::Skip:
            {
                AddProgress(pControl, tWork.m_tMetadata.size, tWork.m_nAggregateDetail);
                std::scoped_lock tLock(mutex);
                if (tWork.m_nDetail != nKNoDetail && tWork.m_nDetail < pControl->m_arDetails.size())
                {
                    auto &tDetail = pControl->m_arDetails[tWork.m_nDetail];
                    tDetail.skipped = true;
                    mark_detail_changed_locked(pControl, tWork.m_nDetail);
                }
                pControl->m_tJob.skipped = true;
                return;
            }
            case ConflictPolicy::AutoRename:
                tTarget = auto_rename(tTargetEndpoint, tTarget);
                SetDetailTarget(pControl, tWork.m_nDetail, tTarget);
                if (tWork.m_bRoot)
                {
                    std::scoped_lock tLock(mutex);
                    pControl->m_tJob.effective_target = tTarget;
                }
                break;
            case ConflictPolicy::Resume:
            {
                const auto tCurrent = tTargetEndpoint.stat(tTarget);
                if (tCurrent.kind != FileKind::Regular || tCurrent.size > tWork.m_tMetadata.size)
                {
                    throw std::runtime_error("Resume target is not a compatible file");
                }
                nOffset = tCurrent.size;
                if (nOffset != 0)
                {
                    const auto tCheck = [this, &pControl, tDetail = tWork.m_nDetail]
                    {
                        checkpoint(pControl, tDetail);
                    };
                    const auto tSourcePrefix = HashPrefix(tSourceEndpoint, tWork.m_tSource, nOffset, tCheck);
                    const auto tTargetPrefix = HashPrefix(tTargetEndpoint, tTarget, nOffset, tCheck);
                    const auto tSourceNow = tSourceEndpoint.stat(tWork.m_tSource);
                    const auto tTargetNow = tTargetEndpoint.stat(tTarget);
                    if (tSourceNow.kind != FileKind::Regular || tSourceNow.size != tWork.m_tMetadata.size ||
                        tSourceNow.modified != tWork.m_tMetadata.modified || tTargetNow.kind != FileKind::Regular ||
                        tTargetNow.size != nOffset || tTargetNow.modified != tCurrent.modified ||
                        tSourcePrefix != tTargetPrefix)
                    {
                        throw std::runtime_error("Resume prefix mismatch or file changed; choose overwrite to restart");
                    }
                }
                AddProgress(pControl, nOffset, tWork.m_nAggregateDetail);
                break;
            }
            case ConflictPolicy::Overwrite:
                break;
            }
        }

        if (!tWork.m_bPrepared)
        {
            tWork.m_bStaged = pControl->m_tJob.spec.conflict == ConflictPolicy::AutoRename;
            tWork.m_tActualTarget = tTarget;
            tWork.m_tWriteTarget = tWork.m_bStaged ? TemporaryTransferFile(tTarget) : tTarget;
            tWork.position = tWork.m_nInitialOffset = nOffset;
            tWork.m_bPrepared = true;
        }
        else if (tWork.m_bResumed)
        {
            // 暂停期间不持有句柄或连接租约。重新领取后必须确认源版本及已确认前缀，
            // 不能把外部改写的目标当作自己的续传数据，也不能再次累计已有字节。
            const auto tSourceNow = tSourceEndpoint.stat(tWork.m_tSource);
            if (tSourceNow.kind != FileKind::Regular || tSourceNow.size != tWork.m_tMetadata.size ||
                tSourceNow.modified != tWork.m_tMetadata.modified)
            {
                throw std::runtime_error("Paused transfer source or target changed");
            }
            if (tWork.m_bWriteStarted)
            {
                const auto tTargetNow = tTargetEndpoint.stat(tWork.m_tWriteTarget);
                if (tTargetNow.kind != FileKind::Regular || tTargetNow.size != tWork.position)
                {
                    throw std::runtime_error("Paused transfer target changed");
                }
            }
            const auto tCheck = [this, &pControl, tDetail = tWork.m_nDetail]
            {
                checkpoint(pControl, tDetail);
            };
            if (tWork.position != 0 && HashPrefix(tSourceEndpoint, tWork.m_tSource, tWork.position, tCheck) !=
                                           HashPrefix(tTargetEndpoint, tWork.m_tWriteTarget, tWork.position, tCheck))
            {
                throw std::runtime_error("Paused transfer prefix changed");
            }
        }
        const bool bStaged = tWork.m_bStaged;
        const FileUri &tWriteTarget = tWork.m_tWriteTarget;
        struct TTemporaryGuard
        {
            IFileEndpoint &m_tEndpoint;
            FileUri m_tUri;
            bool m_bActive;
            ~TTemporaryGuard()
            {
                if (m_bActive)
                {
                    try
                    {
                        m_tEndpoint.remove(m_tUri, false);
                    }
                    catch (...)
                    {
                    }
                }
            }
        } tTemporary{tTargetEndpoint, tWriteTarget, bStaged};
        try
        {
            checkpoint(pControl, tWork.m_nDetail);
            const auto tTaskBufferSize = m_nConfiguredBufferSize == kAdaptiveBufferBytes
                                             ? TransferManager::adaptive_buffer_size(tWork.m_tMetadata.size)
                                             : m_nConfiguredBufferSize;
            if (!tWork.m_bCopyComplete)
            {
                // 两端租约已取得才借缓冲；结束/异常先归还缓冲，再由调用者释放连接。
                auto tLease = m_tBuffers.Acquire(tTaskBufferSize);
                auto tBuffer = tLease.Span();
                auto tInput = tSourceEndpoint.open_read(tWork.m_tSource, nOffset);
                auto tOutput = tTargetEndpoint.open_write(tWriteTarget, nOffset, nOffset == 0);
                tWork.m_bWriteStarted = true;
                tOutput->set_cancellation_flag(pControl->m_pCancellationFlag);
                try
                {
                    for (;;)
                    {
                        checkpoint(pControl, tWork.m_nDetail);
                        const auto tCount = tInput->read(tBuffer);
                        if (tCount == 0)
                        {
                            break;
                        }
                        if (tCount > tBuffer.size())
                        {
                            throw std::runtime_error("Source endpoint returned an invalid read length");
                        }
                        tOutput->write(std::span<const std::byte>(tBuffer.data(), tCount));
                        tWork.position += tCount;
                        AddProgress(pControl, tCount, tWork.m_nAggregateDetail);
                    }
                }
                catch (const TPaused &)
                {
                    // 先确认所有已计数写入成功刷出，再让栈展开关闭流、归还端点租约。
                    tOutput->flush();
                    throw;
                }
                tOutput->flush();
                tWork.m_bCopyComplete = true;
            }

            checkpoint(pControl, tWork.m_nDetail);
            const auto tTargetStat = tTargetEndpoint.stat(tWriteTarget);
            if (tTargetStat.kind != FileKind::Regular || tTargetStat.size != tWork.m_tMetadata.size)
            {
                throw std::runtime_error("Target size verification failed");
            }
            // 已有前缀可能在预检后被外部改写；续传必须做完整校验，不能以大小相同报成功。
            if ((pControl->m_tJob.spec.verify_sha256 || tWork.m_nInitialOffset != 0 || tWork.m_bResumed) &&
                HashFile(tSourceEndpoint,
                         tWork.m_tSource,
                         tTaskBufferSize,
                         [this, &pControl, tDetail = tWork.m_nDetail]
                         {
                             checkpoint(pControl, tDetail);
                         }) != HashFile(tTargetEndpoint,
                                        tWriteTarget,
                                        tTaskBufferSize,
                                        [this, &pControl, tDetail = tWork.m_nDetail]
                                        {
                                            checkpoint(pControl, tDetail);
                                        }))
            {
                throw std::runtime_error("SHA-256 verification failed");
            }
            checkpoint(pControl, tWork.m_nDetail);
            RestorePermissionsBestEffort(tTargetEndpoint, tWriteTarget, tWork.m_tMetadata.permissions);
            if (bStaged)
            {
                for (;;)
                {
                    checkpoint(pControl, tWork.m_nDetail);
                    try
                    {
                        tTargetEndpoint.rename(tWriteTarget, tTarget, false);
                        tTemporary.m_bActive = false;
                        break;
                    }
                    catch (...)
                    {
                        if (!tTargetEndpoint.exists(tTarget))
                        {
                            throw;
                        }
                        tTarget = auto_rename(tTargetEndpoint, tWork.m_tTarget);
                    }
                }
                SetDetailTarget(pControl, tWork.m_nDetail, tTarget);
                if (tWork.m_bRoot)
                {
                    std::scoped_lock tLock(mutex);
                    pControl->m_tJob.effective_target = tTarget;
                }
            }
            if (pControl->m_tJob.spec.move)
            {
                std::scoped_lock tLock(mutex);
                pControl->m_arCopiedFiles.push_back({tWork.m_tSource, tTarget, tWork.m_tMetadata});
            }
        }
        catch (const TPaused &)
        {
            tTemporary.m_bActive = false; // 暂停保留专属临时路径；取消/退出另行最佳努力清理。
            throw;
        }
    }

    void finalize(const std::shared_ptr<TControl> &pControl)
    {
        if (!pControl->m_arDirectories.empty())
        {
            auto tTargetEndpoint = resolve_endpoint(pControl, pControl->m_tJob.effective_target);
            while (pControl->m_nPermissionsDone < pControl->m_arDirectories.size())
            {
                const auto &tDirectory =
                    pControl->m_arDirectories[pControl->m_arDirectories.size() - 1 - pControl->m_nPermissionsDone];
                checkpoint(pControl, tDirectory.m_nDetail);
                RestorePermissionsBestEffort(*tTargetEndpoint, tDirectory.m_tTarget, tDirectory.m_nPermissions);
                SetDetailState(pControl, tDirectory.m_nDetail, TransferState::Completed);
                ++pControl->m_nPermissionsDone;
            }
        }
        if (pControl->m_tJob.spec.move && !pControl->m_tJob.skipped)
        {
            // 先验证全部源文件仍是复制时的版本，再逐文件删除。绝不能递归删除
            // 整棵源树：扫描后新增的文件不在任务清单中，必须原样保留。
            while (pControl->m_nVerifiedFiles < pControl->m_arCopiedFiles.size())
            {
                const auto &tCopied = pControl->m_arCopiedFiles[pControl->m_nVerifiedFiles];
                checkpoint(pControl);
                std::array<std::uint8_t, 32> arTargetHash;
                {
                    auto tEndpoint = resolve_endpoint(pControl, tCopied.m_tTarget);
                    arTargetHash = HashFile(*tEndpoint,
                                            tCopied.m_tTarget,
                                            kMinBufferBytes,
                                            [this, &pControl]
                                            {
                                                checkpoint(pControl);
                                            });
                }
                auto tEndpoint = resolve_endpoint(pControl, tCopied.m_tSource);
                const auto tBefore = tEndpoint->stat(tCopied.m_tSource);
                const auto tSourceHash = HashFile(*tEndpoint,
                                                  tCopied.m_tSource,
                                                  kMinBufferBytes,
                                                  [this, &pControl]
                                                  {
                                                      checkpoint(pControl);
                                                  });
                const auto tAfter = tEndpoint->stat(tCopied.m_tSource);
                if (tBefore.kind != FileKind::Regular || tBefore.size != tCopied.m_tMetadata.size ||
                    tBefore.modified != tCopied.m_tMetadata.modified || tBefore.size != tAfter.size ||
                    tBefore.modified != tAfter.modified || tSourceHash != arTargetHash)
                {
                    throw std::runtime_error("Source changed during move; source files were preserved");
                }
                ++pControl->m_nVerifiedFiles;
            }
            while (pControl->m_nRemovedFiles < pControl->m_arCopiedFiles.size())
            {
                const auto &tCopied = pControl->m_arCopiedFiles[pControl->m_nRemovedFiles];
                checkpoint(pControl);
                auto tEndpoint = resolve_endpoint(pControl, tCopied.m_tSource);
                const auto tCurrent = tEndpoint->stat(tCopied.m_tSource);
                if (tCurrent.kind != FileKind::Regular || tCurrent.size != tCopied.m_tMetadata.size ||
                    tCurrent.modified != tCopied.m_tMetadata.modified)
                {
                    throw std::runtime_error("Source changed before removal; remaining source files were preserved");
                }
                tEndpoint->remove(tCopied.m_tSource, false);
                ++pControl->m_nRemovedFiles;
            }
            while (pControl->m_nRemovedDirectories < pControl->m_arDirectories.size())
            {
                const auto &tDirectory =
                    pControl->m_arDirectories[pControl->m_arDirectories.size() - 1 - pControl->m_nRemovedDirectories];
                checkpoint(pControl);
                auto tEndpoint = resolve_endpoint(pControl, tDirectory.m_tSource);
                if (!tEndpoint->list(tDirectory.m_tSource).empty())
                {
                    throw std::runtime_error("Source directory gained new entries; remaining content was preserved");
                }
                tEndpoint->remove(tDirectory.m_tSource, false);
                ++pControl->m_nRemovedDirectories;
            }
        }
    }

    void fail_job_locked(const std::shared_ptr<TControl> &pControl, std::string sError)
    {
        if (pControl->m_sFatalError.empty())
        {
            pControl->m_sFatalError = std::move(sError);
            pControl->m_tJob.error = pControl->m_sFatalError;
            pControl->m_pCancellationFlag->store(true, std::memory_order_release);
            cancel_acquisitions_locked(pControl);
            for (const auto &tWork : pControl->m_arReadyFiles)
            {
                queue_temporary_cleanup_locked(tWork);
                set_detail_state_locked(pControl, tWork.m_nDetail, TransferState::Failed, pControl->m_sFatalError);
            }
            pControl->m_arReadyFiles.clear();
        }
    }

    void finish_if_possible_locked(const std::shared_ptr<TControl> &pControl)
    {
        if (active_locked(*pControl))
        {
            return;
        }
        if (pControl->m_bCancelRequested)
        {
            for (std::size_t nIndex = 0; nIndex < pControl->m_arDetails.size(); ++nIndex)
            {
                if (!TerminalState(pControl->m_arDetails[nIndex].state))
                {
                    set_detail_state_locked(pControl, nIndex, TransferState::Cancelled);
                }
            }
            (void)set_state_locked(pControl, TransferState::Cancelled);
            retire_execution_metadata_locked(pControl);
            return;
        }
        if (m_bStopping)
        {
            (void)set_state_locked(pControl, TransferState::Paused);
            return;
        }
        if (!pControl->m_sFatalError.empty())
        {
            (void)set_state_locked(pControl, TransferState::Failed);
            retire_execution_metadata_locked(pControl);
            return;
        }
        if (pControl->m_bPauseRequested)
        {
            (void)set_state_locked(pControl, TransferState::Paused);
            return;
        }
        if (pControl->m_bDiscoveryComplete && pControl->m_bFinalizationComplete)
        {
            pControl->m_tJob.buffer_bytes = m_nConfiguredBufferSize == kAdaptiveBufferBytes
                                                ? TransferManager::adaptive_buffer_size(pControl->m_tJob.bytes_total)
                                                : m_nConfiguredBufferSize;
            (void)set_state_locked(pControl, TransferState::Completed);
            retire_execution_metadata_locked(pControl);
        }
    }

    void retire_execution_metadata_locked(const std::shared_ptr<TControl> &pControl)
    {
        if (pControl->m_arDiscoveryStack.empty() && pControl->m_arDirectories.empty() &&
            pControl->m_arCopiedFiles.empty())
        {
            return;
        }
        try
        {
            auto &tRetired = metadata_cleanup.emplace_back();
            tRetired.m_arFrames.swap(pControl->m_arDiscoveryStack);
            tRetired.m_arDirectories.swap(pControl->m_arDirectories);
            tRetired.m_arFiles.swap(pControl->m_arCopiedFiles);
            ensure_threads_locked();
        }
        catch (...)
        {
            // 回收调度失败不改变已确认的传输结果；残余快照最迟在退出时释放。
        }
    }

    bool can_discover_locked(const std::shared_ptr<TControl> &pCandidate) const
    {
        if (TerminalState(pCandidate->m_tJob.state) || pCandidate->m_bDiscoveryComplete ||
            pCandidate->m_bDiscoveryActive || pCandidate->m_bPauseRequested || pCandidate->m_bCancelRequested ||
            !pCandidate->m_sFatalError.empty() || pCandidate->m_arReadyFiles.size() >= nKMaximumReadyItems)
        {
            return false;
        }
        const auto tSharesServer = [](const FileUri &tA, const FileUri &tB)
        {
            return tA.is_sftp() && tB.is_sftp() && tA.authority() == tB.authority();
        };
        for (const auto &[id, other] : m_arControls)
        {
            if (!other->m_bDiscoveryActive)
            {
                continue;
            }
            const auto &tA = pCandidate->m_tJob.spec;
            const auto &tB = other->m_tJob.spec;
            if (tSharesServer(tA.source, tB.source) || tSharesServer(tA.source, tB.target) ||
                tSharesServer(tA.target, tB.source) || tSharesServer(tA.target, tB.target))
            {
                return false;
            }
        }
        return true;
    }

    void DiscoveryLoop(ThreadSlot &tSlot)
    {
        // 最多两个发现槽，每个父任务/远程服务器同一时间仅由一个槽扫描；每64项轮转。
        // 文件边发现边入队，ready上限处主动让出而不是阻塞发现线程。
        for (;;)
        {
            std::shared_ptr<TControl> pControl;
            {
                std::unique_lock tLock(mutex);
                const bool bReady =
                    changed.wait_for(tLock,
                                     tKWorkerIdleTimeout,
                                     [this]
                                     {
                                         if (m_bStopping)
                                         {
                                             return true;
                                         }
                                         return std::ranges::any_of(m_arJobOrder,
                                                                    [this](const TransferId tId)
                                                                    {
                                                                        const auto tFound = m_arControls.find(tId);
                                                                        if (tFound == m_arControls.end())
                                                                        {
                                                                            return false;
                                                                        }
                                                                        return can_discover_locked(tFound->second);
                                                                    });
                                     });
                if (m_bStopping || !bReady)
                {
                    tSlot.m_bFinished = true;
                    --m_nLiveDiscoveryWorkers;
                    return;
                }
                for (std::size_t nOffset = 0; nOffset < m_arJobOrder.size(); ++nOffset)
                {
                    const auto tIndex = (m_nDiscoveryRoundRobin + nOffset) % m_arJobOrder.size();
                    const auto tId = m_arJobOrder[tIndex];
                    const auto tFound = m_arControls.find(tId);
                    if (tFound == m_arControls.end())
                    {
                        continue;
                    }
                    auto tCandidate = tFound->second;
                    if (!can_discover_locked(tCandidate))
                    {
                        continue;
                    }
                    pControl = std::move(tCandidate);
                    pControl->m_bDiscoveryStarted = true;
                    pControl->m_bDiscoveryActive = true;
                    m_nDiscoveryRoundRobin = (tIndex + 1) % m_arJobOrder.size();
                    (void)set_state_locked(pControl, TransferState::Running);
                    break;
                }
            }
            DispatchNotifications();

            bool paused{}, yielded{};
            try
            {
                Discover(pControl);
            }
            catch (const TPaused &)
            {
                paused = true;
            }
            catch (const TDiscoveryYield &)
            {
                yielded = true;
            }
            catch (const TCancelled &)
            {
            }
            catch (const TStopped &)
            {
            }
            catch (const TAborted &)
            {
            }
            catch (const std::exception &tError)
            {
                std::scoped_lock tLock(mutex);
                fail_job_locked(pControl, tError.what());
            }
            catch (...)
            {
                std::scoped_lock tLock(mutex);
                fail_job_locked(pControl, "Unknown directory discovery error");
            }
            {
                std::scoped_lock tLock(mutex);
                pControl->m_bDiscoveryActive = false;
                pControl->m_bDiscoveryComplete = !paused && !yielded;
                pControl->m_tJob.discovery_complete = pControl->m_bDiscoveryComplete;
                if (pControl->m_bDiscoveryComplete)
                {
                    pControl->m_arDiscoveryStack.clear();
                }
                if (pControl->m_bRootSkipped && pControl->m_arReadyFiles.empty())
                {
                    pControl->m_bFinalizationComplete = true;
                }
                finish_if_possible_locked(pControl);
                try
                {
                    ensure_threads_locked();
                }
                catch (const std::exception &tError)
                {
                    fail_job_locked(pControl, tError.what());
                }
            }
            changed.notify_all();
            DispatchNotifications();
        }
    }

    enum class WorkKind
    {
        None,
        File,
        Finalize
    };

    void queue_temporary_cleanup_locked(const TFileWork &tFile)
    {
        // 清理不是任务正确性的前提，大量取消不能使尽力清理队列无限增长。
        if (tFile.m_bPrepared && tFile.m_bStaged && tFile.m_bWriteStarted &&
            temporary_cleanup.size() < nKMaximumReadyItems)
        {
            temporary_cleanup.push_back(tFile.m_tWriteTarget);
        }
    }

    void CleanupTemporary(const FileUri &tUri) noexcept
    {
        try
        {
            if (m_tCleanupResolver)
            {
                auto tEndpoint = m_tCleanupResolver(tUri);
                if (tEndpoint && tEndpoint->accepts(tUri) && tEndpoint->available())
                {
                    tEndpoint->remove(tUri, false);
                }
                return;
            }
            // 不能因清理已取消任务而重新打开SSH或弹认证；没有可借用端点便安全跳过。
            if (tUri.is_sftp())
            {
                return;
            }
            auto tCancelled = std::make_shared<std::atomic_bool>(false);
            {
                std::scoped_lock tLock(mutex);
                std::erase_if(m_arCleanupCancellations,
                              [](const auto &tItem)
                              {
                                  return tItem.expired();
                              });
                m_arCleanupCancellations.push_back(tCancelled);
                tCancelled->store(m_bStopping, std::memory_order_release);
            }
            // 本地resolver保留取消预算；remove自身仍遵循端点I/O约定，不承诺协议
            // 操作严格在一秒内结束。远程清理只走上面的既有端点工厂，绝不在此建连。
            std::jthread tDeadline(
                [tCancelled](std::stop_token tStop)
                {
                    std::mutex tTimerMutex;
                    std::condition_variable_any tTimerChanged;
                    std::unique_lock tTimerLock(tTimerMutex);
                    tTimerChanged.wait_for(tTimerLock,
                                           tStop,
                                           std::chrono::seconds(1),
                                           []
                                           {
                                               return false;
                                           });
                    if (!tStop.stop_requested())
                    {
                        tCancelled->store(true, std::memory_order_release);
                    }
                });
            auto tEndpoint = m_tResolver(tUri, tCancelled);
            if (tEndpoint && tEndpoint->accepts(tUri) && tEndpoint->available())
            {
                tEndpoint->remove(tUri, false);
            }
        }
        catch (...)
        {
        }
    }

    bool can_start_file_locked(const TFileWork &tFile) const
    {
        if (!tFile.m_tSource.is_sftp() || !tFile.m_tTarget.is_sftp() ||
            tFile.m_tSource.authority() != tFile.m_tTarget.authority())
        {
            return true;
        }
        const auto tFound = m_arActiveSameServerCopies.find(tFile.m_tSource.authority());
        return tFound == m_arActiveSameServerCopies.end() || tFound->second < nKMaximumSameServerCopies;
    }

    bool has_worker_work_locked() const
    {
        if (!temporary_cleanup.empty() || !metadata_cleanup.empty())
        {
            return true;
        }
        if (m_bStopping)
        {
            return true;
        }
        for (const auto tId : m_arJobOrder)
        {
            const auto tFound = m_arControls.find(tId);
            if (tFound == m_arControls.end())
            {
                continue;
            }
            const auto &tControl = *tFound->second;
            if (TerminalState(tControl.m_tJob.state) || tControl.m_bPauseRequested || tControl.m_bCancelRequested ||
                !tControl.m_sFatalError.empty())
            {
                continue;
            }
            if (m_nActiveFileWorkers < m_nConcurrencyLimit && !tControl.m_arReadyFiles.empty() &&
                can_start_file_locked(tControl.m_arReadyFiles.front()))
            {
                return true;
            }
            if (tControl.m_bDiscoveryComplete && tControl.m_arReadyFiles.empty() && tControl.m_nActiveFiles == 0 &&
                !tControl.m_bFinalizationActive && !tControl.m_bFinalizationComplete)
            {
                return true;
            }
        }
        return false;
    }

    bool select_work_locked(std::shared_ptr<TControl> &pControl, TFileWork &tFile, WorkKind &tKind)
    {
        // 从上次位置开始轮转父任务。文件工作受全局 concurrency_limit 限制，而目录
        // finalization 不占文件并发槽；这既避免大目录饿死小任务，也允许单任务吃满并发。
        if (m_arJobOrder.empty())
        {
            return false;
        }
        for (std::size_t nOffset = 0; nOffset < m_arJobOrder.size(); ++nOffset)
        {
            const std::size_t nIndex = (m_nRoundRobinIndex + nOffset) % m_arJobOrder.size();
            const auto tFound = m_arControls.find(m_arJobOrder[nIndex]);
            if (tFound == m_arControls.end())
            {
                continue;
            }
            auto tCandidate = tFound->second;
            if (TerminalState(tCandidate->m_tJob.state) || tCandidate->m_bPauseRequested ||
                tCandidate->m_bCancelRequested || !tCandidate->m_sFatalError.empty())
            {
                continue;
            }
            if (m_nActiveFileWorkers < m_nConcurrencyLimit && !tCandidate->m_arReadyFiles.empty())
            {
                const auto &tNext = tCandidate->m_arReadyFiles.front();
                const std::string sSameServer = tNext.m_tSource.is_sftp() && tNext.m_tTarget.is_sftp() &&
                                                        tNext.m_tSource.authority() == tNext.m_tTarget.authority()
                                                    ? tNext.m_tSource.authority()
                                                    : std::string{};
                if (!can_start_file_locked(tNext))
                {
                    continue;
                }
                pControl = std::move(tCandidate);
                tFile = std::move(pControl->m_arReadyFiles.front());
                pControl->m_arReadyFiles.pop_front();
                ++pControl->m_nActiveFiles;
                ++m_nActiveFileWorkers;
                if (!sSameServer.empty())
                {
                    ++m_arActiveSameServerCopies[sSameServer];
                }
                set_detail_state_locked(pControl, tFile.m_nDetail, TransferState::Running);
                tKind = WorkKind::File;
                m_nRoundRobinIndex = (nIndex + 1) % m_arJobOrder.size();
                return true;
            }
            if (tCandidate->m_bDiscoveryComplete && tCandidate->m_arReadyFiles.empty() &&
                tCandidate->m_nActiveFiles == 0 && !tCandidate->m_bFinalizationActive &&
                !tCandidate->m_bFinalizationComplete)
            {
                pControl = std::move(tCandidate);
                pControl->m_bFinalizationActive = true;
                tKind = WorkKind::Finalize;
                m_nRoundRobinIndex = (nIndex + 1) % m_arJobOrder.size();
                return true;
            }
        }
        return false;
    }

    void WorkerLoop(ThreadSlot &tSlot)
    {
        // 工作线程只在锁内领取/更新状态，实际端点获取和文件 I/O 全部在锁外执行。
        // 完成后再汇总父任务与详情状态，observer 也始终在释放管理器锁后调用。
        for (;;)
        {
            std::shared_ptr<TControl> pControl;
            TFileWork tFile;
            WorkKind tKind{WorkKind::None};
            std::optional<FileUri> tCleanup;
            std::optional<TRetiredMetadata> tRetired;
            {
                std::unique_lock tLock(mutex);
                const bool bReady = changed.wait_for(tLock,
                                                     tKWorkerIdleTimeout,
                                                     [this]
                                                     {
                                                         return has_worker_work_locked();
                                                     });
                if (!bReady)
                {
                    tSlot.m_bFinished = true;
                    --m_nLiveFileWorkers;
                    const bool bLast = m_nLiveFileWorkers == 0;
                    tLock.unlock();
                    if (bLast)
                    {
                        m_tBuffers.ClearIdle();
                    }
                    return;
                }
                if (!metadata_cleanup.empty())
                {
                    tRetired.emplace(std::move(metadata_cleanup.front()));
                    metadata_cleanup.pop_front();
                }
                else if (!temporary_cleanup.empty())
                {
                    tCleanup = std::move(temporary_cleanup.front());
                    temporary_cleanup.pop_front();
                }
                else
                {
                    if (m_bStopping)
                    {
                        tSlot.m_bFinished = true;
                        --m_nLiveFileWorkers;
                        return;
                    }
                    if (!select_work_locked(pControl, tFile, tKind))
                    {
                        continue;
                    }
                }
                ++busy_file_workers;
            }
            if (tCleanup || tRetired)
            {
                if (tCleanup)
                {
                    CleanupTemporary(*tCleanup);
                }
                tRetired.reset(); // 大量字符串/元数据在后台且管理器锁外析构。
                {
                    std::scoped_lock tLock(mutex);
                    --busy_file_workers;
                }
                changed.notify_all();
                continue;
            }
            changed.notify_all();
            DispatchNotifications();

            std::string sFailure;
            bool bCancelled{};
            bool bStopped{};
            bool bPaused{};
            try
            {
                if (tKind == WorkKind::File)
                {
                    core::PerfScope tTiming("transfer_file_work");
                    std::shared_ptr<IFileEndpoint> pSourceEndpoint;
                    std::shared_ptr<IFileEndpoint> pTargetEndpoint;
                    // 远程到远程按 server-id 固定顺序获取两端连接。相反方向任务因此不会
                    // 各占满一端连接池后互相等待，避免连接租约死锁。
                    if (tFile.m_tSource.is_sftp() && tFile.m_tTarget.is_sftp() &&
                        tFile.m_tTarget.authority() < tFile.m_tSource.authority())
                    {
                        pTargetEndpoint = resolve_endpoint(pControl, tFile.m_tTarget);
                        pSourceEndpoint = resolve_endpoint(pControl, tFile.m_tSource);
                    }
                    else
                    {
                        pSourceEndpoint = resolve_endpoint(pControl, tFile.m_tSource);
                        pTargetEndpoint = resolve_endpoint(pControl, tFile.m_tTarget);
                    }
                    copy_file(pControl, *pSourceEndpoint, *pTargetEndpoint, tFile);
                }
                else
                {
                    finalize(pControl);
                }
            }
            catch (const TPaused &)
            {
                bPaused = true;
            }
            catch (const TCancelled &)
            {
                bCancelled = true;
            }
            catch (const TStopped &)
            {
                bStopped = true;
            }
            catch (const TAborted &)
            {
            }
            catch (const std::exception &tError)
            {
                sFailure = tError.what();
            }
            catch (...)
            {
                sFailure = "Unknown transfer error";
            }

            {
                std::scoped_lock tLock(mutex);
                --busy_file_workers;
                if (tKind == WorkKind::File)
                {
                    --pControl->m_nActiveFiles;
                    --m_nActiveFileWorkers;
                    if (tFile.m_tSource.is_sftp() && tFile.m_tTarget.is_sftp() &&
                        tFile.m_tSource.authority() == tFile.m_tTarget.authority())
                    {
                        const auto tFound = m_arActiveSameServerCopies.find(tFile.m_tSource.authority());
                        if (tFound != m_arActiveSameServerCopies.end() && --tFound->second == 0)
                        {
                            m_arActiveSameServerCopies.erase(tFound);
                        }
                    }
                    const bool bRequeue =
                        bPaused && !pControl->m_bCancelRequested && !m_bStopping && pControl->m_sFatalError.empty();
                    if (!bRequeue && (bCancelled || bStopped || bPaused || !sFailure.empty() ||
                                      pControl->m_bCancelRequested || m_bStopping || !pControl->m_sFatalError.empty()))
                    {
                        queue_temporary_cleanup_locked(tFile);
                    }
                    if (bRequeue)
                    {
                        tFile.m_bResumed = true;
                        set_detail_state_locked(pControl,
                                                tFile.m_nDetail,
                                                pControl->m_bPauseRequested ? TransferState::Paused
                                                                            : TransferState::Queued);
                        pControl->m_arReadyFiles.push_front(std::move(tFile));
                    }
                    else if (sFailure.empty() && !bCancelled && !bStopped && !bPaused &&
                             pControl->m_sFatalError.empty())
                    {
                        set_detail_state_locked(pControl, tFile.m_nDetail, TransferState::Completed);
                    }
                    else if (bCancelled || pControl->m_bCancelRequested)
                    {
                        set_detail_state_locked(pControl, tFile.m_nDetail, TransferState::Cancelled);
                    }
                    else if (bStopped || m_bStopping)
                    {
                        set_detail_state_locked(pControl, tFile.m_nDetail, TransferState::Paused);
                    }
                    else if (!sFailure.empty())
                    {
                        set_detail_state_locked(pControl, tFile.m_nDetail, TransferState::Failed, sFailure);
                    }
                }
                else
                {
                    pControl->m_bFinalizationActive = false;
                    if (bPaused)
                    {
                        // 已删除源不再重验；暂停后必须重验每个尚未删除的源/目标，
                        // 防止暂停期间同大小/时间的内容变化复用先前的散列确认。
                        pControl->m_nVerifiedFiles = pControl->m_nRemovedFiles;
                    }
                    if (sFailure.empty() && !bCancelled && !bStopped && !bPaused && pControl->m_sFatalError.empty())
                    {
                        pControl->m_bFinalizationComplete = true;
                    }
                }
                if (!sFailure.empty())
                {
                    fail_job_locked(pControl, std::move(sFailure));
                }
                finish_if_possible_locked(pControl);
            }
            changed.notify_all();
            DispatchNotifications();
        }
    }

    void SetObserver(TransferObserver tCallback)
    {
        // 分配在更换前完成，消费通知时只复制shared_ptr。接受任务之后不应再因复制
        // 大型std::function抛出bad_alloc，尤其不能穿出noexcept的dispatch入口。
        auto tReplacement = tCallback ? std::make_shared<const TransferObserver>(std::move(tCallback)) : nullptr;
        {
            std::scoped_lock tLock(mutex);
            m_pObserver.swap(tReplacement);
            m_arNotifications.clear();
        }
        // 旧回调可能捕获会重入管理器的资源，在锁外析构。
    }

    void Stop()
    {
        const auto tCaller = std::this_thread::get_id();
        {
            std::scoped_lock tLock(mutex);
            const auto tOwns = [tCaller](const auto &tSlots)
            {
                return std::ranges::any_of(tSlots,
                                           [tCaller](const auto &tSlot)
                                           {
                                               return tSlot->m_tThread.joinable() &&
                                                      tSlot->m_tThread.get_id() == tCaller;
                                           });
            };
            if (tOwns(m_arDiscoveryWorkers) || tOwns(m_tWorkers))
            {
                throw std::logic_error("TransferManager::stop cannot be called from its worker thread");
            }
        }
        std::call_once(m_tStopOnce,
                       [this]
                       {
                           {
                               std::scoped_lock tLock(mutex);
                               m_bStopping = true;
                               for (const auto &tWeak : m_arCleanupCancellations)
                               {
                                   if (const auto tCancelled = tWeak.lock())
                                   {
                                       tCancelled->store(true, std::memory_order_release);
                                   }
                               }
                               for (auto &[id, control] : m_arControls)
                               {
                                   (void)id;
                                   if (TerminalState(control->m_tJob.state))
                                   {
                                       continue;
                                   }
                                   control->m_bPauseRequested = true;
                                   for (const auto &tFile : control->m_arReadyFiles)
                                   {
                                       queue_temporary_cleanup_locked(tFile);
                                   }
                                   control->m_pCancellationFlag->store(true, std::memory_order_release);
                                   cancel_acquisitions_locked(control);
                                   (void)set_state_locked(control, TransferState::Paused);
                               }
                           }
                           changed.notify_all();
                           DispatchNotifications();
                           for (auto &tWorker : m_arDiscoveryWorkers)
                           {
                               if (tWorker->m_tThread.joinable())
                               {
                                   tWorker->m_tThread.join();
                               }
                           }
                           for (auto &tWorker : m_tWorkers)
                           {
                               if (tWorker->m_tThread.joinable())
                               {
                                   tWorker->m_tThread.join();
                               }
                           }
                           m_tBuffers.ClearIdle();
                           {
                               std::scoped_lock tLock(mutex);
                               for (auto &[id, control] : m_arControls)
                               {
                                   (void)id;
                                   if (!TerminalState(control->m_tJob.state))
                                   {
                                       (void)set_state_locked(control, TransferState::Paused);
                                   }
                               }
                           }
                           DispatchNotifications();
                       });
    }

    CancellableEndpointResolver m_tResolver;
    CleanupEndpointResolver m_tCleanupResolver;
    std::size_t m_nConcurrencyLimit;
    std::size_t m_nConfiguredBufferSize;
    CFileBufferPool m_tBuffers;
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    bool m_bStopping{};
    std::once_flag m_tStopOnce;
    std::size_t m_nActiveFileWorkers{};
    std::size_t busy_file_workers{};
    std::unordered_map<std::string, std::size_t> m_arActiveSameServerCopies;
    std::deque<FileUri> temporary_cleanup;
    std::deque<TRetiredMetadata> metadata_cleanup;
    std::vector<std::weak_ptr<std::atomic_bool>> m_arCleanupCancellations;
    TransferId m_tNextId{1};
    std::unordered_map<TransferId, std::shared_ptr<TControl>> m_arControls;
    std::vector<TransferId> m_arJobOrder;
    std::size_t m_nRoundRobinIndex{};
    std::size_t m_nDiscoveryRoundRobin{};
    std::vector<std::unique_ptr<ThreadSlot>> m_arDiscoveryWorkers, m_tWorkers;
    std::size_t m_nLiveDiscoveryWorkers{};
    std::size_t m_nLiveFileWorkers{};
#ifdef SLINK_TRANSFER_TESTS
    unsigned m_nRejectedThreadStarts{};
#endif
    std::shared_ptr<const TransferObserver> m_pObserver;
    std::deque<TransferJob> m_arNotifications;
    bool m_bDispatchingNotifications{};
    std::uint64_t m_nJobRevision{1};
    std::uint64_t m_nJobStructureRevision{1};
    std::deque<std::pair<std::uint64_t, TransferId>> m_arJobChanges;
};

TransferManager::TransferManager(EndpointResolver tResolver,
                                 const std::size_t nConcurrency,
                                 const std::size_t nBufferBytes,
                                 CleanupEndpointResolver tCleanupResolver)
    : TransferManager(
          [tResolver = std::move(tResolver)](const FileUri &tUri, std::shared_ptr<const std::atomic_bool>)
          {
              return tResolver(tUri);
          },
          nConcurrency,
          nBufferBytes,
          std::move(tCleanupResolver))
{
}

TransferManager::TransferManager(CancellableEndpointResolver tResolver,
                                 const std::size_t nConcurrency,
                                 const std::size_t nBufferBytes,
                                 CleanupEndpointResolver tCleanupResolver)
    : m_pImpl(std::make_unique<Impl>(std::move(tResolver), nConcurrency, nBufferBytes, std::move(tCleanupResolver)))
{
}

TransferManager::~TransferManager() = default;

std::size_t TransferManager::background_thread_count() const noexcept
{
    std::scoped_lock tLock(m_pImpl->mutex);
    return m_pImpl->m_nLiveFileWorkers + m_pImpl->m_nLiveDiscoveryWorkers;
}

TransferBufferStatistics TransferManager::buffer_statistics() const noexcept
{
    return m_pImpl->m_tBuffers.Statistics();
}

#ifdef SLINK_TRANSFER_TESTS
void TransferManager::FailThreadStartsForTesting(unsigned nCount)
{
    std::scoped_lock tLock(m_pImpl->mutex);
    m_pImpl->m_nRejectedThreadStarts = nCount;
}
#endif

TransferId TransferManager::enqueue(TransferSpec tSpec)
{
    ValidateTransferPaths(tSpec);
    TransferId tId{};
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping)
        {
            throw std::logic_error("Cannot enqueue after TransferManager::stop");
        }
        if (m_pImpl->m_tNextId == 0)
        {
            throw std::overflow_error("Transfer id space is exhausted");
        }
        tId = m_pImpl->m_tNextId;
        auto tControl = std::make_shared<Impl::TControl>();
        tControl->m_tJob.id = tId;
        tControl->m_tJob.effective_target = tSpec.target;
        tControl->m_tJob.spec = std::move(tSpec);
        m_pImpl->register_job_locked(tControl, true);
        m_pImpl->m_tNextId = tId == (std::numeric_limits<TransferId>::max)() ? 0 : tId + 1;
    }
    m_pImpl->changed.notify_all();
    m_pImpl->DispatchNotifications();
    return tId;
}

TransferId TransferManager::restore(TransferJob tSnapshot)
{
    if (tSnapshot.id == 0)
    {
        throw std::invalid_argument("A restored transfer requires a non-zero id");
    }
    if (tSnapshot.state != TransferState::Paused && tSnapshot.state != TransferState::Failed)
    {
        throw std::invalid_argument("Only paused or failed transfers can be restored");
    }
    if (tSnapshot.bytes_total != 0 && tSnapshot.bytes_transferred > tSnapshot.bytes_total)
    {
        throw std::invalid_argument("Restored transfer progress exceeds its total size");
    }
    if (tSnapshot.effective_target == FileUri{})
    {
        tSnapshot.effective_target = tSnapshot.spec.target;
    }
    ValidateTransferPaths(tSnapshot.spec);
    const auto tId = tSnapshot.id;
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping)
        {
            throw std::logic_error("Cannot restore after TransferManager::stop");
        }
        if (m_pImpl->m_arControls.contains(tId))
        {
            throw std::invalid_argument("A transfer with this persistent id already exists");
        }
        auto tControl = std::make_shared<Impl::TControl>();
        tControl->m_tJob = std::move(tSnapshot);
        tControl->m_tJob.id = tId;
        tControl->m_bRestored = true;
        tControl->m_bPauseRequested = tControl->m_tJob.state == TransferState::Paused;
        m_pImpl->register_job_locked(tControl, false);
        if (m_pImpl->m_tNextId != 0 && tId >= m_pImpl->m_tNextId)
        {
            m_pImpl->m_tNextId = tId == (std::numeric_limits<TransferId>::max)() ? 0 : tId + 1;
        }
    }
    m_pImpl->changed.notify_all();
    m_pImpl->DispatchNotifications();
    return tId;
}

void TransferManager::pause(const TransferId tId)
{
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping)
        {
            return;
        }
        const auto tControl = m_pImpl->find_locked(tId);
        if (TerminalState(tControl->m_tJob.state))
        {
            return;
        }
        tControl->m_bPauseRequested = true;
        Impl::cancel_acquisitions_locked(tControl);
        (void)m_pImpl->set_state_locked(tControl, TransferState::Paused);
    }
    m_pImpl->changed.notify_all();
    m_pImpl->DispatchNotifications();
}

void TransferManager::resume(const TransferId tId)
{
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping)
        {
            throw std::logic_error("Cannot resume after TransferManager::stop");
        }
        const auto tControl = m_pImpl->find_locked(tId);
        if (TerminalState(tControl->m_tJob.state))
        {
            return;
        }
        if (tControl->m_bRestored)
        {
            tControl->m_tJob.bytes_transferred = 0;
            tControl->m_tJob.bytes_total = 0;
            tControl->m_tJob.buffer_bytes = 0;
            tControl->m_tJob.skipped = false;
            tControl->m_tJob.error.clear();
            tControl->m_tJob.effective_target = tControl->m_tJob.spec.target;
            tControl->m_tLastProgressNotification = {};
            tControl->m_tLastDiscoveryNotification = {};
            tControl->m_bRestored = false;
            m_pImpl->reset_details_locked(tControl);
        }
        tControl->m_bPauseRequested = false;
        (void)m_pImpl->set_state_locked(tControl,
                                        tControl->m_bDiscoveryStarted ? TransferState::Running : TransferState::Queued);
        m_pImpl->ensure_threads_locked();
    }
    m_pImpl->changed.notify_all();
    m_pImpl->DispatchNotifications();
}

void TransferManager::cancel(const TransferId tId)
{
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping)
        {
            return;
        }
        const auto tControl = m_pImpl->find_locked(tId);
        if (TerminalState(tControl->m_tJob.state))
        {
            return;
        }
        tControl->m_bCancelRequested = true;
        tControl->m_pCancellationFlag->store(true, std::memory_order_release);
        Impl::cancel_acquisitions_locked(tControl);
        for (const auto &tWork : tControl->m_arReadyFiles)
        {
            m_pImpl->queue_temporary_cleanup_locked(tWork);
            m_pImpl->set_detail_state_locked(tControl, tWork.m_nDetail, TransferState::Cancelled);
        }
        tControl->m_arReadyFiles.clear();
        m_pImpl->finish_if_possible_locked(tControl);
    }
    m_pImpl->changed.notify_all();
    m_pImpl->DispatchNotifications();
}

void TransferManager::retry(const TransferId tId)
{
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping)
        {
            throw std::logic_error("Cannot retry after TransferManager::stop");
        }
        const auto tControl = m_pImpl->find_locked(tId);
        if (tControl->m_tJob.state != TransferState::Failed && tControl->m_tJob.state != TransferState::Cancelled)
        {
            throw std::logic_error("Only failed or cancelled transfers can be retried");
        }
        tControl->m_bPauseRequested = false;
        tControl->m_bCancelRequested = false;
        tControl->m_bRestored = false;
        tControl->m_pCancellationFlag = std::make_shared<std::atomic_bool>(false);
        tControl->m_tJob.bytes_transferred = 0;
        tControl->m_tJob.bytes_total = 0;
        tControl->m_tJob.buffer_bytes = 0;
        tControl->m_tJob.skipped = false;
        tControl->m_tJob.error.clear();
        tControl->m_tJob.effective_target = tControl->m_tJob.spec.target;
        tControl->m_tLastProgressNotification = {};
        tControl->m_tLastDiscoveryNotification = {};
        m_pImpl->reset_details_locked(tControl);
        (void)m_pImpl->set_state_locked(tControl, TransferState::Queued);
        m_pImpl->ensure_threads_locked();
    }
    m_pImpl->changed.notify_all();
    m_pImpl->DispatchNotifications();
}

std::size_t TransferManager::clear_terminal()
{
    std::size_t nRemoved{};
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        for (auto tItem = m_pImpl->m_arControls.begin(); tItem != m_pImpl->m_arControls.end();)
        {
            const auto &tControl = tItem->second;
            if (!TerminalState(tControl->m_tJob.state) || m_pImpl->active_locked(*tControl))
            {
                ++tItem;
                continue;
            }
            if (tControl->m_tJob.state == TransferState::Failed)
            {
                (void)m_pImpl->set_state_locked(tControl, TransferState::Cancelled);
            }
            tItem = m_pImpl->m_arControls.erase(tItem);
            ++nRemoved;
        }
        std::erase_if(m_pImpl->m_arJobOrder,
                      [this](const TransferId tId)
                      {
                          return !m_pImpl->m_arControls.contains(tId);
                      });
        if (nRemoved)
        {
            m_pImpl->m_nJobStructureRevision = ++m_pImpl->m_nJobRevision;
        }
        if (!m_pImpl->m_arJobOrder.empty())
        {
            m_pImpl->m_nRoundRobinIndex %= m_pImpl->m_arJobOrder.size();
        }
        else
        {
            m_pImpl->m_nRoundRobinIndex = 0;
        }
    }
    if (nRemoved != 0)
    {
        m_pImpl->changed.notify_all();
        m_pImpl->DispatchNotifications();
    }
    return nRemoved;
}

void TransferManager::set_observer(TransferObserver tObserver)
{
    m_pImpl->SetObserver(std::move(tObserver));
}

void TransferManager::stop()
{
    m_pImpl->Stop();
}

void TransferManager::set_concurrency(const std::size_t nConcurrency)
{
    if (nConcurrency < kMinConcurrency || nConcurrency > kMaxConcurrency)
    {
        throw std::out_of_range("Transfer concurrency must be between 1 and 8");
    }
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        if (m_pImpl->m_bStopping)
        {
            throw std::logic_error("Cannot change concurrency after TransferManager::stop");
        }
        m_pImpl->m_nConcurrencyLimit = nConcurrency;
        if (!m_pImpl->m_arControls.empty())
        {
            m_pImpl->ensure_threads_locked();
        }
    }
    m_pImpl->changed.notify_all();
}

std::size_t TransferManager::concurrency() const noexcept
{
    std::scoped_lock tLock(m_pImpl->mutex);
    return m_pImpl->m_nConcurrencyLimit;
}

std::optional<TransferJob> TransferManager::get(const TransferId tId) const
{
    std::scoped_lock tLock(m_pImpl->mutex);
    const auto tFound = m_pImpl->m_arControls.find(tId);
    if (tFound == m_pImpl->m_arControls.end())
    {
        return std::nullopt;
    }
    return tFound->second->m_tJob;
}

std::vector<TransferJob> TransferManager::jobs() const
{
    std::vector<TransferJob> arResult;
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        arResult.reserve(m_pImpl->m_arControls.size());
        for (const auto &[id, control] : m_pImpl->m_arControls)
        {
            (void)id;
            arResult.push_back(control->m_tJob);
        }
    }
    std::ranges::sort(arResult, {}, &TransferJob::id);
    return arResult;
}

TransferJobSnapshot TransferManager::job_snapshot(const std::uint64_t nAfterRevision) const
{
    TransferJobSnapshot tResult;
    {
        std::scoped_lock tLock(m_pImpl->mutex);
        tResult.revision = m_pImpl->m_nJobRevision;
        if (nAfterRevision == tResult.revision)
        {
            return tResult;
        }
        tResult.reset =
            nAfterRevision == 0 || nAfterRevision > tResult.revision ||
            nAfterRevision < m_pImpl->m_nJobStructureRevision ||
            (!m_pImpl->m_arJobChanges.empty() && nAfterRevision < m_pImpl->m_arJobChanges.front().first - 1);
        if (tResult.reset)
        {
            tResult.items.reserve(m_pImpl->m_arControls.size());
            for (const auto &[id, control] : m_pImpl->m_arControls)
            {
                tResult.items.push_back(control->m_tJob);
            }
        }
        else
        {
            std::unordered_set<TransferId> arIds;
            for (auto tIt = m_pImpl->m_arJobChanges.rbegin();
                 tIt != m_pImpl->m_arJobChanges.rend() && tIt->first > nAfterRevision;
                 ++tIt)
            {
                arIds.insert(tIt->second);
            }
            tResult.items.reserve(arIds.size());
            for (const auto tId : arIds)
            {
                if (const auto tFound = m_pImpl->m_arControls.find(tId); tFound != m_pImpl->m_arControls.end())
                {
                    tResult.items.push_back(tFound->second->m_tJob);
                }
            }
        }
    }
    // 排序只依赖快照，不让全部传输工作线程为 UI 排序等待全局锁。
    std::ranges::sort(tResult.items, {}, &TransferJob::id);
    return tResult;
}

TransferDetailSnapshot TransferManager::details(const TransferId tId, const std::uint64_t nAfterRevision) const
{
    // 大目录分块复制详情，在块之间放开全局锁，让暂停/取消及其他文件的进度更新通过。
    // revision 固定为读取开始时的水位；块内若看到更新值，下次增量仍会再次覆盖它，
    // 因而不会把尚未读取的变化错误地标记成已消费。重试导致拓扑重置时重新取快照。
    for (int nAttempt = 0; nAttempt < 3; ++nAttempt)
    {
        std::shared_ptr<Impl::TControl> pControl;
        TransferDetailSnapshot tResult;
        std::vector<std::size_t> arIndices;
        arIndices.reserve(Impl::nKMaximumDetailChanges);
        std::uint64_t nResetRevision{};
        std::size_t nCount{};
        {
            std::scoped_lock tLock(m_pImpl->mutex);
            pControl = m_pImpl->find_locked(tId);
            tResult.revision = pControl->m_nDetailRevision;
            if (nAfterRevision == tResult.revision)
            {
                return tResult;
            }
            nResetRevision = pControl->m_nDetailResetRevision;
            tResult.reset = nAfterRevision == 0 || nAfterRevision > tResult.revision ||
                            nAfterRevision < nResetRevision || nAfterRevision < pControl->m_nOldestIncrementalRevision;
            nCount = pControl->m_arDetails.size();
            if (!tResult.reset)
            {
                for (const auto &tChange : pControl->m_arDetailChanges)
                {
                    if (tChange.m_nRevision > nAfterRevision && tChange.m_nIndex < nCount)
                    {
                        arIndices.push_back(tChange.m_nIndex);
                    }
                }
            }
        }
        if (!tResult.reset)
        {
            std::ranges::sort(arIndices);
            arIndices.erase(std::unique(arIndices.begin(), arIndices.end()), arIndices.end());
            nCount = arIndices.size();
        }
        tResult.items.reserve(nCount);
        bool bRestarted{};
        constexpr std::size_t nKCopyChunkItems = 64;
        for (std::size_t nOffset = 0; nOffset < nCount; nOffset += nKCopyChunkItems)
        {
            std::scoped_lock tLock(m_pImpl->mutex);
            if (pControl->m_nDetailResetRevision != nResetRevision)
            {
                bRestarted = true;
                break;
            }
            for (auto tItem = nOffset; tItem < (std::min)(nCount, nOffset + nKCopyChunkItems); ++tItem)
            {
                tResult.items.push_back(pControl->m_arDetails[tResult.reset ? tItem : arIndices[tItem]]);
            }
        }
        if (!bRestarted)
        {
            return tResult;
        }
    }
    // 极端快速连续重试时退回一次原子复制，避免 UI 调用无限重试。
    std::scoped_lock tLock(m_pImpl->mutex);
    const auto tFound = m_pImpl->m_arControls.find(tId);
    if (tFound == m_pImpl->m_arControls.end())
    {
        throw std::out_of_range("Unknown transfer id");
    }
    const auto &tControl = tFound->second;
    TransferDetailSnapshot tResult;
    tResult.revision = tControl->m_nDetailRevision;
    if (nAfterRevision == tResult.revision)
    {
        return tResult;
    }
    const bool bRequiresReset = nAfterRevision == 0 || nAfterRevision < tControl->m_nDetailResetRevision ||
                                nAfterRevision < tControl->m_nOldestIncrementalRevision;
    if (bRequiresReset)
    {
        tResult.reset = true;
        tResult.items = tControl->m_arDetails;
        return tResult;
    }
    std::unordered_set<std::size_t> arEmitted;
    for (const auto &tChange : tControl->m_arDetailChanges)
    {
        if (tChange.m_nRevision <= nAfterRevision || !arEmitted.insert(tChange.m_nIndex).second ||
            tChange.m_nIndex >= tControl->m_arDetails.size())
        {
            continue;
        }
        tResult.items.push_back(tControl->m_arDetails[tChange.m_nIndex]);
    }
    return tResult;
}

bool TransferManager::wait(const TransferId tId, const std::chrono::milliseconds tTimeout) const
{
    std::unique_lock tLock(m_pImpl->mutex);
    const auto tFound = m_pImpl->m_arControls.find(tId);
    if (tFound == m_pImpl->m_arControls.end())
    {
        return false;
    }
    // 等待期间容器可能清空/重排，必须持有任务本身，不能捕获迭代器。
    const auto tControl = tFound->second;
    return m_pImpl->changed.wait_for(tLock,
                                     tTimeout,
                                     [&]
                                     {
                                         return TerminalState(tControl->m_tJob.state);
                                     });
}

} // namespace SLink::transfer
