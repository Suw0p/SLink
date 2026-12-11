#include "terminal/client_command_tracker.hpp"

#include <algorithm>
#include <deque>
#include <utility>

namespace SLink::terminal {
namespace {

template <class Character> void Wipe(std::basic_string<Character>& value) noexcept {
    volatile Character* data = value.empty() ? nullptr : value.data();
    for (std::size_t i = 0; i < value.size(); ++i)
        data[i] = 0;
    value.clear();
}

struct U32WipeGuard {
    std::u32string& text;
    ~U32WipeGuard() {
        Wipe(text);
    }
};

std::size_t CharacterWidth(char32_t ch) noexcept {
    if (ch >= 0x20 && ch <= 0x7e)
        return 1;
    if ((ch >= 0x2e80 && ch <= 0x303e) || (ch >= 0x3040 && ch <= 0x30ff) ||
        (ch >= 0x3400 && ch <= 0x4dbf) || (ch >= 0x4e00 && ch <= 0x9fff) ||
        (ch >= 0xac00 && ch <= 0xd7a3) || (ch >= 0xf900 && ch <= 0xfaff) ||
        (ch >= 0xff01 && ch <= 0xff60) || (ch >= 0xffe0 && ch <= 0xffe6) ||
        (ch >= 0x20000 && ch <= 0x3fffd))
        return 2;
    return 0; // Combining marks, controls, emoji and ambiguous widths pause.
}

std::size_t Columns(std::u32string_view text) noexcept {
    std::size_t columns = 0;
    for (auto ch : text)
        columns += CharacterWidth(ch);
    return columns;
}

std::optional<std::u32string> DecodeInput(std::wstring_view text) {
    std::u32string result;
    result.reserve(text.size()); // The caller has already enforced the 8KiB upper bound.
    for (std::size_t i = 0; i < text.size(); ++i) {
        auto ch = static_cast<char32_t>(text[i]);
        if (ch >= 0xd800 && ch <= 0xdbff) {
            if (++i == text.size()) {
                Wipe(result);
                return {};
            }
            const auto low = static_cast<char32_t>(text[i]);
            if (low < 0xdc00 || low > 0xdfff) {
                Wipe(result);
                return {};
            }
            ch = 0x10000 + ((ch - 0xd800) << 10) + low - 0xdc00;
        } else if (ch >= 0xdc00 && ch <= 0xdfff) {
            Wipe(result);
            return {};
        }
        if (!CharacterWidth(ch)) {
            Wipe(result);
            return {};
        }
        result.push_back(ch);
    }
    return result;
}

std::wstring ToWide(std::u32string_view text) {
    std::wstring result;
    auto units = text.size();
    if constexpr (sizeof(wchar_t) == 2)
        for (auto ch : text)
            if (ch > 0xffff)
                ++units;
    result.reserve(units);
    for (auto ch : text) {
        if constexpr (sizeof(wchar_t) == 2) {
            if (ch > 0xffff) {
                ch -= 0x10000;
                result.push_back(static_cast<wchar_t>(0xd800 + (ch >> 10)));
                result.push_back(static_cast<wchar_t>(0xdc00 + (ch & 0x3ff)));
                continue;
            }
        }
        result.push_back(static_cast<wchar_t>(ch));
    }
    return result;
}

std::size_t Utf8Bytes(std::u32string_view text) noexcept;

std::string ToUtf8(std::u32string_view text) {
    std::string result;
    result.reserve(Utf8Bytes(text)); // Avoid plaintext growth buffers; preserve the SSO case.
    for (auto ch : text) {
        if (ch <= 0x7f) {
            result.push_back(static_cast<char>(ch));
        } else if (ch <= 0x7ff) {
            result.push_back(static_cast<char>(0xc0 | (ch >> 6)));
            result.push_back(static_cast<char>(0x80 | (ch & 0x3f)));
        } else if (ch <= 0xffff) {
            result.push_back(static_cast<char>(0xe0 | (ch >> 12)));
            result.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (ch & 0x3f)));
        } else {
            result.push_back(static_cast<char>(0xf0 | (ch >> 18)));
            result.push_back(static_cast<char>(0x80 | ((ch >> 12) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (ch & 0x3f)));
        }
    }
    return result;
}

std::size_t Utf8Bytes(std::u32string_view text) noexcept {
    std::size_t bytes = 0;
    for (auto ch : text)
        bytes += ch <= 0x7f ? 1 : ch <= 0x7ff ? 2 : ch <= 0xffff ? 3 : 4;
    return bytes;
}

bool Blank(const TerminalCell& cell) noexcept {
    return cell.width == 1 && (cell.codepoint == U' ' || cell.codepoint == 0);
}

bool Matches(const TerminalLine& line, std::u32string_view text) noexcept {
    if (line.wrapped || line.continuation)
        return false;
    std::size_t column = 0;
    for (auto ch : text) {
        const auto width = CharacterWidth(ch);
        if (!width || column + width > line.cells.size() || line.cells[column].codepoint != ch ||
            line.cells[column].width != width)
            return false;
        if (width == 2 && line.cells[column + 1].width != 0)
            return false;
        column += width;
    }
    return std::all_of(line.cells.begin() + column, line.cells.end(), Blank);
}

std::uint64_t LineFingerprint(const TerminalLine& line) noexcept {
    std::uint64_t value = 1469598103934665603ULL;
    for (const auto& cell : line.cells) {
        value = (value ^ static_cast<std::uint64_t>(cell.codepoint)) * 1099511628211ULL;
        value = (value ^ cell.width) * 1099511628211ULL;
    }
    return value;
}

std::optional<std::u32string> ReadLine(const TerminalLine& line) {
    if (line.wrapped || line.continuation)
        return {};
    std::u32string text;
    text.reserve(line.cells.size());
    for (std::size_t column = 0; column < line.cells.size();) {
        const auto& cell = line.cells[column];
        const auto ch = cell.codepoint == 0 && cell.width == 1 ? U' ' : cell.codepoint;
        const auto width = CharacterWidth(ch);
        if (!width || cell.width != width || column + width > line.cells.size() ||
            (width == 2 && line.cells[column + 1].width != 0)) {
            Wipe(text);
            return {};
        }
        text.push_back(ch);
        column += width;
    }
    return text;
}

bool Identity(std::u32string_view value) noexcept {
    const auto at = value.find(U'@');
    if (at == 0 || at == value.npos || at + 1 == value.size() ||
        value.find(U'@', at + 1) != value.npos)
        return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const auto ch = value[i];
        if (i != at && !((ch >= U'a' && ch <= U'z') || (ch >= U'A' && ch <= U'Z') ||
                         (ch >= U'0' && ch <= U'9') || ch == U'_' || ch == U'-' || ch == U'.'))
            return false;
    }
    return true;
}

