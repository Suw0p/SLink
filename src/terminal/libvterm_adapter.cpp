// libvterm 回调到 SLink TerminalLine/Cell 模型的适配实现，负责宽字符、属性、光标和
// 回滚行同步，同时把 OSC 52 等安全事件交回 TerminalBuffer。
#include "terminal/libvterm_adapter.hpp"

#ifdef SLINK_USE_LIBVTERM

#include <algorithm>
#include <limits>
#include <utility>
#include <vterm.h>

namespace SLink::terminal {
namespace {

TerminalColor ConvertColor(const VTermColor& source) {
    if (VTERM_COLOR_IS_DEFAULT_FG(&source) || VTERM_COLOR_IS_DEFAULT_BG(&source)) {
        return {};
    }
    if (VTERM_COLOR_IS_INDEXED(&source)) {
        return TerminalColor::Indexed(source.indexed.idx);
    }
    if (VTERM_COLOR_IS_RGB(&source)) {
        return TerminalColor::Rgb(source.rgb.red, source.rgb.green, source.rgb.blue);
    }
    return {};
}

bool IsWideCodepoint(const char32_t codepoint) noexcept {
    return (codepoint >= 0x1100 && codepoint <= 0x115F) ||
           (codepoint >= 0x2329 && codepoint <= 0x232A) ||
           (codepoint >= 0x2E80 && codepoint <= 0xA4CF) ||
           (codepoint >= 0xAC00 && codepoint <= 0xD7A3) ||
           (codepoint >= 0xF900 && codepoint <= 0xFAFF) ||
           (codepoint >= 0xFE10 && codepoint <= 0xFE19) ||
           (codepoint >= 0xFE30 && codepoint <= 0xFE6F) ||
           (codepoint >= 0xFF00 && codepoint <= 0xFF60) ||
           (codepoint >= 0xFFE0 && codepoint <= 0xFFE6) ||
           (codepoint >= 0x1F300 && codepoint <= 0x1FAFF) ||
           (codepoint >= 0x20000 && codepoint <= 0x3FFFD);
}

TerminalCell ConvertCell(const VTermScreenCell& source) {
    TerminalCell target;
    const char32_t codepoint = source.chars[0];
    target.codepoint =
        codepoint <= 0x10FFFF && !(codepoint >= 0xD800 && codepoint <= 0xDFFF) ? codepoint : U' ';
    if (target.codepoint == 0) {
        // libvterm uses width == 0 only for the continuation cell of a
        // double-width glyph. An ordinary cleared/blank cell still has width
        // 1 and must remain drawable so its attributes and background are
        // preserved.
        target.width = static_cast<std::uint8_t>(std::clamp<int>(source.width, 0, 1));
    } else if (target.codepoint <= 0x7F) {
        // A printable ASCII cell is always one terminal column. Some
        // libvterm overwrite paths temporarily retain the width of the wide
        // glyph that previously occupied this cell; trusting that stale width
        // makes readline edits appear to paint over the following text until
        // the shell redraws the entire command line.
        target.width = 1;
    } else {
        const int reported_width = std::clamp<int>(source.width, 1, 2);
        const int unicode_width = IsWideCodepoint(target.codepoint) ? 2 : 1;
        target.width = static_cast<std::uint8_t>(std::max(reported_width, unicode_width));
    }
    target.attributes.foreground = ConvertColor(source.fg);
    target.attributes.background = ConvertColor(source.bg);
    target.attributes.bold = source.attrs.bold != 0;
    target.attributes.italic = source.attrs.italic != 0;
    target.attributes.underline = source.attrs.underline != 0;
    target.attributes.inverse = source.attrs.reverse != 0;
    target.attributes.strike = source.attrs.strike != 0;
    return target;
}

} // namespace

struct LibVTermAdapter::Impl {
    VTerm* terminal{};
    VTermScreen* vterm_screen{};
    TerminalBuffer fallback;
    std::vector<TerminalLine> visible;
    CursorPosition cursor;
    std::size_t rows;
    std::size_t columns;
    std::string pending_vterm_input;
    std::string pending_utf8_input;
    std::vector<unsigned char> dirty_rows;
    std::vector<unsigned char> pending_refresh_rows;
    bool full_damage{true};
    VTermScreenCallbacks screen_callbacks{};
#ifdef SLINK_TERMINAL_MODEL_TESTS
    std::size_t refreshed_cell_count{};
#endif

