// 远程文档缓存、编码/EOL 检测、二进制识别、修订冲突检查、崩溃恢复和原子保存实现。
#include "editor/remote_document.hpp"
#include "editor/gb2312_codec.hpp"

#ifndef _WIN32
#error RemoteDocument is a Windows-only implementation
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bcrypt.h>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <system_error>
#include <type_traits>
#include <unordered_set>

namespace SLink::editor
{

// 同一缓存目录中的文档身份只能由一个打开的文档持有，防止另存为或恢复
// 创建第二个拥有者，导致某个标签关闭时删掉另一个标签的缓存。
struct DocumentCacheRegistry
{
    std::mutex mutex;
    std::unordered_set<std::string> m_arOwners;
};

namespace
{

std::shared_ptr<DocumentCacheRegistry> RegistryFor(const std::filesystem::path &sDirectory)
{
    static std::mutex tMutex;
    static std::map<std::filesystem::path, std::weak_ptr<DocumentCacheRegistry>> arRegistries;
    std::scoped_lock tLock(tMutex);
    auto &tWeak = arRegistries[sDirectory];
    auto tRegistry = tWeak.lock();
    if (!tRegistry)
    {
        tRegistry = std::make_shared<DocumentCacheRegistry>();
        tWeak = tRegistry;
    }
    return tRegistry;
}

struct DocumentCacheLease
{
    std::shared_ptr<DocumentCacheRegistry> m_pRegistry;
    std::string m_sKey;