bool ValidReportHost(std::string_view host) noexcept {
    return !host.empty() && host.size() <= 253 &&
           std::all_of(host.begin(), host.end(), [](unsigned char ch) {
               return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                      (ch >= '0' && ch <= '9') || ch == '.' || ch == '-' || ch == '_';
           });
}

bool MatchesReportHost(std::u32string_view identity, std::string_view host) noexcept {
    const auto at = identity.find(U'@');
    if (at == identity.npos)
        return false;
    auto expected = identity.substr(at + 1);
    if (expected.ends_with(U'.'))
        expected.remove_suffix(1);
    if (host.ends_with('.'))
        host.remove_suffix(1);
    if (expected.empty())
        return false;
    if (host.size() != expected.size()) {
        // 常见 PS1 的 \h 只显示短名，OSC7 的 HOSTNAME 却是 FQDN。仅允许短名对应
        // 完整首label；这仍是输出启发式，不做DNS，也不改写认证身份。
        if (expected.find(U'.') != expected.npos || host.size() <= expected.size() + 1 ||
            host[expected.size()] != '.')
            return false;
        const auto suffix = host.substr(expected.size() + 1);
        if (suffix.empty() || suffix.back() == '.')
            return false;
        for (std::size_t begin = 0; begin < suffix.size();) {
            const auto dot = suffix.find('.', begin);
            const auto label = suffix.substr(begin, dot == suffix.npos ? suffix.npos : dot - begin);
            if (label.empty() || label.front() == '-' || label.back() == '-' ||
                !std::all_of(label.begin(), label.end(), [](unsigned char ch) {
                    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                           (ch >= '0' && ch <= '9') || ch == '-';
                }))
                return false;
            if (dot == suffix.npos)
                break;
            begin = dot + 1;
        }
    }
    for (std::size_t i = 0; i < expected.size(); ++i) {
        auto left = expected[i];
        auto right = static_cast<unsigned char>(host[i]);
        if (left >= U'A' && left <= U'Z')
            left += U'a' - U'A';
        if (right >= 'A' && right <= 'Z')
            right += 'a' - 'A';
        if (left != right)
            return false;
    }
    return true;
}

