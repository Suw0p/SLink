// Direct2D/DirectWrite 保留式自绘元素实现，集中处理主题色、文本格式、图标、命中测试
// 与设备资源丢失恢复。
#include "ui/retained_ui.hpp"

#include "ui/win32_ui_internal.hpp"

#include <algorithm>
#include <cmath>
#include <d2d1helper.h>
#include <utility>
#include <windowsx.h>

namespace SLink::ui::detail
{
namespace
{

[[nodiscard]] D2D1_COLOR_F ThemeColor(const COLORREF tColor, const float fAlpha = 1.0F) noexcept
{
    return D2D1::ColorF(static_cast<float>(GetRValue(tColor)) / 255.0F,
                        static_cast<float>(GetGValue(tColor)) / 255.0F,
                        static_cast<float>(GetBValue(tColor)) / 255.0F,
                        fAlpha);
}

const D2D1_COLOR_F tKOnline = D2D1::ColorF(0x43c26b);
const D2D1_COLOR_F tKOffline = D2D1::ColorF(0x72869a);

template <typename T> void Release(T *&tValue)
{
    if (tValue)
    {
        tValue->Release();
        tValue = nullptr;
    }
}

float Width(const D2D1_RECT_F tRect)
{
    return std::max(0.0F, tRect.right - tRect.left);
}

float Height(const D2D1_RECT_F tRect)
{
    return std::max(0.0F, tRect.bottom - tRect.top);
}

bool Interactive(UiRole tRole)
{
    switch (tRole)
    {
    case UiRole::navigation:
    case UiRole::sidebar_item:
    case UiRole::tab:
    case UiRole::file_tab:
    case UiRole::tab_close:
    case UiRole::primary_button:
    case UiRole::ghost_button:
    case UiRole::icon_button:
    case UiRole::search_button:
    case UiRole::toggle:
    case UiRole::window_button:
    case UiRole::window_close_button:
        return true;
    default:
        return false;
    }
}

struct TSharedRenderResources
{
    ID2D1Factory *m_pD2dFactory{};
    IDWriteFactory *dwrite_factory{};
    ID2D1DCRenderTarget *target{};
    ID2D1SolidColorBrush *brush{};

    ~TSharedRenderResources()
    {
        Release(brush);
        Release(target);
        Release(dwrite_factory);
        Release(m_pD2dFactory);
    }

    bool EnsureFactories()
    {
        if (!m_pD2dFactory && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &m_pD2dFactory)))
        {
            return false;
        }
        if (!dwrite_factory &&
            FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(&dwrite_factory))))
        {
            return false;
        }
        return true;
    }

    bool EnsureTarget()
    {
        if (target && brush)
        {
            return true;
        }
        ResetTarget();
        if (!EnsureFactories())
        {
            return false;
        }
        const auto tProperties =
            D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                         D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                                         96.0F,
                                         96.0F);
        if (FAILED(m_pD2dFactory->CreateDCRenderTarget(&tProperties, &target)))
        {
            return false;
        }
        target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        if (FAILED(target->CreateSolidColorBrush(ThemeColor(theme::kTextColor), &brush)))
        {
            ResetTarget();
            return false;
        }
        return true;
    }

    void ResetTarget() noexcept
    {
        Release(brush);
        Release(target);
    }
};

TSharedRenderResources &SharedResources()
{
    static TSharedRenderResources tResources;
    return tResources;
}

} // namespace

IDWriteFactory *SharedDWriteFactory() noexcept
{
    auto &tShared = SharedResources();
    return tShared.EnsureFactories() ? tShared.dwrite_factory : nullptr;
}

SharedDcRenderContext BindSharedDcRenderTarget(HDC hDc, const RECT &tBounds) noexcept
{
    if (!hDc || tBounds.right <= tBounds.left || tBounds.bottom <= tBounds.top)
    {
        return {};
    }
    auto &tShared = SharedResources();
    if (!tShared.EnsureTarget() || FAILED(tShared.target->BindDC(hDc, &tBounds)))
    {
        return {};
    }
    return {tShared.target, tShared.brush};
}

void ResetSharedDcRenderTarget() noexcept
{
    SharedResources().ResetTarget();
}

D2D1_COLOR_F UiColor(const COLORREF tColor, const float fAlpha) noexcept
{
    return D2D1::ColorF(static_cast<float>(GetRValue(tColor)) / 255.0F,
                        static_cast<float>(GetGValue(tColor)) / 255.0F,
                        static_cast<float>(GetBValue(tColor)) / 255.0F,
                        fAlpha);
}

UiSurface::~UiSurface()
{
    Release(m_pBodyFormat);
    Release(m_pSemiboldFormat);
    Release(m_pCompactTabFormat);
    Release(m_pHeadingFormat);
    Release(m_pCaptionFormat);
    dwrite_factory_ = nullptr;
    target_ = nullptr;
    brush_ = nullptr;
}

