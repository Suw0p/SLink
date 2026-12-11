#include "terminal/terminal_session_codec.hpp"

#include <windows.h>
#include <algorithm>
#include <limits>

namespace SLink::terminal
{
namespace
{

constexpr UINT nKGb18030CodePage = 54936;

bool IsGbLead(const unsigned char nValue) noexcept
{
    return nValue >= 0x81 && nValue <= 0xFE;
}

bool IsGbTwoByteTrail(const unsigned char nValue) noexcept
{
    return nValue >= 0x40 && nValue <= 0xFE && nValue != 0x7F;
}

bool IsDigitByte(const unsigned char nValue) noexcept
{
    return nValue >= 0x30 && nValue <= 0x39;
}

// 返回可安全交给 CP54936 的完整前缀长度。只在数据尾部可能构成合法双/四字节字符
// 时保留残余，非法的中间字节仍交给 Windows NLS 生成替换字符，避免解码器停滞。
std::size_t CompletePrefixLength(const std::string_view sBytes) noexcept
{
    std::size_t nOffset = 0;
    while (nOffset < sBytes.size())
    {
        const auto first = static_cast<unsigned char>(sBytes[nOffset]);
        if (!IsGbLead(first))
        {
            ++nOffset;
            continue;
        }
        if (nOffset + 1 >= sBytes.size())
        {
            break;
        }
        const auto second = static_cast<unsigned char>(sBytes[nOffset + 1]);
        if (IsDigitByte(second))
        {
            if (nOffset + 3 >= sBytes.size())
            {
                break;
            }
            const auto tThird = static_cast<unsigned char>(sBytes[nOffset + 2]);
            const auto tFourth = static_cast<unsigned char>(sBytes[nOffset + 3]);
            nOffset += IsGbLead(tThird) && IsDigitByte(tFourth) ? 4 : 1;
            continue;
        }
        nOffset += IsGbTwoByteTrail(second) ? 2 : 1;
    }
    return nOffset;
}

std::wstring MultiByteToWide(const UINT nCodePage, const std::string_view sBytes)
{
    if (sBytes.empty() || sBytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return {};
    }
    const int nCount = MultiByteToWideChar(nCodePage, 0, sBytes.data(), static_cast<int>(sBytes.size()), nullptr, 0);
    if (nCount <= 0)
    {
        return {};
    }
    std::wstring sResult(static_cast<std::size_t>(nCount), L'\0');
    if (MultiByteToWideChar(nCodePage, 0, sBytes.data(), static_cast<int>(sBytes.size()), sResult.data(), nCount) !=
        nCount)
    {
        return {};
    }
    return sResult;
}

std::string WideToMultiByte(const UINT nCodePage, const std::wstring_view sText)
{
    if (sText.empty() || sText.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return {};
    }
    const int nCount = WideCharToMultiByte(
        nCodePage, WC_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0, nullptr, nullptr);
    if (nCount <= 0)
    {
        return {};
    }
    std::string sResult(static_cast<std::size_t>(nCount), '\0');
    if (WideCharToMultiByte(nCodePage,
                            WC_ERR_INVALID_CHARS,
                            sText.data(),
                            static_cast<int>(sText.size()),
                            sResult.data(),
                            nCount,
                            nullptr,
                            nullptr) != nCount)
    {
        return {};
    }
    return sResult;
}

} // namespace

void TerminalSessionCodec::SetEncoding(const TerminalEncoding tEncoding) noexcept
{
    if (m_tEncoding == tEncoding)
    {
        return;
    }
    // 编码边界不允许拼接旧编码的半个字符；已有 Unicode 屏幕内容不受影响。
    m_sPendingGb18030.clear();
    m_tEncoding = tEncoding;
}

TerminalEncoding TerminalSessionCodec::encoding() const noexcept
{
    return m_tEncoding;
}

std::string TerminalSessionCodec::DecodeTransport(const std::string_view sBytes)
{
    if (m_tEncoding == TerminalEncoding::Utf8)
    {
        return std::string(sBytes);
    }

    // 只跨包保留不完整字符尾部；完整前缀转为 UTF-8 后交给原有终端模型。
    std::string sInput;
    sInput.reserve(m_sPendingGb18030.size() + sBytes.size());
    sInput.append(m_sPendingGb18030);
    sInput.append(sBytes);
    m_sPendingGb18030.clear();

    const std::size_t nComplete = CompletePrefixLength(sInput);
    if (nComplete < sInput.size())
    {
        m_sPendingGb18030.assign(sInput.data() + nComplete, sInput.size() - nComplete);
    }
    if (nComplete == 0)
    {
        return {};
    }
    const std::wstring sWide = MultiByteToWide(nKGb18030CodePage, {sInput.data(), nComplete});
    if (sWide.empty())
    {
        return "\xEF\xBF\xBD";
    }
    return WideToMultiByte(CP_UTF8, sWide);
}

Result<std::string> TerminalSessionCodec::EncodeText(const std::wstring_view sText) const
{
    if (sText.empty())
    {
        return std::string{};
    }
    const UINT nCodePage = m_tEncoding == TerminalEncoding::Utf8 ? CP_UTF8 : nKGb18030CodePage;
    std::string sEncoded = WideToMultiByte(nCodePage, sText);
    // 输入编码失败要显式拒绝，不能把用户输入静默替换成问号后发送到远端。
    if (sEncoded.empty())
    {
        return Status{ErrorCode::invalid_argument, L"当前字符无法使用所选终端字符集编码。"};
    }
    return sEncoded;
}

void TerminalSessionCodec::Reset() noexcept
{
    m_sPendingGb18030.clear();
}

} // namespace SLink::terminal
