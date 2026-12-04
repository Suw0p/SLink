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

namespace SLink::ssh {
namespace {

[[maybe_unused]] Status unsupported_status() {
    return {ErrorCode::unsupported,
            L"SSH support is unavailable: this build does not include libssh2."};
}

struct SensitiveStringGuard {
    std::string& value;
    ~SensitiveStringGuard() {
        volatile char* at = value.data();
        for (std::size_t n = 0; n < value.size(); ++n)
            at[n] = 0;
        value.clear();
    }
};

#ifdef SLINK_USE_LIBSSH2

std::recursive_mutex known_hosts_mutex;
std::atomic<std::uint64_t> known_hosts_temp_sequence{};

// 显式固定会话分配器；公开 userauth_publickey 的签名回调必须把内存交给
// libssh2 用同一分配器释放，不能依赖预编译库恰好使用相同 CRT 的隐含假设。
void* SessionAllocate(std::size_t size, void**) {
    return std::malloc(size);
}
void SessionRelease(void* value, void**) {
    std::free(value);
}
void* SessionReallocate(void* value, std::size_t size, void**) {
    return std::realloc(value, size);
}

// libssh2 的自动 Agent 后端会先探测 Pageant，并可能在 SendMessage 永久等待。
// SLink 的认证方式明确为 Windows OpenSSH Agent，因此仅实现本地命名管道上的
// RFC 9987 身份列表/签名消息，再由公开 userauth_publickey 完成 SSH 协商。
// 不访问 Pageant，不使用私有库 ABI；每帧、身份数、总截止及所有未完成 I/O 均有界。
class WindowsOpenSshAgent {
public:
    using Bytes = std::vector<unsigned char>;
    explicit WindowsOpenSshAgent(std::function<bool()> ready) : ready_(std::move(ready)) {}
    ~WindowsOpenSshAgent() {
        if (pipe_ != INVALID_HANDLE_VALUE)
            CloseHandle(pipe_);
        if (event_)
            CloseHandle(event_);
    }
    WindowsOpenSshAgent(const WindowsOpenSshAgent&) = delete;
    WindowsOpenSshAgent& operator=(const WindowsOpenSshAgent&) = delete;

    int connect() {
        if (!ready_())
            return LIBSSH2_ERROR_SOCKET_TIMEOUT;
        DWORD length = GetEnvironmentVariableW(L"SSH_AUTH_SOCK", nullptr, 0);
        std::wstring path = L"\\\\.\\pipe\\openssh-ssh-agent";
        if (length) {
            if (length > 32767)
                return LIBSSH2_ERROR_INVAL;
            path.resize(length);
            const auto actual = GetEnvironmentVariableW(L"SSH_AUTH_SOCK", path.data(), length);
            if (!actual || actual >= length)
                return LIBSSH2_ERROR_INVAL;
            path.resize(actual);
        }
        // 限定本机 NPFS，避免 UNC 网络/磁盘设备的 CreateFile 绕过有界异步等待。
        if (path.size() <= 9 || _wcsnicmp(path.c_str(), L"\\\\.\\pipe\\", 9) != 0)
            return LIBSSH2_ERROR_INVAL;
        const std::wstring_view name(path.data() + 9, path.size() - 9);
        if (name.find_first_of(L"\\/") != std::wstring_view::npos || name == L"." || name == L"..")
            return LIBSSH2_ERROR_INVAL;
        event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event_)
            return LIBSSH2_ERROR_ALLOC;
        while (ready_()) {
            pipe_ =
                CreateFileW(path.c_str(),
                            GENERIC_READ | GENERIC_WRITE,
                            0,
                            nullptr,
                            OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                            nullptr);
            if (pipe_ != INVALID_HANDLE_VALUE)
                return 0;
            if (GetLastError() != ERROR_PIPE_BUSY)
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            // 没有管道实例时只等待一个短片段，不能使用库内固定1秒的同步等待。
            (void)WaitNamedPipeW(path.c_str(), 20);
        }
        return LIBSSH2_ERROR_SOCKET_TIMEOUT;
    }

    int identities(std::vector<Bytes>& keys) {
        const std::array<unsigned char, 1> request{11}; // SSH_AGENTC_REQUEST_IDENTITIES
        Bytes reply;
        if (const int result = Transact(request, reply); result != 0)
            return result;
        Reader reader{reply};
        std::uint32_t count{};
        if (!reader.byte(12) || !reader.number(count) || count > 1024)
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        keys.reserve(count);
        while (count--) {
            std::span<const unsigned char> key, comment;
            if (!reader.string(key) || key.empty() || !reader.string(comment))
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            keys.emplace_back(key.begin(), key.end());
        }
        return reader.remaining.empty() ? 0 : LIBSSH2_ERROR_AGENT_PROTOCOL;
    }

    struct SignContext {
        WindowsOpenSshAgent& agent;
        std::span<const unsigned char> key;
        int error{};
    };
    static int Sign(LIBSSH2_SESSION*,
                    unsigned char** signature,
                    std::size_t* signature_size,
                    const unsigned char* data,
                    std::size_t size,
                    void** abstract) noexcept {
        if (!abstract || !*abstract || !signature || !signature_size || (!data && size))
            return LIBSSH2_ERROR_INVAL;
        auto& context = *static_cast<SignContext*>(*abstract);
        *signature = nullptr;
        *signature_size = 0;
        try {
            Bytes value;
            context.error = context.agent.SignData(context.key, {data, size}, value);
            if (context.error)
                return context.error;
            auto* memory = static_cast<unsigned char*>(SessionAllocate(value.size(), nullptr));
            if (!memory)
                return context.error = LIBSSH2_ERROR_ALLOC;
            std::memcpy(memory, value.data(), value.size());
            *signature = memory;
            *signature_size = value.size();
            return 0;
        } catch (const std::bad_alloc&) {
            return context.error = LIBSSH2_ERROR_ALLOC;
        } catch (...) {
            return context.error = LIBSSH2_ERROR_AGENT_PROTOCOL;
        }
    }

private:
    static constexpr std::size_t maximum_message = 256 * 1024;
    struct Reader {
        std::span<const unsigned char> remaining;
        bool byte(unsigned char expected) {
            if (remaining.empty() || remaining.front() != expected)
                return false;
            remaining = remaining.subspan(1);
            return true;
        }
        bool number(std::uint32_t& result) {
            if (remaining.size() < 4)
                return false;
            result = (static_cast<std::uint32_t>(remaining[0]) << 24) |
                     (static_cast<std::uint32_t>(remaining[1]) << 16) |
                     (static_cast<std::uint32_t>(remaining[2]) << 8) | remaining[3];
            remaining = remaining.subspan(4);
            return true;
        }
        bool string(std::span<const unsigned char>& result) {
            std::uint32_t size{};
            if (!number(size) || size > remaining.size())
                return false;
            result = remaining.first(size);
            remaining = remaining.subspan(size);
            return true;
        }
    };
    static std::string_view Text(std::span<const unsigned char> bytes) {
        return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }
    static void Number(Bytes& bytes, std::uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8)
            bytes.push_back(static_cast<unsigned char>(value >> shift));
    }
    static void String(Bytes& bytes, std::span<const unsigned char> value) {
        Number(bytes, static_cast<std::uint32_t>(value.size()));
        bytes.insert(bytes.end(), value.begin(), value.end());
    }
    int Transfer(bool write, std::span<unsigned char> bytes) {
        while (!bytes.empty()) {
            if (!ready_())
                return LIBSSH2_ERROR_SOCKET_TIMEOUT;
            ResetEvent(event_);
            OVERLAPPED pending{};
            pending.hEvent = event_;
            DWORD count{};
            const auto requested = static_cast<DWORD>(bytes.size());
            const BOOL complete = write
                                      ? WriteFile(pipe_, bytes.data(), requested, &count, &pending)
                                      : ReadFile(pipe_, bytes.data(), requested, &count, &pending);
            if (!complete) {
                if (GetLastError() != ERROR_IO_PENDING)
                    return LIBSSH2_ERROR_AGENT_PROTOCOL;
                bool interrupted{};
                for (;;) {
                    if (!ready_()) {
                        interrupted = true;
                        break;
                    }
                    const DWORD wait = WaitForSingleObject(event_, 20);
                    if (wait == WAIT_OBJECT_0)
                        break;
                    if (wait != WAIT_TIMEOUT) {
                        interrupted = true;
                        break;
                    }
                }
                if (interrupted) {
                    (void)CancelIoEx(pipe_, &pending);
                    // 只针对本地 NPFS 的本次 OVERLAPPED 取消；回收前必须等内核
                    // 完成，不能把栈上 pending 或 bytes 提前释放。无需 Agent 回包。
                    (void)GetOverlappedResult(pipe_, &pending, &count, TRUE);
                    return LIBSSH2_ERROR_SOCKET_TIMEOUT;
                }
                if (!GetOverlappedResult(pipe_, &pending, &count, FALSE))
                    return LIBSSH2_ERROR_AGENT_PROTOCOL;
            }
            if (!count || count > bytes.size())
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            bytes = bytes.subspan(count);
        }
        return 0;
    }
    int Transact(std::span<const unsigned char> request, Bytes& response) {
        if (request.empty() || request.size() > maximum_message)
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        Bytes frame;
        frame.reserve(request.size() + 4);
        Number(frame, static_cast<std::uint32_t>(request.size()));
        frame.insert(frame.end(), request.begin(), request.end());
        if (const int result = Transfer(true, frame); result != 0)
            return result;
        std::array<unsigned char, 4> header{};
        if (const int result = Transfer(false, header); result != 0)
            return result;
        Reader reader{header};
        std::uint32_t size{};
        if (!reader.number(size) || !size || size > maximum_message)
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        response.resize(size);
        return Transfer(false, response);
    }
    int SignData(std::span<const unsigned char> key,
                 std::span<const unsigned char> data,
                 Bytes& signature) {
        if (key.size() > maximum_message || data.size() > maximum_message ||
            key.size() + data.size() > maximum_message - 13)
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        // RFC4252 规定签名内容包含完整 userauth 请求。由公开内容读取协商算法，
        // 无需访问 libssh2 session->userauth_pblc_method 等不稳定私有字段。
        Reader payload{data};
        std::span<const unsigned char> session_id, user, service, method, algorithm, public_key;
        if (!payload.string(session_id) || !payload.byte(50) || !payload.string(user) ||
            !payload.string(service) || Text(service) != "ssh-connection" ||
            !payload.string(method) || Text(method) != "publickey" || !payload.byte(1) ||
            !payload.string(algorithm) || !payload.string(public_key) ||
            !payload.remaining.empty() ||
            !std::equal(public_key.begin(), public_key.end(), key.begin(), key.end()))
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        auto expected = std::string(Text(algorithm));
        constexpr std::string_view certificate_suffix = "-cert-v01@openssh.com";
        if (expected.ends_with(certificate_suffix)) {
            expected.resize(expected.size() - certificate_suffix.size());
            if (expected.starts_with("sk-"))
                expected += "@openssh.com";
        }
        const std::uint32_t flags = expected == "rsa-sha2-512"   ? 4U
                                    : expected == "rsa-sha2-256" ? 2U
                                                                 : 0U;
        Bytes request{13}, response; // SSH_AGENTC_SIGN_REQUEST
        String(request, key);
        String(request, data);
        Number(request, flags);
        if (const int result = Transact(request, response); result != 0)
            return result;
        if (response.size() == 1 && response.front() == 5)
            return LIBSSH2_ERROR_AUTHENTICATION_FAILED;
        Reader reply{response};
        std::span<const unsigned char> blob, signed_algorithm, value;
        if (!reply.byte(14) || !reply.string(blob) || !reply.remaining.empty())
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        Reader encoded{blob};
        if (!encoded.string(signed_algorithm))
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        if (Text(signed_algorithm) != expected)
            return LIBSSH2_ERROR_ALGO_UNSUPPORTED;
        const auto encoded_signature = encoded.remaining;
        if (!encoded.string(value) || value.empty())
            return LIBSSH2_ERROR_AGENT_PROTOCOL;
        if (expected.starts_with("sk-")) {
            // FIDO 签名还包含 flags/counter，libssh2 的 SK 路径负责外层封装。
            if (encoded.remaining.size() != 5)
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            signature.assign(encoded_signature.begin(), encoded_signature.end());
        } else {
            if (!encoded.remaining.empty())
                return LIBSSH2_ERROR_AGENT_PROTOCOL;
            signature.assign(value.begin(), value.end());
        }
        return 0;
    }
    std::function<bool()> ready_;
    HANDLE pipe_{INVALID_HANDLE_VALUE}, event_{};
};

std::wstring widen_ascii(std::string_view text) {
    return std::wstring(text.begin(), text.end());
}

std::wstring libssh_error_message(LIBSSH2_SESSION* session, std::string_view operation, int code) {
    char* detail = nullptr;
    int detail_length = 0;
    libssh2_session_last_error(session, &detail, &detail_length, 0);
    std::string message(operation);
    message += " failed (";
    message += std::to_string(code);
    message += ')';
    if (detail != nullptr && detail_length > 0) {
        message += ": ";
        message.append(detail, static_cast<std::size_t>(detail_length));
    }
    return widen_ascii(message);
}