bool UiSurface::Initialize(HWND hWindow)
{
    m_hWindow = hWindow;
    m_nDpi = WindowDpi(hWindow);
    dwrite_factory_ = SharedDWriteFactory();
    if (!dwrite_factory_)
    {
        return false;
    }
    return EnsureTextFormats();
}

void UiSurface::DpiChanged()
{
    if (!m_hWindow)
    {
        return;
    }
    const UINT nNextDpi = WindowDpi(m_hWindow);
    if (nNextDpi == m_nDpi)
    {
        return;
    }
    m_nDpi = nNextDpi;
    Release(m_pBodyFormat);
    Release(m_pSemiboldFormat);
    Release(m_pCompactTabFormat);
    Release(m_pHeadingFormat);
    Release(m_pCaptionFormat);
    ResetDeviceResources();
    EnsureTextFormats();
    InvalidateRect(m_hWindow, nullptr, FALSE);
}

void UiSurface::ResetDeviceResources()
{
    target_ = nullptr;
    brush_ = nullptr;
    ResetSharedDcRenderTarget();
}

void UiSurface::Resize(const UINT, const UINT)
{
}

void UiSurface::ClearElements()
{
    m_arElements.clear();
}

UiElement &UiSurface::Add(UiElement tElement)
{
    m_arElements.push_back(std::move(tElement));
    return m_arElements.back();
}

const std::vector<UiElement> &UiSurface::elements() const noexcept
{
    return m_arElements;
}

