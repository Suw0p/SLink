// 便携目录解析与写入探测实现，所有内部路径以模块文件目录为信任根，并验证重解析点
// 不会把数据写出应用目录。
#include "storage/app_paths.h"

#ifndef _WIN32
#error AppPaths is a Windows-only implementation
#endif

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <system_error>
#include <vector>

namespace SLink::storage
{
namespace
{

std::wstring Widen(const std::string &sText)
{
    return std::wstring(sText.begin(), sText.end());
}

bool EqualPathComponent(const std::filesystem::path &sLeft, const std::filesystem::path &sRight)
{
    const auto tLeftText = sLeft.wstring();
    const auto tRightText = sRight.wstring();
    return CompareStringOrdinal(tLeftText.data(),
                                static_cast<int>(tLeftText.size()),
                                tRightText.data(),
                                static_cast<int>(tRightText.size()),
                                TRUE) == CSTR_EQUAL;
}

bool PathWithin(const std::filesystem::path &sParent, const std::filesystem::path &sCandidate)
{
    std::error_code tParentError;
    std::error_code tCandidateError;
    const auto tResolvedParent = std::filesystem::weakly_canonical(sParent, tParentError);
    const auto tResolvedCandidate = std::filesystem::weakly_canonical(sCandidate, tCandidateError);
    if (tParentError || tCandidateError)
    {
        return false;
    }
    auto tParentPart = tResolvedParent.begin();
    auto tCandidatePart = tResolvedCandidate.begin();
    for (; tParentPart != tResolvedParent.end(); ++tParentPart, ++tCandidatePart)
    {
        if (tCandidatePart == tResolvedCandidate.end() || !EqualPathComponent(*tParentPart, *tCandidatePart))
        {
            return false;
        }
    }
    return true;
}

std::wstring WindowsErrorMessage(const wchar_t *pOperation, DWORD nError)
{
    wchar_t *pSystemMessage = nullptr;
    const DWORD length =
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr,
                       nError,
                       0,
                       reinterpret_cast<wchar_t *>(&pSystemMessage),
                       0,
                       nullptr);
    std::wstring sMessage(pOperation);
    sMessage.append(L": ");
    if (length != 0 && pSystemMessage != nullptr)
    {
        sMessage.append(pSystemMessage, length);
        LocalFree(pSystemMessage);
    }
    else
    {
        sMessage.append(L"Windows error ");
        sMessage.append(std::to_wstring(nError));
    }
    while (!sMessage.empty() && (sMessage.back() == L'\r' || sMessage.back() == L'\n'))
    {
        sMessage.pop_back();
    }
    return sMessage;
}

StorageStatus EnsureDirectory(const std::filesystem::path &sPath)
{
    std::error_code tError;
    if (std::filesystem::exists(sPath, tError))
    {
        if (tError)
        {
            return StorageStatus::Error(StorageErrc::io_error, Widen(tError.message()));
        }
        if (!std::filesystem::is_directory(sPath, tError) || tError)
        {
            return StorageStatus::Error(StorageErrc::io_error,
                                        L"Required portable data path is not a directory: " + sPath.wstring());
        }
        return StorageStatus::Ok();
    }

    std::filesystem::create_directories(sPath, tError);
    if (tError)
    {
        const auto tDetail = Widen(tError.message());
        return StorageStatus::Error(StorageErrc::io_error,
                                    L"Cannot create portable data directory " + sPath.wstring() + L": " + tDetail);
    }
    return StorageStatus::Ok();
}

StorageStatus ProbeWritable(const std::filesystem::path &sDirectory)
{
    static std::atomic<unsigned long> nSequence{0};
    const auto tProbeName = L".SLink-write-probe-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                            std::to_wstring(nSequence.fetch_add(1, std::memory_order_relaxed));
    const auto tProbePath = sDirectory / tProbeName;

    HANDLE hFile = CreateFileW(tProbePath.c_str(),
                               GENERIC_WRITE,
                               0,
                               nullptr,
                               CREATE_NEW,
                               FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY,
                               nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        return StorageStatus::Error(
            StorageErrc::io_error,
            WindowsErrorMessage((L"Portable directory is not writable: " + sDirectory.wstring()).c_str(),
                                GetLastError()));
    }

    constexpr std::byte tProbeByte{0x53};
    DWORD nWritten = 0;
    const bool bWriteOk = WriteFile(hFile, &tProbeByte, sizeof(tProbeByte), &nWritten, nullptr) != FALSE &&
                          nWritten == sizeof(tProbeByte) && FlushFileBuffers(hFile) != FALSE;
    const DWORD nWriteError = bWriteOk ? ERROR_SUCCESS : GetLastError();
    CloseHandle(hFile);

    if (!DeleteFileW(tProbePath.c_str()))
    {
        return StorageStatus::Error(
            StorageErrc::io_error,
            WindowsErrorMessage(L"Cannot remove portable directory write probe", GetLastError()));
    }
    if (!bWriteOk)
    {
        return StorageStatus::Error(StorageErrc::io_error,
                                    WindowsErrorMessage(L"Cannot write portable directory probe", nWriteError));
    }
    return StorageStatus::Ok();
}

StorageResult<std::filesystem::path> CurrentExecutablePath()
{
    std::vector<wchar_t> arBuffer(512);
    for (;;)
    {
        const DWORD nCopied = GetModuleFileNameW(nullptr, arBuffer.data(), static_cast<DWORD>(arBuffer.size()));
        if (nCopied == 0)
        {
            return StorageResult<std::filesystem::path>::Failure(StorageStatus::Error(
                StorageErrc::io_error, WindowsErrorMessage(L"GetModuleFileNameW failed", GetLastError())));
        }
        if (nCopied < arBuffer.size() - 1)
        {
            return StorageResult<std::filesystem::path>::Success(
                std::filesystem::path(std::wstring_view(arBuffer.data(), nCopied)));
        }
        if (arBuffer.size() >= 32768)
        {
            return StorageResult<std::filesystem::path>::Failure(
                StorageStatus::Error(StorageErrc::io_error, L"Executable path exceeds the Windows path limit"));
        }
        arBuffer.resize((std::min)(arBuffer.size() * 2, static_cast<std::size_t>(32768)));
    }
}

} // namespace

