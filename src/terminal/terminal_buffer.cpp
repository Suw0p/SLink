// 有界终端状态模型及备用 ANSI/CSI/OSC 解析器实现，包含备用屏幕、鼠标模式、
// Bracketed Paste、宽字符和双重回滚上限管理。
#include "terminal/terminal_buffer.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <utility>

namespace SLink::terminal {

struct TerminalCells::Packed {
    struct StyleRun {
        std::uint32_t end{};
        CellAttributes attributes;
    };
    std::vector<char32_t> text;
    // 空数组表示全部为单列；否则每格两位，保留中文续格的width=0。
    std::vector<std::uint8_t> widths;
    // 空数组表示全部为默认属性；段的end是互斥结束下标。
    std::vector<StyleRun> styles;

    std::size_t bytes() const noexcept {
        return sizeof(Packed) + text.capacity() * sizeof(char32_t) + widths.capacity() +
               styles.capacity() * sizeof(StyleRun);
    }
};

TerminalCells::TerminalCells() = default;
TerminalCells::~TerminalCells() = default;
TerminalCells::TerminalCells(TerminalCells&&) noexcept = default;
TerminalCells& TerminalCells::operator=(TerminalCells&&) noexcept = default;
TerminalCells::TerminalCells(const TerminalCells& other)
    : dense_(other.dense_),
      packed_(other.packed_ ? std::make_unique<Packed>(*other.packed_) : nullptr) {}
TerminalCells& TerminalCells::operator=(const TerminalCells& other) {
    if (this != &other) {
        TerminalCells copy(other);
        *this = std::move(copy);
    }
    return *this;
}

std::size_t TerminalCells::size() const noexcept {
    return packed_ ? packed_->text.size() : dense_.size();
}
std::size_t TerminalCells::capacity() const noexcept {
    return packed_ ? packed_->text.capacity() : dense_.capacity();
}
std::size_t TerminalCells::storage_bytes() const noexcept {
    return packed_ ? packed_->bytes() : dense_.capacity() * sizeof(TerminalCell);
}
TerminalCell TerminalCells::operator[](const std::size_t index) const noexcept {
    if (!packed_)
        return dense_[index];
    TerminalCell cell;
    cell.codepoint = packed_->text[index];
    if (!packed_->widths.empty())
        cell.width = (packed_->widths[index / 4] >> ((index % 4) * 2)) & 3;
    if (!packed_->styles.empty()) {
        const auto found = std::upper_bound(packed_->styles.begin(),
                                            packed_->styles.end(),
                                            index,
                                            [](std::size_t column, const Packed::StyleRun& run) {
                                                return column < run.end;
                                            });
        cell.attributes = found->attributes;
    }
    return cell;
}
void TerminalCells::EnsureDense() {
    if (!packed_)
        return;
    std::vector<TerminalCell> expanded;
    expanded.reserve(size());
    const auto& self = std::as_const(*this);
    for (std::size_t index = 0; index < size(); ++index)
        expanded.push_back(self[index]);
    dense_.swap(expanded);
    packed_.reset();
}
TerminalCell& TerminalCells::operator[](const std::size_t index) {
    EnsureDense();
    return dense_[index];
}
void TerminalCells::reserve(const std::size_t size) {
    EnsureDense();
    dense_.reserve(size);
}
void TerminalCells::resize(const std::size_t size) {
    EnsureDense();
    dense_.resize(size);
}
void TerminalCells::push_back(TerminalCell value) {
    EnsureDense();
    dense_.push_back(value);
}
void TerminalCells::pop_back() {
    EnsureDense();
    dense_.pop_back();
}
void TerminalCells::clear() noexcept {
    packed_.reset();
    dense_.clear();
}
void TerminalCells::swap(std::vector<TerminalCell>& other) {
    EnsureDense();
    dense_.swap(other);
}
std::vector<TerminalCell>::iterator TerminalCells::begin() {
    EnsureDense();
    return dense_.begin();
}
std::vector<TerminalCell>::iterator TerminalCells::end() {
    EnsureDense();
    return dense_.end();
}
bool operator==(const TerminalCells& left, const TerminalCells& right) noexcept {
    return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin());
}

void TerminalCells::CompactForHistory() noexcept {
    if (packed_)
        return;
    if (dense_.empty()) {
        std::vector<TerminalCell>{}.swap(dense_);
        return;
    }
    if (dense_.size() > UINT32_MAX)
        return;
    try {
        std::size_t runs = 1;
        bool widths = false, styled = false;
        for (std::size_t index = 0; index < dense_.size(); ++index) {
            const auto& cell = dense_[index];
            if (cell.width > 3)
                return; // 对扩展/未知宽度不作有损编码。
            widths |= cell.width != 1;
            styled |= cell.attributes != CellAttributes{};
            if (index && cell.attributes != dense_[index - 1].attributes)
                ++runs;
        }
        const auto expected = sizeof(Packed) + dense_.size() * sizeof(char32_t) +
                              (widths ? (dense_.size() + 3) / 4 : 0) +
                              (styled ? runs * sizeof(Packed::StyleRun) : 0);
        const auto dense_bytes = dense_.size() * sizeof(TerminalCell);
        if (expected < dense_bytes) {
            auto packed = std::make_unique<Packed>();
            packed->text.reserve(dense_.size());
            if (widths)
                packed->widths.resize((dense_.size() + 3) / 4);
            if (styled)
                packed->styles.reserve(runs);
            for (std::size_t index = 0; index < dense_.size(); ++index) {
                const auto& cell = dense_[index];
                packed->text.push_back(cell.codepoint);
                if (widths)
                    packed->widths[index / 4] |= cell.width << ((index % 4) * 2);
                if (styled &&
                    (index + 1 == dense_.size() || cell.attributes != dense_[index + 1].attributes))
                    packed->styles.push_back(
                        {static_cast<std::uint32_t>(index + 1), cell.attributes});
            }
            // 按实际capacity复查，不假设标准库一定精确分配reserve请求。
            if (packed->bytes() < dense_bytes) {
                packed_ = std::move(packed);
                std::vector<TerminalCell>{}.swap(dense_);
                return;
            }
        }
        if (dense_.size() < dense_.capacity()) {
            std::vector<TerminalCell> compact(dense_.begin(), dense_.end());
            dense_.swap(compact);
        }
    } catch (...) {
        // 只失去本次压缩机会，不能因内存优化失败丢掉已有历史/让C回调异常退出。
    }
}

