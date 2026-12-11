// SFTP Adapter 到统一 IFileEndpoint 的薄封装，集中验证 server-id、路径和连接可用性。
#include "transfer/sftp_endpoint.hpp"

#include <stdexcept>

namespace SLink::transfer
{

SftpEndpoint::SftpEndpoint(std::shared_ptr<ISftpAdapter> pAdapter) : m_pAdapter(std::move(pAdapter))
{
    if (!m_pAdapter)
    {
        throw std::invalid_argument("SftpEndpoint requires an injected adapter");
    }
    if (m_pAdapter->server_id().empty())
    {
        throw std::invalid_argument("SFTP adapter requires a server id");
    }
}

bool SftpEndpoint::accepts(const FileUri &tUri) const noexcept
{
    return tUri.is_sftp() && tUri.authority() == m_pAdapter->server_id();
}

bool SftpEndpoint::available() const noexcept
{
    return m_pAdapter->connected();
}

void SftpEndpoint::require_available(const FileUri &tUri) const
{
    if (!accepts(tUri))
    {
        throw std::invalid_argument("SftpEndpoint received a URI for another server");
    }
    if (!available())
    {
        throw std::runtime_error("SFTP session is not connected");
    }
}

std::vector<DirectoryEntry> SftpEndpoint::list(const FileUri &tDirectory)
{
    require_available(tDirectory);
    auto tResult = m_pAdapter->list(tDirectory.path());
    // Adapters may leave URI construction to this endpoint.
    for (auto &tEntry : tResult)
    {
        ValidateFileName(tEntry.name);
        tEntry.uri = tDirectory.joined(tEntry.name);
    }
    return tResult;
}

FileStat SftpEndpoint::stat(const FileUri &tUri)
{
    require_available(tUri);
    return m_pAdapter->stat(tUri.path());
}

bool SftpEndpoint::exists(const FileUri &tUri)
{
    require_available(tUri);
    return m_pAdapter->exists(tUri.path());
}

std::unique_ptr<IReadStream> SftpEndpoint::open_read(const FileUri &tUri, const std::uint64_t nOffset)
{
    require_available(tUri);
    return m_pAdapter->open_read(tUri.path(), nOffset);
}

std::unique_ptr<IWriteStream>
SftpEndpoint::open_write(const FileUri &tUri, const std::uint64_t nOffset, const bool bTruncate)
{
    require_available(tUri);
    return m_pAdapter->open_write(tUri.path(), nOffset, bTruncate);
}

void SftpEndpoint::rename(const FileUri &tFrom, const FileUri &tTo, const bool bReplace)
{
    require_available(tFrom);
    require_available(tTo);
    m_pAdapter->rename(tFrom.path(), tTo.path(), bReplace);
}

void SftpEndpoint::remove(const FileUri &tUri, const bool bRecursive)
{
    require_available(tUri);
    m_pAdapter->remove(tUri.path(), bRecursive);
}

void SftpEndpoint::mkdir(const FileUri &tUri, const bool bRecursive)
{
    require_available(tUri);
    m_pAdapter->mkdir(tUri.path(), bRecursive);
}

void SftpEndpoint::set_permissions(const FileUri &tUri, const std::uint32_t nPermissions)
{
    require_available(tUri);
    m_pAdapter->set_permissions(tUri.path(), nPermissions);
}

} // namespace SLink::transfer