struct Prompt {
    std::u32string identity;
    std::u32string text;
    std::u32string directory;
};

std::optional<Prompt> ParsePrompt(const TerminalLine& line) {
    auto decoded = ReadLine(line);
    if (!decoded || decoded->empty())
        return {};
    U32WipeGuard wipe{*decoded};
    const std::u32string_view text = *decoded;
    std::size_t identity_begin = 0;
    std::size_t identity_end{};
    std::size_t path_begin{};
    std::size_t end = text.npos;
    if (text.front() == U'[') {
        identity_begin = 1;
        identity_end = text.find(U' ', identity_begin);
        if (identity_end == text.npos)
            return {};
        path_begin = identity_end + 1;
        const auto close = text.find(U']', path_begin);
        if (close == text.npos || close == path_begin || close + 2 >= text.size() ||
            (text[close + 1] != U'$' && text[close + 1] != U'#') || text[close + 2] != U' ')
            return {};
        end = close + 3;
    } else {
        identity_end = text.find_first_of(U": ");
        if (identity_end == text.npos)
            return {};
        path_begin = identity_end + 1;
        const bool colon = text[identity_end] == U':';
        for (std::size_t i = path_begin + 1; i + 1 < text.size(); ++i) {
            if ((colon ? text[i] == U'$' || text[i] == U'#' : text[i] == U'%') &&
                text[i + 1] == U' ') {
                end = i + 2;
                break;
            }
        }
    }
    if (end == text.npos || !Identity(text.substr(identity_begin, identity_end - identity_begin)))
        return {};
    // Nested delimiters and prompt-shaped prefixes are intentionally unsupported.
    for (std::size_t i = path_begin; i < end - (text.front() == U'[' ? 3 : 2); ++i)
        if (text[i] == U'[' || text[i] == U']' || text[i] == U'@' || text[i] == U'\t')
            return {};
    const auto path_end = end - (text.front() == U'[' ? 3 : 2);
    return Prompt{std::u32string(text.substr(identity_begin, identity_end - identity_begin)),
                  std::u32string(text.substr(0, end)),
                  std::u32string(text.substr(path_begin, path_end - path_begin))};
}

bool IsSensitivePrompt(const TerminalLine& line) {
    // Called only when the row is NOT an ordinary recognized command prompt.
    // Inspect visible codepoints even when their display width is unsupported
    // for completion (for example a key filename in a passphrase prompt).
    std::u32string text;
    U32WipeGuard wipe{text};
    text.reserve(line.cells.size());
    for (const auto& cell : line.cells) {
        if (cell.width == 0)
            continue;
        auto ch = cell.codepoint == 0 ? U' ' : cell.codepoint;
        if (ch >= U'A' && ch <= U'Z')
            ch += U'a' - U'A';
        text.push_back(ch);
    }
    std::u32string_view trimmed = text;
    while (!trimmed.empty() && (trimmed.back() == U' ' || trimmed.back() == U'\u3000'))
        trimmed.remove_suffix(1);
    if (trimmed.empty() || (trimmed.back() != U':' && trimmed.back() != U'：'))
        return false;
    for (const auto keyword : {U"password",
                               U"passphrase",
                               U"verification code",
                               U"one-time",
                               U"otp",
                               U"密码",
                               U"口令",
                               U"验证码"})
        if (trimmed.find(keyword) != trimmed.npos)
            return true;
    const auto word = [](char32_t ch) {
        return (ch >= U'a' && ch <= U'z') || (ch >= U'0' && ch <= U'9') || ch == U'_';
    };
    for (auto at = trimmed.find(U"pin"); at != trimmed.npos; at = trimmed.find(U"pin", at + 1))
        if ((at == 0 || !word(trimmed[at - 1])) &&
            (at + 3 == trimmed.size() || !word(trimmed[at + 3])))
            return true;
    return false;
}

} // namespace

