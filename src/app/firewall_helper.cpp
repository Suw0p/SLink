// 防火墙管理员辅助进程及主进程客户端实现。双方仅通过受限命名管道协议增删本会话的
// TCP 入站规则，退出时执行会话级清理。
#include "app/firewall_helper.hpp"

#include <windows.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <mutex>
#include <netfw.h>
#include <set>
#include <shellapi.h>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace SLink::app
{
namespace
{

constexpr std::uint32_t nKProtocolMagic = 0x4B4E4C53U; // SLNK
constexpr std::uint32_t nKProtocolVersion = 2;
constexpr wchar_t chKPipePrefix[] = LR"(\\.\pipe\SLink.Firewall.)";
constexpr wchar_t chKRulePrefix[] = L"SLink Port Forward ";
constexpr wchar_t chKRuleGroup[] = L"SLink";
constexpr DWORD nKIpcTimeoutMs = 15'000;

enum class HelperOperation : std::uint32_t
{
    initialize = 1,
    add_rule = 2,
    remove_rule = 3,
    shutdown_if_clean = 4,
    terminate_after_cleanup = 5,
    cleanup_recovery_rule = 6,
};

struct THelperRequest
{
    std::uint32_t m_nMagic{nKProtocolMagic};
    std::uint32_t m_nVersion{nKProtocolVersion};
    HelperOperation m_tOperation{HelperOperation::initialize};
    std::uint16_t m_nLocalPort{};
    std::uint16_t m_nReserved{};
    wchar_t m_chCleanupSession[33]{};
};

struct THelperResponse
{
    std::uint32_t m_nMagic{nKProtocolMagic};
    std::uint32_t m_nVersion{nKProtocolVersion};
    std::int32_t m_nResult{};
    std::uint32_t m_nEnabled{};
    std::uint32_t m_nCleanupConfirmed{};
    wchar_t m_chMessage[192]{};
};

static_assert(std::is_trivially_copyable_v<THelperRequest>);
static_assert(std::is_trivially_copyable_v<THelperResponse>);

template <typename T> class CComPtr final
{
public:
    CComPtr() = default;
    ~CComPtr()
    {
        Reset();
    }
    CComPtr(const CComPtr &) = delete;
    CComPtr &operator=(const CComPtr &) = delete;
    CComPtr(CComPtr &&tOther) noexcept : m_pValue(std::exchange(tOther.m_pValue, nullptr))
    {
    }
    CComPtr &operator=(CComPtr &&tOther) noexcept
    {
        if (this != &tOther)
        {
            Reset();
            m_pValue = std::exchange(tOther.m_pValue, nullptr);
        }
        return *this;
    }
    T *operator->() const noexcept
    {
        return m_pValue;
    }
    T *Get() const noexcept
    {
        return m_pValue;
    }
    T **Put() noexcept
    {
        Reset();
        return &m_pValue;
    }
    explicit operator bool() const noexcept
    {
        return m_pValue != nullptr;
    }
    void Reset() noexcept
    {
        if (m_pValue)
        {
            m_pValue->Release();
        }
        m_pValue = nullptr;
    }

private:
    T *m_pValue{};
};

class CUniqueHandle final
{
public:
    CUniqueHandle() = default;
    explicit CUniqueHandle(HANDLE hValue) : m_hValue(hValue)
    {
    }
    ~CUniqueHandle()
    {
        Reset();
    }
    CUniqueHandle(const CUniqueHandle &) = delete;
    CUniqueHandle &operator=(const CUniqueHandle &) = delete;
    CUniqueHandle(CUniqueHandle &&tOther) noexcept : m_hValue(std::exchange(tOther.m_hValue, nullptr))
    {
    }
    CUniqueHandle &operator=(CUniqueHandle &&tOther) noexcept
    {
        if (this != &tOther)
        {
            Reset();
            m_hValue = std::exchange(tOther.m_hValue, nullptr);
        }
        return *this;
    }
    HANDLE Get() const noexcept
    {
        return m_hValue;
    }
    HANDLE release() noexcept
    {
        return std::exchange(m_hValue, nullptr);
    }
    explicit operator bool() const noexcept
    {
        return m_hValue && m_hValue != INVALID_HANDLE_VALUE;
    }
    void Reset(HANDLE hValue = nullptr) noexcept
    {
        if (m_hValue && m_hValue != INVALID_HANDLE_VALUE)
        {
            CloseHandle(m_hValue);
        }
        m_hValue = hValue;
    }

private:
    HANDLE m_hValue{};
};

std::wstring WindowsMessage(HRESULT tResult)
{
    wchar_t *pRaw{};
    const DWORD nSize =
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr,
                       static_cast<DWORD>(tResult),
                       0,
                       reinterpret_cast<wchar_t *>(&pRaw),
                       0,
                       nullptr);
    std::wstring sText = nSize && pRaw ? std::wstring(pRaw, nSize) : L"Windows 防火墙操作失败。";
    if (pRaw)
    {
        LocalFree(pRaw);
    }
    while (!sText.empty() && (sText.back() == L'\r' || sText.back() == L'\n' || iswspace(sText.back())))
    {
        sText.pop_back();
    }
    return sText;
}

void SetResponseMessage(THelperResponse &tResponse, std::wstring_view sText)
{
    const std::size_t nCount = std::min(sText.size(), std::size(tResponse.m_chMessage) - 1);
    std::copy_n(sText.data(), nCount, tResponse.m_chMessage);
    tResponse.m_chMessage[nCount] = L'\0';
}

std::wstring ExecutablePath()
{
    std::wstring sPath(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, sPath.data(), static_cast<DWORD>(sPath.size()));
    if (length == 0 || length >= sPath.size())
    {
        return {};
    }
    sPath.resize(length);
    return sPath;
}

std::wstring MakeSessionId()
{
    GUID tId{};
    if (FAILED(CoCreateGuid(&tId)))
    {
        return {};
    }
    wchar_t chValue[40]{};
    if (StringFromGUID2(tId, chValue, static_cast<int>(std::size(chValue))) <= 0)
    {
        return {};
    }
    std::wstring sResult;
    sResult.reserve(32);
    for (const wchar_t chCh : std::wstring_view(chValue))
    {
        if (iswxdigit(chCh))
        {
            sResult.push_back(static_cast<wchar_t>(towlower(chCh)));
        }
    }
    return sResult.size() == 32 ? sResult : std::wstring{};
}

bool ValidSessionId(std::wstring_view sValue)
{
    return sValue.size() == 32 && std::ranges::all_of(sValue,
                                                      [](wchar_t chCh)
                                                      {
                                                          return iswxdigit(chCh);
                                                      });
}

std::wstring RuleName(std::wstring_view sSession, std::uint16_t nPort)
{
    return std::wstring(chKRulePrefix) + std::wstring(sSession) + L" " + std::to_wstring(nPort);
}

std::wstring SessionMutexName(std::wstring_view sSession)
{
    return L"Local\\SLink.Firewall.Session." + std::wstring(sSession);
}

// 访问被拒绝等错误不能解释为会话不存在，否则会误删仍在使用的其他实例规则。
bool SessionDefinitelyInactive(std::wstring_view sSession)
{
    CUniqueHandle tActive(OpenMutexW(SYNCHRONIZE, FALSE, SessionMutexName(sSession).c_str()));
    return !tActive && GetLastError() == ERROR_FILE_NOT_FOUND;
}

// 先完整、可靠地枚举，再开始删除。枚举中断、接口/名称读取失败均不能返回成功。
template <typename Next, typename ReadName>
HRESULT CollectRuleNames(Next tNext, ReadName tReadName, std::vector<std::wstring> &arNames)
{
    for (;;)
    {
        const HRESULT tResult = tNext();
        if (tResult == S_FALSE)
        {
            return S_OK;
        }
        if (tResult != S_OK)
        {
            return FAILED(tResult) ? tResult : E_UNEXPECTED;
        }
        std::wstring sName;
        const HRESULT tRead = tReadName(sName);
        if (tRead != S_OK)
        {
            return FAILED(tRead) ? tRead : E_UNEXPECTED;
        }
        arNames.push_back(std::move(sName));
    }
}

class CFirewallPolicy final
{
public:
    HRESULT Open()
    {
        if (m_tRules)
        {
            return S_OK;
        }
        HRESULT tResult = CoCreateInstance(__uuidof(NetFwPolicy2),
                                           nullptr,
                                           CLSCTX_INPROC_SERVER,
                                           __uuidof(INetFwPolicy2),
                                           reinterpret_cast<void **>(m_tPolicy.Put()));
        if (FAILED(tResult))
        {
            return tResult;
        }
        return m_tPolicy->get_Rules(m_tRules.Put());
    }

    HRESULT Add(std::wstring_view sSession, std::uint16_t nPort)
    {
        HRESULT tResult = Open();
        if (FAILED(tResult))
        {
            return tResult;
        }
        CComPtr<INetFwRule> tRule;
        tResult = CoCreateInstance(__uuidof(NetFwRule),
                                   nullptr,
                                   CLSCTX_INPROC_SERVER,
                                   __uuidof(INetFwRule),
                                   reinterpret_cast<void **>(tRule.Put()));
        if (FAILED(tResult))
        {
            return tResult;
        }

        const std::wstring sName = RuleName(sSession, nPort);
        const std::wstring sPortText = std::to_wstring(nPort);
        const std::wstring sExecutable = ExecutablePath();
        if (sExecutable.empty())
        {
            return E_UNEXPECTED;
        }

        const auto tSetString = [](auto tSetter, std::wstring_view sValue)
        {
            BSTR tText = SysAllocStringLen(sValue.data(), static_cast<UINT>(sValue.size()));
            if (!tText)
            {
                return E_OUTOFMEMORY;
            }
            const HRESULT tSetResult = tSetter(tText);
            SysFreeString(tText);
            return tSetResult;
        };
        if (FAILED(tResult = tSetString(
                       [&](BSTR tText)
                       {
                           return tRule->put_Name(tText);
                       },
                       sName)) ||
            FAILED(tResult = tSetString(
                       [&](BSTR tText)
                       {
                           return tRule->put_Description(tText);
                       },
                       L"SLink 当前运行会话创建的临时端口转发规则")) ||
            FAILED(tResult = tSetString(
                       [&](BSTR tText)
                       {
                           return tRule->put_ApplicationName(tText);
                       },
                       sExecutable)))
        {
            return tResult;
        }

        // LocalPorts is protocol-dependent. INetFwRule defaults to ANY and
        // returns E_INVALIDARG if the port list is assigned before TCP/UDP.
        if (FAILED(tResult = tRule->put_Protocol(NET_FW_IP_PROTOCOL_TCP)) ||
            FAILED(tResult = tSetString(
                       [&](BSTR tText)
                       {
                           return tRule->put_LocalPorts(tText);
                       },
                       sPortText)) ||
            FAILED(tResult = tSetString(
                       [&](BSTR tText)
                       {
                           return tRule->put_RemoteAddresses(tText);
                       },
                       L"LocalSubnet")) ||
            FAILED(tResult = tSetString(
                       [&](BSTR tText)
                       {
                           return tRule->put_Grouping(tText);
                       },
                       chKRuleGroup)))
        {
            return tResult;
        }
        if (FAILED(tResult = tRule->put_Direction(NET_FW_RULE_DIR_IN)) ||
            FAILED(tResult = tRule->put_Action(NET_FW_ACTION_ALLOW)) ||
            FAILED(tResult = tRule->put_Profiles(NET_FW_PROFILE2_DOMAIN | NET_FW_PROFILE2_PRIVATE)) ||
            FAILED(tResult = tRule->put_EdgeTraversal(VARIANT_FALSE)) ||
            FAILED(tResult = tRule->put_Enabled(VARIANT_TRUE)))
        {
            return tResult;
        }
        return m_tRules->Add(tRule.Get());
    }

    HRESULT Remove(std::wstring_view sSession, std::uint16_t nPort)
    {
        return RemoveByName(RuleName(sSession, nPort));
    }

    HRESULT CleanupSession(std::wstring_view sSession)
    {
        return RemoveMatching(
            [&](std::wstring_view sName)
            {
                return sName.starts_with(std::wstring(chKRulePrefix) + std::wstring(sSession) + L" ");
            });
    }

    HRESULT CleanupStaleSessions(std::wstring_view sCurrentSession)
    {
        return RemoveMatching(
            [&](std::wstring_view sName)
            {
                if (!sName.starts_with(chKRulePrefix))
                {
                    return false;
                }
                const std::wstring_view sRest = sName.substr(std::size(chKRulePrefix) - 1);
                const std::size_t nSeparator = sRest.find(L' ');
                if (nSeparator == std::wstring_view::npos)
                {
                    return false;
                }
                const std::wstring_view sSession = sRest.substr(0, nSeparator);
                if (!ValidSessionId(sSession) || sSession == sCurrentSession)
                {
                    return false;
                }
                return SessionDefinitelyInactive(sSession);
            });
    }

private:
    template <typename Predicate> HRESULT RemoveMatching(Predicate tPredicate)
    {
        HRESULT tResult = Open();
        if (FAILED(tResult))
        {
            return tResult;
        }
        CComPtr<IUnknown> tUnknown;
        tResult = m_tRules->get__NewEnum(tUnknown.Put());
        if (FAILED(tResult))
        {
            return tResult;
        }
        CComPtr<IEnumVARIANT> tValues;
        tResult = tUnknown->QueryInterface(__uuidof(IEnumVARIANT), reinterpret_cast<void **>(tValues.Put()));
        if (FAILED(tResult))
        {
            return tResult;
        }

        std::vector<std::wstring> arNames;
        VARIANT tValue{};
        VariantInit(&tValue);
        ULONG nFetched{};
        tResult = CollectRuleNames(
            [&]
            {
                VariantClear(&tValue);
                VariantInit(&tValue);
                nFetched = 0;
                const auto tStatus = tValues->Next(1, &tValue, &nFetched);
                if ((tStatus == S_OK && nFetched == 1) || (tStatus == S_FALSE && nFetched == 0))
                {
                    return tStatus;
                }
                return FAILED(tStatus) ? tStatus : E_UNEXPECTED;
            },
            [&](std::wstring &sName) -> HRESULT
            {
                if (tValue.vt != VT_DISPATCH || !tValue.pdispVal)
                {
                    return E_UNEXPECTED;
                }
                CComPtr<INetFwRule> tRule;
                auto tStatus =
                    tValue.pdispVal->QueryInterface(__uuidof(INetFwRule), reinterpret_cast<void **>(tRule.Put()));
                if (tStatus != S_OK || !tRule)
                {
                    return FAILED(tStatus) ? tStatus : E_UNEXPECTED;
                }
                BSTR tRawName{};
                tStatus = tRule->get_Name(&tRawName);
                if (tStatus == S_OK && tRawName)
                {
                    sName.assign(tRawName, SysStringLen(tRawName));
                }
                else if (SUCCEEDED(tStatus))
                {
                    tStatus = E_UNEXPECTED;
                }
                SysFreeString(tRawName);
                return tStatus;
            },
            arNames);
        VariantClear(&tValue);
        if (FAILED(tResult))
        {
            return tResult;
        }

        HRESULT tFirstFailure = S_OK;
        for (const auto &tName : arNames)
        {
            if (!tPredicate(tName))
            {
                continue;
            }
            const HRESULT tRemoved = RemoveByName(tName);
            if (FAILED(tRemoved) && SUCCEEDED(tFirstFailure))
            {
                tFirstFailure = tRemoved;
            }
        }
        return tFirstFailure;
    }

    HRESULT RemoveByName(std::wstring_view sName)
    {
        HRESULT tResult = Open();
        if (FAILED(tResult))
        {
            return tResult;
        }
        BSTR tText = SysAllocStringLen(sName.data(), static_cast<UINT>(sName.size()));
        if (!tText)
        {
            return E_OUTOFMEMORY;
        }
        tResult = m_tRules->Remove(tText);
        SysFreeString(tText);
        if (tResult == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
        {
            return S_OK;
        }
        return tResult;
    }

    CComPtr<INetFwPolicy2> m_tPolicy;
    CComPtr<INetFwRules> m_tRules;
};

bool ReadExact(HANDLE hPipe, void *pData, DWORD nSize)
{
    DWORD nRead{};
    return ReadFile(hPipe, pData, nSize, &nRead, nullptr) && nRead == nSize;
}

bool WriteExact(HANDLE hPipe, const void *pData, DWORD nSize)
{
    DWORD nWritten{};
    return WriteFile(hPipe, pData, nSize, &nWritten, nullptr) && nWritten == nSize;
}

bool SameExecutable(HANDLE process)
{
    std::wstring sParentPath(32768, L'\0');
    DWORD length = static_cast<DWORD>(sParentPath.size());
    if (!QueryFullProcessImageNameW(process, 0, sParentPath.data(), &length))
    {
        return false;
    }
    sParentPath.resize(length);
    const std::wstring sCurrent = ExecutablePath();
    return !sCurrent.empty() && _wcsicmp(sCurrent.c_str(), sParentPath.c_str()) == 0;
}

int RunElevatedHelper(DWORD nParentPid, std::wstring sPipeName, std::wstring sSession)
{
    // 提权边界只接收固定大小、带版本和 magic 的私有协议。辅助进程同时校验父进程
    // 可执行文件、管道名前缀和会话标识，不能被当作通用管理员命令代理使用。
    if (!sPipeName.starts_with(chKPipePrefix) || sPipeName.size() > 240 || !ValidSessionId(sSession) || nParentPid == 0)
    {
        return ERROR_INVALID_PARAMETER;
    }
    CUniqueHandle tParent(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, nParentPid));
    if (!tParent || !SameExecutable(tParent.Get()))
    {
        return ERROR_ACCESS_DENIED;
    }

    CUniqueHandle tSessionMutex(CreateMutexW(nullptr, FALSE, SessionMutexName(sSession).c_str()));
    if (!tSessionMutex)
    {
        return static_cast<int>(GetLastError());
    }

    CUniqueHandle tPipe;
    const ULONGLONG tDeadline = GetTickCount64() + nKIpcTimeoutMs;
    while (GetTickCount64() < tDeadline)
    {
        if (WaitForSingleObject(tParent.Get(), 0) == WAIT_OBJECT_0)
        {
            return ERROR_BROKEN_PIPE;
        }
        HANDLE hConnected = CreateFileW(sPipeName.c_str(),
                                        GENERIC_READ | GENERIC_WRITE,
                                        0,
                                        nullptr,
                                        OPEN_EXISTING,
                                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                                        nullptr);
        if (hConnected != INVALID_HANDLE_VALUE)
        {
            tPipe.Reset(hConnected);
            break;
        }
        if (GetLastError() != ERROR_PIPE_BUSY)
        {
            return GetLastError();
        }
        WaitNamedPipeW(sPipeName.c_str(), 200);
    }
    if (!tPipe)
    {
        return ERROR_TIMEOUT;
    }
    DWORD nMode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(tPipe.Get(), &nMode, nullptr, nullptr))
    {
        return static_cast<int>(GetLastError());
    }

    const HRESULT tCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(tCom) && tCom != RPC_E_CHANGED_MODE)
    {
        return static_cast<int>(tCom);
    }
    const bool bUninitialize = SUCCEEDED(tCom);
    CFirewallPolicy tPolicy;
    std::set<std::uint16_t> arActivePorts;

    for (;;)
    {
        THelperRequest tRequest{};
        if (!ReadExact(tPipe.Get(), &tRequest, sizeof(tRequest)))
        {
            break;
        }
        THelperResponse tResponse;
        bool bExitAfterResponse = false;
        if (tRequest.m_nMagic != nKProtocolMagic || tRequest.m_nVersion != nKProtocolVersion)
        {
            tResponse.m_nResult = E_INVALIDARG;
            SetResponseMessage(tResponse, L"辅助进程通信协议无效。");
            bExitAfterResponse = true;
        }
        else
        {
            HRESULT tResult = S_OK;
            switch (tRequest.m_tOperation)
            {
            case HelperOperation::initialize:
                tResult = tPolicy.CleanupStaleSessions(sSession);
                break;
            case HelperOperation::add_rule:
                if (tRequest.m_nLocalPort == 0)
                {
                    tResult = E_INVALIDARG;
                }
                else
                {
                    tResult = tPolicy.Add(sSession, tRequest.m_nLocalPort);
                    if (SUCCEEDED(tResult))
                    {
                        arActivePorts.insert(tRequest.m_nLocalPort);
                    }
                }
                tResponse.m_nEnabled = SUCCEEDED(tResult) ? 1U : 0U;
                break;
            case HelperOperation::remove_rule:
                if (tRequest.m_nLocalPort == 0)
                {
                    tResult = E_INVALIDARG;
                }
                else
                {
                    tResult = tPolicy.Remove(sSession, tRequest.m_nLocalPort);
                    if (SUCCEEDED(tResult))
                    {
                        arActivePorts.erase(tRequest.m_nLocalPort);
                    }
                }
                break;
            case HelperOperation::shutdown_if_clean:
                tResult = tPolicy.CleanupSession(sSession);
                if (SUCCEEDED(tResult))
                {
                    tResponse.m_nCleanupConfirmed = 1;
                    arActivePorts.clear();
                    bExitAfterResponse = true;
                }
                break;
            case HelperOperation::terminate_after_cleanup:
                tResult = tPolicy.CleanupSession(sSession);
                tResponse.m_nCleanupConfirmed = SUCCEEDED(tResult) ? 1U : 0U;
                arActivePorts.clear();
                bExitAfterResponse = true;
                break;
            case HelperOperation::cleanup_recovery_rule:
            {
                const auto tEnd =
                    std::find(std::begin(tRequest.m_chCleanupSession), std::end(tRequest.m_chCleanupSession), L'\0');
                const std::wstring_view sOldSession(tRequest.m_chCleanupSession,
                                                    tEnd - std::begin(tRequest.m_chCleanupSession));
                if (!ValidSessionId(sOldSession) || tRequest.m_nLocalPort == 0 || sOldSession == sSession)
                {
                    tResult = E_INVALIDARG;
                }
                else if (!SessionDefinitelyInactive(sOldSession))
                {
                    tResult = S_FALSE; // 未确认失活，不触碰其他实例，也不确认清理。
                }
                else
                {
                    tResult = tPolicy.Remove(sOldSession, tRequest.m_nLocalPort);
                    tResponse.m_nCleanupConfirmed = tResult == S_OK ? 1U : 0U;
                }
                break;
            }
            default:
                tResult = E_INVALIDARG;
                break;
            }
            tResponse.m_nResult = tResult;
            if (FAILED(tResult))
            {
                std::wstring sContext;
                if (tRequest.m_tOperation == HelperOperation::add_rule)
                {
                    sContext = L"无法创建端口 " + std::to_wstring(tRequest.m_nLocalPort) + L" 的防火墙规则：";
                }
                else if (tRequest.m_tOperation == HelperOperation::remove_rule)
                {
                    sContext = L"无法删除端口 " + std::to_wstring(tRequest.m_nLocalPort) + L" 的防火墙规则：";
                }
                else
                {
                    sContext = L"无法清理 SLink 防火墙规则：";
                }
                SetResponseMessage(tResponse, sContext + WindowsMessage(tResult));
            }
        }
        if (!WriteExact(tPipe.Get(), &tResponse, sizeof(tResponse)))
        {
            break;
        }
        if (bExitAfterResponse)
        {
            if (bUninitialize)
            {
                CoUninitialize();
            }
            return tResponse.m_nResult;
        }
    }

    (void)tPolicy.CleanupSession(sSession);
    if (bUninitialize)
    {
        CoUninitialize();
    }
    return ERROR_BROKEN_PIPE;
}

