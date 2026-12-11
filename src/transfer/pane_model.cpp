// 文件传输窗格的纯数据模型与等宽布局计算，不包含 HWND 或持久化状态。
#include "transfer/pane_model.hpp"

#include <algorithm>
#include <stdexcept>

namespace SLink::transfer
{

TransferPaneModel::TransferPaneModel(FileUri tInitialLocalLocation)
{
    if (!tInitialLocalLocation.is_local())
    {
        throw std::invalid_argument("The initial transfer pane must be local");
    }
    m_arPanes.push_back({m_tNextId++, TransferPaneKind::Local, {}, std::move(tInitialLocalLocation)});
}

TransferPaneId TransferPaneModel::local_pane_id() const noexcept
{
    return m_arPanes.front().id;
}

TransferPaneId TransferPaneModel::open_remote(std::string sServerId, std::string sInitialPath)
{
    if (sServerId.empty())
    {
        throw std::invalid_argument("A remote pane requires a server id");
    }
    const auto tId = m_tNextId++;
    m_arPanes.push_back({tId, TransferPaneKind::Remote, sServerId, FileUri::sftp(sServerId, sInitialPath)});
    return tId;
}

bool TransferPaneModel::close(const TransferPaneId tId)
{
    const auto tFound = std::ranges::find(m_arPanes, tId, &TransferPane::id);
    if (tFound == m_arPanes.end() || !tFound->closable())
    {
        return false;
    }
    m_arPanes.erase(tFound);
    return true;
}

bool TransferPaneModel::set_location(const TransferPaneId tId, FileUri tLocation)
{
    const auto tFound = std::ranges::find(m_arPanes, tId, &TransferPane::id);
    if (tFound == m_arPanes.end())
    {
        return false;
    }
    if (tFound->kind == TransferPaneKind::Local && !tLocation.is_local())
    {
        return false;
    }
    if (tFound->kind == TransferPaneKind::Remote &&
        (!tLocation.is_sftp() || tLocation.authority() != tFound->server_id))
    {
        return false;
    }
    tFound->location = std::move(tLocation);
    return true;
}

const TransferPane *TransferPaneModel::find(const TransferPaneId tId) const noexcept
{
    const auto tFound = std::ranges::find(m_arPanes, tId, &TransferPane::id);
    return tFound == m_arPanes.end() ? nullptr : &*tFound;
}

PaneColumns TransferPaneModel::columns_for_width(const float fPaneWidth) noexcept
{
    PaneColumns tResult;
    // Hide least important metadata first; filename and connection/status remain.
    tResult.permissions = fPaneWidth >= 520.0F;
    tResult.modified = fPaneWidth >= 390.0F;
    tResult.size = fPaneWidth >= 280.0F;
    return tResult;
}

std::vector<PanePlacement> TransferPaneModel::layout(const float fAvailableWidth) const
{
    if (fAvailableWidth < 0.0F)
    {
        throw std::invalid_argument("Available pane width cannot be negative");
    }
    const auto tWidth = m_arPanes.empty() ? 0.0F : fAvailableWidth / static_cast<float>(m_arPanes.size());
    std::vector<PanePlacement> arResult;
    arResult.reserve(m_arPanes.size());
    for (std::size_t nIndex = 0; nIndex < m_arPanes.size(); ++nIndex)
    {
        arResult.push_back(
            {m_arPanes[nIndex].id, tWidth * static_cast<float>(nIndex), tWidth, columns_for_width(tWidth)});
    }
    return arResult;
}

} // namespace SLink::transfer