struct ClientCommandTracker::Impl {
    enum class State {
        Unknown,
        Editing,
        Submitted,
        Suspended
    };
    State state{State::Unknown};
    ClientCompletionReason suspended_reason{ClientCompletionReason::UnknownPrompt};
    std::uint64_t revision{};
    std::u32string identity;
    std::u32string prompt;
    std::u32string text;
    std::size_t row{};
    std::size_t cursor{}; // Unicode scalar index, never a UTF-16 code-unit offset.
    bool confirmed{};
    bool identity_changed{};
    bool wait_for_blank_transition{};
    bool boundary_seen{};
    bool submitted_echo{};
    std::uint64_t preceding_line{};
    std::deque<SubmittedClientCommand> records;
    WorkingDirectoryTracker directory;
    WorkingDirectorySnapshot submitted_directory;
    std::string pending_report_host, pending_report_directory;

    ~Impl() {
        Clear();
    }

    void SetConfirmed(bool value) noexcept {
        if (confirmed != value) {
            confirmed = value;
            ++revision;
        }
    }

    void Clear() noexcept {
        Wipe(identity);
        Wipe(prompt);
        Wipe(text);
        ClearRecords();
        directory.Reset();
        Wipe(submitted_directory.path);
        Wipe(pending_report_host);
        Wipe(pending_report_directory);
    }

    void ClearRecords() noexcept {
        for (auto& record : records)
            Wipe(record.command);
        records.clear();
    }

    void Suspend(ClientCompletionReason reason = ClientCompletionReason::Suspended) noexcept {
        if (state != State::Suspended) {
            wait_for_blank_transition = !prompt.empty();
            boundary_seen = false;
        }
        state = State::Suspended;
        suspended_reason = reason;
        SetConfirmed(false);
        Wipe(text);
        ClearRecords();
        cursor = 0;
        submitted_echo = false;
        Wipe(submitted_directory.path);
        if (reason == ClientCompletionReason::IdentityChanged ||
            reason == ClientCompletionReason::UnsupportedEditing ||
            reason == ClientCompletionReason::ResourceFailure) {
            directory.Invalidate();
            Wipe(pending_report_host);
            Wipe(pending_report_directory);
        }
        ++revision;
    }

    void EraseText(std::size_t first, std::size_t count) noexcept {
        if (!count)
            return;
        const auto previous_size = text.size();
        std::move(text.begin() + first + count, text.end(), text.begin() + first);
        // 缩短 string 不会擦除尾部容量，先覆盖已删除/移动后遗留的命令片段。
        volatile char32_t* tail = text.data() + previous_size - count;
        for (std::size_t i = 0; i < count; ++i)
            tail[i] = 0;
        text.resize(previous_size - count);
    }

    void Begin(Prompt candidate,
               std::size_t new_row,
               std::span<const TerminalLine> screen,
               std::optional<std::string_view> submitted_command = {}) {
        if (identity.empty())
            identity = std::move(candidate.identity);
        if (!pending_report_directory.empty()) {
            if (pending_report_host.empty() || MatchesReportHost(identity, pending_report_host))
                (void)directory.ObserveReportedDirectory(pending_report_directory);
            Wipe(pending_report_host);
            Wipe(pending_report_directory);
        }
        auto path = ToUtf8(candidate.directory);
        directory.ObservePrompt(path, submitted_command);
        Wipe(path);
        Wipe(candidate.directory);
        Wipe(prompt);
        prompt = std::move(candidate.text);
        Wipe(text);
        row = new_row;
        preceding_line = row ? LineFingerprint(screen[row - 1]) : 0;
        cursor = 0;
        state = State::Editing;
        confirmed = true;
        wait_for_blank_transition = false;
        boundary_seen = false;
        submitted_echo = false;
        ++revision;
    }

    std::u32string FullText() const {
        std::u32string full;
        full.reserve(prompt.size() + text.size());
        full += prompt;
        full += text;
        return full;
    }
};