ErrorCode map_error(int code) {
    switch (code) {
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

std::string path_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

class WinsockRuntime {
public:
    WinsockRuntime() {
        WSADATA data{};
        result_ = WSAStartup(MAKEWORD(2, 2), &data);
    }
    ~WinsockRuntime() {
        if (result_ == 0)
            WSACleanup();
    }
    int result() const noexcept {
        return result_;
    }

private:
    int result_{};
};

WinsockRuntime& winsock_runtime() {
    static WinsockRuntime runtime;
    return runtime;
}

class Libssh2Runtime {
public:
    Libssh2Runtime() : result_(libssh2_init(0)) {}
    ~Libssh2Runtime() {
        if (result_ == 0)
            libssh2_exit();
    }
    int result() const noexcept {
        return result_;
    }

private:
    int result_{};
};

Libssh2Runtime& libssh2_runtime() {
    static Libssh2Runtime runtime;
    return runtime;
}

std::string sha256_fingerprint(LIBSSH2_SESSION* session) {
    const auto* digest = reinterpret_cast<const unsigned char*>(
        libssh2_hostkey_hash(session, LIBSSH2_HOSTKEY_HASH_SHA256));
    if (digest == nullptr)
        return {};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result = "SHA256:";
    for (std::size_t i = 0; i < 32; ++i) {
        if (i != 0)
            result += ':';
        result += hex[digest[i] >> 4];
        result += hex[digest[i] & 0x0f];
    }
    return result;
}

int known_key_mask(int hostkey_type) {
    switch (hostkey_type) {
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

std::string hostkey_algorithm(int hostkey_type) {
    switch (hostkey_type) {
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

bool libssh2_enabled() noexcept {
#ifdef SLINK_USE_LIBSSH2
    return true;
#else
    return false;
#endif
}

#ifndef SLINK_USE_LIBSSH2

class SshSession::Impl {};
class ShellChannel::Impl {};
class AuxiliaryChannel::Impl {};

SshSession::SshSession(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SshSession::~SshSession() = default;

Result<std::shared_ptr<SshSession>> SshSession::connect(SessionConfig, SocketWaitCallback) {
    return unsupported_status();
}

Result<std::shared_ptr<SshSession>>
SshSession::adopt_connected_socket(std::uintptr_t, bool, SessionConfig, SocketWaitCallback) {
    return unsupported_status();
}

Result<AsyncProgress> SshSession::advance_handshake() {
    return unsupported_status();
}
WaitDirection SshSession::blocked_directions() const {
    return WaitDirection::none;
}
bool SshSession::handshake_complete() const noexcept {
    return false;
}
bool SshSession::authenticated() const noexcept {
    return false;
}

Result<HostKeyInfo> SshSession::inspect_known_host(const std::filesystem::path&) {
    return unsupported_status();
}
Status SshSession::accept_host_key(const std::filesystem::path&, bool) {
    return unsupported_status();
}
Status SshSession::authenticate(const PasswordAuth&) {
    return unsupported_status();
}
Status SshSession::authenticate(const PrivateKeyAuth&) {
    return unsupported_status();
}
Status SshSession::authenticate(const AgentAuth&) {
    return unsupported_status();
}
Status SshSession::authenticate(const AgentAuth&, std::chrono::milliseconds, OperationCancelled) {
    return unsupported_status();
}
Status SshSession::authenticate(const KeyboardInteractiveAuth&) {
    return unsupported_status();
}
Result<std::unique_ptr<ShellChannel>>
SshSession::open_shell(std::string, std::uint32_t, std::uint32_t) {
    return unsupported_status();
}
Result<std::unique_ptr<AuxiliaryChannel>> SshSession::create_auxiliary_channel(std::string) {
    return unsupported_status();
}
Result<AsyncProgress> SshSession::advance_auxiliary_cleanup() {
    return unsupported_status();
}
Result<CommandResult> SshSession::execute_command(std::string,
                                                  std::size_t,
                                                  std::chrono::milliseconds,
                                                  OperationCancelled) {
    return unsupported_status();
}
Result<std::unique_ptr<ShellChannel>> SshSession::open_pty_command(std::string,
                                                                   std::uint32_t,
                                                                   std::uint32_t,
                                                                   std::string,
                                                                   std::chrono::milliseconds,
                                                                   OperationCancelled) {
    return unsupported_status();
}
Result<std::shared_ptr<transfer::ISftpAdapter>> SshSession::create_sftp_adapter(std::string) {
    return unsupported_status();
}
Status SshSession::configure_keepalive(std::chrono::seconds, bool) {
    return unsupported_status();
}
Status SshSession::send_keepalive() {
    return unsupported_status();
}
Result<AsyncProgress> SshSession::advance_keepalive() {
    return unsupported_status();
}
Status SshSession::abandon() {
    return unsupported_status();
}
bool SshSession::native_closed() const noexcept {
    return true;
}
bool SshSession::is_owner_thread() const noexcept {
    return false;
}
Status SshSession::disconnect() {
    return unsupported_status();
}
const SessionConfig& SshSession::config() const noexcept {
    static const SessionConfig empty;
    return empty;
}
Status SshSession::set_socket_waiter(SocketWaitCallback) {
    return unsupported_status();
}
std::uintptr_t SshSession::native_socket() const noexcept {
    return 0;
}

ShellChannel::ShellChannel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ShellChannel::~ShellChannel() = default;
Result<ChannelIo> ShellChannel::read(std::span<std::byte>, bool) {
    return unsupported_status();
}
Result<ChannelIo> ShellChannel::write(std::span<const std::byte>) {
    return unsupported_status();
}
Status ShellChannel::resize_pty(std::uint32_t, std::uint32_t) {
    return unsupported_status();
}
Result<AsyncProgress> ShellChannel::advance_resize_pty(std::uint32_t, std::uint32_t) {
    return unsupported_status();
}
Status ShellChannel::send_eof() {
    return unsupported_status();
}
bool ShellChannel::eof() const {
    return true;
}
bool ShellChannel::belongs_to(const SshSession&) const noexcept {
    return false;
}

AuxiliaryChannel::AuxiliaryChannel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
AuxiliaryChannel::~AuxiliaryChannel() = default;
Result<AsyncProgress> AuxiliaryChannel::advance_open() {
    return unsupported_status();
}
Result<ChannelIo> AuxiliaryChannel::read(std::span<std::byte>, bool) {
    return unsupported_status();
}
Result<ChannelIo> AuxiliaryChannel::write(std::span<const std::byte>) {
    return unsupported_status();
}
Status AuxiliaryChannel::request_close() {
    return unsupported_status();
}
Result<AsyncProgress> AuxiliaryChannel::advance_close() {
    return unsupported_status();
}
bool AuxiliaryChannel::opened() const {
    return false;
}
bool AuxiliaryChannel::closed() const {
    return true;
}
bool AuxiliaryChannel::busy() const {
    return false;
}
bool AuxiliaryChannel::rejected() const {
    return false;
}

#else

class SshSession::Impl {
public:
    enum class AuxiliaryPhase {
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
    enum class AuxiliaryPending {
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
    struct AuxiliarySlot {
        LIBSSH2_CHANNEL* channel{};
        std::string command;
        std::string pending_write;
        std::size_t pending_read_size{};
        AuxiliaryPhase phase{AuxiliaryPhase::unused};
        AuxiliaryPending pending{AuxiliaryPending::none};
        bool retired{}, close_requested{}, parked{}, startup_rejected{};
    };

    Impl(SOCKET socket_value,
         bool owns,
         SessionConfig session_config,
         SocketWaitCallback socket_wait)
        : socket(socket_value), owns_socket(owns), config(std::move(session_config)),
          wait(std::move(socket_wait)), owner(std::this_thread::get_id()) {
        session = libssh2_session_init_ex(SessionAllocate, SessionRelease, SessionReallocate, this);
        if (session != nullptr)
            libssh2_session_set_blocking(session, 0);
        if (!wait) {
            wait = [this](WaitDirection directions, std::chrono::milliseconds timeout) {
                fd_set reads;
                fd_set writes;
                FD_ZERO(&reads);
                FD_ZERO(&writes);
                if (has_direction(directions, WaitDirection::read))
                    FD_SET(socket, &reads);
                if (has_direction(directions, WaitDirection::write))
                    FD_SET(socket, &writes);
                timeval value{static_cast<long>(timeout.count() / 1000),
                              static_cast<long>((timeout.count() % 1000) * 1000)};
                const auto result = select(0, &reads, &writes, nullptr, &value);
                return result > 0;
            };
        }
    }

    ~Impl() {
        if (owner == std::this_thread::get_id()) {
            try {
                (void)abandon_native();
            } catch (...) {
                OutputDebugStringW(L"SLink SSH: exception during native finalization.\n");
                if (socket != INVALID_SOCKET)
                    shutdown(socket, SD_BOTH);
            }
        } else if (session != nullptr) {
            // An invalid final owner must not enter libssh2 on the UI thread.
            // Report a fixed diagnostic and leak rather than fake safe cleanup.
            OutputDebugStringW(L"SLink SSH: native finalization skipped on non-owner thread.\n");
            if (socket != INVALID_SOCKET)
                shutdown(socket, SD_BOTH);
        }
        for (auto& slot : auxiliaries) {
            clear_auxiliary_buffers(slot);
        }
        if (owns_socket && socket != INVALID_SOCKET)
            closesocket(socket);
    }

    Status require_owner() const {
        if (owner != std::this_thread::get_id()) {
            return {ErrorCode::invalid_argument, L"SSH session accessed from a non-owning thread."};
        }
        if (disconnected) {
            return {ErrorCode::network_error, L"SSH session is disconnected."};
        }
        return Status::ok();
    }

    Status abandon_native() {
        std::scoped_lock lock(auxiliary_mutex);
        // A borrowed descriptor may have been closed and reused by its owner
        // since the first final boundary. Never touch it on a repeated call.
        if (destroy_attempted)
            return destroy_status;
        destroy_attempted = true;
        disconnected = true;
        authenticated = false;
        handshake_done = false;
        const auto final_socket = std::exchange(socket, INVALID_SOCKET);
        if (final_socket != INVALID_SOCKET) {
            shutdown(final_socket, SD_BOTH);
            if (owns_socket)
                closesocket(final_socket);
        }
        if (!session)
            return Status::ok();
        // 固定失败状态在构造 native 会话前已分配；物理回收边界不得先分配诊断字符串，
        // 否则 bad_alloc 会留下 destroy_attempted=true 却从未释放的 native Session。
        const int result = slink_ssh_session_destroy(session);
        if (result != 0) {
            OutputDebugStringW(
                L"SLink SSH: native finalization failed; transport cannot be reused.\n");
            return destroy_status;
        }
        session = nullptr;
        keepalive_pending = -1;
        for (auto& slot : auxiliaries) {
            if (slot.phase == AuxiliaryPhase::unused)
                continue;
            slot.channel = nullptr;
            slot.pending = AuxiliaryPending::none;
            slot.phase = AuxiliaryPhase::closed;
            clear_auxiliary_buffers(slot);
        }
        auxiliary_open_slot = nullptr;
        destroy_status = Status::ok();
        return Status::ok();
    }

    WaitDirection directions() const {
        if (session == nullptr)
            return WaitDirection::none;
        const auto mask = libssh2_session_block_directions(session);
        auto result = WaitDirection::none;
        if ((mask & LIBSSH2_SESSION_BLOCK_INBOUND) != 0)
            result = result | WaitDirection::read;
        if ((mask & LIBSSH2_SESSION_BLOCK_OUTBOUND) != 0)
            result = result | WaitDirection::write;
        return result;
    }

    int retry(const std::function<int()>& operation) {
        for (;;) {
            const auto result = operation();
            if (result != LIBSSH2_ERROR_EAGAIN)
                return result;
            if (!wait(directions(), config.io_timeout))
                return LIBSSH2_ERROR_SOCKET_TIMEOUT;
        }
    }

    template <typename T> T* retry_pointer(const std::function<T*()>& operation) {
        for (;;) {
            if (auto* result = operation(); result != nullptr)
                return result;
            if (libssh2_session_last_errno(session) != LIBSSH2_ERROR_EAGAIN)
                return nullptr;
            if (!wait(directions(), config.io_timeout))
                return nullptr;
        }
    }

    Status result_status(std::string_view operation, int result) const {
        if (result == 0)
            return Status::ok();
        return {map_error(result), libssh_error_message(session, operation, result)};
    }

    void abort_transport() noexcept {
        // 打断 EAGAIN 期间状态机时不能继续复用同一会话。shutdown 不转移 socket 所有权，
        // 外部 take_ownership=false 的调用方仍负责 close；会话自己只标记不可再用。
        disconnected = true;
        authenticated = false;
        if (socket != INVALID_SOCKET)
            shutdown(socket, SD_BOTH);
    }

    void release_channel(LIBSSH2_CHANNEL* channel) noexcept {
        if (!channel || !session || destroy_attempted || owner != std::this_thread::get_id())
            return;
        int result = libssh2_channel_free(channel);
        if (result == LIBSSH2_ERROR_EAGAIN) {
            // 不能把一次非阻塞 free 当成完成。关闭传输后 close 的发送会快速失败，
            // libssh2 随即释放通道；禁止为了析构等待一个已取消的 Reactor 任务。
            abort_transport();
            result = libssh2_channel_free(channel);
            if (result == LIBSSH2_ERROR_EAGAIN) {
                // 防御异常后端：剩余通道仍由 LIBSSH2_SESSION 列表持有，父会话析构
                // 会在已 shutdown 的传输上回收；绝不重试一个已经成功 free 的指针。
                libssh2_session_set_blocking(session, 1);
                libssh2_session_set_timeout(session, 50);
                (void)libssh2_channel_free(channel);
                libssh2_session_set_blocking(session, 0);
            }
        }
    }

    static void clear_auxiliary_write(AuxiliarySlot& slot) noexcept {
        if (!slot.pending_write.empty())
            SecureZeroMemory(slot.pending_write.data(), slot.pending_write.size());
        slot.pending_write.clear();
    }

    static void clear_auxiliary_buffers(AuxiliarySlot& slot) noexcept {
        clear_auxiliary_write(slot);
        if (!slot.command.empty())
            SecureZeroMemory(slot.command.data(), slot.command.size());
        slot.command.clear();
    }

    Status auxiliary_error(int result) const {
        // Never include helper commands, nonces, payloads or remote diagnostics.
        return {map_error(result), L"Auxiliary SSH channel operation failed."};
    }

    AsyncProgress auxiliary_progress() const {
        return {AsyncState::would_block, directions()};
    }

    Result<AsyncProgress> advance_auxiliary_open(AuxiliarySlot& slot) {
        if (slot.phase == AuxiliaryPhase::open)
            return AsyncProgress{};
        if (slot.phase == AuxiliaryPhase::created || slot.phase == AuxiliaryPhase::opening) {
            // libssh2's open_state is session-wide, not channel-local.
            if (auxiliary_open_slot && auxiliary_open_slot != &slot)
                return Status{ErrorCode::conflict, L"Another auxiliary channel is opening."};
            auxiliary_open_slot = &slot;
            slot.phase = AuxiliaryPhase::opening;
            auto* channel = libssh2_channel_open_session(session);
            if (!channel) {
                const auto result = libssh2_session_last_errno(session);
                if (result == LIBSSH2_ERROR_EAGAIN) {
                    slot.pending = AuxiliaryPending::open;
                    return auxiliary_progress();
                }
                auxiliary_open_slot = nullptr;
                slot.pending = AuxiliaryPending::none;
                slot.phase = AuxiliaryPhase::closed;
                // Fixed libssh2 1.11.1 maps SSH_MSG_CHANNEL_OPEN_FAILURE here
                // only after freeing its open_channel and resetting open_state.
                // Native transport/protocol errors do not prove this boundary.
                slot.startup_rejected = result == LIBSSH2_ERROR_CHANNEL_FAILURE;
                return auxiliary_error(result ? result : LIBSSH2_ERROR_PROTO);
            }
            auxiliary_open_slot = nullptr;
            slot.channel = channel;
            slot.pending = AuxiliaryPending::none;
            slot.phase = slot.close_requested ? AuxiliaryPhase::eof : AuxiliaryPhase::starting;
            return AsyncProgress{AsyncState::would_block, WaitDirection::none};
        }
        if (slot.phase != AuxiliaryPhase::starting)
            return Status{ErrorCode::conflict,
                          L"Auxiliary channel cannot be opened in this state."};
        const auto result =
            libssh2_channel_process_startup(slot.channel,
                                            "exec",
                                            4,
                                            slot.command.data(),
                                            static_cast<unsigned>(slot.command.size()));
        if (result == LIBSSH2_ERROR_EAGAIN) {
            slot.pending = AuxiliaryPending::start;
            return auxiliary_progress();
        }
        slot.pending = AuxiliaryPending::none;
        if (result != 0) {
            slot.startup_rejected = result == LIBSSH2_ERROR_CHANNEL_REQUEST_DENIED;
            slot.phase = AuxiliaryPhase::eof;
            slot.close_requested = true;
            return auxiliary_error(result);
        }
        slot.phase = slot.close_requested ? AuxiliaryPhase::eof : AuxiliaryPhase::open;
        return slot.close_requested ? AsyncProgress{AsyncState::would_block, WaitDirection::none}
                                    : AsyncProgress{};
    }

    Result<AsyncProgress> advance_auxiliary_close(AuxiliarySlot& slot) {
        slot.close_requested = true;
        if (slot.parked)
            return Status{ErrorCode::protocol_error,
                          L"Auxiliary channel is retained until session teardown."};
        if (slot.phase == AuxiliaryPhase::closed)
            return AsyncProgress{};
        if (slot.phase == AuxiliaryPhase::created ||
            (slot.phase == AuxiliaryPhase::starting && slot.pending == AuxiliaryPending::none)) {
            slot.phase = slot.channel ? AuxiliaryPhase::eof : AuxiliaryPhase::closed;
            return slot.channel ? AsyncProgress{AsyncState::would_block, WaitDirection::none}
                                : AsyncProgress{};
        }
        if (slot.phase == AuxiliaryPhase::opening || slot.phase == AuxiliaryPhase::starting)
            return advance_auxiliary_open(slot); // Finish the exact in-flight operation first.
        if (slot.phase == AuxiliaryPhase::open) {
            if (slot.pending == AuxiliaryPending::write) {
                const auto result = libssh2_channel_write_ex(
                    slot.channel, 0, slot.pending_write.data(), slot.pending_write.size());
                if (result == LIBSSH2_ERROR_EAGAIN)
                    return auxiliary_progress();
                clear_auxiliary_write(slot);
                slot.pending = AuxiliaryPending::none;
                if (result < 0) {
                    slot.parked = true;
                    return auxiliary_error(static_cast<int>(result));
                }
                slot.phase = AuxiliaryPhase::eof;
                return AsyncProgress{AsyncState::would_block, WaitDirection::none};
            }
            if (slot.pending == AuxiliaryPending::read_out ||
                slot.pending == AuxiliaryPending::read_err) {
                std::array<char, 64 * 1024> discarded{};
                const auto result = libssh2_channel_read_ex(
                    slot.channel,
                    slot.pending == AuxiliaryPending::read_err ? SSH_EXTENDED_DATA_STDERR : 0,
                    discarded.data(),
                    slot.pending_read_size);
                SecureZeroMemory(discarded.data(), discarded.size());
                if (result == LIBSSH2_ERROR_EAGAIN) {
                    if (directions() != WaitDirection::read)
                        return auxiliary_progress();
                    // Window adjustment has finished; a plain read wait does
                    // not retain a native packet and can yield to EOF/close.
                    slot.pending = AuxiliaryPending::none;
                    slot.phase = AuxiliaryPhase::eof;
                    return AsyncProgress{AsyncState::would_block, WaitDirection::none};
                }
                slot.pending = AuxiliaryPending::none;
                if (result < 0) {
                    slot.parked = true;
                    return auxiliary_error(static_cast<int>(result));
                }
                slot.phase = AuxiliaryPhase::eof;
                return AsyncProgress{AsyncState::would_block, WaitDirection::none};
            }
            slot.phase = AuxiliaryPhase::eof;
        }
        int result{};
        switch (slot.phase) {
        case AuxiliaryPhase::eof:
            result = libssh2_channel_send_eof(slot.channel);
            slot.pending = AuxiliaryPending::eof;
            break;
        case AuxiliaryPhase::closing:
            result = libssh2_channel_close(slot.channel);
            slot.pending = AuxiliaryPending::close;
            break;
        case AuxiliaryPhase::freeing:
            result = libssh2_channel_free(slot.channel);
            slot.pending = AuxiliaryPending::free;
            break;
        default:
            return Status{ErrorCode::conflict, L"Invalid auxiliary close state."};
        }
        if (result == LIBSSH2_ERROR_EAGAIN)
            return auxiliary_progress();
        slot.pending = AuxiliaryPending::none;
        if (result != 0) {
            // Do not retry an uncertain hard failure or abort the shared transport.
            slot.parked = true;
            return auxiliary_error(result);
        }
        if (slot.phase == AuxiliaryPhase::eof)
            slot.phase = AuxiliaryPhase::closing;
        else if (slot.phase == AuxiliaryPhase::closing)
            slot.phase = AuxiliaryPhase::freeing;
        else {
            slot.channel = nullptr;
            slot.phase = AuxiliaryPhase::closed;
            clear_auxiliary_write(slot);
            return AsyncProgress{};
        }
        return AsyncProgress{AsyncState::would_block, WaitDirection::none};
    }

    struct ChannelOwner {
        Impl* owner{};
        LIBSSH2_CHANNEL* channel{};
        ~ChannelOwner() {
            if (owner && channel)
                owner->release_channel(channel);
        }
        LIBSSH2_CHANNEL* release() noexcept {
            return std::exchange(channel, nullptr);
        }
    };

    // 一次调用共享同一绝对截止时间，不能用每个 EAGAIN 重新开始的 io_timeout，
    // 否则不断输出/慢速响应的远端可以把能力探测永久拖住。
    struct BoundedOperation {
        Impl& owner;
        std::chrono::steady_clock::time_point deadline;
        OperationCancelled cancelled;
        std::chrono::milliseconds wait_quantum{};
        bool interrupted{};
        bool was_cancelled{};

        BoundedOperation(Impl& value, std::chrono::milliseconds timeout, OperationCancelled check)
            : owner(value), deadline(std::chrono::steady_clock::now() + timeout),
              cancelled(std::move(check)) {}

        bool ready() {
            if (interrupted)
                return false;
            bool stopped{};
            if (cancelled) {
                try {
                    stopped = cancelled();
                } catch (...) {
                    stopped = true;
                }
            }
            if (stopped || std::chrono::steady_clock::now() >= deadline) {
                interrupted = true;
                was_cancelled = stopped;
                return false;
            }
            return true;
        }
        bool wait(WaitDirection directions = WaitDirection::none) {
            if (!ready())
                return false;
            if (directions == WaitDirection::none)
                directions = owner.directions();
            if (directions == WaitDirection::none)
                directions = WaitDirection::read;
            for (;;) {
                const auto remaining =
                    std::max(std::chrono::milliseconds(1),
                             std::chrono::duration_cast<std::chrono::milliseconds>(
                                 deadline - std::chrono::steady_clock::now()));
                const auto timeout = wait_quantum > std::chrono::milliseconds::zero()
                                         ? std::min(remaining, wait_quantum)
                                         : remaining;
                bool signaled{}, wait_failed{};
                try {
                    signaled = owner.wait(directions, timeout);
                } catch (...) {
                    // 等待器属于外部 Reactor 边界；异常不能越过 Result 接口并跳过通道收尾。
                    wait_failed = true;
                }
                if (signaled)
                    return ready();
                // Agent 认证也可能在 SSH socket 等待签名鉴权结果。独立的短轮询
                // 防止没有任务取消感知的 select 等待器一直阻塞到总截止时间。
                if (!wait_failed && timeout < remaining && ready())
                    continue;
                interrupted = true;
                if (cancelled) {
                    try {
                        was_cancelled = cancelled();
                    } catch (...) {
                        was_cancelled = true;
                    }
                }
                return false;
            }
        }
        int retry(const std::function<int()>& call) {
            for (;;) {
                if (!ready())
                    return LIBSSH2_ERROR_SOCKET_TIMEOUT;
                const int result = call();
                if (result != LIBSSH2_ERROR_EAGAIN)
                    return result;
                if (!wait())
                    return LIBSSH2_ERROR_SOCKET_TIMEOUT;
            }
        }
        LIBSSH2_CHANNEL* open() {
            for (;;) {
                if (!ready())
                    return nullptr;
                if (auto* channel = libssh2_channel_open_session(owner.session))
                    return channel;
                if (libssh2_session_last_errno(owner.session) != LIBSSH2_ERROR_EAGAIN || !wait())
                    return nullptr;
            }
        }
        Status failure(std::string_view operation, int result) {
            if (interrupted) {
                owner.abort_transport();
                return {was_cancelled ? ErrorCode::cancelled : ErrorCode::network_error,
                        was_cancelled
                            ? L"SSH command operation was cancelled."
                            : L"SSH command operation exceeded its deadline or was interrupted."};
            }
            if (result == 0)
                return {ErrorCode::protocol_error, L"SSH operation returned no channel or result."};
            return owner.result_status(operation, result);
        }
    };

    template <class Allocate, class Release>
    static Status CopyKeyboardResponses(Result<std::vector<std::string>>& result,
                                        std::size_t expected,
                                        LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses,
                                        Allocate&& allocate,
                                        Release&& release) {
        // 回调已转移出来的密码/OTP 不再属于 InteractiveAuthRequest；所有返回分支
        // 都在此擦除，包括响应数错误、分配失败及后续异常。
        struct ResponseWiper {
            Result<std::vector<std::string>>& result;
            ~ResponseWiper() {
                if (result)
                    for (auto& text : result.value()) {
                        SensitiveStringGuard wipe{text};
                    }
            }
        } wipe{result};
        if (!result)
            return result.status();
        if (result.value().size() != expected)
            return {ErrorCode::invalid_argument,
                    L"Keyboard response count does not match prompts."};
        if (expected != 0 && !responses)
            return {ErrorCode::invalid_argument, L"Keyboard response storage is unavailable."};
        struct NativeResponses {
            LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses;
            Release& release;
            std::size_t count{};
            bool committed{};
            ~NativeResponses() {
                if (committed)
                    return;
                for (std::size_t index = 0; index < count; ++index) {
                    auto& response = responses[index];
                    volatile char* at = response.text;
                    for (std::size_t n = 0; n <= response.length; ++n)
                        at[n] = 0;
                    release(response.text);
                    response.text = nullptr;
                    response.length = 0;
                }
            }
        } native{responses, release};
        for (std::size_t index = 0; index < expected; ++index) {
            const auto& text = result.value()[index];
            if (text.size() > (std::numeric_limits<unsigned int>::max)())
                return {ErrorCode::invalid_argument, L"Keyboard response exceeds protocol bounds."};
            auto* allocated = static_cast<char*>(allocate(text.size() + 1));
            if (!allocated)
                return {ErrorCode::io_error, L"Cannot allocate keyboard response."};
            responses[index].text = allocated;
            responses[index].length = static_cast<unsigned int>(text.size());
            ++native.count;
            std::memcpy(allocated, text.data(), text.size());
            allocated[text.size()] = '\0';
        }
        // 成功后 native 响应归 libssh2，用完由库释放；不能在库消费之前擦掉。
        native.committed = true;
        return Status::ok();
    }

    static void keyboard_callback(const char* name,
                                  int name_length,
                                  const char* instruction,
                                  int instruction_length,
                                  int prompt_count,
                                  const LIBSSH2_USERAUTH_KBDINT_PROMPT* prompts,
                                  LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses,
                                  void** abstract) noexcept {
        auto* self = abstract != nullptr ? static_cast<Impl*>(*abstract) : nullptr;
        if (self == nullptr)
            return;
        try {
            if (self->active_keyboard == nullptr || !self->active_keyboard->respond) {
                self->keyboard_error = {
                    ErrorCode::unsupported,
                    L"Keyboard-interactive authentication has no response callback."};
                return;
            }
            if (prompt_count < 0 || (prompt_count > 0 && (!prompts || !responses))) {
                self->keyboard_error = {ErrorCode::protocol_error,
                                        L"Keyboard-interactive prompts are invalid."};
                return;
            }
            std::vector<KeyboardPrompt> converted;
            converted.reserve(static_cast<std::size_t>(std::max(prompt_count, 0)));
            for (int index = 0; index < prompt_count; ++index) {
                converted.push_back({std::string(reinterpret_cast<const char*>(prompts[index].text),
                                                 static_cast<std::size_t>(prompts[index].length)),
                                     prompts[index].echo != 0});
            }
            auto result = self->active_keyboard->respond(
                std::string_view(name != nullptr ? name : "",
                                 static_cast<std::size_t>(std::max(name_length, 0))),
                std::string_view(instruction != nullptr ? instruction : "",
                                 static_cast<std::size_t>(std::max(instruction_length, 0))),
                converted,
                self->active_keyboard->cancelled);
            self->keyboard_error =
                CopyKeyboardResponses(result, converted.size(), responses, std::malloc, std::free);
        } catch (...) {
            // C 回调边界不能传播异常。只置无分配标记，离开 libssh2 后再构造错误消息。
            self->keyboard_callback_failed = true;
        }
    }

    SOCKET socket{INVALID_SOCKET};
    bool owns_socket{};
    SessionConfig config;
    SocketWaitCallback wait;
    std::thread::id owner;
    LIBSSH2_SESSION* session{};
    bool handshake_done{};
    bool host_key_verified{};
    bool authenticated{};
    bool disconnected{};
    bool destroy_attempted{};
    Status destroy_status{ErrorCode::protocol_error,
                          L"SSH native finalization failed; Session is permanently fenced."};
    int keepalive_pending{-1};
    const KeyboardInteractiveAuth* active_keyboard{};
    Status keyboard_error;
    bool keyboard_callback_failed{};
    // Fixed slots include not-yet-open handles and parked failures. Raw handles
    // remain on libssh2's own session list; only session_free reclaims leftovers.
    std::mutex auxiliary_mutex;
    std::array<AuxiliarySlot, 4> auxiliaries;
    AuxiliarySlot* auxiliary_open_slot{};
    std::size_t auxiliary_cleanup_cursor{};
};

namespace {

Result<SOCKET> connect_socket(const SessionConfig& config) {
    if (winsock_runtime().result() != 0) {
        return Status{ErrorCode::network_error, L"WSAStartup failed."};
    }
    // DNS 和全部 IPv4/IPv6 候选共用建连预算，不能每个地址重新等待一个超时。
    const auto deadline = std::chrono::steady_clock::now() + config.connect_timeout;
    auto addresses = ResolveSocketAddresses(config.host, config.port, deadline);
    if (!addresses)
        return addresses.status();
    for (const auto& address : addresses.value()) {
        if (std::chrono::steady_clock::now() >= deadline)
            break;
        const auto candidate = socket(address.family, address.socket_type, address.protocol);
        if (candidate == INVALID_SOCKET)
            continue;
        u_long nonblocking = 1;
        if (ioctlsocket(candidate, FIONBIO, &nonblocking) != 0) {
            closesocket(candidate);
            continue;
        }
        const auto connected =
            ::connect(candidate, address.native_address(), address.address_length);
        if (connected == 0)
            return candidate;
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(candidate);
            continue;
        }

        fd_set writes;
        fd_set errors;
        FD_ZERO(&writes);
        FD_ZERO(&errors);
        FD_SET(candidate, &writes);
        FD_SET(candidate, &errors);
        const auto remaining = std::chrono::ceil<std::chrono::microseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining <= std::chrono::microseconds::zero()) {
            closesocket(candidate);
            break;
        }
        timeval timeout{static_cast<long>(remaining.count() / 1'000'000),
                        static_cast<long>(remaining.count() % 1'000'000)};
        if (select(0, nullptr, &writes, &errors, &timeout) <= 0) {
            closesocket(candidate);
            continue;
        }
        int socket_error = 0;
        int length = sizeof(socket_error);
        if (getsockopt(
                candidate, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&socket_error), &length) ==
                0 &&
            socket_error == 0) {
            return candidate;
        }
        closesocket(candidate);
    }
    return Status{ErrorCode::network_error,
                  L"Cannot connect to the SSH server within the configured timeout."};
}

} // namespace

SshSession::SshSession(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SshSession::~SshSession() = default;

Result<std::shared_ptr<SshSession>> SshSession::connect(SessionConfig config,
                                                        SocketWaitCallback wait) {
    if (config.host.empty() || config.port == 0) {
        return Status{ErrorCode::invalid_argument, L"SSH host and port are required."};
    }
    if (libssh2_runtime().result() != 0) {
        return Status{ErrorCode::protocol_error, L"libssh2 initialization failed."};
    }
    auto connected = connect_socket(config);
    if (!connected)
        return connected.status();
    return adopt_connected_socket(
        static_cast<std::uintptr_t>(connected.value()), true, std::move(config), std::move(wait));
}

Result<std::shared_ptr<SshSession>> SshSession::adopt_connected_socket(std::uintptr_t native_socket,
                                                                       bool take_ownership,
                                                                       SessionConfig config,
                                                                       SocketWaitCallback wait) {
    struct AdoptedSocket {
        SOCKET value{INVALID_SOCKET};
        ~AdoptedSocket() {
            if (value != INVALID_SOCKET)
                closesocket(value);
        }
    } socket_guard{take_ownership ? static_cast<SOCKET>(native_socket) : INVALID_SOCKET};
    if (libssh2_runtime().result() != 0) {
        return Status{ErrorCode::protocol_error, L"libssh2 initialization failed."};
    }
    if (native_socket == static_cast<std::uintptr_t>(INVALID_SOCKET)) {
        return Status{ErrorCode::invalid_argument, L"Invalid connected socket."};
    }
    u_long nonblocking = 1;
    if (ioctlsocket(static_cast<SOCKET>(native_socket), FIONBIO, &nonblocking) != 0) {
        return Status{ErrorCode::network_error,
                      L"Cannot put the connected socket into non-blocking mode."};
    }
    auto impl = std::make_unique<Impl>(
        static_cast<SOCKET>(native_socket), take_ownership, std::move(config), std::move(wait));
    // Impl 完整构造后才转移；分配或固定诊断初始化抛出时，入口 guard 仍会回收 owned socket。
    socket_guard.value = INVALID_SOCKET;
    if (impl->session == nullptr) {
        return Status{ErrorCode::protocol_error, L"Cannot allocate libssh2 session."};
    }
    return std::shared_ptr<SshSession>(new SshSession(std::move(impl)));
}

Result<AsyncProgress> SshSession::advance_handshake() {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (impl_->handshake_done)
        return AsyncProgress{};
    const auto result =
        libssh2_session_handshake(impl_->session, static_cast<libssh2_socket_t>(impl_->socket));
    if (result == 0) {
        impl_->handshake_done = true;
        return AsyncProgress{};
    }
    if (result == LIBSSH2_ERROR_EAGAIN) {
        return AsyncProgress{AsyncState::would_block, impl_->directions()};
    }
    return Status{map_error(result), libssh_error_message(impl_->session, "SSH handshake", result)};
}

WaitDirection SshSession::blocked_directions() const {
    if (impl_->owner != std::this_thread::get_id())
        return WaitDirection::none;
    return impl_->directions();
}
bool SshSession::handshake_complete() const noexcept {
    return impl_->handshake_done;
}
bool SshSession::authenticated() const noexcept {
    return impl_->authenticated;
}

Result<HostKeyInfo> SshSession::inspect_known_host(const std::filesystem::path& known_hosts_file) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    std::scoped_lock known_hosts_lock(known_hosts_mutex);
    if (!impl_->handshake_done) {
        return Status{ErrorCode::protocol_error,
                      L"Host key cannot be checked before SSH handshake completes."};
    }
    std::size_t key_length = 0;
    int key_type = 0;
    const auto* key = libssh2_session_hostkey(impl_->session, &key_length, &key_type);
    const auto key_mask = known_key_mask(key_type);
    if (key == nullptr || key_mask == 0) {
        return Status{ErrorCode::unsupported, L"Unsupported SSH host-key algorithm."};
    }
    auto* hosts = libssh2_knownhost_init(impl_->session);
    if (hosts == nullptr) {
        return Status{ErrorCode::protocol_error, L"Cannot initialize known-hosts parser."};
    }
    struct Guard {
        LIBSSH2_KNOWNHOSTS* value;
        ~Guard() {
            libssh2_knownhost_free(value);
        }
    } guard{hosts};
    if (std::filesystem::exists(known_hosts_file)) {
        const auto filename = path_utf8(known_hosts_file);
        if (libssh2_knownhost_readfile(hosts, filename.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH) <
            0) {
            return Status{ErrorCode::io_error, L"Cannot read known_hosts."};
        }
    }
    struct libssh2_knownhost* matched = nullptr;
    const auto checked = libssh2_knownhost_checkp(hosts,
                                                  impl_->config.host.c_str(),
                                                  impl_->config.port,
                                                  key,
                                                  key_length,
                                                  LIBSSH2_KNOWNHOST_TYPE_PLAIN |
                                                      LIBSSH2_KNOWNHOST_KEYENC_RAW | key_mask,
                                                  &matched);
    HostKeyState state;
    if (checked == LIBSSH2_KNOWNHOST_CHECK_MATCH)
        state = HostKeyState::matched;
    else if (checked == LIBSSH2_KNOWNHOST_CHECK_NOTFOUND)
        state = HostKeyState::not_found;
    else if (checked == LIBSSH2_KNOWNHOST_CHECK_MISMATCH)
        state = HostKeyState::mismatch;
    else
        return Status{ErrorCode::protocol_error, L"Known-hosts verification failed."};
    impl_->host_key_verified = state == HostKeyState::matched;
    return HostKeyInfo{state, hostkey_algorithm(key_type), sha256_fingerprint(impl_->session)};
}

Status SshSession::accept_host_key(const std::filesystem::path& known_hosts_file,
                                   bool replace_changed) {
    std::scoped_lock known_hosts_lock(known_hosts_mutex);
    auto inspected = inspect_known_host(known_hosts_file);
    if (!inspected)
        return inspected.status();
    if (inspected.value().state == HostKeyState::matched)
        return Status::ok();
    if (inspected.value().state == HostKeyState::mismatch && !replace_changed) {
        return {ErrorCode::host_key_rejected,
                L"Host key changed; explicit replacement approval is required."};
    }

    std::size_t key_length = 0;
    int key_type = 0;
    const auto* key = libssh2_session_hostkey(impl_->session, &key_length, &key_type);
    const auto key_mask = known_key_mask(key_type);
    auto* hosts = libssh2_knownhost_init(impl_->session);
    if (hosts == nullptr) {
        return {ErrorCode::protocol_error, L"Cannot initialize known-hosts parser."};
    }
    struct Guard {
        LIBSSH2_KNOWNHOSTS* value;
        ~Guard() {
            libssh2_knownhost_free(value);
        }
    } guard{hosts};
    const auto filename = path_utf8(known_hosts_file);
    if (std::filesystem::exists(known_hosts_file) &&
        libssh2_knownhost_readfile(hosts, filename.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH) < 0) {
        return {ErrorCode::io_error, L"Cannot read known_hosts."};
    }
    struct libssh2_knownhost* existing = nullptr;
    const auto checked = libssh2_knownhost_checkp(hosts,
                                                  impl_->config.host.c_str(),
                                                  impl_->config.port,
                                                  key,
                                                  key_length,
                                                  LIBSSH2_KNOWNHOST_TYPE_PLAIN |
                                                      LIBSSH2_KNOWNHOST_KEYENC_RAW | key_mask,
                                                  &existing);
    if (checked == LIBSSH2_KNOWNHOST_CHECK_MISMATCH && replace_changed && existing != nullptr) {
        if (libssh2_knownhost_del(hosts, existing) != 0) {
            return {ErrorCode::io_error, L"Cannot remove changed known-host entry."};
        }
    } else if (checked == LIBSSH2_KNOWNHOST_CHECK_MISMATCH && replace_changed) {
        return {ErrorCode::protocol_error,
                L"Changed host key could not be located for safe replacement."};
    }
    std::string host = impl_->config.port == 22
                           ? impl_->config.host
                           : "[" + impl_->config.host + "]:" + std::to_string(impl_->config.port);
    constexpr std::string_view comment = "SLink";
    if (libssh2_knownhost_addc(hosts,
                               host.data(),
                               nullptr,
                               const_cast<char*>(key),
                               key_length,
                               comment.data(),
                               comment.size(),
                               LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW |
                                   key_mask,
                               nullptr) != 0) {
        return {ErrorCode::io_error, L"Cannot add known-host entry."};
    }
    if (!known_hosts_file.parent_path().empty()) {
        std::error_code directory_error;
        std::filesystem::create_directories(known_hosts_file.parent_path(), directory_error);
        if (directory_error) {
            return {ErrorCode::io_error, L"Cannot create known_hosts directory."};
        }
    }
    const auto temporary =
        known_hosts_file.parent_path() /
        (known_hosts_file.filename().wstring() + L".SLink.tmp." +
         std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) +
         L"." + std::to_wstring(known_hosts_temp_sequence.fetch_add(1, std::memory_order_relaxed)));
    const auto temporary_filename = path_utf8(temporary);
    if (libssh2_knownhost_writefile(
            hosts, temporary_filename.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH) != 0) {
        return {ErrorCode::io_error, L"Cannot write known_hosts."};
    }
    if (!MoveFileExW(temporary.c_str(),
                     known_hosts_file.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD move_error = GetLastError();
        DeleteFileW(temporary.c_str());
        return {ErrorCode::io_error,
                L"Cannot atomically replace known_hosts (Windows error " +
                    std::to_wstring(move_error) + L")."};
    }
    impl_->host_key_verified = true;
    return Status::ok();
}

Status SshSession::authenticate(const PasswordAuth& auth) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (!impl_->handshake_done) {
        return {ErrorCode::protocol_error, L"Authentication requires a completed handshake."};
    }
    if (!impl_->host_key_verified) {
        return {ErrorCode::host_key_rejected,
                L"Authentication is blocked until the host key is verified."};
    }
    if (auth.username.empty()) {
        return {ErrorCode::invalid_argument, L"Authentication username is required."};
    }
    const auto result = impl_->retry([&] {
        return libssh2_userauth_password_ex(impl_->session,
                                            auth.username.data(),
                                            static_cast<unsigned int>(auth.username.size()),
                                            auth.password.data(),
                                            static_cast<unsigned int>(auth.password.size()),
                                            nullptr);
    });
    const auto status = impl_->result_status("Password authentication", result);
    if (status)
        impl_->authenticated = true;
    return status;
}

Status SshSession::authenticate(const PrivateKeyAuth& auth) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (!impl_->handshake_done) {
        return {ErrorCode::protocol_error, L"Authentication requires a completed handshake."};
    }
    if (!impl_->host_key_verified) {
        return {ErrorCode::host_key_rejected,
                L"Authentication is blocked until the host key is verified."};
    }
    if (auth.username.empty() || auth.private_key.empty()) {
        return {ErrorCode::invalid_argument, L"Username and in-memory private key are required."};
    }
    const auto* public_data = auth.public_key.empty() ? nullptr : auth.public_key.data();
    const auto* passphrase = auth.passphrase.empty() ? nullptr : auth.passphrase.c_str();
    const auto result = impl_->retry([&] {
        return libssh2_userauth_publickey_frommemory(impl_->session,
                                                     auth.username.data(),
                                                     auth.username.size(),
                                                     public_data,
                                                     auth.public_key.size(),
                                                     auth.private_key.data(),
                                                     auth.private_key.size(),
                                                     passphrase);
    });
    const auto status = impl_->result_status("Private-key authentication", result);
    if (status)
        impl_->authenticated = true;
    return status;
}

Status SshSession::authenticate(const AgentAuth& auth) {
    return authenticate(auth, impl_->config.io_timeout, {});
}

Status SshSession::authenticate(const AgentAuth& auth,
                                std::chrono::milliseconds timeout,
                                OperationCancelled cancelled) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (!impl_->handshake_done) {
        return {ErrorCode::protocol_error, L"Authentication requires a completed handshake."};
    }
    if (!impl_->host_key_verified) {
        return {ErrorCode::host_key_rejected,
                L"Authentication is blocked until the host key is verified."};
    }
    if (auth.username.empty()) {
        return {ErrorCode::invalid_argument, L"Authentication username is required."};
    }
    if (timeout <= std::chrono::milliseconds::zero() || timeout > std::chrono::minutes(5))
        return {ErrorCode::invalid_argument, L"Invalid Agent authentication timeout."};
    Impl::BoundedOperation operation(*impl_, timeout, std::move(cancelled));
    operation.wait_quantum = std::chrono::milliseconds(25);
    const auto failure = [&](std::string_view name, int result) {
        (void)operation.ready();
        if (operation.interrupted) {
            impl_->abort_transport();
            return Status{operation.was_cancelled ? ErrorCode::cancelled : ErrorCode::network_error,
                          operation.was_cancelled ? L"Agent authentication was cancelled."
                                                  : L"Agent authentication exceeded its deadline."};
        }
        if (result == LIBSSH2_ERROR_AGENT_PROTOCOL)
            return Status{ErrorCode::protocol_error,
                          L"Windows OpenSSH Agent returned invalid data or closed its pipe."};
        return operation.failure(name, result);
    };
    if (!operation.ready())
        return failure("Agent connection", LIBSSH2_ERROR_SOCKET_TIMEOUT);
    WindowsOpenSshAgent agent([&] {
        return operation.ready();
    });
    auto result = agent.connect();
    if (result != 0 || !operation.ready())
        return failure("Agent connection", result);
    std::vector<WindowsOpenSshAgent::Bytes> keys;
    result = agent.identities(keys);
    if (result != 0 || !operation.ready())
        return failure("Agent identity listing", result);
    for (const auto& key : keys) {
        WindowsOpenSshAgent::SignContext context{agent, key};
        void* abstract = &context;
        result = operation.retry([&] {
            // RSA 签名算法回退可能经历 EAGAIN，随后服务器直接拒绝而不再次签名。
            // 旧回调错误不能泄漏到这次调用，误阻止枚举剩余身份。
            context.error = 0;
            return libssh2_userauth_publickey(impl_->session,
                                              auth.username.c_str(),
                                              key.data(),
                                              key.size(),
                                              WindowsOpenSshAgent::Sign,
                                              &abstract);
        });
        if (!operation.ready())
            return failure("Agent authentication", result);
        if (result == 0) {
            impl_->authenticated = true;
            return Status::ok();
        }
        if (result == LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED && context.error &&
            context.error != LIBSSH2_ERROR_AUTHENTICATION_FAILED)
            return failure("Agent signing", context.error);
        if (result != LIBSSH2_ERROR_AUTHENTICATION_FAILED &&
            result != LIBSSH2_ERROR_PUBLICKEY_UNVERIFIED) {
            return failure("Agent authentication", result);
        }
    }
    return {ErrorCode::authentication_failed,
            L"No OpenSSH agent identity authenticated successfully."};
}

Status SshSession::authenticate(const KeyboardInteractiveAuth& auth) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (!impl_->handshake_done) {
        return {ErrorCode::protocol_error, L"Authentication requires a completed handshake."};
    }
    if (!impl_->host_key_verified) {
        return {ErrorCode::host_key_rejected,
                L"Authentication is blocked until the host key is verified."};
    }
    if (!auth.respond) {
        return {ErrorCode::unsupported,
                L"Keyboard-interactive authentication requires a secure prompt callback."};
    }
    impl_->active_keyboard = &auth;
    struct ActiveKeyboardGuard {
        Impl& owner;
        ~ActiveKeyboardGuard() {
            owner.active_keyboard = nullptr;
        }
    } active{*impl_};
    impl_->keyboard_error = Status::ok();
    impl_->keyboard_callback_failed = false;
    const auto result = impl_->retry([&] {
        return libssh2_userauth_keyboard_interactive_ex(
            impl_->session,
            auth.username.data(),
            static_cast<unsigned int>(auth.username.size()),
            &Impl::keyboard_callback);
    });
    impl_->active_keyboard = nullptr;
    if (impl_->keyboard_callback_failed)
        return {ErrorCode::io_error, L"Keyboard-interactive response callback failed."};
    if (!impl_->keyboard_error)
        return impl_->keyboard_error;
    const auto status = impl_->result_status("Keyboard-interactive authentication", result);
    if (status)
        impl_->authenticated = true;
    return status;
}

const SessionConfig& SshSession::config() const noexcept {
    return impl_->config;
}
Status SshSession::configure_keepalive(const std::chrono::seconds interval, const bool want_reply) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (impl_->keepalive_pending != -1)
        return {ErrorCode::conflict, L"Cannot reconfigure an in-flight SSH keepalive."};
    if (interval.count() < 0 ||
        static_cast<std::uint64_t>(interval.count()) > (std::numeric_limits<unsigned int>::max)()) {
        return {ErrorCode::invalid_argument,
                L"SSH keepalive interval is outside the supported range."};
    }
    libssh2_keepalive_config(
        impl_->session, want_reply ? 1 : 0, static_cast<unsigned int>(interval.count()));
    return Status::ok();
}

Result<AsyncProgress> SshSession::advance_keepalive() {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (!impl_->authenticated || impl_->disconnected) {
        return Status{ErrorCode::protocol_error,
                      L"SSH keepalive requires a live authenticated session."};
    }
    int seconds_to_next = 0;
    const int result =
        slink_ssh_keepalive_step(impl_->session, &impl_->keepalive_pending, &seconds_to_next);
    if (result == LIBSSH2_ERROR_EAGAIN)
        return AsyncProgress{AsyncState::would_block, impl_->directions()};
    if (result != 0)
        return impl_->result_status("SSH keepalive", result);
    return AsyncProgress{};
}
Status SshSession::send_keepalive() {
    for (;;) {
        auto progress = advance_keepalive();
        if (!progress)
            return progress.status();
        if (progress.value().state == AsyncState::complete)
            return Status::ok();
        if (!impl_->wait(progress.value().wait_for, impl_->config.io_timeout)) {
            impl_->abort_transport();
            return {ErrorCode::network_error, L"SSH keepalive wait failed; transport was fenced."};
        }
    }
}
Status SshSession::abandon() {
    if (impl_->owner != std::this_thread::get_id())
        return {ErrorCode::invalid_argument,
                L"SSH native finalization requires its owning thread."};
    return impl_->abandon_native();
}
bool SshSession::native_closed() const noexcept {
    return impl_->session == nullptr;
}
bool SshSession::is_owner_thread() const noexcept {
    return impl_->owner == std::this_thread::get_id();
}

Status SshSession::set_socket_waiter(SocketWaitCallback wait) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (!wait) {
        return {ErrorCode::invalid_argument, L"Socket wait callback cannot be empty."};
    }
    impl_->wait = std::move(wait);
    return Status::ok();
}
std::uintptr_t SshSession::native_socket() const noexcept {
    return static_cast<std::uintptr_t>(impl_->socket);
}

