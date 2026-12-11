// 终端键盘和剪贴板输入规范化辅助，避免 CRLF 粘贴产生 ^M，并过滤已处理快捷键对应的
// 重复 WM_CHAR 控制字符。
#include "terminal/terminal_input.hpp"

namespace SLink::terminal
{

std::wstring NormalizePasteLineEndings(const std::wstring_view sText)
{
    std::wstring sNormalized;
    sNormalized.reserve(sText.size());
    for (std::size_t nIndex = 0; nIndex < sText.size(); ++nIndex)
    {
        if (sText[nIndex] != L'\r')
        {
            sNormalized.push_back(sText[nIndex]);
            continue;
        }
        // CRLF 合成一个 LF，单独 CR 也转为 LF；不让粘贴正文混入回车控制语义。
        sNormalized.push_back(L'\n');
        if (nIndex + 1 < sText.size() && sText[nIndex + 1] == L'\n')
        {
            ++nIndex;
        }
    }
    return sNormalized;
}

bool IsClipboardShortcutCharacter(const wchar_t chCharacter, const bool bControl, const bool bShift) noexcept
{
    return bControl && bShift && (chCharacter == L'\x03' || chCharacter == L'\x16');
}

std::optional<std::size_t> InlineSuggestionColumns(std::wstring_view sText) noexcept
{
    if (sText.empty() || sText.size() > 8192)
    {
        return std::nullopt;
    }
    std::size_t nColumns = 0;
    for (const auto tCh : sText)
    {
        const auto tValue = static_cast<unsigned>(tCh);
        if (tValue >= 0x20 && tValue <= 0x7e)
        {
            ++nColumns;
        }
        else if ((tValue >= 0x2e80 && tValue <= 0x303e) || (tValue >= 0x3040 && tValue <= 0x30ff) ||
                 (tValue >= 0x3400 && tValue <= 0x4dbf) || (tValue >= 0x4e00 && tValue <= 0x9fff) ||
                 (tValue >= 0xac00 && tValue <= 0xd7a3) || (tValue >= 0xf900 && tValue <= 0xfaff) ||
                 (tValue >= 0xff01 && tValue <= 0xff60) || (tValue >= 0xffe0 && tValue <= 0xffe6))
        {
            nColumns += 2;
        }
        else
        {
            return std::nullopt;
        }
    }
    return nColumns;
}

} // namespace SLink::terminal
