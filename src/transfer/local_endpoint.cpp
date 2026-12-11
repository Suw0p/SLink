// Windows 本地文件端点实现：长路径、Unicode、目录枚举、流式读写及递归文件操作。
#include "transfer/local_endpoint.hpp"

#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#endif

namespace SLink::transfer
{
namespace
{

std::filesystem::path NativePath(const FileUri &tUri)
{
    if (!tUri.is_local())
    {
        throw std::invalid_argument("LocalEndpoint received a non-local URI");
    }
#ifdef _WIN32
    if (tUri.path() == "/")
    {
        throw std::invalid_argument("The virtual local root is not a filesystem directory");
    }
    const auto &tText = tUri.path();
    const int nSize =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, tText.data(), static_cast<int>(tText.size()), nullptr, 0);
    if (nSize <= 0)
    {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Invalid UTF-8 local path");
    }
    std::wstring sWide(static_cast<std::size_t>(nSize), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, tText.data(), static_cast<int>(tText.size()), sWide.data(), nSize);
    return std::filesystem::path(sWide);
#else
    return std::filesystem::path(uri.path());
#endif
}

std::string Utf8Name(const std::filesystem::path &sPath)
{
#ifdef _WIN32
    const auto tWide = sPath.filename().wstring();
    const int nSize = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, tWide.data(), static_cast<int>(tWide.size()), nullptr, 0, nullptr, nullptr);
    if (nSize <= 0)
    {
        throw std::system_error(
            static_cast<int>(GetLastError()), std::system_category(), "Cannot encode local filename as UTF-8");
    }
    std::string sText(static_cast<std::size_t>(nSize), '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        tWide.data(),
                        static_cast<int>(tWide.size()),
                        sText.data(),
                        nSize,
                        nullptr,
                        nullptr);
    return sText;
#else
    return path.filename().string();
#endif
}

const std::string &LocalOwnerName()
{
    static const std::string sOwner = []
    {
#ifdef _WIN32
        std::wstring sValue(1024, L'\0');
        DWORD nCount = static_cast<DWORD>(sValue.size());
        if (GetUserNameW(sValue.data(), &nCount) != FALSE && nCount > 1)
        {
            sValue.resize(static_cast<std::size_t>(nCount - 1));
        }
        else
        {
            nCount = GetEnvironmentVariableW(L"USERNAME", sValue.data(), static_cast<DWORD>(sValue.size()));
            if (nCount == 0 || nCount >= sValue.size())
            {
                return std::string{};
            }
            sValue.resize(nCount);
        }
        const int nSize = WideCharToMultiByte(CP_UTF8,
                                              WC_ERR_INVALID_CHARS,
                                              sValue.data(),
                                              static_cast<int>(sValue.size()),
                                              nullptr,
                                              0,
                                              nullptr,
                                              nullptr);
        if (nSize <= 0)
        {
            return std::string{};
        }
        std::string sResult(static_cast<std::size_t>(nSize), '\0');
        WideCharToMultiByte(CP_UTF8,
                            WC_ERR_INVALID_CHARS,
                            sValue.data(),
                            static_cast<int>(sValue.size()),
                            sResult.data(),
                            nSize,
                            nullptr,
                            nullptr);
        return sResult;
#else
        return std::string{};
#endif
    }();
    return sOwner;
}

std::vector<DirectoryEntry> LocalRoots(const FileUri &tDirectory)
{
    (void)tDirectory;
#ifdef _WIN32
    const DWORD nRequired = GetLogicalDriveStringsW(0, nullptr);
    if (nRequired == 0)
    {
        throw std::system_error(
            static_cast<int>(GetLastError()), std::system_category(), "Cannot enumerate local drives");
    }
    std::wstring sDrives(nRequired, L'\0');
    if (GetLogicalDriveStringsW(nRequired, sDrives.data()) == 0)
    {
        throw std::system_error(
            static_cast<int>(GetLastError()), std::system_category(), "Cannot enumerate local drives");
    }
    std::vector<DirectoryEntry> arResult;
    for (const wchar_t *pDrive = sDrives.c_str(); *pDrive != L'\0'; pDrive += std::wcslen(pDrive) + 1)
    {
        std::wstring_view sValue(pDrive);
        if (sValue.size() < 2)
        {
            continue;
        }
        std::string sName;
        sName += static_cast<char>(std::toupper(static_cast<unsigned char>(sValue[0])));
        sName += ':';
        auto tUri = FileUri::local(sName + "/");
        FileStat tStat{FileKind::Directory, 0, {}, 0};
        tStat.owner = LocalOwnerName();
        arResult.push_back({sName, std::move(tUri), std::move(tStat)});
    }
    return arResult;
#else
    return {};
#endif
}

