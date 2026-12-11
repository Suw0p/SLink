#include "core/logging.hpp"
// libssh2 会话、认证、主机密钥、Shell Channel 和 SFTP Adapter 的底层封装。
// 所有 EAGAIN 循环都委托给外部等待器，以便 Reactor 统一实现超时与取消。
#include "ssh/session.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

#ifdef SLINK_USE_LIBSSH2

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ssh/async_dns.hpp"
#include "ssh/libssh2_extensions.h"
#include <fstream>
#include <libssh2.h>
#include <libssh2_sftp.h>
#include <sstream>
#include <winsock2.h>
#include <ws2tcpip.h>

#endif

namespace SLink::ssh
{
namespace
{

[[maybe_unused]] Status UnsupportedStatus()
{
    return {ErrorCode::unsupported, L"SSH support is unavailable: this build does not include libssh2."};
}

struct TSensitiveStringGuard
{
    std::string &m_sValue;
    ~TSensitiveStringGuard()
    {
        volatile char *pAt = m_sValue.data();
        for (std::size_t nN = 0; nN < m_sValue.size(); ++nN)
        {
            pAt[nN] = 0;
        }
        m_sValue.clear();
    }
};

#ifdef SLINK_USE_LIBSSH2

std::recursive_mutex tKnownHostsMutex;
std::atomic<std::uint64_t> nKnownHostsTempSequence{};

// 显式固定会话分配器；公开 userauth_publickey 的签名回调必须把内存交给
// libssh2 用同一分配器释放，不能依赖预编译库恰好使用相同 CRT 的隐含假设。
void *SessionAllocate(std::size_t nSize, void **)
{
    return std::malloc(nSize);
}
void SessionRelease(void *pValue, void **)
{
    std::free(pValue);
}
void *SessionReallocate(void *pValue, std::size_t nSize, void **)
{
    return std::realloc(pValue, nSize);
}

// libssh2 的自动 Agent 后端会先探测 Pageant，并可能在 SendMessage 永久等待。
// SLink 的认证方式明确为 Windows OpenSSH Agent，因此仅实现本地命名管道上的
// RFC 9987 身份列表/签名消息，再由公开 userauth_publickey 完成 SSH 协商。
// 不访问 Pageant，不使用私有库 ABI；每帧、身份数、总截止及所有未完成 I/O 均有界。
class CWindowsOpenSshAgent
{
public:
    using Bytes = std::vector<unsigned char>;
    explicit CWindowsOpenSshAgent(std::function<bool()> bReady) : m_bReady(std::move(bReady))
    {
    }
    ~CWindowsOpenSshAgent()
    {
        if (m_hPipe != INVALID_HANDLE_VALUE)
        {
            CloseHandle(m_hPipe);
        }
        if (m_tEvent)
        {
            CloseHandle(m_tEvent);
        }
    }
    CWindowsOpenSshAgent(const CWindowsOpenSshAgent &) = delete;
    CWindowsOpenSshAgent &operator=(const CWindowsOpenSshAgent &) = delete;

    int Connect()
    {
        if (!m_bReady())
        {
            return LIBSSH2_ERROR_SOCKET_TIMEOUT;
        }
        DWORD length = GetEnvironmentVariableW(L"SSH_AUTH_SOCK", nullptr, 0);
        std::wstring sPath = L"\\\\.\\pipe\\openssh-ssh-agent";
        if (length)
        {
            if (length > 32767)
            {
                return LIBSSH2_ERROR_INVAL;
            }
            sPath.resize(length);
            const auto tActual = GetEnvironmentVariableW(L"SSH_AUTH_SOCK", sPath.data(), length);
            if (!tActual || tActual >= length)
            {
                return LIBSSH2_ERROR_INVAL;
            }
            sPath.resize(tActual);
        }
        // 限定本机 NPFS，避免 UNC 网络/磁盘设备的 CreateFile 绕过有界异步等待。
        if (sPath.size() <= 9 || _wcsnicmp(sPath.c_str(), L"\\\\.\\pipe\\", 9) != 0)
        {
            return LIBSSH2_ERROR_INVAL;
        }
        const std::wstring_view sName(sPath.data() + 9, sPath.size() - 9);
        if (sName.find_first_of(L"\\/") != std::wstring_view::npos || sName == L"." || sName == L"..")
        {
            return LIBSSH2_ERROR_INVAL;
        }
        m_tEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!m_tEvent)
        {
            return LIBSSH2_ERROR_ALLOC;
        }
        while (m_bReady())
        {
            m_hPipe = CreateFileW(sPath.c_str(),
                                  GENERIC_READ | GENERIC_WRITE,
                                  0,
                                  nullptr,
                                  OPEN_EXISTING,
                                  FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                                  nullptr);
            if (m_hPipe != INVALID_HANDLE_VALUE)
            {
                return 0;
            }
            if (GetLastError() != ERROR_PIPE_BUSY)
            {
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            }
            // 没有管道实例时只等待一个短片段，不能使用库内固定1秒的同步等待。
            (void)WaitNamedPipeW(sPath.c_str(), 20);
        }
        return LIBSSH2_ERROR_SOCKET_TIMEOUT;
    }