Status SshSession::disconnect() {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    const auto result = impl_->retry([&] {
        return libssh2_session_disconnect_ex(
            impl_->session, SSH_DISCONNECT_BY_APPLICATION, "SLink disconnect", "");
    });
    if (result == 0)
        impl_->disconnected = true;
    return impl_->result_status("SSH disconnect", result);
}

class ShellChannel::Impl {
public:
    Impl(std::shared_ptr<SshSession> parent, LIBSSH2_CHANNEL* value)
        : session(std::move(parent)), channel(value) {}
    ~Impl() {
        if (channel != nullptr)
            session->impl_->release_channel(channel);
    }
    std::shared_ptr<SshSession> session;
    LIBSSH2_CHANNEL* channel{};
    std::optional<std::pair<std::uint32_t, std::uint32_t>> pending_resize;
};

ShellChannel::ShellChannel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ShellChannel::~ShellChannel() = default;
bool ShellChannel::belongs_to(const SshSession& session) const noexcept {
    return impl_->session.get() == &session;
}

class AuxiliaryChannel::Impl {
public:
    Impl(std::shared_ptr<SshSession> parent, std::size_t slot_index)
        : session(std::move(parent)), index(slot_index) {}
    ~Impl() {
        if (!reserved)
            return;
        auto& parent = *session->impl_;
        std::scoped_lock lock(parent.auxiliary_mutex);
        auto& slot = parent.auxiliaries[index];
        // No libssh2 call, including on a non-owner thread. Parent lifetime must
        // still be owned by the Reactor so releasing this reference is harmless.
        if (slot.phase == SshSession::Impl::AuxiliaryPhase::created ||
            slot.phase == SshSession::Impl::AuxiliaryPhase::closed) {
            SshSession::Impl::clear_auxiliary_buffers(slot);
            slot = {};
        } else {
            slot.retired = true;
            slot.close_requested = true;
        }
    }
    std::shared_ptr<SshSession> session;
    std::size_t index;
    bool reserved{};
};