namespace {

constexpr std::size_t kMaximumControlSequenceBytes = 64 * 1024;

bool SafeCwdUtf8(std::string_view text) noexcept {
    for (std::size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        std::uint32_t scalar = first;
        std::size_t tails = 0;
        if (first >= 0xc2 && first <= 0xdf) {
            scalar &= 0x1f;
            tails = 1;
        } else if (first >= 0xe0 && first <= 0xef) {
            scalar &= 0x0f;
            tails = 2;
        } else if (first >= 0xf0 && first <= 0xf4) {
            scalar &= 0x07;
            tails = 3;
        } else if (first >= 0x80)
            return false;
        const auto count = tails;
        if (tails > text.size() - i)
            return false;
        while (tails--) {
            const auto tail = static_cast<unsigned char>(text[i++]);
            if ((tail & 0xc0) != 0x80)
                return false;
            scalar = (scalar << 6) | (tail & 0x3f);
        }
        if ((count == 1 && scalar < 0x80) || (count == 2 && scalar < 0x800) ||
            (count == 3 && scalar < 0x10000) || scalar > 0x10ffff ||
            (scalar >= 0xd800 && scalar <= 0xdfff) || scalar < 0x20 ||
            (scalar >= 0x7f && scalar <= 0x9f) || scalar == 0x2028 || scalar == 0x2029 ||
            scalar == 0x061c || scalar == 0x200e || scalar == 0x200f ||
            (scalar >= 0x202a && scalar <= 0x202e) || (scalar >= 0x2066 && scalar <= 0x2069))
            return false;
    }
    return true;
}

bool ParseWorkingDirectoryReport(std::string_view url, TerminalEvent& event) {
    // iTerm2 OSC 7 使用 file://hostname/path；仅接收声明，从不打开本地 URL。
    // UTF-8 百分号编码依据 RFC 8089 §4；拒绝 userinfo、port、query、fragment
    // 以及没有可与现有 prompt 身份核对的 hostname 的变体。
    constexpr std::string_view scheme = "file://";
    if (url.size() <= scheme.size())
        return false;
    for (std::size_t i = 0; i < scheme.size(); ++i) {
        auto ch = url[i];
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
        if (ch != scheme[i])
            return false;
    }
    url.remove_prefix(scheme.size());
    const auto slash = url.find('/');
    if (!slash || slash == url.npos || slash > 253)
        return false;
    const auto host = url.substr(0, slash);
    if (!std::all_of(host.begin(), host.end(), [](unsigned char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                   (ch >= '0' && ch <= '9') || ch == '.' || ch == '-' || ch == '_';
        }))
        return false;
    const auto encoded = url.substr(slash);
    if (encoded.find_first_of("?#\\ \t\r\n") != encoded.npos)
        return false;
    std::string path;
    path.reserve((std::min)(encoded.size(), std::size_t{32768}));
    const auto hex = [](unsigned char ch) {
        return ch >= '0' && ch <= '9'   ? ch - '0'
               : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
               : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10
                                        : -1;
    };
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        auto ch = static_cast<unsigned char>(encoded[i]);
        if (ch == '%') {
            if (i + 2 >= encoded.size())
                return false;
            const auto high = hex(static_cast<unsigned char>(encoded[i + 1]));
            const auto low = hex(static_cast<unsigned char>(encoded[i + 2]));
            if (high < 0 || low < 0)
                return false;
            ch = static_cast<unsigned char>((high << 4) | low);
            i += 2;
            if (ch == '/')
                return false; // 不猜被编码的路径分隔符。
        }
        if (path.size() == 32768)
            return false;
        path.push_back(static_cast<char>(ch));
    }
    if (path.empty() || path.front() != '/' || path.starts_with("//") || !SafeCwdUtf8(path))
        return false;
    event.type = TerminalEventType::WorkingDirectoryReport;
    event.reported_host.assign(host);
    event.reported_directory = std::move(path);
    return true;
}

// 兼容远端已启用的VS Code/iTerm2目录声明，不发送或安装shell integration脚本。
// https://code.visualstudio.com/docs/terminal/shell-integration
bool ParsePropertyDirectoryReport(std::string_view value, TerminalEvent& event) {
    constexpr std::string_view vscode = "633;P;Cwd=";
    constexpr std::string_view iterm = "1337;CurrentDir=";
    const bool escaped = value.starts_with(vscode);
    if (!escaped && !value.starts_with(iterm))
        return false;
    value.remove_prefix(escaped ? vscode.size() : iterm.size());
    if (escaped)
        value = value.substr(0, value.find(';')); // 可选nonce不是本客户端签发的，不能当认证。
    if (value.empty() || value.size() > 32768)
        return false;
    std::string path;
    const auto hex = [](char c) {
        return c >= '0' && c <= '9'   ? c - '0'
               : c >= 'a' && c <= 'f' ? c - 'a' + 10
               : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                      : -1;
    };
    for (std::size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (escaped && c == '\\') {
            if (++i == value.size())
                return false;
            if (value[i] == '\\')
                c = '\\';
            else if (value[i] == 'x' && i + 2 < value.size() && hex(value[i + 1]) >= 0 &&
                     hex(value[i + 2]) >= 0) {
                c = static_cast<char>(hex(value[i + 1]) * 16 + hex(value[i + 2]));
                i += 2;
            } else
                return false;
        }
        path.push_back(c);
    }
    if (path.empty() || path.front() != '/' || path.starts_with("//") || !SafeCwdUtf8(path))
        return false;
    event.type = TerminalEventType::WorkingDirectoryReport;
    event.reported_directory = std::move(path);
    return true;
}