    int Identities(std::vector<Bytes> &arKeys)
    {
        const std::array<unsigned char, 1> arRequest{11}; // SSH_AGENTC_REQUEST_IDENTITIES
        Bytes tReply;
        if (const int nResult = Transact(arRequest, tReply); nResult != 0)
        {
            return nResult;
        }
        TReader tReader{tReply};
        std::uint32_t nCount{};
        if (!tReader.Byte(12) || !tReader.number(nCount) || nCount > 1024)
        {
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
        arKeys.reserve(nCount);
        while (nCount--)
        {
            std::span<const unsigned char> key, comment;
            if (!tReader.string(key) || key.empty() || !tReader.string(comment))
            {
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            }
            arKeys.emplace_back(key.begin(), key.end());
        }
        return tReader.m_arRemaining.empty() ? 0 : LIBSSH2_ERROR_AGENT_PROTOCOL;
    }

    struct TSignContext
    {
        CWindowsOpenSshAgent &m_tAgent;
        std::span<const unsigned char> m_arKey;
        int m_nError{};
    };
    static int Sign(LIBSSH2_SESSION *,
                    unsigned char **pSignature,
                    std::size_t *pSignatureSize,
                    const unsigned char *pData,
                    std::size_t nSize,
                    void **pAbstract) noexcept
    {
        if (!pAbstract || !*pAbstract || !pSignature || !pSignatureSize || (!pData && nSize))
        {
            return LIBSSH2_ERROR_INVAL;
        }
        auto &tContext = *static_cast<TSignContext *>(*pAbstract);
        *pSignature = nullptr;
        *pSignatureSize = 0;
        try
        {
            Bytes tValue;
            tContext.m_nError = tContext.m_tAgent.SignData(tContext.m_arKey, {pData, nSize}, tValue);
            if (tContext.m_nError)
            {
                return tContext.m_nError;
            }
            auto *pMemory = static_cast<unsigned char *>(SessionAllocate(tValue.size(), nullptr));
            if (!pMemory)
            {
                return tContext.m_nError = LIBSSH2_ERROR_ALLOC;
            }
            std::memcpy(pMemory, tValue.data(), tValue.size());
            *pSignature = pMemory;
            *pSignatureSize = tValue.size();
            return 0;
        }
        catch (const std::bad_alloc &)
        {
            return tContext.m_nError = LIBSSH2_ERROR_ALLOC;
        }
        catch (...)
        {
            return tContext.m_nError = LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
    }

private:
    static constexpr std::size_t nMaximumMessage = 256 * 1024;
    struct TReader
    {
        std::span<const unsigned char> m_arRemaining;
        bool Byte(unsigned char nExpected)
        {
            if (m_arRemaining.empty() || m_arRemaining.front() != nExpected)
            {
                return false;
            }
            m_arRemaining = m_arRemaining.subspan(1);
            return true;
        }
        bool number(std::uint32_t &nResult)
        {
            if (m_arRemaining.size() < 4)
            {
                return false;
            }
            nResult = (static_cast<std::uint32_t>(m_arRemaining[0]) << 24) |
                      (static_cast<std::uint32_t>(m_arRemaining[1]) << 16) |
                      (static_cast<std::uint32_t>(m_arRemaining[2]) << 8) | m_arRemaining[3];
            m_arRemaining = m_arRemaining.subspan(4);
            return true;
        }
        bool string(std::span<const unsigned char> &arResult)
        {
            std::uint32_t nSize{};
            if (!number(nSize) || nSize > m_arRemaining.size())
            {
                return false;
            }
            arResult = m_arRemaining.first(nSize);
            m_arRemaining = m_arRemaining.subspan(nSize);
            return true;
        }
    };
    static std::string_view Text(std::span<const unsigned char> arBytes)
    {
        return {reinterpret_cast<const char *>(arBytes.data()), arBytes.size()};
    }
    static void Number(Bytes &tBytes, std::uint32_t nValue)
    {
        for (int nShift = 24; nShift >= 0; nShift -= 8)
        {
            tBytes.push_back(static_cast<unsigned char>(nValue >> nShift));
        }
    }
    static void String(Bytes &tBytes, std::span<const unsigned char> arValue)
    {
        Number(tBytes, static_cast<std::uint32_t>(arValue.size()));
        tBytes.insert(tBytes.end(), arValue.begin(), arValue.end());
    }
    int Transfer(bool bWrite, std::span<unsigned char> arBytes)
    {
        while (!arBytes.empty())
        {
            if (!m_bReady())
            {
                return LIBSSH2_ERROR_SOCKET_TIMEOUT;
            }
            ResetEvent(m_tEvent);
            OVERLAPPED tPending{};
            tPending.hEvent = m_tEvent;
            DWORD nCount{};
            const auto tRequested = static_cast<DWORD>(arBytes.size());
            const BOOL bComplete = bWrite ? WriteFile(m_hPipe, arBytes.data(), tRequested, &nCount, &tPending)
                                          : ReadFile(m_hPipe, arBytes.data(), tRequested, &nCount, &tPending);
            if (!bComplete)
            {
                if (GetLastError() != ERROR_IO_PENDING)
                {
                    return LIBSSH2_ERROR_AGENT_PROTOCOL;
                }
                bool bInterrupted{};
                for (;;)
                {
                    if (!m_bReady())
                    {
                        bInterrupted = true;
                        break;
                    }
                    const DWORD nWait = WaitForSingleObject(m_tEvent, 20);
                    if (nWait == WAIT_OBJECT_0)
                    {
                        break;
                    }
                    if (nWait != WAIT_TIMEOUT)
                    {
                        bInterrupted = true;
                        break;
                    }
                }
                if (bInterrupted)
                {
                    (void)CancelIoEx(m_hPipe, &tPending);
                    // 只针对本地 NPFS 的本次 OVERLAPPED 取消；回收前必须等内核
                    // 完成，不能把栈上 pending 或 bytes 提前释放。无需 Agent 回包。
                    (void)GetOverlappedResult(m_hPipe, &tPending, &nCount, TRUE);
                    return LIBSSH2_ERROR_SOCKET_TIMEOUT;
                }
                if (!GetOverlappedResult(m_hPipe, &tPending, &nCount, FALSE))
                {
                    return LIBSSH2_ERROR_AGENT_PROTOCOL;
                }
            }
            if (!nCount || nCount > arBytes.size())
            {
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            }
            arBytes = arBytes.subspan(nCount);
        }
        return 0;
    }
    int Transact(std::span<const unsigned char> arRequest, Bytes &tResponse)
    {
        if (arRequest.empty() || arRequest.size() > nMaximumMessage)
        {
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
        Bytes tFrame;
        tFrame.reserve(arRequest.size() + 4);
        Number(tFrame, static_cast<std::uint32_t>(arRequest.size()));
        tFrame.insert(tFrame.end(), arRequest.begin(), arRequest.end());
        if (const int nResult = Transfer(true, tFrame); nResult != 0)
        {
            return nResult;
        }
        std::array<unsigned char, 4> arHeader{};
        if (const int nResult = Transfer(false, arHeader); nResult != 0)
        {
            return nResult;
        }
        TReader tReader{arHeader};
        std::uint32_t nSize{};
        if (!tReader.number(nSize) || !nSize || nSize > nMaximumMessage)
        {
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
        tResponse.resize(nSize);
        return Transfer(false, tResponse);
    }
    int SignData(std::span<const unsigned char> arKey, std::span<const unsigned char> arData, Bytes &tSignature)
    {
        if (arKey.size() > nMaximumMessage || arData.size() > nMaximumMessage ||
            arKey.size() + arData.size() > nMaximumMessage - 13)
        {
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
        // RFC4252 规定签名内容包含完整 userauth 请求。由公开内容读取协商算法，
        // 无需访问 libssh2 session->userauth_pblc_method 等不稳定私有字段。
        TReader tPayload{arData};
        std::span<const unsigned char> session_id, user, service, method, algorithm, public_key;
        if (!tPayload.string(session_id) || !tPayload.Byte(50) || !tPayload.string(user) || !tPayload.string(service) ||
            Text(service) != "ssh-connection" || !tPayload.string(method) || Text(method) != "publickey" ||
            !tPayload.Byte(1) || !tPayload.string(algorithm) || !tPayload.string(public_key) ||
            !tPayload.m_arRemaining.empty() ||
            !std::equal(public_key.begin(), public_key.end(), arKey.begin(), arKey.end()))
        {
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
        auto tExpected = std::string(Text(algorithm));
        constexpr std::string_view sCertificateSuffix = "-cert-v01@openssh.com";
        if (tExpected.ends_with(sCertificateSuffix))
        {
            tExpected.resize(tExpected.size() - sCertificateSuffix.size());
            if (tExpected.starts_with("sk-"))
            {
                tExpected += "@openssh.com";
            }
        }
        const std::uint32_t nFlags = tExpected == "rsa-sha2-512" ? 4U : tExpected == "rsa-sha2-256" ? 2U : 0U;
        Bytes request{13}, response; // SSH_AGENTC_SIGN_REQUEST
        String(request, arKey);
        String(request, arData);
        Number(request, nFlags);
        if (const int nResult = Transact(request, response); nResult != 0)
        {
            return nResult;
        }
        if (response.size() == 1 && response.front() == 5)
        {
            return LIBSSH2_ERROR_AUTHENTICATION_FAILED;
        }
        TReader tReply{response};
        std::span<const unsigned char> blob, signed_algorithm, value;
        if (!tReply.Byte(14) || !tReply.string(blob) || !tReply.m_arRemaining.empty())
        {
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
        TReader tEncoded{blob};
        if (!tEncoded.string(signed_algorithm))
        {
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
        if (Text(signed_algorithm) != tExpected)
        {
            return LIBSSH2_ERROR_ALGO_UNSUPPORTED;
        }
        const auto tEncodedSignature = tEncoded.m_arRemaining;
        if (!tEncoded.string(value) || value.empty())
        {
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
        if (tExpected.starts_with("sk-"))
        {
            // FIDO 签名还包含 flags/counter，libssh2 的 SK 路径负责外层封装。
            if (tEncoded.m_arRemaining.size() != 5)
            {
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            }
            tSignature.assign(tEncodedSignature.begin(), tEncodedSignature.end());
        }
        else
        {
            if (!tEncoded.m_arRemaining.empty())
            {
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            }
            tSignature.assign(value.begin(), value.end());
        }
        return 0;
    }
    std::function<bool()> m_bReady;
    HANDLE m_hPipe{INVALID_HANDLE_VALUE}, m_tEvent{};
};

std::wstring WidenAscii(std::string_view sText)
{
    return std::wstring(sText.begin(), sText.end());
}

std::wstring LibsshErrorMessage(LIBSSH2_SESSION *pSession, std::string_view sOperation, int nCode)
{
    char *pDetail = nullptr;
    int nDetailLength = 0;
    libssh2_session_last_error(pSession, &pDetail, &nDetailLength, 0);
    std::string sMessage(sOperation);
    sMessage += " failed (";
    sMessage += std::to_string(nCode);
    sMessage += ')';
    if (pDetail != nullptr && nDetailLength > 0)
    {
        sMessage += ": ";
        sMessage.append(pDetail, static_cast<std::size_t>(nDetailLength));
    }
    return WidenAscii(sMessage);
}

ErrorCode MapError(int nCode)
{
    switch (nCode)
    {
    case LIBSSH2_ERROR_AUTHENTICATION_FAILED:
    case LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED:
        return ErrorCode::authentication_failed;
    case LIBSSH2_ERROR_PASSWORD_EXPIRED:
    case LIBSSH2_ERROR_METHOD_NOT_SUPPORTED:
        return ErrorCode::unsupported;
    case LIBSSH2_ERROR_SOCKET_DISCONNECT:
    case LIBSSH2_ERROR_SOCKET_SEND:
    case LIBSSH2_ERROR_SOCKET_RECV:
    case LIBSSH2_ERROR_SOCKET_TIMEOUT:
        return ErrorCode::network_error;
    case LIBSSH2_ERROR_ALLOC:
        return ErrorCode::io_error;
    default:
        return ErrorCode::protocol_error;
    }
}

std::string PathUtf8(const std::filesystem::path &sPath)
{
    const auto tEncoded = sPath.u8string();
    return {reinterpret_cast<const char *>(tEncoded.data()), tEncoded.size()};
}

class CWinsockRuntime
{
public:
    CWinsockRuntime()
    {
        WSADATA tData{};
        m_nResult = WSAStartup(MAKEWORD(2, 2), &tData);
    }
    ~CWinsockRuntime()
    {
        if (m_nResult == 0)
        {
            WSACleanup();
        }
    }
    int result() const noexcept
    {
        return m_nResult;
    }

private:
    int m_nResult{};
};

CWinsockRuntime &winsock_runtime()
{
    static CWinsockRuntime tRuntime;
    return tRuntime;
}

class CLibssh2Runtime
{
public:
    CLibssh2Runtime() : m_nResult(libssh2_init(0))
    {
    }
    ~CLibssh2Runtime()
    {
        if (m_nResult == 0)
        {
            libssh2_exit();
        }
    }
    int result() const noexcept
    {
        return m_nResult;
    }

private:
    int m_nResult{};
};

CLibssh2Runtime &libssh2_runtime()
{
    static CLibssh2Runtime tRuntime;
    return tRuntime;
}

std::string Sha256Fingerprint(LIBSSH2_SESSION *pSession)
{
    const auto *pDigest =
        reinterpret_cast<const unsigned char *>(libssh2_hostkey_hash(pSession, LIBSSH2_HOSTKEY_HASH_SHA256));
    if (pDigest == nullptr)
    {
        return {};
    }
    static constexpr char chHex[] = "0123456789ABCDEF";
    std::string sResult = "SHA256:";
    for (std::size_t nI = 0; nI < 32; ++nI)
    {
        if (nI != 0)
        {
            sResult += ':';
        }
        sResult += chHex[pDigest[nI] >> 4];
        sResult += chHex[pDigest[nI] & 0x0f];
    }
    return sResult;
}

int KnownKeyMask(int nHostkeyType)
{
    switch (nHostkeyType)
    {
    case LIBSSH2_HOSTKEY_TYPE_RSA:
        return LIBSSH2_KNOWNHOST_KEY_SSHRSA;
    case LIBSSH2_HOSTKEY_TYPE_DSS:
        return LIBSSH2_KNOWNHOST_KEY_SSHDSS;
#ifdef LIBSSH2_HOSTKEY_TYPE_ECDSA_256
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
        return LIBSSH2_KNOWNHOST_KEY_ECDSA_256;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
        return LIBSSH2_KNOWNHOST_KEY_ECDSA_384;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
        return LIBSSH2_KNOWNHOST_KEY_ECDSA_521;
#endif
#ifdef LIBSSH2_HOSTKEY_TYPE_ED25519
    case LIBSSH2_HOSTKEY_TYPE_ED25519:
        return LIBSSH2_KNOWNHOST_KEY_ED25519;
#endif
    default:
        return 0;
    }
}

std::string HostkeyAlgorithm(int nHostkeyType)
{
    switch (nHostkeyType)
    {
    case LIBSSH2_HOSTKEY_TYPE_RSA:
        return "ssh-rsa";
    case LIBSSH2_HOSTKEY_TYPE_DSS:
        return "ssh-dss";
#ifdef LIBSSH2_HOSTKEY_TYPE_ECDSA_256
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
        return "ecdsa-sha2-nistp256";
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
        return "ecdsa-sha2-nistp384";
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
        return "ecdsa-sha2-nistp521";
#endif
#ifdef LIBSSH2_HOSTKEY_TYPE_ED25519
    case LIBSSH2_HOSTKEY_TYPE_ED25519:
        return "ssh-ed25519";
#endif
    default:
        return "unknown";
    }
}

#endif

} // namespace

bool libssh2_enabled() noexcept
{
#ifdef SLINK_USE_LIBSSH2
    return true;
#else
    return false;
#endif
}

#ifndef SLINK_USE_LIBSSH2

class SshSession::Impl
{
};
class ShellChannel::Impl
{
};
class AuxiliaryChannel::Impl
{
};

SshSession::SshSession(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
SshSession::~SshSession() = default;

Result<std::shared_ptr<SshSession>> SshSession::connect(SessionConfig, SocketWaitCallback)
{
    return UnsupportedStatus();
}

Result<std::shared_ptr<SshSession>>
SshSession::adopt_connected_socket(std::uintptr_t, bool, SessionConfig, SocketWaitCallback)
{
    return UnsupportedStatus();
}

Result<AsyncProgress> SshSession::advance_handshake()
{
    return UnsupportedStatus();
}
WaitDirection SshSession::blocked_directions() const
{
    return WaitDirection::none;
}
bool SshSession::handshake_complete() const noexcept
{
    return false;
}
bool SshSession::authenticated() const noexcept
{
    return false;
}

Result<HostKeyInfo> SshSession::inspect_known_host(const std::filesystem::path &)
{
    return UnsupportedStatus();
}
Status SshSession::accept_host_key(const std::filesystem::path &, bool)
{
    return UnsupportedStatus();
}
Status SshSession::authenticate(const PasswordAuth &)
{
    return UnsupportedStatus();
}
Status SshSession::authenticate(const PrivateKeyAuth &)
{
    return UnsupportedStatus();
}
Status SshSession::authenticate(const AgentAuth &)
{
    return UnsupportedStatus();
}
Status SshSession::authenticate(const AgentAuth &, std::chrono::milliseconds, OperationCancelled)
{
    return UnsupportedStatus();
}
Status SshSession::authenticate(const KeyboardInteractiveAuth &)
{
    return UnsupportedStatus();
}
Result<std::unique_ptr<ShellChannel>> SshSession::open_shell(std::string, std::uint32_t, std::uint32_t)
{
    return UnsupportedStatus();
}
Result<std::unique_ptr<AuxiliaryChannel>> SshSession::create_auxiliary_channel(std::string)
{
    return UnsupportedStatus();
}
Result<AsyncProgress> SshSession::advance_auxiliary_cleanup()
{
    return UnsupportedStatus();
}
Result<CommandResult>
SshSession::execute_command(std::string, std::size_t, std::chrono::milliseconds, OperationCancelled)
{
    return UnsupportedStatus();
}
Result<std::unique_ptr<ShellChannel>> SshSession::open_pty_command(
    std::string, std::uint32_t, std::uint32_t, std::string, std::chrono::milliseconds, OperationCancelled)
{
    return UnsupportedStatus();
}
Result<std::shared_ptr<transfer::ISftpAdapter>> SshSession::create_sftp_adapter(std::string)
{
    return UnsupportedStatus();
}
Status SshSession::configure_keepalive(std::chrono::seconds, bool)
{
    return UnsupportedStatus();
}
Status SshSession::send_keepalive()
{
    return UnsupportedStatus();
}
Result<AsyncProgress> SshSession::advance_keepalive()
{
    return UnsupportedStatus();
}
Status SshSession::abandon()
{
    return UnsupportedStatus();
}
bool SshSession::native_closed() const noexcept
{
    return true;
}
bool SshSession::is_owner_thread() const noexcept
{
    return false;
}
Status SshSession::disconnect()
{
    return UnsupportedStatus();
}
const SessionConfig &SshSession::config() const noexcept
{
    static const SessionConfig empty;
    return empty;
}
Status SshSession::set_socket_waiter(SocketWaitCallback)
{
    return UnsupportedStatus();
}
std::uintptr_t SshSession::native_socket() const noexcept
{
    return 0;
}

ShellChannel::ShellChannel(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
ShellChannel::~ShellChannel() = default;
Result<ChannelIo> ShellChannel::read(std::span<std::byte>, bool)
{
    return UnsupportedStatus();
}
Result<ChannelIo> ShellChannel::write(std::span<const std::byte>)
{
    return UnsupportedStatus();
}
Status ShellChannel::resize_pty(std::uint32_t, std::uint32_t)
{
    return UnsupportedStatus();
}
Result<AsyncProgress> ShellChannel::advance_resize_pty(std::uint32_t, std::uint32_t)
{
    return UnsupportedStatus();
}
Status ShellChannel::send_eof()
{
    return UnsupportedStatus();
}
bool ShellChannel::eof() const
{
    return true;
}
bool ShellChannel::belongs_to(const SshSession &) const noexcept
{
    return false;
}

AuxiliaryChannel::AuxiliaryChannel(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
AuxiliaryChannel::~AuxiliaryChannel() = default;
Result<AsyncProgress> AuxiliaryChannel::advance_open()
{
    return UnsupportedStatus();
}
Result<ChannelIo> AuxiliaryChannel::read(std::span<std::byte>, bool)
{
    return UnsupportedStatus();
}
Result<ChannelIo> AuxiliaryChannel::write(std::span<const std::byte>)
{
    return UnsupportedStatus();
}
Status AuxiliaryChannel::request_close()
{
    return UnsupportedStatus();
}
Result<AsyncProgress> AuxiliaryChannel::advance_close()
{
    return UnsupportedStatus();
}
bool AuxiliaryChannel::opened() const
{
    return false;
}
bool AuxiliaryChannel::closed() const
{
    return true;
}
bool AuxiliaryChannel::busy() const
{
    return false;
}
bool AuxiliaryChannel::rejected() const
{
    return false;
}

#else

class SshSession::Impl
{
public:
    enum class AuxiliaryPhase
    {
        unused,
        created,
        opening,
        starting,
        open,
        eof,
        closing,
        freeing,
        closed
    };
    enum class AuxiliaryPending
    {
        none,
        open,
        start,
        read_out,
        read_err,
        write,
        eof,
        close,
        free
    };
    struct TAuxiliarySlot
    {
        LIBSSH2_CHANNEL *m_pChannel{};
        std::string m_sCommand;
        std::string m_sPendingWrite;
        std::size_t m_nPendingReadSize{};
        AuxiliaryPhase m_tPhase{AuxiliaryPhase::unused};
        AuxiliaryPending m_tPending{AuxiliaryPending::none};
        bool m_bRetired{};
        bool m_tCloseRequested{};
        bool m_bParked{};
        bool m_bStartupRejected{};
    };

    Impl(SOCKET hSocketValue, bool bOwns, SessionConfig tSessionConfig, SocketWaitCallback tSocketWait)
        : m_hSocket(hSocketValue), m_bOwnsSocket(bOwns), m_tConfig(std::move(tSessionConfig)),
          m_tWait(std::move(tSocketWait)), m_tOwner(std::this_thread::get_id())
    {
        session = libssh2_session_init_ex(SessionAllocate, SessionRelease, SessionReallocate, this);
        if (session != nullptr)
        {
            libssh2_session_set_blocking(session, 0);
        }
        if (!m_tWait)
        {
            m_tWait = [this](WaitDirection tDirections, std::chrono::milliseconds tTimeout)
            {
                fd_set tReads;
                fd_set tWrites;
                FD_ZERO(&tReads);
                FD_ZERO(&tWrites);
                if (has_direction(tDirections, WaitDirection::read))
                {
                    FD_SET(m_hSocket, &tReads);
                }
                if (has_direction(tDirections, WaitDirection::write))
                {
                    FD_SET(m_hSocket, &tWrites);
                }
                timeval tValue{static_cast<long>(tTimeout.count() / 1000),
                               static_cast<long>((tTimeout.count() % 1000) * 1000)};
                const auto tResult = select(0, &tReads, &tWrites, nullptr, &tValue);
                return tResult > 0;
            };
        }
    }

    ~Impl()
    {
        if (m_tOwner == std::this_thread::get_id())
        {
            try
            {
                (void)AbandonNative();
            }
            catch (...)
            {
                core::LogWarn(L"SLink SSH: exception during native finalization.\n");
                if (m_hSocket != INVALID_SOCKET)
                {
                    shutdown(m_hSocket, SD_BOTH);
                }
            }
        }
        else if (session != nullptr)
        {
            // An invalid final owner must not enter libssh2 on the UI thread.
            // Report a fixed diagnostic and leak rather than fake safe cleanup.
            core::LogWarn(L"SLink SSH: native finalization skipped on non-owner thread.\n");
            if (m_hSocket != INVALID_SOCKET)
            {
                shutdown(m_hSocket, SD_BOTH);
            }
        }
        for (auto &tSlot : m_arAuxiliaries)
        {
            ClearAuxiliaryBuffers(tSlot);
        }
        if (m_bOwnsSocket && m_hSocket != INVALID_SOCKET)
        {
            closesocket(m_hSocket);
        }
    }

    Status RequireOwner() const
    {
        if (m_tOwner != std::this_thread::get_id())
        {
            return {ErrorCode::invalid_argument, L"SSH session accessed from a non-owning thread."};
        }
        if (m_bDisconnected)
        {
            return {ErrorCode::network_error, L"SSH session is disconnected."};
        }
        return Status::ok();
    }

    Status AbandonNative()
    {
        std::scoped_lock tLock(m_tAuxiliaryMutex);
        // A borrowed descriptor may have been closed and reused by its owner
        // since the first final boundary. Never touch it on a repeated call.
        if (m_bDestroyAttempted)
        {
            return m_tDestroyStatus;
        }
        m_bDestroyAttempted = true;
        m_bDisconnected = true;
        m_bAuthenticated = false;
        m_bHandshakeDone = false;
        const auto tFinalSocket = std::exchange(m_hSocket, INVALID_SOCKET);
        if (tFinalSocket != INVALID_SOCKET)
        {
            shutdown(tFinalSocket, SD_BOTH);
            if (m_bOwnsSocket)
            {
                closesocket(tFinalSocket);
            }
        }
        if (!session)
        {
            return Status::ok();
        }
        // 固定失败状态在构造 native 会话前已分配；物理回收边界不得先分配诊断字符串，
        // 否则 bad_alloc 会留下 destroy_attempted=true 却从未释放的 native Session。
        const int nResult = slink_ssh_session_destroy(session);
        if (nResult != 0)
        {
            core::LogWarn(L"SLink SSH: native finalization failed; transport cannot be reused.\n");
            return m_tDestroyStatus;
        }
        session = nullptr;
        m_nKeepalivePending = -1;
        for (auto &tSlot : m_arAuxiliaries)
        {
            if (tSlot.m_tPhase == AuxiliaryPhase::unused)
            {
                continue;
            }
            tSlot.m_pChannel = nullptr;
            tSlot.m_tPending = AuxiliaryPending::none;
            tSlot.m_tPhase = AuxiliaryPhase::closed;
            ClearAuxiliaryBuffers(tSlot);
        }
        m_pAuxiliaryOpenSlot = nullptr;
        m_tDestroyStatus = Status::ok();
        return Status::ok();
    }

    WaitDirection Directions() const
    {
        if (session == nullptr)
        {
            return WaitDirection::none;
        }
        const auto tMask = libssh2_session_block_directions(session);
        auto tResult = WaitDirection::none;
        if ((tMask & LIBSSH2_SESSION_BLOCK_INBOUND) != 0)
        {
            tResult = tResult | WaitDirection::read;
        }
        if ((tMask & LIBSSH2_SESSION_BLOCK_OUTBOUND) != 0)
        {
            tResult = tResult | WaitDirection::write;
        }
        return tResult;
    }

    int Retry(const std::function<int()> &nOperation)
    {
        for (;;)
        {
            const auto tResult = nOperation();
            if (tResult != LIBSSH2_ERROR_EAGAIN)
            {
                return tResult;
            }
            if (!m_tWait(Directions(), m_tConfig.io_timeout))
            {
                return LIBSSH2_ERROR_SOCKET_TIMEOUT;
            }
        }
    }

    template <typename T> T *RetryPointer(const std::function<T *()> &tOperation)
    {
        for (;;)
        {
            if (auto *pResult = tOperation(); pResult != nullptr)
            {
                return pResult;
            }
            if (libssh2_session_last_errno(session) != LIBSSH2_ERROR_EAGAIN)
            {
                return nullptr;
            }
            if (!m_tWait(Directions(), m_tConfig.io_timeout))
            {
                return nullptr;
            }
        }
    }

    Status ResultStatus(std::string_view sOperation, int nResult) const
    {
        if (nResult == 0)
        {
            return Status::ok();
        }
        return {MapError(nResult), LibsshErrorMessage(session, sOperation, nResult)};
    }

    void AbortTransport() noexcept
    {
        // 打断 EAGAIN 期间状态机时不能继续复用同一会话。shutdown 不转移 socket 所有权，
        // 外部 take_ownership=false 的调用方仍负责 close；会话自己只标记不可再用。
        m_bDisconnected = true;
        m_bAuthenticated = false;
        if (m_hSocket != INVALID_SOCKET)
        {
            shutdown(m_hSocket, SD_BOTH);
        }
    }

    void ReleaseChannel(LIBSSH2_CHANNEL *pChannel) noexcept
    {
        if (!pChannel || !session || m_bDestroyAttempted || m_tOwner != std::this_thread::get_id())
        {
            return;
        }
        int nResult = libssh2_channel_free(pChannel);
        if (nResult == LIBSSH2_ERROR_EAGAIN)
        {
            // 不能把一次非阻塞 free 当成完成。关闭传输后 close 的发送会快速失败，
            // libssh2 随即释放通道；禁止为了析构等待一个已取消的 Reactor 任务。
            AbortTransport();
            nResult = libssh2_channel_free(pChannel);
            if (nResult == LIBSSH2_ERROR_EAGAIN)
            {
                // 防御异常后端：剩余通道仍由 LIBSSH2_SESSION 列表持有，父会话析构
                // 会在已 shutdown 的传输上回收；绝不重试一个已经成功 free 的指针。
                libssh2_session_set_blocking(session, 1);
                libssh2_session_set_timeout(session, 50);
                (void)libssh2_channel_free(pChannel);
                libssh2_session_set_blocking(session, 0);
            }
        }
    }

    static void ClearAuxiliaryWrite(TAuxiliarySlot &tSlot) noexcept
    {
        if (!tSlot.m_sPendingWrite.empty())
        {
            SecureZeroMemory(tSlot.m_sPendingWrite.data(), tSlot.m_sPendingWrite.size());
        }
        tSlot.m_sPendingWrite.clear();
    }

    static void ClearAuxiliaryBuffers(TAuxiliarySlot &tSlot) noexcept
    {
        ClearAuxiliaryWrite(tSlot);
        if (!tSlot.m_sCommand.empty())
        {
            SecureZeroMemory(tSlot.m_sCommand.data(), tSlot.m_sCommand.size());
        }
        tSlot.m_sCommand.clear();
    }

    Status AuxiliaryError(int nResult) const
    {
        // Never include helper commands, nonces, payloads or remote diagnostics.
        return {MapError(nResult), L"Auxiliary SSH channel operation failed."};
    }

    AsyncProgress AuxiliaryProgress() const
    {
        return {AsyncState::would_block, Directions()};
    }

    Result<AsyncProgress> AdvanceAuxiliaryOpen(TAuxiliarySlot &tSlot)
    {
        if (tSlot.m_tPhase == AuxiliaryPhase::open)
        {
            return AsyncProgress{};
        }
        if (tSlot.m_tPhase == AuxiliaryPhase::created || tSlot.m_tPhase == AuxiliaryPhase::opening)
        {
            // libssh2's open_state is session-wide, not channel-local.
            if (m_pAuxiliaryOpenSlot && m_pAuxiliaryOpenSlot != &tSlot)
            {
                return Status{ErrorCode::conflict, L"Another auxiliary channel is opening."};
            }
            m_pAuxiliaryOpenSlot = &tSlot;
            tSlot.m_tPhase = AuxiliaryPhase::opening;
            auto *pChannel = libssh2_channel_open_session(session);
            if (!pChannel)
            {
                const auto tResult = libssh2_session_last_errno(session);
                if (tResult == LIBSSH2_ERROR_EAGAIN)
                {
                    tSlot.m_tPending = AuxiliaryPending::open;
                    return AuxiliaryProgress();
                }
                m_pAuxiliaryOpenSlot = nullptr;
                tSlot.m_tPending = AuxiliaryPending::none;
                tSlot.m_tPhase = AuxiliaryPhase::closed;
                // Fixed libssh2 1.11.1 maps SSH_MSG_CHANNEL_OPEN_FAILURE here
                // only after freeing its open_channel and resetting open_state.
                // Native transport/protocol errors do not prove this boundary.
                tSlot.m_bStartupRejected = tResult == LIBSSH2_ERROR_CHANNEL_FAILURE;
                return AuxiliaryError(tResult ? tResult : LIBSSH2_ERROR_PROTO);
            }
            m_pAuxiliaryOpenSlot = nullptr;
            tSlot.m_pChannel = pChannel;
            tSlot.m_tPending = AuxiliaryPending::none;
            tSlot.m_tPhase = tSlot.m_tCloseRequested ? AuxiliaryPhase::eof : AuxiliaryPhase::starting;
            return AsyncProgress{AsyncState::would_block, WaitDirection::none};
        }
        if (tSlot.m_tPhase != AuxiliaryPhase::starting)
        {
            return Status{ErrorCode::conflict, L"Auxiliary channel cannot be opened in this state."};
        }
        const auto tResult = libssh2_channel_process_startup(
            tSlot.m_pChannel, "exec", 4, tSlot.m_sCommand.data(), static_cast<unsigned>(tSlot.m_sCommand.size()));
        if (tResult == LIBSSH2_ERROR_EAGAIN)
        {
            tSlot.m_tPending = AuxiliaryPending::start;
            return AuxiliaryProgress();
        }
        tSlot.m_tPending = AuxiliaryPending::none;
        if (tResult != 0)
        {
            tSlot.m_bStartupRejected = tResult == LIBSSH2_ERROR_CHANNEL_REQUEST_DENIED;
            tSlot.m_tPhase = AuxiliaryPhase::eof;
            tSlot.m_tCloseRequested = true;
            return AuxiliaryError(tResult);
        }
        tSlot.m_tPhase = tSlot.m_tCloseRequested ? AuxiliaryPhase::eof : AuxiliaryPhase::open;
        return tSlot.m_tCloseRequested ? AsyncProgress{AsyncState::would_block, WaitDirection::none} : AsyncProgress{};
    }

    Result<AsyncProgress> AdvanceAuxiliaryClose(TAuxiliarySlot &tSlot)
    {
        tSlot.m_tCloseRequested = true;
        if (tSlot.m_bParked)
        {
            return Status{ErrorCode::protocol_error, L"Auxiliary channel is retained until session teardown."};
        }
        if (tSlot.m_tPhase == AuxiliaryPhase::closed)
        {
            return AsyncProgress{};
        }
        if (tSlot.m_tPhase == AuxiliaryPhase::created ||
            (tSlot.m_tPhase == AuxiliaryPhase::starting && tSlot.m_tPending == AuxiliaryPending::none))
        {
            tSlot.m_tPhase = tSlot.m_pChannel ? AuxiliaryPhase::eof : AuxiliaryPhase::closed;
            return tSlot.m_pChannel ? AsyncProgress{AsyncState::would_block, WaitDirection::none} : AsyncProgress{};
        }
        if (tSlot.m_tPhase == AuxiliaryPhase::opening || tSlot.m_tPhase == AuxiliaryPhase::starting)
        {
            return AdvanceAuxiliaryOpen(tSlot); // Finish the exact in-flight operation first.
        }
        if (tSlot.m_tPhase == AuxiliaryPhase::open)
        {
            if (tSlot.m_tPending == AuxiliaryPending::write)
            {
                const auto tResult = libssh2_channel_write_ex(
                    tSlot.m_pChannel, 0, tSlot.m_sPendingWrite.data(), tSlot.m_sPendingWrite.size());
                if (tResult == LIBSSH2_ERROR_EAGAIN)
                {
                    return AuxiliaryProgress();
                }
                ClearAuxiliaryWrite(tSlot);
                tSlot.m_tPending = AuxiliaryPending::none;
                if (tResult < 0)
                {
                    tSlot.m_bParked = true;
                    return AuxiliaryError(static_cast<int>(tResult));
                }
                tSlot.m_tPhase = AuxiliaryPhase::eof;
                return AsyncProgress{AsyncState::would_block, WaitDirection::none};
            }
            if (tSlot.m_tPending == AuxiliaryPending::read_out || tSlot.m_tPending == AuxiliaryPending::read_err)
            {
                std::array<char, 64 * 1024> arDiscarded{};
                const auto tResult = libssh2_channel_read_ex(
                    tSlot.m_pChannel,
                    tSlot.m_tPending == AuxiliaryPending::read_err ? SSH_EXTENDED_DATA_STDERR : 0,
                    arDiscarded.data(),
                    tSlot.m_nPendingReadSize);
                SecureZeroMemory(arDiscarded.data(), arDiscarded.size());
                if (tResult == LIBSSH2_ERROR_EAGAIN)
                {
                    if (Directions() != WaitDirection::read)
                    {
                        return AuxiliaryProgress();
                    }
                    // Window adjustment has finished; a plain read wait does
                    // not retain a native packet and can yield to EOF/close.
                    tSlot.m_tPending = AuxiliaryPending::none;
                    tSlot.m_tPhase = AuxiliaryPhase::eof;
                    return AsyncProgress{AsyncState::would_block, WaitDirection::none};
                }
                tSlot.m_tPending = AuxiliaryPending::none;
                if (tResult < 0)
                {
                    tSlot.m_bParked = true;
                    return AuxiliaryError(static_cast<int>(tResult));
                }
                tSlot.m_tPhase = AuxiliaryPhase::eof;
                return AsyncProgress{AsyncState::would_block, WaitDirection::none};
            }
            tSlot.m_tPhase = AuxiliaryPhase::eof;
        }
        int nResult{};
        switch (tSlot.m_tPhase)
        {
        case AuxiliaryPhase::eof:
            nResult = libssh2_channel_send_eof(tSlot.m_pChannel);
            tSlot.m_tPending = AuxiliaryPending::eof;
            break;
        case AuxiliaryPhase::closing:
            nResult = libssh2_channel_close(tSlot.m_pChannel);
            tSlot.m_tPending = AuxiliaryPending::close;
            break;
        case AuxiliaryPhase::freeing:
            nResult = libssh2_channel_free(tSlot.m_pChannel);
            tSlot.m_tPending = AuxiliaryPending::free;
            break;
        default:
            return Status{ErrorCode::conflict, L"Invalid auxiliary close state."};
        }
        if (nResult == LIBSSH2_ERROR_EAGAIN)
        {
            return AuxiliaryProgress();
        }
        tSlot.m_tPending = AuxiliaryPending::none;
        if (nResult != 0)
        {
            // Do not retry an uncertain hard failure or abort the shared transport.
            tSlot.m_bParked = true;
            return AuxiliaryError(nResult);
        }
        if (tSlot.m_tPhase == AuxiliaryPhase::eof)
        {
            tSlot.m_tPhase = AuxiliaryPhase::closing;
        }
        else if (tSlot.m_tPhase == AuxiliaryPhase::closing)
        {
            tSlot.m_tPhase = AuxiliaryPhase::freeing;
        }
        else
        {
            tSlot.m_pChannel = nullptr;
            tSlot.m_tPhase = AuxiliaryPhase::closed;
            ClearAuxiliaryWrite(tSlot);
            return AsyncProgress{};
        }
        return AsyncProgress{AsyncState::would_block, WaitDirection::none};
    }

    struct TChannelOwner
    {
        Impl *m_pOwner{};
        LIBSSH2_CHANNEL *m_pChannel{};
        ~TChannelOwner()
        {
            if (m_pOwner && m_pChannel)
            {
                m_pOwner->ReleaseChannel(m_pChannel);
            }
        }
        LIBSSH2_CHANNEL *release() noexcept
        {
            return std::exchange(m_pChannel, nullptr);
        }
    };

    // 一次调用共享同一绝对截止时间，不能用每个 EAGAIN 重新开始的 io_timeout，
    // 否则不断输出/慢速响应的远端可以把能力探测永久拖住。
    struct TBoundedOperation
    {
        Impl &m_tOwner;
        std::chrono::steady_clock::time_point m_tDeadline;
        OperationCancelled m_tCancelled;
        std::chrono::milliseconds m_tWaitQuantum{};
        bool m_bInterrupted{};
        bool m_bWasCancelled{};

        TBoundedOperation(Impl &tValue, std::chrono::milliseconds tTimeout, OperationCancelled tCheck)
            : m_tOwner(tValue), m_tDeadline(std::chrono::steady_clock::now() + tTimeout),
              m_tCancelled(std::move(tCheck))
        {
        }

        bool Ready()
        {
            if (m_bInterrupted)
            {
                return false;
            }
            bool bStopped{};
            if (m_tCancelled)
            {
                try
                {
                    bStopped = m_tCancelled();
                }
                catch (...)
                {
                    bStopped = true;
                }
            }
            if (bStopped || std::chrono::steady_clock::now() >= m_tDeadline)
            {
                m_bInterrupted = true;
                m_bWasCancelled = bStopped;
                return false;
            }
            return true;
        }
        bool wait(WaitDirection tDirections = WaitDirection::none)
        {
            if (!Ready())
            {
                return false;
            }
            if (tDirections == WaitDirection::none)
            {
                tDirections = m_tOwner.Directions();
            }
            if (tDirections == WaitDirection::none)
            {
                tDirections = WaitDirection::read;
            }
            for (;;)
            {
                const auto tRemaining = std::max(std::chrono::milliseconds(1),
                                                 std::chrono::duration_cast<std::chrono::milliseconds>(
                                                     m_tDeadline - std::chrono::steady_clock::now()));
                const auto tTimeout = m_tWaitQuantum > std::chrono::milliseconds::zero()
                                          ? std::min(tRemaining, m_tWaitQuantum)
                                          : tRemaining;
                bool signaled{}, wait_failed{};
                try
                {
                    signaled = m_tOwner.m_tWait(tDirections, tTimeout);
                }
                catch (...)
                {
                    // 等待器属于外部 Reactor 边界；异常不能越过 Result 接口并跳过通道收尾。
                    wait_failed = true;
                }
                if (signaled)
                {
                    return Ready();
                }
                // Agent 认证也可能在 SSH socket 等待签名鉴权结果。独立的短轮询
                // 防止没有任务取消感知的 select 等待器一直阻塞到总截止时间。
                if (!wait_failed && tTimeout < tRemaining && Ready())
                {
                    continue;
                }
                m_bInterrupted = true;
                if (m_tCancelled)
                {
                    try
                    {
                        m_bWasCancelled = m_tCancelled();
                    }
                    catch (...)
                    {
                        m_bWasCancelled = true;
                    }
                }
                return false;
            }
        }
        int Retry(const std::function<int()> &nCall)
        {
            for (;;)
            {
                if (!Ready())
                {
                    return LIBSSH2_ERROR_SOCKET_TIMEOUT;
                }
                const int nResult = nCall();
                if (nResult != LIBSSH2_ERROR_EAGAIN)
                {
                    return nResult;
                }
                if (!wait())
                {
                    return LIBSSH2_ERROR_SOCKET_TIMEOUT;
                }
            }
        }
        LIBSSH2_CHANNEL *open()
        {
            for (;;)
            {
                if (!Ready())
                {
                    return nullptr;
                }
                if (auto *pChannel = libssh2_channel_open_session(m_tOwner.session))
                {
                    return pChannel;
                }
                if (libssh2_session_last_errno(m_tOwner.session) != LIBSSH2_ERROR_EAGAIN || !wait())
                {
                    return nullptr;
                }
            }
        }
        Status Failure(std::string_view sOperation, int nResult)
        {
            if (m_bInterrupted)
            {
                m_tOwner.AbortTransport();
                return {m_bWasCancelled ? ErrorCode::cancelled : ErrorCode::network_error,
                        m_bWasCancelled ? L"SSH command operation was cancelled."
                                        : L"SSH command operation exceeded its deadline or was interrupted."};
            }
            if (nResult == 0)
            {
                return {ErrorCode::protocol_error, L"SSH operation returned no channel or result."};
            }
            return m_tOwner.ResultStatus(sOperation, nResult);
        }
    };

    template <class Allocate, class Release>
    static Status CopyKeyboardResponses(Result<std::vector<std::string>> &arResult,
                                        std::size_t nExpected,
                                        LIBSSH2_USERAUTH_KBDINT_RESPONSE *pResponses,
                                        Allocate &&tAllocate,
                                        Release &&tRelease)
    {
        // 回调已转移出来的密码/OTP 不再属于 InteractiveAuthRequest；所有返回分支
        // 都在此擦除，包括响应数错误、分配失败及后续异常。
        struct TResponseWiper
        {
            Result<std::vector<std::string>> &m_arResult;
            ~TResponseWiper()
            {
                if (m_arResult)
                {
                    for (auto &tText : m_arResult.value())
                    {
                        TSensitiveStringGuard tWipe{tText};
                    }
                }
            }
        } tWipe{arResult};
        if (!arResult)
        {
            return arResult.status();
        }
        if (arResult.value().size() != nExpected)
        {
            return {ErrorCode::invalid_argument, L"Keyboard response count does not match prompts."};
        }
        if (nExpected != 0 && !pResponses)
        {
            return {ErrorCode::invalid_argument, L"Keyboard response storage is unavailable."};
        }
        struct TNativeResponses
        {
            LIBSSH2_USERAUTH_KBDINT_RESPONSE *m_pResponses;
            Release &m_tRelease;
            std::size_t m_nCount{};
            bool m_bCommitted{};
            ~TNativeResponses()
            {
                if (m_bCommitted)
                {
                    return;
                }
                for (std::size_t nIndex = 0; nIndex < m_nCount; ++nIndex)
                {
                    auto &tResponse = m_pResponses[nIndex];
                    volatile char *pAt = tResponse.text;
                    for (std::size_t nN = 0; nN <= tResponse.length; ++nN)
                    {
                        pAt[nN] = 0;
                    }
                    m_tRelease(tResponse.text);
                    tResponse.text = nullptr;
                    tResponse.length = 0;
                }
            }
        } tNative{pResponses, tRelease};
        for (std::size_t nIndex = 0; nIndex < nExpected; ++nIndex)
        {
            const auto &tText = arResult.value()[nIndex];
            if (tText.size() > (std::numeric_limits<unsigned int>::max)())
            {
                return {ErrorCode::invalid_argument, L"Keyboard response exceeds protocol bounds."};
            }
            auto *pAllocated = static_cast<char *>(tAllocate(tText.size() + 1));
            if (!pAllocated)
            {
                return {ErrorCode::io_error, L"Cannot allocate keyboard response."};
            }
            pResponses[nIndex].text = pAllocated;
            pResponses[nIndex].length = static_cast<unsigned int>(tText.size());
            ++tNative.m_nCount;
            std::memcpy(pAllocated, tText.data(), tText.size());
            pAllocated[tText.size()] = '\0';
        }
        // 成功后 native 响应归 libssh2，用完由库释放；不能在库消费之前擦掉。
        tNative.m_bCommitted = true;
        return Status::ok();
    }

    static void KeyboardCallback(const char *pName,
                                 int nNameLength,
                                 const char *pInstruction,
                                 int nInstructionLength,
                                 int nPromptCount,
                                 const LIBSSH2_USERAUTH_KBDINT_PROMPT *pPrompts,
                                 LIBSSH2_USERAUTH_KBDINT_RESPONSE *pResponses,
                                 void **pAbstract) noexcept
    {
        auto *pSelf = pAbstract != nullptr ? static_cast<Impl *>(*pAbstract) : nullptr;
        if (pSelf == nullptr)
        {
            return;
        }
        try
        {
            if (pSelf->m_pActiveKeyboard == nullptr || !pSelf->m_pActiveKeyboard->respond)
            {
                pSelf->m_tKeyboardError = {ErrorCode::unsupported,
                                           L"Keyboard-interactive authentication has no response callback."};
                return;
            }
            if (nPromptCount < 0 || (nPromptCount > 0 && (!pPrompts || !pResponses)))
            {
                pSelf->m_tKeyboardError = {ErrorCode::protocol_error, L"Keyboard-interactive prompts are invalid."};
                return;
            }
            std::vector<KeyboardPrompt> arConverted;
            arConverted.reserve(static_cast<std::size_t>(std::max(nPromptCount, 0)));
            for (int nIndex = 0; nIndex < nPromptCount; ++nIndex)
            {
                arConverted.push_back({std::string(reinterpret_cast<const char *>(pPrompts[nIndex].text),
                                                   static_cast<std::size_t>(pPrompts[nIndex].length)),
                                       pPrompts[nIndex].echo != 0});
            }
            auto tResult = pSelf->m_pActiveKeyboard->respond(
                std::string_view(pName != nullptr ? pName : "", static_cast<std::size_t>(std::max(nNameLength, 0))),
                std::string_view(pInstruction != nullptr ? pInstruction : "",
                                 static_cast<std::size_t>(std::max(nInstructionLength, 0))),
                arConverted,
                pSelf->m_pActiveKeyboard->cancelled);
            pSelf->m_tKeyboardError =
                CopyKeyboardResponses(tResult, arConverted.size(), pResponses, std::malloc, std::free);
        }
        catch (...)
        {
            // C 回调边界不能传播异常。只置无分配标记，离开 libssh2 后再构造错误消息。
            pSelf->m_bKeyboardCallbackFailed = true;
        }
    }

    SOCKET m_hSocket{INVALID_SOCKET};
    bool m_bOwnsSocket{};
    SessionConfig m_tConfig;
    SocketWaitCallback m_tWait;
    std::thread::id m_tOwner;
    LIBSSH2_SESSION *session{};
    bool m_bHandshakeDone{};
    bool m_bHostKeyVerified{};
    bool m_bAuthenticated{};
    bool m_bDisconnected{};
    bool m_bDestroyAttempted{};
    Status m_tDestroyStatus{ErrorCode::protocol_error,
                            L"SSH native finalization failed; Session is permanently fenced."};
    int m_nKeepalivePending{-1};
    const KeyboardInteractiveAuth *m_pActiveKeyboard{};
    Status m_tKeyboardError;
    bool m_bKeyboardCallbackFailed{};
    // Fixed slots include not-yet-open handles and parked failures. Raw handles
    // remain on libssh2's own session list; only session_free reclaims leftovers.
    std::mutex m_tAuxiliaryMutex;
    std::array<TAuxiliarySlot, 4> m_arAuxiliaries;
    TAuxiliarySlot *m_pAuxiliaryOpenSlot{};
    std::size_t m_nAuxiliaryCleanupCursor{};
};

namespace
{

Result<SOCKET> ConnectSocket(const SessionConfig &tConfig)
{
    if (winsock_runtime().result() != 0)
    {
        return Status{ErrorCode::network_error, L"WSAStartup failed."};
    }
    // DNS 和全部 IPv4/IPv6 候选共用建连预算，不能每个地址重新等待一个超时。
    const auto tDeadline = std::chrono::steady_clock::now() + tConfig.connect_timeout;
    auto tAddresses = ResolveSocketAddresses(tConfig.host, tConfig.port, tDeadline);
    if (!tAddresses)
    {
        return tAddresses.status();
    }
    for (const auto &tAddress : tAddresses.value())
    {
        if (std::chrono::steady_clock::now() >= tDeadline)
        {
            break;
        }
        const auto tCandidate = socket(tAddress.family, tAddress.socket_type, tAddress.protocol);
        if (tCandidate == INVALID_SOCKET)
        {
            continue;
        }
        u_long tNonblocking = 1;
        if (ioctlsocket(tCandidate, FIONBIO, &tNonblocking) != 0)
        {
            closesocket(tCandidate);
            continue;
        }
        const auto tConnected = ::connect(tCandidate, tAddress.native_address(), tAddress.address_length);
        if (tConnected == 0)
        {
            return tCandidate;
        }
        if (WSAGetLastError() != WSAEWOULDBLOCK)
        {
            closesocket(tCandidate);
            continue;
        }

        fd_set tWrites;
        fd_set tErrors;
        FD_ZERO(&tWrites);
        FD_ZERO(&tErrors);
        FD_SET(tCandidate, &tWrites);
        FD_SET(tCandidate, &tErrors);
        const auto tRemaining =
            std::chrono::ceil<std::chrono::microseconds>(tDeadline - std::chrono::steady_clock::now());
        if (tRemaining <= std::chrono::microseconds::zero())
        {
            closesocket(tCandidate);
            break;
        }
        timeval tTimeout{static_cast<long>(tRemaining.count() / 1'000'000),
                         static_cast<long>(tRemaining.count() % 1'000'000)};
        if (select(0, nullptr, &tWrites, &tErrors, &tTimeout) <= 0)
        {
            closesocket(tCandidate);
            continue;
        }
        int nSocketError = 0;
        int length = sizeof(nSocketError);
        if (getsockopt(tCandidate, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&nSocketError), &length) == 0 &&
            nSocketError == 0)
        {
            return tCandidate;
        }
        closesocket(tCandidate);
    }
    return Status{ErrorCode::network_error, L"Cannot connect to the SSH server within the configured timeout."};
}

} // namespace

SshSession::SshSession(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
SshSession::~SshSession() = default;

Result<std::shared_ptr<SshSession>> SshSession::connect(SessionConfig tConfig, SocketWaitCallback tWait)
{
    if (tConfig.host.empty() || tConfig.port == 0)
    {
        return Status{ErrorCode::invalid_argument, L"SSH host and port are required."};
    }
    if (libssh2_runtime().result() != 0)
    {
        return Status{ErrorCode::protocol_error, L"libssh2 initialization failed."};
    }
    auto tConnected = ConnectSocket(tConfig);
    if (!tConnected)
    {
        return tConnected.status();
    }
    return adopt_connected_socket(
        static_cast<std::uintptr_t>(tConnected.value()), true, std::move(tConfig), std::move(tWait));
}

Result<std::shared_ptr<SshSession>> SshSession::adopt_connected_socket(std::uintptr_t tNativeSocket,
                                                                       bool bTakeOwnership,
                                                                       SessionConfig tConfig,
                                                                       SocketWaitCallback tWait)
{
    struct TAdoptedSocket
    {
        SOCKET m_hValue{INVALID_SOCKET};
        ~TAdoptedSocket()
        {
            if (m_hValue != INVALID_SOCKET)
            {
                closesocket(m_hValue);
            }
        }
    } tSocketGuard{bTakeOwnership ? static_cast<SOCKET>(tNativeSocket) : INVALID_SOCKET};
    if (libssh2_runtime().result() != 0)
    {
        return Status{ErrorCode::protocol_error, L"libssh2 initialization failed."};
    }
    if (tNativeSocket == static_cast<std::uintptr_t>(INVALID_SOCKET))
    {
        return Status{ErrorCode::invalid_argument, L"Invalid connected socket."};
    }
    u_long tNonblocking = 1;
    if (ioctlsocket(static_cast<SOCKET>(tNativeSocket), FIONBIO, &tNonblocking) != 0)
    {
        return Status{ErrorCode::network_error, L"Cannot put the connected socket into non-blocking mode."};
    }
    auto tImpl = std::make_unique<Impl>(
        static_cast<SOCKET>(tNativeSocket), bTakeOwnership, std::move(tConfig), std::move(tWait));
    // Impl 完整构造后才转移；分配或固定诊断初始化抛出时，入口 guard 仍会回收 owned socket。
    tSocketGuard.m_hValue = INVALID_SOCKET;
    if (tImpl->session == nullptr)
    {
        return Status{ErrorCode::protocol_error, L"Cannot allocate libssh2 session."};
    }
    return std::shared_ptr<SshSession>(new SshSession(std::move(tImpl)));
}

Result<AsyncProgress> SshSession::advance_handshake()
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (m_pImpl->m_bHandshakeDone)
    {
        return AsyncProgress{};
    }
    const auto tResult = libssh2_session_handshake(m_pImpl->session, static_cast<libssh2_socket_t>(m_pImpl->m_hSocket));
    if (tResult == 0)
    {
        m_pImpl->m_bHandshakeDone = true;
        return AsyncProgress{};
    }
    if (tResult == LIBSSH2_ERROR_EAGAIN)
    {
        return AsyncProgress{AsyncState::would_block, m_pImpl->Directions()};
    }
    return Status{MapError(tResult), LibsshErrorMessage(m_pImpl->session, "SSH handshake", tResult)};
}

WaitDirection SshSession::blocked_directions() const
{
    if (m_pImpl->m_tOwner != std::this_thread::get_id())
    {
        return WaitDirection::none;
    }
    return m_pImpl->Directions();
}
bool SshSession::handshake_complete() const noexcept
{
    return m_pImpl->m_bHandshakeDone;
}
bool SshSession::authenticated() const noexcept
{
    return m_pImpl->m_bAuthenticated;
}

Result<HostKeyInfo> SshSession::inspect_known_host(const std::filesystem::path &sKnownHostsFile)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    std::scoped_lock tKnownHostsLock(tKnownHostsMutex);
    if (!m_pImpl->m_bHandshakeDone)
    {
        return Status{ErrorCode::protocol_error, L"Host key cannot be checked before SSH handshake completes."};
    }
    std::size_t nKeyLength = 0;
    int nKeyType = 0;
    const auto *pKey = libssh2_session_hostkey(m_pImpl->session, &nKeyLength, &nKeyType);
    const auto tKeyMask = KnownKeyMask(nKeyType);
    if (pKey == nullptr || tKeyMask == 0)
    {
        return Status{ErrorCode::unsupported, L"Unsupported SSH host-key algorithm."};
    }
    auto *pHosts = libssh2_knownhost_init(m_pImpl->session);
    if (pHosts == nullptr)
    {
        return Status{ErrorCode::protocol_error, L"Cannot initialize known-hosts parser."};
    }
    struct TGuard
    {
        LIBSSH2_KNOWNHOSTS *m_pValue;
        ~TGuard()
        {
            libssh2_knownhost_free(m_pValue);
        }
    } tGuard{pHosts};
    if (std::filesystem::exists(sKnownHostsFile))
    {
        const auto tFilename = PathUtf8(sKnownHostsFile);
        if (libssh2_knownhost_readfile(pHosts, tFilename.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH) < 0)
        {
            return Status{ErrorCode::io_error, L"Cannot read known_hosts."};
        }
    }
    struct libssh2_knownhost *pMatched = nullptr;
    const auto tChecked =
        libssh2_knownhost_checkp(pHosts,
                                 m_pImpl->m_tConfig.host.c_str(),
                                 m_pImpl->m_tConfig.port,
                                 pKey,
                                 nKeyLength,
                                 LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | tKeyMask,
                                 &pMatched);
    HostKeyState tState;
    if (tChecked == LIBSSH2_KNOWNHOST_CHECK_MATCH)
    {
        tState = HostKeyState::matched;
    }
    else if (tChecked == LIBSSH2_KNOWNHOST_CHECK_NOTFOUND)
    {
        tState = HostKeyState::not_found;
    }
    else if (tChecked == LIBSSH2_KNOWNHOST_CHECK_MISMATCH)
    {
        tState = HostKeyState::mismatch;
    }
    else
    {
        return Status{ErrorCode::protocol_error, L"Known-hosts verification failed."};
    }
    m_pImpl->m_bHostKeyVerified = tState == HostKeyState::matched;
    return HostKeyInfo{tState, HostkeyAlgorithm(nKeyType), Sha256Fingerprint(m_pImpl->session)};
}

Status SshSession::accept_host_key(const std::filesystem::path &sKnownHostsFile, bool bReplaceChanged)
{
    std::scoped_lock tKnownHostsLock(tKnownHostsMutex);
    auto tInspected = inspect_known_host(sKnownHostsFile);
    if (!tInspected)
    {
        return tInspected.status();
    }
    if (tInspected.value().state == HostKeyState::matched)
    {
        return Status::ok();
    }
    if (tInspected.value().state == HostKeyState::mismatch && !bReplaceChanged)
    {
        return {ErrorCode::host_key_rejected, L"Host key changed; explicit replacement approval is required."};
    }

    std::size_t nKeyLength = 0;
    int nKeyType = 0;
    const auto *pKey = libssh2_session_hostkey(m_pImpl->session, &nKeyLength, &nKeyType);
    const auto tKeyMask = KnownKeyMask(nKeyType);
    auto *pHosts = libssh2_knownhost_init(m_pImpl->session);
    if (pHosts == nullptr)
    {
        return {ErrorCode::protocol_error, L"Cannot initialize known-hosts parser."};
    }
    struct TGuard
    {
        LIBSSH2_KNOWNHOSTS *m_pValue;
        ~TGuard()
        {
            libssh2_knownhost_free(m_pValue);
        }
    } tGuard{pHosts};
    const auto tFilename = PathUtf8(sKnownHostsFile);
    if (std::filesystem::exists(sKnownHostsFile) &&
        libssh2_knownhost_readfile(pHosts, tFilename.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH) < 0)
    {
        return {ErrorCode::io_error, L"Cannot read known_hosts."};
    }
    struct libssh2_knownhost *pExisting = nullptr;
    const auto tChecked =
        libssh2_knownhost_checkp(pHosts,
                                 m_pImpl->m_tConfig.host.c_str(),
                                 m_pImpl->m_tConfig.port,
                                 pKey,
                                 nKeyLength,
                                 LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | tKeyMask,
                                 &pExisting);
    if (tChecked == LIBSSH2_KNOWNHOST_CHECK_MISMATCH && bReplaceChanged && pExisting != nullptr)
    {
        if (libssh2_knownhost_del(pHosts, pExisting) != 0)
        {
            return {ErrorCode::io_error, L"Cannot remove changed known-host entry."};
        }
    }
    else if (tChecked == LIBSSH2_KNOWNHOST_CHECK_MISMATCH && bReplaceChanged)
    {
        return {ErrorCode::protocol_error, L"Changed host key could not be located for safe replacement."};
    }
    std::string sHost = m_pImpl->m_tConfig.port == 22
                            ? m_pImpl->m_tConfig.host
                            : "[" + m_pImpl->m_tConfig.host + "]:" + std::to_string(m_pImpl->m_tConfig.port);
    constexpr std::string_view sComment = "SLink";
    if (libssh2_knownhost_addc(pHosts,
                               sHost.data(),
                               nullptr,
                               const_cast<char *>(pKey),
                               nKeyLength,
                               sComment.data(),
                               sComment.size(),
                               LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | tKeyMask,
                               nullptr) != 0)
    {
        return {ErrorCode::io_error, L"Cannot add known-host entry."};
    }
    if (!sKnownHostsFile.parent_path().empty())
    {
        std::error_code tDirectoryError;
        std::filesystem::create_directories(sKnownHostsFile.parent_path(), tDirectoryError);
        if (tDirectoryError)
        {
            return {ErrorCode::io_error, L"Cannot create known_hosts directory."};
        }
    }
    const auto tTemporary = sKnownHostsFile.parent_path() /
                            (sKnownHostsFile.filename().wstring() + L".SLink.tmp." +
                             std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) +
                             L"." + std::to_wstring(nKnownHostsTempSequence.fetch_add(1, std::memory_order_relaxed)));
    const auto tTemporaryFilename = PathUtf8(tTemporary);
    if (libssh2_knownhost_writefile(pHosts, tTemporaryFilename.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH) != 0)
    {
        return {ErrorCode::io_error, L"Cannot write known_hosts."};
    }
    if (!MoveFileExW(tTemporary.c_str(), sKnownHostsFile.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        const DWORD nMoveError = GetLastError();
        DeleteFileW(tTemporary.c_str());
        return {ErrorCode::io_error,
                L"Cannot atomically replace known_hosts (Windows error " + std::to_wstring(nMoveError) + L")."};
    }
    m_pImpl->m_bHostKeyVerified = true;
    return Status::ok();
}

Status SshSession::authenticate(const PasswordAuth &tAuth)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (!m_pImpl->m_bHandshakeDone)
    {
        return {ErrorCode::protocol_error, L"Authentication requires a completed handshake."};
    }
    if (!m_pImpl->m_bHostKeyVerified)
    {
        return {ErrorCode::host_key_rejected, L"Authentication is blocked until the host key is verified."};
    }
    if (tAuth.username.empty())
    {
        return {ErrorCode::invalid_argument, L"Authentication username is required."};
    }
    const auto tResult = m_pImpl->Retry(
        [&]
        {
            return libssh2_userauth_password_ex(m_pImpl->session,
                                                tAuth.username.data(),
                                                static_cast<unsigned int>(tAuth.username.size()),
                                                tAuth.password.data(),
                                                static_cast<unsigned int>(tAuth.password.size()),
                                                nullptr);
        });
    const auto tStatus = m_pImpl->ResultStatus("Password authentication", tResult);
    if (tStatus)
    {
        m_pImpl->m_bAuthenticated = true;
    }
    return tStatus;
}

Status SshSession::authenticate(const PrivateKeyAuth &tAuth)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (!m_pImpl->m_bHandshakeDone)
    {
        return {ErrorCode::protocol_error, L"Authentication requires a completed handshake."};
    }
    if (!m_pImpl->m_bHostKeyVerified)
    {
        return {ErrorCode::host_key_rejected, L"Authentication is blocked until the host key is verified."};
    }
    if (tAuth.username.empty() || tAuth.private_key.empty())
    {
        return {ErrorCode::invalid_argument, L"Username and in-memory private key are required."};
    }
    const auto *pPublicData = tAuth.public_key.empty() ? nullptr : tAuth.public_key.data();
    const auto *pPassphrase = tAuth.passphrase.empty() ? nullptr : tAuth.passphrase.c_str();
    const auto tResult = m_pImpl->Retry(
        [&]
        {
            return libssh2_userauth_publickey_frommemory(m_pImpl->session,
                                                         tAuth.username.data(),
                                                         tAuth.username.size(),
                                                         pPublicData,
                                                         tAuth.public_key.size(),
                                                         tAuth.private_key.data(),
                                                         tAuth.private_key.size(),
                                                         pPassphrase);
        });
    const auto tStatus = m_pImpl->ResultStatus("Private-key authentication", tResult);
    if (tStatus)
    {
        m_pImpl->m_bAuthenticated = true;
    }
    return tStatus;
}

Status SshSession::authenticate(const AgentAuth &tAuth)
{
    return authenticate(tAuth, m_pImpl->m_tConfig.io_timeout, {});
}

Status
SshSession::authenticate(const AgentAuth &tAuth, std::chrono::milliseconds tTimeout, OperationCancelled tCancelled)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (!m_pImpl->m_bHandshakeDone)
    {
        return {ErrorCode::protocol_error, L"Authentication requires a completed handshake."};
    }
    if (!m_pImpl->m_bHostKeyVerified)
    {
        return {ErrorCode::host_key_rejected, L"Authentication is blocked until the host key is verified."};
    }
    if (tAuth.username.empty())
    {
        return {ErrorCode::invalid_argument, L"Authentication username is required."};
    }
    if (tTimeout <= std::chrono::milliseconds::zero() || tTimeout > std::chrono::minutes(5))
    {
        return {ErrorCode::invalid_argument, L"Invalid Agent authentication timeout."};
    }
    Impl::TBoundedOperation tOperation(*m_pImpl, tTimeout, std::move(tCancelled));
    tOperation.m_tWaitQuantum = std::chrono::milliseconds(25);
    const auto tFailure = [&](std::string_view sName, int nResult)
    {
        (void)tOperation.Ready();
        if (tOperation.m_bInterrupted)
        {
            m_pImpl->AbortTransport();
            return Status{tOperation.m_bWasCancelled ? ErrorCode::cancelled : ErrorCode::network_error,
                          tOperation.m_bWasCancelled ? L"Agent authentication was cancelled."
                                                     : L"Agent authentication exceeded its deadline."};
        }
        if (nResult == LIBSSH2_ERROR_AGENT_PROTOCOL)
        {
            return Status{ErrorCode::protocol_error,
                          L"Windows OpenSSH Agent returned invalid data or closed its pipe."};
        }
        return tOperation.Failure(sName, nResult);
    };
    if (!tOperation.Ready())
    {
        return tFailure("Agent connection", LIBSSH2_ERROR_SOCKET_TIMEOUT);
    }
    CWindowsOpenSshAgent tAgent(
        [&]
        {
            return tOperation.Ready();
        });
    auto tResult = tAgent.Connect();
    if (tResult != 0 || !tOperation.Ready())
    {
        return tFailure("Agent connection", tResult);
    }
    std::vector<CWindowsOpenSshAgent::Bytes> arKeys;
    tResult = tAgent.Identities(arKeys);
    if (tResult != 0 || !tOperation.Ready())
    {
        return tFailure("Agent identity listing", tResult);
    }
    for (const auto &tKey : arKeys)
    {
        CWindowsOpenSshAgent::TSignContext tContext{tAgent, tKey};
        void *pAbstract = &tContext;
        tResult = tOperation.Retry(
            [&]
            {
                // RSA 签名算法回退可能经历 EAGAIN，随后服务器直接拒绝而不再次签名。
                // 旧回调错误不能泄漏到这次调用，误阻止枚举剩余身份。
                tContext.m_nError = 0;
                return libssh2_userauth_publickey(m_pImpl->session,
                                                  tAuth.username.c_str(),
                                                  tKey.data(),
                                                  tKey.size(),
                                                  CWindowsOpenSshAgent::Sign,
                                                  &pAbstract);
            });
        if (!tOperation.Ready())
        {
            return tFailure("Agent authentication", tResult);
        }
        if (tResult == 0)
        {
            m_pImpl->m_bAuthenticated = true;
            return Status::ok();
        }
        if (tResult == LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED && tContext.m_nError &&
            tContext.m_nError != LIBSSH2_ERROR_AUTHENTICATION_FAILED)
        {
            return tFailure("Agent signing", tContext.m_nError);
        }
        if (tResult != LIBSSH2_ERROR_AUTHENTICATION_FAILED && tResult != LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED)
        {
            return tFailure("Agent authentication", tResult);
        }
    }
    return {ErrorCode::authentication_failed, L"No OpenSSH agent identity authenticated successfully."};
}

Status SshSession::authenticate(const KeyboardInteractiveAuth &tAuth)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (!m_pImpl->m_bHandshakeDone)
    {
        return {ErrorCode::protocol_error, L"Authentication requires a completed handshake."};
    }
    if (!m_pImpl->m_bHostKeyVerified)
    {
        return {ErrorCode::host_key_rejected, L"Authentication is blocked until the host key is verified."};
    }
    if (!tAuth.respond)
    {
        return {ErrorCode::unsupported, L"Keyboard-interactive authentication requires a secure prompt callback."};
    }
    m_pImpl->m_pActiveKeyboard = &tAuth;
    struct TActiveKeyboardGuard
    {
        Impl &m_tOwner;
        ~TActiveKeyboardGuard()
        {
            m_tOwner.m_pActiveKeyboard = nullptr;
        }
    } tActive{*m_pImpl};
    m_pImpl->m_tKeyboardError = Status::ok();
    m_pImpl->m_bKeyboardCallbackFailed = false;
    const auto tResult = m_pImpl->Retry(
        [&]
        {
            return libssh2_userauth_keyboard_interactive_ex(m_pImpl->session,
                                                            tAuth.username.data(),
                                                            static_cast<unsigned int>(tAuth.username.size()),
                                                            &Impl::KeyboardCallback);
        });
    m_pImpl->m_pActiveKeyboard = nullptr;
    if (m_pImpl->m_bKeyboardCallbackFailed)
    {
        return {ErrorCode::io_error, L"Keyboard-interactive response callback failed."};
    }
    if (!m_pImpl->m_tKeyboardError)
    {
        return m_pImpl->m_tKeyboardError;
    }
    const auto tStatus = m_pImpl->ResultStatus("Keyboard-interactive authentication", tResult);
    if (tStatus)
    {
        m_pImpl->m_bAuthenticated = true;
    }
    return tStatus;
}

const SessionConfig &SshSession::config() const noexcept
{
    return m_pImpl->m_tConfig;
}
Status SshSession::configure_keepalive(const std::chrono::seconds tInterval, const bool bWantReply)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (m_pImpl->m_nKeepalivePending != -1)
    {
        return {ErrorCode::conflict, L"Cannot reconfigure an in-flight SSH keepalive."};
    }
    if (tInterval.count() < 0 ||
        static_cast<std::uint64_t>(tInterval.count()) > (std::numeric_limits<unsigned int>::max)())
    {
        return {ErrorCode::invalid_argument, L"SSH keepalive interval is outside the supported range."};
    }
    libssh2_keepalive_config(m_pImpl->session, bWantReply ? 1 : 0, static_cast<unsigned int>(tInterval.count()));
    return Status::ok();
}

Result<AsyncProgress> SshSession::advance_keepalive()
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (!m_pImpl->m_bAuthenticated || m_pImpl->m_bDisconnected)
    {
        return Status{ErrorCode::protocol_error, L"SSH keepalive requires a live authenticated session."};
    }
    int nSecondsToNext = 0;
    const int nResult = slink_ssh_keepalive_step(m_pImpl->session, &m_pImpl->m_nKeepalivePending, &nSecondsToNext);
    if (nResult == LIBSSH2_ERROR_EAGAIN)
    {
        return AsyncProgress{AsyncState::would_block, m_pImpl->Directions()};
    }
    if (nResult != 0)
    {
        return m_pImpl->ResultStatus("SSH keepalive", nResult);
    }
    return AsyncProgress{};
}
Status SshSession::send_keepalive()
{
    for (;;)
    {
        auto tProgress = advance_keepalive();
        if (!tProgress)
        {
            return tProgress.status();
        }
        if (tProgress.value().state == AsyncState::complete)
        {
            return Status::ok();
        }
        if (!m_pImpl->m_tWait(tProgress.value().wait_for, m_pImpl->m_tConfig.io_timeout))
        {
            m_pImpl->AbortTransport();
            return {ErrorCode::network_error, L"SSH keepalive wait failed; transport was fenced."};
        }
    }
}
Status SshSession::abandon()
{
    if (m_pImpl->m_tOwner != std::this_thread::get_id())
    {
        return {ErrorCode::invalid_argument, L"SSH native finalization requires its owning thread."};
    }
    return m_pImpl->AbandonNative();
}
bool SshSession::native_closed() const noexcept
{
    return m_pImpl->session == nullptr;
}
bool SshSession::is_owner_thread() const noexcept
{
    return m_pImpl->m_tOwner == std::this_thread::get_id();
}

Status SshSession::set_socket_waiter(SocketWaitCallback tWait)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (!tWait)
    {
        return {ErrorCode::invalid_argument, L"Socket wait callback cannot be empty."};
    }
    m_pImpl->m_tWait = std::move(tWait);
    return Status::ok();
}
std::uintptr_t SshSession::native_socket() const noexcept
{
    return static_cast<std::uintptr_t>(m_pImpl->m_hSocket);
}

Status SshSession::disconnect()
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    const auto tResult = m_pImpl->Retry(
        [&]
        {
            return libssh2_session_disconnect_ex(
                m_pImpl->session, SSH_DISCONNECT_BY_APPLICATION, "SLink disconnect", "");
        });
    if (tResult == 0)
    {
        m_pImpl->m_bDisconnected = true;
    }
    return m_pImpl->ResultStatus("SSH disconnect", tResult);
}

class ShellChannel::Impl
{
public:
    Impl(std::shared_ptr<SshSession> pParent, LIBSSH2_CHANNEL *pValue) : session(std::move(pParent)), m_pChannel(pValue)
    {
    }
    ~Impl()
    {
        if (m_pChannel != nullptr)
        {
            session->m_pImpl->ReleaseChannel(m_pChannel);
        }
    }
    std::shared_ptr<SshSession> session;
    LIBSSH2_CHANNEL *m_pChannel{};
    std::optional<std::pair<std::uint32_t, std::uint32_t>> m_nPendingResize;
};

ShellChannel::ShellChannel(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
ShellChannel::~ShellChannel() = default;
bool ShellChannel::belongs_to(const SshSession &tSession) const noexcept
{
    return m_pImpl->session.get() == &tSession;
}

class AuxiliaryChannel::Impl
{
public:
    Impl(std::shared_ptr<SshSession> pParent, std::size_t nSlotIndex)
        : session(std::move(pParent)), m_nIndex(nSlotIndex)
    {
    }
    ~Impl()
    {
        if (!m_bReserved)
        {
            return;
        }
        auto &tParent = *session->m_pImpl;
        std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
        auto &tSlot = tParent.m_arAuxiliaries[m_nIndex];
        // No libssh2 call, including on a non-owner thread. Parent lifetime must
        // still be owned by the Reactor so releasing this reference is harmless.
        if (tSlot.m_tPhase == SshSession::Impl::AuxiliaryPhase::created ||
            tSlot.m_tPhase == SshSession::Impl::AuxiliaryPhase::closed)
        {
            SshSession::Impl::ClearAuxiliaryBuffers(tSlot);
            tSlot = {};
        }
        else
        {
            tSlot.m_bRetired = true;
            tSlot.m_tCloseRequested = true;
        }
    }
    std::shared_ptr<SshSession> session;
    std::size_t m_nIndex;
    bool m_bReserved{};
};

AuxiliaryChannel::AuxiliaryChannel(std::unique_ptr<Impl> pImpl) : m_pImpl(std::move(pImpl))
{
}
AuxiliaryChannel::~AuxiliaryChannel() = default;

Result<std::unique_ptr<AuxiliaryChannel>> SshSession::create_auxiliary_channel(std::string sCommand)
{
    TSensitiveStringGuard tCommandGuard{sCommand};
    if (const auto tStatus = m_pImpl->RequireOwner(); !tStatus)
    {
        return tStatus;
    }
    if (sCommand.empty() || sCommand.size() > 64 * 1024 || sCommand.find('\0') != sCommand.npos)
    {
        return Status{ErrorCode::invalid_argument, L"Invalid auxiliary exec command."};
    }
    if (!m_pImpl->m_bAuthenticated)
    {
        return Status{ErrorCode::authentication_failed, L"Auxiliary channel requires authentication."};
    }
    std::scoped_lock tLock(m_pImpl->m_tAuxiliaryMutex);
    for (std::size_t nI = 0; nI < m_pImpl->m_arAuxiliaries.size(); ++nI)
    {
        auto &tSlot = m_pImpl->m_arAuxiliaries[nI];
        if (tSlot.m_tPhase != Impl::AuxiliaryPhase::unused)
        {
            continue;
        }
        // Allocate wrappers before claiming the slot; allocation failure cannot
        // strand quota or invoke a locking retirement destructor under this lock.
        auto tState = std::make_unique<AuxiliaryChannel::Impl>(shared_from_this(), nI);
        auto tResult = std::unique_ptr<AuxiliaryChannel>(new AuxiliaryChannel(std::move(tState)));
        // Copy then wipe the by-value parameter on every exit, including its
        // full live SSO range. An ordinary string move can leave a nonce tail.
        tSlot.m_sCommand = sCommand;
        tSlot.m_tPhase = Impl::AuxiliaryPhase::created;
        tResult->m_pImpl->m_bReserved = true;
        return tResult;
    }
    return Status{ErrorCode::conflict, L"Auxiliary channel quota exhausted."};
}

Result<AsyncProgress> SshSession::advance_auxiliary_cleanup()
{
    if (const auto tStatus = m_pImpl->RequireOwner(); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(m_pImpl->m_tAuxiliaryMutex);
    auto tSelected = m_pImpl->m_arAuxiliaries.size();
    // Do not alternate retired operations across EAGAIN. This only arbitrates
    // the cleanup slots; it is not a gate for ordinary PTY/session operations.
    for (std::size_t nI = 0; nI < m_pImpl->m_arAuxiliaries.size(); ++nI)
    {
        const auto &tSlot = m_pImpl->m_arAuxiliaries[nI];
        if (tSlot.m_bRetired && !tSlot.m_bParked && tSlot.m_tPending != Impl::AuxiliaryPending::none)
        {
            tSelected = nI;
            break;
        }
    }
    if (tSelected == m_pImpl->m_arAuxiliaries.size())
    {
        for (std::size_t nN = 0; nN < m_pImpl->m_arAuxiliaries.size(); ++nN)
        {
            const auto tI = m_pImpl->m_nAuxiliaryCleanupCursor++ % m_pImpl->m_arAuxiliaries.size();
            if (m_pImpl->m_arAuxiliaries[tI].m_bRetired && !m_pImpl->m_arAuxiliaries[tI].m_bParked)
            {
                tSelected = tI;
                break;
            }
        }
    }
    if (tSelected == m_pImpl->m_arAuxiliaries.size())
    {
        return AsyncProgress{};
    }
    auto &tSlot = m_pImpl->m_arAuxiliaries[tSelected];
    auto tProgress = m_pImpl->AdvanceAuxiliaryClose(tSlot);
    if (tSlot.m_tPhase == Impl::AuxiliaryPhase::closed)
    {
        Impl::ClearAuxiliaryBuffers(tSlot);
        tSlot = {};
    }
    if (!tProgress)
    {
        return tProgress.status();
    }
    for (const auto &tRemaining : m_pImpl->m_arAuxiliaries)
    {
        if (tRemaining.m_bRetired && !tRemaining.m_bParked)
        {
            return AsyncProgress{AsyncState::would_block, tProgress.value().wait_for};
        }
    }
    return AsyncProgress{};
}

Result<AsyncProgress> AuxiliaryChannel::advance_open()
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    if (const auto tStatus = tParent.RequireOwner(); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    auto &tSlot = tParent.m_arAuxiliaries[m_pImpl->m_nIndex];
    if (tSlot.m_tCloseRequested)
    {
        return Status{ErrorCode::conflict, L"Auxiliary channel is closing."};
    }
    return tParent.AdvanceAuxiliaryOpen(tSlot);
}

Result<ChannelIo> AuxiliaryChannel::read(std::span<std::byte> arOutput, bool bStderrStream)
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    if (const auto tStatus = tParent.RequireOwner(); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    auto &tSlot = tParent.m_arAuxiliaries[m_pImpl->m_nIndex];
    const auto tOperation =
        bStderrStream ? SshSession::Impl::AuxiliaryPending::read_err : SshSession::Impl::AuxiliaryPending::read_out;
    if (tSlot.m_tPhase != SshSession::Impl::AuxiliaryPhase::open || tSlot.m_tCloseRequested ||
        (tSlot.m_tPending != SshSession::Impl::AuxiliaryPending::none && tSlot.m_tPending != tOperation))
    {
        return Status{ErrorCode::conflict, L"Auxiliary read conflicts with an in-flight operation."};
    }
    if (arOutput.empty() || arOutput.size() > 64 * 1024)
    {
        return Status{ErrorCode::invalid_argument, L"Invalid auxiliary read size."};
    }
    if (tSlot.m_tPending == tOperation && tSlot.m_nPendingReadSize != arOutput.size())
    {
        return Status{ErrorCode::invalid_argument, L"Auxiliary read retry changed its size."};
    }
    const auto tResult = libssh2_channel_read_ex(tSlot.m_pChannel,
                                                 bStderrStream ? SSH_EXTENDED_DATA_STDERR : 0,
                                                 reinterpret_cast<char *>(arOutput.data()),
                                                 arOutput.size());
    if (tResult == LIBSSH2_ERROR_EAGAIN)
    {
        const auto tDirections = tParent.Directions();
        // A plain inbound wait has no pending window-adjust packet. Pin reads
        // conservatively when a write (or unknown) direction may be involved.
        tSlot.m_tPending = tDirections == WaitDirection::read ? SshSession::Impl::AuxiliaryPending::none : tOperation;
        tSlot.m_nPendingReadSize = arOutput.size();
        return ChannelIo{0, false, tDirections};
    }
    tSlot.m_tPending = SshSession::Impl::AuxiliaryPending::none;
    if (tResult < 0)
    {
        return tParent.AuxiliaryError(static_cast<int>(tResult));
    }
    return ChannelIo{static_cast<std::size_t>(tResult), libssh2_channel_eof(tSlot.m_pChannel) != 0};
}

Result<ChannelIo> AuxiliaryChannel::write(std::span<const std::byte> arInput)
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    if (const auto tStatus = tParent.RequireOwner(); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    auto &tSlot = tParent.m_arAuxiliaries[m_pImpl->m_nIndex];
    if (tSlot.m_tPhase != SshSession::Impl::AuxiliaryPhase::open || tSlot.m_tCloseRequested ||
        (tSlot.m_tPending != SshSession::Impl::AuxiliaryPending::none &&
         tSlot.m_tPending != SshSession::Impl::AuxiliaryPending::write))
    {
        return Status{ErrorCode::conflict, L"Auxiliary write conflicts with an in-flight operation."};
    }
    if (arInput.empty() || arInput.size() > 64 * 1024)
    {
        return Status{ErrorCode::invalid_argument, L"Invalid auxiliary write size."};
    }
    const std::string_view sBytes(reinterpret_cast<const char *>(arInput.data()), arInput.size());
    if (tSlot.m_tPending == SshSession::Impl::AuxiliaryPending::write)
    {
        if (sBytes != tSlot.m_sPendingWrite)
        {
            return Status{ErrorCode::invalid_argument, L"Auxiliary write retry changed its bytes."};
        }
    }
    else
    {
        tSlot.m_sPendingWrite.assign(sBytes);
    }
    const auto tResult =
        libssh2_channel_write_ex(tSlot.m_pChannel, 0, tSlot.m_sPendingWrite.data(), tSlot.m_sPendingWrite.size());
    if (tResult == LIBSSH2_ERROR_EAGAIN)
    {
        tSlot.m_tPending = SshSession::Impl::AuxiliaryPending::write;
        return ChannelIo{0, false, tParent.Directions()};
    }
    tSlot.m_tPending = SshSession::Impl::AuxiliaryPending::none;
    SshSession::Impl::ClearAuxiliaryWrite(tSlot);
    if (tResult < 0)
    {
        return tParent.AuxiliaryError(static_cast<int>(tResult));
    }
    return ChannelIo{static_cast<std::size_t>(tResult), libssh2_channel_eof(tSlot.m_pChannel) != 0};
}

Status AuxiliaryChannel::request_close()
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    if (const auto tStatus = tParent.RequireOwner(); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    tParent.m_arAuxiliaries[m_pImpl->m_nIndex].m_tCloseRequested = true;
    return Status::ok();
}

Result<AsyncProgress> AuxiliaryChannel::advance_close()
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    if (const auto tStatus = tParent.RequireOwner(); !tStatus)
    {
        return tStatus;
    }
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    return tParent.AdvanceAuxiliaryClose(tParent.m_arAuxiliaries[m_pImpl->m_nIndex]);
}

bool AuxiliaryChannel::opened() const
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    const auto &tSlot = tParent.m_arAuxiliaries[m_pImpl->m_nIndex];
    return tSlot.m_tPhase == SshSession::Impl::AuxiliaryPhase::open && !tSlot.m_tCloseRequested;
}

bool AuxiliaryChannel::closed() const
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    return tParent.m_arAuxiliaries[m_pImpl->m_nIndex].m_tPhase == SshSession::Impl::AuxiliaryPhase::closed;
}

bool AuxiliaryChannel::busy() const
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    return tParent.m_arAuxiliaries[m_pImpl->m_nIndex].m_tPending != SshSession::Impl::AuxiliaryPending::none;
}
bool AuxiliaryChannel::rejected() const
{
    auto &tParent = *m_pImpl->session->m_pImpl;
    std::scoped_lock tLock(tParent.m_tAuxiliaryMutex);
    return tParent.m_arAuxiliaries[m_pImpl->m_nIndex].m_bStartupRejected;
}