    static std::unique_ptr<DocumentCacheLease> Acquire(const std::shared_ptr<DocumentCacheRegistry> &pRegistry,
                                                       std::string sKey)
    {
        auto tLease = std::make_unique<DocumentCacheLease>();
        std::scoped_lock tLock(pRegistry->mutex);
        if (!pRegistry->m_arOwners.insert(sKey).second)
        {
            return {};
        }
        tLease->m_pRegistry = pRegistry;
        tLease->m_sKey = std::move(sKey);
        return tLease;
    }
    ~DocumentCacheLease()
    {
        if (m_pRegistry)
        {
            std::scoped_lock tLock(m_pRegistry->mutex);
            m_pRegistry->m_arOwners.erase(m_sKey);
        }
    }
};

using transfer::FileKind;
using transfer::FileStat;
using transfer::FileUri;
using transfer::IFileEndpoint;

constexpr std::array<std::byte, 8> arKMetadataMagic{std::byte{'S'},
                                                    std::byte{'W'},
                                                    std::byte{'E'},
                                                    std::byte{'D'},
                                                    std::byte{'M'},
                                                    std::byte{'E'},
                                                    std::byte{'T'},
                                                    std::byte{'A'}};
constexpr std::uint32_t nKMetadataVersion = 3;
constexpr std::size_t nKMaxMetadataBytes = 64 * 1024;
using ContentHash = std::array<std::byte, 32>;

struct CacheMetadata
{
    bool m_bDirty{};
    TextEncoding m_tEncoding{TextEncoding::Utf8};
    EolStyle m_tEol{EolStyle::None};
    RemoteRevision m_tRevision;
    std::uint64_t m_nContentSize{};
    ContentHash m_tContentSha256{};
    std::string m_sUri;
};

EditorStatus IoError(std::string sMessage)
{
    return EditorStatus::Error(EditorErrc::IoError, std::move(sMessage));
}

RemoteRevision ToRevision(const FileStat &tStat, const ContentHash &tContentSha256 = {})
{
    return {tStat.size, tStat.modified, tStat.permissions, tContentSha256};
}

bool SameRevision(const RemoteRevision &tRevision, const FileStat &tStat, const ContentHash &tContentSha256)
{
    return tRevision.size == tStat.size && tRevision.modified == tStat.modified &&
           tRevision.content_sha256 == tContentSha256;
}

// 内存正文和端点流共用同一 SHA-256 实现，避免两种校验路径出现不同的摘要语义。
template <typename Feed> ContentHash HashWithFeed(Feed &&tFeed)
{
    BCRYPT_ALG_HANDLE tAlgorithm{};
    if (BCryptOpenAlgorithmProvider(&tAlgorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
    {
        throw std::runtime_error("Cannot initialize Windows SHA-256 provider");
    }
    struct TAlgorithmGuard
    {
        BCRYPT_ALG_HANDLE m_tValue;
        ~TAlgorithmGuard()
        {
            BCryptCloseAlgorithmProvider(m_tValue, 0);
        }
    } tAlgorithmGuard{tAlgorithm};

    DWORD nObjectSize{};
    DWORD nCopied{};
    if (BCryptGetProperty(tAlgorithm,
                          BCRYPT_OBJECT_LENGTH,
                          reinterpret_cast<PUCHAR>(&nObjectSize),
                          sizeof(nObjectSize),
                          &nCopied,
                          0) < 0 ||
        nCopied != sizeof(nObjectSize))
    {
        throw std::runtime_error("Cannot query Windows SHA-256 provider");
    }
    std::vector<std::byte> arObject(nObjectSize);
    BCRYPT_HASH_HANDLE tHash{};
    if (BCryptCreateHash(tAlgorithm,
                         &tHash,
                         reinterpret_cast<PUCHAR>(arObject.data()),
                         static_cast<ULONG>(arObject.size()),
                         nullptr,
                         0,
                         0) < 0)
    {
        throw std::runtime_error("Cannot create Windows SHA-256 hash");
    }
    struct THashGuard
    {
        BCRYPT_HASH_HANDLE m_tValue;
        ~THashGuard()
        {
            BCryptDestroyHash(m_tValue);
        }
    } tHashGuard{tHash};

    const auto tUpdate = [&](std::span<const std::byte> arBytes)
    {
        std::size_t nOffset{};
        while (nOffset < arBytes.size())
        {
            const auto tCount = static_cast<ULONG>(
                (std::min)(arBytes.size() - nOffset, static_cast<std::size_t>((std::numeric_limits<ULONG>::max)())));
            if (BCryptHashData(
                    tHash, reinterpret_cast<PUCHAR>(const_cast<std::byte *>(arBytes.data() + nOffset)), tCount, 0) < 0)
            {
                throw std::runtime_error("Cannot update Windows SHA-256 hash");
            }
            nOffset += tCount;
        }
    };
    tFeed(tUpdate);
    ContentHash tResult{};
    if (BCryptFinishHash(tHash, reinterpret_cast<PUCHAR>(tResult.data()), static_cast<ULONG>(tResult.size()), 0) < 0)
    {
        throw std::runtime_error("Cannot finish Windows SHA-256 hash");
    }
    return tResult;
}

ContentHash Sha256(std::span<const std::byte> arBytes)
{
    return HashWithFeed(
        [arBytes](const auto &tUpdate)
        {
            tUpdate(arBytes);
        });
}

ContentHash Sha256(std::string_view sText)
{
    return Sha256({reinterpret_cast<const std::byte *>(sText.data()), sText.size()});
}

std::uint64_t Fnv1a(std::span<const std::byte> arBytes, std::uint64_t nSeed = 14695981039346656037ULL)
{
    auto tHash = nSeed;
    for (const auto tByte : arBytes)
    {
        tHash ^= std::to_integer<unsigned char>(tByte);
        tHash *= 1099511628211ULL;
    }
    return tHash;
}

std::uint64_t Fnv1a(std::string_view sText, std::uint64_t nSeed = 14695981039346656037ULL)
{
    return Fnv1a({reinterpret_cast<const std::byte *>(sText.data()), sText.size()}, nSeed);
}

std::string CacheStem(const FileUri &tUri)
{
    const auto tValue = tUri.to_string();
    const auto first = Fnv1a(tValue);
    const auto second = Fnv1a(tValue, 1099511628211ULL);
    std::ostringstream tOutput;
    tOutput << std::hex << std::setfill('0') << std::setw(16) << first << std::setw(16) << second;
    return tOutput.str();
}

template <typename UInt> void AppendUnsigned(std::vector<std::byte> &arOutput, UInt tValue)
{
    static_assert(std::is_unsigned_v<UInt>);
    for (std::size_t nIndex = 0; nIndex < sizeof(UInt); ++nIndex)
    {
        arOutput.push_back(static_cast<std::byte>((tValue >> (nIndex * 8)) & 0xff));
    }
}

template <typename UInt> bool ReadUnsigned(std::span<const std::byte> arInput, std::size_t &nCursor, UInt &tValue)
{
    static_assert(std::is_unsigned_v<UInt>);
    if (nCursor > arInput.size() || arInput.size() - nCursor < sizeof(UInt))
    {
        return false;
    }
    tValue = 0;
    for (std::size_t nIndex = 0; nIndex < sizeof(UInt); ++nIndex)
    {
        tValue |= static_cast<UInt>(std::to_integer<unsigned char>(arInput[nCursor + nIndex])) << (nIndex * 8);
    }
    nCursor += sizeof(UInt);
    return true;
}

void AppendHash(std::vector<std::byte> &arOutput, const ContentHash &tHash)
{
    arOutput.insert(arOutput.end(), tHash.begin(), tHash.end());
}

bool ReadHash(std::span<const std::byte> arInput, std::size_t &nCursor, ContentHash &tHash)
{
    if (nCursor > arInput.size() || arInput.size() - nCursor < tHash.size())
    {
        return false;
    }
    std::copy_n(arInput.begin() + static_cast<std::ptrdiff_t>(nCursor), tHash.size(), tHash.begin());
    nCursor += tHash.size();
    return true;
}

std::vector<std::byte> SerializeMetadata(const CacheMetadata &tMetadata)
{
    std::vector<std::byte> arOutput;
    arOutput.insert(arOutput.end(), arKMetadataMagic.begin(), arKMetadataMagic.end());
    AppendUnsigned<std::uint32_t>(arOutput, nKMetadataVersion);
    AppendUnsigned<std::uint32_t>(arOutput, tMetadata.m_bDirty ? 1U : 0U);
    AppendUnsigned<std::uint32_t>(arOutput, static_cast<std::uint32_t>(tMetadata.m_tEncoding));
    AppendUnsigned<std::uint32_t>(arOutput, static_cast<std::uint32_t>(tMetadata.m_tEol));
    AppendUnsigned<std::uint64_t>(arOutput, tMetadata.m_tRevision.size);
    const auto tModifiedNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(tMetadata.m_tRevision.modified.time_since_epoch()).count();
    AppendUnsigned<std::uint64_t>(arOutput, std::bit_cast<std::uint64_t>(static_cast<std::int64_t>(tModifiedNs)));
    AppendUnsigned<std::uint32_t>(arOutput, tMetadata.m_tRevision.permissions);
    AppendHash(arOutput, tMetadata.m_tRevision.content_sha256);
    AppendUnsigned<std::uint64_t>(arOutput, tMetadata.m_nContentSize);
    AppendHash(arOutput, tMetadata.m_tContentSha256);
    AppendUnsigned<std::uint32_t>(arOutput, static_cast<std::uint32_t>(tMetadata.m_sUri.size()));
    arOutput.insert(arOutput.end(),
                    reinterpret_cast<const std::byte *>(tMetadata.m_sUri.data()),
                    reinterpret_cast<const std::byte *>(tMetadata.m_sUri.data() + tMetadata.m_sUri.size()));
    AppendUnsigned<std::uint64_t>(arOutput, Fnv1a(arOutput));
    return arOutput;
}

EditorResult<CacheMetadata> DeserializeMetadata(std::span<const std::byte> arBytes)
{
    constexpr std::size_t nMinimum = arKMetadataMagic.size() + 4 * 4 + 8 + 8 + 4 + 32 + 8 + 32 + 4 + 8;
    if (arBytes.size() < nMinimum || !std::equal(arKMetadataMagic.begin(), arKMetadataMagic.end(), arBytes.begin()))
    {
        return EditorResult<CacheMetadata>::Failure(
            EditorStatus::Error(EditorErrc::CorruptCache, "Invalid editor cache metadata"));
    }
    const auto tPayload = arBytes.first(arBytes.size() - sizeof(std::uint64_t));
    std::size_t nChecksumCursor = tPayload.size();
    std::uint64_t nChecksum = 0;
    if (!ReadUnsigned(arBytes, nChecksumCursor, nChecksum) || nChecksum != Fnv1a(tPayload))
    {
        return EditorResult<CacheMetadata>::Failure(
            EditorStatus::Error(EditorErrc::CorruptCache, "Editor cache checksum mismatch"));
    }

    std::size_t nCursor = arKMetadataMagic.size();
    std::uint32_t nVersion = 0;
    std::uint32_t nDirty = 0;
    std::uint32_t nEncoding = 0;
    std::uint32_t nEol = 0;
    std::uint64_t nModifiedBits = 0;
    std::uint32_t nUriSize = 0;
    CacheMetadata tMetadata;
    if (!ReadUnsigned(tPayload, nCursor, nVersion) || nVersion != nKMetadataVersion ||
        !ReadUnsigned(tPayload, nCursor, nDirty) || nDirty > 1 || !ReadUnsigned(tPayload, nCursor, nEncoding) ||
        nEncoding > static_cast<std::uint32_t>(TextEncoding::Gb2312) || !ReadUnsigned(tPayload, nCursor, nEol) ||
        nEol > static_cast<std::uint32_t>(EolStyle::Mixed) ||
        !ReadUnsigned(tPayload, nCursor, tMetadata.m_tRevision.size) ||
        !ReadUnsigned(tPayload, nCursor, nModifiedBits) ||
        !ReadUnsigned(tPayload, nCursor, tMetadata.m_tRevision.permissions) ||
        !ReadHash(tPayload, nCursor, tMetadata.m_tRevision.content_sha256) ||
        !ReadUnsigned(tPayload, nCursor, tMetadata.m_nContentSize) ||
        !ReadHash(tPayload, nCursor, tMetadata.m_tContentSha256) || !ReadUnsigned(tPayload, nCursor, nUriSize) ||
        nUriSize == 0 || nUriSize > nKMaxMetadataBytes || tPayload.size() - nCursor != nUriSize)
    {
        return EditorResult<CacheMetadata>::Failure(
            EditorStatus::Error(EditorErrc::CorruptCache, "Malformed editor cache metadata"));
    }
    tMetadata.m_bDirty = nDirty != 0;
    tMetadata.m_tEncoding = static_cast<TextEncoding>(nEncoding);
    tMetadata.m_tEol = static_cast<EolStyle>(nEol);
    const auto tModifiedNs = std::bit_cast<std::int64_t>(nModifiedBits);
    tMetadata.m_tRevision.modified = std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds(tModifiedNs)));
    tMetadata.m_sUri.assign(reinterpret_cast<const char *>(tPayload.data() + nCursor), nUriSize);
    return EditorResult<CacheMetadata>::Success(std::move(tMetadata));
}

// 只在本地缓存I/O边界使用扩展路径；对外路径、恢复记录和URI仍保持原有逻辑形式。
// longPathAware还依赖系统LongPathsEnabled，显式前缀则不需要修改用户注册表。
std::filesystem::path NativeCachePath(const std::filesystem::path &sPath)
{
    auto tNative = sPath.lexically_normal();
    tNative.make_preferred();
    const auto &tText = tNative.native();
    if (!tNative.is_absolute() || tText.starts_with(L"\\\\?\\") || tText.starts_with(L"\\\\.\\"))
    {
        return tNative;
    }
    if (tText.starts_with(L"\\\\"))
    {
        return std::filesystem::path(L"\\\\?\\UNC\\" + tText.substr(2));
    }
    return std::filesystem::path(L"\\\\?\\" + tText);
}

template <class Buffer> EditorResult<Buffer> ReadLocalBuffer(const std::filesystem::path &sPath, std::size_t nMaximum)
{
    const auto tNative = NativeCachePath(sPath);
    std::error_code tError;
    const auto tSize = std::filesystem::file_size(tNative, tError);
    if (tError || tSize > nMaximum)
    {
        return EditorResult<Buffer>::Failure(
            EditorStatus::Error(tError ? EditorErrc::IoError : EditorErrc::CorruptCache,
                                tError ? "Cannot inspect editor cache" : "Editor cache file exceeds its limit"));
    }
    std::ifstream tInput(tNative, std::ios::binary);
    if (!tInput)
    {
        return EditorResult<Buffer>::Failure(IoError("Cannot open editor cache"));
    }
    Buffer tBytes;
    tBytes.resize(static_cast<std::size_t>(tSize));
    if (!tBytes.empty())
    {
        tInput.read(reinterpret_cast<char *>(tBytes.data()), static_cast<std::streamsize>(tBytes.size()));
    }
    if (!tInput || tInput.peek() != std::ifstream::traits_type::eof())
    {
        return EditorResult<Buffer>::Failure(IoError("Cannot read editor cache"));
    }
    return EditorResult<Buffer>::Success(std::move(tBytes));
}

EditorResult<std::vector<std::byte>> ReadLocalFile(const std::filesystem::path &sPath, std::size_t nMaximum)
{
    return ReadLocalBuffer<std::vector<std::byte>>(sPath, nMaximum);
}

EditorStatus WriteLocalAtomically(const std::filesystem::path &sPath, std::span<const std::byte> arBytes)
{
    const auto tNative = NativeCachePath(sPath);
    auto tPending = tNative;
    tPending += L".pending";
    {
        std::ofstream tOutput(tPending, std::ios::binary | std::ios::trunc);
        if (!tOutput)
        {
            return IoError("Cannot create editor cache");
        }
        if (!arBytes.empty())
        {
            tOutput.write(reinterpret_cast<const char *>(arBytes.data()), static_cast<std::streamsize>(arBytes.size()));
        }
        tOutput.flush();
        if (!tOutput)
        {
            tOutput.close();
            std::error_code tIgnored;
            std::filesystem::remove(tPending, tIgnored);
            return IoError("Cannot write editor cache");
        }
    }
    if (!MoveFileExW(tPending.c_str(), tNative.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        std::error_code tIgnored;
        std::filesystem::remove(tPending, tIgnored);
        return IoError("Cannot replace editor cache");
    }
    return EditorStatus::Ok();
}

EditorStatus RemoveCacheFile(const std::filesystem::path &sPath)
{
    if (sPath.empty())
    {
        return EditorStatus::Ok();
    }
    std::error_code tError;
    std::filesystem::remove(NativeCachePath(sPath), tError);
    return tError ? IoError("Cannot remove editor cache") : EditorStatus::Ok();
}

std::filesystem::path GenerationContentPath(const std::filesystem::path &sMetadataPath, const ContentHash &tHash)
{
    constexpr char chHex[] = "0123456789abcdef";
    std::string sSuffix;
    sSuffix.reserve(tHash.size() * 2);
    for (const auto tValue : tHash)
    {
        const auto tByte = std::to_integer<unsigned>(tValue);
        sSuffix.push_back(chHex[tByte >> 4]);
        sSuffix.push_back(chHex[tByte & 15]);
    }
    return sMetadataPath.parent_path() / (sMetadataPath.stem().string() + "." + sSuffix + ".content");
}

std::filesystem::path CommittedContentPath(const std::filesystem::path &sMetadataPath, const CacheMetadata &tMetadata)
{
    auto tPath = GenerationContentPath(sMetadataPath, tMetadata.m_tContentSha256);
    if (std::filesystem::exists(NativeCachePath(tPath)))
    {
        return tPath;
    }
    // 已有的未保存缓存不能丢弃；原布局仍经过内容大小及 SHA-256 验证后读取。
    auto tOriginal = sMetadataPath;
    tOriginal.replace_extension(L".content");
    return std::filesystem::exists(NativeCachePath(tOriginal)) ? tOriginal : tPath;
}

// 保存校验只需要摘要，固定 64 KiB 缓冲，不再累积整份远端文件。
// 保留完整读取与大小上限：不能用元数据或局部抽样替代冲突保护。
EditorResult<ContentHash> HashEndpoint(IFileEndpoint &tEndpoint, const FileUri &tUri, std::uint64_t nMaximum)
{
    struct TTooLarge
    {
    };
    try
    {
        auto tStream = tEndpoint.open_read(tUri);
        std::array<std::byte, 64 * 1024> arBuffer{};
        std::uint64_t nTotal{};
        auto tHash = HashWithFeed(
            [&](const auto &tUpdate)
            {
                for (;;)
                {
                    const auto tCount = tStream->read(arBuffer);
                    if (tCount == 0)
                    {
                        break;
                    }
                    if (tCount > arBuffer.size())
                    {
                        throw std::runtime_error("Endpoint returned an invalid read size");
                    }
                    if (tCount > nMaximum - nTotal)
                    {
                        throw TTooLarge{};
                    }
                    nTotal += tCount;
                    tUpdate(std::span<const std::byte>(arBuffer.data(), tCount));
                }
            });
        return EditorResult<ContentHash>::Success(tHash);
    }
    catch (const TTooLarge &)
    {
        return EditorResult<ContentHash>::Failure(
            EditorStatus::Error(EditorErrc::Unsupported, "Remote file exceeds editor limit"));
    }
    catch (const std::exception &tError)
    {
        return EditorResult<ContentHash>::Failure(IoError(tError.what()));
    }
}

EditorResult<std::vector<std::byte>> ReadEndpoint(IFileEndpoint &tEndpoint, const FileUri &tUri, std::uint64_t nMaximum)
{
    try
    {
        auto tStream = tEndpoint.open_read(tUri);
        std::vector<std::byte> arBytes;
        arBytes.reserve(static_cast<std::size_t>((std::min<std::uint64_t>)(nMaximum, 256 * 1024)));
        std::array<std::byte, 64 * 1024> arChunk{};
        for (;;)
        {
            const auto tRead = tStream->read(arChunk);
            if (tRead == 0)
            {
                break;
            }
            if (tRead > arChunk.size() || arBytes.size() > nMaximum - tRead)
            {
                return EditorResult<std::vector<std::byte>>::Failure(
                    EditorStatus::Error(EditorErrc::Unsupported, "Remote file exceeds editor limit"));
            }
            arBytes.insert(arBytes.end(), arChunk.begin(), arChunk.begin() + static_cast<std::ptrdiff_t>(tRead));
        }
        return EditorResult<std::vector<std::byte>>::Success(std::move(arBytes));
    }
    catch (const std::exception &tError)
    {
        return EditorResult<std::vector<std::byte>>::Failure(IoError(tError.what()));
    }
}

EditorResult<std::vector<std::byte>>
ReadEndpointProbe(IFileEndpoint &tEndpoint, const FileUri &tUri, std::size_t nMaximum)
{
    try
    {
        auto tStream = tEndpoint.open_read(tUri);
        std::vector<std::byte> arBytes(nMaximum);
        const auto tRead = tStream->read(arBytes);
        if (tRead > arBytes.size())
        {
            return EditorResult<std::vector<std::byte>>::Failure(IoError("Endpoint returned an invalid byte count"));
        }
        arBytes.resize(tRead);
        return EditorResult<std::vector<std::byte>>::Success(std::move(arBytes));
    }
    catch (const std::exception &tError)
    {
        return EditorResult<std::vector<std::byte>>::Failure(IoError(tError.what()));
    }
}

bool LooksBinary(std::span<const std::byte> arBytes)
{
    std::size_t nSuspicious = 0;
    for (const auto tItem : arBytes)
    {
        const auto tValue = std::to_integer<unsigned char>(tItem);
        if (tValue == 0)
        {
            return true;
        }
        if (tValue < 0x20 && tValue != '\t' && tValue != '\n' && tValue != '\r' && tValue != '\f' && tValue != '\b')
        {
            ++nSuspicious;
        }
    }
    return !arBytes.empty() && nSuspicious * 100 > arBytes.size();
}

bool IsValidUtf8(std::span<const std::byte> arBytes)
{
    std::size_t nIndex = 0;
    while (nIndex < arBytes.size())
    {
        const auto tLead = std::to_integer<unsigned char>(arBytes[nIndex]);
        if (tLead <= 0x7f)
        {
            ++nIndex;
            continue;
        }
        std::size_t nContinuation = 0;
        std::uint32_t nCodepoint = 0;
        std::uint32_t nMinimum = 0;
        if ((tLead & 0xe0) == 0xc0)
        {
            nContinuation = 1;
            nCodepoint = tLead & 0x1f;
            nMinimum = 0x80;
        }
        else if ((tLead & 0xf0) == 0xe0)
        {
            nContinuation = 2;
            nCodepoint = tLead & 0x0f;
            nMinimum = 0x800;
        }
        else if ((tLead & 0xf8) == 0xf0)
        {
            nContinuation = 3;
            nCodepoint = tLead & 0x07;
            nMinimum = 0x10000;
        }
        else
        {
            return false;
        }
        if (arBytes.size() - nIndex <= nContinuation)
        {
            return false;
        }
        for (std::size_t nOffset = 1; nOffset <= nContinuation; ++nOffset)
        {
            const auto tValue = std::to_integer<unsigned char>(arBytes[nIndex + nOffset]);
            if ((tValue & 0xc0) != 0x80)
            {
                return false;
            }
            nCodepoint = (nCodepoint << 6) | (tValue & 0x3f);
        }
        if (nCodepoint < nMinimum || nCodepoint > 0x10ffff || (nCodepoint >= 0xd800 && nCodepoint <= 0xdfff))
        {
            return false;
        }
        nIndex += nContinuation + 1;
    }
    return true;
}

struct TTextInfo
{
    TextEncoding m_tEncoding{TextEncoding::Unknown8Bit};
    EolStyle m_tEol{EolStyle::None};
    std::string text;
};

EolStyle DetectEol(std::string_view sText)
{
    std::size_t nLf = 0;
    std::size_t nCrlf = 0;
    std::size_t nCr = 0;
    for (std::size_t nIndex = 0; nIndex < sText.size(); ++nIndex)
    {
        if (sText[nIndex] == '\r')
        {
            if (nIndex + 1 < sText.size() && sText[nIndex + 1] == '\n')
            {
                ++nCrlf;
                ++nIndex;
            }
            else
            {
                ++nCr;
            }
        }
        else if (sText[nIndex] == '\n')
        {
            ++nLf;
        }
    }
    const int nStyles = (nLf != 0) + (nCrlf != 0) + (nCr != 0);
    if (nStyles == 0)
    {
        return EolStyle::None;
    }
    if (nStyles > 1)
    {
        return EolStyle::Mixed;
    }
    if (nCrlf != 0)
    {
        return EolStyle::CrLf;
    }
    if (nCr != 0)
    {
        return EolStyle::Cr;
    }
    return EolStyle::Lf;
}

TTextInfo InspectText(std::span<const std::byte> arBytes)
{
    constexpr std::array<std::byte, 3> arBom{std::byte{0xef}, std::byte{0xbb}, std::byte{0xbf}};
    const bool bHasBom = arBytes.size() >= arBom.size() && std::equal(arBom.begin(), arBom.end(), arBytes.begin());
    if (bHasBom)
    {
        arBytes = arBytes.subspan(arBom.size());
    }
    TTextInfo tResult;
    tResult.m_tEncoding =
        bHasBom ? TextEncoding::Utf8Bom : (IsValidUtf8(arBytes) ? TextEncoding::Utf8 : TextEncoding::Unknown8Bit);
    tResult.text.assign(reinterpret_cast<const char *>(arBytes.data()),
                        reinterpret_cast<const char *>(arBytes.data() + arBytes.size()));
    tResult.m_tEol = DetectEol(tResult.text);
    return tResult;
}

EditorResult<std::vector<std::byte>> Materialize(const std::string &sText, TextEncoding tEncoding)
{
    const auto tTooLarge = []
    {
        return EditorResult<std::vector<std::byte>>::Failure(
            EditorStatus::Error(EditorErrc::Unsupported, "Encoded file exceeds 20 MB"));
    };
    if (tEncoding != TextEncoding::Gb2312 &&
        sText.size() + (tEncoding == TextEncoding::Utf8Bom ? 3ULL : 0ULL) > RemoteEditorService::kEditableSizeLimit)
    {
        return tTooLarge();
    }
    std::vector<std::byte> arBytes;
    if (tEncoding == TextEncoding::Utf8Bom)
    {
        arBytes.insert(arBytes.end(), {std::byte{0xef}, std::byte{0xbb}, std::byte{0xbf}});
    }
    if (tEncoding == TextEncoding::Gb2312)
    {
        auto tEncoded = EncodeGb2312(sText);
        if (!tEncoded)
        {
            return EditorResult<std::vector<std::byte>>::Failure(
                EditorStatus::Error(EditorErrc::Unsupported, "Text contains characters not representable in GB2312"));
        }
        if (tEncoded->size() > RemoteEditorService::kEditableSizeLimit)
        {
            return tTooLarge();
        }
        arBytes.insert(arBytes.end(),
                       reinterpret_cast<const std::byte *>(tEncoded->data()),
                       reinterpret_cast<const std::byte *>(tEncoded->data() + tEncoded->size()));
        return EditorResult<std::vector<std::byte>>::Success(std::move(arBytes));
    }
    arBytes.insert(arBytes.end(),
                   reinterpret_cast<const std::byte *>(sText.data()),
                   reinterpret_cast<const std::byte *>(sText.data() + sText.size()));
    return EditorResult<std::vector<std::byte>>::Success(std::move(arBytes));
}

EditorResult<ConflictSnapshot> CaptureConflict(IFileEndpoint &tEndpoint,
                                               const FileUri &tUri,
                                               std::string sLocalText,
                                               const std::optional<FileStat> &tRemoteStat,
                                               const TextEncoding tPreferredEncoding)
{
    ConflictSnapshot tConflict;
    tConflict.local_text = std::move(sLocalText);
    if (!tRemoteStat)
    {
        tConflict.remote_missing = true;
        return EditorResult<ConflictSnapshot>::Success(std::move(tConflict));
    }

    tConflict.remote_revision = ToRevision(*tRemoteStat);
    tConflict.remote_too_large = tRemoteStat->size > RemoteEditorService::kEditableSizeLimit;
    if (tConflict.remote_too_large)
    {
        return EditorResult<ConflictSnapshot>::Success(std::move(tConflict));
    }

    auto tBytes = ReadEndpoint(tEndpoint, tUri, RemoteEditorService::kEditableSizeLimit);
    if (!tBytes)
    {
        return EditorResult<ConflictSnapshot>::Failure(tBytes.status());
    }
    tConflict.remote_revision = ToRevision(*tRemoteStat, Sha256(tBytes.value()));
    tConflict.remote_is_binary = LooksBinary(tBytes.value());
    if (!tConflict.remote_is_binary)
    {
        auto tInfo = InspectText(tBytes.value());
        if (tInfo.m_tEncoding == TextEncoding::Unknown8Bit && tPreferredEncoding == TextEncoding::Gb2312)
        {
            if (auto tDecoded = DecodeGb2312(tInfo.text))
            {
                tInfo.text = std::move(*tDecoded);
                tInfo.m_tEncoding = TextEncoding::Gb2312;
            }
        }
        tConflict.remote_text = std::move(tInfo.text);
        tConflict.remote_encoding = tInfo.m_tEncoding;
        tConflict.remote_eol = tInfo.m_tEol;
    }
    return EditorResult<ConflictSnapshot>::Success(std::move(tConflict));
}

bool IsDirectCacheChild(const std::filesystem::path &sCacheDir, const std::filesystem::path &sPath)
{
    return sPath.is_absolute() && sPath.lexically_normal().parent_path() == sCacheDir.lexically_normal();
}

EditorStatus RemoveCacheChild(const std::filesystem::path &sDirectory, const std::filesystem::path &sPath)
{
    // 空路径不能经replace_extension等操作变成cwd下的相对文件；所有清理均局限于
    // 创建文档时记录的缓存目录，不信任由待清理路径本身反推出来的父目录。
    if (sDirectory.empty() || !sDirectory.is_absolute() || !IsDirectCacheChild(sDirectory, sPath))
    {
        return IoError("Editor cache cleanup target is outside its cache directory");
    }
    return RemoveCacheFile(sPath);
}

EditorStatus RemoveBaselineCache(const std::filesystem::path &sDirectory,
                                 const std::filesystem::path &sMetadataPath,
                                 const std::filesystem::path &sCurrentContent,
                                 const std::optional<CacheMetadata> &tBaseline)
{
    if (!IsDirectCacheChild(sDirectory, sMetadataPath))
    {
        return IoError("Editor baseline identity is outside its cache directory");
    }
    auto tBaselinePath = sMetadataPath;
    tBaselinePath.replace_extension(L".baseline");
    // .baseline也是恢复入口，必须在删除原版正文前成功移除；它可能正被备份/杀毒占用。
    const auto tOriginal = tBaseline ? CommittedContentPath(sMetadataPath, *tBaseline) : std::filesystem::path{};
    if (auto tStatus = RemoveCacheChild(sDirectory, tBaselinePath); !tStatus)
    {
        return tStatus;
    }
    if (tBaseline && tOriginal != sCurrentContent)
    {
        if (auto tStatus = RemoveCacheChild(sDirectory, tOriginal); !tStatus)
        {
            // 原版正文没删成，保留内存身份让下一次清理仍能找到它；尽量恢复磁盘入口，
            // 使DiscardChanges失败后重新提交的dirty记录仍能恢复原版用于比较。
            (void)WriteLocalAtomically(tBaselinePath, SerializeMetadata(*tBaseline));
            return tStatus;
        }
    }
    return EditorStatus::Ok();
}

std::string TemporaryRemoteName()
{
    // PID/进程序号只在单机内唯一；独立客户端保存同一远端文件时必须使用随机身份。
    std::array<unsigned char, 16> arRandom{};
    if (BCryptGenRandom(
            nullptr, arRandom.data(), static_cast<ULONG>(arRandom.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
    {
        throw std::runtime_error("Cannot create a unique editor temporary identity");
    }
    constexpr char chDigits[] = "0123456789abcdef";
    // 不拼接原文件名，避免合法的255字节名称再加后缀后超过远端NAME_MAX。
    std::string sResult = ".SLink-";
    sResult.reserve(sResult.size() + arRandom.size() * 2 + 4);
    for (const auto tByte : arRandom)
    {
        sResult += chDigits[tByte >> 4];
        sResult += chDigits[tByte & 15];
    }
    sResult += ".tmp";
    return sResult;
}

void VerifyTemporaryContent(IFileEndpoint &tEndpoint, const FileUri &tUri, std::span<const std::byte> arExpected)
{
    // 固定64KiB缓冲读回，不缓存第二份文档；短写/同名临时内容被修改时绝不发布。
    // 这不是服务端条件替换，随机临时名仍是隔离正常客户端并发保存的关键。
    const auto tStat = tEndpoint.stat(tUri);
    if (tStat.kind != FileKind::Regular || tStat.size != arExpected.size())
    {
        throw std::runtime_error("Uploaded editor temporary file has an unexpected size");
    }
    const auto tHash = HashEndpoint(tEndpoint, tUri, RemoteEditorService::kEditableSizeLimit);
    if (!tHash || tHash.value() != Sha256(arExpected))
    {
        throw std::runtime_error("Uploaded editor temporary content could not be verified");
    }
}

} // namespace

// 文档对象同时维护远端基准修订和本地恢复缓存身份。dirty=true 时每次 UpdateText 都先
// 原子更新缓存，只有缓存成功才提交内存文本，确保异常退出后恢复内容不落后于 UI 状态。
struct RemoteDocument::Impl
{
    std::unique_ptr<DocumentCacheLease> m_pCacheLease;
    std::shared_ptr<IFileEndpoint> m_pEndpoint;
    FileUri m_tUri;
    DocumentMode m_tMode{DocumentMode::Editable};
    TextEncoding m_tEncoding{TextEncoding::Utf8};
    EolStyle m_tEol{EolStyle::None};
    mutable std::shared_ptr<const std::string> m_pText;
    ContentHash m_tCachedTextHash{};
    std::uint64_t m_nCachedTextSize{};
    RemoteRevision m_tBaseRevision;
    bool m_bDirty{};
    bool m_bClosed{};
    bool m_bCheckpointNeeded{true};
    std::filesystem::path m_sCacheDirectory;
    std::filesystem::path m_sCachePath;
    std::filesystem::path m_sMetadataPath;
    std::optional<CacheMetadata> m_tBaseline;

    EditorStatus EnsureText() const
    {
        if (m_pText)
        {
            return EditorStatus::Ok();
        }
        if (m_tMode != DocumentMode::Editable)
        {
            static const auto tEmpty = std::make_shared<const std::string>();
            m_pText = tEmpty;
            return EditorStatus::Ok();
        }
        if (m_bClosed || !IsDirectCacheChild(m_sCacheDirectory, m_sCachePath))
        {
            return IoError("Editor text snapshot is unavailable");
        }
        auto tBytes = ReadLocalBuffer<std::string>(m_sCachePath, RemoteEditorService::kInternalTextSizeLimit);
        if (!tBytes || tBytes.value().size() != m_nCachedTextSize || Sha256(tBytes.value()) != m_tCachedTextHash)
        {
            return EditorStatus::Error(EditorErrc::CorruptCache, "Local editor text snapshot is missing or corrupt");
        }
        // 直接把校验后的string移交共享快照，冷恢复不再同时分配vector与string两份正文。
        m_pText = std::make_shared<const std::string>(std::move(tBytes).value());
        return EditorStatus::Ok();
    }

    std::filesystem::path baseline_metadata_path() const
    {
        if (m_sMetadataPath.empty())
        {
            return {};
        }
        auto tPath = m_sMetadataPath;
        tPath.replace_extension(L".baseline");
        return tPath;
    }

    void LoadBaseline()
    {
        if (m_sMetadataPath.empty() || !IsDirectCacheChild(m_sCacheDirectory, m_sMetadataPath))
        {
            return;
        }
        auto tBytes = ReadLocalFile(baseline_metadata_path(), nKMaxMetadataBytes);
        if (!tBytes)
        {
            return;
        }
        auto tSaved = DeserializeMetadata(tBytes.value());
        if (tSaved && !tSaved.value().m_bDirty && tSaved.value().m_sUri == m_tUri.to_string())
        {
            m_tBaseline = std::move(tSaved).value();
        }
    }

    EditorStatus ClearBaseline()
    {
        if (m_sMetadataPath.empty())
        {
            m_tBaseline.reset();
            return EditorStatus::Ok();
        }
        if (!IsDirectCacheChild(m_sCacheDirectory, m_sMetadataPath))
        {
            return IoError("Editor cache identity is outside its cache directory");
        }
        if (!m_tBaseline)
        {
            LoadBaseline();
        }
        if (auto tStatus = RemoveBaselineCache(m_sCacheDirectory, m_sMetadataPath, m_sCachePath, m_tBaseline); !tStatus)
        {
            return tStatus;
        }
        m_tBaseline.reset();
        return EditorStatus::Ok();
    }

    EditorStatus RetainBaseline()
    {
        if (m_sMetadataPath.empty() || !IsDirectCacheChild(m_sCacheDirectory, m_sMetadataPath))
        {
            return IoError("Document has no valid editor cache identity");
        }
        if (m_tBaseline && m_tBaseline->m_tRevision.content_sha256 != m_tBaseRevision.content_sha256)
        {
            if (auto tStatus = ClearBaseline(); !tStatus)
            {
                return tStatus;
            }
        }
        if (m_tBaseline || m_bDirty)
        {
            return EditorStatus::Ok();
        }
        auto tOriginal = metadata();
        if (auto tStatus = WriteLocalAtomically(baseline_metadata_path(), SerializeMetadata(tOriginal)); !tStatus)
        {
            return tStatus;
        }
        // 仅保留已有不可变内容代次，不为每个文件长期复制一份内存正文。
        m_tBaseline = std::move(tOriginal);
        return EditorStatus::Ok();
    }

    bool MatchesBase(std::string_view sCurrent, TextEncoding tFormat) const
    {
        if (tFormat == TextEncoding::Gb2312)
        {
            auto tEncoded = EncodeGb2312(sCurrent);
            return tEncoded && tEncoded->size() == m_tBaseRevision.size &&
                   Sha256(*tEncoded) == m_tBaseRevision.content_sha256;
        }
        const bool bBom = tFormat == TextEncoding::Utf8Bom;
        if (sCurrent.size() + (bBom ? 3U : 0U) != m_tBaseRevision.size)
        {
            return false;
        }
        const auto tHash = HashWithFeed(
            [&](const auto &tUpdate)
            {
                constexpr std::array arPrefix{std::byte{0xef}, std::byte{0xbb}, std::byte{0xbf}};
                if (bBom)
                {
                    tUpdate(arPrefix);
                }
                tUpdate(
                    std::span<const std::byte>(reinterpret_cast<const std::byte *>(sCurrent.data()), sCurrent.size()));
            });
        return tHash == m_tBaseRevision.content_sha256;
    }

    CacheMetadata metadata() const
    {
        return {m_bDirty,
                m_tEncoding,
                m_tEol,
                m_tBaseRevision,
                static_cast<std::uint64_t>(m_pText->size()),
                Sha256(*m_pText),
                m_tUri.to_string()};
    }

    EditorStatus checkpoint()
    {
        if (!m_bCheckpointNeeded)
        {
            return EditorStatus::Ok();
        }
        if (m_sCachePath.empty() || m_sMetadataPath.empty())
        {
            return EditorStatus::Ok();
        }
        if (!IsDirectCacheChild(m_sCacheDirectory, m_sMetadataPath) ||
            !IsDirectCacheChild(m_sCacheDirectory, m_sCachePath))
        {
            return IoError("Editor cache identity is outside its cache directory");
        }
        if (auto tStatus = EnsureText(); !tStatus)
        {
            return tStatus;
        }
        const auto tContent =
            std::span<const std::byte>(reinterpret_cast<const std::byte *>(m_pText->data()), m_pText->size());
        // 内容使用不可变的、按哈希命名的代次文件。只有 .meta 的原子替换是提交点；
        // 新内容写完而元数据提交失败时，旧 .meta 仍能找到完整的旧代次。
        const auto tNextMetadata = metadata();
        const auto tNextContent = GenerationContentPath(m_sMetadataPath, tNextMetadata.m_tContentSha256);
        std::error_code tContentError;
        const bool bContentAlreadyCommitted =
            tNextContent == m_sCachePath &&
            std::filesystem::is_regular_file(NativeCachePath(tNextContent), tContentError) && !tContentError;
        if (!bContentAlreadyCommitted)
        {
            if (auto tStatus = WriteLocalAtomically(tNextContent, tContent); !tStatus)
            {
                return tStatus;
            }
        }
        const auto tMetadataBytes = SerializeMetadata(tNextMetadata);
        if (auto tStatus = WriteLocalAtomically(m_sMetadataPath, tMetadataBytes); !tStatus)
        {
            if (tNextContent != m_sCachePath)
            {
                (void)RemoveCacheChild(m_sCacheDirectory, tNextContent);
            }
            return tStatus;
        }
        const auto tPrevious = std::exchange(m_sCachePath, tNextContent);
        if (tPrevious != m_sCachePath &&
            (!m_tBaseline || tPrevious != CommittedContentPath(m_sMetadataPath, *m_tBaseline)))
        {
            (void)RemoveCacheChild(m_sCacheDirectory, tPrevious);
        }
        m_bCheckpointNeeded = false;
        m_tCachedTextHash = tNextMetadata.m_tContentSha256;
        m_nCachedTextSize = tNextMetadata.m_nContentSize;
        if (!m_bDirty)
        {
            (void)ClearBaseline();
        }
        return EditorStatus::Ok();
    }
};

RemoteDocument::RemoteDocument(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
RemoteDocument::~RemoteDocument()
{
    Close();
}
RemoteDocument::RemoteDocument(RemoteDocument &&) noexcept = default;
RemoteDocument &RemoteDocument::operator=(RemoteDocument &&tOther) noexcept
{
    if (this != &tOther)
    {
        Close();
        m_pImpl = std::move(tOther.m_pImpl);
    }
    return *this;
}

const FileUri &RemoteDocument::uri() const noexcept
{
    return m_pImpl->m_tUri;
}
DocumentMode RemoteDocument::mode() const noexcept
{
    return m_pImpl->m_tMode;
}
TextEncoding RemoteDocument::encoding() const noexcept
{
    return m_pImpl->m_tEncoding;
}
EolStyle RemoteDocument::eol() const noexcept
{
    return m_pImpl->m_tEol;
}
const std::string &RemoteDocument::text() const
{
    return *SharedText();
}
std::shared_ptr<const std::string> RemoteDocument::SharedText() const
{
    if (auto tStatus = m_pImpl->EnsureText(); !tStatus)
    {
        throw std::runtime_error(tStatus.message);
    }
    return m_pImpl->m_pText;
}
bool RemoteDocument::ReleaseCleanText() noexcept
{
    if (m_pImpl->m_bClosed || m_pImpl->m_tMode != DocumentMode::Editable || m_pImpl->m_bDirty ||
        m_pImpl->m_bCheckpointNeeded || !m_pImpl->m_pText || m_pImpl->m_sMetadataPath.empty())
    {
        return false;
    }
    m_pImpl->m_pText.reset();
    return true;
}
std::size_t RemoteDocument::resident_text_bytes() const noexcept
{
    return m_pImpl->m_pText ? m_pImpl->m_pText->capacity() : 0;
}
bool RemoteDocument::dirty() const noexcept
{
    return m_pImpl->m_bDirty;
}
const std::filesystem::path &RemoteDocument::cache_path() const noexcept
{
    return m_pImpl->m_sCachePath;
}

EditorResult<OriginalDocumentText> RemoteDocument::OriginalText() const
{
    if (m_pImpl->m_bClosed || m_pImpl->m_tMode != DocumentMode::Editable)
    {
        return EditorResult<OriginalDocumentText>::Failure(
            EditorStatus::Error(EditorErrc::Unsupported, "Document is not editable"));
    }
    if (!m_pImpl->m_bDirty)
    {
        if (auto tStatus = m_pImpl->EnsureText(); !tStatus)
        {
            return EditorResult<OriginalDocumentText>::Failure(std::move(tStatus));
        }
        return EditorResult<OriginalDocumentText>::Success({*m_pImpl->m_pText, m_pImpl->m_tEncoding});
    }
    if (!m_pImpl->m_tBaseline ||
        m_pImpl->m_tBaseline->m_tRevision.content_sha256 != m_pImpl->m_tBaseRevision.content_sha256)
    {
        return EditorResult<OriginalDocumentText>::Failure(
            EditorStatus::Error(EditorErrc::NotFound,
                                "This recovered draft has no original snapshot; it was not "
                                "compared with the current remote file"));
    }
    auto tBytes = ReadLocalBuffer<std::string>(CommittedContentPath(m_pImpl->m_sMetadataPath, *m_pImpl->m_tBaseline),
                                               RemoteEditorService::kInternalTextSizeLimit);
    if (!tBytes || tBytes.value().size() != m_pImpl->m_tBaseline->m_nContentSize ||
        Sha256(tBytes.value()) != m_pImpl->m_tBaseline->m_tContentSha256)
    {
        return EditorResult<OriginalDocumentText>::Failure(
            EditorStatus::Error(EditorErrc::CorruptCache, "Original snapshot is missing or corrupt"));
    }
    return EditorResult<OriginalDocumentText>::Success({std::move(tBytes).value(), m_pImpl->m_tBaseline->m_tEncoding});
}

EditorStatus RemoteDocument::RebindEndpoint(std::shared_ptr<IFileEndpoint> pEndpoint)
{
    if (m_pImpl->m_bClosed)
    {
        return EditorStatus::Error(EditorErrc::InvalidArgument, "Document is closed");
    }
    if (!pEndpoint || !pEndpoint->accepts(m_pImpl->m_tUri))
    {
        return EditorStatus::Error(EditorErrc::InvalidArgument,
                                   "Replacement endpoint does not accept the document URI");
    }
    if (!pEndpoint->available())
    {
        return EditorStatus::Error(EditorErrc::IoError, "Replacement endpoint is unavailable");
    }
    m_pImpl->m_pEndpoint = std::move(pEndpoint);
    return EditorStatus::Ok();
}

EditorStatus RemoteDocument::UpdateText(std::string sText, const std::optional<TextEncoding> tEncoding)
{
    if (m_pImpl->m_bClosed)
    {
        return EditorStatus::Error(EditorErrc::InvalidArgument, "Document is closed");
    }
    if (m_pImpl->m_tMode != DocumentMode::Editable)
    {
        return EditorStatus::Error(EditorErrc::Unsupported, "Document is read-only");
    }
    if (sText.size() > RemoteEditorService::kInternalTextSizeLimit)
    {
        return EditorStatus::Error(EditorErrc::Unsupported, "Internal text exceeds 40 MB");
    }
    if (auto tStatus = m_pImpl->EnsureText(); !tStatus)
    {
        return tStatus;
    }
    const auto tNextEncoding = tEncoding.value_or(m_pImpl->m_tEncoding);
    std::size_t nOutputSize = sText.size();
    if (tNextEncoding == TextEncoding::Gb2312 && tEncoding.has_value())
    {
        auto tEncoded = EncodeGb2312(sText);
        if (!tEncoded)
        {
            return EditorStatus::Error(EditorErrc::Unsupported, "Text contains characters not representable in GB2312");
        }
        nOutputSize = tEncoded->size();
    }
    else if (tNextEncoding != TextEncoding::Unknown8Bit &&
             !IsValidUtf8({reinterpret_cast<const std::byte *>(sText.data()), sText.size()}))
    {
        return EditorStatus::Error(EditorErrc::Unsupported, "Text is not valid UTF-8");
    }
    if (tNextEncoding == TextEncoding::Utf8Bom)
    {
        nOutputSize += 3;
    }
    // 显式切换编码时校验实际输出大小；普通编辑优先保住恢复副本，真正保存时
    // Materialize 会再次严格限制输出文件大小，绝不因此绕过远端的 20 MB 限制。
    if (tEncoding.has_value() && nOutputSize > RemoteEditorService::kEditableSizeLimit)
    {
        return EditorStatus::Error(EditorErrc::Unsupported, "Edited document exceeds 20 MB");
    }
    // 快照/当前正文已各占一份，回滚只需转移旧缓冲所有权，不再额外复制整份文件。
    if (!m_pImpl->m_bDirty && tNextEncoding == m_pImpl->m_tEncoding && sText == *m_pImpl->m_pText)
    {
        return m_pImpl->checkpoint();
    }
    const bool bNextDirty = !m_pImpl->MatchesBase(sText, tNextEncoding);
    if (m_pImpl->m_bDirty && bNextDirty && tNextEncoding == m_pImpl->m_tEncoding && sText == *m_pImpl->m_pText)
    {
        return m_pImpl->checkpoint();
    }
    if (bNextDirty)
    {
        if (auto tStatus = m_pImpl->RetainBaseline(); !tStatus)
        {
            return tStatus;
        }
    }
    // 先准备新版本；分配失败时不能先移走旧版本而把文档留在空正文状态。
    auto tNextText = std::make_shared<const std::string>(std::move(sText));
    auto tPrevious = std::move(m_pImpl->m_pText);
    const auto tPreviousEncoding = m_pImpl->m_tEncoding;
    const auto tPreviousEol = m_pImpl->m_tEol;
    const bool bPreviousDirty = m_pImpl->m_bDirty;
    const bool bPreviousCheckpointNeeded = m_pImpl->m_bCheckpointNeeded;
    m_pImpl->m_pText = std::move(tNextText);
    m_pImpl->m_tEncoding = tNextEncoding;
    m_pImpl->m_tEol = DetectEol(*m_pImpl->m_pText);
    m_pImpl->m_bDirty = bNextDirty;
    m_pImpl->m_bCheckpointNeeded = true;
    if (auto tStatus = m_pImpl->checkpoint(); !tStatus)
    {
        m_pImpl->m_pText = std::move(tPrevious);
        m_pImpl->m_tEncoding = tPreviousEncoding;
        m_pImpl->m_tEol = tPreviousEol;
        m_pImpl->m_bDirty = bPreviousDirty;
        m_pImpl->m_bCheckpointNeeded = bPreviousCheckpointNeeded;
        return tStatus;
    }
    return EditorStatus::Ok();
}

EditorResult<SaveResult> RemoteDocument::Save(const SaveMode tMode)
{
    // 步骤 1：只允许未关闭、可编辑且 dirty 的文档进入远端 I/O；干净文档仅补齐
    // 可能尚未提交的本地恢复元数据，避免无意义的 stat、下载和写回。
    if (m_pImpl->m_bClosed)
    {
        return EditorResult<SaveResult>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "Document is closed"));
    }
    if (m_pImpl->m_tMode != DocumentMode::Editable)
    {
        return EditorResult<SaveResult>::Failure(EditorStatus::Error(EditorErrc::Unsupported, "Document is read-only"));
    }
    if (!m_pImpl->m_bDirty)
    {
        // 远端写入成功而本地恢复元数据提交失败时，dirty已清除，但checkpoint仍待重试。
        // 再次保存只补齐本地提交，不重新上传，也不能把旧dirty恢复记录误报为已处理。
        if (auto tStatus = m_pImpl->checkpoint(); !tStatus)
        {
            return EditorResult<SaveResult>::Failure(std::move(tStatus));
        }
        return EditorResult<SaveResult>::Success({});
    }

    // 步骤 2：重新读取远端元数据。目标消失在普通保存模式下视为冲突而不是自动重建，
    // 用户明确选择覆盖后才允许继续。
    std::optional<FileStat> tRemoteStat;
    try
    {
        tRemoteStat = m_pImpl->m_pEndpoint->stat(m_pImpl->m_tUri);
    }
    catch (const std::exception &tStatError)
    {
        try
        {
            if (m_pImpl->m_pEndpoint->exists(m_pImpl->m_tUri))
            {
                return EditorResult<SaveResult>::Failure(IoError(tStatError.what()));
            }
            if (tMode == SaveMode::CheckForConflict)
            {
                auto tConflict = CaptureConflict(
                    *m_pImpl->m_pEndpoint, m_pImpl->m_tUri, *m_pImpl->m_pText, std::nullopt, m_pImpl->m_tEncoding);
                if (!tConflict)
                {
                    return EditorResult<SaveResult>::Failure(tConflict.status());
                }
                return EditorResult<SaveResult>::Success({SaveOutcome::Conflict, std::move(tConflict).value()});
            }
        }
        catch (const std::exception &tExistsError)
        {
            return EditorResult<SaveResult>::Failure(IoError(tExistsError.what()));
        }
    }

    // 步骤 3：用“大小 + mtime + 实际内容 SHA-256”比较打开时基准。哈希可发现大小和
    // mtime 被保留的远端改写；不一致时抓取远端快照交给 UI 决策，不覆盖用户外部修改。
    if (tMode == SaveMode::CheckForConflict && tRemoteStat)
    {
        bool bSameRevision = false;
        if (tRemoteStat->size <= RemoteEditorService::kEditableSizeLimit)
        {
            auto tHash = HashEndpoint(*m_pImpl->m_pEndpoint, m_pImpl->m_tUri, RemoteEditorService::kEditableSizeLimit);
            if (!tHash)
            {
                return EditorResult<SaveResult>::Failure(tHash.status());
            }
            bSameRevision = SameRevision(m_pImpl->m_tBaseRevision, *tRemoteStat, tHash.value());
        }
        if (!bSameRevision)
        {
            auto tConflict = CaptureConflict(
                *m_pImpl->m_pEndpoint, m_pImpl->m_tUri, *m_pImpl->m_pText, tRemoteStat, m_pImpl->m_tEncoding);
            if (!tConflict)
            {
                return EditorResult<SaveResult>::Failure(tConflict.status());
            }
            return EditorResult<SaveResult>::Success({SaveOutcome::Conflict, std::move(tConflict).value()});
        }
    }

    // 不直接截断远端原文件：先在同目录完整写入临时文件，恢复权限后再原子重命名。
    // 写入或连接中断时仅清理临时文件，原文件仍保持可用。
    auto tMaterialized = Materialize(*m_pImpl->m_pText, m_pImpl->m_tEncoding);
    if (!tMaterialized)
    {
        return EditorResult<SaveResult>::Failure(tMaterialized.status());
    }
    const auto &tBytes = tMaterialized.value();
    FileUri tTemporary;
    bool bTemporaryNamed{};
    try
    {
        tTemporary = m_pImpl->m_tUri.parent().joined(TemporaryRemoteName());
        bTemporaryNamed = true;
        // 步骤 4：完整写临时文件并关闭流，恢复原权限后执行同目录原子替换；替换成功
        // 再读取新修订作为下一次保存基准。
        auto tOutput = m_pImpl->m_pEndpoint->open_write(tTemporary, 0, true);
        tOutput->write(tBytes);
        tOutput->flush();
        tOutput.reset();
        VerifyTemporaryContent(*m_pImpl->m_pEndpoint, tTemporary, tBytes);
        if (m_pImpl->m_tBaseRevision.permissions != 0)
        {
            m_pImpl->m_pEndpoint->set_permissions(tTemporary, m_pImpl->m_tBaseRevision.permissions);
        }
        if (tMode == SaveMode::CheckForConflict)
        {
            // 上传可能耗时数秒：初检通过不表示原文件在最终替换时仍未变化。
            // 仅丢弃本次临时文件，保留外部新版本与本地 dirty/恢复缓存。
            std::optional<FileStat> tLatest;
            if (m_pImpl->m_pEndpoint->exists(m_pImpl->m_tUri))
            {
                tLatest = m_pImpl->m_pEndpoint->stat(m_pImpl->m_tUri);
            }
            bool bUnchanged = false;
            if (tLatest && tLatest->kind == FileKind::Regular &&
                tLatest->size <= RemoteEditorService::kEditableSizeLimit)
            {
                auto tCurrent =
                    HashEndpoint(*m_pImpl->m_pEndpoint, m_pImpl->m_tUri, RemoteEditorService::kEditableSizeLimit);
                if (!tCurrent)
                {
                    throw std::runtime_error(tCurrent.status().message);
                }
                bUnchanged = SameRevision(m_pImpl->m_tBaseRevision, *tLatest, tCurrent.value());
            }
            if (!bUnchanged)
            {
                auto tConflict = CaptureConflict(
                    *m_pImpl->m_pEndpoint, m_pImpl->m_tUri, *m_pImpl->m_pText, tLatest, m_pImpl->m_tEncoding);
                m_pImpl->m_pEndpoint->remove(tTemporary, false);
                if (!tConflict)
                {
                    return EditorResult<SaveResult>::Failure(tConflict.status());
                }
                return EditorResult<SaveResult>::Success({SaveOutcome::Conflict, std::move(tConflict).value()});
            }
        }
        m_pImpl->m_pEndpoint->rename(tTemporary, m_pImpl->m_tUri, true);
        m_pImpl->m_tBaseRevision = ToRevision(m_pImpl->m_pEndpoint->stat(m_pImpl->m_tUri), Sha256(tBytes));
    }
    catch (const std::exception &tError)
    {
        try
        {
            if (bTemporaryNamed && tTemporary.scheme() == m_pImpl->m_tUri.scheme() &&
                tTemporary.authority() == m_pImpl->m_tUri.authority() &&
                tTemporary.parent() == m_pImpl->m_tUri.parent() && m_pImpl->m_pEndpoint->exists(tTemporary))
            {
                m_pImpl->m_pEndpoint->remove(tTemporary, false);
            }
        }
        catch (...)
        {
        }
        return EditorResult<SaveResult>::Failure(IoError(tError.what()));
    }
    m_pImpl->m_bDirty = false;
    // 步骤 5：远端成功后把 dirty=false 写入恢复元数据。即使该本地 checkpoint 失败，
    // 也不重复上传，只把缓存错误返回给 UI 处理。
    m_pImpl->m_bCheckpointNeeded = true;
    if (auto tStatus = m_pImpl->checkpoint(); !tStatus)
    {
        return EditorResult<SaveResult>::Failure(std::move(tStatus));
    }
    return EditorResult<SaveResult>::Success({});
}

EditorResult<SaveResult> RemoteDocument::SaveAs(FileUri tTarget, const bool bReplaceExisting)
{
    if (auto tStatus = m_pImpl->EnsureText(); !tStatus)
    {
        return EditorResult<SaveResult>::Failure(std::move(tStatus));
    }
    if (m_pImpl->m_bClosed)
    {
        return EditorResult<SaveResult>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "Document is closed"));
    }
    if (m_pImpl->m_tMode != DocumentMode::Editable)
    {
        return EditorResult<SaveResult>::Failure(EditorStatus::Error(EditorErrc::Unsupported, "Document is read-only"));
    }
    if (!m_pImpl->m_pEndpoint->accepts(tTarget))
    {
        return EditorResult<SaveResult>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "Save As target is not accepted by this endpoint"));
    }
    if (tTarget == m_pImpl->m_tUri)
    {
        return Save(bReplaceExisting ? SaveMode::OverwriteRemote : SaveMode::CheckForConflict);
    }