std::size_t CodepointWidth(char32_t codepoint) noexcept {
    if (codepoint == 0) {
        return 0;
    }
    // Compact wcwidth approximation covering the common East Asian and emoji
    // ranges. Rendering can refine grapheme shaping without changing the model.
    if ((codepoint >= 0x1100 && codepoint <= 0x115F) ||
        (codepoint >= 0x2329 && codepoint <= 0x232A) ||
        (codepoint >= 0x2E80 && codepoint <= 0xA4CF) ||
        (codepoint >= 0xAC00 && codepoint <= 0xD7A3) ||
        (codepoint >= 0xF900 && codepoint <= 0xFAFF) ||
        (codepoint >= 0xFE10 && codepoint <= 0xFE6F) ||
        (codepoint >= 0xFF00 && codepoint <= 0xFF60) ||
        (codepoint >= 0x1F300 && codepoint <= 0x1FAFF) ||
        (codepoint >= 0x20000 && codepoint <= 0x3FFFD)) {
        return 2;
    }
    return 1;
}

std::vector<int> ParseParameters(std::string_view input) {
    std::vector<int> values;
    std::size_t begin = 0;
    for (;;) {
        const std::size_t end = input.find(';', begin);
        const std::string_view token =
            input.substr(begin, end == std::string_view::npos ? input.size() - begin : end - begin);
        int value = 0;
        if (!token.empty()) {
            const auto result = std::from_chars(token.data(), token.data() + token.size(), value);
            if (result.ec != std::errc{} || result.ptr != token.data() + token.size()) {
                value = 0;
            }
        }
        values.push_back(value);
        if (end == std::string_view::npos) {
            break;
        }
        begin = end + 1;
    }
    return values;
}

} // namespace

TerminalColor TerminalColor::Indexed(std::uint8_t value) noexcept {
    TerminalColor color;
    color.kind = Kind::Indexed;
    color.index = value;
    return color;
}

TerminalColor TerminalColor::Rgb(std::uint8_t red_value,
                                 std::uint8_t green_value,
                                 std::uint8_t blue_value) noexcept {
    TerminalColor color;
    color.kind = Kind::Rgb;
    color.red = red_value;
    color.green = green_value;
    color.blue = blue_value;
    return color;
}

struct TerminalBuffer::Impl {
    enum class ParseState {
        Ground,
        Escape,
        EscapeIntermediate,
        Csi,
        Osc,
        OscEscape,
        String,
        StringEscape,
        DiscardCsi,
        DiscardOsc,
        DiscardOscEscape,
    };

    std::size_t row_count;
    std::size_t column_count;
    std::vector<TerminalLine> main_screen;
    std::vector<TerminalLine> alternate_screen;
    CursorPosition main_cursor;
    CursorPosition alternate_cursor;
    CursorPosition saved_cursor;
    std::deque<TerminalLine> history;
    std::size_t history_bytes{};
    std::size_t history_records{};
    std::size_t history_byte_limit{TerminalBuffer::kMaximumScrollbackBytes};
    std::uint64_t history_head_revision{};
    CellAttributes attributes;
    ParseState parse_state{ParseState::Ground};
    std::string control;
    std::uint32_t utf8_value{};
    std::uint32_t utf8_minimum{};
    std::uint8_t utf8_remaining{};
    bool alternate{};
    bool bracketed_paste{};
    bool application_cursor_keys{};
    MouseMode mouse{MouseMode::None};
    bool sgr_mouse{};
    bool wrap_pending{};
    bool state_tracking_only{};
    TerminalEventCallback event_callback;

    explicit Impl(std::size_t rows, std::size_t columns)
        : row_count(std::max<std::size_t>(1, rows)),
          column_count(std::max<std::size_t>(1, columns)),
          main_screen(MakeScreen(row_count, column_count)),
          alternate_screen(MakeScreen(row_count, column_count)) {}

    static TerminalLine BlankLine(std::size_t columns) {
        TerminalLine line;
        line.cells.resize(columns);
        return line;
    }

    static std::vector<TerminalLine> MakeScreen(std::size_t rows, std::size_t columns) {
        std::vector<TerminalLine> result;
        result.reserve(rows);
        for (std::size_t row = 0; row < rows; ++row) {
            result.push_back(BlankLine(columns));
        }
        return result;
    }

    std::vector<TerminalLine>& ActiveScreen() noexcept {
        return alternate ? alternate_screen : main_screen;
    }

    const std::vector<TerminalLine>& ActiveScreen() const noexcept {
        return alternate ? alternate_screen : main_screen;
    }

    CursorPosition& ActiveCursor() noexcept {
        return alternate ? alternate_cursor : main_cursor;
    }

    const CursorPosition& ActiveCursor() const noexcept {
        return alternate ? alternate_cursor : main_cursor;
    }

    static std::size_t LineBytes(const TerminalLine& line) noexcept {
        return sizeof(TerminalLine) + line.cells.storage_bytes();
    }

    void TrimHistory() {
        while (!history.empty() && (history_records > TerminalBuffer::kMaximumScrollbackLines ||
                                    history_bytes > history_byte_limit)) {
            history_bytes -= LineBytes(history.front());
            if (history.size() == 1 || !history[1].continuation)
                --history_records;
            history.pop_front();
            ++history_head_revision;
        }
    }

    void AccountHistoryPopBack() {
        history_bytes -= LineBytes(history.back());
        if (history.size() == 1 || !history.back().continuation)
            --history_records;
    }

    void PushHistory(TerminalLine line) {
        if (alternate) {
            return;
        }
        const TerminalCell blank{};
        while (!line.cells.empty() && line.cells.back() == blank) {
            line.cells.pop_back();
        }
        line.cells.CompactForHistory();
        const bool new_record = history.empty() || !line.continuation;
        const auto bytes = LineBytes(line);
        history.push_back(std::move(line));
        history_bytes += bytes;
        history_records += new_record;
        TrimHistory();
    }