AuxiliaryChannel::AuxiliaryChannel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
AuxiliaryChannel::~AuxiliaryChannel() = default;

Result<std::unique_ptr<AuxiliaryChannel>>
SshSession::create_auxiliary_channel(std::string command) {
    SensitiveStringGuard command_guard{command};
    if (const auto status = impl_->require_owner(); !status)
        return status;
    if (command.empty() || command.size() > 64 * 1024 || command.find('\0') != command.npos)
        return Status{ErrorCode::invalid_argument, L"Invalid auxiliary exec command."};
    if (!impl_->authenticated)
        return Status{ErrorCode::authentication_failed,
                      L"Auxiliary channel requires authentication."};
    std::scoped_lock lock(impl_->auxiliary_mutex);
    for (std::size_t i = 0; i < impl_->auxiliaries.size(); ++i) {
        auto& slot = impl_->auxiliaries[i];
        if (slot.phase != Impl::AuxiliaryPhase::unused)
            continue;
        // Allocate wrappers before claiming the slot; allocation failure cannot
        // strand quota or invoke a locking retirement destructor under this lock.
        auto state = std::make_unique<AuxiliaryChannel::Impl>(shared_from_this(), i);
        auto result = std::unique_ptr<AuxiliaryChannel>(new AuxiliaryChannel(std::move(state)));
        // Copy then wipe the by-value parameter on every exit, including its
        // full live SSO range. An ordinary string move can leave a nonce tail.
        slot.command = command;
        slot.phase = Impl::AuxiliaryPhase::created;
        result->impl_->reserved = true;
        return result;
    }
    return Status{ErrorCode::conflict, L"Auxiliary channel quota exhausted."};
}

