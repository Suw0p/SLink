#pragma once

#include <compare>
#include <string>
#include <string_view>

namespace SLink::transfer
{

// 目录枚举中的名称必须是单个文件名，不能带路径或 Windows 设备/流语义。
void ValidateFileName(std::string_view name, bool windows_target = false);

// 跨本地文件系统和 SFTP 使用的规范资源标识。
// local:///D:/path 的 authority 为空；sftp://<server-id>/path 的 authority 是稳定
// 服务器配置 id，而不是可能变化的显示名称或主机地址。路径统一使用正斜杠序列化。
enum class FileScheme
{
    Local,
    Sftp,
};

class FileUri
{
public:
    FileUri() = default;
    FileUri(FileScheme scheme, std::string authority, std::string path);

    [[nodiscard]] static FileUri parse(std::string_view value);
    [[nodiscard]] static FileUri local(std::string_view path);
    [[nodiscard]] static FileUri sftp(std::string_view server_id, std::string_view path);

    [[nodiscard]] FileScheme scheme() const noexcept
    {
        return m_tScheme;
    }
    [[nodiscard]] const std::string &authority() const noexcept
    {
        return m_sAuthority;
    }
    [[nodiscard]] const std::string &path() const noexcept
    {
        return m_sPath;
    }
    [[nodiscard]] bool is_local() const noexcept
    {
        return m_tScheme == FileScheme::Local;
    }
    [[nodiscard]] bool is_sftp() const noexcept
    {
        return m_tScheme == FileScheme::Sftp;
    }

    [[nodiscard]] FileUri parent() const;
    [[nodiscard]] FileUri joined(std::string_view child) const;
    [[nodiscard]] FileUri with_path(std::string_view path) const;
    [[nodiscard]] std::string filename() const;
    [[nodiscard]] std::string to_string() const;

    auto operator<=>(const FileUri &) const = default;

private:
    FileScheme m_tScheme{FileScheme::Local};
    std::string m_sAuthority;
    std::string m_sPath{"/"};
};

} // namespace SLink::transfer