ClientCommandTracker::ClientCommandTracker() : impl_(std::make_unique<Impl>()) {}
ClientCommandTracker::~ClientCommandTracker() = default;
ClientCommandTracker::ClientCommandTracker(ClientCommandTracker&&) noexcept = default;
ClientCommandTracker& ClientCommandTracker::operator=(ClientCommandTracker&&) noexcept = default;

void ClientCommandTracker::OnInput(ClientCommandInputKind kind, std::wstring_view input) {
    auto& current = *impl_;
    if (kind == ClientCommandInputKind::Unsupported) {
        current.Suspend(ClientCompletionReason::UnsupportedEditing);
        return;
    }
    ++current.revision;
    // This deliberately does not buffer keystrokes sent to running programs,
    // password/OTP prompts, continuation prompts, or an unknown shell state.
    if (current.state != Impl::State::Editing || current.identity_changed)
        return;
    if (kind == ClientCommandInputKind::Submit) {
        try {
            current.submitted_directory = current.directory.snapshot();
        } catch (...) {
            // 回车已经成功入队，目录快照分配失败不能让旧输入重新变得可补全。
            current.Suspend(ClientCompletionReason::ResourceFailure);
            throw;
        }
        current.directory.NotifySubmission();
        current.submitted_echo = current.confirmed;
        current.state = Impl::State::Submitted;
        current.boundary_seen = false;
        current.SetConfirmed(false);
        return;
    }
    current.SetConfirmed(false);
    switch (kind) {
    case ClientCommandInputKind::Text: {
        if (input.size() > kMaximumCommandBytes) {
            current.Suspend(ClientCompletionReason::InputTooLarge);
            return;
        }
        try {
            auto decoded = DecodeInput(input);
            if (!decoded) {
                current.Suspend(ClientCompletionReason::InvalidText);
                return;
            }
            U32WipeGuard wipe{*decoded};
            if (Utf8Bytes(*decoded) + Utf8Bytes(current.text) > kMaximumCommandBytes) {
                current.Suspend(ClientCompletionReason::InputTooLarge);
                return;
            }
            const auto required = current.text.size() + decoded->size();
            if (required > current.text.capacity()) {
                // std::string's implicit reallocation would free the old plaintext
                // prediction without wiping it. Build first, then erase and swap.
                std::u32string replacement;
                U32WipeGuard replacement_wipe{replacement};
                replacement.reserve((std::min)(kMaximumCommandBytes,
                                               (std::max)(required, current.text.capacity() * 2)));
                replacement.append(current.text, 0, current.cursor);
                replacement += *decoded;
                replacement.append(current.text, current.cursor, std::u32string::npos);
                Wipe(current.text);
                current.text.swap(replacement);
            } else {
                current.text.insert(current.cursor, *decoded);
            }
            current.cursor += decoded->size();
        } catch (...) {
            // OnInput describes bytes already accepted by the transport FIFO.
            // A failed prediction must never re-confirm the old, shorter line.
            current.Suspend(ClientCompletionReason::ResourceFailure);
            throw;
        }
        break;
    }
    case ClientCommandInputKind::Backspace:
        if (current.cursor)
            current.EraseText(--current.cursor, 1);
        break;
    case ClientCommandInputKind::Delete:
        if (current.cursor < current.text.size())
            current.EraseText(current.cursor, 1);
        break;
    case ClientCommandInputKind::Left:
        if (current.cursor)
            --current.cursor;
        break;
    case ClientCommandInputKind::Right:
        if (current.cursor < current.text.size())
            ++current.cursor;
        break;
    case ClientCommandInputKind::Home:
        current.cursor = 0;
        break;
    case ClientCommandInputKind::End:
        current.cursor = current.text.size();
        break;
    case ClientCommandInputKind::KillToStart:
        current.EraseText(0, current.cursor);
        current.cursor = 0;
        break;
    case ClientCommandInputKind::BackwardKillWord: {
        const auto end = current.cursor;
        // Readline 的 unix-word-rubout 按空白分词，不解析引号、斜杠或 Shell 参数。
        // 本观察器只预测普通空格分隔；不同 locale/keymap 的行为仍须通过实际回显核对。
        while (current.cursor && current.text[current.cursor - 1] == U' ')
            --current.cursor;
        while (current.cursor && current.text[current.cursor - 1] != U' ')
            --current.cursor;
        current.EraseText(current.cursor, end - current.cursor);
        break;
    }
    default:
        current.Suspend(ClientCompletionReason::UnsupportedEditing);
        break;
    }
}