Result<AsyncProgress> SshSession::advance_auxiliary_cleanup() {
    if (const auto status = impl_->require_owner(); !status)
        return status;
    std::scoped_lock lock(impl_->auxiliary_mutex);
    auto selected = impl_->auxiliaries.size();
    // Do not alternate retired operations across EAGAIN. This only arbitrates
    // the cleanup slots; it is not a gate for ordinary PTY/session operations.
    for (std::size_t i = 0; i < impl_->auxiliaries.size(); ++i) {
        const auto& slot = impl_->auxiliaries[i];
        if (slot.retired && !slot.parked && slot.pending != Impl::AuxiliaryPending::none) {
            selected = i;
            break;
        }
    }
    if (selected == impl_->auxiliaries.size()) {
        for (std::size_t n = 0; n < impl_->auxiliaries.size(); ++n) {
            const auto i = impl_->auxiliary_cleanup_cursor++ % impl_->auxiliaries.size();
            if (impl_->auxiliaries[i].retired && !impl_->auxiliaries[i].parked) {
                selected = i;
                break;
            }
        }
    }
    if (selected == impl_->auxiliaries.size())
        return AsyncProgress{};
    auto& slot = impl_->auxiliaries[selected];
    auto progress = impl_->advance_auxiliary_close(slot);
    if (slot.phase == Impl::AuxiliaryPhase::closed) {
        Impl::clear_auxiliary_buffers(slot);
        slot = {};
    }
    if (!progress)
        return progress.status();
    for (const auto& remaining : impl_->auxiliaries)
        if (remaining.retired && !remaining.parked)
            return AsyncProgress{AsyncState::would_block, progress.value().wait_for};
    return AsyncProgress{};
}