bool OverlappedTransfer(HANDLE hPipe, bool bWrite, void *pData, DWORD nSize, DWORD nTimeoutMs)
{
    CUniqueHandle tEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!tEvent)
    {
        return false;
    }
    OVERLAPPED tOverlapped{};
    tOverlapped.hEvent = tEvent.Get();
    DWORD nTransferred{};
    BOOL bStarted = bWrite ? WriteFile(hPipe, pData, nSize, &nTransferred, &tOverlapped)
                           : ReadFile(hPipe, pData, nSize, &nTransferred, &tOverlapped);
    if (!bStarted && GetLastError() != ERROR_IO_PENDING)
    {
        return false;
    }
    if (!bStarted)
    {
        if (WaitForSingleObject(tEvent.Get(), nTimeoutMs) != WAIT_OBJECT_0)
        {
            CancelIoEx(hPipe, &tOverlapped);
            // 取消是异步的；内核不再引用栈上 OVERLAPPED/请求缓冲后才能返回。
            DWORD nIgnored{};
            GetOverlappedResult(hPipe, &tOverlapped, &nIgnored, TRUE);
            return false;
        }
        if (!GetOverlappedResult(hPipe, &tOverlapped, &nTransferred, FALSE))
        {
            return false;
        }
    }
    return nTransferred == nSize;
}