    const auto tStem = CacheStem(tTarget);
    auto tTargetLease = DocumentCacheLease::Acquire(m_pImpl->m_pCacheLease->m_pRegistry, tStem);
    if (!tTargetLease)
    {
        return EditorResult<SaveResult>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "Save As target is already open in another document"));
    }
    const auto tTargetMetadata = m_pImpl->m_sMetadataPath.parent_path() / (tStem + ".meta");
    if (std::filesystem::exists(NativeCachePath(tTargetMetadata)))
    {
        auto tBytes = ReadLocalFile(tTargetMetadata, nKMaxMetadataBytes);
        auto tMetadata =
            tBytes ? DeserializeMetadata(tBytes.value()) : EditorResult<CacheMetadata>::Failure(tBytes.status());
        if (!tMetadata || tMetadata.value().m_bDirty)
        {
            return EditorResult<SaveResult>::Failure(
                EditorStatus::Error(EditorErrc::InvalidArgument, "Save As target has recovery data; open it first"));
        }
    }

    try
    {
        if (m_pImpl->m_pEndpoint->exists(tTarget))
        {
            const auto tTargetStat = m_pImpl->m_pEndpoint->stat(tTarget);
            if (tTargetStat.kind != FileKind::Regular)
            {
                return EditorResult<SaveResult>::Failure(
                    EditorStatus::Error(EditorErrc::InvalidArgument, "Save As target is not a regular file"));
            }
            if (!bReplaceExisting)
            {
                auto tConflict = CaptureConflict(
                    *m_pImpl->m_pEndpoint, tTarget, *m_pImpl->m_pText, tTargetStat, m_pImpl->m_tEncoding);
                if (!tConflict)
                {
                    return EditorResult<SaveResult>::Failure(tConflict.status());
                }
                return EditorResult<SaveResult>::Success({SaveOutcome::Conflict, std::move(tConflict).value()});
            }
        }
    }
    catch (const std::exception &tError)
    {
        return EditorResult<SaveResult>::Failure(IoError(tError.what()));
    }

    auto tMaterialized = Materialize(*m_pImpl->m_pText, m_pImpl->m_tEncoding);
    if (!tMaterialized)
    {
        return EditorResult<SaveResult>::Failure(tMaterialized.status());
    }
    const auto &tBytes = tMaterialized.value();
    FileStat tSavedStat;
    FileUri tTemporary;
    bool bTemporaryNamed{};
    try
    {
        tTemporary = tTarget.parent().joined(TemporaryRemoteName());
        bTemporaryNamed = true;
        auto tOutput = m_pImpl->m_pEndpoint->open_write(tTemporary, 0, true);
        tOutput->write(tBytes);
        tOutput->flush();
        tOutput.reset();
        VerifyTemporaryContent(*m_pImpl->m_pEndpoint, tTemporary, tBytes);
        if (m_pImpl->m_tBaseRevision.permissions != 0)
        {
            m_pImpl->m_pEndpoint->set_permissions(tTemporary, m_pImpl->m_tBaseRevision.permissions);
        }
        m_pImpl->m_pEndpoint->rename(tTemporary, tTarget, bReplaceExisting);
        tSavedStat = m_pImpl->m_pEndpoint->stat(tTarget);
    }
    catch (const std::exception &tError)
    {
        try
        {
            if (bTemporaryNamed && tTemporary.scheme() == tTarget.scheme() &&
                tTemporary.authority() == tTarget.authority() && tTemporary.parent() == tTarget.parent() &&
                m_pImpl->m_pEndpoint->exists(tTemporary))
            {
                m_pImpl->m_pEndpoint->remove(tTemporary, false);
            }
        }
        catch (...)
        {
        }
        return EditorResult<SaveResult>::Failure(IoError(tError.what()));
    }

    const auto tOldCachePath = m_pImpl->m_sCachePath;
    const auto tOldMetadataPath = m_pImpl->m_sMetadataPath;
    const auto tOldUri = m_pImpl->m_tUri;
    const auto tOldRevision = m_pImpl->m_tBaseRevision;
    const bool bOldDirty = m_pImpl->m_bDirty;
    const bool bOldCheckpointNeeded = m_pImpl->m_bCheckpointNeeded;
    auto tOldBaseline = std::exchange(m_pImpl->m_tBaseline, std::nullopt);
    const auto tCacheDir = tOldCachePath.parent_path();
    m_pImpl->m_tUri = std::move(tTarget);
    m_pImpl->m_tBaseRevision = ToRevision(tSavedStat, Sha256(tBytes));
    m_pImpl->m_bDirty = false;
    m_pImpl->m_sCachePath = tCacheDir / (tStem + ".content");
    m_pImpl->m_sMetadataPath = tCacheDir / (tStem + ".meta");
    m_pImpl->m_bCheckpointNeeded = true;
    if (auto tStatus = m_pImpl->checkpoint(); !tStatus)
    {
        // 远端可能已写入，但本地身份只有在新缓存完整落盘后才提交。
        m_pImpl->m_tUri = tOldUri;
        m_pImpl->m_tBaseRevision = tOldRevision;
        m_pImpl->m_bDirty = bOldDirty;
        m_pImpl->m_sCachePath = tOldCachePath;
        m_pImpl->m_sMetadataPath = tOldMetadataPath;
        m_pImpl->m_bCheckpointNeeded = bOldCheckpointNeeded;
        m_pImpl->m_tBaseline = std::move(tOldBaseline);
        return EditorResult<SaveResult>::Failure(std::move(tStatus));
    }
    m_pImpl->m_pCacheLease = std::move(tTargetLease);
    // 旧身份也遵循“先入口、后正文”。另存为已成功而旧meta被占用时，保留完整旧链，
    // 不能为了回收几份缓存留下下一次打开必定损坏的恢复入口。
    if (tOldMetadataPath != m_pImpl->m_sMetadataPath && RemoveCacheChild(m_pImpl->m_sCacheDirectory, tOldMetadataPath))
    {
        if (RemoveBaselineCache(m_pImpl->m_sCacheDirectory, tOldMetadataPath, tOldCachePath, tOldBaseline) &&
            tOldCachePath != m_pImpl->m_sCachePath)
        {
            (void)RemoveCacheChild(m_pImpl->m_sCacheDirectory, tOldCachePath);
        }
    }
    return EditorResult<SaveResult>::Success({});
}

