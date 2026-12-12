#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace SLink::ui::detail
{

// 页面导航、标签和按钮使用的轻量保留式自绘层。元素只保存几何、文本和状态，
// WM_PAINT 时统一通过 Direct2D/DirectWrite 绘制，不为每个按钮创建原生子窗口。
struct SharedDcRenderContext
{
    ID2D1DCRenderTarget *target{};
    ID2D1SolidColorBrush *brush{};

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return target != nullptr && brush != nullptr;
    }
};

// 所有控件都在 UI 线程绘制，因此共享一个可重新绑定的 DC RenderTarget；这样无需为
// 每个页面和终端标签长期保留整窗 GPU Surface，降低空闲显存和工作集。
[[nodiscard]] IDWriteFactory *SharedDWriteFactory() noexcept;
[[nodiscard]] SharedDcRenderContext BindSharedDcRenderTarget(HDC dc, const RECT &bounds) noexcept;
void ResetSharedDcRenderTarget() noexcept;

enum class UiRole
{
    label,
    heading,
    section_heading,
    muted,
    navigation,
    sidebar_item,
    tab,
    file_tab,
    tab_close,
    primary_button,
    ghost_button,
    icon_button,
    search_button,
    input_field,
    toggle,
    panel,
    card,
    tab_insert,
    separator,
    accent_line,
    status,
    window_button,
    window_close_button,
};

enum class UiIcon
{
    none,
    terminal,
    transfer,
    edit,
    settings,
    connect,
    server,
    sidebar_toggle,
    close,
    plus,
    chevron,
    chevron_left,
    folder,
    minimize,
    maximize,
    restore,
    replace_one,
    replace_all,
    eye,
    eye_off,
};

enum class UiTextAlign
{
    leading,
    center,
    trailing,
};

struct UiElement
{
    int id{};
    UiRole role{UiRole::label};
    D2D1_RECT_F bounds{};
    std::wstring text;
    UiIcon icon{UiIcon::none};
    UiTextAlign alignment{UiTextAlign::leading};
    bool selected{};
    bool enabled{true};
    bool visible{true};
    bool status_online{};
    bool compact_text{};
    float text_right_inset{};
    // 可滚动内容的绘制和命中测试共用同一裁剪范围，避免覆盖固定导航或误点隐藏项。
    std::optional<D2D1_RECT_F> clip_bounds;
    bool outlined{};
    bool error{};
};

class UiSurface final
{
public:
    UiSurface();
    ~UiSurface();

    UiSurface(const UiSurface &) = delete;
    UiSurface &operator=(const UiSurface &) = delete;

    bool Initialize(HWND window);
    void DpiChanged();
    void ResetDeviceResources();
    void Resize(UINT width, UINT height);

    void ClearElements();
    UiElement &Add(UiElement element);
    const std::vector<UiElement> &elements() const noexcept;
    // 小面积选中线由页面计时器更新，不参与控件布局或命中测试。
    void SetOverlayAccent(std::optional<D2D1_RECT_F> bounds) noexcept;
    // 轻动效只更新已有元素几何，不重建文本/命中模型；未找到 ID 时返回 false。
    bool SetElementBounds(int nId, D2D1_RECT_F tBounds) noexcept;

    void Paint(D2D1_COLOR_F clear_color, bool reuse_header = false);
    bool HasCachedHeader() const noexcept;
    void ReleaseCachedHeader() noexcept;
    // WM_PRINTCLIENT 和离屏回归检查复用真实绘制路径，不截取用户桌面。
    void PaintTo(HDC dc, const RECT &bounds, D2D1_COLOR_F clear_color);

    bool PointerMove(POINT point);
    void PointerLeave();
    bool PointerDown(POINT point);
    std::optional<int> PointerUp(POINT point);
    void CancelPointer();

    int hovered_id() const noexcept;
    int pressed_id() const noexcept;

private:
    struct THeaderCache;
    std::unique_ptr<THeaderCache> m_pHeader;
    bool PaintCachedHeader(HDC hDc, const RECT &tDirty, D2D1_COLOR_F tClearColor);
    void PaintRegion(HDC hDc, const RECT &tDirty, D2D1_COLOR_F tClearColor);
    void PaintFlatTail(HDC hDc, RECT &tDirty, D2D1_COLOR_F tClearColor) const;
    bool EnsureDeviceResources(HDC dc, const RECT &bounds);
    bool EnsureTextFormats();
    const UiElement *HitTest(POINT point) const noexcept;
    void DrawElement(const UiElement &element);
    void DrawIcon(UiIcon icon, D2D1_RECT_F bounds, ID2D1Brush *brush);
    void DrawText(const UiElement &element, D2D1_RECT_F bounds, ID2D1Brush *brush);
    ID2D1SolidColorBrush *Brush(D2D1_COLOR_F color);

    HWND m_hWindow{};
    UINT m_nDpi{96};
    IDWriteFactory *dwrite_factory_{};
    ID2D1DCRenderTarget *target_{};
    ID2D1SolidColorBrush *brush_{};
    IDWriteTextFormat *m_pBodyFormat{};
    IDWriteTextFormat *m_pSemiboldFormat{};
    IDWriteTextFormat *m_pCompactTabFormat{};
    IDWriteTextFormat *m_pHeadingFormat{};
    IDWriteTextFormat *m_pCaptionFormat{};
    std::vector<UiElement> m_arElements;
    std::optional<D2D1_RECT_F> m_tOverlayAccent;
    int m_nHoveredId{};
    int m_nPressedId{};
    bool m_bTrackingMouse{};
    bool m_bPaintRetryPending{};
};

// 两个页面共用的轻量拖影：开始时画一次，移动只交给窗口合成器，不同步重画正文。
class TabDragVisual final
{
public:
    ~TabDragVisual();
    bool Begin(HWND owner,
               const wchar_t *class_name,
               std::wstring_view title,
               UiIcon icon,
               D2D1_RECT_F bounds,
               POINT origin,
               POINT point) noexcept;
    void Move(POINT point) noexcept;
    void Hide() noexcept;
    void Destroy() noexcept;

private:
    static LRESULT CALLBACK WindowProc(HWND, UINT, WPARAM, LPARAM);
    HWND m_hWindow{};
    HWND m_hOwner{};
    UiSurface m_tSurface;
    POINT m_tOffset{};
};

D2D1_COLOR_F UiColor(COLORREF color, float alpha = 1.0F) noexcept;

inline D2D1_RECT_F UiRect(float left, float top, float right, float bottom) noexcept
{
    return D2D1::RectF(left, top, right, bottom);
}

} // namespace SLink::ui::detail