bool Exchange(HANDLE hPipe,
              HelperOperation tOperation,
              std::uint16_t nPort,
              THelperResponse &tResponse,
              std::wstring_view sCleanupSession = {})
{
    THelperRequest tRequest;
    tRequest.m_tOperation = tOperation;
    tRequest.m_nLocalPort = nPort;
    if (!sCleanupSession.empty())
    {
        if (!ValidSessionId(sCleanupSession))
        {
            return false;
        }
        std::copy(sCleanupSession.begin(), sCleanupSession.end(), tRequest.m_chCleanupSession);
    }
    if (!OverlappedTransfer(hPipe, true, &tRequest, sizeof(tRequest), nKIpcTimeoutMs))
    {
        return false;
    }
    if (!OverlappedTransfer(hPipe, false, &tResponse, sizeof(tResponse), nKIpcTimeoutMs))
    {
        return false;
    }
    return tResponse.m_nMagic == nKProtocolMagic && tResponse.m_nVersion == nKProtocolVersion;
}

bool ConnectPipe(HANDLE hPipe, HANDLE process, std::stop_token tStop)
{
    CUniqueHandle tEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!tEvent)
    {
        return false;
    }
    OVERLAPPED tOverlapped{};
    tOverlapped.hEvent = tEvent.Get();
    BOOL bConnected = ConnectNamedPipe(hPipe, &tOverlapped);
    if (!bConnected)
    {
        const DWORD nError = GetLastError();
        if (nError == ERROR_PIPE_CONNECTED)
        {
            return true;
        }
        if (nError != ERROR_IO_PENDING)
        {
            return false;
        }
    }
    else
    {
        return true;
    }
    const ULONGLONG tDeadline = GetTickCount64() + nKIpcTimeoutMs;
    while (!tStop.stop_requested() && GetTickCount64() < tDeadline)
    {
        HANDLE hHandles[] = {tEvent.Get(), process};
        const DWORD nWait = WaitForMultipleObjects(2, hHandles, FALSE, 100);
        if (nWait == WAIT_OBJECT_0)
        {
            DWORD nIgnored{};
            return GetOverlappedResult(hPipe, &tOverlapped, &nIgnored, FALSE) != FALSE;
        }
        if (nWait == WAIT_OBJECT_0 + 1)
        {
            break;
        }
    }
    CancelIoEx(hPipe, &tOverlapped);
    DWORD nIgnored{};
    GetOverlappedResult(hPipe, &tOverlapped, &nIgnored, TRUE);
    return false;
}

} // namespace