EditorStatus RemoteDocument::Close()
{
    if (!m_pImpl || m_pImpl->m_bClosed)
    {
        return EditorStatus::Ok();
    }
    if (m_pImpl->m_tMode != DocumentMode::Editable)
    {
        // 只读探测不创建缓存正文/元数据，不能参与任何缓存删除。
        m_pImpl->m_bClosed = true;
        m_pImpl->m_pCacheLease.reset();
        return EditorStatus::Ok();
    }
    // 远端写入已成功但本地meta提交失败时，dirty可能已经清除。关闭/析构同样须先
    // 重试该提交，失败则保留原恢复入口、正文和baseline，不制造悬空恢复记录。
    if (auto tStatus = m_pImpl->checkpoint(); !tStatus)
    {
        return tStatus;
    }
    if (m_pImpl->m_bDirty)
    {
        m_pImpl->m_bClosed = true;
        m_pImpl->m_pCacheLease.reset();
        return EditorStatus::Ok();
    }
    // .meta是恢复入口，必须先移除。入口删除失败时一个正文都不删；入口已经删除后
    // 遗留无入口的缓存文件只占空间，不会误恢复为丢失正文的草稿。
    if (auto tStatus = RemoveCacheChild(m_pImpl->m_sCacheDirectory, m_pImpl->m_sMetadataPath); !tStatus)
    {
        return tStatus;
    }
    if (auto tStatus = m_pImpl->ClearBaseline(); !tStatus)
    {
        return tStatus;
    }
    if (auto tStatus = RemoveCacheChild(m_pImpl->m_sCacheDirectory, m_pImpl->m_sCachePath); !tStatus)
    {
        return tStatus;
    }
    m_pImpl->m_bClosed = true;
    m_pImpl->m_pCacheLease.reset();
    return EditorStatus::Ok();
}