    Impl(std::size_t row_count, std::size_t column_count)
        : fallback(row_count, column_count), rows(std::max<std::size_t>(1, row_count)),
          columns(std::max<std::size_t>(1, column_count)) {
        visible = MakeScreen(rows, columns);
        dirty_rows.resize(rows);
        pending_refresh_rows.resize(rows);
        terminal = vterm_new(SafeInt(rows), SafeInt(columns));
        if (!terminal) {
            return;
        }
        vterm_set_utf8(terminal, 1);
        vterm_screen = vterm_obtain_screen(terminal);

        screen_callbacks.damage = &OnDamage;
        screen_callbacks.moverect = &OnMoveRect;
        screen_callbacks.movecursor = &OnMoveCursor;
        screen_callbacks.settermprop = &OnSetTermProp;
        screen_callbacks.bell = &OnBell;
        screen_callbacks.resize = &OnResize;
        screen_callbacks.sb_pushline_info = &OnScrollbackPush;
        screen_callbacks.sb_popline_info = &OnScrollbackPop;
        screen_callbacks.reflow_primary = &OnReflowPrimary;
        vterm_screen_set_callbacks(vterm_screen, &screen_callbacks, this);
        // Keep each cached row coherent. Interactive line editors frequently
        // overwrite or insert at a wide-character boundary; cell-sized damage
        // can otherwise leave the continuation half of the old glyph cached.
        vterm_screen_set_damage_merge(vterm_screen, VTERM_DAMAGE_ROW);
        vterm_screen_enable_altscreen(vterm_screen, 1);
        // 首行continuation的边界已在库内保护；旧内容必须重排，否则缩窄直接丢列。
        vterm_screen_enable_reflow(vterm_screen, true);
        vterm_screen_reset(vterm_screen, 1);
        FlushRefresh();
        fallback.enable_state_tracking_only();
        UpdateLineInfo();
    }

    ~Impl() {
        if (terminal) {
            vterm_free(terminal);
        }
    }

    static int SafeInt(std::size_t value) noexcept {
        return static_cast<int>(std::min<std::size_t>(value, std::numeric_limits<int>::max()));
    }

    static std::vector<TerminalLine> MakeScreen(std::size_t rows, std::size_t columns) {
        std::vector<TerminalLine> result(rows);
        for (auto& line : result) {
            line.cells.resize(columns);
        }
        return result;
    }

    static bool IsCharsetDesignationIntroducer(const unsigned char byte) noexcept {
        switch (byte) {
        case '(':
        case ')':
        case '*':
        case '+':
        case '-':
        case '.':
        case '/':
        case '%':
            return true;
        default:
            return false;
        }
    }

    std::string_view CompleteUtf8Input(std::string_view bytes, std::string& storage) {
        if (!pending_utf8_input.empty()) {
            storage.swap(pending_utf8_input);
            storage.append(bytes);
            bytes = storage;
        }
        std::string corrected;
        std::size_t offset{}, copied{};
        bool changed{};
        const auto replace_invalid = [&](std::size_t consumed) {
            corrected.append(bytes.substr(copied, offset - copied));
            corrected.append("\xEF\xBF\xBD");
            offset += consumed;
            copied = offset;
            changed = true;
        };
        while (offset < bytes.size()) {
            const auto first = static_cast<unsigned char>(bytes[offset]);
            if (first < 0x80) {
                ++offset;
                continue;
            }
            const std::size_t length = first >= 0xC2 && first <= 0xDF   ? 2
                                       : first >= 0xE0 && first <= 0xEF ? 3
                                       : first >= 0xF0 && first <= 0xF4 ? 4
                                                                        : 0;
            if (!length) {
                replace_invalid(1);
                continue;
            }
            std::size_t part = 1;
            for (; part < length && offset + part < bytes.size(); ++part) {
                const auto next = static_cast<unsigned char>(bytes[offset + part]);
                if (next < 0x80 || next > 0xBF ||
                    (part == 1 &&
                     ((first == 0xE0 && next < 0xA0) || (first == 0xED && next >= 0xA0) ||
                      (first == 0xF0 && next < 0x90) || (first == 0xF4 && next >= 0x90))))
                    break;
            }
            if (offset + part == bytes.size() && part < length) {
                // native on_text 为 ASCII/高位首字节使用不同的 UTF-8 decoder。
                // 不完整尾部若先交给其中一个，下包续字节可能进入另一个。最多保留
                // 三字节，完整码点才进入原生解析器；不改ANSI/OSC字节与事件顺序。
                pending_utf8_input.assign(bytes.substr(offset));
                break;
            }
            if (part < length) {
                // CAN/ESC等控制字节必须原样保留，并终止先前的非法半个字符。
                // 不能把旧尾部悬挂在原生decoder里污染取消之后的新输出。
                replace_invalid(part);
                continue;
            }
            offset += length;
        }
        if (changed) {
            corrected.append(bytes.substr(copied, offset - copied));
            storage.swap(corrected);
            return storage;
        }
        return bytes.substr(0, offset);
    }