void ClientCommandTracker::Observe(std::span<const TerminalLine> screen,
                                   CursorPosition cursor,
                                   bool alternate_screen,
                                   bool mouse_tracking) try {
    auto& current = *impl_;
    if (alternate_screen || mouse_tracking || cursor.row >= screen.size() ||
        cursor.column >= screen[cursor.row].cells.size()) {
        current.Suspend(alternate_screen ? ClientCompletionReason::AlternateScreen
                        : mouse_tracking ? ClientCompletionReason::MouseTracking
                                         : ClientCompletionReason::OutputChanged);
        current.boundary_seen = true;
        return;
    }
    const auto& line = screen[cursor.row];
    if (line.wrapped || line.continuation) {
        current.Suspend(ClientCompletionReason::WrappedLine);
        current.boundary_seen = true;
        return;
    }
    auto prompt = ParsePrompt(line);
    if (!prompt && IsSensitivePrompt(line)) {
        current.Suspend(ClientCompletionReason::SensitivePrompt);
        current.boundary_seen = true;
        return;
    }
    if (prompt && !current.identity.empty() && prompt->identity != current.identity) {
        current.Suspend(ClientCompletionReason::IdentityChanged);
        current.identity_changed = true;
        return;
    }
    const bool blank_prompt = prompt && cursor.visible && cursor.column == Columns(prompt->text) &&
                              Matches(line, prompt->text);

    if (current.identity_changed) {
        // 只在原用户/主机的空提示符重新出现时恢复；设置/编码变化不能接纳新身份。
        if (blank_prompt && prompt->identity == current.identity) {
            current.identity_changed = false;
            current.Begin(std::move(*prompt), cursor.row, screen);
        }
        return;
    }

    if (current.state == Impl::State::Submitted) {
        if (auto visible = ReadLine(line)) {
            const bool continuation =
                visible->starts_with(U"> ") || visible->starts_with(U"quote> ") ||
                visible->starts_with(U"dquote> ") || visible->starts_with(U"heredoc> ");
            Wipe(*visible);
            if (continuation) {
                current.Suspend(ClientCompletionReason::UnsupportedEditing);
                current.boundary_seen = true;
                return;
            }
        }
        auto full = current.FullText();
        // A bottom-row LF shifts the submitted physical line up by one. Do not
        // search arbitrary scrollback for an older identical command as evidence.
        if ((current.row < screen.size() && Matches(screen[current.row], full)) ||
            (current.row && current.row + 1 == screen.size() &&
             LineFingerprint(screen[current.row - 1]) != current.preceding_line &&
             Matches(screen[current.row - 1], full)))
            current.submitted_echo = true;
        Wipe(full);
        if (!blank_prompt || cursor.row != current.row || prompt->text != current.prompt ||
            (current.submitted_echo && !current.text.empty()))
            current.boundary_seen = true;
        if (blank_prompt && current.boundary_seen) {
            if (current.submitted_echo && !current.text.empty()) {
                constexpr std::size_t kMaximumPendingRecords = 8;
                if (current.records.size() == kMaximumPendingRecords) {
                    Wipe(current.records.front().command);
                    current.records.pop_front();
                }
                current.records.push_back(
                    SubmittedClientCommand{ToUtf8(current.text), current.submitted_directory});
                current.Begin(
                    std::move(*prompt), cursor.row, screen, current.records.back().command);
            } else {
                if (!current.text.empty())
                    current.directory.Invalidate();
                current.Begin(std::move(*prompt), cursor.row, screen);
            }
            Wipe(current.submitted_directory.path);
        }
        return;
    }
    if (current.state == Impl::State::Unknown || current.state == Impl::State::Suspended) {
        if (!blank_prompt) {
            current.boundary_seen = true;
            return;
        }
        // A fragmented CR/erase/redraw of the SAME input row is not a new shell
        // prompt. At the bottom, a real LF can keep the cursor row unchanged;
        // require its changed predecessor instead of accepting a mere repaint.
        if (current.wait_for_blank_transition && current.row == cursor.row &&
            current.prompt == prompt->text &&
            (current.row == 0 ||
             LineFingerprint(screen[current.row - 1]) == current.preceding_line))
            return;
        current.Begin(std::move(*prompt), cursor.row, screen);
        return;
    }
    if (cursor.row != current.row) {
        current.Suspend(ClientCompletionReason::OutputChanged);
        current.boundary_seen = true;
        if (blank_prompt)
            current.Begin(std::move(*prompt), cursor.row, screen);
        return;
    }
    auto full = current.FullText();
    current.preceding_line = current.row ? LineFingerprint(screen[current.row - 1]) : 0;
    const auto expected_column =
        Columns(current.prompt) +
        Columns(std::u32string_view(current.text).substr(0, current.cursor));
    current.SetConfirmed(cursor.visible && cursor.column == expected_column && Matches(line, full));
    Wipe(full);
} catch (...) {
    // An unvalidated new screen must not leave an old prediction queryable.
    impl_->Suspend(ClientCompletionReason::ResourceFailure);
    throw;
}