    void LineFeed() {
        wrap_pending = false;
        CursorPosition& cursor = ActiveCursor();
        auto& screen = ActiveScreen();
        if (cursor.row + 1 < row_count) {
            ++cursor.row;
            return;
        }
        TerminalLine top = std::move(screen.front());
        screen.erase(screen.begin());
        PushHistory(std::move(top));
        screen.push_back(BlankLine(column_count));
        cursor.row = row_count - 1;
    }

    void PutCodepoint(char32_t codepoint) {
        if (state_tracking_only) {
            return;
        }
        if (codepoint < 0x20 || codepoint == 0x7F) {
            return;
        }
        CursorPosition& cursor = ActiveCursor();
        auto& screen = ActiveScreen();
        if (wrap_pending) {
            screen[cursor.row].wrapped = true;
            cursor.column = 0;
            LineFeed();
            screen[cursor.row].continuation = true;
        }
        const std::size_t width = std::min(CodepointWidth(codepoint), column_count);
        if (width == 2 && cursor.column + 1 >= column_count) {
            screen[cursor.row].wrapped = true;
            cursor.column = 0;
            LineFeed();
            screen[cursor.row].continuation = true;
        }
        TerminalCell& first = screen[cursor.row].cells[cursor.column];
        first.codepoint = codepoint;
        first.attributes = attributes;
        first.width = static_cast<std::uint8_t>(width);
        if (width == 2) {
            TerminalCell& continuation = screen[cursor.row].cells[cursor.column + 1];
            continuation.codepoint = 0;
            continuation.attributes = attributes;
            continuation.width = 0;
        }
        cursor.column += std::max<std::size_t>(1, width);
        if (cursor.column >= column_count) {
            cursor.column = column_count - 1;
            wrap_pending = true;
        }
    }

    void ProcessUtf8Byte(unsigned char byte) {
        if (utf8_remaining != 0) {
            if ((byte & 0xC0) == 0x80) {
                utf8_value = (utf8_value << 6) | (byte & 0x3F);
                if (--utf8_remaining == 0) {
                    const char32_t value = static_cast<char32_t>(utf8_value);
                    const bool valid = utf8_value >= utf8_minimum && utf8_value <= 0x10FFFF &&
                                       !(utf8_value >= 0xD800 && utf8_value <= 0xDFFF);
                    PutCodepoint(valid ? value : U'\uFFFD');
                    utf8_value = 0;
                    utf8_minimum = 0;
                }
                return;
            }
            utf8_remaining = 0;
            utf8_value = 0;
            utf8_minimum = 0;
            PutCodepoint(U'\uFFFD');
            // A new lead byte starts the next character, rather than becoming
            // a Latin-1 codepoint. Recursion is bounded to one retry (remaining=0).
            ProcessUtf8Byte(byte);
            return;
        }
        if (byte < 0x80) {
            ProcessGroundByte(byte);
        } else if (byte >= 0xC2 && byte <= 0xDF) {
            utf8_value = byte & 0x1F;
            utf8_minimum = 0x80;
            utf8_remaining = 1;
        } else if (byte >= 0xE0 && byte <= 0xEF) {
            utf8_value = byte & 0x0F;
            utf8_minimum = 0x800;
            utf8_remaining = 2;
        } else if (byte >= 0xF0 && byte <= 0xF4) {
            utf8_value = byte & 0x07;
            utf8_minimum = 0x10000;
            utf8_remaining = 3;
        } else {
            PutCodepoint(U'\uFFFD');
        }
    }

    void ProcessGroundByte(unsigned char byte) {
        if (state_tracking_only && byte != 0x1B) {
            return;
        }
        switch (byte) {
        case 0x1B:
            parse_state = ParseState::Escape;
            control.clear();
            break;
        case '\r':
            ActiveCursor().column = 0;
            wrap_pending = false;
            break;
        case '\n':
            LineFeed();
            break;
        case '\b':
            if (ActiveCursor().column > 0) {
                --ActiveCursor().column;
            }
            wrap_pending = false;
            break;
        case '\t': {
            const std::size_t next =
                std::min(column_count - 1, (ActiveCursor().column / 8 + 1) * 8);
            ActiveCursor().column = next;
            wrap_pending = false;
            break;
        }
        default:
            PutCodepoint(static_cast<char32_t>(byte));
            break;
        }
    }

    void ProcessEscapeByte(unsigned char byte) {
        parse_state = ParseState::Ground;
        switch (byte) {
        case '[':
            control.clear();
            parse_state = ParseState::Csi;
            break;
        case ']':
            control.clear();
            parse_state = ParseState::Osc;
            break;
        case 'P': // DCS
        case 'X': // SOS
        case '^': // PM
        case '_': // APC
            // Unsupported string controls stay pending until ST or cancellation.
            // Their body is never buffered, interpreted as nested controls or drawn.
            control.clear();
            parse_state = ParseState::String;
            break;
        case 0x1B:
            parse_state = ParseState::Escape;
            break;
        case '7':
            saved_cursor = ActiveCursor();
            break;
        case '8':
            ActiveCursor() = saved_cursor;
            ClampCursor();
            break;
        case 'c':
            Reset();
            break;
        default:
            // Every ECMA-48 intermediate (not just G0-G3 designation) keeps
            // ESC pending until its final byte. Never draw that final as text.
            if (byte >= 0x20 && byte <= 0x2F)
                parse_state = ParseState::EscapeIntermediate;
            break;
        }
    }

    void ProcessEscapeIntermediateByte(unsigned char byte) {
        if (byte == 0x1B) {
            parse_state = ParseState::Escape;
            return;
        }
        if (byte >= 0x20 && byte <= 0x2F) {
            return;
        }
        // ECMA-48 escape sequences end with a byte in 0x30-0x7e. Invalid
        // bytes are also discarded so they can never leak into the screen.
        parse_state = ParseState::Ground;
    }

