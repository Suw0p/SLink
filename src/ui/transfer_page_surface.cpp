#include "ui/transfer_page_surface.hpp"

#include "ui/win32_ui_internal.hpp"

#include <algorithm>

namespace SLink::ui::detail
{

void BuildTransferPageSurface(UiSurface &tSurface, const TransferSurfaceLayout &tLayout)
{
    // 每次按当前快照重建命中区域，避免标签移动或关闭后残留旧控件位置。
    tSurface.ClearElements();
    const float fScale = static_cast<float>(tLayout.dpi) / 96.0F;
    const float fStripHeight = 34.0F * fScale;
    const auto tAddTab = [&](const std::size_t nIndex, const float fLeft, const float fTop, const float fRight)
    {
        if (nIndex >= tLayout.tabs.size())
        {
            return;
        }
        const auto &tTab = tLayout.tabs[nIndex];
        const float fInset = 3.0F * fScale;
        const float fTabBottom = fTop + fStripHeight - 1.0F * fScale;
        tSurface.Add({
            .id = kTransferPaneTabBaseId + static_cast<int>(nIndex),
            .role = UiRole::file_tab,
            .bounds = UiRect(fLeft, fTop + fInset, fRight, fTabBottom),
            .text = tTab.title + (tTab.phase == ViewPhase::Connecting ? L" · 连接中"
                                  : tTab.phase == ViewPhase::Loading  ? L" · 加载中"
                                  : tTab.phase == ViewPhase::Error    ? L" · 失败"
                                                                      : L""),
            .icon = tTab.local ? UiIcon::folder : UiIcon::server,
            .alignment = UiTextAlign::leading,
            .selected = tTab.selected,
            .compact_text = true,
        });
        if (!tTab.local)
        {
            const float fCloseSize = 18.0F * fScale;
            tSurface.Add({
                .id = kTransferPaneTabCloseBaseId + static_cast<int>(nIndex),
                .role = UiRole::tab_close,
                .bounds = UiRect(fRight - fCloseSize - 5.0F * fScale,
                                 fTop + (fStripHeight - fCloseSize) / 2.0F,
                                 fRight - 5.0F * fScale,
                                 fTop + (fStripHeight + fCloseSize) / 2.0F),
                .icon = UiIcon::close,
                .alignment = UiTextAlign::center,
            });
        }
    };
    // 各分屏独立布局标签；这里只计算展示元素，不移动底层文件列表窗口。
    for (const auto &tGroup : tLayout.groups)
    {
        const RECT &tBounds = tGroup.bounds;
        if (tBounds.right <= tBounds.left || tBounds.bottom <= tBounds.top || tGroup.tab_indexes.empty())
        {
            continue;
        }
        const float fLeft = static_cast<float>(tBounds.left);
        const float fTop = static_cast<float>(tBounds.top);
        const float fRight = static_cast<float>(tBounds.right);
        tSurface.Add({.role = UiRole::panel, .bounds = UiRect(fLeft, fTop, fRight, fTop + fStripHeight)});
        float fTabLeft = fLeft + 5.0F * fScale;
        const float fAvailable = fRight - fTabLeft - 5.0F * fScale;
        const float fTabWidth =
            std::clamp(fAvailable / static_cast<float>(tGroup.tab_indexes.size()), 78.0F * fScale, 147.0F * fScale);
        for (const std::size_t nIndex : tGroup.tab_indexes)
        {
            if (fTabLeft >= fRight)
            {
                break;
            }
            const float fTabRight = std::min(fTabLeft + fTabWidth, fRight);
            tAddTab(nIndex, fTabLeft, fTop, fTabRight);
            fTabLeft = fTabRight + 2.0F * fScale;
        }
    }
    if (tLayout.split_separator)
    {
        const auto &tSeparator = *tLayout.split_separator;
        const float fX = static_cast<float>(tSeparator.right);
        tSurface.Add({
            .role = UiRole::separator,
            .bounds = UiRect(fX,
                             static_cast<float>(tSeparator.top),
                             fX + std::max(2.0F, 2.0F * fScale),
                             static_cast<float>(tSeparator.bottom)),
        });
    }
    if (tLayout.drop_zone)
    {
        const RECT &tDrop = *tLayout.drop_zone;
        tSurface.Add({
            .role = UiRole::separator,
            .bounds = UiRect(static_cast<float>(tDrop.left),
                             static_cast<float>(tDrop.top),
                             static_cast<float>(tDrop.right),
                             static_cast<float>(tDrop.bottom)),
        });
    }
    if (tLayout.insertion)
    {
        const float fHalfWidth = std::max(1.0F, 1.5F * fScale);
        const auto &tInsertion = *tLayout.insertion;
        tSurface.Add({
            .role = UiRole::tab_insert,
            .bounds = UiRect(tInsertion.x - fHalfWidth,
                             tInsertion.top + 2.0F * fScale,
                             tInsertion.x + fHalfWidth,
                             tInsertion.bottom - 2.0F * fScale),
        });
    }
    if (tLayout.queue_splitter_y > 0)
    {
        tSurface.Add({
            .role = UiRole::separator,
            .bounds = UiRect(static_cast<float>(tLayout.content_left),
                             static_cast<float>(tLayout.queue_splitter_y),
                             static_cast<float>(tLayout.width),
                             static_cast<float>(tLayout.queue_splitter_y) + std::max(2.0F, 2.0F * fScale)),
        });
    }
    tSurface.Add({
        .role = UiRole::panel,
        .bounds = UiRect(static_cast<float>(tLayout.content_left),
                         static_cast<float>(tLayout.queue_y),
                         static_cast<float>(tLayout.width),
                         static_cast<float>(tLayout.queue_y + tLayout.queue_toolbar_height)),
    });
    tSurface.Add({
        .role = UiRole::card,
        .bounds = UiRect(static_cast<float>(tLayout.content_left),
                         static_cast<float>(tLayout.queue_y + tLayout.queue_toolbar_height),
                         static_cast<float>(tLayout.width) - 8.0F * fScale,
                         static_cast<float>(tLayout.client_bottom) - 8.0F * fScale),
    });
    tSurface.Add({
        .role = UiRole::muted,
        .bounds = UiRect(static_cast<float>(tLayout.concurrency_label_x),
                         static_cast<float>(tLayout.queue_y),
                         static_cast<float>(tLayout.concurrency_label_x + tLayout.concurrency_label_width),
                         static_cast<float>(tLayout.queue_y + tLayout.queue_toolbar_height)),
        .text = L"并发",
        .alignment = UiTextAlign::center,
    });
    const float fStatusLeft = static_cast<float>(tLayout.content_left) + 10.0F * fScale;
    float fStatusRight = static_cast<float>(tLayout.concurrency_label_x) - 10.0F * fScale;
    // 窄窗格先保证并发控件不被遮挡，剩余空间足够时才放置取消入口。
    if (tLayout.mutation_cancellable && fStatusRight - fStatusLeft >= 90.0F * fScale)
    {
        tSurface.Add({
            .id = kFileMutationCancelId,
            .role = UiRole::ghost_button,
            .bounds = UiRect(fStatusRight - 44.0F * fScale,
                             static_cast<float>(tLayout.queue_y) + 2.0F * fScale,
                             fStatusRight,
                             static_cast<float>(tLayout.queue_y + tLayout.queue_toolbar_height) - 2.0F * fScale),
            .text = L"取消",
        });
        fStatusRight -= 52.0F * fScale;
    }
    if (!tLayout.status_text.empty() && fStatusRight > fStatusLeft)
    {
        tSurface.Add({
            .role = UiRole::muted,
            .bounds = UiRect(fStatusLeft,
                             static_cast<float>(tLayout.queue_y),
                             fStatusRight,
                             static_cast<float>(tLayout.queue_y + tLayout.queue_toolbar_height)),
            .text = tLayout.status_text,
        });
    }
    tSurface.Add({
        .role = UiRole::card,
        .bounds = UiRect(static_cast<float>(tLayout.concurrency_frame.left),
                         static_cast<float>(tLayout.concurrency_frame.top),
                         static_cast<float>(tLayout.concurrency_frame.right),
                         static_cast<float>(tLayout.concurrency_frame.bottom)),
    });
}

} // namespace SLink::ui::detail