bool UiSurface::EnsureTextFormats()
{
    if (m_pBodyFormat && m_pSemiboldFormat && m_pCompactTabFormat && m_pHeadingFormat && m_pCaptionFormat)
    {
        return true;
    }
    const float fScale = static_cast<float>(m_nDpi) / 96.0F;
    const auto tCreate = [&](const float fSize, const DWRITE_FONT_WEIGHT tWeight, IDWriteTextFormat **pFormat)
    {
        return dwrite_factory_->CreateTextFormat(L"Segoe UI",
                                                 nullptr,
                                                 tWeight,
                                                 DWRITE_FONT_STYLE_NORMAL,
                                                 DWRITE_FONT_STRETCH_NORMAL,
                                                 fSize * fScale,
                                                 L"zh-CN",
                                                 pFormat);
    };
    if (FAILED(tCreate(13.5F, DWRITE_FONT_WEIGHT_NORMAL, &m_pBodyFormat)) ||
        FAILED(tCreate(13.5F, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_pSemiboldFormat)) ||
        FAILED(tCreate(12.5F, DWRITE_FONT_WEIGHT_MEDIUM, &m_pCompactTabFormat)) ||
        FAILED(tCreate(18.0F, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_pHeadingFormat)) ||
        FAILED(tCreate(12.5F, DWRITE_FONT_WEIGHT_NORMAL, &m_pCaptionFormat)))
    {
        return false;
    }
    for (IDWriteTextFormat *pFormat :
         {m_pBodyFormat, m_pSemiboldFormat, m_pCompactTabFormat, m_pHeadingFormat, m_pCaptionFormat})
    {
        pFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        pFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return true;
}

bool UiSurface::EnsureDeviceResources(HDC hDc, const RECT &tBounds)
{
    if (!m_hWindow)
    {
        return false;
    }
    const SharedDcRenderContext tContext = BindSharedDcRenderTarget(hDc, tBounds);
    if (!tContext)
    {
        return false;
    }
    target_ = tContext.target;
    brush_ = tContext.brush;
    return true;
}

ID2D1SolidColorBrush *UiSurface::Brush(const D2D1_COLOR_F tColor)
{
    if (brush_)
    {
        brush_->SetColor(tColor);
    }
    return brush_;
}

void UiSurface::Paint(const D2D1_COLOR_F tClearColor)
{
    PAINTSTRUCT tPaint{};
    BeginPaint(m_hWindow, &tPaint);
    RECT tBounds{};
    GetClientRect(m_hWindow, &tBounds);
    PaintTo(tPaint.hdc, tBounds, tClearColor);
    EndPaint(m_hWindow, &tPaint);
}

void UiSurface::PaintTo(HDC hDc, const RECT &tBounds, const D2D1_COLOR_F tClearColor)
{
    if (!EnsureDeviceResources(hDc, tBounds))
    {
        return;
    }

    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    target_->Clear(tClearColor);
    for (const UiElement &tElement : m_arElements)
    {
        if (tElement.visible && Width(tElement.bounds) > 0.0F && Height(tElement.bounds) > 0.0F)
        {
            if (tElement.clip_bounds)
            {
                target_->PushAxisAlignedClip(*tElement.clip_bounds, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            }
            DrawElement(tElement);
            if (tElement.clip_bounds)
            {
                target_->PopAxisAlignedClip();
            }
        }
    }
    if (m_tOverlayAccent && Width(*m_tOverlayAccent) > 0.0F && Height(*m_tOverlayAccent) > 0.0F)
    {
        target_->FillRoundedRectangle(D2D1::RoundedRect(*m_tOverlayAccent, 1.0F, 1.0F),
                                      Brush(ThemeColor(theme::kAccentColor)));
    }
    const HRESULT tResult = target_->EndDraw();
    target_ = nullptr;
    brush_ = nullptr;
    if (tResult == D2DERR_RECREATE_TARGET)
    {
        ResetSharedDcRenderTarget();
    }
}

void UiSurface::SetOverlayAccent(std::optional<D2D1_RECT_F> tBounds) noexcept
{
    m_tOverlayAccent = std::move(tBounds);
}

void UiSurface::DrawElement(const UiElement &tElement)
{
    const D2D1_COLOR_F tKPanel = ThemeColor(theme::kPanelColor);
    const D2D1_COLOR_F tKPanelRaised = ThemeColor(theme::kPanelAltColor);
    const D2D1_COLOR_F tKPanelHover = ThemeColor(theme::kPanelHoverColor);
    const D2D1_COLOR_F tKTerminalSurface = tKPanel;
    const D2D1_COLOR_F tKBorder = ThemeColor(theme::kBorderColor);
    const D2D1_COLOR_F tKBorderBright = ThemeColor(theme::IsDark() ? RGB(74, 74, 74) : RGB(195, 195, 195));
    const D2D1_COLOR_F tKText = ThemeColor(theme::kTextColor);
    const D2D1_COLOR_F tKTextStrong = ThemeColor(theme::IsDark() ? RGB(248, 248, 248) : RGB(24, 24, 24));
    const D2D1_COLOR_F tKMuted = ThemeColor(theme::kMutedTextColor);
    const D2D1_COLOR_F tKAccent = ThemeColor(theme::kAccentColor);
    const D2D1_COLOR_F tKAccentHover = ThemeColor(theme::IsDark() ? RGB(144, 169, 226) : RGB(64, 94, 163));
    const D2D1_COLOR_F tKAccentSoft = ThemeColor(theme::kSelectedRowColor);
    const bool bHovered = tElement.enabled && tElement.id != 0 && tElement.id == m_nHoveredId;
    const bool bPressed = tElement.enabled && tElement.id != 0 && tElement.id == m_nPressedId;
    D2D1_COLOR_F tTextColor = tElement.enabled ? tKText : tKMuted;
    D2D1_COLOR_F tFill = D2D1::ColorF(0, 0.0F);
    D2D1_COLOR_F tBorder = D2D1::ColorF(0, 0.0F);
    float fRadius = 0.0F;
    float fBorderWidth = 0.0F;

    switch (tElement.role)
    {
    case UiRole::heading:
    case UiRole::section_heading:
        tTextColor = tKTextStrong;
        break;
    case UiRole::muted:
        tTextColor = tKMuted;
        break;
    case UiRole::navigation:
        tFill = tElement.selected ? tKPanelHover : (bHovered ? tKPanelRaised : D2D1::ColorF(0, 0.0F));
        tTextColor = tElement.selected || bHovered ? tKTextStrong : tKMuted;
        fRadius = 7.0F;
        break;
    case UiRole::sidebar_item:
        tFill = tElement.selected ? tKAccentSoft : (bHovered ? tKPanelHover : D2D1::ColorF(0, 0.0F));
        tTextColor = tElement.selected ? tKTextStrong : tKText;
        fRadius = 7.0F;
        break;
    case UiRole::tab:
        tFill = tElement.selected ? tKAccentSoft : (bHovered ? tKPanelHover : tKPanel);
        tBorder = tElement.selected ? tKBorderBright : tKBorder;
        fBorderWidth = tElement.selected ? 1.0F : 0.0F;
        tTextColor = tElement.selected ? tKTextStrong : tKMuted;
        fRadius = 7.0F;
        break;
    case UiRole::file_tab:
        tFill = tElement.selected ? tKTerminalSurface : (bHovered ? tKPanelHover : tKPanel);
        tBorder = tKBorder;
        fBorderWidth = 0.0F;
        tTextColor = tElement.selected ? tKTextStrong : tKMuted;
        fRadius = 7.0F;
        break;
    case UiRole::tab_close:
        tFill = bPressed ? tKAccentSoft : (bHovered ? tKPanelHover : D2D1::ColorF(0, 0.0F));
        tTextColor = bHovered ? tKTextStrong : tKMuted;
        fRadius = 4.0F;
        break;
    case UiRole::primary_button:
        tFill = bPressed ? tKAccent : (bHovered ? tKAccentHover : tKAccent);
        tTextColor = theme::IsDark() ? tKPanel : D2D1::ColorF(0xffffff);
        fRadius = 7.0F;
        break;
    case UiRole::ghost_button:
    case UiRole::icon_button:
        tFill = bPressed ? tKAccentSoft : (bHovered ? tKPanelHover : tKPanelRaised);
        tBorder = bHovered ? tKBorderBright : tKBorder;
        fBorderWidth = bHovered || tElement.outlined ? 1.0F : 0.0F;
        fRadius = 7.0F;
        break;
    case UiRole::toggle:
        tFill = tElement.selected
                    ? tKAccent
                    : (theme::IsDark() ? (bHovered ? tKPanelHover : tKPanelRaised) : D2D1::ColorF(0xe0e1e5));
        tBorder = tElement.selected ? tKAccentHover : (theme::IsDark() ? tKBorder : D2D1::ColorF(0xd1d2d7));
        fBorderWidth = 1.0F;
        fRadius = std::max(1.0F, Height(tElement.bounds) / 2.0F);
        break;
    case UiRole::search_button:
        tFill = tElement.selected ? tKAccentSoft : (bPressed || bHovered ? tKPanelHover : D2D1::ColorF(0, 0.0F));
        tBorder = tElement.selected ? tKAccent : tKBorder;
        fBorderWidth = tElement.selected ? 1.0F : 0.0F;
        tTextColor = tElement.selected || bHovered ? tKTextStrong : tKMuted;
        fRadius = 4.0F;
        break;
    case UiRole::input_field:
        tFill = UiColor(kWindowColor);
        tBorder = tElement.error ? D2D1::ColorF(theme::IsDark() ? 0xd47b72 : 0xb4473e)
                                 : (tElement.selected ? tKAccent : tKBorder);
        fBorderWidth = 1.0F;
        fRadius = 5.0F;
        break;
    case UiRole::window_button:
        tFill = bPressed ? tKPanelRaised : (bHovered ? tKPanelHover : D2D1::ColorF(0, 0.0F));
        tTextColor = bHovered ? tKTextStrong : tKMuted;
        break;
    case UiRole::window_close_button:
        tFill = bPressed ? D2D1::ColorF(0x9f1f17) : (bHovered ? D2D1::ColorF(0xc42b1c) : D2D1::ColorF(0, 0.0F));
        tTextColor = bHovered || bPressed ? tKTextStrong : tKMuted;
        break;
    case UiRole::panel:
        tFill = tKPanel;
        break;
    case UiRole::card:
        tFill = tKPanel;
        tBorder = tKBorder;
        fBorderWidth = 1.0F;
        fRadius = 12.0F;
        break;
    case UiRole::tab_insert:
        tFill = tKMuted;
        fRadius = 1.0F;
        break;
    case UiRole::separator:
        tFill = tKBorder;
        break;
    case UiRole::accent_line:
        tFill = tKAccent;
        fRadius = 1.0F;
        break;
    case UiRole::status:
        tTextColor = tElement.status_online ? tKOnline : tKMuted;
        break;
    case UiRole::label:
        break;
    }

    if (tFill.a > 0.0F)
    {
        if (fRadius > 0.0F)
        {
            target_->FillRoundedRectangle(D2D1::RoundedRect(tElement.bounds, fRadius, fRadius), Brush(tFill));
        }
        else
        {
            target_->FillRectangle(tElement.bounds, Brush(tFill));
        }
    }
    if (fBorderWidth > 0.0F)
    {
        target_->DrawRoundedRectangle(
            D2D1::RoundedRect(tElement.bounds, fRadius, fRadius), Brush(tBorder), fBorderWidth);
    }
    if (tElement.selected && tElement.role == UiRole::file_tab)
    {
        target_->FillRectangle(UiRect(tElement.bounds.left,
                                      std::max(tElement.bounds.top, tElement.bounds.bottom - 9.0F),
                                      tElement.bounds.right,
                                      tElement.bounds.bottom),
                               Brush(tKTerminalSurface));
    }
    if (tElement.role == UiRole::toggle)
    {
        const float fHeight = Height(tElement.bounds);
        const float fKnobRadius = std::max(2.0F, fHeight * 0.34F);
        const float fKnobX =
            tElement.selected ? tElement.bounds.right - fHeight / 2.0F : tElement.bounds.left + fHeight / 2.0F;
        const float fKnobY = (tElement.bounds.top + tElement.bounds.bottom) / 2.0F;
        const D2D1_COLOR_F tKnob =
            tElement.enabled ? (theme::IsDark() ? D2D1::ColorF(0xf3f3f3) : D2D1::ColorF(0xffffff)) : tKMuted;
        target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fKnobX, fKnobY), fKnobRadius, fKnobRadius), Brush(tKnob));
    }

    D2D1_RECT_F tContent = tElement.bounds;
    const bool bCompactButton = tElement.role == UiRole::search_button ||
                                (tElement.role == UiRole::icon_button && tElement.alignment == UiTextAlign::center);
    const float fPadding = bCompactButton ? 3.0F : 10.0F;
    if (tElement.icon != UiIcon::none)
    {
        const float fIconSize =
            tElement.role == UiRole::search_button
                ? std::min(16.0F * m_nDpi / 96.0F, std::max(10.0F, Height(tContent) - 8.0F * m_nDpi / 96.0F))
                : std::min(16.0F, std::max(10.0F, Height(tContent) - 14.0F));
        D2D1_RECT_F tIconRect{};
        if (tElement.alignment == UiTextAlign::center && tElement.text.empty())
        {
            tIconRect = UiRect(tContent.left + (Width(tContent) - fIconSize) / 2.0F,
                               tContent.top + (Height(tContent) - fIconSize) / 2.0F,
                               tContent.left + (Width(tContent) + fIconSize) / 2.0F,
                               tContent.top + (Height(tContent) + fIconSize) / 2.0F);
        }
        else
        {
            tIconRect = UiRect(tContent.left + fPadding,
                               tContent.top + (Height(tContent) - fIconSize) / 2.0F,
                               tContent.left + fPadding + fIconSize,
                               tContent.top + (Height(tContent) + fIconSize) / 2.0F);
            tContent.left = tIconRect.right + 7.0F;
        }
        DrawIcon(tElement.icon, tIconRect, Brush(tTextColor));
    }
    else
    {
        tContent.left += fPadding;
    }
    tContent.right -= fPadding + tElement.text_right_inset;
    if (!tElement.text.empty())
    {
        DrawText(tElement, tContent, Brush(tTextColor));
    }
}