struct FirewallHelperClient::Impl
{
    struct TTask
    {
        HelperOperation m_tOperation{HelperOperation::add_rule};
        std::uint16_t m_nPort{};
    };

    std::shared_ptr<ssh::IUiDispatcher> m_pDispatcher;
    StateCallback m_tStateCallback;
    RuleCallback m_tRuleCallback;
    RecoveryProvider m_tRecoveryProvider;
    CleanupCallback m_tCleanupCallback;
    std::vector<FirewallRuleIdentity> m_arRecoveryRules;
    std::vector<FirewallRuleIdentity> m_arConfirmedCleanups;
    bool m_bCleanupNotificationPending{};
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<TTask> m_arTasks;
    FirewallHelperState m_tCurrentState{FirewallHelperState::off};
    std::string m_sLastSession;
    bool m_bCleanupSucceeded{true};
    std::jthread m_tWorker;

    void ConfirmCleanup(const THelperResponse &tResponse, std::vector<FirewallRuleIdentity> arRules)
    {
        if (tResponse.m_nResult != S_OK || tResponse.m_nCleanupConfirmed != 1 || arRules.empty())
        {
            return;
        }
        std::erase_if(arRules,
                      [](const auto &tRule)
                      {
                          return tRule.local_port == 0 ||
                                 !ValidSessionId(std::wstring(tRule.session_id.begin(), tRule.session_id.end()));
                      });
        if (arRules.empty())
        {
            return;
        }
        bool bNotify{};
        {
            std::scoped_lock tLock(mutex);
            m_arConfirmedCleanups.insert(m_arConfirmedCleanups.end(), arRules.begin(), arRules.end());
            bNotify = !std::exchange(m_bCleanupNotificationPending, true);
        }
        if (bNotify && m_pDispatcher && m_tCleanupCallback)
        {
            m_pDispatcher->post(m_tCleanupCallback);
        }
    }