    void ProcessCsiByte(unsigned char byte) {
        if (byte == 0x1B) {
            // ESC restarts parsing even when the previous CSI reached its cap.
            control.clear();
            parse_state = ParseState::Escape;
            return;
        }
        if (byte >= 0x40 && byte <= 0x7E) {
            HandleCsi(static_cast<char>(byte), control);
            control.clear();
            parse_state = ParseState::Ground;
            return;
        }
        if (control.size() >= kMaximumControlSequenceBytes) {
            control.clear();
            parse_state = ParseState::DiscardCsi;
            return;
        }
        if (byte >= 0x20 && byte <= 0x3F) {
            control.push_back(static_cast<char>(byte));
        }
    }

    void ProcessDiscardCsiByte(unsigned char byte) {
        if (byte >= 0x40 && byte <= 0x7E) {
            parse_state = ParseState::Ground;
        } else if (byte == 0x1B) {
            parse_state = ParseState::Escape;
        }
    }

    void ProcessOscByte(unsigned char byte) {
        if (byte == 0x07) {
            HandleOsc(control);
            control.clear();
            parse_state = ParseState::Ground;
        } else if (byte == 0x1B) {
            parse_state = ParseState::OscEscape;
        } else if (control.size() >= kMaximumControlSequenceBytes) {
            control.clear();
            parse_state = ParseState::DiscardOsc;
        } else {
            control.push_back(static_cast<char>(byte));
        }
    }

    void ProcessOscEscapeByte(unsigned char byte) {
        if (byte == '\\') {
            HandleOsc(control);
            control.clear();
            parse_state = ParseState::Ground;
        } else if (byte == 0x1B) {
            // Keep the newest ESC pending so ESC ESC \\ still ends at the final ST.
            if (control.size() >= kMaximumControlSequenceBytes) {
                control.clear();
                parse_state = ParseState::DiscardOscEscape;
            } else {
                control.push_back('\x1B');
            }
        } else {
            if (control.size() + 2 >= kMaximumControlSequenceBytes) {
                control.clear();
                parse_state = ParseState::DiscardOsc;
                return;
            }
            control.push_back('\x1B');
            control.push_back(static_cast<char>(byte));
            parse_state = ParseState::Osc;
        }
    }

    void ProcessDiscardOscByte(unsigned char byte) {
        if (byte == 0x07) {
            parse_state = ParseState::Ground;
        } else if (byte == 0x1B) {
            parse_state = ParseState::DiscardOscEscape;
        }
    }

    void ProcessDiscardOscEscapeByte(unsigned char byte) {
        if (byte == '\\' || byte == 0x07) {
            parse_state = ParseState::Ground;
        } else if (byte != 0x1B) {
            parse_state = ParseState::DiscardOsc;
        }
    }

    void ProcessStringByte(unsigned char byte) {
        if (byte == 0x1B) {
            parse_state = ParseState::StringEscape;
        }
    }

    void ProcessStringEscapeByte(unsigned char byte) {
        if (byte == '\\') {
            parse_state = ParseState::Ground;
        } else if (byte != 0x1B) {
            parse_state = ParseState::String;
        }
    }

    void Feed(std::string_view bytes) {
        for (const unsigned char byte : bytes) {
            if (parse_state != ParseState::Ground && (byte == 0x18 || byte == 0x1A)) {
                // CAN/SUB cancels even oversized or split string controls without events.
                control.clear();
                parse_state = ParseState::Ground;
                continue;
            }
            if (parse_state != ParseState::Ground) {
                // Like libvterm, NUL/DEL never terminate a pending sequence,
                // including an ESC waiting for the second byte of ST.
                if (byte == 0 || byte == 0x7F)
                    continue;
                if ((parse_state == ParseState::Escape ||
                     parse_state == ParseState::EscapeIntermediate) &&
                    byte < 0x20 && byte != 0x1B) {
                    // Execute ordinary C0 actions without consuming the ESC final.
                    ProcessGroundByte(byte);
                    continue;
                }
            }
            if (parse_state == ParseState::Ground) {
                // Reuse the existing incremental UTF-8 decoder in state-only mode;
                // PutCodepoint/ProcessGroundByte do not update its dummy screen.
                ProcessUtf8Byte(byte);
                continue;
            }
            // An incomplete UTF-8 character cannot legally span into an ANSI
            // control sequence. Flush it before processing the control.
            if (utf8_remaining != 0) {
                utf8_remaining = 0;
                utf8_value = 0;
                utf8_minimum = 0;
                PutCodepoint(U'\uFFFD');
            }
            switch (parse_state) {
            case ParseState::Escape:
                ProcessEscapeByte(byte);
                break;
            case ParseState::EscapeIntermediate:
                ProcessEscapeIntermediateByte(byte);
                break;
            case ParseState::Csi:
                ProcessCsiByte(byte);
                break;
            case ParseState::Osc:
                ProcessOscByte(byte);
                break;
            case ParseState::OscEscape:
                ProcessOscEscapeByte(byte);
                break;
            case ParseState::String:
                ProcessStringByte(byte);
                break;
            case ParseState::StringEscape:
                ProcessStringEscapeByte(byte);
                break;
            case ParseState::DiscardCsi:
                ProcessDiscardCsiByte(byte);
                break;
            case ParseState::DiscardOsc:
                ProcessDiscardOscByte(byte);
                break;
            case ParseState::DiscardOscEscape:
                ProcessDiscardOscEscapeByte(byte);
                break;
            case ParseState::Ground:
                break;
            }
        }
    }

    void ClampCursor() {
        CursorPosition& cursor = ActiveCursor();
        cursor.row = std::min(cursor.row, row_count - 1);
        cursor.column = std::min(cursor.column, column_count - 1);
    }

    void MoveCursorRelative(int row_delta, int column_delta) {
        CursorPosition& cursor = ActiveCursor();
        const auto row = static_cast<long long>(cursor.row) + static_cast<long long>(row_delta);
        const auto column =
            static_cast<long long>(cursor.column) + static_cast<long long>(column_delta);
        cursor.row = static_cast<std::size_t>(std::clamp<long long>(row, 0, row_count - 1));
        cursor.column =
            static_cast<std::size_t>(std::clamp<long long>(column, 0, column_count - 1));
        wrap_pending = false;
    }