Result<std::unique_ptr<ShellChannel>>
SshSession::open_shell(std::string sTerminalType, std::uint32_t nColumns, std::uint32_t nRows)
{
    return open_terminal_channel(std::move(sTerminalType), nColumns, nRows, {}, m_pImpl->m_tConfig.io_timeout, {});
}

Result<std::unique_ptr<ShellChannel>> SshSession::open_pty_command(std::string sTerminalType,
                                                                   std::uint32_t nColumns,
                                                                   std::uint32_t nRows,
                                                                   std::string sCommand,
                                                                   std::chrono::milliseconds tTimeout,
                                                                   OperationCancelled tCancelled)
{
    if (sCommand.empty())
    {
        return Status{ErrorCode::invalid_argument, L"PTY command cannot be empty."};
    }
    return open_terminal_channel(
        std::move(sTerminalType), nColumns, nRows, std::move(sCommand), tTimeout, std::move(tCancelled));
}

Result<std::unique_ptr<ShellChannel>> SshSession::open_terminal_channel(std::string sTerminalType,
                                                                        std::uint32_t nColumns,
                                                                        std::uint32_t nRows,
                                                                        std::string sCommand,
                                                                        std::chrono::milliseconds tTimeout,
                                                                        OperationCancelled tCancelled)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (sTerminalType.empty() || sTerminalType.size() > 128 || sTerminalType.find('\0') != std::string::npos ||
        !nColumns || !nRows || nColumns > static_cast<std::uint32_t>(INT_MAX) ||
        nRows > static_cast<std::uint32_t>(INT_MAX) || sCommand.size() > 64 * 1024 ||
        sCommand.find('\0') != std::string::npos || tTimeout <= std::chrono::milliseconds::zero() ||
        tTimeout > std::chrono::minutes(1))
    {
        return Status{ErrorCode::invalid_argument, L"Invalid PTY command parameters."};
    }
    if (!m_pImpl->m_bAuthenticated)
    {
        return Status{ErrorCode::authentication_failed, L"Shell channel requires an authenticated session."};
    }
    Impl::TBoundedOperation tOperation(*m_pImpl, tTimeout, std::move(tCancelled));
    auto *pChannel = tOperation.open();
    if (pChannel == nullptr)
    {
        const auto tError = libssh2_session_last_errno(m_pImpl->session);
        return tOperation.Failure("Open shell channel", tError);
    }
    Impl::TChannelOwner tOwner{m_pImpl.get(), pChannel};
    auto tResult = tOperation.Retry(
        [&]
        {
            return libssh2_channel_request_pty_ex(pChannel,
                                                  sTerminalType.data(),
                                                  static_cast<unsigned int>(sTerminalType.size()),
                                                  nullptr,
                                                  0,
                                                  static_cast<int>(nColumns),
                                                  static_cast<int>(nRows),
                                                  0,
                                                  0);
        });
    if (tResult == 0)
    {
        tResult = tOperation.Retry(
            [&]
            {
                return sCommand.empty()
                           ? libssh2_channel_shell(pChannel)
                           : libssh2_channel_process_startup(
                                 pChannel, "exec", 4, sCommand.data(), static_cast<unsigned int>(sCommand.size()));
            });
    }
    if (tResult != 0)
    {
        return tOperation.Failure("Start PTY shell", tResult);
    }
    // 所有可能抛 bad_alloc 的包装器分配先用空 channel 完成。任一步分配失败都由
    // ChannelOwner 回收原生句柄，不能在 make_unique/new 之间出现泄漏或双重释放。
    auto tState = std::make_unique<ShellChannel::Impl>(shared_from_this(), nullptr);
    auto tShell = std::unique_ptr<ShellChannel>(new ShellChannel(std::move(tState)));
    tShell->m_pImpl->m_pChannel = tOwner.release();
    return tShell;
}