bool ClientCommandTracker::queryable() const noexcept {
    const auto& current = *impl_;
    return current.state == Impl::State::Editing && current.confirmed &&
           !current.identity_changed && !current.text.empty() &&
           current.cursor == current.text.size();
}

std::optional<std::wstring> ClientCommandTracker::QueryPrefix() const {
    if (!queryable())
        return {};
    return ToWide(impl_->text);
}

std::uint64_t ClientCommandTracker::revision() const noexcept {
    return impl_->revision;
}

ClientCompletionReason ClientCommandTracker::reason() const noexcept {
    const auto& current = *impl_;
    if (current.identity_changed)
        return ClientCompletionReason::IdentityChanged;
    switch (current.state) {
    case Impl::State::Unknown:
        return ClientCompletionReason::UnknownPrompt;
    case Impl::State::Submitted:
        return ClientCompletionReason::Submitted;
    case Impl::State::Suspended:
        return current.suspended_reason;
    case Impl::State::Editing:
        if (!current.confirmed)
            return ClientCompletionReason::WaitingForEcho;
        if (current.text.empty())
            return ClientCompletionReason::EmptyLine;
        if (current.cursor != current.text.size())
            return ClientCompletionReason::CursorNotAtEnd;
        return ClientCompletionReason::Ready;
    }
    return ClientCompletionReason::Suspended;
}

std::string_view ClientCompletionReasonName(ClientCompletionReason reason) noexcept {
    switch (reason) {
    case ClientCompletionReason::Ready:
        return "ready";
    case ClientCompletionReason::EmptyLine:
        return "empty-line";
    case ClientCompletionReason::WaitingForEcho:
        return "waiting-for-echo";
    case ClientCompletionReason::CursorNotAtEnd:
        return "cursor-not-at-end";
    case ClientCompletionReason::UnknownPrompt:
        return "unknown-prompt";
    case ClientCompletionReason::AlternateScreen:
        return "alternate-screen";
    case ClientCompletionReason::MouseTracking:
        return "mouse-tracking";
    case ClientCompletionReason::WrappedLine:
        return "wrapped-line";
    case ClientCompletionReason::SensitivePrompt:
        return "sensitive-prompt";
    case ClientCompletionReason::UnsupportedEditing:
        return "unsupported-editing";
    case ClientCompletionReason::IdentityChanged:
        return "identity-changed";
    case ClientCompletionReason::InputTooLarge:
        return "input-too-large";
    case ClientCompletionReason::InvalidText:
        return "invalid-text";
    case ClientCompletionReason::Submitted:
        return "submitted";
    case ClientCompletionReason::OutputChanged:
        return "output-changed";
    case ClientCompletionReason::ResourceFailure:
        return "resource-failure";
    case ClientCompletionReason::Suspended:
        return "suspended";
    case ClientCompletionReason::InputRejected:
        return "input-rejected";
    case ClientCompletionReason::InternalOutput:
        return "internal-output";
    case ClientCompletionReason::IncompleteOutput:
        return "incomplete-output";
    }
    return "unknown";
}