    void EraseLine(int mode) {
        auto& cells = ActiveScreen()[ActiveCursor().row].cells;
        const std::size_t column = ActiveCursor().column;
        const std::size_t begin = mode == 0 ? column : 0;
        const std::size_t end = mode == 1 ? column + 1 : cells.size();
        std::fill(cells.begin() + begin, cells.begin() + end, TerminalCell{});
    }

    void EraseDisplay(int mode) {
        auto& screen = ActiveScreen();
        if (mode == 2 || mode == 3) {
            for (auto& line : screen) {
                std::fill(line.cells.begin(), line.cells.end(), TerminalCell{});
                line.wrapped = false;
            }
            if (mode == 3) {
                history.clear();
                ++history_head_revision;
                history_bytes = 0;
                history_records = 0;
            }
            return;
        }
        if (mode == 0) {
            EraseLine(0);
            for (std::size_t row = ActiveCursor().row + 1; row < row_count; ++row) {
                std::fill(screen[row].cells.begin(), screen[row].cells.end(), TerminalCell{});
            }
        } else if (mode == 1) {
            EraseLine(1);
            for (std::size_t row = 0; row < ActiveCursor().row; ++row) {
                std::fill(screen[row].cells.begin(), screen[row].cells.end(), TerminalCell{});
            }
        }
    }

    void ApplySgr(const std::vector<int>& parameters) {
        const std::vector<int> reset_if_empty =
            parameters.empty() ? std::vector<int>{0} : parameters;
        for (std::size_t index = 0; index < reset_if_empty.size(); ++index) {
            const int value = reset_if_empty[index];
            if (value == 0) {
                attributes = {};
            } else if (value == 1) {
                attributes.bold = true;
            } else if (value == 3) {
                attributes.italic = true;
            } else if (value == 4) {
                attributes.underline = true;
            } else if (value == 7) {
                attributes.inverse = true;
            } else if (value == 9) {
                attributes.strike = true;
            } else if (value == 22) {
                attributes.bold = false;
            } else if (value == 23) {
                attributes.italic = false;
            } else if (value == 24) {
                attributes.underline = false;
            } else if (value == 27) {
                attributes.inverse = false;
            } else if (value == 29) {
                attributes.strike = false;
            } else if (value >= 30 && value <= 37) {
                attributes.foreground =
                    TerminalColor::Indexed(static_cast<std::uint8_t>(value - 30));
            } else if (value == 39) {
                attributes.foreground = {};
            } else if (value >= 40 && value <= 47) {
                attributes.background =
                    TerminalColor::Indexed(static_cast<std::uint8_t>(value - 40));
            } else if (value == 49) {
                attributes.background = {};
            } else if (value >= 90 && value <= 97) {
                attributes.foreground =
                    TerminalColor::Indexed(static_cast<std::uint8_t>(value - 82));
            } else if (value >= 100 && value <= 107) {
                attributes.background =
                    TerminalColor::Indexed(static_cast<std::uint8_t>(value - 92));
            } else if ((value == 38 || value == 48) && index + 2 < reset_if_empty.size() &&
                       reset_if_empty[index + 1] == 5) {
                const auto color = TerminalColor::Indexed(
                    static_cast<std::uint8_t>(std::clamp(reset_if_empty[index + 2], 0, 255)));
                (value == 38 ? attributes.foreground : attributes.background) = color;
                index += 2;
            } else if ((value == 38 || value == 48) && index + 4 < reset_if_empty.size() &&
                       reset_if_empty[index + 1] == 2) {
                const auto color = TerminalColor::Rgb(
                    static_cast<std::uint8_t>(std::clamp(reset_if_empty[index + 2], 0, 255)),
                    static_cast<std::uint8_t>(std::clamp(reset_if_empty[index + 3], 0, 255)),
                    static_cast<std::uint8_t>(std::clamp(reset_if_empty[index + 4], 0, 255)));
                (value == 38 ? attributes.foreground : attributes.background) = color;
                index += 4;
            }
        }
    }

    void SetPrivateMode(int mode, bool enabled) {
        if (mode == 1) {
            application_cursor_keys = enabled;
        } else if (mode == 25) {
            ActiveCursor().visible = enabled;
        } else if (mode == 1000) {
            mouse = enabled ? MouseMode::Normal : MouseMode::None;
        } else if (mode == 1002) {
            mouse = enabled ? MouseMode::ButtonEvent : MouseMode::None;
        } else if (mode == 1003) {
            mouse = enabled ? MouseMode::AnyEvent : MouseMode::None;
        } else if (mode == 1006) {
            sgr_mouse = enabled;
        } else if (mode == 47 || mode == 1047 || mode == 1049) {
            SetAlternateScreen(enabled);
        } else if (mode == 2004) {
            bracketed_paste = enabled;
        }
    }

    void SetAlternateScreen(bool enabled) {
        if (enabled == alternate) {
            return;
        }
        wrap_pending = false;
        if (enabled) {
            saved_cursor = main_cursor;
            alternate_screen = MakeScreen(row_count, column_count);
            alternate_cursor = {};
            alternate = true;
        } else {
            alternate = false;
            main_cursor = saved_cursor;
            ClampCursor();
        }
    }