Result<CommandResult> SshSession::execute_command(std::string sCommand,
                                                  std::size_t nMaximumOutput,
                                                  std::chrono::milliseconds tTimeout,
                                                  OperationCancelled tCancelled)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (sCommand.empty() || sCommand.size() > 64 * 1024 || sCommand.find('\0') != std::string::npos ||
        nMaximumOutput > 1024 * 1024 || tTimeout <= std::chrono::milliseconds::zero() ||
        tTimeout > std::chrono::minutes(1))
    {
        return Status{ErrorCode::invalid_argument, L"Invalid SSH command parameters."};
    }
    if (!m_pImpl->m_bAuthenticated)
    {
        return Status{ErrorCode::authentication_failed, L"Command channel requires an authenticated session."};
    }
    Impl::TBoundedOperation tOperation(*m_pImpl, tTimeout, std::move(tCancelled));
    auto *pChannel = tOperation.open();
    if (!pChannel)
    {
        return tOperation.Failure("Open command channel", libssh2_session_last_errno(m_pImpl->session));
    }
    Impl::TChannelOwner tOwner{m_pImpl.get(), pChannel};
    int nResult = tOperation.Retry(
        [&]
        {
            return libssh2_channel_process_startup(
                pChannel, "exec", 4, sCommand.data(), static_cast<unsigned int>(sCommand.size()));
        });
    if (nResult != 0)
    {
        return tOperation.Failure("Execute SSH command", nResult);
    }
    // 探测命令不读取用户输入。尽早关闭 stdin，避免 read/cat 之类错误配置一直等待，
    // 仍以同一总截止时间处理输出和远端退出。
    nResult = tOperation.Retry(
        [&]
        {
            return libssh2_channel_send_eof(pChannel);
        });
    if (nResult != 0)
    {
        return tOperation.Failure("Close command input", nResult);
    }

    CommandResult tOutput;
    std::array<char, 4096> arBuffer{};
    for (;;)
    {
        if (!tOperation.Ready())
        {
            return tOperation.Failure("Read command output", LIBSSH2_ERROR_SOCKET_TIMEOUT);
        }
        bool bReadAny{};
        for (const int nStream : {0, SSH_EXTENDED_DATA_STDERR})
        {
            const auto tCount = libssh2_channel_read_ex(pChannel, nStream, arBuffer.data(), arBuffer.size());
            if (tCount == LIBSSH2_ERROR_EAGAIN)
            {
                continue;
            }
            if (tCount < 0)
            {
                return tOperation.Failure("Read command output", static_cast<int>(tCount));
            }
            if (tCount == 0)
            {
                continue;
            }
            const auto tBytes = static_cast<std::size_t>(tCount);
            const auto tTotal = tOutput.stdout_data.size() + tOutput.stderr_data.size();
            if (tBytes > nMaximumOutput - tTotal)
            {
                m_pImpl->AbortTransport();
                return Status{ErrorCode::protocol_error, L"SSH command output exceeded its limit."};
            }
            (nStream == 0 ? tOutput.stdout_data : tOutput.stderr_data).append(arBuffer.data(), tBytes);
            bReadAny = true;
        }
        // 两条流都读空后才确认 EOF，不能把 stderr 的最后一批数据遗漏。
        if (!bReadAny && libssh2_channel_eof(pChannel))
        {
            break;
        }
        if (!bReadAny && !tOperation.wait())
        {
            return tOperation.Failure("Wait command output", LIBSSH2_ERROR_SOCKET_TIMEOUT);
        }
    }
    nResult = tOperation.Retry(
        [&]
        {
            return libssh2_channel_close(pChannel);
        });
    if (nResult == 0)
    {
        nResult = tOperation.Retry(
            [&]
            {
                return libssh2_channel_wait_closed(pChannel);
            });
    }
    if (nResult != 0)
    {
        return tOperation.Failure("Close command channel", nResult);
    }
    tOutput.exit_status = libssh2_channel_get_exit_status(pChannel);
    nResult = tOperation.Retry(
        [&]
        {
            return libssh2_channel_free(pChannel);
        });
    if (nResult != 0)
    {
        return tOperation.Failure("Free command channel", nResult);
    }
    tOwner.release();
    return tOutput;
}