Result<AsyncProgress> AuxiliaryChannel::advance_open() {
    auto& parent = *impl_->session->impl_;
    if (const auto status = parent.require_owner(); !status)
        return status;
    std::scoped_lock lock(parent.auxiliary_mutex);
    auto& slot = parent.auxiliaries[impl_->index];
    if (slot.close_requested)
        return Status{ErrorCode::conflict, L"Auxiliary channel is closing."};
    return parent.advance_auxiliary_open(slot);
}

Result<ChannelIo> AuxiliaryChannel::read(std::span<std::byte> output, bool stderr_stream) {
    auto& parent = *impl_->session->impl_;
    if (const auto status = parent.require_owner(); !status)
        return status;
    std::scoped_lock lock(parent.auxiliary_mutex);
    auto& slot = parent.auxiliaries[impl_->index];
    const auto operation = stderr_stream ? SshSession::Impl::AuxiliaryPending::read_err
                                         : SshSession::Impl::AuxiliaryPending::read_out;
    if (slot.phase != SshSession::Impl::AuxiliaryPhase::open || slot.close_requested ||
        (slot.pending != SshSession::Impl::AuxiliaryPending::none && slot.pending != operation))
        return Status{ErrorCode::conflict,
                      L"Auxiliary read conflicts with an in-flight operation."};
    if (output.empty() || output.size() > 64 * 1024)
        return Status{ErrorCode::invalid_argument, L"Invalid auxiliary read size."};
    if (slot.pending == operation && slot.pending_read_size != output.size())
        return Status{ErrorCode::invalid_argument, L"Auxiliary read retry changed its size."};
    const auto result = libssh2_channel_read_ex(slot.channel,
                                                stderr_stream ? SSH_EXTENDED_DATA_STDERR : 0,
                                                reinterpret_cast<char*>(output.data()),
                                                output.size());
    if (result == LIBSSH2_ERROR_EAGAIN) {
        const auto directions = parent.directions();
        // A plain inbound wait has no pending window-adjust packet. Pin reads
        // conservatively when a write (or unknown) direction may be involved.
        slot.pending = directions == WaitDirection::read ? SshSession::Impl::AuxiliaryPending::none
                                                         : operation;
        slot.pending_read_size = output.size();
        return ChannelIo{0, false, directions};
    }
    slot.pending = SshSession::Impl::AuxiliaryPending::none;
    if (result < 0)
        return parent.auxiliary_error(static_cast<int>(result));
    return ChannelIo{static_cast<std::size_t>(result), libssh2_channel_eof(slot.channel) != 0};
}

Result<ChannelIo> AuxiliaryChannel::write(std::span<const std::byte> input) {
    auto& parent = *impl_->session->impl_;
    if (const auto status = parent.require_owner(); !status)
        return status;
    std::scoped_lock lock(parent.auxiliary_mutex);
    auto& slot = parent.auxiliaries[impl_->index];
    if (slot.phase != SshSession::Impl::AuxiliaryPhase::open || slot.close_requested ||
        (slot.pending != SshSession::Impl::AuxiliaryPending::none &&
         slot.pending != SshSession::Impl::AuxiliaryPending::write))
        return Status{ErrorCode::conflict,
                      L"Auxiliary write conflicts with an in-flight operation."};
    if (input.empty() || input.size() > 64 * 1024)
        return Status{ErrorCode::invalid_argument, L"Invalid auxiliary write size."};
    const std::string_view bytes(reinterpret_cast<const char*>(input.data()), input.size());
    if (slot.pending == SshSession::Impl::AuxiliaryPending::write) {
        if (bytes != slot.pending_write)
            return Status{ErrorCode::invalid_argument, L"Auxiliary write retry changed its bytes."};
    } else {
        slot.pending_write.assign(bytes);
    }
    const auto result = libssh2_channel_write_ex(
        slot.channel, 0, slot.pending_write.data(), slot.pending_write.size());
    if (result == LIBSSH2_ERROR_EAGAIN) {
        slot.pending = SshSession::Impl::AuxiliaryPending::write;
        return ChannelIo{0, false, parent.directions()};
    }
    slot.pending = SshSession::Impl::AuxiliaryPending::none;
    SshSession::Impl::clear_auxiliary_write(slot);
    if (result < 0)
        return parent.auxiliary_error(static_cast<int>(result));
    return ChannelIo{static_cast<std::size_t>(result), libssh2_channel_eof(slot.channel) != 0};
}

Status AuxiliaryChannel::request_close() {
    auto& parent = *impl_->session->impl_;
    if (const auto status = parent.require_owner(); !status)
        return status;
    std::scoped_lock lock(parent.auxiliary_mutex);
    parent.auxiliaries[impl_->index].close_requested = true;
    return Status::ok();
}

Result<AsyncProgress> AuxiliaryChannel::advance_close() {
    auto& parent = *impl_->session->impl_;
    if (const auto status = parent.require_owner(); !status)
        return status;
    std::scoped_lock lock(parent.auxiliary_mutex);
    return parent.advance_auxiliary_close(parent.auxiliaries[impl_->index]);
}

bool AuxiliaryChannel::opened() const {
    auto& parent = *impl_->session->impl_;
    std::scoped_lock lock(parent.auxiliary_mutex);
    const auto& slot = parent.auxiliaries[impl_->index];
    return slot.phase == SshSession::Impl::AuxiliaryPhase::open && !slot.close_requested;
}

bool AuxiliaryChannel::closed() const {
    auto& parent = *impl_->session->impl_;
    std::scoped_lock lock(parent.auxiliary_mutex);
    return parent.auxiliaries[impl_->index].phase == SshSession::Impl::AuxiliaryPhase::closed;
}

bool AuxiliaryChannel::busy() const {
    auto& parent = *impl_->session->impl_;
    std::scoped_lock lock(parent.auxiliary_mutex);
    return parent.auxiliaries[impl_->index].pending != SshSession::Impl::AuxiliaryPending::none;
}
bool AuxiliaryChannel::rejected() const {
    auto& parent = *impl_->session->impl_;
    std::scoped_lock lock(parent.auxiliary_mutex);
    return parent.auxiliaries[impl_->index].startup_rejected;
}

Result<std::unique_ptr<ShellChannel>>
SshSession::open_shell(std::string terminal_type, std::uint32_t columns, std::uint32_t rows) {
    return open_terminal_channel(
        std::move(terminal_type), columns, rows, {}, impl_->config.io_timeout, {});
}

Result<std::unique_ptr<ShellChannel>>
SshSession::open_pty_command(std::string terminal_type,
                             std::uint32_t columns,
                             std::uint32_t rows,
                             std::string command,
                             std::chrono::milliseconds timeout,
                             OperationCancelled cancelled) {
    if (command.empty())
        return Status{ErrorCode::invalid_argument, L"PTY command cannot be empty."};
    return open_terminal_channel(
        std::move(terminal_type), columns, rows, std::move(command), timeout, std::move(cancelled));
}

Result<std::unique_ptr<ShellChannel>>
SshSession::open_terminal_channel(std::string terminal_type,
                                  std::uint32_t columns,
                                  std::uint32_t rows,
                                  std::string command,
                                  std::chrono::milliseconds timeout,
                                  OperationCancelled cancelled) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (terminal_type.empty() || terminal_type.size() > 128 ||
        terminal_type.find('\0') != std::string::npos || !columns || !rows ||
        columns > static_cast<std::uint32_t>(INT_MAX) ||
        rows > static_cast<std::uint32_t>(INT_MAX) || command.size() > 64 * 1024 ||
        command.find('\0') != std::string::npos || timeout <= std::chrono::milliseconds::zero() ||
        timeout > std::chrono::minutes(1))
        return Status{ErrorCode::invalid_argument, L"Invalid PTY command parameters."};
    if (!impl_->authenticated) {
        return Status{ErrorCode::authentication_failed,
                      L"Shell channel requires an authenticated session."};
    }
    Impl::BoundedOperation operation(*impl_, timeout, std::move(cancelled));
    auto* channel = operation.open();
    if (channel == nullptr) {
        const auto error = libssh2_session_last_errno(impl_->session);
        return operation.failure("Open shell channel", error);
    }
    Impl::ChannelOwner owner{impl_.get(), channel};
    auto result = operation.retry([&] {
        return libssh2_channel_request_pty_ex(channel,
                                              terminal_type.data(),
                                              static_cast<unsigned int>(terminal_type.size()),
                                              nullptr,
                                              0,
                                              static_cast<int>(columns),
                                              static_cast<int>(rows),
                                              0,
                                              0);
    });
    if (result == 0) {
        result = operation.retry([&] {
            return command.empty()
                       ? libssh2_channel_shell(channel)
                       : libssh2_channel_process_startup(channel,
                                                         "exec",
                                                         4,
                                                         command.data(),
                                                         static_cast<unsigned int>(command.size()));
        });
    }
    if (result != 0) {
        return operation.failure("Start PTY shell", result);
    }
    // 所有可能抛 bad_alloc 的包装器分配先用空 channel 完成。任一步分配失败都由
    // ChannelOwner 回收原生句柄，不能在 make_unique/new 之间出现泄漏或双重释放。
    auto state = std::make_unique<ShellChannel::Impl>(shared_from_this(), nullptr);
    auto shell = std::unique_ptr<ShellChannel>(new ShellChannel(std::move(state)));
    shell->impl_->channel = owner.release();
    return shell;
}