void UiSurface::DrawText(const UiElement &tElement, D2D1_RECT_F tBounds, ID2D1Brush *pBrush)
{
    IDWriteTextFormat *pFormat = m_pBodyFormat;
    if (tElement.role == UiRole::heading)
    {
        pFormat = m_pHeadingFormat;
    }
    else if (tElement.role == UiRole::section_heading || tElement.role == UiRole::navigation ||
             tElement.role == UiRole::tab || tElement.role == UiRole::file_tab ||
             tElement.role == UiRole::primary_button)
    {
        pFormat = tElement.role == UiRole::file_tab && tElement.compact_text ? m_pCompactTabFormat : m_pSemiboldFormat;
    }
    else if (tElement.role == UiRole::muted || tElement.role == UiRole::status ||
             tElement.role == UiRole::search_button)
    {
        pFormat = m_pCaptionFormat;
    }
    switch (tElement.alignment)
    {
    case UiTextAlign::leading:
        pFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        break;
    case UiTextAlign::center:
        pFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        break;
    case UiTextAlign::trailing:
        pFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        break;
    }
    target_->DrawTextW(tElement.text.c_str(),
                       static_cast<UINT32>(tElement.text.size()),
                       pFormat,
                       tBounds,
                       pBrush,
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void UiSurface::DrawIcon(const UiIcon tIcon, const D2D1_RECT_F tBounds, ID2D1Brush *pBrush)
{
    const float fLeft = tBounds.left;
    const float fTop = tBounds.top;
    const float fRight = tBounds.right;
    const float fBottom = tBounds.bottom;
    const float fCx = (fLeft + fRight) / 2.0F;
    const float fCy = (fTop + fBottom) / 2.0F;
    const float fStroke = 1.45F;
    const auto tLine = [&](float fX1, float fY1, float fX2, float fY2)
    {
        target_->DrawLine(D2D1::Point2F(fX1, fY1), D2D1::Point2F(fX2, fY2), pBrush, fStroke);
    };

    switch (tIcon)
    {
    case UiIcon::eye:
    case UiIcon::eye_off:
        target_->DrawEllipse(
            D2D1::Ellipse(D2D1::Point2F(fCx, fCy), Width(tBounds) * 0.43F, Height(tBounds) * 0.28F), pBrush, fStroke);
        target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fCx, fCy), 2.1F, 2.1F), pBrush);
        if (tIcon == UiIcon::eye_off)
        {
            tLine(fLeft + 1.0F, fBottom - 1.0F, fRight - 1.0F, fTop + 1.0F);
        }
        break;
    case UiIcon::replace_one:
    case UiIcon::replace_all:
    {
        // “源文字 → 目标文字”与叠页区分单次/全部替换。使用归一化矢量，
        // 不依赖系统图标字体，并在高 DPI 下保持同样的笔画比例。
        D2D1_MATRIX_3X2_F tPrevious{};
        target_->GetTransform(&tPrevious);
        target_->SetTransform(D2D1::Matrix3x2F::Scale(Width(tBounds) / 16.0F, Height(tBounds) / 16.0F) *
                              D2D1::Matrix3x2F::Translation(fLeft, fTop) * tPrevious);
        const auto tSegment = [&](float fX1, float fY1, float fX2, float fY2)
        {
            target_->DrawLine(D2D1::Point2F(fX1, fY1), D2D1::Point2F(fX2, fY2), pBrush, 1.0F);
        };
        // 右上角 a，左侧折向目标的箭头。
        target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(12.0F, 4.5F), 2.0F, 2.0F), pBrush, 1.0F);
        tSegment(14.0F, 2.5F, 14.0F, 6.5F);
        tSegment(7.5F, 2.5F, 3.5F, 2.5F);
        tSegment(3.5F, 2.5F, 3.5F, 7.0F);
        tSegment(1.5F, 5.0F, 3.5F, 7.0F);
        tSegment(3.5F, 7.0F, 5.5F, 5.0F);
        const bool bAll = tIcon == UiIcon::replace_all;
        if (bAll)
        {
            tSegment(4.0F, 8.5F, 13.5F, 8.5F);
            tSegment(13.5F, 8.5F, 13.5F, 13.5F);
        }
        target_->DrawRoundedRectangle(
            D2D1::RoundedRect(UiRect(1.5F, 10.0F, bAll ? 11.5F : 8.5F, 15.5F), 0.5F, 0.5F), pBrush, 1.0F);
        // 框内 b；全部替换额外带一个目标文字，缩小后仍可区分。
        const auto tLetterB = [&](float fX)
        {
            tSegment(fX, 11.0F, fX, 14.5F);
            target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(fX + 1.0F, 13.4F), 1.0F, 1.1F), pBrush, 0.8F);
        };
        tLetterB(3.5F);
        if (bAll)
        {
            tLetterB(7.5F);
        }
        target_->SetTransform(tPrevious);
        break;
    }
    case UiIcon::terminal:
        target_->DrawRoundedRectangle(D2D1::RoundedRect(tBounds, 2.0F, 2.0F), pBrush, fStroke);
        tLine(fLeft + 3.0F, fTop + 4.0F, fLeft + 6.0F, fCy);
        tLine(fLeft + 6.0F, fCy, fLeft + 3.0F, fBottom - 4.0F);
        tLine(fLeft + 8.0F, fBottom - 4.0F, fRight - 3.0F, fBottom - 4.0F);
        break;
    case UiIcon::transfer:
        tLine(fLeft + 1.0F, fTop + 5.0F, fRight - 3.0F, fTop + 5.0F);
        tLine(fRight - 6.0F, fTop + 2.0F, fRight - 3.0F, fTop + 5.0F);
        tLine(fRight - 3.0F, fTop + 5.0F, fRight - 6.0F, fTop + 8.0F);
        tLine(fRight - 1.0F, fBottom - 5.0F, fLeft + 3.0F, fBottom - 5.0F);
        tLine(fLeft + 6.0F, fBottom - 8.0F, fLeft + 3.0F, fBottom - 5.0F);
        tLine(fLeft + 3.0F, fBottom - 5.0F, fLeft + 6.0F, fBottom - 2.0F);
        break;
    case UiIcon::edit:
        target_->DrawRectangle(UiRect(fLeft + 1.5F, fTop + 3.5F, fRight - 3.5F, fBottom - 1.5F), pBrush, fStroke);
        tLine(fLeft + 5.0F, fBottom - 5.0F, fRight - 1.0F, fTop + 1.0F);
        tLine(fRight - 3.5F, fTop + 1.0F, fRight - 1.0F, fTop + 3.5F);
        break;
    case UiIcon::settings:
        target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(fCx, fCy), 4.0F, 4.0F), pBrush, fStroke);
        target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(fCx, fCy), 1.0F, 1.0F), pBrush, fStroke);
        for (int nIndex = 0; nIndex < 8; ++nIndex)
        {
            const float fAngle = static_cast<float>(nIndex) * 3.14159265F / 4.0F;
            tLine(fCx + std::cos(fAngle) * 5.0F,
                  fCy + std::sin(fAngle) * 5.0F,
                  fCx + std::cos(fAngle) * 7.0F,
                  fCy + std::sin(fAngle) * 7.0F);
        }
        break;
    case UiIcon::connect:
        target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(fCx - 3.0F, fCy), 3.5F, 3.5F), pBrush, fStroke);
        target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(fCx + 3.0F, fCy), 3.5F, 3.5F), pBrush, fStroke);
        tLine(fCx - 1.5F, fCy, fCx + 1.5F, fCy);
        break;
    case UiIcon::server:
        target_->DrawRoundedRectangle(D2D1::RoundedRect(tBounds, 2.0F, 2.0F), pBrush, fStroke);
        tLine(fLeft + 2.5F, fCy, fRight - 2.5F, fCy);
        target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fLeft + 4.0F, fTop + 4.0F), 1.0F, 1.0F), pBrush);
        target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fLeft + 4.0F, fBottom - 4.0F), 1.0F, 1.0F), pBrush);
        break;
    case UiIcon::sidebar_toggle:
        target_->DrawRoundedRectangle(D2D1::RoundedRect(tBounds, 3.0F, 3.0F), pBrush, fStroke);
        tLine(fLeft + 6.0F, fTop + 1.0F, fLeft + 6.0F, fBottom - 1.0F);
        break;
    case UiIcon::close:
        tLine(fLeft + 3.0F, fTop + 3.0F, fRight - 3.0F, fBottom - 3.0F);
        tLine(fRight - 3.0F, fTop + 3.0F, fLeft + 3.0F, fBottom - 3.0F);
        break;
    case UiIcon::plus:
        tLine(fCx, fTop + 2.0F, fCx, fBottom - 2.0F);
        tLine(fLeft + 2.0F, fCy, fRight - 2.0F, fCy);
        break;
    case UiIcon::chevron:
        tLine(fLeft + 4.0F, fTop + 3.0F, fRight - 4.0F, fCy);
        tLine(fRight - 4.0F, fCy, fLeft + 4.0F, fBottom - 3.0F);
        break;
    case UiIcon::chevron_left:
        tLine(fRight - 4.0F, fTop + 3.0F, fLeft + 4.0F, fCy);
        tLine(fLeft + 4.0F, fCy, fRight - 4.0F, fBottom - 3.0F);
        break;
    case UiIcon::folder:
        target_->DrawRoundedRectangle(
            D2D1::RoundedRect(UiRect(fLeft, fTop + 4.0F, fRight, fBottom), 1.5F, 1.5F), pBrush, fStroke);
        tLine(fLeft + 1.0F, fTop + 4.0F, fLeft + 6.0F, fTop + 4.0F);
        tLine(fLeft + 2.0F, fTop + 2.0F, fLeft + 6.0F, fTop + 2.0F);
        tLine(fLeft + 6.0F, fTop + 2.0F, fLeft + 8.0F, fTop + 4.0F);
        break;
    case UiIcon::minimize:
        tLine(fLeft + 3.0F, fCy, fRight - 3.0F, fCy);
        break;
    case UiIcon::maximize:
        target_->DrawRectangle(UiRect(fLeft + 2.5F, fTop + 2.5F, fRight - 2.5F, fBottom - 2.5F), pBrush, fStroke);
        break;
    case UiIcon::restore:
        target_->DrawRectangle(UiRect(fLeft + 4.0F, fTop + 1.5F, fRight - 1.5F, fBottom - 4.0F), pBrush, fStroke);
        target_->DrawRectangle(UiRect(fLeft + 1.5F, fTop + 4.0F, fRight - 4.0F, fBottom - 1.5F), pBrush, fStroke);
        break;
    case UiIcon::none:
        break;
    }
}