    void WriteInput(std::string_view bytes) {
        if (!terminal || bytes.empty()) {
            return;
        }
        std::string complete_utf8;
        bytes = CompleteUtf8Input(bytes, complete_utf8);
        if (bytes.empty())
            return;
        if (pending_vterm_input.empty() && bytes.find('\x1B') == std::string_view::npos) {
            vterm_input_write(terminal, bytes.data(), bytes.size());
            vterm_screen_flush_damage(vterm_screen);
            UpdateLineInfo();
            return;
        }
        pending_vterm_input.append(bytes);
        std::string filtered;
        filtered.reserve(pending_vterm_input.size());
        std::size_t offset = 0;
        while (offset < pending_vterm_input.size()) {
            const auto byte = static_cast<unsigned char>(pending_vterm_input[offset]);
            if (byte != 0x1B) {
                filtered.push_back(pending_vterm_input[offset++]);
                continue;
            }
            if (offset + 1 >= pending_vterm_input.size()) {
                break;
            }
            const auto introducer = static_cast<unsigned char>(pending_vterm_input[offset + 1]);
            if (!IsCharsetDesignationIntroducer(introducer)) {
                filtered.push_back(pending_vterm_input[offset++]);
                continue;
            }
            std::size_t final = offset + 2;
            while (final < pending_vterm_input.size()) {
                const auto candidate = static_cast<unsigned char>(pending_vterm_input[final]);
                if (candidate < 0x20 || candidate > 0x2F) {
                    break;
                }
                ++final;
            }
            if (final >= pending_vterm_input.size()) {
                // Preserve a short incomplete sequence across SSH reads.
                if (pending_vterm_input.size() - offset <= 8) {
                    break;
                }
                filtered.push_back(pending_vterm_input[offset++]);
                continue;
            }
            const auto final_byte = static_cast<unsigned char>(pending_vterm_input[final]);
            if (final_byte >= 0x30 && final_byte <= 0x7E) {
                // libvterm is already forced to UTF-8. Discarding a legacy
                // designation is semantically neutral and avoids a bundled
                // libvterm fault that otherwise exposes its final 'B'.
                offset = final + 1;
                continue;
            }
            filtered.push_back(pending_vterm_input[offset++]);
        }
        pending_vterm_input.erase(0, offset);
        if (!filtered.empty()) {
            vterm_input_write(terminal, filtered.data(), filtered.size());
            vterm_screen_flush_damage(vterm_screen);
            UpdateLineInfo();
        }
    }

    void UpdateLineInfo() {
        if (!terminal)
            return;
        // resize 回调执行期间 state->lineinfo 仍可能指向待替换的旧数组。
        // 只在输入或尺寸更新完整返回后读取，不能在 damage/moverect 回调中读取。
        for (std::size_t row = 0; row < visible.size(); ++row) {
            const auto* info = vterm_state_get_lineinfo(vterm_obtain_state(terminal), SafeInt(row));
            visible[row].continuation = info && info->continuation;
        }
    }