EditorStatus RemoteDocument::DiscardChanges()
{
    if (!m_pImpl || m_pImpl->m_bClosed)
    {
        return EditorStatus::Ok();
    }
    const bool bWasDirty = m_pImpl->m_bDirty;
    m_pImpl->m_bDirty = false;
    const auto tStatus = Close();
    if (!tStatus)
    {
        m_pImpl->m_bDirty = bWasDirty;
        if (bWasDirty)
        {
            // 删除缓存只完成一半时，尽量恢复可供崩溃恢复的原始修改。
            m_pImpl->m_bCheckpointNeeded = true;
            (void)m_pImpl->checkpoint();
        }
    }
    return tStatus;
}

RemoteEditorService::RemoteEditorService(const storage::AppPaths &tPaths)
    : m_sCacheDir(tPaths.editor_cache_dir().lexically_normal()), m_pCacheRegistry(RegistryFor(m_sCacheDir))
{
}

EditorResult<std::unique_ptr<RemoteDocument>> RemoteEditorService::Open(std::shared_ptr<IFileEndpoint> pEndpoint,
                                                                        FileUri tUri) const
{
    if (!pEndpoint || !pEndpoint->available() || !pEndpoint->accepts(tUri))
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "Endpoint cannot open this URI"));
    }

    // 正常关闭未保存标签后再次打开，直接恢复本地修改；不覆盖服务器文件。
    // 在读取远端前检查，远端文件被删除时仍能取回自己的未保存内容。
    const auto tStem = CacheStem(tUri);
    const auto tMetadataPath = m_sCacheDir / (tStem + ".meta");
    if (std::filesystem::exists(NativeCachePath(tMetadataPath)))
    {
        auto tBytes = ReadLocalFile(tMetadataPath, nKMaxMetadataBytes);
        if (!tBytes)
        {
            return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(tBytes.status());
        }
        auto tMetadata = DeserializeMetadata(tBytes.value());
        if (!tMetadata)
        {
            return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(tMetadata.status());
        }
        if (tMetadata.value().m_sUri != tUri.to_string())
        {
            return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
                EditorStatus::Error(EditorErrc::CorruptCache, "Recovery metadata URI does not match"));
        }
        if (tMetadata.value().m_bDirty)
        {
            return Recover(pEndpoint,
                           {tUri,
                            CommittedContentPath(tMetadataPath, tMetadata.value()),
                            tMetadataPath,
                            tMetadata.value().m_tEncoding,
                            tMetadata.value().m_tEol,
                            tMetadata.value().m_tRevision});
        }
    }
    auto tLease = DocumentCacheLease::Acquire(m_pCacheRegistry, tStem);
    if (!tLease)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "Document is already open"));
    }

    FileStat tInitialStat;
    try
    {
        tInitialStat = pEndpoint->stat(tUri);
    }
    catch (const std::exception &tError)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(IoError(tError.what()));
    }
    if (tInitialStat.kind != FileKind::Regular)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "URI is not a regular file"));
    }

    auto tImpl = std::make_unique<RemoteDocument::Impl>();
    tImpl->m_sCacheDirectory = m_sCacheDir;
    tImpl->m_pCacheLease = std::move(tLease);
    tImpl->m_pEndpoint = std::move(pEndpoint);
    tImpl->m_tUri = std::move(tUri);
    tImpl->m_tBaseRevision = ToRevision(tInitialStat);

    if (tInitialStat.size > kEditableSizeLimit)
    {
        auto tProbe = ReadEndpointProbe(*tImpl->m_pEndpoint, tImpl->m_tUri, kBinaryProbeBytes);
        if (!tProbe)
        {
            return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(tProbe.status());
        }
        tImpl->m_tMode = LooksBinary(tProbe.value()) ? DocumentMode::ReadOnlyBinary : DocumentMode::ReadOnlyLarge;
        return EditorResult<std::unique_ptr<RemoteDocument>>::Success(
            std::unique_ptr<RemoteDocument>(new RemoteDocument(std::move(tImpl))));
    }

    auto tBytes = ReadEndpoint(*tImpl->m_pEndpoint, tImpl->m_tUri, kEditableSizeLimit);
    if (!tBytes)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(tBytes.status());
    }
    FileStat tFinalStat;
    try
    {
        tFinalStat = tImpl->m_pEndpoint->stat(tImpl->m_tUri);
    }
    catch (const std::exception &tError)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(IoError(tError.what()));
    }
    if (tImpl->m_tBaseRevision.size != tFinalStat.size || tImpl->m_tBaseRevision.modified != tFinalStat.modified ||
        tBytes.value().size() != tFinalStat.size)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            IoError("Remote file changed while it was being opened"));
    }
    tImpl->m_tBaseRevision = ToRevision(tFinalStat, Sha256(tBytes.value()));
    if (LooksBinary(tBytes.value()))
    {
        tImpl->m_tMode = DocumentMode::ReadOnlyBinary;
        return EditorResult<std::unique_ptr<RemoteDocument>>::Success(
            std::unique_ptr<RemoteDocument>(new RemoteDocument(std::move(tImpl))));
    }

    auto tInfo = InspectText(tBytes.value());
    tImpl->m_tEncoding = tInfo.m_tEncoding;
    tImpl->m_tEol = tInfo.m_tEol;
    tImpl->m_pText = std::make_shared<const std::string>(std::move(tInfo.text));
    tImpl->m_sCachePath = m_sCacheDir / (tStem + ".content");
    tImpl->m_sMetadataPath = m_sCacheDir / (tStem + ".meta");

    if (std::filesystem::exists(NativeCachePath(tImpl->m_sMetadataPath)))
    {
        auto tExisting = ReadLocalFile(tImpl->m_sMetadataPath, nKMaxMetadataBytes);
        if (!tExisting)
        {
            return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(tExisting.status());
        }
        auto tMetadata = DeserializeMetadata(tExisting.value());
        // 不把无法辨认的旧记录当成干净缓存覆盖。即使原内容还能人工取回，覆盖meta
        // 也会丢掉草稿入口；读取远端期间记录被外部改变时同样遵守此规则。
        if (!tMetadata || tMetadata.value().m_sUri != tImpl->m_tUri.to_string())
        {
            return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
                EditorStatus::Error(EditorErrc::CorruptCache, "Recovery metadata does not match"));
        }
        if (tMetadata.value().m_bDirty)
        {
            return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
                EditorStatus::Error(EditorErrc::InvalidArgument, "Unsaved recovery data exists for this remote file"));
        }
    }
    if (auto tStatus = tImpl->checkpoint(); !tStatus)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(std::move(tStatus));
    }
    return EditorResult<std::unique_ptr<RemoteDocument>>::Success(
        std::unique_ptr<RemoteDocument>(new RemoteDocument(std::move(tImpl))));
}

