#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace SLink::terminal
{

struct TerminalColor
{
    enum class Kind : std::uint8_t
    {
        Default,
        Indexed,
        Rgb,
    };

    Kind kind{Kind::Default};
    std::uint8_t index{};
    std::uint8_t red{};
    std::uint8_t green{};
    std::uint8_t blue{};

    static TerminalColor Indexed(std::uint8_t value) noexcept;
    static TerminalColor Rgb(std::uint8_t red, std::uint8_t green, std::uint8_t blue) noexcept;
    friend bool operator==(const TerminalColor &, const TerminalColor &) = default;
};

struct CellAttributes
{
    TerminalColor foreground;
    TerminalColor background;
    std::uint8_t bold : 1 {};
    std::uint8_t italic : 1 {};
    std::uint8_t underline : 1 {};
    std::uint8_t inverse : 1 {};
    std::uint8_t strike : 1 {};

    friend bool operator==(const CellAttributes &, const CellAttributes &) = default;
};

struct TerminalCell
{
    char32_t codepoint{U' '};
    CellAttributes attributes;
    std::uint8_t width{1};

    friend bool operator==(const TerminalCell &, const TerminalCell &) = default;
};

// 回滚区可能保存数百万个单元格，修改字段时必须关注结构体大小，避免每个终端额外
// 占用数十 MB。
static_assert(sizeof(TerminalCell) <= 16,
              "TerminalCell must remain compact because scrollback stores "
              "millions of cells");

// 活动屏幕使用可写单元格；进入历史后可切成Unicode标量、宽度位图和样式段。
// const读取按值解码单个单元格，不创建整行/整段历史的隐藏展开缓存。
class TerminalCells final
{
public:
    class const_iterator
    {
    public:
        using value_type = TerminalCell;
        using difference_type = std::ptrdiff_t;
        using reference = TerminalCell;
        using pointer = void;
        using iterator_category = std::random_access_iterator_tag;

        const_iterator() = default;
        reference operator*() const noexcept
        {
            return (*m_pOwner)[m_nIndex];
        }
        reference operator[](difference_type offset) const noexcept
        {
            return *(*this + offset);
        }
        const_iterator &operator++() noexcept
        {
            ++m_nIndex;
            return *this;
        }
        const_iterator operator++(int) noexcept
        {
            auto old = *this;
            ++*this;
            return old;
        }
        const_iterator &operator--() noexcept
        {
            --m_nIndex;
            return *this;
        }
        const_iterator operator--(int) noexcept
        {
            auto old = *this;
            --*this;
            return old;
        }
        const_iterator &operator+=(difference_type offset) noexcept
        {
            m_nIndex = static_cast<std::size_t>(static_cast<difference_type>(m_nIndex) + offset);
            return *this;
        }
        const_iterator &operator-=(difference_type offset) noexcept
        {
            return *this += -offset;
        }
        friend const_iterator operator+(const_iterator value, difference_type offset) noexcept
        {
            return value += offset;
        }
        friend const_iterator operator+(difference_type offset, const_iterator value) noexcept
        {
            return value += offset;
        }
        friend const_iterator operator-(const_iterator value, difference_type offset) noexcept
        {
            return value -= offset;
        }
        friend difference_type operator-(const_iterator left, const_iterator right) noexcept
        {
            return static_cast<difference_type>(left.m_nIndex) - static_cast<difference_type>(right.m_nIndex);
        }
        friend bool operator==(const const_iterator &, const const_iterator &) = default;
        friend bool operator<(const_iterator left, const_iterator right) noexcept
        {
            return left.m_nIndex < right.m_nIndex;
        }
        friend bool operator>(const_iterator left, const_iterator right) noexcept
        {
            return right < left;
        }
        friend bool operator<=(const_iterator left, const_iterator right) noexcept
        {
            return !(right < left);
        }
        friend bool operator>=(const_iterator left, const_iterator right) noexcept
        {
            return !(left < right);
        }

    private:
        friend class TerminalCells;
        const_iterator(const TerminalCells *owner, std::size_t index) noexcept : m_pOwner(owner), m_nIndex(index)
        {
        }
        const TerminalCells *m_pOwner{};
        std::size_t m_nIndex{};
    };

    TerminalCells();
    ~TerminalCells();
    TerminalCells(const TerminalCells &);
    TerminalCells &operator=(const TerminalCells &);
    TerminalCells(TerminalCells &&) noexcept;
    TerminalCells &operator=(TerminalCells &&) noexcept;
    std::size_t size() const noexcept;
    std::size_t capacity() const noexcept;
    bool empty() const noexcept
    {
        return size() == 0;
    }
    TerminalCell operator[](std::size_t index) const noexcept;
    TerminalCell &operator[](std::size_t index);
    TerminalCell back() const noexcept
    {
        return (*this)[size() - 1];
    }
    TerminalCell &back()
    {
        return (*this)[size() - 1];
    }
    void reserve(std::size_t size);
    void resize(std::size_t size);
    void push_back(TerminalCell value);
    void pop_back();
    void clear() noexcept;
    void swap(std::vector<TerminalCell> &other);
    const_iterator begin() const noexcept
    {
        return {this, 0};
    }
    const_iterator end() const noexcept
    {
        return {this, size()};
    }
    std::vector<TerminalCell>::iterator begin();
    std::vector<TerminalCell>::iterator end();
    // 压缩是优化而非功能前提，内存不足/高熵样式不节省时保留原始表示。
    void CompactForHistory() noexcept;
    std::size_t storage_bytes() const noexcept;
    bool compact() const noexcept
    {
        return m_pPacked != nullptr;
    }
    friend bool operator==(const TerminalCells &left, const TerminalCells &right) noexcept;

private:
    struct Packed;
    void EnsureDense();
    std::vector<TerminalCell> m_arDense;
    std::unique_ptr<Packed> m_pPacked;
};

struct TerminalLine
{
    TerminalCells cells;
    bool wrapped{};
    // 当前行是上一行自动折行的延续；不包括用户输出的 CR/LF。
    bool continuation{};
};

struct CursorPosition
{
    std::size_t row{};
    std::size_t column{};
    bool visible{true};
};

enum class MouseMode
{
    None,
    Normal,
    ButtonEvent,
    AnyEvent,
};

enum class TerminalEventType
{
    Osc52ClipboardRequest,
    WorkingDirectoryReport,
};

struct TerminalEvent
{
    TerminalEventType type{TerminalEventType::Osc52ClipboardRequest};
    std::string selection;
    std::string encoded_data;
    // OSC7/633/1337的被动声明，不是本地文件URL，更不能改变SSH身份。
    // 633/1337没有hostname，reported_host为空；调用方必须依附已确认的prompt身份。
    std::string reported_host;
    std::string reported_directory;
};

using TerminalEventCallback = std::function<void(const TerminalEvent &)>;

// 有界终端模型。备用解析器只实现安全且常用的 ANSI/CSI 序列，未知或畸形控制序列
// 直接忽略。OSC 52 仅转为安全事件，OSC 7 仅转为只读目录声明；本层不读写剪贴板、
// 不访问 file URL 指向的本地或远端文件系统。
// 行数和字节数同时设限，防止超长宽字符行绕过单纯的行数限制。
class TerminalBuffer final
{
public:
    // 按原始逻辑行计数；显示折行不额外消耗记录额度，实际内存仍受字节上限限制。
    static constexpr std::size_t kMaximumScrollbackLines = 10'000;
    static constexpr std::size_t kMaximumScrollbackBytes = 32ULL * 1024ULL * 1024ULL;

    explicit TerminalBuffer(std::size_t rows = 24, std::size_t columns = 80);
    ~TerminalBuffer();

    TerminalBuffer(const TerminalBuffer &) = delete;
    TerminalBuffer &operator=(const TerminalBuffer &) = delete;
    TerminalBuffer(TerminalBuffer &&) noexcept;
    TerminalBuffer &operator=(TerminalBuffer &&) noexcept;

    void feed(std::string_view bytes);
    // 字符集切换只丢弃尚未完成的UTF-8文本尾部，不输出替换符、不取消ANSI控制串，
    // 也不改变屏幕、光标、样式、模式和回滚历史；操作不分配内存。
    void discard_incomplete_text() noexcept;
    [[nodiscard]] std::string take_output();
    void resize(std::size_t rows, std::size_t columns);
    void reset();
    void set_event_callback(TerminalEventCallback callback);

    // libvterm 构建中仅跟踪安全相关模式、OSC 52 和有界回滚；可打印字节不再进入第二套
    // 屏幕解析器，回滚行由 libvterm 回调提供。
    void enable_state_tracking_only();
    void push_scrollback_line(TerminalLine line);
    // 扩大屏幕时取回最近的完整历史行；放不下时不弹出，避免截断旧行。
    bool pop_scrollback_line(std::size_t maximum_columns, TerminalLine &line);
    // 一次提交已按原预算整理的历史；不改变会话模式和事件解析状态。
    void replace_scrollback(std::deque<TerminalLine> lines);
    void set_scrollback_byte_limit(std::size_t bytes);
    [[nodiscard]] std::size_t scrollback_byte_limit() const noexcept;

    [[nodiscard]] std::size_t rows() const noexcept;
    [[nodiscard]] std::size_t columns() const noexcept;
    [[nodiscard]] CursorPosition cursor() const noexcept;
    [[nodiscard]] const TerminalCell &cell(std::size_t row, std::size_t column) const;
    [[nodiscard]] const std::vector<TerminalLine> &screen() const noexcept;
    [[nodiscard]] const std::deque<TerminalLine> &scrollback() const noexcept;
    [[nodiscard]] std::size_t scrollback_line_count() const noexcept;
    [[nodiscard]] std::size_t scrollback_bytes() const noexcept;
    // 队首淘汰、清空或替换历史会改变绝对行下标；UI不能继续使用旧选区坐标。
    [[nodiscard]] std::uint64_t scrollback_head_revision() const noexcept;

    [[nodiscard]] bool alternate_screen_active() const noexcept;
    [[nodiscard]] bool bracketed_paste_enabled() const noexcept;
    [[nodiscard]] bool application_cursor_keys_enabled() const noexcept;
    [[nodiscard]] MouseMode mouse_mode() const noexcept;
    [[nodiscard]] bool sgr_mouse_encoding_enabled() const noexcept;
    // 有界解析器仍在等待 ANSI/字符串控制结束或 UTF-8 字符余字节时返回 true。
    // 不读取或消耗 libvterm 的 damage，state-only 模式同样可用。
    [[nodiscard]] bool control_sequence_incomplete() const noexcept;

private:
    struct Impl;
    Impl *m_pImpl;
};

} // namespace SLink::terminal