    void PostState(FirewallHelperState tState, std::wstring sMessage = {})
    {
        std::string sSession;
        {
            std::scoped_lock tLock(mutex);
            m_tCurrentState = tState;
            sSession = m_sLastSession;
        }
        if (m_pDispatcher && m_tStateCallback)
        {
            m_pDispatcher->post(
                [tCallback = m_tStateCallback,
                 tState,
                 tMessage = std::move(sMessage),
                 tSession = std::move(sSession)]() mutable
                {
                    tCallback({tState, std::move(tMessage), std::move(tSession)});
                });
        }
    }

    void PostRule(std::uint16_t nPort, bool bEnabled, bool bSucceeded, std::wstring sMessage = {})
    {
        std::string sSession;
        {
            std::scoped_lock tLock(mutex);
            sSession = m_sLastSession;
        }
        const std::string sRuleName = "SLink Port Forward " + sSession + " " + std::to_string(nPort);
        if (m_pDispatcher && m_tRuleCallback)
        {
            m_pDispatcher->post(
                [tCallback = m_tRuleCallback,
                 nPort,
                 bEnabled,
                 bSucceeded,
                 tMessage = std::move(sMessage),
                 sSession,
                 sRuleName]() mutable
                {
                    tCallback(
                        {nPort, bEnabled, bSucceeded, std::move(tMessage), std::move(sSession), std::move(sRuleName)});
                });
        }
    }