EditorResult<std::vector<RecoveryEntry>> RemoteEditorService::RecoverableDocuments() const
{
    std::vector<RecoveryEntry> arResult;
    std::error_code tError;
    for (const auto &tItem : std::filesystem::directory_iterator(NativeCachePath(m_sCacheDir), tError))
    {
        if (tError)
        {
            return EditorResult<std::vector<RecoveryEntry>>::Failure(IoError("Cannot enumerate editor recovery cache"));
        }
        if (!tItem.is_regular_file() || tItem.path().extension() != L".meta")
        {
            continue;
        }
        // 枚举使用原生前缀，但恢复记录继续返回逻辑目录下的路径，不能改变身份比较。
        const auto tMetadataPath = m_sCacheDir / tItem.path().filename();
        auto tLease = DocumentCacheLease::Acquire(m_pCacheRegistry, tMetadataPath.stem().string());
        if (!tLease)
        {
            continue; // 正在使用的缓存既不清理，也不重复恢复。
        }
        auto tBytes = ReadLocalFile(tMetadataPath, nKMaxMetadataBytes);
        if (!tBytes)
        {
            continue;
        }
        auto tMetadata = DeserializeMetadata(tBytes.value());
        if (!tMetadata)
        {
            continue;
        }
        auto tContentPath = CommittedContentPath(tMetadataPath, tMetadata.value());
        if (!tMetadata.value().m_bDirty)
        {
            // 元数据若被占用，整条缓存恢复链都保留，不能先删其正文再留下坏入口。
            if (auto tStatus = RemoveCacheChild(m_sCacheDir, tMetadataPath); !tStatus)
            {
                continue;
            }
            // 保存后崩溃可能只来得及提交干净 .meta，补清理同一 URI 的原版本指针。
            auto tBaselinePath = tMetadataPath;
            tBaselinePath.replace_extension(L".baseline");
            std::optional<CacheMetadata> tOldBaseline;
            if (auto tOldBytes = ReadLocalFile(tBaselinePath, nKMaxMetadataBytes); tOldBytes)
            {
                auto tOld = DeserializeMetadata(tOldBytes.value());
                if (tOld && !tOld.value().m_bDirty && tOld.value().m_sUri == tMetadata.value().m_sUri)
                {
                    tOldBaseline = std::move(tOld).value();
                }
            }
            if (!RemoveBaselineCache(m_sCacheDir, tMetadataPath, tContentPath, tOldBaseline))
            {
                continue;
            }
            (void)RemoveCacheChild(m_sCacheDir, tContentPath);
            continue;
        }
        if (!std::filesystem::is_regular_file(NativeCachePath(tContentPath), tError) || tError)
        {
            tError.clear();
            continue;
        }
        auto tContent = ReadLocalFile(tContentPath, kInternalTextSizeLimit);
        if (!tContent || tContent.value().size() != tMetadata.value().m_nContentSize ||
            Sha256(tContent.value()) != tMetadata.value().m_tContentSha256)
        {
            continue;
        }
        try
        {
            arResult.push_back({FileUri::parse(tMetadata.value().m_sUri),
                                std::move(tContentPath),
                                tMetadataPath,
                                tMetadata.value().m_tEncoding,
                                tMetadata.value().m_tEol,
                                tMetadata.value().m_tRevision});
        }
        catch (...)
        {
        }
    }
    if (tError)
    {
        return EditorResult<std::vector<RecoveryEntry>>::Failure(IoError("Cannot enumerate editor recovery cache"));
    }
    return EditorResult<std::vector<RecoveryEntry>>::Success(std::move(arResult));
}