Result<CommandResult> SshSession::execute_command(std::string command,
                                                  std::size_t maximum_output,
                                                  std::chrono::milliseconds timeout,
                                                  OperationCancelled cancelled) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (command.empty() || command.size() > 64 * 1024 || command.find('\0') != std::string::npos ||
        maximum_output > 1024 * 1024 || timeout <= std::chrono::milliseconds::zero() ||
        timeout > std::chrono::minutes(1))
        return Status{ErrorCode::invalid_argument, L"Invalid SSH command parameters."};
    if (!impl_->authenticated)
        return Status{ErrorCode::authentication_failed,
                      L"Command channel requires an authenticated session."};
    Impl::BoundedOperation operation(*impl_, timeout, std::move(cancelled));
    auto* channel = operation.open();
    if (!channel)
        return operation.failure("Open command channel",
                                 libssh2_session_last_errno(impl_->session));
    Impl::ChannelOwner owner{impl_.get(), channel};
    int result = operation.retry([&] {
        return libssh2_channel_process_startup(
            channel, "exec", 4, command.data(), static_cast<unsigned int>(command.size()));
    });
    if (result != 0)
        return operation.failure("Execute SSH command", result);
    // 探测命令不读取用户输入。尽早关闭 stdin，避免 read/cat 之类错误配置一直等待，
    // 仍以同一总截止时间处理输出和远端退出。
    result = operation.retry([&] {
        return libssh2_channel_send_eof(channel);
    });
    if (result != 0)
        return operation.failure("Close command input", result);

    CommandResult output;
    std::array<char, 4096> buffer{};
    for (;;) {
        if (!operation.ready())
            return operation.failure("Read command output", LIBSSH2_ERROR_SOCKET_TIMEOUT);
        bool read_any{};
        for (const int stream : {0, SSH_EXTENDED_DATA_STDERR}) {
            const auto count =
                libssh2_channel_read_ex(channel, stream, buffer.data(), buffer.size());
            if (count == LIBSSH2_ERROR_EAGAIN)
                continue;
            if (count < 0)
                return operation.failure("Read command output", static_cast<int>(count));
            if (count == 0)
                continue;
            const auto bytes = static_cast<std::size_t>(count);
            const auto total = output.stdout_data.size() + output.stderr_data.size();
            if (bytes > maximum_output - total) {
                impl_->abort_transport();
                return Status{ErrorCode::protocol_error, L"SSH command output exceeded its limit."};
            }
            (stream == 0 ? output.stdout_data : output.stderr_data).append(buffer.data(), bytes);
            read_any = true;
        }
        // 两条流都读空后才确认 EOF，不能把 stderr 的最后一批数据遗漏。
        if (!read_any && libssh2_channel_eof(channel))
            break;
        if (!read_any && !operation.wait())
            return operation.failure("Wait command output", LIBSSH2_ERROR_SOCKET_TIMEOUT);
    }
    result = operation.retry([&] {
        return libssh2_channel_close(channel);
    });
    if (result == 0)
        result = operation.retry([&] {
            return libssh2_channel_wait_closed(channel);
        });
    if (result != 0)
        return operation.failure("Close command channel", result);
    output.exit_status = libssh2_channel_get_exit_status(channel);
    result = operation.retry([&] {
        return libssh2_channel_free(channel);
    });
    if (result != 0)
        return operation.failure("Free command channel", result);
    owner.release();
    return output;
}

Result<ChannelIo> ShellChannel::read(std::span<std::byte> output, bool stderr_stream) {
    if (const auto owner = impl_->session->impl_->require_owner(); !owner)
        return owner;
    const auto result = libssh2_channel_read_ex(impl_->channel,
                                                stderr_stream ? SSH_EXTENDED_DATA_STDERR : 0,
                                                reinterpret_cast<char*>(output.data()),
                                                output.size());
    if (result >= 0) {
        return ChannelIo{static_cast<std::size_t>(result),
                         libssh2_channel_eof(impl_->channel) != 0,
                         WaitDirection::none};
    }
    if (result == LIBSSH2_ERROR_EAGAIN) {
        return ChannelIo{0, false, impl_->session->impl_->directions()};
    }
    return Status{map_error(static_cast<int>(result)),
                  libssh_error_message(impl_->session->impl_->session,
                                       "Read shell channel",
                                       static_cast<int>(result))};
}

Result<ChannelIo> ShellChannel::write(std::span<const std::byte> input) {
    if (const auto owner = impl_->session->impl_->require_owner(); !owner)
        return owner;
    const auto result = libssh2_channel_write_ex(
        impl_->channel, 0, reinterpret_cast<const char*>(input.data()), input.size());
    if (result >= 0) {
        return ChannelIo{static_cast<std::size_t>(result), false, WaitDirection::none};
    }
    if (result == LIBSSH2_ERROR_EAGAIN) {
        return ChannelIo{0, false, impl_->session->impl_->directions()};
    }
    return Status{map_error(static_cast<int>(result)),
                  libssh_error_message(impl_->session->impl_->session,
                                       "Write shell channel",
                                       static_cast<int>(result))};
}

Result<AsyncProgress> ShellChannel::advance_resize_pty(std::uint32_t columns, std::uint32_t rows) {
    if (const auto owner = impl_->session->impl_->require_owner(); !owner)
        return owner;
    if (!columns || !rows || columns > static_cast<std::uint32_t>(INT_MAX) ||
        rows > static_cast<std::uint32_t>(INT_MAX))
        return Status{ErrorCode::invalid_argument, L"Invalid PTY dimensions."};
    const auto dimensions = std::pair{columns, rows};
    if (impl_->pending_resize && *impl_->pending_resize != dimensions)
        return Status{ErrorCode::conflict, L"PTY resize retry changed its dimensions."};
    impl_->pending_resize = dimensions;
    const int result = libssh2_channel_request_pty_size_ex(
        impl_->channel, static_cast<int>(columns), static_cast<int>(rows), 0, 0);
    if (result == LIBSSH2_ERROR_EAGAIN)
        return AsyncProgress{AsyncState::would_block, impl_->session->impl_->directions()};
    impl_->pending_resize.reset();
    if (result != 0)
        return impl_->session->impl_->result_status("Resize PTY", result);
    return AsyncProgress{};
}
Status ShellChannel::resize_pty(std::uint32_t columns, std::uint32_t rows) {
    for (;;) {
        auto progress = advance_resize_pty(columns, rows);
        if (!progress)
            return progress.status();
        if (progress.value().state == AsyncState::complete)
            return Status::ok();
        auto& parent = *impl_->session->impl_;
        if (!parent.wait(progress.value().wait_for, parent.config.io_timeout)) {
            parent.abort_transport();
            return {ErrorCode::network_error, L"PTY resize wait failed; transport was fenced."};
        }
    }
}

Status ShellChannel::send_eof() {
    if (const auto owner = impl_->session->impl_->require_owner(); !owner)
        return owner;
    const auto result = impl_->session->impl_->retry([&] {
        return libssh2_channel_send_eof(impl_->channel);
    });
    return impl_->session->impl_->result_status("Send shell EOF", result);
}

bool ShellChannel::eof() const {
    if (impl_->session->impl_->owner != std::this_thread::get_id() ||
        !impl_->session->impl_->session || impl_->session->impl_->disconnected ||
        impl_->session->impl_->destroy_attempted)
        return true;
    return libssh2_channel_eof(impl_->channel) != 0;
}

class Libssh2SftpAdapter final : public transfer::ISftpAdapter,
                                 public std::enable_shared_from_this<Libssh2SftpAdapter> {
public:
    class ReadStream;
    class WriteStream;

    Libssh2SftpAdapter(std::shared_ptr<SshSession> parent, std::string id, LIBSSH2_SFTP* value)
        : session_(std::move(parent)), server_id_(std::move(id)), sftp_(value) {}
    ~Libssh2SftpAdapter() override {
        // A wrong-thread destructor must not call into libssh2. The session owns
        // the underlying allocations and releases them at session teardown.
        if (sftp_ != nullptr && session_->impl_->session != nullptr &&
            !session_->impl_->destroy_attempted &&
            session_->impl_->owner == std::this_thread::get_id()) {
            libssh2_sftp_shutdown(sftp_);
        }
    }

    std::string_view server_id() const noexcept override {
        return server_id_;
    }
    bool connected() const noexcept override {
        return session_->impl_->owner == std::this_thread::get_id() && sftp_ != nullptr &&
               session_->impl_->session != nullptr && !session_->impl_->destroy_attempted &&
               !session_->impl_->disconnected;
    }

    std::string realpath(const std::string_view path) override {
        require_owner();
        const std::string requested(path);
        std::array<char, 32 * 1024> resolved{};
        const auto length = session_->impl_->retry([&] {
            return libssh2_sftp_realpath(sftp_,
                                         requested.c_str(),
                                         resolved.data(),
                                         static_cast<unsigned int>(resolved.size()));
        });
        if (length < 0) {
            throw_last("Resolve SFTP path");
        }
        return std::string(resolved.data(), static_cast<std::size_t>(length));
    }

    void require_owner() const {
        const auto status = session_->impl_->require_owner();
        if (!status) {
            throw std::logic_error("SFTP adapter used outside its owning reactor thread");
        }
        if (sftp_ == nullptr || !session_->impl_->session || session_->impl_->destroy_attempted)
            throw std::runtime_error("SFTP subsystem is closed");
    }

    static std::string owner_from_long_entry(const char* entry, std::size_t capacity) {
        if (entry == nullptr || capacity == 0)
            return {};
        std::size_t length = 0;
        while (length < capacity && entry[length] != '\0')
            ++length;
        std::istringstream stream(std::string(entry, std::min(length, capacity)));
        std::string permissions;
        std::string links;
        std::string owner;
        if (!(stream >> permissions >> links >> owner) || permissions.empty()) {
            return {};
        }
        const char type = permissions.front();
        if (type != '-' && type != 'd' && type != 'l' && type != 'b' && type != 'c' &&
            type != 'p' && type != 's') {
            return {};
        }
        return owner;
    }

    transfer::FileStat convert_stat(const LIBSSH2_SFTP_ATTRIBUTES& attributes,
                                    std::string_view reported_owner = {}) {
        transfer::FileStat result;
        if ((attributes.flags & LIBSSH2_SFTP_ATTR_SIZE) != 0)
            result.size = attributes.filesize;
        if ((attributes.flags & LIBSSH2_SFTP_ATTR_ACMODTIME) != 0)
            result.modified = std::chrono::system_clock::from_time_t(attributes.mtime);
        if ((attributes.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) != 0) {
            result.permissions = attributes.permissions;
            if (LIBSSH2_SFTP_S_ISREG(attributes.permissions))
                result.kind = transfer::FileKind::Regular;
            else if (LIBSSH2_SFTP_S_ISDIR(attributes.permissions))
                result.kind = transfer::FileKind::Directory;
            else if (LIBSSH2_SFTP_S_ISLNK(attributes.permissions))
                result.kind = transfer::FileKind::Symlink;
            else
                result.kind = transfer::FileKind::Other;
        }
        if ((attributes.flags & LIBSSH2_SFTP_ATTR_UIDGID) != 0) {
            if (!reported_owner.empty()) {
                result.owner.assign(reported_owner);
                owner_names_[attributes.uid] = result.owner;
            } else if (const auto known = owner_names_.find(attributes.uid);
                       known != owner_names_.end()) {
                result.owner = known->second;
            } else if (attributes.uid == 0) {
                result.owner = "root";
            }
        }
        return result;
    }

    std::vector<transfer::DirectoryEntry> list(std::string_view path) override {
        require_owner();
        auto* handle = session_->impl_->retry_pointer<LIBSSH2_SFTP_HANDLE>([&] {
            return libssh2_sftp_open_ex(sftp_,
                                        path.data(),
                                        static_cast<unsigned int>(path.size()),
                                        0,
                                        0,
                                        LIBSSH2_SFTP_OPENDIR);
        });
        if (handle == nullptr)
            throw_last("Open SFTP directory");
        struct Guard {
            Libssh2SftpAdapter* self;
            LIBSSH2_SFTP_HANDLE* value;
            ~Guard() {
                self->close_handle(value);
            }
        } guard{this, handle};

        std::vector<transfer::DirectoryEntry> result;
        std::array<char, 32 * 1024> name{};
        std::array<char, 32 * 1024> long_entry{};
        for (;;) {
            LIBSSH2_SFTP_ATTRIBUTES attributes{};
            long_entry.fill('\0');
            const auto read = session_->impl_->retry([&] {
                return libssh2_sftp_readdir_ex(handle,
                                               name.data(),
                                               name.size(),
                                               long_entry.data(),
                                               static_cast<unsigned int>(long_entry.size()),
                                               &attributes);
            });
            if (read == 0)
                break;
            if (read < 0)
                throw_last("Read SFTP directory");
            std::string filename(name.data(), static_cast<std::size_t>(read));
            if (filename == "." || filename == "..")
                continue;
            transfer::ValidateFileName(filename);
            result.push_back(
                {filename,
                 transfer::FileUri::sftp(
                     server_id_, std::string(path) + (path.ends_with('/') ? "" : "/") + filename),
                 convert_stat(attributes,
                              owner_from_long_entry(long_entry.data(), long_entry.size()))});
        }
        return result;
    }

    transfer::FileStat stat(std::string_view path) override {
        require_owner();
        LIBSSH2_SFTP_ATTRIBUTES attributes{};
        const auto result = session_->impl_->retry([&] {
            return libssh2_sftp_stat_ex(sftp_,
                                        path.data(),
                                        static_cast<unsigned int>(path.size()),
                                        LIBSSH2_SFTP_LSTAT,
                                        &attributes);
        });
        if (result != 0)
            throw_last("Stat SFTP path");
        return convert_stat(attributes);
    }

    bool exists(std::string_view path) override {
        require_owner();
        LIBSSH2_SFTP_ATTRIBUTES attributes{};
        const auto result = session_->impl_->retry([&] {
            return libssh2_sftp_stat_ex(sftp_,
                                        path.data(),
                                        static_cast<unsigned int>(path.size()),
                                        LIBSSH2_SFTP_LSTAT,
                                        &attributes);
        });
        if (result == 0)
            return true;
        const auto sftp_error = libssh2_sftp_last_error(sftp_);
        if (sftp_error == LIBSSH2_FX_NO_SUCH_FILE)
            return false;
#ifdef LIBSSH2_FX_NO_SUCH_PATH
        if (sftp_error == LIBSSH2_FX_NO_SUCH_PATH)
            return false;
#endif
        throw_last("Check SFTP path");
    }

    std::unique_ptr<transfer::IReadStream> open_read(std::string_view path,
                                                     std::uint64_t offset) override;
    std::unique_ptr<transfer::IWriteStream>
    open_write(std::string_view path, std::uint64_t offset, bool truncate) override;

    void rename(std::string_view from, std::string_view to, bool replace) override {
        require_owner();

        // SFTP v3's ordinary SSH_FXP_RENAME does not define portable
        // replacement semantics. In particular, OpenSSH rejects an ordinary
        // rename when the destination already exists even when libssh2's
        // OVERWRITE preference flag is supplied. Its posix-rename extension
        // provides the atomic replace operation required by remote editor
        // saves, so use that first whenever replacement was requested.
        if (replace) {
            const auto posix_result = session_->impl_->retry([&] {
                return libssh2_sftp_posix_rename_ex(
                    sftp_, from.data(), from.size(), to.data(), to.size());
            });
            if (posix_result == 0) {
                return;
            }
            const auto sftp_error = libssh2_sftp_last_error(sftp_);
            if (sftp_error != LIBSSH2_FX_OP_UNSUPPORTED) {
                throw_last("Atomically replace SFTP path");
            }
        }

        // Servers without posix-rename@openssh.com may still implement the
        // standard rename request and honor libssh2's overwrite preference.
        // NATIVE/POSIX rename 可能替换目标，不能用于“不覆盖”的最终提交。
        const long flags = replace ? LIBSSH2_SFTP_RENAME_ATOMIC | LIBSSH2_SFTP_RENAME_NATIVE |
                                         LIBSSH2_SFTP_RENAME_OVERWRITE
                                   : 0;
        const auto result = session_->impl_->retry([&] {
            return libssh2_sftp_rename_ex(sftp_,
                                          from.data(),
                                          static_cast<unsigned int>(from.size()),
                                          to.data(),
                                          static_cast<unsigned int>(to.size()),
                                          flags);
        });
        if (result != 0) {
            throw_last(replace ? "Replace SFTP path" : "Rename SFTP path");
        }
    }

    void remove(std::string_view path, bool recursive) override {
        require_owner();
        const auto metadata = stat(path);
        if (metadata.kind == transfer::FileKind::Directory) {
            if (recursive) {
                for (const auto& entry : list(path))
                    remove(entry.uri.path(), true);
            }
            const auto result = session_->impl_->retry([&] {
                return libssh2_sftp_rmdir_ex(
                    sftp_, path.data(), static_cast<unsigned int>(path.size()));
            });
            if (result != 0)
                throw_last("Remove SFTP directory");
        } else {
            const auto result = session_->impl_->retry([&] {
                return libssh2_sftp_unlink_ex(
                    sftp_, path.data(), static_cast<unsigned int>(path.size()));
            });
            if (result != 0)
                throw_last("Remove SFTP file");
        }
    }

    void mkdir(std::string_view path, bool recursive) override {
        require_owner();
        if (!recursive) {
            mkdir_one(path);
            return;
        }
        std::string current = path.starts_with('/') ? "/" : "";
        std::size_t start = path.starts_with('/') ? 1 : 0;
        while (start <= path.size()) {
            const auto end = path.find('/', start);
            const auto component = path.substr(
                start, end == std::string_view::npos ? std::string_view::npos : end - start);
            if (!component.empty()) {
                if (!current.empty() && current.back() != '/')
                    current += '/';
                current.append(component);
                if (!exists(current))
                    mkdir_one(current);
            }
            if (end == std::string_view::npos)
                break;
            start = end + 1;
        }
    }

    void set_permissions(std::string_view path, std::uint32_t permissions) override {
        require_owner();
        LIBSSH2_SFTP_ATTRIBUTES attributes{};
        attributes.flags = LIBSSH2_SFTP_ATTR_PERMISSIONS;
        attributes.permissions = permissions;
        const auto result = session_->impl_->retry([&] {
            return libssh2_sftp_stat_ex(sftp_,
                                        path.data(),
                                        static_cast<unsigned int>(path.size()),
                                        LIBSSH2_SFTP_SETSTAT,
                                        &attributes);
        });
        if (result != 0)
            throw_last("Set SFTP permissions");
    }

    void close_handle(LIBSSH2_SFTP_HANDLE* handle) noexcept {
        // Explicit abandon can release the native SFTP subsystem and all its
        // handles while these C++ stream wrappers still retain their addresses.
        if (handle == nullptr || !session_->impl_->session || session_->impl_->destroy_attempted ||
            session_->impl_->owner != std::this_thread::get_id())
            return;
        session_->impl_->retry([&] {
            return libssh2_sftp_close_handle(handle);
        });
    }

    [[noreturn]] void throw_last(std::string_view operation) const {
        const auto code = libssh2_session_last_errno(session_->impl_->session);
        throw_error(operation, code);
    }

    [[noreturn]] void throw_error(std::string_view operation, int code) const {
        // abandon 之后原始 SFTP 分配可能已随父 Session 释放，不得为了读取错误码触碰
        // 该旧指针。错误类型仍保留 native code，协议状态只在存活的所属线程读取。
        const auto protocol_code = connected() ? libssh2_sftp_last_error(sftp_) : 0UL;
        const auto message = libssh_error_message(session_->impl_->session, operation, code);
        std::string narrow;
        narrow.reserve(message.size());
        for (const auto value : message) {
            narrow.push_back(value <= 0xff ? static_cast<char>(value) : '?');
        }
        throw transfer::SftpOperationError(std::move(narrow), code, protocol_code);
    }

private:
    void mkdir_one(std::string_view path) {
        int result;
        try {
            result = session_->impl_->retry([&] {
                return libssh2_sftp_mkdir_ex(
                    sftp_, path.data(), static_cast<unsigned int>(path.size()), 0755);
            });
        } catch (...) {
            // An interrupted native state machine cannot safely reach the raw
            // SFTP shutdown destructor. Preserve the original local exception.
            try {
                (void)session_->abandon();
            } catch (...) {}
            throw;
        }
        if (result != 0) {
            try {
                throw_error("Create SFTP directory",
                            result); // Capture before final native release.
            } catch (...) {
                // Fixed libssh2 1.11.1 can leave an idle dangling mkdir_packet
                // after a failed send. The opaque finalizer knows this state;
                // stock sftp_shutdown would otherwise free that address twice.
                if (map_error(result) == ErrorCode::network_error) {
                    try {
                        (void)session_->abandon();
                    } catch (...) {}
                }
                throw; // A remote protocol denial remains an ordinary SFTP error.
            }
        }
    }

    std::shared_ptr<SshSession> session_;
    std::string server_id_;
    LIBSSH2_SFTP* sftp_{};
    std::unordered_map<unsigned long, std::string> owner_names_;
};

