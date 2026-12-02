// 终端键盘和剪贴板输入规范化辅助，避免 CRLF 粘贴产生 ^M，并过滤已处理快捷键对应的
// 重复 WM_CHAR 控制字符。
#include "terminal/terminal_input.hpp"

namespace SLink::terminal {

std::wstring NormalizePasteLineEndings(const std::wstring_view text) {
    std::wstring normalized;
    normalized.reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] != L'\r') {
            normalized.push_back(text[index]);
            continue;
        }
        normalized.push_back(L'\n');
        if (index + 1 < text.size() && text[index + 1] == L'\n') {
            ++index;
        }
    }
    return normalized;
}

bool IsClipboardShortcutCharacter(const wchar_t character,
                                  const bool control,
                                  const bool shift) noexcept {
    return control && shift && (character == L'\x03' || character == L'\x16');
}

std::optional<std::size_t> InlineSuggestionColumns(std::wstring_view text) noexcept {
    if (text.empty() || text.size() > 8192)
        return std::nullopt;
    std::size_t columns = 0;
    for (const auto ch : text) {
        const auto value = static_cast<unsigned>(ch);
        if (value >= 0x20 && value <= 0x7e) {
            ++columns;
        } else if ((value >= 0x2e80 && value <= 0x303e) || (value >= 0x3040 && value <= 0x30ff) ||
                   (value >= 0x3400 && value <= 0x4dbf) || (value >= 0x4e00 && value <= 0x9fff) ||
                   (value >= 0xac00 && value <= 0xd7a3) || (value >= 0xf900 && value <= 0xfaff) ||
                   (value >= 0xff01 && value <= 0xff60) || (value >= 0xffe0 && value <= 0xffe6)) {
            columns += 2;
        } else {
            return std::nullopt;
        }
    }
    return columns;
}

} // namespace SLink::terminal