FileStat MakeStat(const std::filesystem::path &sPath)
{
    std::error_code tError;
    const auto tStatus = std::filesystem::symlink_status(sPath, tError);
    if (tError)
    {
        throw std::system_error(tError, "Cannot stat local path");
    }

    FileStat tResult;
    if (std::filesystem::is_regular_file(tStatus))
    {
        tResult.kind = FileKind::Regular;
        tResult.size = std::filesystem::file_size(sPath, tError);
        if (tError)
        {
            throw std::system_error(tError, "Cannot get local file size");
        }
    }
    else if (std::filesystem::is_directory(tStatus))
    {
        tResult.kind = FileKind::Directory;
    }
    else if (std::filesystem::is_symlink(tStatus))
    {
        tResult.kind = FileKind::Symlink;
    }
    tResult.permissions = static_cast<std::uint32_t>(tStatus.permissions());
    tResult.owner = LocalOwnerName();

    const auto tChanged = std::filesystem::last_write_time(sPath, tError);
    if (!tError)
    {
        // 使用固定纪元转换，不能用两次 now() 估算时钟偏移，否则同一文件的
        // 连续 stat 会产生纳秒级抖动，被编辑器误判为外部修改。
        tResult.modified = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            std::chrono::clock_cast<std::chrono::system_clock>(tChanged));
    }
    return tResult;
}

class LocalReadStream final : public IReadStream
{
public:
    LocalReadStream(const std::filesystem::path &sPath, const std::uint64_t nOffset)
        : m_tStream(sPath, std::ios::binary)
    {
        if (!m_tStream)
        {
            throw std::runtime_error("Cannot open local file for reading");
        }
        m_tStream.seekg(static_cast<std::streamoff>(nOffset));
        if (!m_tStream)
        {
            throw std::runtime_error("Cannot seek local input file");
        }
    }

    std::size_t read(std::span<std::byte> arOutput) override
    {
        m_tStream.read(reinterpret_cast<char *>(arOutput.data()), static_cast<std::streamsize>(arOutput.size()));
        if (m_tStream.bad())
        {
            throw std::runtime_error("Cannot read local file");
        }
        return static_cast<std::size_t>(m_tStream.gcount());
    }

private:
    std::ifstream m_tStream;
};

class LocalWriteStream final : public IWriteStream
{
public:
    LocalWriteStream(const std::filesystem::path &sPath, const std::uint64_t nOffset, const bool bTruncate)
    {
        if (bTruncate)
        {
            m_tStream.open(sPath, std::ios::binary | std::ios::out | std::ios::trunc);
        }
        else
        {
            m_tStream.open(sPath, std::ios::binary | std::ios::in | std::ios::out);
            if (!m_tStream)
            {
                m_tStream.clear();
                m_tStream.open(sPath, std::ios::binary | std::ios::out);
                m_tStream.close();
                m_tStream.open(sPath, std::ios::binary | std::ios::in | std::ios::out);
            }
        }
        if (!m_tStream)
        {
            throw std::runtime_error("Cannot open local file for writing");
        }
        m_tStream.seekp(static_cast<std::streamoff>(nOffset));
        if (!m_tStream)
        {
            throw std::runtime_error("Cannot seek local output file");
        }
    }

    void write(std::span<const std::byte> arInput) override
    {
        m_tStream.write(reinterpret_cast<const char *>(arInput.data()), static_cast<std::streamsize>(arInput.size()));
        if (!m_tStream)
        {
            throw std::runtime_error("Cannot write local file");
        }
    }

    void flush() override
    {
        m_tStream.flush();
        if (!m_tStream)
        {
            throw std::runtime_error("Cannot flush local file");
        }
    }

private:
    std::fstream m_tStream;
};

} // namespace

bool LocalEndpoint::accepts(const FileUri &tUri) const noexcept
{
    return tUri.is_local();
}