const UiElement *UiSurface::HitTest(const POINT tPoint) const noexcept
{
    for (auto tIterator = m_arElements.rbegin(); tIterator != m_arElements.rend(); ++tIterator)
    {
        const UiElement &tElement = *tIterator;
        if (!tElement.visible || !tElement.enabled || tElement.id == 0 || !Interactive(tElement.role))
        {
            continue;
        }
        if (tElement.clip_bounds && (tPoint.x < tElement.clip_bounds->left || tPoint.x >= tElement.clip_bounds->right ||
                                     tPoint.y < tElement.clip_bounds->top || tPoint.y >= tElement.clip_bounds->bottom))
        {
            continue;
        }
        if (tPoint.x >= tElement.bounds.left && tPoint.x < tElement.bounds.right && tPoint.y >= tElement.bounds.top &&
            tPoint.y < tElement.bounds.bottom)
        {
            return &tElement;
        }
    }
    return nullptr;
}

bool UiSurface::PointerMove(const POINT tPoint)
{
    const UiElement *pElement = HitTest(tPoint);
    const int nNext = pElement ? pElement->id : 0;
    if (!m_bTrackingMouse && m_hWindow)
    {
        TRACKMOUSEEVENT tTracking{sizeof(tTracking), TME_LEAVE, m_hWindow, 0};
        TrackMouseEvent(&tTracking);
        m_bTrackingMouse = true;
    }
    if (nNext == m_nHoveredId)
    {
        return false;
    }
    m_nHoveredId = nNext;
    InvalidateRect(m_hWindow, nullptr, FALSE);
    return true;
}