    void Run(std::stop_token tStop)
    {
        const std::wstring sSession = MakeSessionId();
        if (sSession.empty())
        {
            PostState(FirewallHelperState::error, L"无法创建防火墙管理会话。");
            return;
        }
        {
            std::scoped_lock tLock(mutex);
            m_sLastSession.clear();
            m_sLastSession.reserve(sSession.size());
            for (const wchar_t chCharacter : sSession)
            {
                m_sLastSession.push_back(static_cast<char>(chCharacter));
            }
            m_bCleanupSucceeded = false;
        }
        const std::wstring sPipeName =
            std::wstring(chKPipePrefix) + std::to_wstring(GetCurrentProcessId()) + L"." + sSession;
        CUniqueHandle tPipe(
            CreateNamedPipeW(sPipeName.c_str(),
                             PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                             PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                             1,
                             sizeof(THelperResponse),
                             sizeof(THelperRequest),
                             0,
                             nullptr));
        if (!tPipe || tPipe.Get() == INVALID_HANDLE_VALUE)
        {
            PostState(FirewallHelperState::error, L"无法创建防火墙辅助进程通信通道。");
            return;
        }

        const std::wstring sExecutable = ExecutablePath();
        const std::wstring sParameters =
            L"--firewall-helper " + std::to_wstring(GetCurrentProcessId()) + L" \"" + sPipeName + L"\" " + sSession;
        SHELLEXECUTEINFOW tExecute{sizeof(tExecute)};
        tExecute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        tExecute.lpVerb = L"runas";
        tExecute.lpFile = sExecutable.c_str();
        tExecute.lpParameters = sParameters.c_str();
        tExecute.nShow = SW_HIDE;
        if (!ShellExecuteExW(&tExecute))
        {
            const DWORD nError = GetLastError();
            PostState(nError == ERROR_CANCELLED ? FirewallHelperState::off : FirewallHelperState::error,
                      nError == ERROR_CANCELLED ? L"已取消管理员授权。" : WindowsMessage(HRESULT_FROM_WIN32(nError)));
            return;
        }
        CUniqueHandle tProcess(tExecute.hProcess);
        if (!ConnectPipe(tPipe.Get(), tProcess.Get(), tStop))
        {
            PostState(FirewallHelperState::error, L"管理员辅助进程未能建立连接。");
            return;
        }

        THelperResponse tInitialized;
        if (!Exchange(tPipe.Get(), HelperOperation::initialize, 0, tInitialized) || FAILED(tInitialized.m_nResult))
        {
            PostState(FirewallHelperState::error,
                      tInitialized.m_chMessage[0] ? tInitialized.m_chMessage : L"无法初始化 Windows 防火墙接口。");
            return;
        }
        PostState(FirewallHelperState::running);

        // 初始化的“运行中”只代表辅助进程可用。恢复记录逐项请求确认；已不存在也可
        // 确认，而其他活跃实例或失败项必须保留。每条请求固定大小，不发送任意规则名。
        for (const auto &tRule : m_arRecoveryRules)
        {
            if (tStop.stop_requested())
            {
                break;
            }
            {
                std::scoped_lock tLock(mutex);
                if (std::ranges::any_of(m_arTasks,
                                        [](const auto &tTask)
                                        {
                                            return tTask.m_tOperation == HelperOperation::shutdown_if_clean ||
                                                   tTask.m_tOperation == HelperOperation::terminate_after_cleanup;
                                        }))
                {
                    break;
                }
            }
            const std::wstring sOldSession(tRule.session_id.begin(), tRule.session_id.end());
            if (!ValidSessionId(sOldSession) || tRule.local_port == 0)
            {
                continue;
            }
            THelperResponse tResponse;
            if (!Exchange(
                    tPipe.Get(), HelperOperation::cleanup_recovery_rule, tRule.local_port, tResponse, sOldSession))
            {
                PostState(FirewallHelperState::error, L"管理员辅助进程通信已中断；未确认的恢复记录已保留。");
                return;
            }
            ConfirmCleanup(tResponse, {tRule});
            if (FAILED(tResponse.m_nResult))
            {
                PostState(FirewallHelperState::running, tResponse.m_chMessage);
            }
        }

        bool bDone = false;
        std::set<std::uint16_t> arSessionPorts;
        while (!bDone)
        {
            TTask tTask;
            {
                std::unique_lock tLock(mutex);
                changed.wait(tLock,
                             [&]
                             {
                                 return !m_arTasks.empty() || tStop.stop_requested();
                             });
                if (m_arTasks.empty() && tStop.stop_requested())
                {
                    tTask.m_tOperation = HelperOperation::terminate_after_cleanup;
                }
                else
                {
                    tTask = m_arTasks.front();
                    m_arTasks.pop_front();
                }
            }
            THelperResponse tResponse;
            if (!Exchange(tPipe.Get(), tTask.m_tOperation, tTask.m_nPort, tResponse))
            {
                PostState(FirewallHelperState::error, L"管理员辅助进程通信已中断。");
                break;
            }
            const bool bSucceeded = SUCCEEDED(tResponse.m_nResult);
            const std::wstring sMessage = tResponse.m_chMessage;
            switch (tTask.m_tOperation)
            {
            case HelperOperation::add_rule:
                if (bSucceeded)
                {
                    arSessionPorts.insert(tTask.m_nPort);
                }
                PostRule(tTask.m_nPort, bSucceeded, bSucceeded, sMessage);
                break;
            case HelperOperation::remove_rule:
                if (bSucceeded)
                {
                    arSessionPorts.erase(tTask.m_nPort);
                }
                PostRule(tTask.m_nPort, false, bSucceeded, sMessage);
                break;
            case HelperOperation::shutdown_if_clean:
                if (bSucceeded)
                {
                    {
                        std::scoped_lock tLock(mutex);
                        m_bCleanupSucceeded = true;
                    }
                    PostState(FirewallHelperState::off);
                    bDone = true;
                }
                else
                {
                    PostState(FirewallHelperState::running, sMessage);
                }
                break;
            case HelperOperation::terminate_after_cleanup:
            {
                std::scoped_lock tLock(mutex);
                m_bCleanupSucceeded = bSucceeded;
            }
                PostState(FirewallHelperState::off, sMessage);
                bDone = true;
                break;
            default:
                break;
            }
            if (tTask.m_tOperation == HelperOperation::shutdown_if_clean ||
                tTask.m_tOperation == HelperOperation::terminate_after_cleanup)
            {
                std::vector<FirewallRuleIdentity> arCleaned;
                std::string sId;
                sId.reserve(sSession.size());
                for (const auto tCh : sSession)
                {
                    sId.push_back(static_cast<char>(tCh)); // 会话名已限定为 ASCII 十六进制。
                }
                for (auto tPort : arSessionPorts)
                {
                    arCleaned.push_back({sId, tPort});
                }
                ConfirmCleanup(tResponse, std::move(arCleaned));
            }
        }
        DisconnectNamedPipe(tPipe.Get());
        if (tProcess)
        {
            WaitForSingleObject(tProcess.Get(), 3000);
        }
    }