std::optional<std::string> ClientCommandTracker::TakeSubmittedLine() {
    auto submitted = TakeSubmittedCommand();
    if (!submitted)
        return {};
    return submitted->command;
}

std::optional<SubmittedClientCommand> ClientCommandTracker::TakeSubmittedCommand() {
    if (impl_->records.empty())
        return {};
    // Moving an SSO string leaves plaintext in its zero-length deque slot.
    // Copy first (with the strong exception guarantee), then wipe the source.
    auto result = impl_->records.front();
    Wipe(impl_->records.front().command);
    Wipe(impl_->records.front().directory.path);
    impl_->records.pop_front();
    return result;
}

const WorkingDirectorySnapshot& ClientCommandTracker::working_directory() const noexcept {
    return impl_->directory.snapshot();
}

void ClientCommandTracker::SetVerifiedHomeDirectory(std::string_view home) {
    if (!impl_->identity_changed)
        impl_->directory.SetVerifiedHomeDirectory(home);
}

bool ClientCommandTracker::ObserveWorkingDirectoryReport(std::string_view host,
                                                         std::string_view path) {
    auto& current = *impl_;
    if (current.identity_changed || (!host.empty() && !ValidReportHost(host)) ||
        !IsValidReportedWorkingDirectory(path))
        return false;
    // 无hostname的OSC633/1337只能依附已确认身份；输出中途收到时等下一次空prompt，
    // 不能利用报告建立新身份、恢复sudo后的home资格或解除身份切换锁。
    if (host.empty()) {
        if (current.identity.empty())
            return false;
        if (current.state == Impl::State::Editing &&
            (!current.confirmed || !current.text.empty())) {
            // 输入期的上报描述提交前的目录，不得在命令结束后重放，否则迟到的
            // “/work”会覆盖随后cd sub推演出的“/work/sub”。矛盾时只撤销旧目录，
            // 保留普通输入/回显跟踪；等待执行后的报告或新prompt重新建立目录。
            auto normalized = path;
            while (normalized.size() > 1 && normalized.back() == '/')
                normalized.remove_suffix(1);
            if (current.directory.snapshot().path != normalized)
                current.directory.Invalidate();
            Wipe(current.pending_report_host);
            Wipe(current.pending_report_directory);
            ++current.revision;
            return true;
        }
        if (current.state != Impl::State::Editing || !current.confirmed || !current.text.empty()) {
            std::string next(path);
            Wipe(current.pending_report_host);
            Wipe(current.pending_report_directory);
            current.pending_report_directory.swap(next);
            ++current.revision;
            return true;
        }
    }
    if (current.identity.empty()) {
        std::string new_host(host), new_directory(path);
        Wipe(current.pending_report_host);
        Wipe(current.pending_report_directory);
        current.pending_report_host.swap(new_host);
        current.pending_report_directory.swap(new_directory);
        ++current.revision;
        return true;
    }
    if ((!host.empty() && !MatchesReportHost(current.identity, host)) ||
        !current.directory.ObserveReportedDirectory(path))
        return false;
    // 新的即时报告已经生效，不能让更早暂存的报告在下一prompt反向覆盖它。
    Wipe(current.pending_report_host);
    Wipe(current.pending_report_directory);
    ++current.revision;
    return true;
}

void ClientCommandTracker::InvalidateWorkingDirectory() noexcept {
    impl_->directory.ClearDirectoryContext();
    Wipe(impl_->submitted_directory.path);
    Wipe(impl_->pending_report_host);
    Wipe(impl_->pending_report_directory);
}

void ClientCommandTracker::Suspend(ClientCompletionReason reason) noexcept {
    impl_->Suspend(reason);
}

void ClientCommandTracker::Reset() noexcept {
    impl_->Clear();
    impl_->state = Impl::State::Unknown;
    impl_->suspended_reason = ClientCompletionReason::UnknownPrompt;
    impl_->cursor = 0;
    impl_->row = 0;
    impl_->confirmed = false;
    impl_->identity_changed = false;
    impl_->wait_for_blank_transition = false;
    impl_->boundary_seen = false;
    impl_->submitted_echo = false;
    ++impl_->revision;
}

} // namespace SLink::terminal
