#include "ui/transfer_pane_history.hpp"

#include <cstddef>

namespace SLink::ui::detail
{

void TransferPaneHistory::Reset(const transfer::FileUri &tLocation)
{
    m_arLocations.assign(1, tLocation);
    m_nIndex = 0;
    m_bReplaying = false;
}

void TransferPaneHistory::Record(const transfer::FileUri &tCurrent, const transfer::FileUri &tTarget)
{
    if (m_bReplaying || tCurrent == tTarget)
    {
        return;
    }
    if (m_arLocations.empty())
    {
        m_arLocations.push_back(tCurrent);
        m_nIndex = 0;
    }
    if (m_nIndex + 1 < m_arLocations.size())
    {
        m_arLocations.erase(m_arLocations.begin() + static_cast<std::ptrdiff_t>(m_nIndex + 1), m_arLocations.end());
    }
    m_arLocations.push_back(tTarget);
    m_nIndex = m_arLocations.size() - 1;
}

bool TransferPaneHistory::Navigate(const bool bForward, const Request &tRequest)
{
    if (m_arLocations.empty())
    {
        return false;
    }
    const std::size_t nTarget = bForward ? m_nIndex + 1 : (m_nIndex == 0 ? m_arLocations.size() : m_nIndex - 1);
    if (nTarget >= m_arLocations.size())
    {
        return false;
    }
    // 请求回调可能同步触发 Record；临时标记阻止把后退/前进再次记成新导航。
    m_bReplaying = true;
    bool bRequested{};
    try
    {
        bRequested = tRequest(m_arLocations[nTarget]);
    }
    catch (...)
    {
        m_bReplaying = false;
        throw;
    }
    m_bReplaying = false;
    // 仅当请求被接受才提交游标；拒绝或抛异常时保留原历史位置。
    if (bRequested)
    {
        m_nIndex = nTarget;
    }
    return bRequested;
}

} // namespace SLink::ui::detail