    void HandleCsi(char final_byte, std::string_view raw) {
        bool private_mode = !raw.empty() && raw.front() == '?';
        if (private_mode) {
            raw.remove_prefix(1);
        }
        const std::vector<int> parameters = ParseParameters(raw);
        const int first = parameters.empty() || parameters[0] == 0 ? 1 : parameters[0];
        switch (final_byte) {
        case 'A':
            MoveCursorRelative(-first, 0);
            break;
        case 'B':
            MoveCursorRelative(first, 0);
            break;
        case 'C':
            MoveCursorRelative(0, first);
            break;
        case 'D':
            MoveCursorRelative(0, -first);
            break;
        case 'G':
            ActiveCursor().column = static_cast<std::size_t>(
                std::clamp(first - 1, 0, static_cast<int>(column_count - 1)));
            wrap_pending = false;
            break;
        case 'H':
        case 'f': {
            const int row = parameters.empty() || parameters[0] == 0 ? 1 : parameters[0];
            const int column = parameters.size() < 2 || parameters[1] == 0 ? 1 : parameters[1];
            ActiveCursor().row =
                static_cast<std::size_t>(std::clamp(row - 1, 0, static_cast<int>(row_count - 1)));
            ActiveCursor().column = static_cast<std::size_t>(
                std::clamp(column - 1, 0, static_cast<int>(column_count - 1)));
            wrap_pending = false;
            break;
        }
        case 'J':
            EraseDisplay(parameters.empty() ? 0 : parameters[0]);
            break;
        case 'K':
            EraseLine(parameters.empty() ? 0 : parameters[0]);
            break;
        case 'm':
            ApplySgr(parameters);
            break;
        case 'h':
        case 'l':
            if (private_mode) {
                for (const int parameter : parameters) {
                    SetPrivateMode(parameter, final_byte == 'h');
                }
            }
            break;
        default:
            break;
        }
    }

    void HandleOsc(std::string_view value) {
        if (value.starts_with("633;P;Cwd=") || value.starts_with("1337;CurrentDir=")) {
            try {
                TerminalEvent event;
                if (event_callback && ParsePropertyDirectoryReport(value, event))
                    event_callback(event);
            } catch (...) {} // 非必需元数据不能中断正常字符/控制序列的处理。
            return;
        }
        if (value.starts_with("7;")) {
            try {
                if (event_callback) {
                    TerminalEvent event;
                    if (ParseWorkingDirectoryReport(value.substr(2), event))
                        event_callback(event);
                }
            } catch (...) {} // 可选元数据失败不得阻止OSC收尾或穿出后续libvterm回调边界。
            return;
        }
        if (!value.starts_with("52;")) {
            return;
        }
        value.remove_prefix(3);
        const std::size_t separator = value.find(';');
        if (separator == std::string_view::npos) {
            return;
        }
        if (event_callback) {
            TerminalEvent event;
            event.selection.assign(value.substr(0, separator));
            event.encoded_data.assign(value.substr(separator + 1));
            event_callback(event);
        }
    }

    void Resize(std::size_t rows, std::size_t columns) {
        rows = std::max<std::size_t>(1, rows);
        columns = std::max<std::size_t>(1, columns);
        // 只暂存两套当前屏幕及将要恢复的一屏历史，不复制整个回滚区。
        // 紧凑行展开/补列、vector插入全部成功之前，原屏幕、历史和尺寸保持不变。
        auto next_main = main_screen;
        auto next_alternate = alternate_screen;
        auto next_main_cursor = main_cursor;
        auto next_alternate_cursor = alternate_cursor;
        std::vector<TerminalLine> pushed;
        if (!alternate && next_main.size() > rows)
            pushed.reserve(next_main.size() - rows);
        std::size_t restored{};
        const auto prepare =
            [&](std::vector<TerminalLine>& screen, CursorPosition& cursor, bool preserve_history) {
                screen.reserve(std::max(rows, screen.size()));
                for (auto& line : screen)
                    if (line.cells.size() < columns)
                        line.cells.resize(columns);
                while (screen.size() > rows) {
                    auto removed = std::move(screen.front());
                    screen.erase(screen.begin());
                    if (preserve_history) {
                        const TerminalCell blank{};
                        while (!removed.cells.empty() && removed.cells.back() == blank)
                            removed.cells.pop_back();
                        removed.cells.CompactForHistory();
                        pushed.push_back(std::move(removed));
                    }
                    if (cursor.row > 0)
                        --cursor.row;
                }
                while (screen.size() < rows) {
                    if (preserve_history && restored < history.size()) {
                        auto recovered = history[history.size() - 1 - restored];
                        recovered.cells.resize(std::max(columns, recovered.cells.size()));
                        screen.insert(screen.begin(), std::move(recovered));
                        ++restored;
                        ++cursor.row;
                    } else
                        screen.push_back(BlankLine(columns));
                }
                cursor.row = std::min(cursor.row, rows - 1);
                cursor.column = std::min(cursor.column, columns - 1);
            };
        prepare(next_main, next_main_cursor, !alternate);
        prepare(next_alternate, next_alternate_cursor, false);

        std::size_t appended{};
        auto next_bytes = history_bytes;
        auto next_records = history_records;
        try {
            for (auto& line : pushed) {
                const bool new_record = history.empty() || !line.continuation;
                const auto bytes = LineBytes(line);
                history.push_back(std::move(line));
                ++appended;
                next_bytes += bytes;
                next_records += new_record;
            }
        } catch (...) {
            while (appended != 0) {
                --appended;
                history.pop_back();
            }
            throw;
        }
        // 收缩和恢复不会在同一次主屏重排中同时发生。之后只有无分配提交操作。
        history_bytes = next_bytes;
        history_records = next_records;
        while (restored != 0) {
            --restored;
            AccountHistoryPopBack();
            history.pop_back();
        }
        main_screen.swap(next_main);
        alternate_screen.swap(next_alternate);
        main_cursor = next_main_cursor;
        alternate_cursor = next_alternate_cursor;
        row_count = rows;
        column_count = columns;
        wrap_pending = false;
        TrimHistory();
    }

    void Reset() {
        main_screen = MakeScreen(row_count, column_count);
        alternate_screen = MakeScreen(row_count, column_count);
        main_cursor = {};
        alternate_cursor = {};
        saved_cursor = {};
        history.clear();
        history_bytes = 0;
        history_records = 0;
        attributes = {};
        ++history_head_revision;
        parse_state = ParseState::Ground;
        control.clear();
        utf8_value = 0;
        utf8_minimum = 0;
        utf8_remaining = 0;
        alternate = false;
        bracketed_paste = false;
        application_cursor_keys = false;
        mouse = MouseMode::None;
        sgr_mouse = false;
        wrap_pending = false;
    }