    void Queue(TTask tTask)
    {
        {
            std::scoped_lock tLock(mutex);
            m_arTasks.push_back(tTask);
        }
        changed.notify_one();
    }

    bool Shutdown() noexcept
    {
        bool bJoinable{};
        {
            std::scoped_lock tLock(mutex);
            bJoinable = m_tWorker.joinable();
            if (bJoinable &&
                (m_tCurrentState == FirewallHelperState::running || m_tCurrentState == FirewallHelperState::stopping))
            {
                m_arTasks.push_front({HelperOperation::terminate_after_cleanup, 0});
            }
        }
        if (!bJoinable)
        {
            return m_bCleanupSucceeded;
        }
        changed.notify_one();
        m_tWorker.request_stop();
        m_tWorker.join();
        std::scoped_lock tLock(mutex);
        m_arTasks.clear();
        m_tCurrentState = FirewallHelperState::off;
        return m_bCleanupSucceeded;
    }
};

FirewallHelperClient::FirewallHelperClient(std::shared_ptr<ssh::IUiDispatcher> pDispatcher,
                                           StateCallback tStateCallback,
                                           RuleCallback tRuleCallback,
                                           RecoveryProvider tRecoveryProvider,
                                           CleanupCallback tCleanupCallback)
    : m_pImpl(std::make_unique<Impl>())
{
    m_pImpl->m_pDispatcher = std::move(pDispatcher);
    m_pImpl->m_tStateCallback = std::move(tStateCallback);
    m_pImpl->m_tRuleCallback = std::move(tRuleCallback);
    m_pImpl->m_tRecoveryProvider = std::move(tRecoveryProvider);
    m_pImpl->m_tCleanupCallback = std::move(tCleanupCallback);
}