EditorResult<std::unique_ptr<RemoteDocument>> RemoteEditorService::Recover(std::shared_ptr<IFileEndpoint> pEndpoint,
                                                                           const RecoveryEntry &tEntry) const
{
    if (!pEndpoint || !pEndpoint->available() || !pEndpoint->accepts(tEntry.uri) ||
        !IsDirectCacheChild(m_sCacheDir, tEntry.content_path) ||
        !IsDirectCacheChild(m_sCacheDir, tEntry.metadata_path) ||
        tEntry.metadata_path.stem().string() != CacheStem(tEntry.uri) ||
        tEntry.content_path.extension() != L".content" || tEntry.metadata_path.extension() != L".meta")
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "Invalid recovery entry"));
    }
    auto tLease = DocumentCacheLease::Acquire(m_pCacheRegistry, tEntry.metadata_path.stem().string());
    if (!tLease)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            EditorStatus::Error(EditorErrc::InvalidArgument, "Document is already open"));
    }
    auto tMetadataBytes = ReadLocalFile(tEntry.metadata_path, nKMaxMetadataBytes);
    if (!tMetadataBytes)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(tMetadataBytes.status());
    }
    auto tMetadata = DeserializeMetadata(tMetadataBytes.value());
    if (!tMetadata || !tMetadata.value().m_bDirty || tMetadata.value().m_sUri != tEntry.uri.to_string())
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            EditorStatus::Error(EditorErrc::CorruptCache, "Recovery metadata does not match"));
    }
    if (tEntry.content_path != CommittedContentPath(tEntry.metadata_path, tMetadata.value()))
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            EditorStatus::Error(EditorErrc::CorruptCache, "Recovery content generation does not match"));
    }
    auto tContent = ReadLocalFile(tEntry.content_path, kInternalTextSizeLimit);
    if (!tContent || tContent.value().size() != tMetadata.value().m_nContentSize ||
        Sha256(tContent.value()) != tMetadata.value().m_tContentSha256)
    {
        return EditorResult<std::unique_ptr<RemoteDocument>>::Failure(
            EditorStatus::Error(EditorErrc::CorruptCache, "Recovery content is corrupt"));
    }

    auto tImpl = std::make_unique<RemoteDocument::Impl>();
    tImpl->m_sCacheDirectory = m_sCacheDir;
    tImpl->m_pCacheLease = std::move(tLease);
    tImpl->m_pEndpoint = std::move(pEndpoint);
    tImpl->m_tUri = tEntry.uri;
    tImpl->m_tEncoding = tMetadata.value().m_tEncoding;
    tImpl->m_tEol = tMetadata.value().m_tEol;
    tImpl->m_tBaseRevision = tMetadata.value().m_tRevision;
    tImpl->m_bDirty = true;
    tImpl->m_sCachePath = tEntry.content_path;
    tImpl->m_sMetadataPath = tEntry.metadata_path;
    tImpl->LoadBaseline();
    // 内容和元数据刚经哈希校验，关闭时无需再次写入同一份已提交恢复记录。
    tImpl->m_bCheckpointNeeded = false;
    tImpl->m_pText = std::make_shared<const std::string>(reinterpret_cast<const char *>(tContent.value().data()),
                                                         tContent.value().size());
    tImpl->m_tCachedTextHash = tMetadata.value().m_tContentSha256;
    tImpl->m_nCachedTextSize = tMetadata.value().m_nContentSize;
    return EditorResult<std::unique_ptr<RemoteDocument>>::Success(
        std::unique_ptr<RemoteDocument>(new RemoteDocument(std::move(tImpl))));
}

} // namespace SLink::editor