void UiSurface::PointerLeave()
{
    m_bTrackingMouse = false;
    if (m_nHoveredId != 0)
    {
        m_nHoveredId = 0;
        InvalidateRect(m_hWindow, nullptr, FALSE);
    }
}

bool UiSurface::PointerDown(const POINT tPoint)
{
    const UiElement *pElement = HitTest(tPoint);
    m_nPressedId = pElement ? pElement->id : 0;
    if (m_nPressedId != 0)
    {
        SetCapture(m_hWindow);
        InvalidateRect(m_hWindow, nullptr, FALSE);
        return true;
    }
    return false;
}

std::optional<int> UiSurface::PointerUp(const POINT tPoint)
{
    const int nPressed = m_nPressedId;
    const UiElement *pElement = HitTest(tPoint);
    // ReleaseCapture 会同步回调页面，页面可能重建 elements_，不能再解引用旧元素。
    const int nReleasedId = pElement ? pElement->id : 0;
    m_nPressedId = 0;
    if (GetCapture() == m_hWindow)
    {
        ReleaseCapture();
    }
    InvalidateRect(m_hWindow, nullptr, FALSE);
    if (nPressed != 0 && nReleasedId == nPressed)
    {
        return nPressed;
    }
    return std::nullopt;
}

void UiSurface::CancelPointer()
{
    m_nPressedId = 0;
    if (GetCapture() == m_hWindow)
    {
        ReleaseCapture();
    }
    InvalidateRect(m_hWindow, nullptr, FALSE);
}