class Libssh2SftpAdapter::ReadStream final : public transfer::IReadStream {
public:
    ReadStream(std::shared_ptr<Libssh2SftpAdapter> parent, LIBSSH2_SFTP_HANDLE* handle)
        : parent_(std::move(parent)), handle_(handle) {}
    ~ReadStream() override {
        parent_->close_handle(handle_);
    }
    std::size_t read(std::span<std::byte> output) override {
        parent_->require_owner();
        if (output.empty())
            return 0;

        // libssh2 commonly returns one SFTP packet (roughly 32 KiB) even
        // when the caller supplies a multi-megabyte transfer buffer. Returning
        // after every packet forced a worker -> reactor -> worker round trip
        // for each packet. Aggregate packets that libssh2 already has ready,
        // but stop immediately at EAGAIN so one transfer never waits inside a
        // batch and starves terminal channels sharing the reactor.
        constexpr std::size_t kMaximumBatch = 256U * 1024U;
        const std::size_t requested = (std::min)(output.size(), kMaximumBatch);
        const auto first = parent_->session_->impl_->retry([&] {
            const auto value =
                libssh2_sftp_read(handle_, reinterpret_cast<char*>(output.data()), requested);
            return static_cast<int>(value);
        });
        if (first < 0)
            parent_->throw_last("Read SFTP file");
        if (first == 0)
            return 0;

        std::size_t total = static_cast<std::size_t>(first);
        while (total < requested) {
            const auto value = libssh2_sftp_read(
                handle_, reinterpret_cast<char*>(output.data() + total), requested - total);
            if (value == LIBSSH2_ERROR_EAGAIN || value == 0)
                break;
            if (value < 0)
                parent_->throw_last("Read SFTP file");
            total += static_cast<std::size_t>(value);
        }
        return total;
    }

private:
    std::shared_ptr<Libssh2SftpAdapter> parent_;
    LIBSSH2_SFTP_HANDLE* handle_{};
};

class Libssh2SftpAdapter::WriteStream final : public transfer::IWriteStream {
public:
    WriteStream(std::shared_ptr<Libssh2SftpAdapter> parent, LIBSSH2_SFTP_HANDLE* handle)
        : parent_(std::move(parent)), handle_(handle) {}
    ~WriteStream() override {
        parent_->close_handle(handle_);
    }
    void set_cancellation_flag(std::shared_ptr<const std::atomic_bool> flag) override {
        cancellation_flag_ = std::move(flag);
    }
    void write(std::span<const std::byte> input) override {
        parent_->require_owner();
        std::size_t offset = 0;
        while (offset < input.size()) {
            if (cancellation_flag_ && cancellation_flag_->load(std::memory_order_acquire)) {
                throw std::runtime_error("SFTP write cancelled");
            }
            const auto result = parent_->session_->impl_->retry([&] {
                const auto value =
                    libssh2_sftp_write(handle_,
                                       reinterpret_cast<const char*>(input.data() + offset),
                                       input.size() - offset);
                return static_cast<int>(value);
            });
            if (result <= 0)
                parent_->throw_last("Write SFTP file");
            offset += static_cast<std::size_t>(result);
        }
    }
    void flush() override {
        parent_->require_owner();
        // SFTP fsync is an optional OpenSSH extension. Some servers advertise
        // it but never complete the request, leaving libssh2 at EAGAIN until
        // the generic I/O timeout and incorrectly failing an otherwise fully
        // acknowledged upload. Closing the SFTP handle below already drains
        // pending WRITE replies and is the portable completion boundary.
        // Do not initiate the optional fsync extension here.
    }

private:
    std::shared_ptr<Libssh2SftpAdapter> parent_;
    LIBSSH2_SFTP_HANDLE* handle_{};
    std::shared_ptr<const std::atomic_bool> cancellation_flag_;
};

std::unique_ptr<transfer::IReadStream> Libssh2SftpAdapter::open_read(std::string_view path,
                                                                     std::uint64_t offset) {
    require_owner();
    auto* handle = session_->impl_->retry_pointer<LIBSSH2_SFTP_HANDLE>([&] {
        return libssh2_sftp_open_ex(sftp_,
                                    path.data(),
                                    static_cast<unsigned int>(path.size()),
                                    LIBSSH2_FXF_READ,
                                    0,
                                    LIBSSH2_SFTP_OPENFILE);
    });
    if (handle == nullptr)
        throw_last("Open SFTP file for reading");
    if (offset != 0)
        libssh2_sftp_seek64(handle, offset);
    return std::make_unique<ReadStream>(shared_from_this(), handle);
}

std::unique_ptr<transfer::IWriteStream>
Libssh2SftpAdapter::open_write(std::string_view path, std::uint64_t offset, bool truncate) {
    require_owner();
    unsigned long flags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT;
    if (truncate)
        flags |= LIBSSH2_FXF_TRUNC;
    auto* handle = session_->impl_->retry_pointer<LIBSSH2_SFTP_HANDLE>([&] {
        return libssh2_sftp_open_ex(sftp_,
                                    path.data(),
                                    static_cast<unsigned int>(path.size()),
                                    flags,
                                    0644,
                                    LIBSSH2_SFTP_OPENFILE);
    });
    if (handle == nullptr)
        throw_last("Open SFTP file for writing");
    if (offset != 0)
        libssh2_sftp_seek64(handle, offset);
    return std::make_unique<WriteStream>(shared_from_this(), handle);
}

Result<std::shared_ptr<transfer::ISftpAdapter>>
SshSession::create_sftp_adapter(std::string server_id) {
    if (const auto owner = impl_->require_owner(); !owner)
        return owner;
    if (!impl_->authenticated) {
        return Status{ErrorCode::authentication_failed, L"SFTP requires an authenticated session."};
    }
    if (server_id.empty()) {
        return Status{ErrorCode::invalid_argument, L"SFTP server id is required."};
    }
    auto* sftp = impl_->retry_pointer<LIBSSH2_SFTP>([&] {
        return libssh2_sftp_init(impl_->session);
    });
    if (sftp == nullptr) {
        const auto error = libssh2_session_last_errno(impl_->session);
        return Status{map_error(error),
                      libssh_error_message(impl_->session, "Start SFTP subsystem", error)};
    }
    // Register complete local handle/request teardown before publishing any C++
    // wrapper. A rejected registration cannot safely reuse this parent Session.
    if (slink_ssh_sftp_track(sftp) != 0) {
        const auto finalized = abandon();
        if (!finalized)
            return finalized;
        return Status{ErrorCode::protocol_error, L"SFTP native ownership registration failed."};
    }
    return std::static_pointer_cast<transfer::ISftpAdapter>(
        std::make_shared<Libssh2SftpAdapter>(shared_from_this(), std::move(server_id), sftp));
}

#endif

} // namespace SLink::ssh