    void EnableStateTrackingOnly() {
        state_tracking_only = true;
        row_count = 1;
        column_count = 1;
        main_screen = MakeScreen(1, 1);
        alternate_screen = MakeScreen(1, 1);
        main_cursor = {};
        alternate_cursor = {};
        saved_cursor = {};
        history.clear();
        history_bytes = 0;
        history_records = 0;
        attributes = {};
        ++history_head_revision;
        parse_state = ParseState::Ground;
        control.clear();
        utf8_value = 0;
        utf8_minimum = 0;
        utf8_remaining = 0;
        alternate = false;
        bracketed_paste = false;
        application_cursor_keys = false;
        mouse = MouseMode::None;
        sgr_mouse = false;
        wrap_pending = false;
    }

    void PushExternalHistory(TerminalLine line) {
        // 外部原生屏幕已经提供实际使用列；这里不能再把真实ASCII空格当填充删除。
        line.cells.CompactForHistory();
        const bool new_record = history.empty() || !line.continuation;
        const auto bytes = LineBytes(line);
        history.push_back(std::move(line));
        history_bytes += bytes;
        history_records += new_record;
        TrimHistory();
    }
};

TerminalBuffer::TerminalBuffer(std::size_t rows, std::size_t columns)
    : impl_(new Impl(rows, columns)) {}
TerminalBuffer::~TerminalBuffer() {
    delete impl_;
}

TerminalBuffer::TerminalBuffer(TerminalBuffer&& other) noexcept
    : impl_(std::exchange(other.impl_, nullptr)) {}

TerminalBuffer& TerminalBuffer::operator=(TerminalBuffer&& other) noexcept {
    if (this != &other) {
        delete impl_;
        impl_ = std::exchange(other.impl_, nullptr);
    }
    return *this;
}

void TerminalBuffer::feed(std::string_view bytes) {
    impl_->Feed(bytes);
}
void TerminalBuffer::discard_incomplete_text() noexcept {
    impl_->utf8_value = 0;
    impl_->utf8_minimum = 0;
    impl_->utf8_remaining = 0;
}
std::string TerminalBuffer::take_output() {
    return {};
}
void TerminalBuffer::resize(std::size_t rows, std::size_t columns) {
    impl_->Resize(rows, columns);
}
void TerminalBuffer::reset() {
    impl_->Reset();
}
void TerminalBuffer::set_event_callback(TerminalEventCallback callback) {
    impl_->event_callback = std::move(callback);
}
void TerminalBuffer::enable_state_tracking_only() {
    impl_->EnableStateTrackingOnly();
}
void TerminalBuffer::push_scrollback_line(TerminalLine line) {
    impl_->PushExternalHistory(std::move(line));
}
bool TerminalBuffer::pop_scrollback_line(std::size_t maximum_columns, TerminalLine& line) {
    if (impl_->history.empty() || impl_->history.back().cells.size() > maximum_columns)
        return false;
    impl_->AccountHistoryPopBack();
    line = std::move(impl_->history.back());
    impl_->history.pop_back();
    return true;
}
void TerminalBuffer::replace_scrollback(std::deque<TerminalLine> lines) {
    impl_->history.swap(lines);
    ++impl_->history_head_revision;
    impl_->history_bytes = 0;
    impl_->history_records = 0;
    for (auto& line : impl_->history) {
        line.cells.CompactForHistory();
        impl_->history_bytes += Impl::LineBytes(line);
        if (impl_->history_records == 0 || !line.continuation)
            ++impl_->history_records;
    }
    impl_->TrimHistory();
}
void TerminalBuffer::set_scrollback_byte_limit(const std::size_t bytes) {
    impl_->history_byte_limit = std::min(bytes, kMaximumScrollbackBytes);
    impl_->TrimHistory();
}
std::size_t TerminalBuffer::scrollback_byte_limit() const noexcept {
    return impl_->history_byte_limit;
}
std::uint64_t TerminalBuffer::scrollback_head_revision() const noexcept {
    return impl_->history_head_revision;
}
std::size_t TerminalBuffer::rows() const noexcept {
    return impl_->row_count;
}
std::size_t TerminalBuffer::columns() const noexcept {
    return impl_->column_count;
}
CursorPosition TerminalBuffer::cursor() const noexcept {
    return impl_->ActiveCursor();
}
const TerminalCell& TerminalBuffer::cell(std::size_t row, std::size_t column) const {
    if (row >= rows() || column >= columns()) {
        throw std::out_of_range("terminal cell is outside the visible screen");
    }
    // 活动屏幕必须返回真实可写单元格的稳定引用，而不是const历史索引的按值解码结果。
    TerminalCell& live_cell = impl_->ActiveScreen()[row].cells[column];
    return live_cell;
}
const std::vector<TerminalLine>& TerminalBuffer::screen() const noexcept {
    return impl_->ActiveScreen();
}
const std::deque<TerminalLine>& TerminalBuffer::scrollback() const noexcept {
    return impl_->history;
}
std::size_t TerminalBuffer::scrollback_line_count() const noexcept {
    return impl_->history.size();
}
std::size_t TerminalBuffer::scrollback_bytes() const noexcept {
    return impl_->history_bytes;
}
bool TerminalBuffer::alternate_screen_active() const noexcept {
    return impl_->alternate;
}
bool TerminalBuffer::bracketed_paste_enabled() const noexcept {
    return impl_->bracketed_paste;
}
bool TerminalBuffer::application_cursor_keys_enabled() const noexcept {
    return impl_->application_cursor_keys;
}
MouseMode TerminalBuffer::mouse_mode() const noexcept {
    return impl_->mouse;
}
bool TerminalBuffer::sgr_mouse_encoding_enabled() const noexcept {
    return impl_->sgr_mouse;
}
bool TerminalBuffer::control_sequence_incomplete() const noexcept {
    return impl_->parse_state != Impl::ParseState::Ground || impl_->utf8_remaining != 0;
}

} // namespace SLink::terminal