TabDragVisual::~TabDragVisual()
{
    Destroy();
}

void TabDragVisual::Destroy() noexcept
{
    if (m_hWindow && IsWindow(m_hWindow))
    {
        DestroyWindow(m_hWindow);
    }
    m_hWindow = nullptr;
    m_hOwner = nullptr;
}

LRESULT CALLBACK TabDragVisual::WindowProc(HWND hWindow, UINT nMessage, WPARAM nWp, LPARAM nLp)
{
    auto *pSelf = reinterpret_cast<TabDragVisual *>(GetWindowLongPtrW(hWindow, GWLP_USERDATA));
    if (nMessage == WM_NCCREATE)
    {
        pSelf = static_cast<TabDragVisual *>(reinterpret_cast<CREATESTRUCTW *>(nLp)->lpCreateParams);
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pSelf));
    }
    if (!pSelf)
    {
        return DefWindowProcW(hWindow, nMessage, nWp, nLp);
    }
    if (nMessage == WM_PAINT)
    {
        pSelf->m_tSurface.Paint(UiColor(theme::kPanelColor));
        return 0;
    }
    if (nMessage == WM_ERASEBKGND)
    {
        return 1;
    }
    if (nMessage == WM_DPICHANGED)
    {
        pSelf->m_tSurface.DpiChanged();
    }
    if (nMessage == WM_NCDESTROY)
    {
        SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
        pSelf->m_hWindow = nullptr;
    }
    return DefWindowProcW(hWindow, nMessage, nWp, nLp);
}

