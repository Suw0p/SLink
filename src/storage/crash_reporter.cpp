// 便携崩溃转储实现：使用进程级异常过滤器生成受路径约束的 minidump，并避免在异常
// 路径中进行不必要的复杂分配或访问应用其他子系统。
#include "storage/crash_reporter.h"

#ifndef _WIN32
#error CrashReporter is a Windows-only implementation
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <DbgHelp.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cwchar>
#include <mutex>
#include <string_view>

namespace SLink::storage
{
namespace
{

constexpr std::size_t nKMaximumCrashDirectoryCharacters = 32767;
constexpr unsigned int nKMaximumCreateAttempts = 16;

std::mutex g_tInstallMutex;
std::atomic<unsigned> g_nSensitiveOperations{0};
SRWLOCK g_tSensitiveDumpLock = SRWLOCK_INIT;
thread_local unsigned g_nSensitiveDepth = 0;
std::array<wchar_t, nKMaximumCrashDirectoryCharacters + 1> g_arCrashDirectory{};
std::array<wchar_t, nKMaximumCrashDirectoryCharacters + 96> g_arDumpPath{};
std::size_t g_nCrashDirectoryLength = 0;
std::atomic<bool> g_bInstalled{false};
std::atomic<bool> g_bHandlingException{false};
std::atomic<std::uint32_t> g_nDumpSequence{0};
LPTOP_LEVEL_EXCEPTION_FILTER g_tPreviousFilter = nullptr;
HANDLE g_hLogsDirectoryHandle = INVALID_HANDLE_VALUE;
HANDLE g_hCrashDirectoryHandle = INVALID_HANDLE_VALUE;

bool EqualPath(const std::filesystem::path &sLeft, const std::filesystem::path &sRight)
{
    const std::wstring sLeftText = sLeft.lexically_normal().wstring();
    const std::wstring sRightText = sRight.lexically_normal().wstring();
    return CompareStringOrdinal(sLeftText.data(),
                                static_cast<int>(sLeftText.size()),
                                sRightText.data(),
                                static_cast<int>(sRightText.size()),
                                TRUE) == CSTR_EQUAL;
}

HANDLE OpenSecuredDirectory(const std::filesystem::path &sDirectory) noexcept
{
    HANDLE hHandle = CreateFileW(sDirectory.c_str(),
                                 FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr,
                                 OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                 nullptr);
    if (hHandle == INVALID_HANDLE_VALUE)
    {
        return INVALID_HANDLE_VALUE;
    }

    FILE_ATTRIBUTE_TAG_INFO tTagInformation{};
    if (GetFileInformationByHandleEx(
            hHandle, FileAttributeTagInfo, &tTagInformation, static_cast<DWORD>(sizeof(tTagInformation))) == FALSE ||
        (tTagInformation.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (tTagInformation.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    {
        CloseHandle(hHandle);
        return INVALID_HANDLE_VALUE;
    }
    return hHandle;
}

CrashTimestamp CurrentUtcTimestamp() noexcept
{
    SYSTEMTIME tCurrent{};
    GetSystemTime(&tCurrent);
    return CrashTimestamp{tCurrent.wYear,
                          tCurrent.wMonth,
                          tCurrent.wDay,
                          tCurrent.wHour,
                          tCurrent.wMinute,
                          tCurrent.wSecond,
                          tCurrent.wMilliseconds};
}

int FormatDumpFileName(const CrashTimestamp &tTimestamp,
                       std::uint32_t nProcessId,
                       std::uint32_t nSequence,
                       wchar_t *pOutput,
                       std::size_t nOutputCharacters) noexcept
{
    if (pOutput == nullptr || nOutputCharacters == 0)
    {
        return -1;
    }
    return swprintf_s(pOutput,
                      nOutputCharacters,
                      L"SLink-crash-%04u%02u%02u-%02u%02u%02u-%03u-p%lu-s%lu.dmp",
                      static_cast<unsigned int>(tTimestamp.year),
                      static_cast<unsigned int>(tTimestamp.month),
                      static_cast<unsigned int>(tTimestamp.day),
                      static_cast<unsigned int>(tTimestamp.hour),
                      static_cast<unsigned int>(tTimestamp.minute),
                      static_cast<unsigned int>(tTimestamp.second),
                      static_cast<unsigned int>(tTimestamp.millisecond),
                      static_cast<unsigned long>(nProcessId),
                      static_cast<unsigned long>(nSequence));
}

bool BuildDumpPathInPlace(const CrashTimestamp &tTimestamp,
                          std::uint32_t nProcessId,
                          std::uint32_t nSequence,
                          wchar_t *pOutput,
                          std::size_t nOutputCharacters) noexcept
{
    if (pOutput == nullptr || nOutputCharacters == 0 || g_nCrashDirectoryLength == 0 ||
        g_nCrashDirectoryLength >= nOutputCharacters)
    {
        return false;
    }

    std::wmemcpy(pOutput, g_arCrashDirectory.data(), g_nCrashDirectoryLength);
    std::size_t nOffset = g_nCrashDirectoryLength;
    if (pOutput[nOffset - 1] != L'\\' && pOutput[nOffset - 1] != L'/')
    {
        if (nOffset + 1 >= nOutputCharacters)
        {
            return false;
        }
        pOutput[nOffset++] = L'\\';
    }

    const int nWritten =
        FormatDumpFileName(tTimestamp, nProcessId, nSequence, pOutput + nOffset, nOutputCharacters - nOffset);
    return nWritten > 0 && nOffset + static_cast<std::size_t>(nWritten) < nOutputCharacters;
}

LONG WINAPI WriteUnhandledExceptionDump(EXCEPTION_POINTERS *pExceptionPointers) noexcept
{
    if (SensitiveOperationScope::Active() || !g_bInstalled.load(std::memory_order_acquire) ||
        g_bHandlingException.exchange(true, std::memory_order_acq_rel))
    {
        return EXCEPTION_EXECUTE_HANDLER;
    }
    // 原子计数用于快速跳过；try-lock 关闭检查后另一线程开始解密的竞态窗口。
    // 绝不等待可能正是崩溃线程持有的锁；转储进行中，新敏感操作在构造边界等待。
    if (!TryAcquireSRWLockExclusive(&g_tSensitiveDumpLock))
    {
        return EXCEPTION_EXECUTE_HANDLER;
    }
    struct TDumpLock
    {
        ~TDumpLock()
        {
            ReleaseSRWLockExclusive(&g_tSensitiveDumpLock);
        }
    } tDumpLock;

    // 跨线程 lease 仅在构造时短暂持有 shared 锁。它可能在上面的快速检查之后、
    // 当前 exclusive 锁取得之前建立，因此必须在真正读取进程内存前再次检查计数。
    if (SensitiveOperationScope::Active())
    {
        return EXCEPTION_EXECUTE_HANDLER;
    }

    const DWORD nProcessId = GetCurrentProcessId();
    HANDLE hDumpFile = INVALID_HANDLE_VALUE;

    for (unsigned int nAttempt = 0; nAttempt < nKMaximumCreateAttempts; ++nAttempt)
    {
        const auto tSequence = g_nDumpSequence.fetch_add(1, std::memory_order_relaxed);
        if (!BuildDumpPathInPlace(CurrentUtcTimestamp(),
                                  static_cast<std::uint32_t>(nProcessId),
                                  tSequence,
                                  g_arDumpPath.data(),
                                  g_arDumpPath.size()))
        {
            break;
        }

        hDumpFile =
            CreateFileW(g_arDumpPath.data(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hDumpFile != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS)
        {
            break;
        }
    }

    if (hDumpFile != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION tExceptionInformation{};
        tExceptionInformation.ThreadId = GetCurrentThreadId();
        tExceptionInformation.ExceptionPointers = pExceptionPointers;
        tExceptionInformation.ClientPointers = FALSE;

        const auto tDumpType =
            static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
        const BOOL bWroteDump = MiniDumpWriteDump(GetCurrentProcess(),
                                                  nProcessId,
                                                  hDumpFile,
                                                  tDumpType,
                                                  pExceptionPointers != nullptr ? &tExceptionInformation : nullptr,
                                                  nullptr,
                                                  nullptr);
        if (bWroteDump != FALSE)
        {
            FlushFileBuffers(hDumpFile);
        }
        CloseHandle(hDumpFile);

        // A partial dump is misleading. This is the same validated portable
        // path used for creation; no alternate path is ever attempted.
        if (bWroteDump == FALSE)
        {
            DeleteFileW(g_arDumpPath.data());
        }
    }

    return EXCEPTION_EXECUTE_HANDLER;
}

} // namespace

SensitiveOperationScope::SensitiveOperationScope() noexcept
{
    if (g_nSensitiveDepth++ == 0)
    {
        AcquireSRWLockShared(&g_tSensitiveDumpLock);
    }
    g_nSensitiveOperations.fetch_add(1, std::memory_order_seq_cst);
}
SensitiveOperationScope::~SensitiveOperationScope()
{
    g_nSensitiveOperations.fetch_sub(1, std::memory_order_seq_cst);
    if (--g_nSensitiveDepth == 0)
    {
        ReleaseSRWLockShared(&g_tSensitiveDumpLock);
    }
}
bool SensitiveOperationScope::Active() noexcept
{
    return g_nSensitiveOperations.load(std::memory_order_seq_cst) != 0;
}

SensitiveDataLease::SensitiveDataLease() noexcept
{
    // Scope 已经持有当前线程的 shared 锁。SRW 不支持递归；若有 writer 等待，再次
    // AcquireShared 可能自锁，因此嵌套时直接增加同一个进程计数。
    if (g_nSensitiveDepth != 0)
    {
        g_nSensitiveOperations.fetch_add(1, std::memory_order_seq_cst);
        return;
    }
    AcquireSRWLockShared(&g_tSensitiveDumpLock);
    g_nSensitiveOperations.fetch_add(1, std::memory_order_seq_cst);
    ReleaseSRWLockShared(&g_tSensitiveDumpLock);
}

SensitiveDataLease::~SensitiveDataLease()
{
    // 不释放构造线程的任何锁或 TLS 深度；跨线程销毁只终结进程级敏感生存期。
    g_nSensitiveOperations.fetch_sub(1, std::memory_order_seq_cst);
}

StorageStatus CrashReporter::Install(const AppPaths &tPaths)
{
    const auto &tCrashDirectory = tPaths.crash_dir();
    if (tCrashDirectory.empty() || !tCrashDirectory.is_absolute() || !tPaths.ContainsInternalPath(tCrashDirectory) ||
        !EqualPath(tCrashDirectory.parent_path(), tPaths.logs_dir()))
    {
        return StorageStatus::Error(StorageErrc::invalid_argument,
                                    L"Crash directory is outside the portable application directory");
    }

    std::error_code tError;
    const auto tAttributes = GetFileAttributesW(tCrashDirectory.c_str());
    if (tAttributes == INVALID_FILE_ATTRIBUTES || (tAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (tAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    {
        return StorageStatus::Error(StorageErrc::io_error,
                                    L"Portable crash path must be an existing non-reparse directory: " +
                                        tCrashDirectory.wstring());
    }

    const auto tCanonicalDirectory = std::filesystem::weakly_canonical(tCrashDirectory, tError);
    if (tError || !tPaths.ContainsInternalPath(tCanonicalDirectory))
    {
        return StorageStatus::Error(StorageErrc::io_error, L"Portable crash directory could not be resolved safely");
    }

    const std::wstring sDirectoryText = tCanonicalDirectory.wstring();
    if (sDirectoryText.empty() || sDirectoryText.size() > nKMaximumCrashDirectoryCharacters)
    {
        return StorageStatus::Error(StorageErrc::invalid_argument, L"Portable crash directory path is too long");
    }

    std::lock_guard tLock(g_tInstallMutex);
    if (g_bInstalled.load(std::memory_order_acquire))
    {
        const std::wstring_view sInstalledDirectory(g_arCrashDirectory.data(), g_nCrashDirectoryLength);
        if (CompareStringOrdinal(sInstalledDirectory.data(),
                                 static_cast<int>(sInstalledDirectory.size()),
                                 sDirectoryText.data(),
                                 static_cast<int>(sDirectoryText.size()),
                                 TRUE) == CSTR_EQUAL)
        {
            return StorageStatus::Ok();
        }
        return StorageStatus::Error(StorageErrc::invalid_argument,
                                    L"Crash reporter is already installed for another directory");
    }

    // Keep both ancestors without FILE_SHARE_DELETE for the lifetime of the
    // filter. This prevents logs or logs/crash from being renamed and replaced
    // with a junction after validation but before an exception occurs.
    HANDLE hLogsDirectoryHandle = OpenSecuredDirectory(tPaths.logs_dir());
    if (hLogsDirectoryHandle == INVALID_HANDLE_VALUE)
    {
        return StorageStatus::Error(StorageErrc::io_error, L"Cannot secure the portable logs directory");
    }
    HANDLE hCrashDirectoryHandle = OpenSecuredDirectory(tCanonicalDirectory);
    if (hCrashDirectoryHandle == INVALID_HANDLE_VALUE)
    {
        CloseHandle(hLogsDirectoryHandle);
        return StorageStatus::Error(StorageErrc::io_error, L"Cannot secure the portable crash directory");
    }

    std::fill(g_arCrashDirectory.begin(), g_arCrashDirectory.end(), L'\0');
    std::copy(sDirectoryText.begin(), sDirectoryText.end(), g_arCrashDirectory.begin());
    g_nCrashDirectoryLength = sDirectoryText.size();
    g_nDumpSequence.store(0, std::memory_order_release);
    g_bHandlingException.store(false, std::memory_order_release);
    std::fill(g_arDumpPath.begin(), g_arDumpPath.end(), L'\0');
    g_hLogsDirectoryHandle = hLogsDirectoryHandle;
    g_hCrashDirectoryHandle = hCrashDirectoryHandle;
    g_tPreviousFilter = SetUnhandledExceptionFilter(&WriteUnhandledExceptionDump);
    g_bInstalled.store(true, std::memory_order_release);
    return StorageStatus::Ok();
}

void CrashReporter::Uninstall() noexcept
{
    std::lock_guard tLock(g_tInstallMutex);
    if (!g_bInstalled.exchange(false, std::memory_order_acq_rel))
    {
        return;
    }
    SetUnhandledExceptionFilter(g_tPreviousFilter);
    g_tPreviousFilter = nullptr;
    if (g_hCrashDirectoryHandle != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_hCrashDirectoryHandle);
        g_hCrashDirectoryHandle = INVALID_HANDLE_VALUE;
    }
    if (g_hLogsDirectoryHandle != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_hLogsDirectoryHandle);
        g_hLogsDirectoryHandle = INVALID_HANDLE_VALUE;
    }
    g_bHandlingException.store(false, std::memory_order_release);
    g_nCrashDirectoryLength = 0;
    std::fill(g_arCrashDirectory.begin(), g_arCrashDirectory.end(), L'\0');
    std::fill(g_arDumpPath.begin(), g_arDumpPath.end(), L'\0');
}

bool CrashReporter::IsInstalled() noexcept
{
    return g_bInstalled.load(std::memory_order_acquire);
}

std::wstring
CrashReporter::BuildDumpFileName(const CrashTimestamp &tTimestamp, std::uint32_t nProcessId, std::uint32_t nSequence)
{
    std::array<wchar_t, 128> arFilename{};
    const int nWritten = FormatDumpFileName(tTimestamp, nProcessId, nSequence, arFilename.data(), arFilename.size());
    if (nWritten <= 0)
    {
        return {};
    }
    return std::wstring(arFilename.data(), static_cast<std::size_t>(nWritten));
}

std::filesystem::path CrashReporter::BuildDumpPath(const AppPaths &tPaths,
                                                   const CrashTimestamp &tTimestamp,
                                                   std::uint32_t nProcessId,
                                                   std::uint32_t nSequence)
{
    return tPaths.crash_dir() / BuildDumpFileName(tTimestamp, nProcessId, nSequence);
}

bool CrashReporter::IsAllowedDumpPath(const AppPaths &tPaths, const std::filesystem::path &sCandidate)
{
    if (sCandidate.empty() || !sCandidate.is_absolute() || sCandidate.extension() != L".dmp" ||
        !EqualPath(sCandidate.parent_path(), tPaths.crash_dir()) || !tPaths.ContainsInternalPath(sCandidate))
    {
        return false;
    }

    const auto tFilename = sCandidate.filename().wstring();
    constexpr std::wstring_view sPrefix = L"SLink-crash-";
    return tFilename.size() > sPrefix.size() && tFilename.compare(0, sPrefix.size(), sPrefix) == 0;
}

} // namespace SLink::storage