    void Refresh(const VTermRect& rect) {
        if (!vterm_screen) {
            return;
        }
        const int start_row = std::clamp(rect.start_row, 0, SafeInt(rows));
        const int end_row = std::clamp(rect.end_row, start_row, SafeInt(rows));
        const int start_col = std::clamp(rect.start_col, 0, SafeInt(columns));
        const int end_col = std::clamp(rect.end_col, start_col, SafeInt(columns));
        for (int row = start_row; row < end_row; ++row) {
            bool continuation =
                start_col > 0 && visible[static_cast<std::size_t>(row)]
                                         .cells[static_cast<std::size_t>(start_col - 1)]
                                         .width > 1;
            for (int column = start_col; column < end_col; ++column) {
                VTermScreenCell source{};
                const VTermPos position{row, column};
                if (vterm_screen_get_cell(vterm_screen, position, &source)) {
#ifdef SLINK_TERMINAL_MODEL_TESTS
                    ++refreshed_cell_count;
#endif
                    TerminalCell converted = ConvertCell(source);
                    if (continuation) {
                        converted.codepoint = 0;
                        converted.width = 0;
                        continuation = false;
                    } else if (converted.width == 0) {
                        // The preceding wide glyph may have just been
                        // overwritten by a narrow one. libvterm can retain a
                        // zero-width continuation marker in the following
                        // cell until a later full repaint; normalize that
                        // orphan to a drawable blank immediately.
                        converted.codepoint = U' ';
                        converted.width = 1;
                    } else {
                        continuation = converted.width > 1;
                    }
                    visible[static_cast<std::size_t>(row)].cells[static_cast<std::size_t>(column)] =
                        converted;
                }
            }
        }
    }

    void MarkRows(int begin, int end) {
        begin = std::clamp(begin, 0, SafeInt(rows));
        end = std::clamp(end, begin, SafeInt(rows));
        for (int row = begin; row < end; ++row) {
            dirty_rows[static_cast<std::size_t>(row)] = 1;
        }
    }

    void QueueRefresh(int begin, int end) {
        begin = std::clamp(begin, 0, SafeInt(rows));
        end = std::clamp(end, begin, SafeInt(rows));
        for (int row = begin; row < end; ++row)
            pending_refresh_rows[static_cast<std::size_t>(row)] = 1;
    }

    void FlushRefresh() {
        // scrollrect 在 ROW damage 模式下会逐次回调 moverect；若立即读取原生格，
        // cat 大文件每滚一行就会转换整屏。只记录最终需要同步的行，在 feed 返回前
        // 统一读取，每行最多一次；外部 screen()/光标观察仍能看到完整一致的最终屏幕。
        for (std::size_t row = 0; row < pending_refresh_rows.size(); ++row) {
            if (std::exchange(pending_refresh_rows[row], static_cast<unsigned char>(0)))
                Refresh(VTermRect{SafeInt(row), SafeInt(row + 1), 0, SafeInt(columns)});
        }
    }

    static int OnDamage(VTermRect rect, void* user) {
        auto* self = static_cast<Impl*>(user);
        self->QueueRefresh(rect.start_row, rect.end_row);
        self->MarkRows(rect.start_row, rect.end_row);
        return 1;
    }

    static int OnMoveRect(VTermRect destination, VTermRect source, void* user) {
        auto* self = static_cast<Impl*>(user);
        self->QueueRefresh(std::min(source.start_row, destination.start_row),
                           std::max(source.end_row, destination.end_row));
        self->MarkRows(std::min(source.start_row, destination.start_row),
                       std::max(source.end_row, destination.end_row));
        return 1;
    }

    static int OnMoveCursor(VTermPos position, VTermPos, int visible, void* user) {
        auto* self = static_cast<Impl*>(user);
        self->MarkRows(SafeInt(self->cursor.row), SafeInt(self->cursor.row) + 1);
        self->cursor.row =
            static_cast<std::size_t>(std::clamp(position.row, 0, SafeInt(self->rows) - 1));
        self->cursor.column =
            static_cast<std::size_t>(std::clamp(position.col, 0, SafeInt(self->columns) - 1));
        self->cursor.visible = visible != 0;
        self->MarkRows(SafeInt(self->cursor.row), SafeInt(self->cursor.row) + 1);
        return 1;
    }

    static int OnSetTermProp(const VTermProp property, VTermValue* value, void* user) {
        auto* self = static_cast<Impl*>(user);
        if (self && value && property == VTERM_PROP_CURSORVISIBLE) {
            self->MarkRows(SafeInt(self->cursor.row), SafeInt(self->cursor.row) + 1);
            // Windows OpenSSH cmd.exe commonly hides the cursor while it
            // repaints an input line and restores it without moving it.
            // movecursor is therefore not guaranteed to run for the final
            // ESC[?25h; keep the cached visibility in sync with the terminal
            // property callback as well.
            self->cursor.visible = value->boolean != 0;
        }
        // Security-sensitive modes, OSC 52 and passive OSC 7 reports are taken from
        // TerminalBuffer's bounded parser, not applied by this callback.
        return 1;
    }