bool TabDragVisual::Begin(HWND hOwner,
                          const wchar_t *pClassName,
                          std::wstring_view sTitle,
                          UiIcon tIcon,
                          D2D1_RECT_F tBounds,
                          POINT tOrigin,
                          POINT tPoint) noexcept
{
    try
    {
        m_hOwner = hOwner;
        if (!m_hWindow)
        {
            WNDCLASSEXW tType{sizeof(tType)};
            tType.lpfnWndProc = WindowProc;
            tType.hInstance = GetModuleHandleW(nullptr);
            tType.lpszClassName = pClassName;
            if (!RegisterClassExW(&tType) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            {
                return false;
            }
            m_hWindow = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                                        pClassName,
                                        L"",
                                        WS_POPUP,
                                        0,
                                        0,
                                        1,
                                        1,
                                        hOwner,
                                        nullptr,
                                        tType.hInstance,
                                        this);
            if (!m_hWindow)
            {
                return false;
            }
            if (!m_tSurface.Initialize(m_hWindow))
            {
                DestroyWindow(m_hWindow);
                m_hWindow = nullptr;
                return false;
            }
            SetLayeredWindowAttributes(m_hWindow, 0, 224, LWA_ALPHA);
        }
        const int nWidth = std::max(1, static_cast<int>(tBounds.right - tBounds.left));
        const int nHeight = std::max(1, static_cast<int>(tBounds.bottom - tBounds.top));
        m_tOffset = {std::clamp(static_cast<int>(tOrigin.x - tBounds.left), 0, nWidth - 1),
                     std::clamp(static_cast<int>(tOrigin.y - tBounds.top), 0, nHeight - 1)};
        m_tSurface.ClearElements();
        m_tSurface.Add({.role = UiRole::file_tab,
                        .bounds = UiRect(0, 0, static_cast<float>(nWidth), static_cast<float>(nHeight)),
                        .text = std::wstring(sTitle),
                        .icon = tIcon,
                        .selected = true,
                        .compact_text = true});
        SetWindowPos(m_hWindow, nullptr, 0, 0, nWidth, nHeight, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        Move(tPoint);
        RedrawWindow(m_hWindow, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        return true;
    }
    catch (...)
    {
        Hide();
        return false;
    }
}

void TabDragVisual::Move(POINT tPoint) noexcept
{
    if (!m_hWindow || !m_hOwner)
    {
        return;
    }
    ClientToScreen(m_hOwner, &tPoint);
    SetWindowPos(m_hWindow,
                 HWND_TOPMOST,
                 tPoint.x - m_tOffset.x,
                 tPoint.y - m_tOffset.y,
                 0,
                 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
}

void TabDragVisual::Hide() noexcept
{
    if (m_hWindow)
    {
        ShowWindow(m_hWindow, SW_HIDE);
    }
}

int UiSurface::hovered_id() const noexcept
{
    return m_nHoveredId;
}

int UiSurface::pressed_id() const noexcept
{
    return m_nPressedId;
}

} // namespace SLink::ui::detail