std::vector<DirectoryEntry> LocalEndpoint::list(const FileUri &tDirectory)
{
#ifdef _WIN32
    if (tDirectory.path() == "/")
    {
        return LocalRoots(tDirectory);
    }
#endif
    const auto tRoot = NativePath(tDirectory);
    std::vector<DirectoryEntry> arResult;
    for (const auto &tEntry : std::filesystem::directory_iterator(tRoot))
    {
        const auto tName = Utf8Name(tEntry.path());
        auto tStat = MakeStat(tEntry.path());
        bool bHidden = false;
#ifdef _WIN32
        const DWORD nAttributes = GetFileAttributesW(tEntry.path().c_str());
        bHidden = nAttributes != INVALID_FILE_ATTRIBUTES && (nAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
#endif
        arResult.push_back({tName, tDirectory.joined(tName), std::move(tStat), bHidden});
    }
    std::ranges::sort(arResult,
                      [](const DirectoryEntry &tLeft, const DirectoryEntry &tRight)
                      {
                          if (tLeft.stat.kind != tRight.stat.kind)
                          {
                              return tLeft.stat.kind == FileKind::Directory;
                          }
                          return tLeft.name < tRight.name;
                      });
    return arResult;
}

FileStat LocalEndpoint::stat(const FileUri &tUri)
{
#ifdef _WIN32
    if (tUri.path() == "/")
    {
        return {FileKind::Directory, 0, {}, 0};
    }
#endif
    return MakeStat(NativePath(tUri));
}

bool LocalEndpoint::exists(const FileUri &tUri)
{
#ifdef _WIN32
    if (tUri.path() == "/")
    {
        return true;
    }
#endif
    std::error_code tError;
    const bool bResult = std::filesystem::exists(NativePath(tUri), tError);
    if (tError)
    {
        throw std::system_error(tError, "Cannot query local path");
    }
    return bResult;
}

std::unique_ptr<IReadStream> LocalEndpoint::open_read(const FileUri &tUri, const std::uint64_t nOffset)
{
    return std::make_unique<LocalReadStream>(NativePath(tUri), nOffset);
}

bool LocalEndpoint::equivalent(const FileUri &tLeft, const FileUri &tRight)
{
    if (!accepts(tLeft) || !accepts(tRight))
    {
        return false;
    }
    std::error_code tError;
    const bool bResult = std::filesystem::equivalent(NativePath(tLeft), NativePath(tRight), tError);
    if (tError && tError != std::errc::no_such_file_or_directory)
    {
        throw std::system_error(tError, "Cannot compare local file identities");
    }
    return !tError && bResult;
}

FileUri LocalEndpoint::canonical(const FileUri &tUri)
{
    const auto tUtf8 = std::filesystem::weakly_canonical(NativePath(tUri)).u8string();
    return FileUri::local(std::string(reinterpret_cast<const char *>(tUtf8.data()), tUtf8.size()));
}

std::unique_ptr<IWriteStream>
LocalEndpoint::open_write(const FileUri &tUri, const std::uint64_t nOffset, const bool bTruncate)
{
    return std::make_unique<LocalWriteStream>(NativePath(tUri), nOffset, bTruncate);
}

void LocalEndpoint::rename(const FileUri &tFrom, const FileUri &tTo, const bool bReplace)
{
    auto tSource = NativePath(tFrom);
    auto tTarget = NativePath(tTo);
    // 替换由内核在同一次重命名中提交。源不存在、目标被占用或权限不足时，
    // 原目标必须保持原样，绝不能先 remove_all 再尝试 rename。
    if (!MoveFileExW(
            tSource.c_str(), tTarget.c_str(), MOVEFILE_WRITE_THROUGH | (bReplace ? MOVEFILE_REPLACE_EXISTING : 0)))
    {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Cannot rename local path");
    }
}

void LocalEndpoint::remove(const FileUri &tUri, const bool bRecursive)
{
    if (bRecursive)
    {
        std::filesystem::remove_all(NativePath(tUri));
    }
    else if (!std::filesystem::remove(NativePath(tUri)))
    {
        throw std::runtime_error("Local path does not exist");
    }
}

void LocalEndpoint::mkdir(const FileUri &tUri, const bool bRecursive)
{
    const bool bCreated = bRecursive ? std::filesystem::create_directories(NativePath(tUri))
                                     : std::filesystem::create_directory(NativePath(tUri));
    if (!bCreated && (!bRecursive || !std::filesystem::is_directory(NativePath(tUri))))
    {
        throw std::runtime_error("Cannot create local directory");
    }
}

void LocalEndpoint::set_permissions(const FileUri &tUri, const std::uint32_t nPermissions)
{
    std::error_code tError;
    std::filesystem::permissions(NativePath(tUri),
                                 static_cast<std::filesystem::perms>(nPermissions),
                                 std::filesystem::perm_options::replace,
                                 tError);
    if (tError)
    {
        throw std::system_error(tError, "Cannot set local file permissions");
    }
}

} // namespace SLink::transfer