    static int OnBell(void*) {
        return 1;
    }

    static int OnResize(int rows, int columns, void* user) {
        auto* self = static_cast<Impl*>(user);
        self->rows = std::max(1, rows);
        self->columns = std::max(1, columns);
        self->visible = MakeScreen(self->rows, self->columns);
        self->dirty_rows.assign(self->rows, static_cast<unsigned char>(0));
        self->pending_refresh_rows.assign(self->rows, static_cast<unsigned char>(1));
        self->full_damage = true;
        return 1;
    }

    static int OnScrollbackPush(
        int columns, const VTermScreenCell* cells, int continuation_line, int wrapped, void* user) {
        auto* self = static_cast<Impl*>(user);
        if (!self || columns <= 0 || !cells) {
            return 1;
        }
        int used_columns = columns;
        // 原生chars[0]==0且属性为空才是未使用列。真实输出的ASCII空格不可裁掉，
        // 否则缩放后的命令/复制文本会缺失尾部空格；颜色空白同样属于有效内容。
        while (!wrapped && used_columns > 0 && EmptyNativeCell(cells[used_columns - 1])) {
            --used_columns;
        }
        TerminalLine line;
        line.continuation = continuation_line != 0;
        line.wrapped = wrapped != 0;
        line.cells.reserve(static_cast<std::size_t>(used_columns));
        bool continuation = false;
        for (int column = 0; column < used_columns; ++column) {
            auto converted = ConvertCell(cells[column]);
            // 回滚行与可见屏幕使用相同的宽字符尾格模型，避免中文历史夹入伪空格。
            if (continuation) {
                converted.codepoint = 0;
                converted.width = 0;
                continuation = false;
            } else if (converted.width == 0) {
                converted.codepoint = U' ';
                converted.width = 1;
            } else {
                continuation = converted.width > 1;
            }
            line.cells.push_back(converted);
        }
        self->fallback.push_scrollback_line(std::move(line));
        self->full_damage = true;
        return 1;
    }

    static int
    OnScrollbackPop(int columns, VTermScreenCell* cells, int* continuation, void* user) noexcept {
        auto* self = static_cast<Impl*>(user);
        TerminalLine line;
        if (!self || columns <= 0 || !cells ||
            !self->fallback.pop_scrollback_line(static_cast<std::size_t>(columns), line))
            return 0;
        *continuation = line.continuation;
        // 已从历史移除后不能再为可写访问展开整行；只读解码不分配，也不会抛穿C回调。
        const auto& read_cells = std::as_const(line.cells);
        // 每个返回格必须有正步长，包括空格；库内按width递增，不能留下零宽死循环。
        for (int col = 0; col < columns; ++col)
            cells[col] = static_cast<std::size_t>(col) < read_cells.size()
                             ? NativeCell(read_cells[col])
                             : BlankNativeCell();
        self->full_damage = true;
        return 1;
    }

    static VTermScreenCell BlankNativeCell() {
        VTermScreenCell cell{};
        cell.width = 1;
        cell.fg.type = VTERM_COLOR_DEFAULT_FG;
        cell.bg.type = VTERM_COLOR_DEFAULT_BG;
        return cell;
    }

    static VTermScreenCell NativeCell(const TerminalCell& source) {
        auto cell = BlankNativeCell();
        cell.chars[0] = source.codepoint;
        cell.width = static_cast<char>(std::max<int>(1, source.width));
        cell.attrs.bold = source.attributes.bold;
        cell.attrs.italic = source.attributes.italic;
        cell.attrs.underline = source.attributes.underline;
        cell.attrs.reverse = source.attributes.inverse;
        cell.attrs.strike = source.attributes.strike;
        const auto color = [](const TerminalColor& source, VTermColor& target) {
            if (source.kind == TerminalColor::Kind::Indexed)
                vterm_color_indexed(&target, source.index);
            else if (source.kind == TerminalColor::Kind::Rgb)
                vterm_color_rgb(&target, source.red, source.green, source.blue);
        };
        color(source.attributes.foreground, cell.fg);
        color(source.attributes.background, cell.bg);
        return cell;
    }