Result<ChannelIo> ShellChannel::read(std::span<std::byte> arOutput, bool bStderrStream)
{
    if (const auto tOwner = m_pImpl->session->m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    const auto tResult = libssh2_channel_read_ex(m_pImpl->m_pChannel,
                                                 bStderrStream ? SSH_EXTENDED_DATA_STDERR : 0,
                                                 reinterpret_cast<char *>(arOutput.data()),
                                                 arOutput.size());
    if (tResult >= 0)
    {
        return ChannelIo{
            static_cast<std::size_t>(tResult), libssh2_channel_eof(m_pImpl->m_pChannel) != 0, WaitDirection::none};
    }
    if (tResult == LIBSSH2_ERROR_EAGAIN)
    {
        return ChannelIo{0, false, m_pImpl->session->m_pImpl->Directions()};
    }
    return Status{
        MapError(static_cast<int>(tResult)),
        LibsshErrorMessage(m_pImpl->session->m_pImpl->session, "Read shell channel", static_cast<int>(tResult))};
}

Result<ChannelIo> ShellChannel::write(std::span<const std::byte> arInput)
{
    if (const auto tOwner = m_pImpl->session->m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    const auto tResult = libssh2_channel_write_ex(
        m_pImpl->m_pChannel, 0, reinterpret_cast<const char *>(arInput.data()), arInput.size());
    if (tResult >= 0)
    {
        return ChannelIo{static_cast<std::size_t>(tResult), false, WaitDirection::none};
    }
    if (tResult == LIBSSH2_ERROR_EAGAIN)
    {
        return ChannelIo{0, false, m_pImpl->session->m_pImpl->Directions()};
    }
    return Status{
        MapError(static_cast<int>(tResult)),
        LibsshErrorMessage(m_pImpl->session->m_pImpl->session, "Write shell channel", static_cast<int>(tResult))};
}

Result<AsyncProgress> ShellChannel::advance_resize_pty(std::uint32_t nColumns, std::uint32_t nRows)
{
    if (const auto tOwner = m_pImpl->session->m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (!nColumns || !nRows || nColumns > static_cast<std::uint32_t>(INT_MAX) ||
        nRows > static_cast<std::uint32_t>(INT_MAX))
    {
        return Status{ErrorCode::invalid_argument, L"Invalid PTY dimensions."};
    }
    const auto tDimensions = std::pair{nColumns, nRows};
    if (m_pImpl->m_nPendingResize && *m_pImpl->m_nPendingResize != tDimensions)
    {
        return Status{ErrorCode::conflict, L"PTY resize retry changed its dimensions."};
    }
    m_pImpl->m_nPendingResize = tDimensions;
    const int nResult = libssh2_channel_request_pty_size_ex(
        m_pImpl->m_pChannel, static_cast<int>(nColumns), static_cast<int>(nRows), 0, 0);
    if (nResult == LIBSSH2_ERROR_EAGAIN)
    {
        return AsyncProgress{AsyncState::would_block, m_pImpl->session->m_pImpl->Directions()};
    }
    m_pImpl->m_nPendingResize.reset();
    if (nResult != 0)
    {
        return m_pImpl->session->m_pImpl->ResultStatus("Resize PTY", nResult);
    }
    return AsyncProgress{};
}
Status ShellChannel::resize_pty(std::uint32_t nColumns, std::uint32_t nRows)
{
    for (;;)
    {
        auto tProgress = advance_resize_pty(nColumns, nRows);
        if (!tProgress)
        {
            return tProgress.status();
        }
        if (tProgress.value().state == AsyncState::complete)
        {
            return Status::ok();
        }
        auto &tParent = *m_pImpl->session->m_pImpl;
        if (!tParent.m_tWait(tProgress.value().wait_for, tParent.m_tConfig.io_timeout))
        {
            tParent.AbortTransport();
            return {ErrorCode::network_error, L"PTY resize wait failed; transport was fenced."};
        }
    }
}

Status ShellChannel::send_eof()
{
    if (const auto tOwner = m_pImpl->session->m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    const auto tResult = m_pImpl->session->m_pImpl->Retry(
        [&]
        {
            return libssh2_channel_send_eof(m_pImpl->m_pChannel);
        });
    return m_pImpl->session->m_pImpl->ResultStatus("Send shell EOF", tResult);
}

bool ShellChannel::eof() const
{
    if (m_pImpl->session->m_pImpl->m_tOwner != std::this_thread::get_id() || !m_pImpl->session->m_pImpl->session ||
        m_pImpl->session->m_pImpl->m_bDisconnected || m_pImpl->session->m_pImpl->m_bDestroyAttempted)
    {
        return true;
    }
    return libssh2_channel_eof(m_pImpl->m_pChannel) != 0;
}

class Libssh2SftpAdapter final : public transfer::ISftpAdapter, public std::enable_shared_from_this<Libssh2SftpAdapter>
{
public:
    class ReadStream;
    class WriteStream;

    Libssh2SftpAdapter(std::shared_ptr<SshSession> pParent, std::string sId, LIBSSH2_SFTP *pValue)
        : session_(std::move(pParent)), m_sServerId(std::move(sId)), m_pSftp(pValue)
    {
    }
    ~Libssh2SftpAdapter() override
    {
        // A wrong-thread destructor must not call into libssh2. The session owns
        // the underlying allocations and releases them at session teardown.
        if (m_pSftp != nullptr && session_->m_pImpl->session != nullptr && !session_->m_pImpl->m_bDestroyAttempted &&
            session_->m_pImpl->m_tOwner == std::this_thread::get_id())
        {
            libssh2_sftp_shutdown(m_pSftp);
        }
    }

    std::string_view server_id() const noexcept override
    {
        return m_sServerId;
    }
    bool connected() const noexcept override
    {
        return session_->m_pImpl->m_tOwner == std::this_thread::get_id() && m_pSftp != nullptr &&
               session_->m_pImpl->session != nullptr && !session_->m_pImpl->m_bDestroyAttempted &&
               !session_->m_pImpl->m_bDisconnected;
    }

    std::string realpath(const std::string_view sPath) override
    {
        RequireOwner();
        const std::string sRequested(sPath);
        std::array<char, 32 * 1024> arResolved{};
        const auto tLength = session_->m_pImpl->Retry(
            [&]
            {
                return libssh2_sftp_realpath(
                    m_pSftp, sRequested.c_str(), arResolved.data(), static_cast<unsigned int>(arResolved.size()));
            });
        if (tLength < 0)
        {
            ThrowLast("Resolve SFTP path");
        }
        return std::string(arResolved.data(), static_cast<std::size_t>(tLength));
    }

    void RequireOwner() const
    {
        const auto tStatus = session_->m_pImpl->RequireOwner();
        if (!tStatus)
        {
            throw std::logic_error("SFTP adapter used outside its owning reactor thread");
        }
        if (m_pSftp == nullptr || !session_->m_pImpl->session || session_->m_pImpl->m_bDestroyAttempted)
        {
            throw std::runtime_error("SFTP subsystem is closed");
        }
    }

    static std::string OwnerFromLongEntry(const char *pEntry, std::size_t nCapacity)
    {
        if (pEntry == nullptr || nCapacity == 0)
        {
            return {};
        }
        std::size_t length = 0;
        while (length < nCapacity && pEntry[length] != '\0')
        {
            ++length;
        }
        std::istringstream tStream(std::string(pEntry, std::min(length, nCapacity)));
        std::string sPermissions;
        std::string sLinks;
        std::string sOwner;
        if (!(tStream >> sPermissions >> sLinks >> sOwner) || sPermissions.empty())
        {
            return {};
        }
        const char chType = sPermissions.front();
        if (chType != '-' && chType != 'd' && chType != 'l' && chType != 'b' && chType != 'c' && chType != 'p' &&
            chType != 's')
        {
            return {};
        }
        return sOwner;
    }

    transfer::FileStat ConvertStat(const LIBSSH2_SFTP_ATTRIBUTES &tAttributes, std::string_view sReportedOwner = {})
    {
        transfer::FileStat tResult;
        if ((tAttributes.flags & LIBSSH2_SFTP_ATTR_SIZE) != 0)
        {
            tResult.size = tAttributes.filesize;
        }
        if ((tAttributes.flags & LIBSSH2_SFTP_ATTR_ACMODTIME) != 0)
        {
            tResult.modified = std::chrono::system_clock::from_time_t(tAttributes.mtime);
        }
        if ((tAttributes.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) != 0)
        {
            tResult.permissions = tAttributes.permissions;
            if (LIBSSH2_SFTP_S_ISREG(tAttributes.permissions))
            {
                tResult.kind = transfer::FileKind::Regular;
            }
            else if (LIBSSH2_SFTP_S_ISDIR(tAttributes.permissions))
            {
                tResult.kind = transfer::FileKind::Directory;
            }
            else if (LIBSSH2_SFTP_S_ISLNK(tAttributes.permissions))
            {
                tResult.kind = transfer::FileKind::Symlink;
            }
            else
            {
                tResult.kind = transfer::FileKind::Other;
            }
        }
        if ((tAttributes.flags & LIBSSH2_SFTP_ATTR_UIDGID) != 0)
        {
            if (!sReportedOwner.empty())
            {
                tResult.owner.assign(sReportedOwner);
                m_arOwnerNames[tAttributes.uid] = tResult.owner;
            }
            else if (const auto tKnown = m_arOwnerNames.find(tAttributes.uid); tKnown != m_arOwnerNames.end())
            {
                tResult.owner = tKnown->second;
            }
            else if (tAttributes.uid == 0)
            {
                tResult.owner = "root";
            }
        }
        return tResult;
    }

    std::vector<transfer::DirectoryEntry> list(std::string_view sPath) override
    {
        RequireOwner();
        auto *pHandle = session_->m_pImpl->RetryPointer<LIBSSH2_SFTP_HANDLE>(
            [&]
            {
                return libssh2_sftp_open_ex(
                    m_pSftp, sPath.data(), static_cast<unsigned int>(sPath.size()), 0, 0, LIBSSH2_SFTP_OPENDIR);
            });
        if (pHandle == nullptr)
        {
            ThrowLast("Open SFTP directory");
        }
        struct TGuard
        {
            Libssh2SftpAdapter *m_pSelf;
            LIBSSH2_SFTP_HANDLE *m_pValue;
            ~TGuard()
            {
                m_pSelf->close_handle(m_pValue);
            }
        } tGuard{this, pHandle};

        std::vector<transfer::DirectoryEntry> arResult;
        std::array<char, 32 * 1024> arName{};
        std::array<char, 32 * 1024> arLongEntry{};
        for (;;)
        {
            LIBSSH2_SFTP_ATTRIBUTES tAttributes{};
            arLongEntry.fill('\0');
            const auto tRead = session_->m_pImpl->Retry(
                [&]
                {
                    return libssh2_sftp_readdir_ex(pHandle,
                                                   arName.data(),
                                                   arName.size(),
                                                   arLongEntry.data(),
                                                   static_cast<unsigned int>(arLongEntry.size()),
                                                   &tAttributes);
                });
            if (tRead == 0)
            {
                break;
            }
            if (tRead < 0)
            {
                ThrowLast("Read SFTP directory");
            }
            std::string sFilename(arName.data(), static_cast<std::size_t>(tRead));
            if (sFilename == "." || sFilename == "..")
            {
                continue;
            }
            transfer::ValidateFileName(sFilename);
            arResult.push_back({sFilename,
                                transfer::FileUri::sftp(
                                    m_sServerId, std::string(sPath) + (sPath.ends_with('/') ? "" : "/") + sFilename),
                                ConvertStat(tAttributes, OwnerFromLongEntry(arLongEntry.data(), arLongEntry.size()))});
        }
        return arResult;
    }

    transfer::FileStat stat(std::string_view sPath) override
    {
        RequireOwner();
        LIBSSH2_SFTP_ATTRIBUTES tAttributes{};
        const auto tResult = session_->m_pImpl->Retry(
            [&]
            {
                return libssh2_sftp_stat_ex(
                    m_pSftp, sPath.data(), static_cast<unsigned int>(sPath.size()), LIBSSH2_SFTP_LSTAT, &tAttributes);
            });
        if (tResult != 0)
        {
            ThrowLast("Stat SFTP path");
        }
        return ConvertStat(tAttributes);
    }

    bool exists(std::string_view sPath) override
    {
        RequireOwner();
        LIBSSH2_SFTP_ATTRIBUTES tAttributes{};
        const auto tResult = session_->m_pImpl->Retry(
            [&]
            {
                return libssh2_sftp_stat_ex(
                    m_pSftp, sPath.data(), static_cast<unsigned int>(sPath.size()), LIBSSH2_SFTP_LSTAT, &tAttributes);
            });
        if (tResult == 0)
        {
            return true;
        }
        const auto tSftpError = libssh2_sftp_last_error(m_pSftp);
        if (tSftpError == LIBSSH2_FX_NO_SUCH_FILE)
        {
            return false;
        }
#ifdef LIBSSH2_FX_NO_SUCH_PATH
        if (tSftpError == LIBSSH2_FX_NO_SUCH_PATH)
        {
            return false;
        }
#endif
        ThrowLast("Check SFTP path");
    }

    std::unique_ptr<transfer::IReadStream> open_read(std::string_view sPath, std::uint64_t nOffset) override;
    std::unique_ptr<transfer::IWriteStream>
    open_write(std::string_view sPath, std::uint64_t nOffset, bool bTruncate) override;

    void rename(std::string_view sFrom, std::string_view sTo, bool bReplace) override
    {
        RequireOwner();

        // SFTP v3's ordinary SSH_FXP_RENAME does not define portable
        // replacement semantics. In particular, OpenSSH rejects an ordinary
        // rename when the destination already exists even when libssh2's
        // OVERWRITE preference flag is supplied. Its posix-rename extension
        // provides the atomic replace operation required by remote editor
        // saves, so use that first whenever replacement was requested.
        if (bReplace)
        {
            const auto tPosixResult = session_->m_pImpl->Retry(
                [&]
                {
                    return libssh2_sftp_posix_rename_ex(m_pSftp, sFrom.data(), sFrom.size(), sTo.data(), sTo.size());
                });
            if (tPosixResult == 0)
            {
                return;
            }
            const auto tSftpError = libssh2_sftp_last_error(m_pSftp);
            if (tSftpError != LIBSSH2_FX_OP_UNSUPPORTED)
            {
                ThrowLast("Atomically replace SFTP path");
            }
        }

        // Servers without posix-rename@openssh.com may still implement the
        // standard rename request and honor libssh2's overwrite preference.
        // NATIVE/POSIX rename 可能替换目标，不能用于“不覆盖”的最终提交。
        const long nFlags =
            bReplace ? LIBSSH2_SFTP_RENAME_ATOMIC | LIBSSH2_SFTP_RENAME_NATIVE | LIBSSH2_SFTP_RENAME_OVERWRITE : 0;
        const auto tResult = session_->m_pImpl->Retry(
            [&]
            {
                return libssh2_sftp_rename_ex(m_pSftp,
                                              sFrom.data(),
                                              static_cast<unsigned int>(sFrom.size()),
                                              sTo.data(),
                                              static_cast<unsigned int>(sTo.size()),
                                              nFlags);
            });
        if (tResult != 0)
        {
            ThrowLast(bReplace ? "Replace SFTP path" : "Rename SFTP path");
        }
    }

    void remove(std::string_view sPath, bool bRecursive) override
    {
        RequireOwner();
        const auto tMetadata = stat(sPath);
        if (tMetadata.kind == transfer::FileKind::Directory)
        {
            if (bRecursive)
            {
                for (const auto &tEntry : list(sPath))
                {
                    remove(tEntry.uri.path(), true);
                }
            }
            const auto tResult = session_->m_pImpl->Retry(
                [&]
                {
                    return libssh2_sftp_rmdir_ex(m_pSftp, sPath.data(), static_cast<unsigned int>(sPath.size()));
                });
            if (tResult != 0)
            {
                ThrowLast("Remove SFTP directory");
            }
        }
        else
        {
            const auto tResult = session_->m_pImpl->Retry(
                [&]
                {
                    return libssh2_sftp_unlink_ex(m_pSftp, sPath.data(), static_cast<unsigned int>(sPath.size()));
                });
            if (tResult != 0)
            {
                ThrowLast("Remove SFTP file");
            }
        }
    }

    void mkdir(std::string_view sPath, bool bRecursive) override
    {
        RequireOwner();
        if (!bRecursive)
        {
            MkdirOne(sPath);
            return;
        }
        std::string sCurrent = sPath.starts_with('/') ? "/" : "";
        std::size_t nStart = sPath.starts_with('/') ? 1 : 0;
        while (nStart <= sPath.size())
        {
            const auto tEnd = sPath.find('/', nStart);
            const auto tComponent =
                sPath.substr(nStart, tEnd == std::string_view::npos ? std::string_view::npos : tEnd - nStart);
            if (!tComponent.empty())
            {
                if (!sCurrent.empty() && sCurrent.back() != '/')
                {
                    sCurrent += '/';
                }
                sCurrent.append(tComponent);
                if (!exists(sCurrent))
                {
                    MkdirOne(sCurrent);
                }
            }
            if (tEnd == std::string_view::npos)
            {
                break;
            }
            nStart = tEnd + 1;
        }
    }

    void set_permissions(std::string_view sPath, std::uint32_t nPermissions) override
    {
        RequireOwner();
        LIBSSH2_SFTP_ATTRIBUTES tAttributes{};
        tAttributes.flags = LIBSSH2_SFTP_ATTR_PERMISSIONS;
        tAttributes.permissions = nPermissions;
        const auto tResult = session_->m_pImpl->Retry(
            [&]
            {
                return libssh2_sftp_stat_ex(
                    m_pSftp, sPath.data(), static_cast<unsigned int>(sPath.size()), LIBSSH2_SFTP_SETSTAT, &tAttributes);
            });
        if (tResult != 0)
        {
            ThrowLast("Set SFTP permissions");
        }
    }

    void close_handle(LIBSSH2_SFTP_HANDLE *pHandle) noexcept
    {
        // Explicit abandon can release the native SFTP subsystem and all its
        // handles while these C++ stream wrappers still retain their addresses.
        if (pHandle == nullptr || !session_->m_pImpl->session || session_->m_pImpl->m_bDestroyAttempted ||
            session_->m_pImpl->m_tOwner != std::this_thread::get_id())
        {
            return;
        }
        session_->m_pImpl->Retry(
            [&]
            {
                return libssh2_sftp_close_handle(pHandle);
            });
    }

    [[noreturn]] void ThrowLast(std::string_view sOperation) const
    {
        const auto tCode = libssh2_session_last_errno(session_->m_pImpl->session);
        ThrowError(sOperation, tCode);
    }

    [[noreturn]] void ThrowError(std::string_view sOperation, int nCode) const
    {
        // abandon 之后原始 SFTP 分配可能已随父 Session 释放，不得为了读取错误码触碰
        // 该旧指针。错误类型仍保留 native code，协议状态只在存活的所属线程读取。
        const auto tProtocolCode = connected() ? libssh2_sftp_last_error(m_pSftp) : 0UL;
        const auto tMessage = LibsshErrorMessage(session_->m_pImpl->session, sOperation, nCode);
        std::string sNarrow;
        sNarrow.reserve(tMessage.size());
        for (const auto tValue : tMessage)
        {
            sNarrow.push_back(tValue <= 0xff ? static_cast<char>(tValue) : '?');
        }
        throw transfer::SftpOperationError(std::move(sNarrow), nCode, tProtocolCode);
    }

private:
    void MkdirOne(std::string_view sPath)
    {
        int nResult;
        try
        {
            nResult = session_->m_pImpl->Retry(
                [&]
                {
                    return libssh2_sftp_mkdir_ex(m_pSftp, sPath.data(), static_cast<unsigned int>(sPath.size()), 0755);
                });
        }
        catch (...)
        {
            // An interrupted native state machine cannot safely reach the raw
            // SFTP shutdown destructor. Preserve the original local exception.
            try
            {
                (void)session_->abandon();
            }
            catch (...)
            {
            }
            throw;
        }
        if (nResult != 0)
        {
            try
            {
                ThrowError("Create SFTP directory",
                           nResult); // Capture before final native release.
            }
            catch (...)
            {
                // Fixed libssh2 1.11.1 can leave an idle dangling mkdir_packet
                // after a failed send. The opaque finalizer knows this state;
                // stock sftp_shutdown would otherwise free that address twice.
                if (MapError(nResult) == ErrorCode::network_error)
                {
                    try
                    {
                        (void)session_->abandon();
                    }
                    catch (...)
                    {
                    }
                }
                throw; // A remote protocol denial remains an ordinary SFTP error.
            }
        }
    }

    std::shared_ptr<SshSession> session_;
    std::string m_sServerId;
    LIBSSH2_SFTP *m_pSftp{};
    std::unordered_map<unsigned long, std::string> m_arOwnerNames;
};

class Libssh2SftpAdapter::ReadStream final : public transfer::IReadStream
{
public:
    ReadStream(std::shared_ptr<Libssh2SftpAdapter> pParent, LIBSSH2_SFTP_HANDLE *pHandle)
        : m_pParent(std::move(pParent)), m_pHandle(pHandle)
    {
    }
    ~ReadStream() override
    {
        m_pParent->close_handle(m_pHandle);
    }
    std::size_t read(std::span<std::byte> arOutput) override
    {
        m_pParent->RequireOwner();
        if (arOutput.empty())
        {
            return 0;
        }

        // libssh2 commonly returns one SFTP packet (roughly 32 KiB) even
        // when the caller supplies a multi-megabyte transfer buffer. Returning
        // after every packet forced a worker -> reactor -> worker round trip
        // for each packet. Aggregate packets that libssh2 already has ready,
        // but stop immediately at EAGAIN so one transfer never waits inside a
        // batch and starves terminal channels sharing the reactor.
        constexpr std::size_t nKMaximumBatch = 256U * 1024U;
        const std::size_t nRequested = (std::min)(arOutput.size(), nKMaximumBatch);
        const auto first = m_pParent->session_->m_pImpl->Retry(
            [&]
            {
                const auto tValue = libssh2_sftp_read(m_pHandle, reinterpret_cast<char *>(arOutput.data()), nRequested);
                return static_cast<int>(tValue);
            });
        if (first < 0)
        {
            m_pParent->ThrowLast("Read SFTP file");
        }
        if (first == 0)
        {
            return 0;
        }

        std::size_t nTotal = static_cast<std::size_t>(first);
        while (nTotal < nRequested)
        {
            const auto tValue =
                libssh2_sftp_read(m_pHandle, reinterpret_cast<char *>(arOutput.data() + nTotal), nRequested - nTotal);
            if (tValue == LIBSSH2_ERROR_EAGAIN || tValue == 0)
            {
                break;
            }
            if (tValue < 0)
            {
                m_pParent->ThrowLast("Read SFTP file");
            }
            nTotal += static_cast<std::size_t>(tValue);
        }
        return nTotal;
    }

private:
    std::shared_ptr<Libssh2SftpAdapter> m_pParent;
    LIBSSH2_SFTP_HANDLE *m_pHandle{};
};

class Libssh2SftpAdapter::WriteStream final : public transfer::IWriteStream
{
public:
    WriteStream(std::shared_ptr<Libssh2SftpAdapter> pParent, LIBSSH2_SFTP_HANDLE *pHandle)
        : m_pParent(std::move(pParent)), m_pHandle(pHandle)
    {
    }
    ~WriteStream() override
    {
        m_pParent->close_handle(m_pHandle);
    }
    void set_cancellation_flag(std::shared_ptr<const std::atomic_bool> pFlag) override
    {
        m_pCancellationFlag = std::move(pFlag);
    }
    void write(std::span<const std::byte> arInput) override
    {
        m_pParent->RequireOwner();
        std::size_t nOffset = 0;
        while (nOffset < arInput.size())
        {
            if (m_pCancellationFlag && m_pCancellationFlag->load(std::memory_order_acquire))
            {
                throw std::runtime_error("SFTP write cancelled");
            }
            const auto tResult = m_pParent->session_->m_pImpl->Retry(
                [&]
                {
                    const auto tValue = libssh2_sftp_write(
                        m_pHandle, reinterpret_cast<const char *>(arInput.data() + nOffset), arInput.size() - nOffset);
                    return static_cast<int>(tValue);
                });
            if (tResult <= 0)
            {
                m_pParent->ThrowLast("Write SFTP file");
            }
            nOffset += static_cast<std::size_t>(tResult);
        }
    }
    void flush() override
    {
        m_pParent->RequireOwner();
        // SFTP fsync is an optional OpenSSH extension. Some servers advertise
        // it but never complete the request, leaving libssh2 at EAGAIN until
        // the generic I/O timeout and incorrectly failing an otherwise fully
        // acknowledged upload. Closing the SFTP handle below already drains
        // pending WRITE replies and is the portable completion boundary.
        // Do not initiate the optional fsync extension here.
    }

private:
    std::shared_ptr<Libssh2SftpAdapter> m_pParent;
    LIBSSH2_SFTP_HANDLE *m_pHandle{};
    std::shared_ptr<const std::atomic_bool> m_pCancellationFlag;
};

std::unique_ptr<transfer::IReadStream> Libssh2SftpAdapter::open_read(std::string_view sPath, std::uint64_t nOffset)
{
    RequireOwner();
    auto *pHandle = session_->m_pImpl->RetryPointer<LIBSSH2_SFTP_HANDLE>(
        [&]
        {
            return libssh2_sftp_open_ex(m_pSftp,
                                        sPath.data(),
                                        static_cast<unsigned int>(sPath.size()),
                                        LIBSSH2_FXF_READ,
                                        0,
                                        LIBSSH2_SFTP_OPENFILE);
        });
    if (pHandle == nullptr)
    {
        ThrowLast("Open SFTP file for reading");
    }
    if (nOffset != 0)
    {
        libssh2_sftp_seek64(pHandle, nOffset);
    }
    return std::make_unique<ReadStream>(shared_from_this(), pHandle);
}

std::unique_ptr<transfer::IWriteStream>
Libssh2SftpAdapter::open_write(std::string_view sPath, std::uint64_t nOffset, bool bTruncate)
{
    RequireOwner();
    unsigned long nFlags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT;
    if (bTruncate)
    {
        nFlags |= LIBSSH2_FXF_TRUNC;
    }
    auto *pHandle = session_->m_pImpl->RetryPointer<LIBSSH2_SFTP_HANDLE>(
        [&]
        {
            return libssh2_sftp_open_ex(
                m_pSftp, sPath.data(), static_cast<unsigned int>(sPath.size()), nFlags, 0644, LIBSSH2_SFTP_OPENFILE);
        });
    if (pHandle == nullptr)
    {
        ThrowLast("Open SFTP file for writing");
    }
    if (nOffset != 0)
    {
        libssh2_sftp_seek64(pHandle, nOffset);
    }
    return std::make_unique<WriteStream>(shared_from_this(), pHandle);
}

Result<std::shared_ptr<transfer::ISftpAdapter>> SshSession::create_sftp_adapter(std::string sServerId)
{
    if (const auto tOwner = m_pImpl->RequireOwner(); !tOwner)
    {
        return tOwner;
    }
    if (!m_pImpl->m_bAuthenticated)
    {
        return Status{ErrorCode::authentication_failed, L"SFTP requires an authenticated session."};
    }
    if (sServerId.empty())
    {
        return Status{ErrorCode::invalid_argument, L"SFTP server id is required."};
    }
    auto *pSftp = m_pImpl->RetryPointer<LIBSSH2_SFTP>(
        [&]
        {
            return libssh2_sftp_init(m_pImpl->session);
        });
    if (pSftp == nullptr)
    {
        const auto tError = libssh2_session_last_errno(m_pImpl->session);
        return Status{MapError(tError), LibsshErrorMessage(m_pImpl->session, "Start SFTP subsystem", tError)};
    }
    // Register complete local handle/request teardown before publishing any C++
    // wrapper. A rejected registration cannot safely reuse this parent Session.
    if (slink_ssh_sftp_track(pSftp) != 0)
    {
        const auto tFinalized = abandon();
        if (!tFinalized)
        {
            return tFinalized;
        }
        return Status{ErrorCode::protocol_error, L"SFTP native ownership registration failed."};
    }
    return std::static_pointer_cast<transfer::ISftpAdapter>(
        std::make_shared<Libssh2SftpAdapter>(shared_from_this(), std::move(sServerId), pSftp));
}

#endif

} // namespace SLink::ssh