FirewallHelperClient::~FirewallHelperClient()
{
    (void)Shutdown();
}

void FirewallHelperClient::SetEnabled(bool bEnabled)
{
    const FirewallHelperState tCurrent = state();
    if (bEnabled)
    {
        if (tCurrent != FirewallHelperState::off && tCurrent != FirewallHelperState::error)
        {
            return;
        }
        if (m_pImpl->m_tWorker.joinable())
        {
            m_pImpl->m_tWorker.join();
        }
        // 仓储只在发起操作的 UI 线程读取，工作线程使用非敏感的身份快照。
        auto tRecovery =
            m_pImpl->m_tRecoveryProvider ? m_pImpl->m_tRecoveryProvider() : std::vector<FirewallRuleIdentity>{};
        {
            std::scoped_lock tLock(m_pImpl->mutex);
            m_pImpl->m_arTasks.clear();
            m_pImpl->m_arRecoveryRules = std::move(tRecovery);
            m_pImpl->m_tCurrentState = FirewallHelperState::starting;
        }
        m_pImpl->PostState(FirewallHelperState::starting);
        m_pImpl->m_tWorker = std::jthread(
            [tState = m_pImpl.get()](std::stop_token tStop)
            {
                tState->Run(tStop);
            });
        return;
    }
    if (tCurrent != FirewallHelperState::running)
    {
        return;
    }
    m_pImpl->PostState(FirewallHelperState::stopping);
    m_pImpl->Queue({HelperOperation::shutdown_if_clean, 0});
}

void FirewallHelperClient::SetRule(std::uint16_t nLocalPort, bool bEnabled)
{
    if (nLocalPort == 0 || state() != FirewallHelperState::running)
    {
        return;
    }
    m_pImpl->Queue({bEnabled ? HelperOperation::add_rule : HelperOperation::remove_rule, nLocalPort});
}

FirewallHelperState FirewallHelperClient::state() const noexcept
{
    std::scoped_lock tLock(m_pImpl->mutex);
    return m_pImpl->m_tCurrentState;
}

bool FirewallHelperClient::Shutdown() noexcept
{
    return !m_pImpl || m_pImpl->Shutdown();
}

std::vector<FirewallRuleIdentity> FirewallHelperClient::TakeConfirmedCleanups()
{
    std::scoped_lock tLock(m_pImpl->mutex);
    m_pImpl->m_bCleanupNotificationPending = false;
    return std::exchange(m_pImpl->m_arConfirmedCleanups, {});
}

std::optional<int> RunFirewallHelperIfRequested()
{
    int nCount{};
    wchar_t **pArguments = CommandLineToArgvW(GetCommandLineW(), &nCount);
    if (!pArguments)
    {
        return std::nullopt;
    }
    const auto tRelease = [&]
    {
        LocalFree(pArguments);
    };
    if (nCount < 2 || std::wstring_view(pArguments[1]) != L"--firewall-helper")
    {
        tRelease();
        return std::nullopt;
    }
    if (nCount != 5)
    {
        tRelease();
        return ERROR_INVALID_PARAMETER;
    }
    wchar_t *pEnd{};
    const unsigned long nParsed = wcstoul(pArguments[2], &pEnd, 10);
    if (!pEnd || *pEnd != L'\0' || nParsed == 0 || nParsed > MAXDWORD)
    {
        tRelease();
        return ERROR_INVALID_PARAMETER;
    }
    std::wstring sPipe = pArguments[3];
    std::wstring sSession = pArguments[4];
    tRelease();
    return RunElevatedHelper(static_cast<DWORD>(nParsed), std::move(sPipe), std::move(sSession));
}

} // namespace SLink::app