    static bool EmptyNativeCell(const VTermScreenCell& cell) {
        return !cell.chars[0] && VTERM_COLOR_IS_DEFAULT_FG(&cell.fg) &&
               VTERM_COLOR_IS_DEFAULT_BG(&cell.bg) && !cell.attrs.bold && !cell.attrs.underline &&
               !cell.attrs.italic && !cell.attrs.reverse && !cell.attrs.strike && !cell.attrs.blink;
    }

    // 主屏和应用历史一起重排，避免先把长行整组挤入历史、随后又因没有空余行而无法回填。
    // 流式输出只缓存一屏原生格；更早的行立即压缩为有界历史，不复制整份历史为原生格。
    static int OnReflowPrimary(VTermScreenReflow* request, void* user) noexcept {
        auto& self = *static_cast<Impl*>(user);
        try {
            auto& r = *request;
            struct Row {
                std::vector<VTermScreenCell> cells;
                int used{};
                bool continuation{}, padding{};
            };
            const auto blank = BlankNativeCell();
            std::deque<Row> visible;
            std::deque<TerminalLine> history;
            std::size_t history_bytes = 0, history_records = 0, emitted_rows = 0;
            const auto budget = self.fallback.scrollback_byte_limit();
            Row row{std::vector<VTermScreenCell>(r.cols, blank)};
            bool started = false, cursor_found = false;
            std::size_t cursor_row = 0;
            int cursor_col = 0, cursor_phantom = 0;
            const auto mark_cursor = [&] {
                cursor_found = true;
                cursor_row = emitted_rows;
                cursor_col = std::min(row.used, r.cols - 1);
                cursor_phantom = row.used == r.cols;
            };
            const auto finish = [&](bool wrapped) {
                visible.push_back(std::move(row));
                ++emitted_rows;
                if (visible.size() > static_cast<std::size_t>(r.rows)) {
                    const auto& oldest = visible.front();
                    if (budget) {
                        TerminalLine line;
                        line.continuation = oldest.continuation;
                        // 下一行的continuation才是软折行边界，中文补位不进入历史文本。
                        line.wrapped = visible[1].continuation;
                        line.cells.reserve(oldest.used);
                        bool tail = false;
                        for (int col = 0; col < oldest.used; ++col) {
                            auto converted = ConvertCell(oldest.cells[col]);
                            if (tail) {
                                converted.codepoint = 0;
                                converted.width = 0;
                                tail = false;
                            } else {
                                tail = converted.width == 2;
                            }
                            line.cells.push_back(converted);
                        }
                        // 重排输出逐行压缩，不能为整个旧回滚区再常驻一份展开单元格。
                        line.cells.CompactForHistory();
                        history_bytes += sizeof(TerminalLine) + line.cells.storage_bytes();
                        if (history.empty() || !line.continuation)
                            ++history_records;
                        history.push_back(std::move(line));
                        while (!history.empty() &&
                               (history_records > TerminalBuffer::kMaximumScrollbackLines ||
                                history_bytes > budget)) {
                            history_bytes -=
                                sizeof(TerminalLine) + history.front().cells.storage_bytes();
                            if (history.size() == 1 || !history[1].continuation)
                                --history_records;
                            history.pop_front();
                        }
                    }
                    visible.pop_front();
                }
                row = Row{std::vector<VTermScreenCell>(r.cols, blank), 0, wrapped};
            };
            // 每个源行都保留显式空格，只有未使用的格和宽字符折行补位不计入逻辑长度。
            const auto source_row = [&](int used, bool continuation, auto get_cell, int anchor) {
                if (started && !continuation)
                    finish(false);
                if (!started) {
                    started = true;
                    row.continuation = continuation;
                }
                int col = 0;
                while (col < used) {
                    auto cell = get_cell(col);
                    if (cell.chars[0] == UINT32_MAX) {
                        ++col;
                        continue;
                    }
                    const int width = std::clamp<int>(cell.width, 1, std::min(2, r.cols));
                    if (row.used + width > r.cols) {
                        row.padding = row.used < r.cols;
                        finish(true);
                    }
                    if (anchor >= col && anchor < col + width) {
                        mark_cursor();
                        cursor_col += anchor - col;
                    }
                    cell.width = static_cast<char>(width);
                    row.cells[row.used++] = cell;
                    if (width == 2) {
                        auto tail = cell;
                        tail.chars[0] = UINT32_MAX;
                        tail.chars[1] = 0;
                        tail.width = 1;
                        row.cells[row.used++] = tail;
                    }
                    col += std::max<int>(1, cell.width);
                }
                if (anchor >= used) {
                    // 光标可由Tab/CSI移入未写入的空白列，空白偏移也必须跨行重排。
                    while (anchor > used) {
                        if (row.used == r.cols)
                            finish(true);
                        ++row.used;
                        --anchor;
                    }
                    mark_cursor();
                }
            };
            for (const auto& line : self.fallback.scrollback()) {
                int used = SafeInt(line.cells.size());
                while (used > 0 && !line.wrapped && line.cells[used - 1].codepoint == 0 &&
                       line.cells[used - 1].attributes == CellAttributes{})
                    --used;
                source_row(
                    used,
                    line.continuation,
                    [&](int col) {
                        return NativeCell(line.cells[col]);
                    },
                    -1);
            }
            int last = std::clamp(r.cursor.row, 0, r.old_rows - 1);
            for (int line = last + 1; line < r.old_rows; ++line)
                for (int col = 0; col < r.old_cols; ++col)
                    if (!EmptyNativeCell(r.old_cells[line * r.old_cols + col])) {
                        last = line;
                        break;
                    }
            for (int line = 0; line <= last; ++line) {
                const auto* cells = r.old_cells + line * r.old_cols;
                const bool continuation = r.old_lineinfo && r.old_lineinfo[line].continuation;
                const bool wrapped = line + 1 < r.old_rows && r.old_lineinfo &&
                                     r.old_lineinfo[line + 1].continuation;
                const bool padding = r.old_lineinfo && r.old_lineinfo[line].reflow_padding &&
                                     EmptyNativeCell(cells[r.old_cols - 1]);
                int used = r.old_cols - (padding ? 1 : 0);
                if (!wrapped)
                    while (used && EmptyNativeCell(cells[used - 1]))
                        --used;
                const int anchor = line == r.cursor.row ? r.cursor.col + r.cursor_phantom : -1;
                source_row(
                    used,
                    continuation,
                    [&](int col) {
                        return cells[col];
                    },
                    anchor);
            }
            finish(false);
            std::fill(r.cells, r.cells + r.rows * r.cols, blank);
            std::fill(r.lineinfo, r.lineinfo + r.rows, VTermLineInfo{});
            int line = 0;
            for (const auto& output : visible) {
                std::copy(output.cells.begin(), output.cells.end(), r.cells + line * r.cols);
                r.lineinfo[line].continuation = output.continuation;
                r.lineinfo[line].reflow_padding = output.padding;
                ++line;
            }
            const auto screen_start = emitted_rows - visible.size();
            r.cursor.row = cursor_found && cursor_row >= screen_start
                               ? static_cast<int>(cursor_row - screen_start)
                               : 0;
            r.cursor.row = std::clamp(r.cursor.row, 0, r.rows - 1);
            r.cursor.col = std::clamp(cursor_col, 0, r.cols - 1);
            r.cursor_phantom = cursor_phantom;
            self.fallback.replace_scrollback(std::move(history));
            return 1;
        } catch (...) {
            // 分配失败不提交历史；原有VT路径仍可保留旧屏幕，异常不能穿过C回调。
            return 0;
        }
    }
};

LibVTermAdapter::LibVTermAdapter(std::size_t rows, std::size_t columns)
    : impl_(std::make_unique<Impl>(rows, columns)) {}
LibVTermAdapter::~LibVTermAdapter() = default;
LibVTermAdapter::LibVTermAdapter(LibVTermAdapter&&) noexcept = default;
LibVTermAdapter& LibVTermAdapter::operator=(LibVTermAdapter&&) noexcept = default;

void LibVTermAdapter::feed(std::string_view bytes) {
    // The fallback pass retains bounded scrollback and rejects dangerous
    // controls. libvterm remains authoritative for the visible screen.
    impl_->fallback.feed(bytes);
    if (impl_->terminal) {
        impl_->WriteInput(bytes);
        impl_->FlushRefresh();
    } else {
        impl_->full_damage = true;
    }
}

void LibVTermAdapter::discard_incomplete_text() noexcept {
    // WriteInput只向native提交完整UTF-8码点，因此无需重置libvterm，也不能用CAN
    // 吞掉合法的未完ANSI串。旧字符仅可能在这两个有界解码尾部中。
    impl_->pending_utf8_input.clear();
    impl_->fallback.discard_incomplete_text();
}

std::string LibVTermAdapter::take_output() {
    if (!impl_->terminal) {
        return {};
    }
    constexpr std::size_t kMaximumResponseBytes = 64U * 1024U;
    std::string output;
    output.reserve(
        (std::min)(vterm_output_get_buffer_current(impl_->terminal), kMaximumResponseBytes));
    char buffer[4096]{};
    while (output.size() < kMaximumResponseBytes) {
        const std::size_t available = kMaximumResponseBytes - output.size();
        const std::size_t count =
            vterm_output_read(impl_->terminal, buffer, (std::min)(available, sizeof(buffer)));
        if (count == 0) {
            break;
        }
        output.append(buffer, count);
    }
    return output;
}

void LibVTermAdapter::resize(std::size_t rows, std::size_t columns) {
    rows = std::max<std::size_t>(1, rows);
    columns = std::max<std::size_t>(1, columns);
    if (impl_->terminal) {
        impl_->full_damage = true;
        vterm_set_size(impl_->terminal, Impl::SafeInt(rows), Impl::SafeInt(columns));
        vterm_screen_flush_damage(impl_->vterm_screen);
        impl_->QueueRefresh(0, Impl::SafeInt(rows));
        impl_->FlushRefresh();
        impl_->UpdateLineInfo();
    } else {
        impl_->fallback.resize(rows, columns);
        impl_->full_damage = true;
    }
}

void LibVTermAdapter::synchronize_cursor_row() {
    if (!impl_->vterm_screen || impl_->rows == 0 || impl_->columns == 0) {
        return;
    }
    const int row = static_cast<int>(std::min(impl_->cursor.row, impl_->rows - 1));
    impl_->Refresh(VTermRect{row, row + 1, 0, Impl::SafeInt(impl_->columns)});
    impl_->MarkRows(row, row + 1);
}

TerminalDamage LibVTermAdapter::take_damage() {
    TerminalDamage result;
    result.full = std::exchange(impl_->full_damage, false);
    if (!result.full) {
        for (std::size_t row = 0; row < impl_->dirty_rows.size(); ++row) {
            if (impl_->dirty_rows[row]) {
                result.rows.push_back(row);
            }
        }
    }
    std::fill(impl_->dirty_rows.begin(), impl_->dirty_rows.end(), static_cast<unsigned char>(0));
    return result;
}

void LibVTermAdapter::set_event_callback(TerminalEventCallback callback) {
    impl_->fallback.set_event_callback(std::move(callback));
}
void LibVTermAdapter::set_scrollback_byte_limit(const std::size_t bytes) {
    impl_->fallback.set_scrollback_byte_limit(bytes);
}

std::size_t LibVTermAdapter::rows() const noexcept {
    return impl_->rows;
}

std::size_t LibVTermAdapter::columns() const noexcept {
    return impl_->columns;
}

const std::vector<TerminalLine>& LibVTermAdapter::screen() const noexcept {
    return impl_->terminal ? impl_->visible : impl_->fallback.screen();
}

CursorPosition LibVTermAdapter::cursor() const noexcept {
    return impl_->terminal ? impl_->cursor : impl_->fallback.cursor();
}

const TerminalBuffer& LibVTermAdapter::fallback_state() const noexcept {
    return impl_->fallback;
}

#ifdef SLINK_TERMINAL_MODEL_TESTS
bool LibVTermAdapter::pop_native_history_for_tests(std::size_t columns,
                                                   void* cells,
                                                   int& continuation) noexcept {
    return Impl::OnScrollbackPop(Impl::SafeInt(columns),
                                 static_cast<VTermScreenCell*>(cells),
                                 &continuation,
                                 impl_.get()) != 0;
}

std::size_t LibVTermAdapter::take_refreshed_cell_count_for_tests() noexcept {
    return std::exchange(impl_->refreshed_cell_count, std::size_t{});
}
#endif

} // namespace SLink::terminal

#endif