StorageResult<AppPaths> AppPaths::InitializeForCurrentExecutable()
{
    auto tExecutable = CurrentExecutablePath();
    if (!tExecutable)
    {
        return StorageResult<AppPaths>::Failure(tExecutable.status());
    }
    return InitializeFromExecutablePath(std::move(tExecutable).value());
}

StorageResult<AppPaths> AppPaths::InitializeFromExecutablePath(const std::filesystem::path &sExecutablePath)
{
    if (sExecutablePath.empty() || !sExecutablePath.is_absolute() || sExecutablePath.filename().empty())
    {
        return StorageResult<AppPaths>::Failure(StorageStatus::Error(
            StorageErrc::invalid_argument, L"Executable path must be an absolute path containing a filename"));
    }

    AppPaths tPaths;
    tPaths.m_sExecutablePath = sExecutablePath.lexically_normal();
    tPaths.m_sApplicationDir = tPaths.m_sExecutablePath.parent_path();
    tPaths.m_sDataDir = tPaths.m_sApplicationDir / L"data";
    tPaths.m_sCacheDir = tPaths.m_sApplicationDir / L"cache";
    tPaths.m_sEditorCacheDir = tPaths.m_sCacheDir / L"editor";
    tPaths.m_sLogsDir = tPaths.m_sApplicationDir / L"logs";
    tPaths.m_sCrashDir = tPaths.m_sLogsDir / L"crash";

    const std::array arDirectories{
        tPaths.m_sDataDir,
        tPaths.m_sCacheDir,
        tPaths.m_sEditorCacheDir,
        tPaths.m_sLogsDir,
        tPaths.m_sCrashDir,
    };
    for (const auto &tDirectory : arDirectories)
    {
        // Validate the nearest existing parent before creating anything. This
        // prevents an existing junction such as cache\ -> another drive from
        // causing create_directories(cache\editor) to write outside the
        // portable application tree before we reject it.
        if (!PathWithin(tPaths.m_sApplicationDir, tDirectory))
        {
            return StorageResult<AppPaths>::Failure(StorageStatus::Error(
                StorageErrc::io_error,
                L"Portable data directory resolves outside the executable directory: " + tDirectory.wstring()));
        }
        if (auto tStatus = EnsureDirectory(tDirectory); !tStatus)
        {
            return StorageResult<AppPaths>::Failure(std::move(tStatus));
        }
        if (!PathWithin(tPaths.m_sApplicationDir, tDirectory))
        {
            return StorageResult<AppPaths>::Failure(StorageStatus::Error(
                StorageErrc::io_error,
                L"Portable data directory resolves outside the executable directory: " + tDirectory.wstring()));
        }
    }
    for (const auto &tDirectory : arDirectories)
    {
        if (auto tStatus = ProbeWritable(tDirectory); !tStatus)
        {
            return StorageResult<AppPaths>::Failure(std::move(tStatus));
        }
    }
    return StorageResult<AppPaths>::Success(std::move(tPaths));
}

bool AppPaths::ContainsInternalPath(const std::filesystem::path &sPath) const
{
    if (sPath.empty() || !sPath.is_absolute())
    {
        return false;
    }
    return PathWithin(m_sApplicationDir, sPath);
}

} // namespace SLink::storage
