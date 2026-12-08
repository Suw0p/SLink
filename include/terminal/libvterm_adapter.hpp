#pragma once

#include "terminal/terminal_buffer.hpp"

#include <memory>
#include <vector>

namespace SLink::terminal {

#ifdef SLINK_USE_LIBVTERM

struct TerminalDamage {
    bool full{};
    std::vector<std::size_t> rows;
};

// 启用 libvterm 时的可见屏幕适配器。libvterm 负责 ANSI/VT 状态机和当前屏幕；
// TerminalBuffer 仍负责有界回滚、OSC 52 安全事件、OSC 7 目录声明及输入模式，避免
// 为目录元数据增加另一套控制序列解析器。
class LibVTermAdapter final {
public:
    explicit LibVTermAdapter(std::size_t rows = 24, std::size_t columns = 80);
    ~LibVTermAdapter();

    LibVTermAdapter(const LibVTermAdapter&) = delete;
    LibVTermAdapter& operator=(const LibVTermAdapter&) = delete;
    LibVTermAdapter(LibVTermAdapter&&) noexcept;
    LibVTermAdapter& operator=(LibVTermAdapter&&) noexcept;

    void feed(std::string_view bytes);
    [[nodiscard]] std::string take_output();
    void resize(std::size_t rows, std::size_t columns);
    void synchronize_cursor_row();
    [[nodiscard]] TerminalDamage take_damage();
    void set_event_callback(TerminalEventCallback callback);
    void set_scrollback_byte_limit(std::size_t bytes);

    [[nodiscard]] std::size_t rows() const noexcept;
    [[nodiscard]] std::size_t columns() const noexcept;
    [[nodiscard]] const std::vector<TerminalLine>& screen() const noexcept;
    [[nodiscard]] CursorPosition cursor() const noexcept;
    [[nodiscard]] const TerminalBuffer& fallback_state() const noexcept;
#ifdef SLINK_TERMINAL_MODEL_TESTS
    // 仅独立模型测试编译，用预分配原生行直接验证C回调的无分配恢复约束。
    bool pop_native_history_for_tests(std::size_t columns, void* cells, int& continuation) noexcept;
#endif

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

using DefaultTerminalModel = LibVTermAdapter;

#else

using DefaultTerminalModel = TerminalBuffer;

#endif

} // namespace SLink::terminal
