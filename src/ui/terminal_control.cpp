#include "core/logging.hpp"
// 终端自绘控件实现：接收网络字节、维护终端模型、DirectWrite 单元格绘制、选择/回滚、
// IME、剪贴板、鼠标协议及尺寸变更通知。
#include "core/perf_trace.hpp"
#include "find_bar.hpp"
#include "storage/crash_reporter.h"
#include "ui/terminal_control.hpp"

#include "terminal/client_command_tracker.hpp"
#include "terminal/libvterm_adapter.hpp"
#include "terminal/terminal_input.hpp"
#include "terminal/terminal_output_queue.hpp"
#include "ui/retained_ui.hpp"
#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <d2d1.h>
#include <deque>
#include <dwrite.h>
#include <wrl/client.h>
#include <imm.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <windowsx.h>

#pragma comment(lib, "Imm32.lib")

#ifndef SLINK_USE_LIBVTERM
#error "SLink terminal controls must be compiled with libvterm enabled"
#endif

#ifndef WM_DPICHANGED_AFTERPARENT
#define WM_DPICHANGED_AFTERPARENT 0x02E3
#endif

namespace SLink::ui
{
namespace
{

constexpr wchar_t chKTerminalControlClass[] = L"SLink.TerminalControl";
constexpr UINT nKFeedMessage = WM_APP + 0x351;
constexpr UINT nKOsc52ConfirmationMessage = WM_APP + 0x353;
constexpr UINT nKScheduledFeedMessage = WM_APP + 0x354;
constexpr UINT_PTR tKResizeCommitTimerId = 1;
constexpr UINT_PTR tKCompletionTimerId = 2;
constexpr UINT_PTR tKCompletionExpiryTimerId = 3;
constexpr UINT_PTR tKHiddenBufferTimerId = 4;
constexpr UINT_PTR tKFeedContinueTimerId = 5;
constexpr UINT nKFeedContinueMs = USER_TIMER_MINIMUM;
constexpr UINT nKHiddenBufferReuseMs = 2000;
constexpr UINT nKCompletionDelayMs = 150;
constexpr UINT nKResizeCommitDelayMs = 120;
constexpr std::size_t nKFeedSliceBytes = 16U * 1024U;
constexpr auto tKFeedSliceTime = std::chrono::milliseconds(4);
constexpr std::size_t nKMaximumPendingOsc52Requests = 4;
constexpr std::size_t nKMaximumPendingOsc52Bytes = 256U * 1024U;
// 与SSH/ConPTY普通输入FIFO相同；读取剪贴板和转码前先约束临时存储。
constexpr std::size_t nKMaximumPasteBytes = 1024U * 1024U;
// 非拥有的作用域擦除器：引用的临时文本由调用方持有，必须晚于擦除器销毁。
// 析构只清零字符内容，不释放内存，也不改变字符串长度或容量。
template <class Character> struct TTemporaryTextWiper
{
    std::basic_string<Character> &m_sText;
    ~TTemporaryTextWiper()
    {
        if (!m_sText.empty())
        {
            SecureZeroMemory(m_sText.data(), m_sText.size() * sizeof(Character));
        }
    }
};
COLORREF TerminalForeground() noexcept
{
    return theme::TerminalForegroundColor();
}

COLORREF TerminalBackground() noexcept
{
    return theme::TerminalBackgroundColor();
}

COLORREF TerminalSelectionForeground() noexcept
{
    return theme::IsDark() ? RGB(245, 248, 250) : RGB(20, 20, 20);
}

COLORREF TerminalSelectionBackground() noexcept
{
    return theme::kSelectedRowColor;
}

std::string WideToUtf8(std::wstring_view sValue)
{
    if (sValue.empty())
    {
        return {};
    }
    const int nSize = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, sValue.data(), static_cast<int>(sValue.size()), nullptr, 0, nullptr, nullptr);
    if (nSize <= 0)
    {
        return {};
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
}

std::wstring CodepointText(char32_t chCodepoint)
{
    if (chCodepoint == 0 || chCodepoint > 0x10FFFF || (chCodepoint >= 0xD800 && chCodepoint <= 0xDFFF))
    {
        return {};
    }
    if (chCodepoint <= 0xFFFF)
    {
        return std::wstring(1, static_cast<wchar_t>(chCodepoint));
    }
    chCodepoint -= 0x10000;
    std::wstring sResult;
    sResult.push_back(static_cast<wchar_t>(0xD800 + ((chCodepoint >> 10) & 0x3FF)));
    sResult.push_back(static_cast<wchar_t>(0xDC00 + (chCodepoint & 0x3FF)));
    return sResult;
}

bool NeedsCjkFont(char32_t chCodepoint) noexcept
{
    return (chCodepoint >= 0x2E80 && chCodepoint <= 0x4DBF) || (chCodepoint >= 0x4E00 && chCodepoint <= 0x9FFF) ||
           (chCodepoint >= 0x3040 && chCodepoint <= 0x30FF) || (chCodepoint >= 0xAC00 && chCodepoint <= 0xD7AF) ||
           (chCodepoint >= 0xF900 && chCodepoint <= 0xFAFF) || (chCodepoint >= 0xFF00 && chCodepoint <= 0xFFEF);
}

COLORREF IndexedColor(std::uint8_t nIndex)
{
    static constexpr std::array<COLORREF, 16> arColors = {
        RGB(0, 0, 0),
        RGB(205, 49, 49),
        RGB(13, 188, 121),
        RGB(229, 229, 16),
        RGB(36, 114, 200),
        RGB(188, 63, 188),
        RGB(17, 168, 205),
        RGB(229, 229, 229),
        RGB(102, 102, 102),
        RGB(241, 76, 76),
        RGB(35, 209, 139),
        RGB(245, 245, 67),
        RGB(59, 142, 234),
        RGB(214, 112, 214),
        RGB(41, 184, 219),
        RGB(255, 255, 255),
    };
    if (nIndex < arColors.size())
    {
        return arColors[nIndex];
    }
    if (nIndex < 232)
    {
        const int nValue = nIndex - 16;
        const int nRed = nValue / 36;
        const int nGreen = (nValue / 6) % 6;
        const int nBlue = nValue % 6;
        const auto tChannel = [](int nComponent)
        {
            return nComponent == 0 ? 0 : 55 + nComponent * 40;
        };
        return RGB(tChannel(nRed), tChannel(nGreen), tChannel(nBlue));
    }
    const int nGray = 8 + (nIndex - 232) * 10;
    return RGB(nGray, nGray, nGray);
}

COLORREF ResolveColor(const terminal::TerminalColor &tColor, COLORREF tDefaultColor)
{
    switch (tColor.kind)
    {
    case terminal::TerminalColor::Kind::Indexed:
        return IndexedColor(tColor.index);
    case terminal::TerminalColor::Kind::Rgb:
        return RGB(tColor.red, tColor.green, tColor.blue);
    case terminal::TerminalColor::Kind::Default:
    default:
        return tDefaultColor;
    }
}

std::optional<std::string> DecodeBase64(std::string_view sEncoded)
{
    if (sEncoded.empty() || sEncoded.size() > 64 * 1024)
    {
        return std::nullopt;
    }
    static constexpr std::string_view sAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string sResult;
    sResult.reserve(sEncoded.size() * 3 / 4);
    std::uint32_t nAccumulator = 0;
    int nBits = 0;
    bool bPadding = false;
    for (const unsigned char nCharacter : sEncoded)
    {
        if (nCharacter == '=')
        {
            bPadding = true;
            continue;
        }
        if (nCharacter == '\r' || nCharacter == '\n' || nCharacter == ' ' || nCharacter == '\t')
        {
            continue;
        }
        if (bPadding)
        {
            return std::nullopt;
        }
        const std::size_t nPosition = sAlphabet.find(nCharacter);
        if (nPosition == std::string_view::npos)
        {
            return std::nullopt;
        }
        nAccumulator = (nAccumulator << 6) | static_cast<std::uint32_t>(nPosition);
        nBits += 6;
        if (nBits >= 8)
        {
            nBits -= 8;
            sResult.push_back(static_cast<char>((nAccumulator >> nBits) & 0xFF));
        }
    }
    return sResult;
}

bool WriteUtf8Clipboard(HWND hOwner, std::string_view sUtf8)
{
    if (sUtf8.empty())
    {
        return false;
    }
    const int length =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sUtf8.data(), static_cast<int>(sUtf8.size()), nullptr, 0);
    if (length <= 0)
    {
        return false;
    }
    std::wstring sWide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, sUtf8.data(), static_cast<int>(sUtf8.size()), sWide.data(), length);
    if (!OpenClipboard(hOwner))
    {
        return false;
    }
    EmptyClipboard();
    const SIZE_T tBytes = (sWide.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMemory = GlobalAlloc(GMEM_MOVEABLE, tBytes);
    if (!hMemory)
    {
        CloseClipboard();
        return false;
    }
    void *pDestination = GlobalLock(hMemory);
    if (!pDestination)
    {
        GlobalFree(hMemory);
        CloseClipboard();
        return false;
    }
    memcpy(pDestination, sWide.c_str(), tBytes);
    GlobalUnlock(hMemory);
    if (!SetClipboardData(CF_UNICODETEXT, hMemory))
    {
        GlobalFree(hMemory);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

// 每个UI线程共享一个低优先级timer。所有窗口（含拖出的独立窗口）轮转消费，
// 一轮有16KiB硬字节预算与约4ms软时间片，末片/回调不可抢占。窗口只以弱标记注册。
class CTerminalFeedScheduler final
{
public:
    static CTerminalFeedScheduler &Current()
    {
        static thread_local CTerminalFeedScheduler tScheduler;
        return tScheduler;
    }
    bool Register(HWND hWindow, std::weak_ptr<int> lifetime) noexcept
    {
        try
        {
            m_arEntries.push_back({hWindow, std::move(lifetime), false});
            return true;
        }
        catch (...)
        {
            return false;
        }
    }
    bool Request(HWND hWindow) noexcept
    {
        const auto tFound = std::ranges::find(m_arEntries, hWindow, &TEntry::m_hWindow);
        if (tFound == m_arEntries.end())
        {
            return false;
        }
        tFound->m_bPending = true;
        return Arm();
    }
    void Complete(HWND hWindow) noexcept
    {
        const auto tFound = std::ranges::find(m_arEntries, hWindow, &TEntry::m_hWindow);
        if (tFound != m_arEntries.end())
        {
            tFound->m_bPending = false;
        }
        StopIfIdle();
    }
    void Remove(HWND hWindow) noexcept
    {
        const auto tFound = std::ranges::find(m_arEntries, hWindow, &TEntry::m_hWindow);
        if (tFound != m_arEntries.end())
        {
            const auto tAt = static_cast<std::size_t>(tFound - m_arEntries.begin());
            if (tAt < m_nCursor && m_nCursor)
            {
                --m_nCursor;
            }
            m_arEntries.erase(tFound);
        }
        if (m_arEntries.empty())
        {
            // 不为后来打开的终端保留旧窗口注册表容量。
            std::vector<TEntry>{}.swap(m_arEntries);
            m_nCursor = 0;
        }
        StopIfIdle();
    }
    TerminalFeedSchedulingStatistics Statistics() const noexcept
    {
        return {m_nDispatches, m_nChunks, m_nMaximumBytes, m_arEntries.size(), m_tTimer != 0};
    }

private:
    struct TEntry
    {
        // 注册只借用 HWND 与存活标记，不拥有窗口；派发前必须检查 m_pLifetime。
        HWND m_hWindow{};
        std::weak_ptr<int> m_pLifetime;
        bool m_bPending{};
    };
    std::vector<TEntry> m_arEntries;
    std::size_t m_nCursor{};
    UINT_PTR m_tTimer{};
    ULONGLONG m_tDue{};
    bool m_bRunning{};
    std::uint64_t m_nDispatches{};
    std::uint64_t m_nChunks{};
    std::size_t m_nMaximumBytes{};

    bool Arm() noexcept
    {
        if (!m_tTimer)
        {
            m_tTimer = SetTimer(nullptr, 0, nKFeedContinueMs, Tick);
            m_tDue = GetTickCount64() + nKFeedContinueMs;
        }
        return m_tTimer != 0;
    }
    void StopIfIdle() noexcept
    {
        if (std::ranges::none_of(m_arEntries,
                                 [](const auto &tE)
                                 {
                                     return tE.m_bPending;
                                 }) &&
            m_tTimer)
        {
            KillTimer(nullptr, m_tTimer);
            m_tTimer = 0;
        }
    }
    static void CALLBACK Tick(HWND, UINT, UINT_PTR tId, DWORD)
    {
        Current().Run(tId);
    }
    void Run(UINT_PTR tId) noexcept
    {
        // KillTimer不撤销已生成消息；即使系统复用ID，也不能提前运行新一轮。
        if (!m_tTimer || m_tTimer != tId || m_bRunning || GetTickCount64() < m_tDue)
        {
            return;
        }
        m_bRunning = true;
        const auto tDeadline = std::chrono::steady_clock::now() + tKFeedSliceTime;
        const auto tLimit = m_arEntries.size() * 2;
        std::size_t bytes{}, visited{};
        ++m_nDispatches;
        while (!m_arEntries.empty() && visited++ < tLimit &&
               bytes + terminal::TerminalOutputQueue::kParseBytes <= nKFeedSliceBytes &&
               std::chrono::steady_clock::now() < tDeadline)
        {
            m_nCursor %= m_arEntries.size();
            const auto tEntry = m_arEntries[m_nCursor++];
            if (!tEntry.m_bPending)
            {
                continue;
            }
            if (tEntry.m_pLifetime.expired())
            {
                Complete(tEntry.m_hWindow);
                continue;
            }
            // 消费前摘掉ready；FinishProcessingFeeds按剩余输出重新挂入，不递归派发。
            const auto tCurrent = std::ranges::find(m_arEntries, tEntry.m_hWindow, &TEntry::m_hWindow);
            if (tCurrent != m_arEntries.end())
            {
                tCurrent->m_bPending = false;
            }
            const auto tTake = [&]
            {
                if (tEntry.m_pLifetime.expired())
                {
                    return;
                }
                bytes += static_cast<std::size_t>(SendMessageW(tEntry.m_hWindow, nKScheduledFeedMessage, 0, 0));
                ++m_nChunks;
            };
            tTake();
            // 可见窗格可多取一小片，但每次仍回到轮转表，后台ANSI/协议解析不被省略。
            if (!tEntry.m_pLifetime.expired() && IsWindowVisible(tEntry.m_hWindow) &&
                bytes + terminal::TerminalOutputQueue::kParseBytes <= nKFeedSliceBytes &&
                std::chrono::steady_clock::now() < tDeadline)
            {
                tTake();
            }
        }
        m_nMaximumBytes = (std::max)(m_nMaximumBytes, bytes);
        m_bRunning = false;
        if (m_tTimer == tId)
        {
            m_tDue = 0; // 只过滤新timer的迟到旧消息，不把固定timer无意降为隔次运行。
        }
        StopIfIdle();
    }
};

} // namespace

// 控件模型和 GDI/DirectWrite 资源只由 m_nUiThread 对应的 UI 线程修改。
// Feed 可跨线程调用，但只把字节复制进有界 m_tOutput 队列并合并唤醒；UI 批量消费后
// 再解析和重绘，避免每个网络包触发一次 WM_PAINT。回滚中输入会主动回到底部。
struct TerminalControl::Impl
{
    struct TextPoint
    {
        std::size_t m_nLine{};
        std::size_t m_nColumn{};
        friend bool operator==(const TextPoint &, const TextPoint &) = default;
    };

    // 终端队列同时承载内部 UTF-8 提示和远端传输字节。远端数据在入队时记录
    // 当前会话编码，确保编码切换前已到达的数据仍按旧编码顺序解码。
    using FeedKind = terminal::TerminalOutputQueue::Kind;
    using PendingFeed = terminal::TerminalOutputQueue::Item;

    struct TOsc52WaitingControl
    {
        // 仅借用控件，不能延长其生命周期；解引用 m_pOwner 前必须确认 m_pLifetime 尚未失效。
        Impl *m_pOwner;
        std::weak_ptr<int> m_pLifetime;

        TOsc52WaitingControl() noexcept : m_pOwner(nullptr)
        {
        }

        TOsc52WaitingControl(Impl *pOwner, std::weak_ptr<int> tLifetime) noexcept
            : m_pOwner(pOwner), m_pLifetime(std::move(tLifetime))
        {
        }
    };
    // 一个 UI 线程只运行一个剪贴板确认；不同终端也不能借模态循环嵌套确认框。
    // 候补宿主同样有界且不持有控件所有权，关闭终端后弱标记会使其自动失效。
    inline static thread_local bool bAnyOsc52ConfirmationActive{};
    inline static thread_local std::array<TOsc52WaitingControl, nKMaximumPendingOsc52Requests> arOsc52WaitingControls;

    HINSTANCE m_hInstance{};
    HWND m_hHwnd{};
    DWORD m_nUiThread{};
    struct TFontSet
    {
        UINT m_nDpi{};
        int m_nWidth{};
        int m_nHeight{};
        HFONT m_hFont{};
        HFONT m_hCjkFont{};
        IDWriteTextFormat *m_pMonoFormats[2]{};
        IDWriteTextFormat *m_pCjkFormats[2]{};

        ~TFontSet()
        {
            for (auto *pFormat : {m_pMonoFormats[0], m_pMonoFormats[1], m_pCjkFormats[0], m_pCjkFormats[1]})
            {
                if (pFormat)
                {
                    pFormat->Release();
                }
            }
            DeleteObject(m_hFont);
            DeleteObject(m_hCjkFont);
        }
    };
    std::shared_ptr<TFontSet> m_pFonts;
    HDC m_hBufferDc{};
    HBITMAP m_hBufferBitmap{};
    HBITMAP m_hBufferPreviousBitmap{};
    int m_nBufferWidth{};
    int m_nBufferHeight{};
    // 内容变化与窗口暴露分开记账：有效位图重新显示只需贴回，不再重排相同字符。
    RECT m_tBufferDamage{};
    bool m_bFullBufferDamage{true};
    bool m_bFeedTimerArmed{};
    bool m_bFeedOverflowReported{};
    std::chrono::steady_clock::time_point m_tHiddenBufferDeadline{};
    int m_nCellWidth{8};
    int m_nCellHeight{16};
    terminal::DefaultTerminalModel m_tModel{24, 80};
    terminal::ClientCommandTracker m_tCommandTracker;
    bool m_bClientCompletionEnabled{};
    bool m_bProcessingTransportOutput{};
    bool m_bDirectoryReportSourceTainted{};
    bool m_bClientRequiresRemoteLine{};
    std::function<void(std::string)> m_sSubmittedCommand;
    std::function<void(terminal::SubmittedClientCommand)> m_tSubmittedCommandContext;
    std::uint64_t m_nModelGeneration{};
    unsigned m_nCompletionUtf8Remaining{};
    InputEnqueueCallback m_tInputCallback;
    ResizeCallback m_tResizeCallback;
    std::function<void()> m_tTransportEncodingCallback;
    std::function<void(std::uint64_t)> m_nCompletionQuery;
    std::uint64_t m_nCompletionRevision{};
    std::uint64_t m_nSuggestionRevision{};
    std::optional<storage::SensitiveOperationScope> m_tCompletionSensitive;
    std::wstring m_sCompletionSuffix;
    CompletionAcceptCallback m_tCompletionAccept;
    CompletionRejectCallback m_tCompletionReject;
    std::vector<CompletionSuggestion> m_arCompletionCandidates;
    std::size_t m_nCompletionSelected{};
    bool m_bCompletionListOpen{};
    terminal::ClientCompletionReason m_tCompletionLastReason{terminal::ClientCompletionReason::Suspended};
    terminal::CursorPosition m_tSuggestionCursor;
    bool m_bImeComposing{};
    std::optional<std::pair<std::size_t, std::size_t>> m_nPendingPtyResize;
    unsigned m_nHostMoveDepth{};
    bool m_bHostMoveRestoreFocus{};
    bool m_bHostMoveDpiPending{};
    UINT m_nFontDpi{};
    std::uint64_t m_nHostMoveRevision{};
    Osc52PromptCallback m_tOsc52Callback;
    // OSC 事件来自模型的同步回调；确认框必须等整批 feed 返回后才能打开，不能在
    // fallback/libvterm 尚未依序消费完字节时泵消息。远端洪泛只丢请求，不丢终端流。
    // 极少使用且最多四项；vector 空态不预分配 deque 的块/映射，耗尽后立即归还容量。
    std::vector<terminal::TerminalEvent> m_arPendingOsc52;
    std::size_t m_nPendingOsc52Bytes{};
    bool m_bOsc52ConfirmationPosted{};
    bool m_bOsc52ConfirmationActive{};
    bool m_bOsc52WaitingForConfirmation{};
    bool m_bProcessingFeeds{};
    std::shared_ptr<int> m_pWindowLifetime{std::make_shared<int>(0)};
    std::size_t m_nViewOffset{};
    bool m_bSelecting{};
    // 选区端点采用“包含首尾单元格”的模型。单字符选区的两个端点相同，因此需要单独
    // 记录鼠标是否真的发生过拖动，避免把普通单击误画成一个字符的选区。
    bool m_bSelectionHasExtent{};
    std::uint64_t m_nSelectionHistoryRevision{};
    POINT m_tSelectionAnchorPixel{};
    std::optional<TextPoint> m_tSelectionStart;
    std::optional<TextPoint> m_tSelectionEnd;
    detail::CFindBar m_tFindBar;
    std::wstring m_sLastFindQuery;
    bool m_bLastFindCase{};
    bool m_bSuppressFindEscape{};
    bool m_bSuppressFindCharacter{};
    // TranslateMessage可在多次KEYDOWN之后才派发CHAR；不能用一个被覆盖的字符闩锁。
    std::uint32_t m_nPendingCopyCharacters{};
    std::uint32_t m_nPendingPasteCharacters{};
    bool m_bRemoteLeftDown{};
    std::optional<std::pair<std::size_t, std::size_t>> m_nLastRemoteMouseCell;
    wchar_t m_chPendingHighSurrogate{};
    terminal::TerminalSessionCodec m_tOutputCodec;
    terminal::TerminalSessionCodec m_tInputCodec;
    terminal::TerminalOutputQueue m_tOutput;

    Impl()
    {
        m_tModel.set_event_callback(
            [this](const terminal::TerminalEvent &tEvent)
            {
                OnTerminalEvent(tEvent);
            });
    }

    ~Impl()
    {
        if (!m_sCompletionSuffix.empty())
        {
            SecureZeroMemory(m_sCompletionSuffix.data(), m_sCompletionSuffix.size() * sizeof(wchar_t));
        }
        ReleaseBackBuffer();
    }

    bool HasPendingFeeds() const noexcept
    {
        return m_tOutput.pending();
    }

    bool CompletionAllowed() const noexcept
    {
        return m_hHwnd && !m_nHostMoveDepth && IsWindowVisible(m_hHwnd) && GetFocus() == m_hHwnd && !m_bImeComposing &&
               !m_chPendingHighSurrogate && !m_bSelecting && !m_bSelectionHasExtent && m_nViewOffset == 0 &&
               !m_tFindBar.Visible() && !State().alternate_screen_active() &&
               State().mouse_mode() == terminal::MouseMode::None && !m_nPendingPtyResize &&
               !State().control_sequence_incomplete() && !m_nCompletionUtf8Remaining &&
               !m_tOutputCodec.has_pending_input() && !HasPendingFeeds() &&
               (!m_bClientCompletionEnabled || !m_bClientRequiresRemoteLine);
    }

    // 只擦除覆盖层所在行，不重建画布。输入/视图状态的代次变化会使迟到查询失效；
    // 普通输出只清除显示层，不产生新的输入查询，避免 Readline 重绘导致查询循环。
    void ClearCompletion(bool bAdvance = true)
    {
        const auto tPopup = CompletionPopupBounds();
        if (m_hHwnd)
        {
            KillTimer(m_hHwnd, tKCompletionExpiryTimerId);
        }
        if (m_hHwnd && bAdvance)
        {
            KillTimer(m_hHwnd, tKCompletionTimerId);
        }
        if (bAdvance)
        {
            ++m_nCompletionRevision;
        }
        m_tCompletionAccept = {};
        m_tCompletionReject = {};
        m_arCompletionCandidates.clear();
        m_nCompletionSelected = 0;
        m_bCompletionListOpen = false;
        if (m_hHwnd && tPopup.bottom > tPopup.top)
        {
            InvalidateContent(&tPopup, FALSE);
        }
        if (m_sCompletionSuffix.empty())
        {
            return;
        }
        SecureZeroMemory(m_sCompletionSuffix.data(), m_sCompletionSuffix.size() * sizeof(wchar_t));
        m_sCompletionSuffix.clear();
        m_tCompletionSensitive.reset();
        RECT tRow{0,
                  static_cast<LONG>(m_tSuggestionCursor.row * m_nCellHeight),
                  static_cast<LONG>(ColumnCount() * m_nCellWidth),
                  static_cast<LONG>((m_tSuggestionCursor.row + 1) * m_nCellHeight)};
        if (m_hHwnd)
        {
            InvalidateContent(&tRow, FALSE);
        }
    }

    void ScheduleCompletion()
    {
        if (m_hHwnd)
        {
            KillTimer(m_hHwnd, tKCompletionTimerId);
        }
        if (m_nCompletionQuery && CompletionAllowed())
        {
            SetTimer(m_hHwnd, tKCompletionTimerId, nKCompletionDelayMs, nullptr);
        }
    }

    void ArmCompletionExpiry()
    {
        KillTimer(m_hHwnd, tKCompletionExpiryTimerId);
        std::chrono::steady_clock::time_point tExpiry{};
        for (const auto &tCandidate : m_arCompletionCandidates)
        {
            if (tCandidate.expires_at != std::chrono::steady_clock::time_point{} &&
                (tExpiry == std::chrono::steady_clock::time_point{} || tCandidate.expires_at < tExpiry))
            {
                tExpiry = tCandidate.expires_at;
            }
        }
        if (tExpiry != std::chrono::steady_clock::time_point{})
        {
            const auto tRemaining =
                std::chrono::ceil<std::chrono::milliseconds>(tExpiry - std::chrono::steady_clock::now());
            SetTimer(m_hHwnd,
                     tKCompletionExpiryTimerId,
                     static_cast<UINT>((std::clamp)(tRemaining.count(), 1LL, 60000LL)),
                     nullptr);
        }
    }

    void ExpireCompletionCandidates()
    {
        const auto tNow = std::chrono::steady_clock::now();
        const auto tExpired = [tNow](const auto &tCandidate)
        {
            return tCandidate.expires_at != std::chrono::steady_clock::time_point{} && tNow >= tCandidate.expires_at;
        };
        // KillTimer 不移除排队消息：旧消息不能清理新批次，也不能改变它的选择。
        if (!std::ranges::any_of(m_arCompletionCandidates, tExpired))
        {
            return;
        }
        const auto tOldPopup = CompletionPopupBounds();
        auto tSelectedSuffix = m_sCompletionSuffix;
        TTemporaryTextWiper tWipe{tSelectedSuffix};
        std::erase_if(m_arCompletionCandidates, tExpired);
        if (m_arCompletionCandidates.empty())
        {
            ClearCompletion(false);
        }
        else
        {
            const auto tSelected =
                std::ranges::find(m_arCompletionCandidates, tSelectedSuffix, &CompletionSuggestion::suffix);
            SelectCompletionCandidate(tSelected == m_arCompletionCandidates.end()
                                          ? 0
                                          : static_cast<std::size_t>(tSelected - m_arCompletionCandidates.begin()));
            ArmCompletionExpiry();
        }
        if (tOldPopup.bottom > tOldPopup.top)
        {
            InvalidateContent(&tOldPopup, FALSE);
        }
    }

    terminal::ClientCompletionReason CompletionReason() const noexcept
    {
        if (!m_bClientCompletionEnabled)
        {
            return terminal::ClientCompletionReason::Suspended;
        }
        if (m_nCompletionUtf8Remaining || m_tOutputCodec.has_pending_input() || State().control_sequence_incomplete())
        {
            return terminal::ClientCompletionReason::IncompleteOutput;
        }
        if (m_bClientRequiresRemoteLine)
        {
            return terminal::ClientCompletionReason::InternalOutput;
        }
        return m_tCommandTracker.reason();
    }

    void ReportCompletionReason() noexcept
    {
        const auto tReason = CompletionReason();
        if (!m_bClientCompletionEnabled || tReason == m_tCompletionLastReason)
        {
            return;
        }
        m_tCompletionLastReason = tReason;
        // 只记录固定原因标识，不输出命令、目录、账号或候选内容。
#if !defined(NDEBUG) || SLINK_ENABLE_PERF_TRACE
        core::LogInfo("SLink completion: {}", terminal::ClientCompletionReasonName(tReason));
#endif
    }

    bool SuggestionFits(std::wstring_view sSuffix) const
    {
        const auto tWidth = terminal::InlineSuggestionColumns(sSuffix);
        const auto tCursor = m_tModel.cursor();
        if (!tWidth || !tCursor.visible || tCursor.column >= ColumnCount() || *tWidth >= ColumnCount() - tCursor.column)
        {
            return false;
        }
        const auto *pLine = LineAt(ViewStart() + tCursor.row);
        if (!pLine || pLine->wrapped || pLine->continuation || tCursor.column + *tWidth > pLine->cells.size())
        {
            return false;
        }
        for (auto tColumn = tCursor.column; tColumn < tCursor.column + *tWidth; ++tColumn)
        {
            const auto &tCell = pLine->cells[tColumn];
            if (tCell.width != 1 || (tCell.codepoint != U' ' && tCell.codepoint != 0))
            {
                return false;
            }
        }
        return true;
    }

    bool HasVisibleSuggestion() const
    {
        const auto tCursor = m_tModel.cursor();
        if (m_nCompletionSelected < m_arCompletionCandidates.size())
        {
            const auto tExpiry = m_arCompletionCandidates[m_nCompletionSelected].expires_at;
            if (tExpiry != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() >= tExpiry)
            {
                return false;
            }
        }
        return !m_sCompletionSuffix.empty() && CompletionAllowed() && m_nSuggestionRevision == m_nCompletionRevision &&
               tCursor.row == m_tSuggestionCursor.row && tCursor.column == m_tSuggestionCursor.column &&
               SuggestionFits(m_sCompletionSuffix);
    }

    int CompletionScale(int nValue) const noexcept
    {
        return detail::ScaleForDpi(nValue, GetDpiForWindow(m_hHwnd));
    }

    RECT CompletionPopupBounds() const noexcept
    {
        if (!m_hHwnd || !m_bCompletionListOpen || m_arCompletionCandidates.empty())
        {
            return {};
        }
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const auto tWidth = (std::min)(tClient.right, static_cast<LONG>(CompletionScale(360)));
        const auto tHeight = static_cast<LONG>(m_arCompletionCandidates.size()) * CompletionRowHeight();
        if (tClient.right <= 0 || tClient.bottom < tHeight)
        {
            return {}; // 极矮窗口只保留灰字，不越过终端边界。
        }
        const auto tX =
            (std::clamp)(static_cast<LONG>(m_tSuggestionCursor.column * m_nCellWidth), 0L, tClient.right - tWidth);
        auto tY = static_cast<LONG>((m_tSuggestionCursor.row + 1) * m_nCellHeight);
        if (tY + tHeight > tClient.bottom)
        {
            tY = (std::max)(0L, static_cast<LONG>(m_tSuggestionCursor.row * m_nCellHeight) - tHeight);
        }
        return {tX, tY, tX + tWidth, tY + tHeight};
    }

    int CompletionRowHeight() const noexcept
    {
        return (std::max)(m_nCellHeight, CompletionScale(24));
    }

    void DrawCompletionList()
    {
        const auto tBounds = CompletionPopupBounds();
        if (!HasVisibleSuggestion() || tBounds.bottom <= tBounds.top)
        {
            return;
        }
        const auto tSaved = SaveDC(m_hBufferDc);
        const auto tBackground = CreateSolidBrush(theme::IsDark() ? RGB(29, 30, 32) : RGB(248, 248, 248));
        const auto tSelected = CreateSolidBrush(theme::IsDark() ? RGB(53, 57, 63) : RGB(224, 230, 236));
        const auto tPen = CreatePen(PS_SOLID, 1, theme::IsDark() ? RGB(68, 70, 73) : RGB(200, 202, 205));
        SelectObject(m_hBufferDc, tBackground);
        SelectObject(m_hBufferDc, tPen);
        RoundRect(m_hBufferDc,
                  tBounds.left,
                  tBounds.top,
                  tBounds.right,
                  tBounds.bottom,
                  CompletionScale(6),
                  CompletionScale(6));
        IntersectClipRect(m_hBufferDc, tBounds.left + 1, tBounds.top + 1, tBounds.right - 1, tBounds.bottom - 1);
        SelectObject(m_hBufferDc, m_pFonts->m_hFont);
        SetBkMode(m_hBufferDc, TRANSPARENT);
        SetTextColor(m_hBufferDc, TerminalForeground());
        for (std::size_t nIndex = 0; nIndex < m_arCompletionCandidates.size(); ++nIndex)
        {
            RECT tRow{tBounds.left + 1,
                      tBounds.top + static_cast<LONG>(nIndex) * CompletionRowHeight(),
                      tBounds.right - 1,
                      tBounds.top + static_cast<LONG>(nIndex + 1) * CompletionRowHeight()};
            if (nIndex == m_nCompletionSelected)
            {
                FillRect(m_hBufferDc, &tRow, tSelected);
            }
            tRow.left += CompletionScale(8);
            tRow.right -= CompletionScale(8);
            const auto &tText = m_arCompletionCandidates[nIndex].suffix;
            DrawTextW(m_hBufferDc,
                      tText.data(),
                      static_cast<int>(tText.size()),
                      &tRow,
                      DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        RestoreDC(m_hBufferDc, tSaved);
        DeleteObject(tPen);
        DeleteObject(tSelected);
        DeleteObject(tBackground);
    }

    void SelectCompletionCandidate(std::size_t nIndex)
    {
        if (nIndex >= m_arCompletionCandidates.size())
        {
            return;
        }
        // 先完成可能失败的复制，再替换当前候选，避免留下半个接受入口。
        auto tSuffix = m_arCompletionCandidates[nIndex].suffix;
        TTemporaryTextWiper tWipe{tSuffix};
        auto tAccept = m_arCompletionCandidates[nIndex].accept;
        auto tReject = m_arCompletionCandidates[nIndex].reject;
        if (!m_sCompletionSuffix.empty())
        {
            SecureZeroMemory(m_sCompletionSuffix.data(), m_sCompletionSuffix.size() * sizeof(wchar_t));
        }
        m_sCompletionSuffix.swap(tSuffix);
        m_tCompletionAccept = std::move(tAccept);
        m_tCompletionReject = std::move(tReject);
        m_nCompletionSelected = nIndex;
        RECT tRow{0,
                  static_cast<LONG>(m_tSuggestionCursor.row * m_nCellHeight),
                  static_cast<LONG>(ColumnCount() * m_nCellWidth),
                  static_cast<LONG>((m_tSuggestionCursor.row + 1) * m_nCellHeight)};
        InvalidateContent(&tRow, FALSE);
        const auto tPopup = CompletionPopupBounds();
        InvalidateContent(&tPopup, FALSE);
    }

    bool AcceptCompletion() noexcept
    {
        const std::weak_ptr<int> lifetime = m_pWindowLifetime;
        try
        {
            ProcessPendingFeeds();
            if (lifetime.expired())
            {
                return true;
            }
            if (!HasVisibleSuggestion())
            {
                return false;
            }
            storage::SensitiveOperationScope tSensitive;
            auto tAccept = std::move(m_tCompletionAccept);
            const auto tRevision = m_nSuggestionRevision;
            ClearCompletion(false);
            const bool bAccepted = tAccept && tAccept(tRevision);
            if (lifetime.expired())
            {
                return true;
            }
            if (bAccepted)
            {
                ClearCompletion();
                return true;
            }
        }
        catch (...)
        {
            if (lifetime.expired())
            {
                return true;
            }
            // 回调可能已经入队；异常只能吞掉按键，不能再补发方向键。
            m_tCommandTracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
            ClearCompletion();
            core::LogWarn(L"SLink: completion acceptance was suspended.\n");
            return true;
        }
        return false;
    }

    void DrawCompletion(ID2D1DCRenderTarget *pTarget, ID2D1SolidColorBrush *pBrush)
    {
        if (!HasVisibleSuggestion())
        {
            return;
        }
        const COLORREF tColor = theme::IsDark() ? RGB(127, 130, 135) : RGB(122, 125, 129);
        pBrush->SetColor(
            D2D1::ColorF(GetRValue(tColor) / 255.0F, GetGValue(tColor) / 255.0F, GetBValue(tColor) / 255.0F));
        auto tColumn = m_tSuggestionCursor.column;
        for (const auto tCh : m_sCompletionSuffix)
        {
            const auto tWidth = *terminal::InlineSuggestionColumns(std::wstring_view(&tCh, 1));
            const auto tRect = D2D1::RectF(static_cast<float>(tColumn * m_nCellWidth),
                                           static_cast<float>(m_tSuggestionCursor.row * m_nCellHeight),
                                           static_cast<float>((tColumn + tWidth) * m_nCellWidth),
                                           static_cast<float>((m_tSuggestionCursor.row + 1) * m_nCellHeight));
            pTarget->DrawTextW(&tCh,
                               1,
                               tWidth == 2 ? m_pFonts->m_pCjkFormats[0] : m_pFonts->m_pMonoFormats[0],
                               tRect,
                               pBrush,
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
            tColumn += tWidth;
        }
    }

    void DrawCompletionGdi()
    {
        if (!HasVisibleSuggestion())
        {
            return;
        }
        SetTextColor(m_hBufferDc, theme::IsDark() ? RGB(127, 130, 135) : RGB(122, 125, 129));
        SetBkMode(m_hBufferDc, TRANSPARENT);
        auto tColumn = m_tSuggestionCursor.column;
        for (const auto tCh : m_sCompletionSuffix)
        {
            const auto tWidth = *terminal::InlineSuggestionColumns(std::wstring_view(&tCh, 1));
            const auto tPrevious = SelectObject(m_hBufferDc, tWidth == 2 ? m_pFonts->m_hCjkFont : m_pFonts->m_hFont);
            const RECT tRect{static_cast<LONG>(tColumn * m_nCellWidth),
                             static_cast<LONG>(m_tSuggestionCursor.row * m_nCellHeight),
                             static_cast<LONG>((tColumn + tWidth) * m_nCellWidth),
                             static_cast<LONG>((m_tSuggestionCursor.row + 1) * m_nCellHeight)};
            ExtTextOutW(m_hBufferDc, tRect.left, tRect.top, ETO_CLIPPED, &tRect, &tCh, 1, nullptr);
            SelectObject(m_hBufferDc, tPrevious);
            tColumn += tWidth;
        }
    }

    void InvalidateContent(const RECT *pDirty = nullptr, BOOL bErase = FALSE) noexcept
    {
        if (!pDirty)
        {
            m_bFullBufferDamage = true;
        }
        else if (!m_bFullBufferDamage)
        {
            UnionRect(&m_tBufferDamage, &m_tBufferDamage, pDirty);
        }
        ::InvalidateRect(m_hHwnd, pDirty, bErase);
    }

    void InvalidateCursor() noexcept
    {
        const auto tCursor = m_tModel.cursor();
        const RECT tRow{0,
                        static_cast<LONG>(tCursor.row * m_nCellHeight),
                        static_cast<LONG>(ColumnCount() * m_nCellWidth),
                        static_cast<LONG>((tCursor.row + 1) * m_nCellHeight)};
        InvalidateContent(&tRow);
    }

    void ReleaseBackBuffer() noexcept
    {
        m_bFullBufferDamage = true;
        m_tBufferDamage = {};
        if (m_hHwnd)
        {
            KillTimer(m_hHwnd, tKHiddenBufferTimerId);
        }
        m_tHiddenBufferDeadline = {};
        if (m_hBufferDc && m_hBufferPreviousBitmap)
        {
            SelectObject(m_hBufferDc, m_hBufferPreviousBitmap);
        }
        if (m_hBufferBitmap)
        {
            DeleteObject(m_hBufferBitmap);
        }
        if (m_hBufferDc)
        {
            DeleteDC(m_hBufferDc);
        }
        m_hBufferDc = nullptr;
        m_hBufferBitmap = nullptr;
        m_hBufferPreviousBitmap = nullptr;
        m_nBufferWidth = 0;
        m_nBufferHeight = 0;
    }

    void ScheduleOsc52Confirmation() noexcept
    {
        if (!m_hHwnd || m_nHostMoveDepth || m_bProcessingFeeds || m_bOsc52ConfirmationActive ||
            m_bOsc52ConfirmationPosted || m_arPendingOsc52.empty())
        {
            return;
        }
        if (bAnyOsc52ConfirmationActive)
        {
            if (m_bOsc52WaitingForConfirmation)
            {
                return;
            }
            std::size_t nCount{};
            for (std::size_t nIndex = 0; nIndex < arOsc52WaitingControls.size(); ++nIndex)
            {
                auto &tWaiting = arOsc52WaitingControls[nIndex];
                if (!tWaiting.m_pOwner || tWaiting.m_pLifetime.expired())
                {
                    continue;
                }
                if (nCount != nIndex)
                {
                    arOsc52WaitingControls[nCount] = std::move(tWaiting);
                }
                ++nCount;
            }
            for (std::size_t nIndex = nCount; nIndex < arOsc52WaitingControls.size(); ++nIndex)
            {
                arOsc52WaitingControls[nIndex] = {};
            }
            if (nCount == arOsc52WaitingControls.size())
            {
                std::vector<terminal::TerminalEvent>{}.swap(m_arPendingOsc52);
                m_nPendingOsc52Bytes = 0;
                return;
            }
            arOsc52WaitingControls[nCount] = {this, m_pWindowLifetime};
            m_bOsc52WaitingForConfirmation = true;
            return;
        }
        m_bOsc52ConfirmationPosted = PostMessageW(m_hHwnd, nKOsc52ConfirmationMessage, 0, 0) != FALSE;
        if (!m_bOsc52ConfirmationPosted)
        {
            // 资源耗尽时安全拒绝，不能让下一次无关输入突然弹出旧确认。
            std::vector<terminal::TerminalEvent>{}.swap(m_arPendingOsc52);
            m_nPendingOsc52Bytes = 0;
            core::LogWarn(L"SLink: clipboard confirmation notification was not accepted.\n");
        }
    }

    void FinishProcessingFeeds() noexcept
    {
        m_bProcessingFeeds = false;
        const bool bMoreFeeds = m_tOutput.Finish();
        if (bMoreFeeds && m_hHwnd)
        {
            if (!CTerminalFeedScheduler::Current().Request(m_hHwnd))
            {
                // 注册/timer资源不足时仍保留原来的有界timer兜底，不阻止新终端创建。
                m_bFeedTimerArmed = SetTimer(m_hHwnd, tKFeedContinueTimerId, nKFeedContinueMs, nullptr) != 0;
                if (!m_bFeedTimerArmed && !PostMessageW(m_hHwnd, nKFeedMessage, 0, 0))
                {
                    m_tOutput.NotificationFailed();
                }
            }
        }
        else
        {
            CTerminalFeedScheduler::Current().Complete(m_hHwnd);
            m_bFeedOverflowReported = false;
        }
        ScheduleOsc52Confirmation();
    }

    // 队列层只负责有界取片和原子记账，不调用解析器、绘制或任何外部回调。
    bool TakePendingFeed(PendingFeed &tItem, bool &bOverflow)
    {
        return m_tOutput.Take(tItem, bOverflow);
    }

    std::size_t ProcessPendingFeeds(bool bScheduled = false)
    {
        core::PerfScope tTiming("terminal_ui_output_slice");
        if (m_bProcessingFeeds)
        {
            return 0;
        }
        if (m_bFeedTimerArmed)
        {
            KillTimer(m_hHwnd, tKFeedContinueTimerId);
            m_bFeedTimerArmed = false;
        }
        m_bProcessingFeeds = true;
        struct TFeedScope
        {
            Impl *m_pSelf;
            std::weak_ptr<int> m_pLifetime;
            ~TFeedScope()
            {
                if (!m_pLifetime.expired())
                {
                    m_pSelf->FinishProcessingFeeds();
                }
            }
        } tScope{this, m_pWindowLifetime};
        const auto tTrackerBefore = m_tCommandTracker.revision();
        const auto tDeadline = std::chrono::steady_clock::now() + tKFeedSliceTime;
        std::size_t nConsumed{};
        unsigned nItems{};
        bool bProcessed{};
        const auto tByteBudget = bScheduled ? terminal::TerminalOutputQueue::kParseBytes : nKFeedSliceBytes;
        while (nItems < 32 && nConsumed < tByteBudget)
        {
            PendingFeed tItem;
            bool bOverflow{};
            const bool bHasItem = TakePendingFeed(tItem, bOverflow);
            nConsumed += tItem.bytes.size() - tItem.offset;
            if (!bHasItem && !bOverflow)
            {
                break;
            }
            bProcessed = true;
            ++nItems;
            if (bOverflow)
            {
                m_tCommandTracker.Suspend();
                m_bClientRequiresRemoteLine = true;
                m_nCompletionUtf8Remaining = 0;
                m_tOutputCodec.Reset();
                // 丢掉原始字节会破坏半条ANSI/OSC和多字节字符。CAN取消旧控制串，
                // 不清屏/不清历史；同一轮洪泛只提示一次，避免提示本身再次刷屏。
                FeedUtf8OnUiThread("\x18");
                if (tScope.m_pLifetime.expired())
                {
                    return nConsumed;
                }
                if (!m_bFeedOverflowReported)
                {
                    m_bFeedOverflowReported = true;
                    FeedUtf8OnUiThread("\r\n[SLink：终端输出过快，"
                                       "已丢弃最早的待绘制数据以限制内存占用。]\r\n");
                    if (tScope.m_pLifetime.expired())
                    {
                        return nConsumed;
                    }
                }
            }
            if (!bHasItem)
            {
                break;
            }
            if (tItem.kind == FeedKind::encoding_switch)
            {
                ClearCompletion();
                m_tCommandTracker.Suspend();
                m_nCompletionUtf8Remaining = 0;
                m_tModel.discard_incomplete_text();
                // SetEncoding 会清掉旧字符集未完成的尾部。事件与传输数据使用同一
                // 队列排序，因此切换不会反向影响已经到达的旧编码字节。
                m_tOutputCodec.SetEncoding(tItem.encoding);
                auto tCallback = m_tTransportEncodingCallback;
                if (tCallback)
                {
                    tCallback();
                }
                if (tScope.m_pLifetime.expired())
                {
                    return nConsumed;
                }
            }
            else
            {
                const auto tBytes = std::string_view(tItem.bytes).substr(tItem.offset);
                if (tItem.kind == FeedKind::utf8)
                {
                    FeedUtf8OnUiThread(tBytes);
                }
                else
                {
                    // 编码事件与字节保持原始顺序，即使跨多个时间片也不能串编码。
                    m_tOutputCodec.SetEncoding(tItem.encoding);
                    if (std::string sDecoded = m_tOutputCodec.DecodeTransport(tBytes); !sDecoded.empty())
                    {
                        FeedUtf8OnUiThread(sDecoded, true);
                    }
                }
            }
            if (tScope.m_pLifetime.expired())
            {
                return nConsumed;
            }
            if (std::chrono::steady_clock::now() >= tDeadline)
            {
                break;
            }
        }

        if (bProcessed && m_bClientCompletionEnabled && m_tCommandTracker.revision() != tTrackerBefore &&
            m_tCommandTracker.queryable())
        {
            ScheduleCompletion();
        }
        // 已累加真实damage，交给Windows合并WM_PAINT；不再每片强制UpdateWindow。
        return nConsumed;
    }

    void QueueEncodingSwitch(const terminal::TerminalEncoding tEncoding)
    {
        if (!m_hHwnd)
        {
            (void)m_tOutput.ChangeEncoding(tEncoding, false);
            return;
        }
        const bool bOnUiThread = GetCurrentThreadId() == m_nUiThread;
        const auto tAdmission = m_tOutput.ChangeEncoding(tEncoding);
        if (!tAdmission.accepted)
        {
            return;
        }
        if (bOnUiThread)
        {
            ProcessPendingFeeds();
            return;
        }
        if (tAdmission.notify && !PostMessageW(m_hHwnd, nKFeedMessage, 0, 0))
        {
            m_tOutput.NotificationFailed();
        }
    }

    void QueueFeed(const FeedKind tKind, const std::string_view sBytes)
    {
        if (!m_hHwnd || sBytes.empty())
        {
            return;
        }
        const bool bOnUiThread = GetCurrentThreadId() == m_nUiThread;
        terminal::TerminalOutputQueue::Admission tAdmission;
        try
        {
            tAdmission = m_tOutput.Push(tKind, sBytes);
        }
        catch (...)
        {
            // Push已在自己的临界区撤销半次入队并标记重同步。这里只补UI通知；
            // 不能再清队列，否则会擦掉锁释放后其它生产者成功入队的新输出。
            if (!PostMessageW(m_hHwnd, nKFeedMessage, 0, 0))
            {
                m_tOutput.NotificationFailed();
            }
            throw;
        }
        if (!tAdmission.accepted)
        {
            return;
        }
        if (bOnUiThread)
        {
            ProcessPendingFeeds();
            return;
        }
        if (tAdmission.notify && !PostMessageW(m_hHwnd, nKFeedMessage, 0, 0))
        {
            m_tOutput.NotificationFailed();
        }
    }

    void ApplyTheme()
    {
        ClearCompletion();
        m_tFindBar.ApplyTheme();
        ReleaseBackBuffer();
        InvalidateContent(nullptr, TRUE);
    }

    bool EnsureD2dResources()
    {
        if (!m_pFonts->m_pMonoFormats[0] || !m_pFonts->m_pCjkFormats[0])
        {
            RecreateDirectWriteFormats();
        }
        return m_pFonts->m_pMonoFormats[0] && m_pFonts->m_pCjkFormats[0];
    }

    void RecreateDirectWriteFormats()
    {
        IDWriteFactory *pDwriteFactory = detail::SharedDWriteFactory();
        if (!pDwriteFactory)
        {
            return;
        }
        for (IDWriteTextFormat *&tFormat : m_pFonts->m_pMonoFormats)
        {
            if (tFormat)
            {
                tFormat->Release();
                tFormat = nullptr;
            }
        }
        for (IDWriteTextFormat *&tFormat : m_pFonts->m_pCjkFormats)
        {
            if (tFormat)
            {
                tFormat->Release();
                tFormat = nullptr;
            }
        }
        const float fSize = static_cast<float>(MulDiv(11, static_cast<int>(m_nFontDpi), 72));
        for (int nBold = 0; nBold < 2; ++nBold)
        {
            const DWRITE_FONT_WEIGHT tWeight = nBold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
            pDwriteFactory->CreateTextFormat(L"Consolas",
                                             nullptr,
                                             tWeight,
                                             DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL,
                                             fSize,
                                             L"en-US",
                                             &m_pFonts->m_pMonoFormats[nBold]);
            pDwriteFactory->CreateTextFormat(L"Microsoft YaHei UI",
                                             nullptr,
                                             tWeight,
                                             DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL,
                                             fSize,
                                             L"zh-CN",
                                             &m_pFonts->m_pCjkFormats[nBold]);
        }
        for (IDWriteTextFormat *pFormat : {m_pFonts->m_pMonoFormats[0],
                                           m_pFonts->m_pMonoFormats[1],
                                           m_pFonts->m_pCjkFormats[0],
                                           m_pFonts->m_pCjkFormats[1]})
        {
            if (pFormat)
            {
                pFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                pFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                pFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                pFormat->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM,
                                        static_cast<float>(m_nCellHeight),
                                        static_cast<float>(m_nCellHeight) * 0.78F);
            }
        }
    }

    bool EnsureBackBuffer(HDC hReference, int nWidth, int nHeight)
    {
        nWidth = std::max(1, nWidth);
        nHeight = std::max(1, nHeight);
        if (m_hBufferDc && m_hBufferBitmap && m_nBufferWidth == nWidth && m_nBufferHeight == nHeight)
        {
            return true;
        }
        ReleaseBackBuffer();
        m_hBufferDc = CreateCompatibleDC(hReference);
        if (!m_hBufferDc)
        {
            return false;
        }
        m_hBufferBitmap = CreateCompatibleBitmap(hReference, nWidth, nHeight);
        if (!m_hBufferBitmap)
        {
            ReleaseBackBuffer();
            return false;
        }
        m_hBufferPreviousBitmap = reinterpret_cast<HBITMAP>(SelectObject(m_hBufferDc, m_hBufferBitmap));
        if (!m_hBufferPreviousBitmap)
        {
            ReleaseBackBuffer();
            return false;
        }
        m_nBufferWidth = nWidth;
        m_nBufferHeight = nHeight;
        return true;
    }

    static LRESULT CALLBACK WindowProc(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam)
    {
        auto *pSelf = reinterpret_cast<Impl *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
        if (nMessage == WM_NCCREATE)
        {
            const auto *pCreate = reinterpret_cast<CREATESTRUCTW *>(nLparam);
            pSelf = static_cast<Impl *>(pCreate->lpCreateParams);
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
            pSelf->m_hHwnd = hWindow;
            pSelf->m_nUiThread = GetCurrentThreadId();
        }
        if (!pSelf)
        {
            return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
        }
        switch (nMessage)
        {
        case nKOsc52ConfirmationMessage:
            pSelf->ProcessOsc52Confirmation();
            return 0;
        case WM_CREATE:
            if (!pSelf->RecreateFont())
            {
                return -1;
            }
            (void)CTerminalFeedScheduler::Current().Register(hWindow, pSelf->m_pWindowLifetime);
            return 0;
        case nKScheduledFeedMessage:
            try
            {
                return static_cast<LRESULT>(pSelf->ProcessPendingFeeds(true));
            }
            catch (...)
            {
                core::LogWarn(L"SLink: terminal output slice will be retried.\n");
                return 0;
            }
        case WM_SIZE:
            if (!pSelf->m_nHostMoveDepth)
            {
                const std::weak_ptr<int> lifetime = pSelf->m_pWindowLifetime;
                pSelf->ResizeModel(LOWORD(nLparam), HIWORD(nLparam));
                if (!lifetime.expired())
                {
                    pSelf->PlaceFindBar();
                }
            }
            return 0;
        case WM_TIMER:
            if (nWparam == tKFeedContinueTimerId)
            {
                // KillTimer后可能仍有旧消息；空闲时不重新启动计时器。
                if (pSelf->m_bFeedTimerArmed)
                {
                    try
                    {
                        pSelf->ProcessPendingFeeds(true);
                    }
                    catch (...)
                    {
                        core::LogWarn(L"SLink: fallback output slice will be retried.\n");
                    }
                }
                return 0;
            }
            if (nWparam == tKHiddenBufferTimerId)
            {
                // KillTimer 不移除已排队消息；旧回收消息不能释放刚重新显示/续租的画布。
                if (pSelf->m_tHiddenBufferDeadline != std::chrono::steady_clock::time_point{})
                {
                    const auto tNow = std::chrono::steady_clock::now();
                    if (tNow < pSelf->m_tHiddenBufferDeadline)
                    {
                        // SetTimer 粒度与 steady_clock 不同，消息可能略早；旧消息也可能属于
                        // 上一轮租约。只补剩余时间，不能再等完整两秒或重新延长租期。
                        const auto tRemaining =
                            std::chrono::ceil<std::chrono::milliseconds>(pSelf->m_tHiddenBufferDeadline - tNow);
                        if (!SetTimer(hWindow, tKHiddenBufferTimerId, static_cast<UINT>(tRemaining.count()), nullptr))
                        {
                            pSelf->ReleaseBackBuffer();
                        }
                        return 0;
                    }
                    KillTimer(hWindow, tKHiddenBufferTimerId);
                    pSelf->m_tHiddenBufferDeadline = {};
                    if ((GetWindowLongPtrW(hWindow, GWL_STYLE) & WS_VISIBLE) == 0)
                    {
                        pSelf->ReleaseBackBuffer();
                    }
                }
                return 0;
            }
            if (nWparam == tKCompletionExpiryTimerId)
            {
                // 只撤销过期覆盖层，不在用户闲置时持续联网重验；下次输入再查询。
                pSelf->ExpireCompletionCandidates();
                return 0;
            }
            if (nWparam == tKCompletionTimerId)
            {
                KillTimer(hWindow, tKCompletionTimerId);
                const std::weak_ptr<int> lifetime = pSelf->m_pWindowLifetime;
                try
                {
                    auto tCallback = pSelf->m_nCompletionQuery;
                    if (tCallback && pSelf->CompletionAllowed())
                    {
                        tCallback(pSelf->m_nCompletionRevision);
                    }
                }
                catch (...)
                {
                    if (!lifetime.expired())
                    {
                        pSelf->ClearCompletion();
                    }
                }
                return 0;
            }
            if (nWparam == tKResizeCommitTimerId)
            {
                pSelf->CommitPendingPtyResize();
                return 0;
            }
            break;
        case WM_DPICHANGED_AFTERPARENT:
            if (pSelf->m_nHostMoveDepth)
            {
                pSelf->m_bHostMoveDpiPending = true;
                return 0;
            }
            pSelf->RecreateFont();
            pSelf->m_tFindBar.ApplyTheme();
            pSelf->PlaceFindBar();
            {
                const std::weak_ptr<int> lifetime = pSelf->m_pWindowLifetime;
                pSelf->ResizeFromClient();
                if (!lifetime.expired())
                {
                    pSelf->InvalidateContent(nullptr, TRUE);
                }
            }
            return 0;
        case WM_PAINT:
            pSelf->Paint();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_GETDLGCODE:
            return DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_WANTARROWS;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (pSelf->OnKeyDown(nWparam, (nLparam & (LPARAM{1} << 30)) != 0))
            {
                return 0;
            }
            break;
        case WM_CHAR:
            pSelf->OnCharacter(static_cast<wchar_t>(nWparam));
            return 0;
        case WM_SYSCHAR:
            pSelf->OnSystemCharacter(static_cast<wchar_t>(nWparam));
            return 0;
        case WM_SETFOCUS:
            pSelf->ScheduleCompletion();
            pSelf->InvalidateCursor();
            break;
        case WM_KILLFOCUS:
            pSelf->ClearCompletion();
            pSelf->InvalidateCursor();
            break;
        case WM_IME_STARTCOMPOSITION:
            pSelf->m_bImeComposing = true;
            pSelf->ClearCompletion();
            break;
        case WM_IME_ENDCOMPOSITION:
            pSelf->m_bImeComposing = false;
            pSelf->ScheduleCompletion();
            break;
        case WM_IME_COMPOSITION:
            if (nLparam & GCS_RESULTSTR)
            {
                pSelf->OnImeResult();
                return 0;
            }
            break;
        case WM_MOUSEWHEEL:
        {
            POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
            ScreenToClient(hWindow, &tPoint);
            pSelf->OnMouseWheel(GET_WHEEL_DELTA_WPARAM(nWparam), tPoint.x, tPoint.y, GET_KEYSTATE_WPARAM(nWparam));
        }
            return 0;
        case WM_SHOWWINDOW:
            if (nWparam)
            {
                break;
            }
            [[fallthrough]];
        case WM_CAPTURECHANGED:
        case WM_CANCELMODE:
            // 切页、系统菜单或其他窗格接管捕获后，本窗口可能再也收不到原来的
            // BUTTONUP。保留已选文字，但不能把下一次悬停当成拖选或远程拖动。
            pSelf->m_bSelecting = false;
            pSelf->m_bRemoteLeftDown = false;
            pSelf->m_nLastRemoteMouseCell.reset();
            if (nMessage != WM_CAPTURECHANGED && GetCapture() == hWindow)
            {
                ReleaseCapture();
            }
            break;
        case WM_LBUTTONDOWN:
            if (pSelf->m_bCompletionListOpen)
            {
                const POINT tPoint{GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
                const auto tBounds = pSelf->CompletionPopupBounds();
                if (PtInRect(&tBounds, tPoint) && pSelf->HasVisibleSuggestion())
                {
                    try
                    {
                        pSelf->SelectCompletionCandidate(
                            static_cast<std::size_t>((tPoint.y - tBounds.top) / pSelf->CompletionRowHeight()));
                        (void)pSelf->AcceptCompletion();
                    }
                    catch (...)
                    {
                        pSelf->ClearCompletion();
                    }
                    return 0;
                }
            }
            pSelf->ClearCompletion();
            SetFocus(hWindow);
            {
                const std::weak_ptr<int> lifetime = pSelf->m_pWindowLifetime;
                if (pSelf->BeginRemoteMouse(GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)))
                {
                    if (!lifetime.expired())
                    {
                        SetCapture(hWindow);
                    }
                    return 0;
                }
            }
            SetCapture(hWindow);
            pSelf->m_bSelecting = true;
            pSelf->m_bSelectionHasExtent = false;
            pSelf->m_tSelectionAnchorPixel = {GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)};
            pSelf->m_tSelectionStart = pSelf->PointFromMouse(GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam));
            pSelf->m_tSelectionEnd = pSelf->m_tSelectionStart;
            pSelf->m_nSelectionHistoryRevision = pSelf->State().scrollback_head_revision();
            pSelf->InvalidateContent(nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
            if (pSelf->OnRemoteMouseMove(GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)))
            {
                return 0;
            }
            if (pSelf->m_bSelecting)
            {
                const int nX = GET_X_LPARAM(nLparam);
                const int nY = GET_Y_LPARAM(nLparam);
                pSelf->m_bSelectionHasExtent = pSelf->m_bSelectionHasExtent || nX != pSelf->m_tSelectionAnchorPixel.x ||
                                               nY != pSelf->m_tSelectionAnchorPixel.y;
                pSelf->m_tSelectionEnd = pSelf->PointFromMouse(nX, nY);
                pSelf->InvalidateContent(nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (pSelf->EndRemoteMouse(GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam)))
            {
                ReleaseCapture();
                return 0;
            }
            if (pSelf->m_bSelecting)
            {
                pSelf->m_bSelecting = false;
                const int nX = GET_X_LPARAM(nLparam);
                const int nY = GET_Y_LPARAM(nLparam);
                pSelf->m_bSelectionHasExtent = pSelf->m_bSelectionHasExtent || nX != pSelf->m_tSelectionAnchorPixel.x ||
                                               nY != pSelf->m_tSelectionAnchorPixel.y;
                pSelf->m_tSelectionEnd = pSelf->PointFromMouse(nX, nY);
                ReleaseCapture();
                pSelf->InvalidateContent(nullptr, FALSE);
            }
            return 0;
        case WM_MBUTTONDOWN:
        case WM_RBUTTONDOWN:
            SetFocus(hWindow);
            if (pSelf->RemoteMouseButton(
                    nMessage == WM_MBUTTONDOWN ? 1 : 2, GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam), false))
            {
                return 0;
            }
            break;
        case WM_MBUTTONUP:
        case WM_RBUTTONUP:
            if (pSelf->RemoteMouseButton(
                    nMessage == WM_MBUTTONUP ? 1 : 2, GET_X_LPARAM(nLparam), GET_Y_LPARAM(nLparam), true))
            {
                return 0;
            }
            break;
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            return TRUE;
        case nKFeedMessage:
        {
            // UI直接Feed可能已消费第一包并安排续处理；忽略那条迟到的初始唤醒。
            if (!pSelf->m_bFeedTimerArmed && !CTerminalFeedScheduler::Current().Request(hWindow))
            {
                try
                {
                    pSelf->ProcessPendingFeeds(true);
                }
                catch (...)
                {
                    core::LogWarn(L"SLink: output wake will be retried.\n");
                }
            }
            return 0;
        }
        case WM_NCDESTROY:
            CTerminalFeedScheduler::Current().Remove(hWindow);
            pSelf->m_pWindowLifetime.reset();
            std::vector<terminal::TerminalEvent>{}.swap(pSelf->m_arPendingOsc52);
            pSelf->m_nPendingOsc52Bytes = 0;
            pSelf->m_bOsc52ConfirmationPosted = false;
            pSelf->m_tOsc52Callback = {};
            KillTimer(hWindow, tKResizeCommitTimerId);
            KillTimer(hWindow, tKHiddenBufferTimerId);
            KillTimer(hWindow, tKFeedContinueTimerId);
            pSelf->m_tHiddenBufferDeadline = {};
            pSelf->m_bFeedTimerArmed = false;
            pSelf->ClearCompletion();
            pSelf->m_nCompletionQuery = {};
            pSelf->m_nPendingPtyResize.reset();
            pSelf->m_nHostMoveDepth = 0;
            pSelf->m_bHostMoveRestoreFocus = false;
            pSelf->m_bHostMoveDpiPending = false;
            pSelf->m_tOutput.Shutdown();
            SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
            pSelf->m_hHwnd = nullptr;
            break;
        default:
            break;
        }
        return DefWindowProcW(hWindow, nMessage, nWparam, nLparam);
    }

    static bool Register(HINSTANCE instance)
    {
        WNDCLASSEXW tWc{sizeof(tWc)};
        tWc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        tWc.lpfnWndProc = &WindowProc;
        tWc.hInstance = instance;
        tWc.hCursor = LoadCursorW(nullptr, IDC_IBEAM);
        // 画布自己按当前主题完整绘制，窗口类不持有可能在切换主题后过期的背景刷。
        tWc.hbrBackground = nullptr;
        tWc.lpszClassName = chKTerminalControlClass;
        const ATOM tAtom = RegisterClassExW(&tWc);
        return tAtom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    bool RecreateFont()
    {
        ClearCompletion();
        // 控件创建时即加载。弱引用只命中同一 UI 线程最近的 DPI，不延长最后一个标签的资源寿命。
        static thread_local std::weak_ptr<TFontSet> pRecent;
        const UINT nDpi = detail::WindowDpi(m_hHwnd);
        if (auto pShared = pRecent.lock(); pShared && pShared->m_nDpi == nDpi)
        {
            m_pFonts = std::move(pShared);
            m_nCellWidth = m_pFonts->m_nWidth;
            m_nCellHeight = m_pFonts->m_nHeight;
            m_nFontDpi = nDpi;
            return true;
        }
        std::shared_ptr<TFontSet> pNew;
        try
        {
            pNew = std::make_shared<TFontSet>();
        }
        catch (const std::bad_alloc &)
        {
            return false;
        }
        pNew->m_nDpi = nDpi;
        LOGFONTW tDescription{};
        tDescription.lfHeight = -MulDiv(11, static_cast<int>(nDpi), 72);
        tDescription.lfWeight = FW_NORMAL;
        tDescription.lfQuality = CLEARTYPE_QUALITY;
        tDescription.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
        wcscpy_s(tDescription.lfFaceName, L"Consolas");
        pNew->m_hFont = CreateFontIndirectW(&tDescription);
        tDescription.lfPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
        wcscpy_s(tDescription.lfFaceName, L"Microsoft YaHei UI");
        pNew->m_hCjkFont = CreateFontIndirectW(&tDescription);

        HDC hDc = GetDC(m_hHwnd);
        if (!hDc)
        {
            return false;
        }
        const HFONT hPrevious = reinterpret_cast<HFONT>(SelectObject(hDc, pNew->m_hFont));
        SIZE tSize{};
        GetTextExtentPoint32W(hDc, L"M", 1, &tSize);
        TEXTMETRICW tMetrics{};
        GetTextMetricsW(hDc, &tMetrics);
        SelectObject(hDc, hPrevious);
        ReleaseDC(m_hHwnd, hDc);
        if (!pNew->m_hFont || tSize.cx <= 0 || tMetrics.tmHeight <= 0)
        {
            return false;
        }
        m_nCellWidth = pNew->m_nWidth = tSize.cx;
        m_nCellHeight = pNew->m_nHeight = tMetrics.tmHeight + tMetrics.tmExternalLeading;
        m_nFontDpi = nDpi;
        m_pFonts = std::move(pNew);
        RecreateDirectWriteFormats();
        pRecent = m_pFonts;
        return true;
    }

    const terminal::TerminalBuffer &State() const noexcept
    {
#ifdef SLINK_USE_LIBVTERM
        return m_tModel.fallback_state();
#else
        return m_tModel;
#endif
    }

    std::size_t HistorySize() const noexcept
    {
        return State().scrollback_line_count();
    }

    const std::deque<terminal::TerminalLine> &History() const noexcept
    {
        return State().scrollback();
    }

    std::size_t RowCount() const noexcept
    {
        return m_tModel.rows();
    }

    std::size_t ColumnCount() const noexcept
    {
        return m_tModel.columns();
    }

    bool BracketedPaste() const noexcept
    {
        return State().bracketed_paste_enabled();
    }

    std::size_t ViewStart() const noexcept
    {
        const std::size_t nHistory = HistorySize();
        return nHistory >= m_nViewOffset ? nHistory - m_nViewOffset : 0;
    }

    const terminal::TerminalLine *LineAt(std::size_t nAbsoluteLine) const
    {
        const std::size_t nHistory = HistorySize();
        if (nAbsoluteLine < nHistory)
        {
            return &History()[nAbsoluteLine];
        }
        const std::size_t nScreenRow = nAbsoluteLine - nHistory;
        const auto &tScreen = m_tModel.screen();
        return nScreenRow < tScreen.size() ? &tScreen[nScreenRow] : nullptr;
    }

    bool IsSelected(std::size_t nLine, std::size_t nColumn) const
    {
        if (!m_bSelectionHasExtent || !m_tSelectionStart || !m_tSelectionEnd ||
            m_nSelectionHistoryRevision != State().scrollback_head_revision())
        {
            return false;
        }
        TextPoint tBegin = *m_tSelectionStart;
        TextPoint tEnd = *m_tSelectionEnd;
        if (tEnd.m_nLine < tBegin.m_nLine || (tEnd.m_nLine == tBegin.m_nLine && tEnd.m_nColumn < tBegin.m_nColumn))
        {
            std::swap(tBegin, tEnd);
        }
        if (nLine < tBegin.m_nLine || nLine > tEnd.m_nLine)
        {
            return false;
        }
        if (tBegin.m_nLine == tEnd.m_nLine)
        {
            return nColumn >= tBegin.m_nColumn && nColumn <= tEnd.m_nColumn;
        }
        if (nLine == tBegin.m_nLine)
        {
            return nColumn >= tBegin.m_nColumn;
        }
        if (nLine == tEnd.m_nLine)
        {
            return nColumn <= tEnd.m_nColumn;
        }
        return true;
    }

    // 只在这一帧内复用字形排版。颜色由画刷决定，字体、列宽和码点必须全部相同。
    // 固定大小避免随机输出把缓存撑大，也不让后台标签长期持有布局对象。
    struct TFrameGlyph
    {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> m_pLayout;
        IDWriteTextFormat *m_pFormat{};
        char32_t m_chCodepoint{};
        int m_nColumns{};
    };

    void ClearBlankTail(RECT &tDirty) const
    {
        if (m_bSelectionHasExtent || !m_sCompletionSuffix.empty() || m_bCompletionListOpen)
        {
            return;
        }
        const auto nStart = ViewStart();
        const auto tCursor = m_tModel.cursor();
        const auto nMinimum = m_nViewOffset == 0 && tCursor.visible && GetFocus() == m_hHwnd ? tCursor.row + 1 : 0;
        auto nRows = RowCount();
        const auto tBackground = TerminalBackground();
        while (nRows > nMinimum)
        {
            const auto *pLine = LineAt(nStart + nRows - 1);
            if (pLine && std::any_of(pLine->cells.begin(),
                                     pLine->cells.end(),
                                     [tBackground](const auto &tCell)
                                     {
                                         return (tCell.codepoint && tCell.codepoint != U' ') ||
                                                tCell.attributes.inverse || tCell.attributes.underline ||
                                                ResolveColor(tCell.attributes.background, tBackground) != tBackground;
                                     }))
            {
                break;
            }
            --nRows;
        }
        const LONG nBottom = static_cast<LONG>(nRows * m_nCellHeight);
        if (nBottom == 0 || tDirty.bottom - nBottom > m_nCellHeight * 2)
        {
            const RECT tTail{0, nBottom, tDirty.right, tDirty.bottom};
            SetDCBrushColor(m_hBufferDc, tBackground);
            if (FillRect(m_hBufferDc, &tTail, static_cast<HBRUSH>(GetStockObject(DC_BRUSH))))
            {
                tDirty.bottom = nBottom;
            }
        }
    }

    void Paint()
    {
        core::PerfScope tTiming("terminal_paint");
        m_tModel.synchronize_cursor_row();
        PAINTSTRUCT tPaint{};
        HDC hWindowDc = BeginPaint(m_hHwnd, &tPaint);
        if (!hWindowDc || IsRectEmpty(&tPaint.rcPaint) || !IsWindowVisible(m_hHwnd))
        {
            // 隐藏页可能收到已排队的绘制消息。保留内容脏标记，不重新分配刚归还的位图。
            EndPaint(m_hHwnd, &tPaint);
            return;
        }
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        const bool bNewBuffer =
            !m_hBufferBitmap || m_nBufferWidth != tClient.right || m_nBufferHeight != tClient.bottom;
        if (!EnsureBackBuffer(hWindowDc, tClient.right, tClient.bottom))
        {
            EndPaint(m_hHwnd, &tPaint);
            return;
        }
        RECT tDirty{};
        if (bNewBuffer || m_bFullBufferDamage)
        {
            tDirty = tClient;
            ClearBlankTail(tDirty);
            if (IsRectEmpty(&tDirty))
            {
                m_bFullBufferDamage = false;
                m_tBufferDamage = {};
            }
        }
        else
        {
            IntersectRect(&tDirty, &m_tBufferDamage, &tClient);
        }
        const auto tPresent = [&]
        {
            const RECT &tExposed = tPaint.rcPaint;
            BitBlt(hWindowDc,
                   tExposed.left,
                   tExposed.top,
                   tExposed.right - tExposed.left,
                   tExposed.bottom - tExposed.top,
                   m_hBufferDc,
                   tExposed.left,
                   tExposed.top,
                   SRCCOPY);
        };
        if (IsRectEmpty(&tDirty))
        {
            // 覆盖窗口移走/页面返回不是内容变化；不重新排版文字，只贴回有界租期内的位图。
            tPresent();
            EndPaint(m_hHwnd, &tPaint);
            return;
        }
        // Render the complete terminal into an off-screen bitmap. Readline
        // repeatedly shifts a suffix by one cell while Backspace/Delete is
        // held; clearing and drawing directly on the window exposes those
        // intermediate frames and can leave the old final glyph behind.
        const auto tContext = EnsureD2dResources() ? detail::BindSharedDcRenderTarget(m_hBufferDc, tDirty)
                                                   : detail::SharedDcRenderContext{};
        if (!tContext)
        {
            PaintGdi(hWindowDc, tClient);
            EndPaint(m_hHwnd, &tPaint);
            return;
        }
        ID2D1DCRenderTarget *pRenderTarget = tContext.target;
        ID2D1SolidColorBrush *pD2dBrush = tContext.brush;
        pRenderTarget->BeginDraw();
        pRenderTarget->SetTransform(
            D2D1::Matrix3x2F::Translation(-static_cast<float>(tDirty.left), -static_cast<float>(tDirty.top)));
        pRenderTarget->PushAxisAlignedClip(D2D1::RectF(static_cast<float>(tDirty.left),
                                                       static_cast<float>(tDirty.top),
                                                       static_cast<float>(tDirty.right),
                                                       static_cast<float>(tDirty.bottom)),
                                           D2D1_ANTIALIAS_MODE_ALIASED);
        const COLORREF tTerminalBackground = TerminalBackground();
        pD2dBrush->SetColor(D2D1::ColorF(GetRValue(tTerminalBackground) / 255.0F,
                                         GetGValue(tTerminalBackground) / 255.0F,
                                         GetBValue(tTerminalBackground) / 255.0F));
        pRenderTarget->FillRectangle(D2D1::RectF(static_cast<float>(tDirty.left),
                                                 static_cast<float>(tDirty.top),
                                                 static_cast<float>(tDirty.right),
                                                 static_cast<float>(tDirty.bottom)),
                                     pD2dBrush);

        const std::size_t nStart = ViewStart();
        const std::size_t nFirstRow = static_cast<std::size_t>(std::max(0L, tDirty.top) / m_nCellHeight);
        const std::size_t nLastRow = std::min(
            RowCount(), static_cast<std::size_t>((std::max(0L, tDirty.bottom) + m_nCellHeight - 1) / m_nCellHeight));

        // 第一遍只绘制背景。中文等宽字符会跨两个终端列，若在同一循环中交替绘制
        // “背景、字形”，后续单元格的背景可能覆盖前一个字形的右侧像素，选区背景下
        // 尤其明显。先完成整屏背景，再绘制所有字形，可确保宽字符不会被后续背景擦除。
        for (std::size_t nRow = nFirstRow; nRow < nLastRow; ++nRow)
        {
            const std::size_t nAbsoluteLine = nStart + nRow;
            const terminal::TerminalLine *pLine = LineAt(nAbsoluteLine);
            if (!pLine)
            {
                continue;
            }
            const std::size_t nVisibleColumns = std::min(ColumnCount(), pLine->cells.size());
            for (std::size_t nColumn = 0; nColumn < nVisibleColumns; ++nColumn)
            {
                const terminal::TerminalCell &tCell = pLine->cells[nColumn];
                // A width-zero cell is the continuation half of the wide
                // glyph immediately to its left. The leading cell already
                // paints both columns. Painting this cell's background would
                // erase the right half of the glyph.
                if (tCell.width == 0)
                {
                    continue;
                }
                COLORREF tForeground = ResolveColor(tCell.attributes.foreground, TerminalForeground());
                COLORREF tBackground = ResolveColor(tCell.attributes.background, tTerminalBackground);
                if (tCell.attributes.inverse)
                {
                    std::swap(tForeground, tBackground);
                }
                if (IsSelected(nAbsoluteLine, nColumn))
                {
                    tBackground = TerminalSelectionBackground();
                }
                const float fLeft = static_cast<float>(nColumn * m_nCellWidth);
                const float fTop = static_cast<float>(nRow * m_nCellHeight);
                const int nDisplayColumns =
                    std::max(std::max<int>(1, tCell.width), NeedsCjkFont(tCell.codepoint) ? 2 : 1);
                const float fRight = static_cast<float>((nColumn + nDisplayColumns) * m_nCellWidth);
                const float fBottom = static_cast<float>((nRow + 1) * m_nCellHeight);
                const D2D1_RECT_F tCellRect = D2D1::RectF(fLeft, fTop, fRight, fBottom);
                if (tBackground != tTerminalBackground)
                {
                    pD2dBrush->SetColor(D2D1::ColorF(GetRValue(tBackground) / 255.0F,
                                                     GetGValue(tBackground) / 255.0F,
                                                     GetBValue(tBackground) / 255.0F));
                    pRenderTarget->FillRectangle(tCellRect, pD2dBrush);
                }
            }
        }

        // 第二遍只绘制文字和装饰线，背景已经稳定，不再有后绘制背景覆盖宽字形的问题。
        std::array<TFrameGlyph, 256> arGlyphs{};
        auto *pFactory = detail::SharedDWriteFactory();
        for (std::size_t nRow = nFirstRow; nRow < nLastRow; ++nRow)
        {
            const std::size_t nAbsoluteLine = nStart + nRow;
            const terminal::TerminalLine *pLine = LineAt(nAbsoluteLine);
            if (!pLine)
            {
                continue;
            }
            const std::size_t nVisibleColumns = std::min(ColumnCount(), pLine->cells.size());
            for (std::size_t nColumn = 0; nColumn < nVisibleColumns; ++nColumn)
            {
                const terminal::TerminalCell &tCell = pLine->cells[nColumn];
                if (tCell.width == 0 || ((!tCell.codepoint || tCell.codepoint == U' ') && !tCell.attributes.underline))
                {
                    continue;
                }
                COLORREF tForeground = ResolveColor(tCell.attributes.foreground, TerminalForeground());
                COLORREF tBackground = ResolveColor(tCell.attributes.background, tTerminalBackground);
                if (tCell.attributes.inverse)
                {
                    std::swap(tForeground, tBackground);
                }
                if (IsSelected(nAbsoluteLine, nColumn))
                {
                    tForeground = TerminalSelectionForeground();
                }
                const float fLeft = static_cast<float>(nColumn * m_nCellWidth);
                const float fTop = static_cast<float>(nRow * m_nCellHeight);
                const int nDisplayColumns =
                    std::max(std::max<int>(1, tCell.width), NeedsCjkFont(tCell.codepoint) ? 2 : 1);
                const float fRight = static_cast<float>((nColumn + nDisplayColumns) * m_nCellWidth);
                const float fBottom = static_cast<float>((nRow + 1) * m_nCellHeight);
                const D2D1_RECT_F tCellRect = D2D1::RectF(fLeft, fTop, fRight, fBottom);
                const std::wstring sText = CodepointText(tCell.codepoint);
                if (!sText.empty() && tCell.codepoint != U' ')
                {
                    const int nBold = tCell.attributes.bold ? 1 : 0;
                    auto *const *pFormats =
                        NeedsCjkFont(tCell.codepoint) ? m_pFonts->m_pCjkFormats : m_pFonts->m_pMonoFormats;
                    IDWriteTextFormat *pFormat = pFormats[nBold] ? pFormats[nBold] : pFormats[0];
                    pD2dBrush->SetColor(D2D1::ColorF(GetRValue(tForeground) / 255.0F,
                                                     GetGValue(tForeground) / 255.0F,
                                                     GetBValue(tForeground) / 255.0F));
                    auto &tGlyph = arGlyphs[tCell.codepoint % arGlyphs.size()];
                    if (tGlyph.m_chCodepoint != tCell.codepoint || tGlyph.m_pFormat != pFormat ||
                        tGlyph.m_nColumns != nDisplayColumns)
                    {
                        tGlyph.m_chCodepoint = tCell.codepoint;
                        tGlyph.m_pFormat = pFormat;
                        tGlyph.m_nColumns = nDisplayColumns;
                        tGlyph.m_pLayout.Reset();
                        if (pFactory)
                        {
                            pFactory->CreateTextLayout(sText.data(),
                                                       static_cast<UINT32>(sText.size()),
                                                       pFormat,
                                                       fRight - fLeft,
                                                       fBottom - fTop,
                                                       tGlyph.m_pLayout.GetAddressOf());
                        }
                    }
                    if (tGlyph.m_pLayout)
                    {
                        pRenderTarget->DrawTextLayout(
                            D2D1::Point2F(fLeft, fTop), tGlyph.m_pLayout.Get(), pD2dBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                    else
                    {
                        pRenderTarget->DrawTextW(sText.data(),
                                                 static_cast<UINT32>(sText.size()),
                                                 pFormat,
                                                 tCellRect,
                                                 pD2dBrush,
                                                 D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                }
                if (tCell.attributes.underline)
                {
                    pD2dBrush->SetColor(D2D1::ColorF(GetRValue(tForeground) / 255.0F,
                                                     GetGValue(tForeground) / 255.0F,
                                                     GetBValue(tForeground) / 255.0F));
                    pRenderTarget->DrawLine(
                        D2D1::Point2F(fLeft, fBottom - 2.0F), D2D1::Point2F(fRight, fBottom - 2.0F), pD2dBrush, 1.0F);
                }
            }
        }
        DrawCompletion(pRenderTarget, pD2dBrush);
        if (m_nViewOffset == 0 && m_tModel.cursor().visible && GetFocus() == m_hHwnd)
        {
            const terminal::CursorPosition tCursor = m_tModel.cursor();
            pD2dBrush->SetColor(D2D1::ColorF(0x5ccf82));
            pRenderTarget->FillRectangle(
                D2D1::RectF(static_cast<float>(tCursor.column * m_nCellWidth),
                            static_cast<float>(tCursor.row * m_nCellHeight + m_nCellHeight - 2),
                            static_cast<float>((tCursor.column + 1) * m_nCellWidth),
                            static_cast<float>((tCursor.row + 1) * m_nCellHeight)),
                pD2dBrush);
        }
        pRenderTarget->PopAxisAlignedClip();
        const HRESULT tResult = pRenderTarget->EndDraw();
        if (SUCCEEDED(tResult))
        {
            DrawCompletionList();
            m_bFullBufferDamage = false;
            m_tBufferDamage = {};
            // 内容脏区与暴露区可能不同：隐藏时更新了某一行，返回仍须贴回整个暴露区。
            tPresent();
        }
        else
        {
            // 持续设备异常不能靠反复投递 WM_PAINT 自旋。当前帧直接回退，下次自然重绘再试。
            detail::ResetSharedDcRenderTarget();
            PaintGdi(hWindowDc, tClient);
        }
        EndPaint(m_hHwnd, &tPaint);
    }

    void PaintGdi(HDC hWindowDc, const RECT &tClient)
    {
        // 不把两种字形栅格化结果混在缓存中；DirectWrite 恢复后从完整帧开始。
        m_bFullBufferDamage = true;
        HFONT hPreviousFont = reinterpret_cast<HFONT>(SelectObject(m_hBufferDc, m_pFonts->m_hFont));
        HFONT hActiveFont = m_pFonts->m_hFont;
        SetDCBrushColor(m_hBufferDc, TerminalBackground());
        FillRect(m_hBufferDc, &tClient, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetBkMode(m_hBufferDc, OPAQUE);
        const COLORREF tTerminalBackground = TerminalBackground();

        const std::size_t nStart = ViewStart();
        const std::size_t nVisibleRows =
            std::min(RowCount(), static_cast<std::size_t>(std::max(0L, tClient.bottom) / m_nCellHeight));

        // GDI 备用路径同样先画完背景，避免 ETO_OPAQUE 在后续单元格中擦掉宽字形。
        for (std::size_t nRow = 0; nRow < nVisibleRows; ++nRow)
        {
            const std::size_t nAbsoluteLine = nStart + nRow;
            const terminal::TerminalLine *pLine = LineAt(nAbsoluteLine);
            if (!pLine)
            {
                continue;
            }
            const std::size_t nVisibleColumns = std::min(ColumnCount(), pLine->cells.size());
            for (std::size_t nColumn = 0; nColumn < nVisibleColumns; ++nColumn)
            {
                const terminal::TerminalCell &tCell = pLine->cells[nColumn];
                if (tCell.width == 0)
                {
                    continue;
                }
                COLORREF tForeground = ResolveColor(tCell.attributes.foreground, TerminalForeground());
                COLORREF tCellBackground = ResolveColor(tCell.attributes.background, tTerminalBackground);
                if (tCell.attributes.inverse)
                {
                    std::swap(tForeground, tCellBackground);
                }
                if (IsSelected(nAbsoluteLine, nColumn))
                {
                    tCellBackground = TerminalSelectionBackground();
                }
                if (tCellBackground == tTerminalBackground)
                {
                    continue;
                }
                const int nDisplayColumns =
                    std::max(std::max<int>(1, tCell.width), NeedsCjkFont(tCell.codepoint) ? 2 : 1);
                RECT tCellRect{static_cast<LONG>(nColumn * m_nCellWidth),
                               static_cast<LONG>(nRow * m_nCellHeight),
                               static_cast<LONG>((nColumn + nDisplayColumns) * m_nCellWidth),
                               static_cast<LONG>((nRow + 1) * m_nCellHeight)};
                HBRUSH hBrush = CreateSolidBrush(tCellBackground);
                FillRect(m_hBufferDc, &tCellRect, hBrush);
                DeleteObject(hBrush);
            }
        }

        SetBkMode(m_hBufferDc, TRANSPARENT);
        for (std::size_t nRow = 0; nRow < nVisibleRows; ++nRow)
        {
            const std::size_t nAbsoluteLine = nStart + nRow;
            const terminal::TerminalLine *pLine = LineAt(nAbsoluteLine);
            if (!pLine)
            {
                continue;
            }
            const std::size_t nVisibleColumns = std::min(ColumnCount(), pLine->cells.size());
            for (std::size_t nColumn = 0; nColumn < nVisibleColumns; ++nColumn)
            {
                const terminal::TerminalCell &tCell = pLine->cells[nColumn];
                if (tCell.width == 0 || tCell.codepoint == U' ')
                {
                    continue;
                }
                COLORREF tForeground = ResolveColor(tCell.attributes.foreground, TerminalForeground());
                COLORREF tCellBackground = ResolveColor(tCell.attributes.background, tTerminalBackground);
                if (tCell.attributes.inverse)
                {
                    std::swap(tForeground, tCellBackground);
                }
                if (IsSelected(nAbsoluteLine, nColumn))
                {
                    tForeground = TerminalSelectionForeground();
                }
                HFONT hDesiredFont =
                    NeedsCjkFont(tCell.codepoint) && m_pFonts->m_hCjkFont ? m_pFonts->m_hCjkFont : m_pFonts->m_hFont;
                if (hDesiredFont != hActiveFont)
                {
                    SelectObject(m_hBufferDc, hDesiredFont);
                    hActiveFont = hDesiredFont;
                }
                SetTextColor(m_hBufferDc, tForeground);
                const int nDisplayColumns =
                    std::max(std::max<int>(1, tCell.width), NeedsCjkFont(tCell.codepoint) ? 2 : 1);
                RECT tCellRect{static_cast<LONG>(nColumn * m_nCellWidth),
                               static_cast<LONG>(nRow * m_nCellHeight),
                               static_cast<LONG>((nColumn + nDisplayColumns) * m_nCellWidth),
                               static_cast<LONG>((nRow + 1) * m_nCellHeight)};
                const std::wstring sText = CodepointText(tCell.codepoint);
                ExtTextOutW(m_hBufferDc,
                            tCellRect.left,
                            tCellRect.top,
                            ETO_CLIPPED,
                            &tCellRect,
                            sText.c_str(),
                            static_cast<UINT>(sText.size()),
                            nullptr);
            }
        }
        DrawCompletionGdi();
        if (m_nViewOffset == 0 && m_tModel.cursor().visible && GetFocus() == m_hHwnd)
        {
            const terminal::CursorPosition tCursor = m_tModel.cursor();
            RECT tCaret{static_cast<LONG>(tCursor.column * m_nCellWidth),
                        static_cast<LONG>(tCursor.row * m_nCellHeight + m_nCellHeight - 2),
                        static_cast<LONG>((tCursor.column + 1) * m_nCellWidth),
                        static_cast<LONG>((tCursor.row + 1) * m_nCellHeight)};
            SetDCBrushColor(m_hBufferDc, RGB(92, 207, 130));
            FillRect(m_hBufferDc, &tCaret, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        }
        DrawCompletionList();
        BitBlt(hWindowDc, 0, 0, tClient.right, tClient.bottom, m_hBufferDc, 0, 0, SRCCOPY);
        SelectObject(m_hBufferDc, hPreviousFont);
    }

    void ResizeFromClient()
    {
        RECT tClient{};
        GetClientRect(m_hHwnd, &tClient);
        ResizeModel(tClient.right, tClient.bottom);
    }

    void BeginHostMove() noexcept
    {
        if (!m_hHwnd || m_nHostMoveDepth++ != 0)
        {
            return;
        }
        ++m_nHostMoveRevision;
        // KillTimer不撤回已经排队的消息，CommitPendingPtyResize也会检查moving。
        KillTimer(m_hHwnd, tKResizeCommitTimerId);
        m_nPendingPtyResize.reset();
        ClearCompletion();
        try
        {
            if (m_tFindBar.Visible())
            {
                m_tFindBar.Hide(false); // 只隐藏窗口，查询文本、大小写条件和当前选区都不清空。
            }
        }
        catch (...)
        {
        }
        if (GetCapture() == m_hHwnd)
        {
            m_bSelecting = false;
            ReleaseCapture();
        }
        if (m_bImeComposing)
        {
            // 迁移可改变输入上下文；仅取消未确认的预编辑串，不发送任何额外终端字节。
            if (const HIMC hContext = ImmGetContext(m_hHwnd))
            {
                ImmNotifyIME(hContext, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
                ImmReleaseContext(m_hHwnd, hContext);
            }
            m_bImeComposing = false;
        }
    }

    void EndHostMove(bool bRestoreFocus) noexcept
    {
        if (!m_nHostMoveDepth)
        {
            return;
        }
        m_bHostMoveRestoreFocus |= bRestoreFocus;
        if (--m_nHostMoveDepth)
        {
            return;
        }
        const bool bFocus = std::exchange(m_bHostMoveRestoreFocus, false);
        if (!m_hHwnd)
        {
            return;
        }
        const HWND hWindow = m_hHwnd;
        const std::weak_ptr<int> lifetime = m_pWindowLifetime;
        try
        {
            if (std::exchange(m_bHostMoveDpiPending, false) || m_nFontDpi != detail::WindowDpi(hWindow))
            {
                RecreateFont();
                m_tFindBar.ApplyTheme();
            }
            PlaceFindBar();
        }
        catch (...)
        {
            core::LogWarn(L"SLink: terminal host move layout update was deferred.\n");
        }
        try
        {
            // 次要查找条布局失败不能阻止最终PTY大小提交；两部分独立收尾。
            ResizeFromClient();
            if (lifetime.expired())
            {
                return;
            }
            CommitPendingPtyResize();
        }
        catch (...)
        {
            core::LogWarn(L"SLink: terminal host move resize callback failed.\n");
        }
        // Resize回调可以关闭标签，不能越过该回调继续使用已经销毁的Impl。
        if (lifetime.expired())
        {
            return;
        }
        ReleaseBackBuffer();
        InvalidateContent(nullptr, FALSE);
        if (bFocus && IsWindowVisible(hWindow))
        {
            SetFocus(hWindow);
        }
        ScheduleCompletion();
        ScheduleOsc52Confirmation();
    }

    void ResetGridSelection()
    {
        // 重排或裁剪历史后物理行号不再有效。同步结束本地拖选，避免丢失
        // BUTTONUP 后仍由该窗格捕获鼠标；不要中断远程程序自己的鼠标报告。
        const bool bRelease = m_bSelecting && m_hHwnd && GetCapture() == m_hHwnd;
        m_tSelectionStart.reset();
        m_tSelectionEnd.reset();
        m_bSelectionHasExtent = m_bSelecting = false;
        if (bRelease)
        {
            ReleaseCapture();
        }
    }

    void ResizeModel(int nWidth, int nHeight)
    {
        const std::weak_ptr<int> lifetime = m_pWindowLifetime;
        if (m_nHostMoveDepth)
        {
            return;
        }
        ClearCompletion();
        if (m_nCellWidth <= 0 || m_nCellHeight <= 0)
        {
            return;
        }
        // Layout changes can briefly collapse a terminal control to a few
        // pixels while its parent window or split geometry is being updated.
        // Sending that transient 1-column size to the remote PTY makes shells
        // reflow their output into one-character lines. Keep the last stable
        // grid until the control is large enough to be a usable terminal.
        constexpr std::size_t nKMinimumStableColumns = 8;
        constexpr std::size_t nKMinimumStableRows = 2;
        if (nWidth < m_nCellWidth * static_cast<int>(nKMinimumStableColumns) ||
            nHeight < m_nCellHeight * static_cast<int>(nKMinimumStableRows))
        {
            // 已经收起的窗格不能再提交上一个拖拽中间尺寸。恢复时会按实际客户区重新计算。
            if (m_nPendingPtyResize)
            {
                KillTimer(m_hHwnd, tKResizeCommitTimerId);
                m_nPendingPtyResize.reset();
            }
            return;
        }
        const std::size_t nColumns =
            std::max<std::size_t>(nKMinimumStableColumns, static_cast<std::size_t>(std::max(0, nWidth) / m_nCellWidth));
        const std::size_t nRows =
            std::max<std::size_t>(nKMinimumStableRows, static_cast<std::size_t>(std::max(0, nHeight) / m_nCellHeight));
        const std::pair tRequestedSize{nRows, nColumns};
        if (nRows == RowCount() && nColumns == ColumnCount())
        {
            // The window may return to its original grid before the debounce
            // timer fires. In that case the queued intermediate size must not
            // be sent to the PTY after resizing has already finished.
            if (m_nPendingPtyResize && *m_nPendingPtyResize != tRequestedSize)
            {
                KillTimer(m_hHwnd, tKResizeCommitTimerId);
                m_nPendingPtyResize.reset();
            }
            return;
        }
        if (m_tResizeCallback)
        {
            // Keep the local libvterm grid and the remote PTY at the same size.
            // Resizing libvterm on every WM_SIZE while the PTY still uses the
            // old dimensions repeatedly reflows the same ANSI cells and can
            // turn styled blanks into visible colour blocks. The client area
            // itself is still repainted immediately; only grid reflow waits
            // for the final, debounced size.
            m_nPendingPtyResize = tRequestedSize;
            KillTimer(m_hHwnd, tKResizeCommitTimerId);
            if (SetTimer(m_hHwnd, tKResizeCommitTimerId, nKResizeCommitDelayMs, nullptr) == 0)
            {
                CommitPendingPtyResize();
                if (lifetime.expired())
                {
                    return;
                }
            }
        }
        else
        {
            ResetGridSelection();
            m_tModel.resize(nRows, nColumns);
            m_nViewOffset = std::min(m_nViewOffset, HistorySize());
        }
        InvalidateContent(nullptr, FALSE);
    }

    void CommitPendingPtyResize()
    {
        if (m_hHwnd)
        {
            KillTimer(m_hHwnd, tKResizeCommitTimerId);
        }
        if (m_nHostMoveDepth || !m_nPendingPtyResize)
        {
            return;
        }
        const auto [rows, columns] = *m_nPendingPtyResize;
        m_nPendingPtyResize.reset();
        m_tCommandTracker.Suspend();
        ClearCompletion();
        ++m_nModelGeneration;
        ResetGridSelection();
        m_tModel.resize(rows, columns);
        m_nViewOffset = std::min(m_nViewOffset, HistorySize());
        const std::weak_ptr<int> lifetime = m_pWindowLifetime;
        auto tCallback = m_tResizeCallback;
        if (tCallback)
        {
            tCallback(rows, columns);
        }
        if (!lifetime.expired())
        {
            InvalidateContent(nullptr, FALSE);
        }
    }

    void FeedUtf8OnUiThread(std::string_view sBytes, bool bRemoteSource = false)
    {
        const std::weak_ptr<int> lifetime = m_pWindowLifetime;
        struct TSourceScope
        {
            Impl &m_tSelf;
            bool m_bPrevious;
            bool m_bRemote;
            std::weak_ptr<int> m_pLifetime;
            ~TSourceScope()
            {
                if (m_pLifetime.expired())
                {
                    return;
                }
                // 控制串可跨多次Feed完成；任一内部片段都污染整帧，不能只根据
                // 最后一个BEL/ST来自远端就接收。混源piece内其余报告也保守丢弃。
                if (!m_tSelf.State().control_sequence_incomplete())
                {
                    m_tSelf.m_bDirectoryReportSourceTainted = false;
                }
                else if (!m_bRemote)
                {
                    m_tSelf.m_bDirectoryReportSourceTainted = true;
                }
                m_tSelf.m_bProcessingTransportOutput = m_bPrevious;
            }
        } tSource{*this, m_bProcessingTransportOutput, bRemoteSource, lifetime};
        if (!bRemoteSource && State().control_sequence_incomplete())
        {
            m_bDirectoryReportSourceTainted = true;
        }
        m_bProcessingTransportOutput = bRemoteSource;
        if (!sBytes.empty())
        {
            ClearCompletion(false);
        }
        if (!bRemoteSource)
        {
            m_tCommandTracker.Suspend(terminal::ClientCompletionReason::InternalOutput);
            m_bClientRequiresRemoteLine = true;
        }
        // 在换行边界核对，避免一个包中的“命令回显＋大量输出＋新提示符”覆盖回显证据。
        while (!sBytes.empty())
        {
            const auto tNewline = sBytes.find('\n');
            const auto tCount = tNewline == std::string_view::npos ? sBytes.size() : tNewline + 1;
            const auto tPiece = sBytes.substr(0, tCount);
            const auto tHistoryRevision = State().scrollback_head_revision();
            m_tModel.feed(tPiece);
            if (tHistoryRevision != State().scrollback_head_revision())
            {
                ResetGridSelection();
            }
            ++m_nModelGeneration;
            if (bRemoteSource && tPiece.ends_with('\n'))
            {
                m_bClientRequiresRemoteLine = false;
            }
            for (const auto tByte : tPiece)
            {
                const auto tValue = static_cast<unsigned char>(tByte);
                if (tValue < 0x80)
                {
                    if (m_nCompletionUtf8Remaining)
                    {
                        m_tCommandTracker.Suspend();
                    }
                    m_nCompletionUtf8Remaining = 0;
                }
                else if ((tValue & 0xC0) == 0x80)
                {
                    if (m_nCompletionUtf8Remaining)
                    {
                        --m_nCompletionUtf8Remaining;
                    }
                    else
                    {
                        m_tCommandTracker.Suspend();
                    }
                }
                else
                {
                    if (m_nCompletionUtf8Remaining)
                    {
                        m_tCommandTracker.Suspend();
                    }
                    if (tValue >= 0xC2 && tValue <= 0xDF)
                    {
                        m_nCompletionUtf8Remaining = 1;
                    }
                    else if (tValue >= 0xE0 && tValue <= 0xEF)
                    {
                        m_nCompletionUtf8Remaining = 2;
                    }
                    else if (tValue >= 0xF0 && tValue <= 0xF4)
                    {
                        m_nCompletionUtf8Remaining = 3;
                    }
                    else
                    {
                        m_nCompletionUtf8Remaining = 0;
                        m_tCommandTracker.Suspend();
                    }
                }
            }
            if (bRemoteSource && m_bClientCompletionEnabled && !m_bClientRequiresRemoteLine &&
                !m_nCompletionUtf8Remaining && !m_tOutputCodec.has_pending_input() &&
                !State().control_sequence_incomplete())
            {
                m_tModel.synchronize_cursor_row();
                try
                {
                    m_tCommandTracker.Observe(m_tModel.screen(),
                                              m_tModel.cursor(),
                                              State().alternate_screen_active(),
                                              State().mouse_mode() != terminal::MouseMode::None);
                    if (auto tSubmitted = m_tCommandTracker.TakeSubmittedCommand(); tSubmitted)
                    {
                        auto tContextCallback = m_tSubmittedCommandContext;
                        auto tCallback = m_sSubmittedCommand;
                        if (tContextCallback)
                        {
                            tContextCallback(std::move(*tSubmitted));
                        }
                        else if (tCallback)
                        {
                            tCallback(std::move(tSubmitted->command));
                        }
                        if (lifetime.expired())
                        {
                            return;
                        }
                    }
                }
                catch (...)
                {
                    if (lifetime.expired())
                    {
                        return;
                    }
                    m_tCommandTracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
                    m_bClientRequiresRemoteLine = true;
                    core::LogWarn(L"SLink: client command observation was suspended.\n");
                }
            }
            sBytes.remove_prefix(tCount);
        }
#ifdef SLINK_USE_LIBVTERM
        m_tModel.synchronize_cursor_row();
        const auto tDamage = m_tModel.take_damage();
#endif
        if (!bRemoteSource)
        {
            // 本地状态行若已结束在全新空行，下一次远端输出可从空白开始建立命令区。
            // 否则不能把本地打印的仿提示符、再加一段远端回显，误拼成远端命令。
            const auto tCursor = m_tModel.cursor();
            if (tCursor.row < m_tModel.screen().size() && tCursor.column == 0 &&
                std::all_of(
                    m_tModel.screen()[tCursor.row].cells.begin(),
                    m_tModel.screen()[tCursor.row].cells.end(),
                    [](const auto &tCell)
                    {
                        return tCell.width == 1 && (tCell.codepoint == 0 || tCell.codepoint == U' ');
                    }))
            {
                m_bClientRequiresRemoteLine = false;
            }
        }
        if (auto tResponse = m_tModel.take_output(); !tResponse.empty())
        {
            // Protocol replies generated by the terminal model are not user
            // input and must not pull a user away from scrollback history.
            EmitProtocolBytes(tResponse, false);
            if (lifetime.expired())
            {
                return;
            }
        }
        m_nViewOffset = std::min(m_nViewOffset, HistorySize());
        ReportCompletionReason();
#ifdef SLINK_USE_LIBVTERM
        if (m_nViewOffset == 0 && !tDamage.full)
        {
            RECT tClient{};
            GetClientRect(m_hHwnd, &tClient);
            for (const auto tRow : tDamage.rows)
            {
                const LONG nTop = static_cast<LONG>(tRow * m_nCellHeight);
                RECT tChanged{tClient.left, nTop, tClient.right, nTop + m_nCellHeight};
                InvalidateContent(&tChanged, FALSE);
            }
            return;
        }
#endif
        InvalidateContent(nullptr, FALSE);
    }

    void EmitProtocolBytes(std::string_view sBytes, bool bRevealCurrentLine = true)
    {
        if (m_tInputCallback && !sBytes.empty())
        {
            if (bRevealCurrentLine && m_nViewOffset != 0)
            {
                m_nViewOffset = 0;
                InvalidateContent(nullptr, FALSE);
            }
            try
            {
                auto tCallback = m_tInputCallback;
                (void)tCallback({sBytes, TerminalInputOrigin::Protocol});
            }
            catch (...)
            {
                core::LogWarn(L"SLink: protocol input was not accepted.\n");
            }
        }
    }

    bool EmitUserBytes(std::string_view sBytes, bool bRevealCurrentLine = true, std::wstring_view sText = {})
    {
        if (m_tInputCallback && !sBytes.empty())
        {
            const std::weak_ptr<int> lifetime = m_pWindowLifetime;
            // Ctrl+C必须立刻进入SSH/ConPTY输入队列，绝不能先解析最多2MiB的输出。
            // 普通输入只允许一个有预算的小片；有积压时停用当前行补全，不能把旧屏幕
            // 当作权威提示符（例如尚未解析到的密码提示）继续记录用户输入。
            if (sBytes != std::string_view("\x03", 1))
            {
                ProcessPendingFeeds();
            }
            if (lifetime.expired())
            {
                return false;
            }
            const bool bOutputPending = HasPendingFeeds() || m_bProcessingFeeds;
            ClearCompletion();
            bool bQueued{};
            try
            {
                // 认证等回调允许泵消息并关闭标签。局部副本保持回调自身有效；返回
                // 后只检查独立的弱标记，不能再解引用已经销毁的Impl。
                auto tCallback = m_tInputCallback;
                if (tCallback)
                {
                    bQueued = tCallback({sBytes, TerminalInputOrigin::User});
                }
            }
            catch (...)
            {
                core::LogWarn(L"SLink: user input was not accepted.\n");
            }
            if (lifetime.expired())
            {
                return bQueued;
            }
            if (!bQueued)
            {
                m_tCommandTracker.Suspend(terminal::ClientCompletionReason::InputRejected);
                ReportCompletionReason();
                return false;
            }
            if (m_bClientCompletionEnabled && bOutputPending)
            {
                m_tCommandTracker.Suspend();
                m_bClientRequiresRemoteLine = true;
            }
            else if (m_bClientCompletionEnabled)
            {
                using Kind = terminal::ClientCommandInputKind;
                auto tKind = Kind::Unsupported;
                if (!sText.empty())
                {
                    tKind = Kind::Text;
                }
                else if (sBytes == "\r" || sBytes == "\n")
                {
                    tKind = Kind::Submit;
                }
                else if (sBytes == "\x7f" || sBytes == "\b")
                {
                    tKind = Kind::Backspace;
                }
                else if (sBytes == "\x1b[D" || sBytes == "\x1bOD")
                {
                    tKind = Kind::Left;
                }
                else if (sBytes == "\x1b[C" || sBytes == "\x1bOC")
                {
                    tKind = Kind::Right;
                }
                else if (sBytes == "\x1b[H" || sBytes == "\x1bOH")
                {
                    tKind = Kind::Home;
                }
                else if (sBytes == "\x1b[F" || sBytes == "\x1bOF")
                {
                    tKind = Kind::End;
                }
                else if (sBytes == "\x1b[3~")
                {
                    tKind = Kind::Delete;
                }
                else if (sBytes == "\x01")
                {
                    tKind = Kind::Home;
                }
                else if (sBytes == "\x05")
                {
                    tKind = Kind::End;
                }
                else if (sBytes == "\x15")
                {
                    tKind = Kind::KillToStart;
                }
                else if (sBytes == "\x17")
                {
                    tKind = Kind::BackwardKillWord;
                }
                try
                {
                    m_tCommandTracker.OnInput(tKind, sText);
                }
                catch (...)
                {
                    m_tCommandTracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
                }
            }
            if (bRevealCurrentLine && m_nViewOffset != 0)
            {
                m_nViewOffset = 0;
                InvalidateContent(nullptr, FALSE);
            }
            ScheduleCompletion();
            ReportCompletionReason();
            return true;
        }
        return false;
    }

    bool EmitTextInput(const std::wstring_view sText, const bool bRevealCurrentLine = true)
    {
        m_tInputCodec.SetEncoding(m_tOutput.encoding());
        auto tEncoded = m_tInputCodec.EncodeText(sText);
        if (!tEncoded)
        {
            ::SLink::ui::ShowMessageDialog(GetAncestor(m_hHwnd, GA_ROOT),
                                           tEncoded.status().message().c_str(),
                                           L"终端字符集",
                                           MB_OK | MB_ICONWARNING);
            return false;
        }
        return EmitUserBytes(tEncoded.value(), bRevealCurrentLine, sText);
    }

    static int XtermModifier(bool bShift, bool bAlt, bool bControl) noexcept
    {
        return 1 + (bShift ? 1 : 0) + (bAlt ? 2 : 0) + (bControl ? 4 : 0);
    }

    void EmitCursorKey(char chFinal, bool bShift, bool bAlt, bool bControl)
    {
        const int nModifier = XtermModifier(bShift, bAlt, bControl);
        if (nModifier == 1)
        {
            const char chSequence[]{'\x1b', State().application_cursor_keys_enabled() ? 'O' : '[', chFinal};
            EmitUserBytes(std::string_view(chSequence, sizeof(chSequence)));
            return;
        }
        std::string sSequence = "\x1b[1;";
        sSequence += std::to_string(nModifier);
        sSequence.push_back(chFinal);
        EmitUserBytes(sSequence);
    }

    void EmitTildeKey(int nCode, bool bShift, bool bAlt, bool bControl)
    {
        std::string sSequence = "\x1b[";
        sSequence += std::to_string(nCode);
        const int nModifier = XtermModifier(bShift, bAlt, bControl);
        if (nModifier != 1)
        {
            sSequence.push_back(';');
            sSequence += std::to_string(nModifier);
        }
        sSequence.push_back('~');
        EmitUserBytes(sSequence);
    }

    void EmitFunctionKey(int nNumber, bool bShift, bool bAlt, bool bControl)
    {
        const int nModifier = XtermModifier(bShift, bAlt, bControl);
        if (nNumber >= 1 && nNumber <= 4)
        {
            const char chFinal = static_cast<char>('P' + nNumber - 1);
            if (nModifier == 1)
            {
                const char chSequence[]{'\x1b', 'O', chFinal};
                EmitUserBytes(std::string_view(chSequence, sizeof(chSequence)));
            }
            else
            {
                std::string sSequence = "\x1b[1;";
                sSequence += std::to_string(nModifier);
                sSequence.push_back(chFinal);
                EmitUserBytes(sSequence);
            }
            return;
        }
        constexpr int nCodes[]{15, 17, 18, 19, 20, 21, 23, 24};
        if (nNumber >= 5 && nNumber <= 12)
        {
            EmitTildeKey(nCodes[nNumber - 5], bShift, bAlt, bControl);
        }
    }

    bool OnKeyDown(WPARAM nKey, bool bRepeated = false)
    {
        const std::weak_ptr<int> lifetime = m_pWindowLifetime;
        m_bSuppressFindCharacter = false;
        const bool bControl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool bShift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool bAlt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        if ((bAlt && nKey == VK_DOWN) || (nKey == VK_ESCAPE && !m_sCompletionSuffix.empty()) ||
            (m_bCompletionListOpen && (nKey == VK_UP || nKey == VK_DOWN)))
        {
            ProcessPendingFeeds();
        }
        if (lifetime.expired())
        {
            return true;
        }
        if (nKey == VK_DOWN && bAlt && !bControl && !bShift && HasVisibleSuggestion() &&
            m_arCompletionCandidates.size() > 1)
        {
            m_bCompletionListOpen = true;
            const auto tBounds = CompletionPopupBounds();
            if (tBounds.bottom <= tBounds.top)
            {
                m_bCompletionListOpen = false; // 太矮时只保留灰字，不劫持看不见的列表导航。
                return true;
            }
            InvalidateContent(&tBounds, FALSE);
            return true;
        }
        if (m_bCompletionListOpen && HasVisibleSuggestion() && !bAlt && !bControl && !bShift &&
            (nKey == VK_UP || nKey == VK_DOWN))
        {
            try
            {
                const auto tCount = m_arCompletionCandidates.size();
                SelectCompletionCandidate((m_nCompletionSelected + tCount + (nKey == VK_DOWN ? 1 : tCount - 1)) %
                                          tCount);
            }
            catch (...)
            {
                ClearCompletion();
            }
            return true;
        }
        if (bControl && bShift && nKey == 'F' && !bAlt)
        {
            m_bSuppressFindCharacter = true;
            ShowFindBar();
            return true;
        }
        if (nKey == VK_F3 && !bAlt && !bControl && m_tFindBar.Visible() && !m_tFindBar.query().empty())
        {
            Find(m_tFindBar.query(), bShift, m_tFindBar.MatchCase());
            return true;
        }
        if (nKey == VK_ESCAPE && m_tFindBar.Visible())
        {
            m_bSuppressFindEscape = true;
            m_tFindBar.Hide();
            return true;
        }
        if (nKey == VK_ESCAPE && !m_sCompletionSuffix.empty() && !bControl && !bAlt && !bShift)
        {
            // 主动拒绝只计当前可见且仍有效的一项。回调先取出，再销毁覆盖层，避免
            // 回调保留无效候选；失败仅丢反馈，不能让 Esc 落到远端重复执行。
            auto tRejected =
                !bRepeated && HasVisibleSuggestion() ? std::move(m_tCompletionReject) : CompletionRejectCallback{};
            const auto tRevision = m_nSuggestionRevision;
            ClearCompletion();
            m_bSuppressFindEscape = true;
            if (tRejected)
            {
                try
                {
                    tRejected(tRevision);
                }
                catch (...)
                {
                    core::LogWarn(L"SLink: completion rejection feedback was skipped.\n");
                }
            }
            return true;
        }
        if ((bControl && bShift && nKey == 'C') || (bControl && nKey == VK_INSERT))
        {
            if (nKey == 'C')
            {
                ++m_nPendingCopyCharacters;
            }
            CopySelectionToClipboard();
            return true;
        }
        if ((bControl && bShift && nKey == 'V') || (bShift && nKey == VK_INSERT))
        {
            if (nKey == 'V')
            {
                ++m_nPendingPasteCharacters;
            }
            PasteFromClipboard();
            return true;
        }
        if (bControl && nKey == 'C' && (!m_bSelectionHasExtent || !m_tSelectionStart || !m_tSelectionEnd))
        {
            // TranslateMessage已安排WM_CHAR(03)。只在字符入口发送一次，避免
            // KEYDOWN与CHAR双发中断；字符入口仍绕过输出积压解析。
            return true;
        }
        if (bShift && (nKey == VK_PRIOR || nKey == VK_NEXT))
        {
            ClearCompletion();
            const std::size_t nPage = RowCount() > 1 ? RowCount() - 1 : 1;
            if (nKey == VK_PRIOR)
            {
                m_nViewOffset = std::min(HistorySize(), m_nViewOffset + nPage);
            }
            else
            {
                m_nViewOffset = m_nViewOffset > nPage ? m_nViewOffset - nPage : 0;
            }
            InvalidateContent(nullptr, FALSE);
            return true;
        }
        switch (nKey)
        {
        case VK_UP:
            EmitCursorKey('A', bShift, bAlt, bControl);
            return true;
        case VK_DOWN:
            EmitCursorKey('B', bShift, bAlt, bControl);
            return true;
        case VK_RIGHT:
            if (!bControl && !bShift && !bAlt && AcceptCompletion())
            {
                return true;
            }
            EmitCursorKey('C', bShift, bAlt, bControl);
            return true;
        case VK_LEFT:
            EmitCursorKey('D', bShift, bAlt, bControl);
            return true;
        case VK_HOME:
            EmitCursorKey('H', bShift, bAlt, bControl);
            return true;
        case VK_END:
            EmitCursorKey('F', bShift, bAlt, bControl);
            return true;
        case VK_INSERT:
            EmitTildeKey(2, bShift, bAlt, bControl);
            return true;
        case VK_DELETE:
            EmitTildeKey(3, bShift, bAlt, bControl);
            return true;
        case VK_PRIOR:
            EmitTildeKey(5, bShift, bAlt, bControl);
            return true;
        case VK_NEXT:
            EmitTildeKey(6, bShift, bAlt, bControl);
            return true;
        case VK_TAB:
            if (bShift)
            {
                EmitUserBytes("\x1b[Z");
                return true;
            }
            return false;
        case VK_F1:
        case VK_F2:
        case VK_F3:
        case VK_F4:
        case VK_F5:
        case VK_F6:
        case VK_F7:
        case VK_F8:
        case VK_F9:
        case VK_F10:
        case VK_F11:
        case VK_F12:
            EmitFunctionKey(static_cast<int>(nKey - VK_F1 + 1), bShift, bAlt, bControl);
            return true;
        default:
            return false;
        }
    }

    void OnCharacter(wchar_t chCharacter)
    {
        if (chCharacter == 3 && m_nPendingCopyCharacters)
        {
            --m_nPendingCopyCharacters;
            return;
        }
        if (chCharacter == 22 && m_nPendingPasteCharacters)
        {
            --m_nPendingPasteCharacters;
            return;
        }
        if (chCharacter == 6 && std::exchange(m_bSuppressFindCharacter, false))
        {
            return;
        }
        const bool bControlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool bShiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (chCharacter == 27 && std::exchange(m_bSuppressFindEscape, false))
        {
            return;
        }
        if (chCharacter == 6 && bControlDown && bShiftDown)
        {
            return;
        }
        if (terminal::IsClipboardShortcutCharacter(chCharacter, bControlDown, bShiftDown))
        {
            return;
        }
        if (chCharacter == L'\r')
        {
            EmitUserBytes("\r");
            return;
        }
        if (chCharacter == L'\b')
        {
            EmitUserBytes(std::string_view("\x7f", 1));
            return;
        }
        if (chCharacter < 0x20)
        {
            if (chCharacter != L'\0')
            {
                const char chControl = static_cast<char>(chCharacter);
                EmitUserBytes(std::string_view(&chControl, 1));
            }
            return;
        }
        std::wstring sText;
        if (chCharacter >= 0xD800 && chCharacter <= 0xDBFF)
        {
            m_chPendingHighSurrogate = chCharacter;
            return;
        }
        if (chCharacter >= 0xDC00 && chCharacter <= 0xDFFF && m_chPendingHighSurrogate)
        {
            sText.push_back(m_chPendingHighSurrogate);
            m_chPendingHighSurrogate = 0;
        }
        else
        {
            m_chPendingHighSurrogate = 0;
        }
        sText.push_back(chCharacter);
        EmitTextInput(sText);
    }

    void OnSystemCharacter(wchar_t chCharacter)
    {
        // AltGr is reported as Ctrl+Alt on many keyboard layouts and
        // represents a printable character rather than an xterm Meta key.
        const bool bControl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (!bControl)
        {
            const std::weak_ptr<int> lifetime = m_pWindowLifetime;
            EmitUserBytes("\x1b");
            if (lifetime.expired())
            {
                return;
            }
        }
        OnCharacter(chCharacter);
    }

    void OnImeResult()
    {
        const HWND hWindow = m_hHwnd;
        HIMC hContext = ImmGetContext(hWindow);
        if (!hContext)
        {
            return;
        }
        std::wstring sText;
        {
            struct TContextScope
            {
                HWND m_hWindow;
                HIMC m_hContext;
                ~TContextScope()
                {
                    ImmReleaseContext(m_hWindow, m_hContext);
                }
            } tScope{hWindow, hContext};
            const LONG nBytes = ImmGetCompositionStringW(hContext, GCS_RESULTSTR, nullptr, 0);
            if (nBytes > 0)
            {
                sText.resize(static_cast<std::size_t>(nBytes) / sizeof(wchar_t), L'\0');
                ImmGetCompositionStringW(hContext, GCS_RESULTSTR, sText.data(), nBytes);
            }
        }
        // 在可能关闭标签的输入回调之前释放原窗口的IME上下文。
        if (!sText.empty())
        {
            EmitTextInput(sText);
        }
    }

    TextPoint PointFromMouse(int nX, int nY) const
    {
        const std::size_t nRow = std::min(RowCount() - 1, static_cast<std::size_t>(std::max(0, nY) / m_nCellHeight));
        std::size_t nColumn = std::min(ColumnCount() - 1, static_cast<std::size_t>(std::max(0, nX) / m_nCellWidth));
        const std::size_t nLineIndex = ViewStart() + nRow;
        // 中文等双列字符的右半部分是 width==0 的占位单元格。鼠标落在右半部分时必须
        // 回退到实际字形的起始列，否则选区端点会切进字符中间，出现只高亮/显示半个字。
        if (const terminal::TerminalLine *pLine = LineAt(nLineIndex);
            pLine && nColumn < pLine->cells.size() && pLine->cells[nColumn].width == 0 && nColumn > 0)
        {
            do
            {
                --nColumn;
            } while (nColumn > 0 && pLine->cells[nColumn].width == 0);
        }
        return {nLineIndex, nColumn};
    }

    bool RemoteMouseEnabled() const noexcept
    {
        return m_nViewOffset == 0 && State().mouse_mode() != terminal::MouseMode::None &&
               (GetKeyState(VK_SHIFT) & 0x8000) == 0;
    }

    std::pair<std::size_t, std::size_t> MouseCell(int nX, int nY) const
    {
        const std::size_t nColumn =
            std::min(ColumnCount(), static_cast<std::size_t>(std::max(0, nX) / m_nCellWidth) + 1);
        const std::size_t nRow = std::min(RowCount(), static_cast<std::size_t>(std::max(0, nY) / m_nCellHeight) + 1);
        return {nColumn, nRow};
    }

    void EmitMouse(int nButton, int nX, int nY, bool bRelease, bool bMotion = false)
    {
        const auto [column, row] = MouseCell(nX, nY);
        int nCode = nButton + (bMotion ? 32 : 0);
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0)
        {
            nCode += 16;
        }
        if ((GetKeyState(VK_MENU) & 0x8000) != 0)
        {
            nCode += 8;
        }
        if (State().sgr_mouse_encoding_enabled())
        {
            std::string sSequence = "\x1b[<";
            sSequence += std::to_string(nCode);
            sSequence += ';';
            sSequence += std::to_string(column);
            sSequence += ';';
            sSequence += std::to_string(row);
            sSequence += bRelease ? 'm' : 'M';
            EmitProtocolBytes(sSequence);
            return;
        }
        if (bRelease)
        {
            nCode = 3;
        }
        const auto tEncoded = [](int nValue)
        {
            return static_cast<char>(std::clamp(nValue + 32, 32, 255));
        };
        std::string sSequence{"\x1b[M", 3};
        sSequence.push_back(tEncoded(nCode));
        sSequence.push_back(tEncoded(static_cast<int>(std::min<std::size_t>(column, 223))));
        sSequence.push_back(tEncoded(static_cast<int>(std::min<std::size_t>(row, 223))));
        EmitProtocolBytes(sSequence);
    }

    void ClearSelectionForRemoteMouse()
    {
        if (m_bSelectionHasExtent)
        {
            // 选区可能跨行，焦点变化只重画光标行，不能依赖远端恰好回显。
            InvalidateContent();
        }
        m_tSelectionStart.reset();
        m_tSelectionEnd.reset();
        m_bSelectionHasExtent = false;
    }

    bool RemoteMouseButton(int nButton, int nX, int nY, bool bRelease)
    {
        if (!RemoteMouseEnabled())
        {
            return false;
        }
        ClearSelectionForRemoteMouse();
        EmitMouse(nButton, nX, nY, bRelease);
        return true;
    }

    bool BeginRemoteMouse(int nX, int nY)
    {
        if (!RemoteMouseEnabled())
        {
            return false;
        }
        ClearSelectionForRemoteMouse();
        m_bRemoteLeftDown = true;
        m_nLastRemoteMouseCell = MouseCell(nX, nY);
        EmitMouse(0, nX, nY, false);
        return true;
    }

    bool OnRemoteMouseMove(int nX, int nY)
    {
        if (m_bSelecting || !RemoteMouseEnabled())
        {
            return false;
        }
        const auto tMode = State().mouse_mode();
        if (tMode == terminal::MouseMode::Normal || (tMode == terminal::MouseMode::ButtonEvent && !m_bRemoteLeftDown))
        {
            return m_bRemoteLeftDown;
        }
        const auto tCell = MouseCell(nX, nY);
        if (tCell == m_nLastRemoteMouseCell)
        {
            return true;
        }
        m_nLastRemoteMouseCell = tCell;
        EmitMouse(m_bRemoteLeftDown ? 0 : 3, nX, nY, false, true);
        return true;
    }

    bool EndRemoteMouse(int nX, int nY)
    {
        if (!m_bRemoteLeftDown)
        {
            return false;
        }
        m_bRemoteLeftDown = false;
        m_nLastRemoteMouseCell = MouseCell(nX, nY);
        if (RemoteMouseEnabled())
        {
            EmitMouse(0, nX, nY, true);
        }
        return true;
    }

    void OnMouseWheel(short nDelta, int nX, int nY, UINT nKeys)
    {
        const std::weak_ptr<int> lifetime = m_pWindowLifetime;
        ClearCompletion();
        if (nDelta == 0)
        {
            return;
        }
        // 使用事件发生时的修饰键快照；分屏转发后不能用稍后的全局 Shift 状态改派输入。
        if (m_nViewOffset == 0 && State().mouse_mode() != terminal::MouseMode::None && (nKeys & MK_SHIFT) == 0)
        {
            const int nSteps = std::max(1, abs(nDelta) / WHEEL_DELTA);
            for (int nIndex = 0; nIndex < nSteps; ++nIndex)
            {
                EmitMouse(nDelta > 0 ? 64 : 65, nX, nY, false);
                if (lifetime.expired())
                {
                    return;
                }
            }
            return;
        }
        const int nLines = std::max(1, abs(nDelta) / WHEEL_DELTA * 3);
        if (nDelta > 0)
        {
            m_nViewOffset = std::min(HistorySize(), m_nViewOffset + static_cast<std::size_t>(nLines));
        }
        else
        {
            m_nViewOffset =
                m_nViewOffset > static_cast<std::size_t>(nLines) ? m_nViewOffset - static_cast<std::size_t>(nLines) : 0;
        }
        InvalidateContent(nullptr, FALSE);
    }

    void PlaceFindBar()
    {
        RECT tRc{};
        GetClientRect(m_hHwnd, &tRc);
        const int nWidth = std::min(static_cast<int>(tRc.right), detail::ScaleForDpi(220, detail::WindowDpi(m_hHwnd)));
        m_tFindBar.Place(std::max(0, static_cast<int>(tRc.right) - nWidth), 0, nWidth);
    }

    void ShowFindBar()
    {
        ClearCompletion();
        // 多标签终端只在实际搜索时分配输入框和自绘资源。
        if (!m_tFindBar.Hwnd())
        {
            if (!m_tFindBar.Create(m_hHwnd, m_hInstance, false))
            {
                return;
            }
            m_tFindBar.m_tAction = [this](detail::CFindBar::Action tAction)
            {
                if (tAction == detail::CFindBar::Action::Changed || tAction == detail::CFindBar::Action::Closed)
                {
                    PlaceFindBar();
                    InvalidateContent(nullptr, FALSE);
                }
                else
                {
                    Find(m_tFindBar.query(), tAction == detail::CFindBar::Action::Previous, m_tFindBar.MatchCase());
                }
            };
        }
        m_tFindBar.Show(false, m_hHwnd);
        PlaceFindBar();
    }

    bool Find(std::wstring_view sQuery, bool bBackwards, bool bMatchCase = false)
    {
        if (sQuery.empty())
        {
            m_tFindBar.Status(L"请输入查找内容");
            return false;
        }
        const auto tLess = [](TextPoint tA, TextPoint tB)
        {
            return tA.m_nLine < tB.m_nLine || (tA.m_nLine == tB.m_nLine && tA.m_nColumn < tB.m_nColumn);
        };
        const bool bRepeat =
            m_sLastFindQuery == sQuery && m_bLastFindCase == bMatchCase && m_bSelectionHasExtent && m_tSelectionStart;
        TextPoint tAnchor = m_tSelectionStart.value_or(TextPoint{ViewStart(), 0});
        m_sLastFindQuery = sQuery;
        m_bLastFindCase = bMatchCase;
        std::wstring sNeedle(sQuery);
        const auto tFold = [](wchar_t chValue)
        {
            return static_cast<wchar_t>(std::towlower(chValue));
        };
        if (!bMatchCase)
        {
            std::ranges::transform(sNeedle, sNeedle.begin(), tFold);
        }
        struct Match
        {
            TextPoint m_tFirst, m_tLast;
        };
        std::optional<Match> chosen, wrapped;
        // KMP 只保留查询长度的映射窗口，避免超长逻辑行复制整份历史；自动折行
        // 保持匹配状态，真正换行则重置。UTF-16 单元映射回真实宽字符单元格。
        std::vector<std::size_t> arPrefix(sNeedle.size());
        for (std::size_t nI = 1, tJ = 0; nI < sNeedle.size(); ++nI)
        {
            while (tJ && sNeedle[nI] != sNeedle[tJ])
            {
                tJ = arPrefix[tJ - 1];
            }
            if (sNeedle[nI] == sNeedle[tJ])
            {
                ++tJ;
            }
            arPrefix[nI] = tJ;
        }
        std::size_t nMatched = 0;
        std::vector<Match> arRecent(sNeedle.size());
        std::size_t nNextRecent = 0;
        const std::size_t nTotal = HistorySize() + m_tModel.screen().size();
        for (std::size_t nRow = 0; nRow < nTotal; ++nRow)
        {
            const auto *pLine = LineAt(nRow);
            if (!pLine)
            {
                continue;
            }
            if (!pLine->continuation)
            {
                nMatched = 0;
                nNextRecent = 0;
            }
            for (std::size_t nCol = 0; nCol < pLine->cells.size(); ++nCol)
            {
                const auto &tCell = pLine->cells[nCol];
                if (tCell.width == 0)
                {
                    continue;
                }
                for (auto tValue : CodepointText(tCell.codepoint))
                {
                    if (!bMatchCase)
                    {
                        tValue = tFold(tValue);
                    }
                    arRecent[nNextRecent] = {
                        {nRow, nCol},
                        {nRow, std::min(pLine->cells.size() - 1, nCol + std::max(1U, unsigned(tCell.width)) - 1)}};
                    nNextRecent = (nNextRecent + 1) % arRecent.size();
                    while (nMatched && sNeedle[nMatched] != tValue)
                    {
                        nMatched = arPrefix[nMatched - 1];
                    }
                    if (sNeedle[nMatched] == tValue)
                    {
                        ++nMatched;
                    }
                    if (nMatched != sNeedle.size())
                    {
                        continue;
                    }
                    Match tMatch{arRecent[nNextRecent].m_tFirst,
                                 arRecent[(nNextRecent + arRecent.size() - 1) % arRecent.size()].m_tLast};
                    // 顺序扫描时后向保留最后一个候选，前向保留第一个；同一行也可循环。
                    if (!wrapped || bBackwards)
                    {
                        wrapped = tMatch;
                    }
                    const bool bSuitable =
                        bBackwards ? tLess(tMatch.m_tFirst, tAnchor) || (!bRepeat && tMatch.m_tFirst == tAnchor)
                                   : tLess(tAnchor, tMatch.m_tFirst) || (!bRepeat && tMatch.m_tFirst == tAnchor);
                    if (bSuitable && (!chosen || bBackwards))
                    {
                        chosen = tMatch;
                    }
                    nMatched = arPrefix[nMatched - 1];
                }
            }
        }
        if (!chosen)
        {
            chosen = wrapped;
        }
        if (!chosen)
        {
            m_tFindBar.Status(L"未找到", true);
            return false;
        }
        m_tSelectionStart = chosen->m_tFirst;
        m_tSelectionEnd = chosen->m_tLast;
        m_bSelectionHasExtent = true;
        m_nSelectionHistoryRevision = State().scrollback_head_revision();
        const auto tHistory = HistorySize();
        m_nViewOffset = chosen->m_tFirst.m_nLine < tHistory ? tHistory - chosen->m_tFirst.m_nLine : 0;
        m_tFindBar.Status(L"已定位");
        InvalidateContent(nullptr, FALSE);
        return true;
    }

    std::wstring SelectedText() const
    {
        if (!m_bSelectionHasExtent || !m_tSelectionStart || !m_tSelectionEnd ||
            m_nSelectionHistoryRevision != State().scrollback_head_revision())
        {
            return {};
        }
        TextPoint tBegin = *m_tSelectionStart;
        TextPoint tEnd = *m_tSelectionEnd;
        if (tEnd.m_nLine < tBegin.m_nLine || (tEnd.m_nLine == tBegin.m_nLine && tEnd.m_nColumn < tBegin.m_nColumn))
        {
            std::swap(tBegin, tEnd);
        }
        const auto tTotalLines = HistorySize() + m_tModel.screen().size();
        if (tBegin.m_nLine >= tTotalLines)
        {
            return {};
        }
        tEnd.m_nLine = (std::min)(tEnd.m_nLine, tTotalLines - 1);
        std::wstring sResult;
        for (std::size_t nLineIndex = tBegin.m_nLine; nLineIndex <= tEnd.m_nLine; ++nLineIndex)
        {
            const terminal::TerminalLine *pLine = LineAt(nLineIndex);
            if (!pLine)
            {
                continue;
            }
            const std::size_t nFirst = nLineIndex == tBegin.m_nLine ? tBegin.m_nColumn : 0;
            // 空历史行会压缩成0个单元格。用互斥上界，不能size()-1下溢后访问cells[0]。
            const std::size_t nLast = nLineIndex == tEnd.m_nLine && tEnd.m_nColumn < pLine->cells.size()
                                          ? tEnd.m_nColumn + 1
                                          : pLine->cells.size();
            std::wstring sLineText;
            for (std::size_t nColumn = nFirst; nColumn < nLast; ++nColumn)
            {
                if (pLine->cells[nColumn].width == 0)
                {
                    continue;
                }
                sLineText += CodepointText(pLine->cells[nColumn].codepoint);
            }
            const auto *pNextLine = LineAt(nLineIndex + 1);
            const bool bSoftWrap = pNextLine && pNextLine->continuation;
            while (!bSoftWrap && !sLineText.empty() && sLineText.back() == L' ')
            {
                sLineText.pop_back();
            }
            sResult += sLineText;
            if (nLineIndex != tEnd.m_nLine && !bSoftWrap)
            {
                sResult += L"\r\n";
            }
        }
        return sResult;
    }

    void CopySelectionToClipboard() noexcept
    {
        try
        {
            const std::wstring sText = SelectedText();
            if (sText.empty() || sText.size() > (SIZE_MAX / sizeof(wchar_t)) - 1)
            {
                return;
            }
            const SIZE_T tBytes = (sText.size() + 1) * sizeof(wchar_t);
            HGLOBAL hMemory = GlobalAlloc(GMEM_MOVEABLE, tBytes);
            if (!hMemory)
            {
                return;
            }
            void *pDestination = GlobalLock(hMemory);
            if (!pDestination)
            {
                GlobalFree(hMemory);
                return;
            }
            memcpy(pDestination, sText.c_str(), tBytes);
            GlobalUnlock(hMemory);
            // 准备成功后才清空旧剪贴板；失败不泄漏句柄，也不让异常越过Win32窗口过程。
            if (!OpenClipboard(m_hHwnd))
            {
                GlobalFree(hMemory);
                return;
            }
            if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, hMemory))
            {
                GlobalFree(hMemory);
            }
            CloseClipboard();
        }
        catch (...)
        {
            core::LogWarn(L"SLink: terminal copy could not allocate selection text.\n");
        }
    }

    void PasteFromClipboard() noexcept
    {
        try
        {
            std::wstring sSource;
            TTemporaryTextWiper tWipeSource{sSource};
            {
                if (!OpenClipboard(m_hHwnd))
                {
                    return;
                }
                struct TClipboardScope
                {
                    ~TClipboardScope()
                    {
                        CloseClipboard();
                    }
                } tClipboard;
                const auto tData = GetClipboardData(CF_UNICODETEXT);
                if (!tData)
                {
                    return;
                }
                const auto tBytes = GlobalSize(tData);
                if (tBytes < sizeof(wchar_t) || tBytes % sizeof(wchar_t))
                {
                    return;
                }
                const auto *pText = static_cast<const wchar_t *>(GlobalLock(tData));
                if (!pText)
                {
                    return;
                }
                struct TTextScope
                {
                    HANDLE m_hData;
                    ~TTextScope()
                    {
                        GlobalUnlock(m_hData);
                    }
                } tLock{tData};
                const auto tUnits = (std::min)(tBytes / sizeof(wchar_t), nKMaximumPasteBytes + 1);
                const auto *pEnd = std::char_traits<wchar_t>::find(pText, tUnits, L'\0');
                if (!pEnd || static_cast<std::size_t>(pEnd - pText) > nKMaximumPasteBytes)
                {
                    core::LogWarn(L"SLink: terminal paste exceeds the input limit or is unterminated.\n");
                    return;
                }
                sSource.assign(pText, pEnd);
            }
            // 不在规范化/转码或用户输入回调期间持有全局剪贴板与句柄锁。
            auto tNormalized = terminal::NormalizePasteLineEndings(sSource);
            TTemporaryTextWiper tWipeNormalized{tNormalized};
            if (tNormalized.empty())
            {
                return;
            }
            const auto tEncoding = m_tOutput.encoding();
            const auto tOverhead = BracketedPaste() ? std::size_t{12} : std::size_t{};
            const auto tEncodedSize =
                WideCharToMultiByte(tEncoding == terminal::TerminalEncoding::Utf8 ? CP_UTF8 : 54936,
                                    WC_ERR_INVALID_CHARS,
                                    tNormalized.data(),
                                    static_cast<int>(tNormalized.size()),
                                    nullptr,
                                    0,
                                    nullptr,
                                    nullptr);
            if (tEncodedSize > 0 && static_cast<std::size_t>(tEncodedSize) > nKMaximumPasteBytes - tOverhead)
            {
                core::LogWarn(L"SLink: encoded terminal paste exceeds the input limit.\n");
                return;
            }
            m_tInputCodec.SetEncoding(tEncoding);
            auto tEncoded = m_tInputCodec.EncodeText(tNormalized);
            if (!tEncoded)
            {
                ::SLink::ui::ShowMessageDialog(GetAncestor(m_hHwnd, GA_ROOT),
                                               tEncoded.status().message().c_str(),
                                               L"终端字符集",
                                               MB_OK | MB_ICONWARNING);
                return;
            }
            auto &tPayload = tEncoded.value();
            TTemporaryTextWiper tWipePayload{tPayload};
            if (tOverhead)
            {
                tPayload.insert(0, "\x1b[200~");
                tPayload.append("\x1b[201~");
            }
            EmitUserBytes(tPayload, true, tNormalized);
        }
        catch (...)
        {
            core::LogWarn(L"SLink: terminal paste was rejected after allocation failure.\n");
        }
    }

    static void FinishOsc52Confirmation(Impl *pCurrent, const std::weak_ptr<int> &lifetime) noexcept
    {
        bAnyOsc52ConfirmationActive = false;
        if (!lifetime.expired())
        {
            pCurrent->m_bOsc52ConfirmationActive = false;
        }
        auto tWaiting = std::move(arOsc52WaitingControls);
        arOsc52WaitingControls = {};
        // 其他终端先取得下一轮机会，防止一个持续发 OSC 的终端饿死已经等候的标签。
        for (const auto &tItem : tWaiting)
        {
            if (!tItem.m_pOwner || tItem.m_pLifetime.expired())
            {
                continue;
            }
            tItem.m_pOwner->m_bOsc52WaitingForConfirmation = false;
            tItem.m_pOwner->ScheduleOsc52Confirmation();
        }
        if (!lifetime.expired())
        {
            pCurrent->ScheduleOsc52Confirmation();
        }
    }

    void ProcessOsc52Confirmation() noexcept
    {
        m_bOsc52ConfirmationPosted = false;
        if (m_nHostMoveDepth || m_bProcessingFeeds || m_bOsc52ConfirmationActive || m_arPendingOsc52.empty())
        {
            return;
        }
        if (bAnyOsc52ConfirmationActive)
        {
            ScheduleOsc52Confirmation();
            return;
        }
        // 回调可以泵消息，甚至关闭标签/销毁整个控件。只携带局部事件和弱生命标记
        // 越过确认边界；返回后先检查标记，绝不能再触碰已释放的 Impl。
        const std::weak_ptr<int> lifetime = m_pWindowLifetime;
        const HWND hWindow = m_hHwnd;
        const auto tOwnerRevision = m_nHostMoveRevision;
        m_bOsc52ConfirmationActive = true;
        bAnyOsc52ConfirmationActive = true;
        struct TConfirmationScope
        {
            Impl *m_pSelf;
            std::weak_ptr<int> m_pLifetime;
            ~TConfirmationScope()
            {
                FinishOsc52Confirmation(m_pSelf, m_pLifetime);
            }
        } tScope{this, lifetime};
        try
        {
            auto tEvent = std::move(m_arPendingOsc52.front());
            m_arPendingOsc52.erase(m_arPendingOsc52.begin());
            m_nPendingOsc52Bytes -= tEvent.selection.size() + tEvent.encoded_data.size();
            if (m_arPendingOsc52.empty())
            {
                std::vector<terminal::TerminalEvent>{}.swap(m_arPendingOsc52);
            }
            auto tCallback = m_tOsc52Callback;
            bool bApproved{};
            if (tCallback)
            {
                bApproved = tCallback(tEvent);
            }
            else
            {
                bApproved = ::SLink::ui::ShowMessageDialog(GetAncestor(hWindow, GA_ROOT),
                                                           L"远程服务器请求写入 Windows 剪贴板。\r\n是否允许本次操作？",
                                                           L"SLink · OSC 52 安全确认",
                                                           MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
            }
            if (lifetime.expired())
            {
                return;
            }
            if (bApproved && tOwnerRevision != m_nHostMoveRevision)
            {
                // 模态回调若泵消息并迁移了标签，旧宿主上的同意不能写入剪贴板。
                // 在新宿主重新确认；队列仍遵守原有项数和字节上限，满时安全拒绝。
                const auto tBytes = tEvent.selection.size() + tEvent.encoded_data.size();
                if (m_arPendingOsc52.size() < nKMaximumPendingOsc52Requests &&
                    tBytes <= nKMaximumPendingOsc52Bytes - m_nPendingOsc52Bytes)
                {
                    m_arPendingOsc52.insert(m_arPendingOsc52.begin(), std::move(tEvent));
                    m_nPendingOsc52Bytes += tBytes;
                }
                return;
            }
            if (bApproved)
            {
                const auto tDecoded = DecodeBase64(tEvent.encoded_data);
                if (tDecoded)
                {
                    WriteUtf8Clipboard(hWindow, *tDecoded);
                }
            }
        }
        catch (...)
        {
            // 单次拒绝/失败不能打断后续终端字节，也不能让异常穿出 Win32 回调。
            core::LogWarn(L"SLink: clipboard confirmation was declined after an error.\n");
        }
    }

    void OnTerminalEvent(const terminal::TerminalEvent &tEvent)
    {
        if (tEvent.type == terminal::TerminalEventType::WorkingDirectoryReport)
        {
            // 仅来自当前远端传输流；SLink 状态文字不能伪造目录。报告只是被动线索，
            // 不触发网络命令，也不能越过 tracker 的提示符身份/输入回显安全边界。
            if (m_bProcessingTransportOutput && !m_bDirectoryReportSourceTainted && m_bClientCompletionEnabled &&
                !State().alternate_screen_active())
            {
                try
                {
                    if (m_tCommandTracker.ObserveWorkingDirectoryReport(tEvent.reported_host,
                                                                        tEvent.reported_directory))
                    {
                        ClearCompletion();
                    }
                }
                catch (...)
                {
                    m_tCommandTracker.InvalidateWorkingDirectory();
                    m_tCommandTracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
                    ClearCompletion();
                    core::LogWarn(L"SLink: passive directory observation was skipped.\n");
                }
            }
            return;
        }
        if (tEvent.type != terminal::TerminalEventType::Osc52ClipboardRequest || tEvent.encoded_data == "?")
        {
            return;
        }
        const auto tBytes = tEvent.selection.size() + tEvent.encoded_data.size();
        if (m_arPendingOsc52.size() >= nKMaximumPendingOsc52Requests ||
            tBytes > nKMaximumPendingOsc52Bytes - m_nPendingOsc52Bytes)
        {
            return;
        }
        try
        {
            m_arPendingOsc52.push_back(tEvent);
            m_nPendingOsc52Bytes += tBytes;
        }
        catch (...)
        {
            core::LogWarn(L"SLink: clipboard confirmation queue was full.\n");
        }
        // 此时通常仍在 ProcessPendingFeeds 内；统一由其收尾安排一次独立 UI 消息。
        ScheduleOsc52Confirmation();
    }
};

TerminalControl::TerminalControl() : m_pImpl(std::make_unique<Impl>())
{
}
TerminalControl::~TerminalControl()
{
    if (m_pImpl->m_hHwnd && IsWindow(m_pImpl->m_hHwnd))
    {
        DestroyWindow(m_pImpl->m_hHwnd);
    }
}

bool TerminalControl::Create(HWND hParent, HINSTANCE instance, int nControlId)
{
    m_pImpl->m_hInstance = instance;
    if (!Impl::Register(instance))
    {
        return false;
    }
    m_pImpl->m_hHwnd = CreateWindowExW(0,
                                       chKTerminalControlClass,
                                       L"",
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                                       0,
                                       0,
                                       0,
                                       0,
                                       hParent,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(nControlId)),
                                       instance,
                                       m_pImpl.get());
    return m_pImpl->m_hHwnd != nullptr;
}

void TerminalControl::SetBounds(int nX, int nY, int nWidth, int nHeight)
{
    RECT tCurrent{};
    if (GetWindowRect(m_pImpl->m_hHwnd, &tCurrent))
    {
        MapWindowPoints(nullptr, GetParent(m_pImpl->m_hHwnd), reinterpret_cast<POINT *>(&tCurrent), 2);
        if (tCurrent.left == nX && tCurrent.top == nY && tCurrent.right - tCurrent.left == nWidth &&
            tCurrent.bottom - tCurrent.top == nHeight)
        {
            return;
        }
    }
    MoveWindow(m_pImpl->m_hHwnd, nX, nY, nWidth, nHeight, !m_pImpl->m_nHostMoveDepth);
}

void TerminalControl::BeginHostMove() noexcept
{
    m_pImpl->BeginHostMove();
}

void TerminalControl::EndHostMove(bool bRestoreFocus) noexcept
{
    m_pImpl->EndHostMove(bRestoreFocus);
}

bool TerminalControl::host_move_in_progress() const noexcept
{
    return m_pImpl->m_nHostMoveDepth != 0;
}

void TerminalControl::Show(bool bVisible)
{
    const bool bAlreadyVisible = (GetWindowLongPtrW(m_pImpl->m_hHwnd, GWL_STYLE) & WS_VISIBLE) != 0;
    if (bVisible)
    {
        KillTimer(m_pImpl->m_hHwnd, tKHiddenBufferTimerId);
        m_pImpl->m_tHiddenBufferDeadline = {};
        if (bAlreadyVisible)
        {
            return;
        }
    }
    if (!bVisible)
    {
        m_pImpl->ClearCompletion();
        m_pImpl->ReleaseBackBuffer();
    }
    ShowWindow(m_pImpl->m_hHwnd, bVisible ? SW_SHOW : SW_HIDE);
    if (bVisible)
    {
        // 显示只请求呈现；输出、选区、主题等真实变化由 InvalidateContent 单独记账。
        InvalidateRect(m_pImpl->m_hHwnd, nullptr, FALSE);
    }
}

std::size_t TerminalControl::HideForPageSwitch(std::size_t nBufferBudgetBytes)
{
    const bool bWasVisible = (GetWindowLongPtrW(m_pImpl->m_hHwnd, GWL_STYLE) & WS_VISIBLE) != 0;
    m_pImpl->ClearCompletion();
    // 已隐藏的标签不能因反复切页取得新租期；只保留本次离开的活动画布。
    const auto tWidth = static_cast<std::size_t>((std::max)(0, m_pImpl->m_nBufferWidth));
    const auto tHeight = static_cast<std::size_t>((std::max)(0, m_pImpl->m_nBufferHeight));
    const bool bFits = tWidth && tHeight && tWidth <= nBufferBudgetBytes / 4 / tHeight;
    ShowWindow(m_pImpl->m_hHwnd, SW_HIDE);
    if (!bWasVisible || !m_pImpl->m_hBufferBitmap || !bFits)
    {
        m_pImpl->ReleaseBackBuffer();
        return 0;
    }
    m_pImpl->m_tHiddenBufferDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(nKHiddenBufferReuseMs);
    if (!SetTimer(m_pImpl->m_hHwnd, tKHiddenBufferTimerId, nKHiddenBufferReuseMs, nullptr))
    {
        m_pImpl->ReleaseBackBuffer();
        return 0;
    }
    return tWidth * tHeight * 4;
}

void TerminalControl::ApplyTheme()
{
    m_pImpl->ApplyTheme();
}
void TerminalControl::SetScrollbackByteLimit(const std::size_t nBytes)
{
    const auto tPrevious = m_pImpl->HistorySize();
    m_pImpl->m_tModel.set_scrollback_byte_limit(nBytes);
    if (m_pImpl->HistorySize() != tPrevious)
    {
        m_pImpl->m_nViewOffset = std::min(m_pImpl->m_nViewOffset, m_pImpl->HistorySize());
        m_pImpl->ResetGridSelection();
        if (m_pImpl->m_hHwnd)
        {
            m_pImpl->InvalidateContent(nullptr, FALSE);
        }
    }
}
std::size_t TerminalControl::scrollback_bytes() const noexcept
{
    return m_pImpl->State().scrollback_bytes();
}
std::size_t TerminalControl::scrollback_byte_limit() const noexcept
{
    return m_pImpl->State().scrollback_byte_limit();
}
bool TerminalControl::has_back_buffer() const noexcept
{
    return m_pImpl->m_hBufferBitmap != nullptr;
}

TerminalMemoryStatistics TerminalControl::memory_statistics() const
{
    TerminalMemoryStatistics tResult;
    for (const auto &tLine : m_pImpl->m_tModel.screen())
    {
        tResult.screen_cell_bytes += tLine.cells.storage_bytes();
    }
    tResult.scrollback_bytes = scrollback_bytes();
    if (m_pImpl->m_hBufferBitmap)
    {
        tResult.back_buffer_bytes =
            static_cast<std::size_t>(m_pImpl->m_nBufferWidth) * static_cast<std::size_t>(m_pImpl->m_nBufferHeight) * 4;
    }
    const auto tPending = m_pImpl->m_tOutput.statistics();
    tResult.pending_feed_bytes = tPending.bytes;
    tResult.pending_feed_capacity_bytes = tPending.capacity_bytes;
    return tResult;
}

TerminalFeedSchedulingStatistics TerminalControl::feed_scheduling_statistics()
{
    return CTerminalFeedScheduler::Current().Statistics();
}

void TerminalControl::FeedTransportBytes(const std::string_view sBytes)
{
    m_pImpl->QueueFeed(Impl::FeedKind::transport, sBytes);
}

void TerminalControl::FeedUtf8(const std::string_view sBytes)
{
    m_pImpl->QueueFeed(Impl::FeedKind::utf8, sBytes);
}

TerminalFeedStatistics TerminalControl::pending_feed_statistics() const
{
    const auto tStatistics = m_pImpl->m_tOutput.statistics();
    return {tStatistics.bytes, tStatistics.blocks};
}

bool TerminalControl::output_backpressured() const
{
    return m_pImpl->m_tOutput.backpressured();
}

void TerminalControl::SetOutputResumeCallback(std::function<void()> tCallback)
{
    m_pImpl->m_tOutput.SetResumeCallback(std::move(tCallback));
}

void TerminalControl::SetTransportEncoding(const terminal::TerminalEncoding tEncoding)
{
    m_pImpl->QueueEncodingSwitch(tEncoding);
}

void TerminalControl::SetTransportEncodingCallback(std::function<void()> tCallback)
{
    m_pImpl->m_tTransportEncodingCallback = std::move(tCallback);
}

terminal::TerminalEncoding TerminalControl::transport_encoding() const noexcept
{
    return m_pImpl->m_tOutput.encoding();
}

TerminalTransportSnapshot TerminalControl::transport_snapshot() const
{
    const auto tSnapshot = m_pImpl->m_tOutput.snapshot();
    return {tSnapshot.encoding, tSnapshot.transport_generation};
}

void TerminalControl::SetInputCallback(InputCallback tCallback)
{
    // 兼容只观察输入的控件/测试调用者；实际会拒绝输入的生产端使用显式回执接口。
    if (!tCallback)
    {
        m_pImpl->m_tInputCallback = {};
        return;
    }
    m_pImpl->m_tInputCallback = [tCallback = std::move(tCallback)](TerminalInputEvent tEvent)
    {
        tCallback(tEvent);
        return true;
    };
}

void TerminalControl::SetInputEnqueueCallback(InputEnqueueCallback tCallback)
{
    m_pImpl->m_tInputCallback = std::move(tCallback);
}

void TerminalControl::SetResizeCallback(ResizeCallback tCallback)
{
    m_pImpl->m_tResizeCallback = std::move(tCallback);
}

void TerminalControl::SetOsc52PromptCallback(Osc52PromptCallback tCallback)
{
    m_pImpl->m_tOsc52Callback = std::move(tCallback);
}

void TerminalControl::SetCompletionQueryCallback(std::function<void(std::uint64_t)> nCallback)
{
    m_pImpl->ClearCompletion();
    m_pImpl->m_nCompletionQuery = std::move(nCallback);
    m_pImpl->ScheduleCompletion();
}

bool TerminalControl::has_completion_suggestion() const noexcept
{
    return m_pImpl->HasVisibleSuggestion();
}

std::uint64_t TerminalControl::completion_revision() const noexcept
{
    return m_pImpl->m_nCompletionRevision;
}

bool TerminalControl::completion_query_allowed() const noexcept
{
    return m_pImpl->CompletionAllowed();
}

void TerminalControl::RequestCompletionQuery()
{
    m_pImpl->ScheduleCompletion();
}

void TerminalControl::EnableClientCompletion(bool bEnabled, std::function<void(std::string)> sSubmitted)
{
    m_pImpl->ClearCompletion();
    m_pImpl->m_tCommandTracker.Suspend();
    m_pImpl->m_bClientCompletionEnabled = bEnabled;
    m_pImpl->m_sSubmittedCommand = bEnabled ? std::move(sSubmitted) : std::function<void(std::string)>{};
    m_pImpl->m_tSubmittedCommandContext = {};
    if (!bEnabled)
    {
        m_pImpl->m_tCommandTracker.InvalidateWorkingDirectory();
    }
    if (bEnabled)
    {
        const std::weak_ptr<int> lifetime = m_pImpl->m_pWindowLifetime;
        m_pImpl->ProcessPendingFeeds();
        if (lifetime.expired())
        {
            return;
        }
        m_pImpl->m_tModel.synchronize_cursor_row();
        if (!m_pImpl->m_bClientRequiresRemoteLine)
        {
            try
            {
                m_pImpl->m_tCommandTracker.Observe(m_pImpl->m_tModel.screen(),
                                                   m_pImpl->m_tModel.cursor(),
                                                   m_pImpl->State().alternate_screen_active(),
                                                   m_pImpl->State().mouse_mode() != terminal::MouseMode::None);
            }
            catch (...)
            {
                m_pImpl->m_tCommandTracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
            }
        }
    }
}

void TerminalControl::EnableClientCompletionWithContext(
    bool bEnabled, std::function<void(terminal::SubmittedClientCommand)> tSubmitted)
{
    const std::weak_ptr<int> lifetime = m_pImpl->m_pWindowLifetime;
    EnableClientCompletion(bEnabled);
    if (!lifetime.expired() && bEnabled)
    {
        m_pImpl->m_tSubmittedCommandContext = std::move(tSubmitted);
    }
}

void TerminalControl::SetCompletionVerifiedHomeDirectory(std::string_view sHome)
{
    const auto tBefore = m_pImpl->m_tCommandTracker.working_directory().revision;
    if (sHome.empty())
    {
        m_pImpl->m_tCommandTracker.InvalidateWorkingDirectory();
    }
    else
    {
        m_pImpl->m_tCommandTracker.SetVerifiedHomeDirectory(sHome);
    }
    if (m_pImpl->m_tCommandTracker.working_directory().revision != tBefore)
    {
        m_pImpl->ClearCompletion();
        m_pImpl->ScheduleCompletion();
    }
}

terminal::WorkingDirectorySnapshot TerminalControl::completion_working_directory() const
{
    return m_pImpl->m_tCommandTracker.working_directory();
}

void TerminalControl::ResetClientCompletionSession()
{
    m_pImpl->ClearCompletion();
    m_pImpl->m_tCommandTracker.Reset();
    m_pImpl->m_bClientRequiresRemoteLine = true;
}

std::optional<TerminalCompletionSnapshot> TerminalControl::CaptureClientCompletion()
{
    const std::weak_ptr<int> lifetime = m_pImpl->m_pWindowLifetime;
    m_pImpl->ProcessPendingFeeds();
    if (lifetime.expired())
    {
        return std::nullopt;
    }
    if (!m_pImpl->m_bClientCompletionEnabled || !m_pImpl->CompletionAllowed())
    {
        return std::nullopt;
    }
    auto tPrefix = m_pImpl->m_tCommandTracker.QueryPrefix();
    if (!tPrefix || tPrefix->empty())
    {
        return std::nullopt;
    }
    TTemporaryTextWiper tWipe{*tPrefix};
    const auto tOutput = m_pImpl->m_tOutput.snapshot();
    if (tOutput.pending)
    {
        SecureZeroMemory(tPrefix->data(), tPrefix->size() * sizeof(wchar_t));
        return std::nullopt;
    }
    TerminalCompletionSnapshot tResult;
    tResult.prefix = *tPrefix;
    SecureZeroMemory(tPrefix->data(), tPrefix->size() * sizeof(wchar_t));
    tResult.input_revision = m_pImpl->m_nCompletionRevision;
    tResult.output_generation = tOutput.output_generation;
    tResult.model_generation = m_pImpl->m_nModelGeneration;
    tResult.tracker_revision = m_pImpl->m_tCommandTracker.revision();
    tResult.transport = {tOutput.encoding, tOutput.transport_generation};
    tResult.cursor = m_pImpl->m_tModel.cursor();
    tResult.directory = m_pImpl->m_tCommandTracker.working_directory();
    tResult.rows = m_pImpl->RowCount();
    tResult.columns = m_pImpl->ColumnCount();
    return tResult;
}

bool TerminalControl::TryAcceptClientCompletion(const TerminalCompletionSnapshot &tExpected,
                                                std::wstring_view sSuffix,
                                                const std::function<bool(std::string_view)> &sEnqueue)
{
    bool bAccepted{};
    const std::weak_ptr<int> lifetime = m_pImpl->m_pWindowLifetime;
    try
    {
        const auto tCurrent = CaptureClientCompletion();
        if (lifetime.expired())
        {
            return false;
        }
        if (!tCurrent || !sEnqueue || !m_pImpl->SuggestionFits(sSuffix) || tCurrent->prefix != tExpected.prefix ||
            tCurrent->input_revision != tExpected.input_revision ||
            tCurrent->output_generation != tExpected.output_generation ||
            tCurrent->model_generation != tExpected.model_generation ||
            tCurrent->tracker_revision != tExpected.tracker_revision || tCurrent->directory != tExpected.directory ||
            tCurrent->transport.generation != tExpected.transport.generation ||
            tCurrent->transport.encoding != tExpected.transport.encoding ||
            tCurrent->cursor.row != tExpected.cursor.row || tCurrent->cursor.column != tExpected.cursor.column ||
            tCurrent->rows != tExpected.rows || tCurrent->columns != tExpected.columns)
        {
            return false;
        }
        m_pImpl->m_tInputCodec.SetEncoding(tCurrent->transport.encoding);
        auto tEncoded = m_pImpl->m_tInputCodec.EncodeText(sSuffix);
        if (!tEncoded || tEncoded.value().empty())
        {
            return false;
        }
        TTemporaryTextWiper tWipe{tEncoded.value()};
        try
        {
            bAccepted = m_pImpl->m_tOutput.TryEnqueueInput(
                {tExpected.transport.encoding, tExpected.transport.generation, tExpected.output_generation, false},
                [&]
                {
                    return sEnqueue(tEncoded.value());
                });
        }
        catch (...)
        {
            bAccepted = false;
        }
        SecureZeroMemory(tEncoded.value().data(), tEncoded.value().size());
        if (bAccepted)
        {
            // 已提交不能再报告失败/补发Right；记账异常只停用当前行并清除敏感暂存。
            try
            {
                m_pImpl->m_tCommandTracker.OnInput(terminal::ClientCommandInputKind::Text, sSuffix);
            }
            catch (...)
            {
                m_pImpl->m_tCommandTracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
            }
            m_pImpl->ClearCompletion();
        }
        return bAccepted;
    }
    catch (...)
    {
        if (lifetime.expired())
        {
            return bAccepted;
        }
        m_pImpl->m_tCommandTracker.Suspend(terminal::ClientCompletionReason::ResourceFailure);
        m_pImpl->ClearCompletion();
        return bAccepted;
    }
}

bool TerminalControl::SetCompletionSuggestion(std::wstring sSuffix,
                                              std::uint64_t nExpectedRevision,
                                              std::wstring_view sExpectedPrefix,
                                              CompletionAcceptCallback tAccept,
                                              CompletionRejectCallback tReject)
{
    // 网络输出与查询结果使用不同消息入口；先消费已到达的字节，避免把建议绘制在
    // 旧光标上。输入代次仍必须一致，关闭/切换/继续输入后的旧结果一律丢弃。
    const std::weak_ptr<int> lifetime = m_pImpl->m_pWindowLifetime;
    m_pImpl->ProcessPendingFeeds();
    if (lifetime.expired())
    {
        if (!sSuffix.empty())
        {
            SecureZeroMemory(sSuffix.data(), sSuffix.size() * sizeof(wchar_t));
        }
        return false;
    }
    if (sSuffix.empty() || !tAccept || nExpectedRevision != m_pImpl->m_nCompletionRevision ||
        !m_pImpl->CompletionAllowed() || !m_pImpl->SuggestionFits(sSuffix))
    {
        if (!sSuffix.empty())
        {
            SecureZeroMemory(sSuffix.data(), sSuffix.size() * sizeof(wchar_t));
        }
        return false;
    }
    if (!sExpectedPrefix.empty())
    {
        // 屏幕是本机命令区的一致性检查；这里不宣称知道远端 Readline 内部状态。
        // 网络回显尚未到齐或后台输出改变了光标所在行时，宁可不显示旧建议。
        const auto tColumns = terminal::InlineSuggestionColumns(sExpectedPrefix);
        const auto tCursor = m_pImpl->m_tModel.cursor();
        const auto *pLine = m_pImpl->LineAt(m_pImpl->ViewStart() + tCursor.row);
        bool bMatches = tColumns && *tColumns <= tCursor.column && pLine;
        auto tColumn = bMatches ? tCursor.column - *tColumns : 0;
        for (const auto tCh : sExpectedPrefix)
        {
            if (!bMatches || tColumn >= pLine->cells.size() || pLine->cells[tColumn].codepoint != tCh)
            {
                bMatches = false;
                break;
            }
            tColumn += *terminal::InlineSuggestionColumns(std::wstring_view(&tCh, 1));
        }
        if (!bMatches)
        {
            SecureZeroMemory(sSuffix.data(), sSuffix.size() * sizeof(wchar_t));
            return false;
        }
    }
    m_pImpl->m_tInputCodec.SetEncoding(transport_encoding());
    auto tEncoded = m_pImpl->m_tInputCodec.EncodeText(sSuffix);
    if (!tEncoded)
    {
        SecureZeroMemory(sSuffix.data(), sSuffix.size() * sizeof(wchar_t));
        return false;
    }
    SecureZeroMemory(tEncoded.value().data(), tEncoded.value().size());
    m_pImpl->ClearCompletion(false);
    m_pImpl->m_tCompletionSensitive.emplace();
    m_pImpl->m_nSuggestionRevision = nExpectedRevision;
    m_pImpl->m_tSuggestionCursor = m_pImpl->m_tModel.cursor();
    m_pImpl->m_sCompletionSuffix = std::move(sSuffix);
    m_pImpl->m_tCompletionAccept = std::move(tAccept);
    m_pImpl->m_tCompletionReject = std::move(tReject);
    const auto tCursor = m_pImpl->m_tSuggestionCursor;
    RECT tRow{0,
              static_cast<LONG>(tCursor.row * m_pImpl->m_nCellHeight),
              static_cast<LONG>(m_pImpl->ColumnCount() * m_pImpl->m_nCellWidth),
              static_cast<LONG>((tCursor.row + 1) * m_pImpl->m_nCellHeight)};
    m_pImpl->InvalidateContent(&tRow, FALSE);
    return true;
}

bool TerminalControl::SetCompletionSuggestions(std::vector<CompletionSuggestion> arCandidates,
                                               std::uint64_t nExpectedRevision,
                                               std::wstring_view sExpectedPrefix)
{
    const std::weak_ptr<int> lifetime = m_pImpl->m_pWindowLifetime;
    m_pImpl->ProcessPendingFeeds();
    if (lifetime.expired())
    {
        return false;
    }
    // 迟到批次不得清掉新代次的建议；同代次的新批次则完整替换旧显示（包括空结果）。
    if (nExpectedRevision != m_pImpl->m_nCompletionRevision)
    {
        return false;
    }
    auto tSelectedSuffix = m_pImpl->m_sCompletionSuffix;
    TTemporaryTextWiper tWipeSelected{tSelectedSuffix};
    const auto tListOpen = m_pImpl->m_bCompletionListOpen;
    m_pImpl->ClearCompletion(false);
    std::vector<CompletionSuggestion> arValid;
    arValid.reserve((std::min)(arCandidates.size(), std::size_t{5}));
    m_pImpl->m_tInputCodec.SetEncoding(transport_encoding());
    for (auto &tCandidate : arCandidates)
    {
        // 后续校验补位即便挤满前五项，也为用户已选中的候选保留一个位置。
        if (arValid.size() == 5 && tCandidate.suffix != tSelectedSuffix)
        {
            continue;
        }
        if (!tCandidate.accept || !CanDisplayCompletionSuggestion(tCandidate.suffix) ||
            (tCandidate.expires_at != std::chrono::steady_clock::time_point{} &&
             std::chrono::steady_clock::now() >= tCandidate.expires_at))
        {
            continue;
        }
        if (std::ranges::any_of(arValid,
                                [&](const auto &tItem)
                                {
                                    return tItem.suffix == tCandidate.suffix;
                                }))
        {
            continue;
        }
        if (arValid.size() == 5)
        {
            arValid.back() = std::move(tCandidate);
        }
        else
        {
            arValid.push_back(std::move(tCandidate));
        }
    }
    if (arValid.empty() ||
        !SetCompletionSuggestion(
            arValid.front().suffix, nExpectedRevision, sExpectedPrefix, arValid.front().accept, arValid.front().reject))
    {
        return false;
    }
    m_pImpl->m_arCompletionCandidates = std::move(arValid);
    // 路径校验完成后补位，不把用户已选中的普通候选跳回第一项。
    const auto tRetained =
        std::ranges::find(m_pImpl->m_arCompletionCandidates, tSelectedSuffix, &CompletionSuggestion::suffix);
    m_pImpl->m_bCompletionListOpen = tListOpen;
    if (tRetained != m_pImpl->m_arCompletionCandidates.end())
    {
        m_pImpl->SelectCompletionCandidate(
            static_cast<std::size_t>(tRetained - m_pImpl->m_arCompletionCandidates.begin()));
    }
    const auto tPopup = m_pImpl->CompletionPopupBounds();
    if (tPopup.bottom > tPopup.top)
    {
        m_pImpl->InvalidateContent(&tPopup, FALSE);
    }
    m_pImpl->ArmCompletionExpiry();
    return true;
}

bool TerminalControl::CanDisplayCompletionSuggestion(std::wstring_view sSuffix) const noexcept
{
    try
    {
        if (sSuffix.empty() || !m_pImpl->CompletionAllowed() || !m_pImpl->SuggestionFits(sSuffix))
        {
            return false;
        }
        terminal::TerminalSessionCodec tCodec;
        tCodec.SetEncoding(transport_encoding());
        auto tEncoded = tCodec.EncodeText(sSuffix);
        if (!tEncoded)
        {
            return false;
        }
        TTemporaryTextWiper tWipe{tEncoded.value()};
        return !tEncoded.value().empty();
    }
    catch (...)
    {
        return false;
    }
}

std::size_t TerminalControl::completion_candidate_count() const noexcept
{
    return m_pImpl->m_arCompletionCandidates.size();
}

bool TerminalControl::completion_candidates_visible() const noexcept
{
    const auto tBounds = m_pImpl->CompletionPopupBounds();
    return m_pImpl->HasVisibleSuggestion() && tBounds.bottom > tBounds.top;
}

terminal::ClientCompletionReason TerminalControl::client_completion_reason() const noexcept
{
    return m_pImpl->CompletionReason();
}

void TerminalControl::ClearCompletionSuggestion()
{
    m_pImpl->ClearCompletion();
}

void TerminalControl::CopySelection()
{
    m_pImpl->CopySelectionToClipboard();
}
std::wstring TerminalControl::SelectionText() const
{
    return m_pImpl->SelectedText();
}
void TerminalControl::PasteClipboard()
{
    m_pImpl->PasteFromClipboard();
}
bool TerminalControl::FindNext(std::wstring_view sQuery, bool bBackwards, bool bMatchCase)
{
    return m_pImpl->Find(sQuery, bBackwards, bMatchCase);
}
void TerminalControl::ShowFindBar()
{
    m_pImpl->ShowFindBar();
}
HWND TerminalControl::hwnd() const noexcept
{
    return m_pImpl->m_hHwnd;
}
std::size_t TerminalControl::rows() const noexcept
{
    return m_pImpl->RowCount();
}
std::size_t TerminalControl::columns() const noexcept
{
    return m_pImpl->ColumnCount();
}

} // namespace SLink::ui
