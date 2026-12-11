// Windows Shell 外拖：本地使用 CF_HDROP，远程使用延迟呈现的虚拟文件流。
// COM 对象跨线程访问由 FTM 封送；所有端点操作集中到受控工作线程，再由端点
// 门面转投对应 Reactor。UI 等待时允许 COM/窗口消息调度，但不执行网络操作。
#include "ui/shell_file_drag.hpp"
#include "transfer/local_endpoint.hpp"

#include <algorithm>
#include <atomic>
#include <commctrl.h>
#include <condition_variable>
#include <cstring>
#include <cwctype>
#include <deque>
#include <limits>
#include <mutex>
#include <new>
#include <shellapi.h>
#include <shldisp.h>
#include <shlobj.h>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>
#include <wrl/client.h>

namespace SLink::ui::detail
{
namespace
{
using Microsoft::WRL::ComPtr;
using transfer::FileKind;
using transfer::FileUri;

UINT SelectionFormat()
{
    return RegisterClipboardFormatW(L"SLink.FileSelection.v1");
}
UINT DescriptorFormat()
{
    return RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW);
}
UINT ContentsFormat()
{
    return RegisterClipboardFormatW(CFSTR_FILECONTENTS);
}
UINT PreferredFormat()
{
    return RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
}
struct TSelectionToken
{
    DWORD m_nProcess;
    std::uint64_t id;
};
// GetData 的所有权与 GlobalLock 的借用分别配对；路径解码/容器分配抛异常也会释放。
struct TStorageMedium final
{
    STGMEDIUM m_tValue{};
    TStorageMedium() = default;
    TStorageMedium(const TStorageMedium &) = delete;
    TStorageMedium &operator=(const TStorageMedium &) = delete;
    ~TStorageMedium()
    {
        if (m_tValue.tymed != TYMED_NULL)
        {
            ReleaseStgMedium(&m_tValue);
        }
    }
};
struct TLockedGlobal final
{
    HGLOBAL m_hHandle;
    const void *data;
    explicit TLockedGlobal(HGLOBAL hValue) : m_hHandle(hValue), data(GlobalLock(hValue))
    {
    }
    TLockedGlobal(const TLockedGlobal &) = delete;
    TLockedGlobal &operator=(const TLockedGlobal &) = delete;
    ~TLockedGlobal()
    {
        if (data)
        {
            GlobalUnlock(m_hHandle);
        }
    }
};
std::atomic<std::uint64_t> nNextExportId{};

std::wstring Wide(const std::string_view sText)
{
    const int nCount =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0);
    if (nCount <= 0)
    {
        throw std::runtime_error("Invalid UTF-8 file name");
    }
    std::wstring sResult(nCount, L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), sResult.data(), nCount);
    return sResult;
}
std::string Utf8(const std::wstring_view sText)
{
    const int nCount = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, sText.data(), static_cast<int>(sText.size()), nullptr, 0, nullptr, nullptr);
    if (nCount <= 0)
    {
        throw std::runtime_error("Invalid local path");
    }
    std::string sResult(nCount, '\0');
    WideCharToMultiByte(CP_UTF8,
                        WC_ERR_INVALID_CHARS,
                        sText.data(),
                        static_cast<int>(sText.size()),
                        sResult.data(),
                        nCount,
                        nullptr,
                        nullptr);
    return sResult;
}
// 不允许远程名称逃逸目标目录；Windows 无法表示的名称明确报错，不悄悄覆盖或改名。
void ValidateComponent(const std::wstring &sName)
{
    if (sName.empty() || sName == L"." || sName == L".." || sName.back() == L'.' || sName.back() == L' ' ||
        sName.find_first_of(L"<>:\"/\\|?*") != std::wstring::npos ||
        std::any_of(sName.begin(),
                    sName.end(),
                    [](wchar_t chC)
                    {
                        return chC < 32;
                    }))
    {
        throw std::runtime_error("File name is not supported by Windows");
    }
    auto tBase = sName.substr(0, sName.find(L'.'));
    std::transform(tBase.begin(), tBase.end(), tBase.begin(), towupper);
    if (tBase == L"CON" || tBase == L"PRN" || tBase == L"AUX" || tBase == L"NUL" ||
        (tBase.size() == 4 && (tBase.starts_with(L"COM") || tBase.starts_with(L"LPT")) && tBase[3] >= L'1' &&
         tBase[3] <= L'9'))
    {
        throw std::runtime_error("Reserved Windows file name");
    }
}
HRESULT GlobalData(const void *pData, SIZE_T tBytes, STGMEDIUM *pOutput)
{
    HGLOBAL hMemory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, tBytes);
    if (!hMemory)
    {
        return E_OUTOFMEMORY;
    }
    void *pTarget = GlobalLock(hMemory);
    if (!pTarget)
    {
        GlobalFree(hMemory);
        return E_OUTOFMEMORY;
    }
    std::memcpy(pTarget, pData, tBytes);
    GlobalUnlock(hMemory);
    pOutput->tymed = TYMED_HGLOBAL;
    pOutput->hGlobal = hMemory;
    pOutput->pUnkForRelease = nullptr;
    return S_OK;
}
class CByteBudget final
{
public:
    explicit CByteBudget(std::size_t nMaximum) : m_nMaximum(nMaximum)
    {
    }
    bool Reserve(std::size_t nBytes) noexcept
    {
        auto tUsed = m_tUsed.load();
        do
        {
            if (nBytes > m_nMaximum || tUsed > m_nMaximum - nBytes)
            {
                return false;
            }
        } while (!m_tUsed.compare_exchange_weak(tUsed, tUsed + nBytes));
        return true;
    }
    void Release(std::size_t nBytes) noexcept
    {
        m_tUsed.fetch_sub(nBytes);
    }
    std::size_t Used() const noexcept
    {
        return m_tUsed.load();
    }

private:
    const std::size_t m_nMaximum;
    std::atomic_size_t m_tUsed{};
};
struct ManifestMemory
{
    std::shared_ptr<CByteBudget> m_pBudget;
    std::size_t m_nBytes{};
    explicit ManifestMemory(std::shared_ptr<CByteBudget> pValue) : m_pBudget(std::move(pValue))
    {
    }
    ~ManifestMemory()
    {
        m_pBudget->Release(m_nBytes);
    }
    bool Reserve(std::size_t nCount) noexcept
    {
        if (nCount > ShellFileDrag::kMaximumManifestBytes || m_nBytes > ShellFileDrag::kMaximumManifestBytes - nCount ||
            !m_pBudget->Reserve(nCount))
        {
            return false;
        }
        m_nBytes += nCount;
        return true;
    }
};
struct TEntry
{
    FileUri m_tUri;
    std::wstring m_sRelative;
    std::uint64_t size{};
    bool m_bDirectory{};
    std::size_t MemoryBytes() const noexcept
    {
        // 同时为最终描述块、容器容量增长和排队节点预留预算，不能只数文件数量。
        return sizeof(TEntry) * 2 + sizeof(FILEDESCRIPTORW) + 128 + m_tUri.path().capacity() +
               m_tUri.authority().capacity() + (m_sRelative.capacity() + 1) * sizeof(wchar_t);
    }
};
struct TReader
{
    std::shared_ptr<transfer::IFileEndpoint> m_pEndpoint;
    std::unique_ptr<transfer::IReadStream> m_pStream;
    std::uint64_t position{};
};
struct TExport
{
    ShellFileSelection selection;
    std::shared_ptr<std::atomic_bool> cancelled{std::make_shared<std::atomic_bool>(false)};
    std::vector<TEntry> m_arEntries;
    std::vector<std::weak_ptr<TReader>> m_arReaders;
    bool m_bListed{};
    HGLOBAL m_hDescriptors{};
    std::unique_ptr<ManifestMemory> m_pManifestMemory;
    ~TExport()
    {
        if (m_hDescriptors)
        {
            GlobalFree(m_hDescriptors);
        }
    }
};

void WaitWithComDispatch(HANDLE event) noexcept
{
    APTTYPE tApartment{};
    APTTYPEQUALIFIER tQualifier{};
    if (SUCCEEDED(CoGetApartmentType(&tApartment, &tQualifier)) &&
        (tApartment == APTTYPE_STA || tApartment == APTTYPE_MAINSTA))
    {
        // CoWait 的 COM 模态循环不保证分发普通窗口消息。UI STA 显式使用消息等待，
        // 同时保留退出请求，不能在后台仍访问连接池时提前退出主消息循环。
        bool bQuit{};
        WPARAM nExitCode{};
        while (WaitForSingleObject(event, 0) != WAIT_OBJECT_0)
        {
            const auto tResult =
                MsgWaitForMultipleObjectsEx(1, &event, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE | MWMO_ALERTABLE);
            if (tResult == WAIT_OBJECT_0)
            {
                break;
            }
            if (tResult == WAIT_FAILED)
            {
                WaitForSingleObject(event, INFINITE);
                break;
            }
            MSG tMessage{};
            while (PeekMessageW(&tMessage, nullptr, 0, 0, PM_REMOVE))
            {
                if (tMessage.message == WM_QUIT)
                {
                    bQuit = true;
                    nExitCode = tMessage.wParam;
                }
                else
                {
                    TranslateMessage(&tMessage);
                    DispatchMessageW(&tMessage);
                }
                if (WaitForSingleObject(event, 0) == WAIT_OBJECT_0)
                {
                    break;
                }
            }
        }
        if (bQuit)
        {
            PostQuitMessage(static_cast<int>(nExitCode));
        }
        return;
    }
    DWORD nIndex{};
    const auto tWaited =
        CoWaitForMultipleHandles(COWAIT_DISPATCH_CALLS | COWAIT_DISPATCH_WINDOW_MESSAGES, INFINITE, 1, &event, &nIndex);
    if (FAILED(tWaited))
    {
        WaitForSingleObject(event, INFINITE);
    }
}

class CRuntime final
{
public:
    CRuntime() = default;
    ~CRuntime()
    {
        Shutdown();
        if (m_hWorkerDone)
        {
            CloseHandle(m_hWorkerDone);
        }
    }
    void SetResolver(transfer::CancellableEndpointResolver tResolver)
    {
        std::scoped_lock tLock(mutex_);
        if (!m_bStopping)
        {
            m_tResolver = std::move(tResolver);
        }
    }
    std::shared_ptr<TExport> NewExport(ShellFileSelection tSelection, std::uint64_t &nId)
    {
        auto tData = std::make_shared<TExport>();
        tData->selection = std::move(tSelection);
        std::scoped_lock tLock(mutex_);
        if (m_bStopping)
        {
            throw std::runtime_error("Drag service stopped");
        }
        nId = ++nNextExportId;
        std::erase_if(m_arExports,
                      [](const auto &tPair)
                      {
                          return tPair.second.expired();
                      });
        m_arExports[nId] = tData;
        return tData;
    }
    std::shared_ptr<TExport> Find(std::uint64_t nId)
    {
        std::scoped_lock tLock(mutex_);
        const auto tIt = m_arExports.find(nId);
        return tIt == m_arExports.end() ? nullptr : tIt->second.lock();
    }
    // 执行队列的生命周期不依赖 HWND。等待完成前，调用者始终持有任务数据。
    template <typename Function> HRESULT Invoke(Function tFunction) noexcept
    {
        try
        {
            std::shared_ptr<TCompletion> pCompleted;
            {
                std::scoped_lock tLock(mutex_);
                if (m_bStopping)
                {
                    return E_ABORT;
                }
                if (!m_tWorker.joinable())
                {
                    if (!m_hWorkerDone)
                    {
                        m_hWorkerDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    }
                    if (!m_hWorkerDone)
                    {
                        return E_OUTOFMEMORY;
                    }
                    m_tWorker = std::thread(
                        [this]
                        {
                            Work();
                        });
                    m_bWorkerStarted = true;
                }
                if (m_arCompletions.empty())
                {
                    pCompleted = std::make_shared<TCompletion>();
                    if (!pCompleted->m_hEvent)
                    {
                        return E_OUTOFMEMORY;
                    }
                    ++m_tCompletionEvents;
                }
                else
                {
                    pCompleted = std::move(m_arCompletions.back());
                    m_arCompletions.pop_back();
                    ResetEvent(pCompleted->m_hEvent);
                }
                ++m_nWorkRequests;
                m_arTasks.push_back(
                    [tFunction = std::move(tFunction), pCompleted]
                    {
                        try
                        {
                            pCompleted->m_tResult = tFunction();
                        }
                        catch (const std::bad_alloc &)
                        {
                            pCompleted->m_tResult = E_OUTOFMEMORY;
                        }
                        catch (...)
                        {
                            pCompleted->m_tResult = STG_E_READFAULT;
                        }
                        SetEvent(pCompleted->m_hEvent);
                    });
            }
            changed_.notify_one();
            WaitWithComDispatch(pCompleted->m_hEvent);
            const auto tResult = pCompleted->m_tResult;
            {
                std::scoped_lock tLock(mutex_);
                if (!m_bStopping && m_arCompletions.size() < 8)
                {
                    m_arCompletions.push_back(std::move(pCompleted));
                }
            }
            return tResult;
        }
        catch (const std::bad_alloc &)
        {
            return E_OUTOFMEMORY;
        }
        catch (...)
        {
            return E_FAIL;
        }
    }
    // Explorer 可能轮流读取多个未结束的 IStream。工作线程串行执行，切换流时
    // 归还旧租约并保留偏移，避免多个半读流占满池后互相等待。
    void ActivateReader(const std::shared_ptr<TReader> &pReader)
    {
        if (auto tOld = m_pActiveReader.lock(); tOld && tOld != pReader)
        {
            tOld->m_pStream.reset();
            tOld->m_pEndpoint.reset();
        }
        m_pActiveReader = pReader;
    }
    std::shared_ptr<transfer::IFileEndpoint> Acquire(const FileUri &tUri, const std::shared_ptr<TExport> &pData)
    {
        if (pData->cancelled->load())
        {
            throw std::runtime_error("Drag cancelled");
        }
        transfer::CancellableEndpointResolver tResolver;
        {
            std::scoped_lock tLock(mutex_);
            tResolver = m_tResolver;
        }
        auto tEndpoint = tUri.is_local() ? std::make_shared<transfer::LocalEndpoint>()
                                         : (tResolver ? tResolver(tUri, pData->cancelled) : nullptr);
        if (!tEndpoint || !tEndpoint->available())
        {
            throw std::runtime_error("Endpoint unavailable");
        }
        return tEndpoint;
    }
    HRESULT Manifest(const std::shared_ptr<TExport> &pData)
    {
        if (pData->cancelled->load())
        {
            return E_ABORT;
        }
        if (pData->m_bListed)
        {
            return S_OK;
        }
        ActivateReader({});
        auto tMemory = std::make_unique<ManifestMemory>(m_pManifestBudget);
        if (!tMemory->Reserve(FIELD_OFFSET(FILEGROUPDESCRIPTORW, fgd)))
        {
            return E_OUTOFMEMORY;
        }
        std::deque<TEntry> arPending;
        for (const auto &tUri : pData->selection.sources)
        {
            auto tEndpoint = Acquire(tUri, pData);
            const auto tStat = tEndpoint->stat(tUri);
            if (tStat.kind != FileKind::Regular && tStat.kind != FileKind::Directory)
            {
                continue;
            }
            TEntry tEntry{tUri, Wide(tUri.filename()), tStat.size, tStat.kind == FileKind::Directory};
            if (!tMemory->Reserve(tEntry.MemoryBytes()))
            {
                return E_OUTOFMEMORY;
            }
            arPending.push_back(std::move(tEntry));
        }
        std::vector<TEntry> arEntries;
        while (!arPending.empty())
        {
            if (pData->cancelled->load())
            {
                return E_ABORT;
            }
            auto tItem = std::move(arPending.front());
            arPending.pop_front();
            ValidateComponent(tItem.m_sRelative.substr(tItem.m_sRelative.find_last_of(L'\\') + 1));
            if (tItem.m_sRelative.size() >= MAX_PATH)
            {
                return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
            }
            if (tItem.m_bDirectory)
            {
                auto tEndpoint = Acquire(tItem.m_tUri, pData);
                for (auto &tChild : tEndpoint->list(tItem.m_tUri))
                {
                    if (tChild.stat.kind != FileKind::Regular && tChild.stat.kind != FileKind::Directory)
                    {
                        continue;
                    }
                    if (tChild.name == "." || tChild.name == "..")
                    {
                        continue;
                    }
                    const auto tName = Wide(tChild.name);
                    ValidateComponent(tName);
                    TEntry tEntry{tItem.m_tUri.joined(tChild.name),
                                  tItem.m_sRelative + L"\\" + tName,
                                  tChild.stat.size,
                                  tChild.stat.kind == FileKind::Directory};
                    if (!tMemory->Reserve(tEntry.MemoryBytes()))
                    {
                        return E_OUTOFMEMORY;
                    }
                    arPending.push_back(std::move(tEntry));
                }
            }
            arEntries.push_back(std::move(tItem));
        }
        if (arEntries.empty())
        {
            return DV_E_FORMATETC;
        }
        // 直接构建最终 HGLOBAL；同一只读描述块通过 pUnkForRelease 共享给 Shell，
        // 不再同时保留 vector 描述副本和 GlobalData 的第二份拷贝。
        const auto tBytes = FIELD_OFFSET(FILEGROUPDESCRIPTORW, fgd) + arEntries.size() * sizeof(FILEDESCRIPTORW);
        const HGLOBAL hBlock = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, tBytes);
        if (!hBlock)
        {
            return E_OUTOFMEMORY;
        }
        auto *pGroup = static_cast<FILEGROUPDESCRIPTORW *>(GlobalLock(hBlock));
        if (!pGroup)
        {
            GlobalFree(hBlock);
            return E_OUTOFMEMORY;
        }
        pGroup->cItems = static_cast<UINT>(arEntries.size());
        for (std::size_t nI = 0; nI < arEntries.size(); ++nI)
        {
            auto &tItem = arEntries[nI];
            auto &tDescriptor = pGroup->fgd[nI];
            tDescriptor.dwFlags = static_cast<DWORD>(FD_ATTRIBUTES | FD_UNICODE | FD_PROGRESSUI);
            tDescriptor.dwFileAttributes = tItem.m_bDirectory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            if (!tItem.m_bDirectory)
            {
                tDescriptor.dwFlags |= FD_FILESIZE;
                tDescriptor.nFileSizeHigh = static_cast<DWORD>(tItem.size >> 32);
                tDescriptor.nFileSizeLow = static_cast<DWORD>(tItem.size);
            }
            std::copy(tItem.m_sRelative.begin(), tItem.m_sRelative.end(), tDescriptor.cFileName);
            std::wstring{}.swap(tItem.m_sRelative);
            if (tItem.m_bDirectory)
            {
                tItem.m_tUri = FileUri{};
            }
        }
        GlobalUnlock(hBlock);
        pData->m_hDescriptors = hBlock;
        pData->m_pManifestMemory = std::move(tMemory);
        pData->m_arEntries = std::move(arEntries);
        pData->m_bListed = true;
        return S_OK;
    }
    void Shutdown() noexcept
    {
        {
            std::scoped_lock tLock(mutex_);
            if (m_bStopping)
            {
                return;
            }
            m_bStopping = true;
            for (const auto &[id, weak] : m_arExports)
            {
                if (auto tData = weak.lock())
                {
                    tData->cancelled->store(true);
                }
            }
        }
        changed_.notify_all();
        if (m_tWorker.joinable())
        {
            // 等待期间仍调度 COM/UI 消息；工作线程先清理流及租约，最后才发完成事件。
            WaitWithComDispatch(m_hWorkerDone);
            m_tWorker.join();
        }
        std::scoped_lock tLock(mutex_);
        m_bWorkerStarted = false;
        m_tResolver = {};
        m_arCompletions.clear();
    }
    ShellFileDrag::Diagnostics Diagnostics() const noexcept
    {
        std::scoped_lock tLock(mutex_);
        return {m_bWorkerStarted,
                m_nWorkRequests,
                m_tCompletionEvents,
                m_pManifestBudget->Used(),
                m_pReadAheadBudget->Used()};
    }
    std::shared_ptr<CByteBudget> ReadAheadBudget() const
    {
        return m_pReadAheadBudget;
    }

private:
    void ReleaseReaders()
    {
        std::scoped_lock tLock(mutex_);
        for (const auto &[id, weak] : m_arExports)
        {
            if (auto tData = weak.lock())
            {
                for (auto &tReader : tData->m_arReaders)
                {
                    if (auto tCurrent = tReader.lock())
                    {
                        tCurrent->m_pStream.reset();
                        tCurrent->m_pEndpoint.reset();
                    }
                }
            }
        }
    }
    void Work()
    {
        const auto tCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;)
        {
            std::function<void()> tTask;
            {
                std::unique_lock tLock(mutex_);
                changed_.wait(tLock,
                              [this]
                              {
                                  return m_bStopping || !m_arTasks.empty();
                              });
                if (m_arTasks.empty() && m_bStopping)
                {
                    break;
                }
                tTask = std::move(m_arTasks.front());
                m_arTasks.pop_front();
            }
            tTask();
        }
        ReleaseReaders();
        if (SUCCEEDED(tCom))
        {
            CoUninitialize();
        }
        SetEvent(m_hWorkerDone);
    }
    struct TCompletion
    {
        HANDLE m_hEvent{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        HRESULT m_tResult{E_FAIL};
        ~TCompletion()
        {
            if (m_hEvent)
            {
                CloseHandle(m_hEvent);
            }
        }
    };
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::function<void()>> m_arTasks;
    std::unordered_map<std::uint64_t, std::weak_ptr<TExport>> m_arExports;
    transfer::CancellableEndpointResolver m_tResolver;
    std::weak_ptr<TReader> m_pActiveReader;
    const std::shared_ptr<CByteBudget> m_pManifestBudget{
        std::make_shared<CByteBudget>(ShellFileDrag::kMaximumTotalManifestBytes)};
    const std::shared_ptr<CByteBudget> m_pReadAheadBudget{
        std::make_shared<CByteBudget>(ShellFileDrag::kMaximumReadAheadBytes)};
    std::vector<std::shared_ptr<TCompletion>> m_arCompletions;
    std::uint64_t m_nWorkRequests{};
    std::uint64_t m_tCompletionEvents{};
    HANDLE m_hWorkerDone{};
    bool m_bStopping{};
    bool m_bWorkerStarted{};
    std::thread m_tWorker;
};

class CFileStream final : public IStream
{
public:
    CFileStream(std::shared_ptr<CRuntime> pRuntime, std::shared_ptr<TExport> pData, std::size_t nIndex)
        : runtime_(std::move(pRuntime)), data_(std::move(pData)), m_nIndex(nIndex),
          m_pReader(std::make_shared<TReader>()), m_pCacheBudget(runtime_->ReadAheadBudget()),
          size_(data_->m_arEntries[nIndex].size), m_sName(Wide(data_->m_arEntries[nIndex].m_tUri.filename()))
    {
        if (FAILED(CoCreateFreeThreadedMarshaler(this, &m_tMarshaler)))
        {
            throw std::runtime_error("Cannot marshal drag stream");
        }
        data_->m_arReaders.push_back(m_pReader); // 仅在 Runtime 工作线程构造。
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID tIid, void **pOutput) override
    {
        if (!pOutput)
        {
            return E_POINTER;
        }
        *pOutput = nullptr;
        if (tIid == IID_IUnknown || tIid == IID_ISequentialStream || tIid == IID_IStream)
        {
            *pOutput = static_cast<IStream *>(this);
            AddRef();
            return S_OK;
        }
        return tIid == IID_IMarshal && m_tMarshaler ? m_tMarshaler->QueryInterface(tIid, pOutput) : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++m_nRefs;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto tN = --m_nRefs;
        if (!tN)
        {
            delete this;
        }
        return tN;
    }
    HRESULT STDMETHODCALLTYPE Read(void *pBuffer, ULONG nBytes, ULONG *pRead) override
    {
        if (pRead)
        {
            *pRead = 0;
        }
        if (!pBuffer && nBytes)
        {
            return STG_E_INVALIDPOINTER;
        }
        try
        {
            std::scoped_lock tLock(m_tCursorMutex);
            if (data_->cancelled->load())
            {
                ReleaseCache();
                return E_ABORT;
            }
            ULONG nTotal{};
            while (nTotal < nBytes && position_ < size_)
            {
                if (data_->cancelled->load())
                {
                    ReleaseCache();
                    return E_ABORT;
                }
                if (m_nCachePosition < m_nCacheSize)
                {
                    const auto tCount =
                        static_cast<ULONG>(std::min<std::size_t>(nBytes - nTotal, m_nCacheSize - m_nCachePosition));
                    std::memcpy(
                        static_cast<std::byte *>(pBuffer) + nTotal, m_arCache.data() + m_nCachePosition, tCount);
                    m_nCachePosition += tCount;
                    position_ += tCount;
                    nTotal += tCount;
                    if (pRead)
                    {
                        *pRead = nTotal;
                    }
                    continue;
                }
                const auto tWanted = static_cast<ULONG>(std::min<std::uint64_t>(nBytes - nTotal, size_ - position_));
                // 大块直接写入 Shell 缓冲；小块在有界预读缓存中消费，命中时不投递任务。
                if (tWanted >= nKReadAheadBytes || !EnsureCache())
                {
                    ULONG nGot{};
                    const auto tHr = ReadRemote(static_cast<std::byte *>(pBuffer) + nTotal, tWanted, &nGot);
                    position_ += nGot;
                    nTotal += nGot;
                    if (pRead)
                    {
                        *pRead = nTotal;
                    }
                    if (FAILED(tHr))
                    {
                        return tHr;
                    }
                    if (!nGot)
                    {
                        return STG_E_READFAULT;
                    }
                }
                else
                {
                    ULONG nGot{};
                    const auto tHr =
                        ReadRemote(m_arCache.data(),
                                   static_cast<ULONG>(std::min<std::uint64_t>(nKReadAheadBytes, size_ - position_)),
                                   &nGot);
                    m_nCachePosition = 0;
                    m_nCacheSize = nGot;
                    if (FAILED(tHr))
                    {
                        ReleaseCache();
                        return tHr;
                    }
                    if (!nGot)
                    {
                        return STG_E_READFAULT;
                    }
                }
            }
            if (position_ >= size_)
            {
                ReleaseCache();
            }
            return nTotal == nBytes ? S_OK : S_FALSE;
        }
        catch (...)
        {
            return E_FAIL;
        }
    }
    HRESULT ReadRemote(void *pBuffer, ULONG nBytes, ULONG *pRead)
    {
        return runtime_->Invoke(
            [this, pBuffer, nBytes, pRead]
            {
                if (data_->cancelled->load())
                {
                    return E_ABORT;
                }
                runtime_->ActivateReader(m_pReader);
                const auto &tEntry = data_->m_arEntries[m_nIndex];
                ULONG nTotal{};
                try
                {
                    while (nTotal < nBytes && m_pReader->position < tEntry.size)
                    {
                        if (data_->cancelled->load())
                        {
                            return E_ABORT;
                        }
                        if (!m_pReader->m_pStream)
                        {
                            m_pReader->m_pEndpoint = runtime_->Acquire(tEntry.m_tUri, data_);
                            m_pReader->m_pStream =
                                m_pReader->m_pEndpoint->open_read(tEntry.m_tUri, m_pReader->position);
                        }
                        const auto tCount = static_cast<std::size_t>(std::min<std::uint64_t>(
                            {nBytes - nTotal, tEntry.size - m_pReader->position, 1024U * 1024U}));
                        const auto tGot =
                            m_pReader->m_pStream->read({static_cast<std::byte *>(pBuffer) + nTotal, tCount});
                        if (!tGot || tGot > tCount)
                        {
                            throw std::runtime_error("File truncated during drag");
                        }
                        nTotal += static_cast<ULONG>(tGot);
                        m_pReader->position += tGot;
                        if (pRead)
                        {
                            *pRead = nTotal;
                        }
                    }
                    if (m_pReader->position >= tEntry.size)
                    {
                        m_pReader->m_pStream.reset();
                        m_pReader->m_pEndpoint.reset();
                    }
                    return nTotal == nBytes ? S_OK : S_FALSE;
                }
                catch (...)
                {
                    m_pReader->m_pStream.reset();
                    m_pReader->m_pEndpoint.reset();
                    return STG_E_READFAULT;
                }
            });
    }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER tOffset, DWORD nOrigin, ULARGE_INTEGER *pResult) override
    {
        std::scoped_lock tLock(m_tCursorMutex);
        if (data_->cancelled->load())
        {
            return E_ABORT;
        }
        std::uint64_t nBase{};
        if (nOrigin == STREAM_SEEK_CUR)
        {
            nBase = position_;
        }
        else if (nOrigin == STREAM_SEEK_END)
        {
            nBase = size_;
        }
        else if (nOrigin != STREAM_SEEK_SET)
        {
            return STG_E_INVALIDFUNCTION;
        }
        if (tOffset.QuadPart < 0 && static_cast<ULONGLONG>(-(tOffset.QuadPart + 1)) + 1 > nBase)
        {
            return STG_E_INVALIDFUNCTION;
        }
        if (tOffset.QuadPart >= 0 && nBase > UINT64_MAX - tOffset.QuadPart)
        {
            return STG_E_INVALIDFUNCTION;
        }
        const auto tNext = tOffset.QuadPart < 0 ? nBase - (static_cast<ULONGLONG>(-(tOffset.QuadPart + 1)) + 1)
                                                : nBase + tOffset.QuadPart;
        const auto tHr = runtime_->Invoke(
            [this, tNext]
            {
                if (data_->cancelled->load())
                {
                    return E_ABORT;
                }
                m_pReader->position = tNext;
                m_pReader->m_pStream.reset();
                m_pReader->m_pEndpoint.reset();
                return S_OK;
            });
        if (FAILED(tHr))
        {
            return tHr;
        }
        position_ = tNext;
        ReleaseCache();
        if (pResult)
        {
            pResult->QuadPart = tNext;
        }
        return tHr;
    }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG *pStat, DWORD nFlags) override
    {
        if (!pStat)
        {
            return E_POINTER;
        }
        *pStat = {};
        try
        {
            if (data_->cancelled->load())
            {
                return E_ABORT;
            }
            pStat->type = STGTY_STREAM;
            pStat->cbSize.QuadPart = size_;
            pStat->grfMode = STGM_READ;
            if (!(nFlags & STATFLAG_NONAME))
            {
                const auto &tName = m_sName;
                pStat->pwcsName = static_cast<wchar_t *>(CoTaskMemAlloc((tName.size() + 1) * sizeof(wchar_t)));
                if (!pStat->pwcsName)
                {
                    return E_OUTOFMEMORY;
                }
                std::memcpy(pStat->pwcsName, tName.c_str(), (tName.size() + 1) * sizeof(wchar_t));
            }
            return S_OK;
        }
        catch (...)
        {
            return E_OUTOFMEMORY;
        }
    }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream *pTarget,
                                     ULARGE_INTEGER tCount,
                                     ULARGE_INTEGER *pRead,
                                     ULARGE_INTEGER *pWritten) override
    {
        try
        {
            if (!pTarget)
            {
                return STG_E_INVALIDPOINTER;
            }
            if (pRead)
            {
                pRead->QuadPart = 0;
            }
            if (pWritten)
            {
                pWritten->QuadPart = 0;
            }
            std::vector<std::byte> arBuffer(64 * 1024);
            ULONGLONG tTotal{};
            while (tTotal < tCount.QuadPart)
            {
                ULONG got{}, put{};
                const HRESULT tHr =
                    Read(arBuffer.data(),
                         static_cast<ULONG>(std::min<ULONGLONG>(arBuffer.size(), tCount.QuadPart - tTotal)),
                         &got);
                if (pRead)
                {
                    pRead->QuadPart += got;
                }
                if (FAILED(tHr))
                {
                    return tHr;
                }
                const HRESULT tSaved = pTarget->Write(arBuffer.data(), got, &put);
                if (pWritten)
                {
                    pWritten->QuadPart += put;
                }
                if (FAILED(tSaved))
                {
                    return tSaved;
                }
                if (put != got)
                {
                    return STG_E_MEDIUMFULL;
                }
                tTotal += got;
                if (tHr == S_FALSE || !got)
                {
                    return S_FALSE;
                }
            }
            return S_OK;
        }
        catch (const std::bad_alloc &)
        {
            return E_OUTOFMEMORY;
        }
        catch (...)
        {
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE Write(const void *, ULONG, ULONG *) override
    {
        return STG_E_ACCESSDENIED;
    }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override
    {
        return STG_E_ACCESSDENIED;
    }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Revert() override
    {
        return STG_E_INVALIDFUNCTION;
    }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override
    {
        return STG_E_INVALIDFUNCTION;
    }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override
    {
        return STG_E_INVALIDFUNCTION;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream **) override
    {
        return E_NOTIMPL;
    }

private:
    ~CFileStream()
    {
        ReleaseCache();
        const auto tReader = m_pReader;
        runtime_->Invoke(
            [tReader]
            {
                tReader->m_pStream.reset();
                tReader->m_pEndpoint.reset();
                return S_OK;
            });
    }
    std::atomic<ULONG> m_nRefs{1};
    ComPtr<IUnknown> m_tMarshaler;
    std::shared_ptr<CRuntime> runtime_;
    std::shared_ptr<TExport> data_;
    std::size_t m_nIndex;
    std::shared_ptr<TReader> m_pReader;
    static constexpr std::size_t nKReadAheadBytes = 256U * 1024U;
    std::shared_ptr<CByteBudget> m_pCacheBudget;
    const std::uint64_t size_;
    const std::wstring m_sName;
    std::mutex m_tCursorMutex;
    std::uint64_t position_{};
    std::vector<std::byte> m_arCache;
    std::size_t m_nCachePosition{};
    std::size_t m_nCacheSize{};
    bool EnsureCache() noexcept
    {
        if (!m_arCache.empty())
        {
            return true;
        }
        if (!m_pCacheBudget->Reserve(nKReadAheadBytes))
        {
            return false;
        }
        try
        {
            m_arCache.resize(nKReadAheadBytes);
            return true;
        }
        catch (...)
        {
            m_pCacheBudget->Release(nKReadAheadBytes);
            return false;
        }
    }
    void ReleaseCache() noexcept
    {
        if (!m_arCache.empty())
        {
            std::vector<std::byte>{}.swap(m_arCache);
            m_pCacheBudget->Release(nKReadAheadBytes);
        }
        m_nCachePosition = m_nCacheSize = 0;
    }
};

class CFileDataObject final : public IDataObject, public IDataObjectAsyncCapability
{
public:
    std::shared_ptr<std::atomic_bool> Cancellation() const
    {
        return data_->cancelled;
    }
    CFileDataObject(std::shared_ptr<CRuntime> pRuntime, std::shared_ptr<TExport> pData, std::uint64_t nId)
        : runtime_(std::move(pRuntime)), data_(std::move(pData)), id_(nId)
    {
        if (FAILED(CoCreateFreeThreadedMarshaler(static_cast<IDataObject *>(this), &m_tMarshaler)))
        {
            throw std::runtime_error("Cannot marshal drag data");
        }
        m_bLocal = std::all_of(data_->selection.sources.begin(),
                               data_->selection.sources.end(),
                               [](const auto &tUri)
                               {
                                   return tUri.is_local();
                               });
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID tIid, void **pOutput) override
    {
        if (!pOutput)
        {
            return E_POINTER;
        }
        *pOutput = nullptr;
        if (tIid == IID_IUnknown || tIid == IID_IDataObject)
        {
            *pOutput = static_cast<IDataObject *>(this);
        }
        else if (tIid == __uuidof(IDataObjectAsyncCapability))
        {
            *pOutput = static_cast<IDataObjectAsyncCapability *>(this);
        }
        else
        {
            return tIid == IID_IMarshal && m_tMarshaler ? m_tMarshaler->QueryInterface(tIid, pOutput) : E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++m_nRefs;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto tN = --m_nRefs;
        if (!tN)
        {
            delete this;
        }
        return tN;
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *pFormat) override
    {
        if (!pFormat)
        {
            return E_POINTER;
        }
        if (pFormat->dwAspect != DVASPECT_CONTENT)
        {
            return DV_E_DVASPECT;
        }
        if (pFormat->ptd)
        {
            return DV_E_DVTARGETDEVICE;
        }
        if (pFormat->cfFormat == ContentsFormat() && !m_bLocal)
        {
            return (pFormat->tymed & TYMED_ISTREAM) ? (pFormat->lindex >= 0 ? S_OK : DV_E_LINDEX) : DV_E_TYMED;
        }
        const bool bKnown = pFormat->cfFormat == SelectionFormat() || pFormat->cfFormat == PreferredFormat() ||
                            (m_bLocal ? pFormat->cfFormat == CF_HDROP : pFormat->cfFormat == DescriptorFormat());
        if (bKnown)
        {
            return pFormat->lindex != -1 ? DV_E_LINDEX : ((pFormat->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED);
        }
        std::scoped_lock tLock(m_tExtraMutex);
        return m_arExtra.contains(pFormat->cfFormat) && (pFormat->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC *pFormat, STGMEDIUM *pOutput) override
    {
        if (!pOutput)
        {
            return E_POINTER;
        }
        *pOutput = {};
        const HRESULT tChecked = QueryGetData(pFormat);
        if (FAILED(tChecked))
        {
            return tChecked;
        }
        try
        {
            if (data_->cancelled->load())
            {
                return E_ABORT;
            }
            if (pFormat->cfFormat == SelectionFormat())
            {
                const TSelectionToken tToken{GetCurrentProcessId(), id_};
                return GlobalData(&tToken, sizeof(tToken), pOutput);
            }
            if (pFormat->cfFormat == PreferredFormat())
            {
                const DWORD nEffect = DROPEFFECT_COPY;
                return GlobalData(&nEffect, sizeof(nEffect), pOutput);
            }
            if (pFormat->cfFormat == CF_HDROP && m_bLocal)
            {
                std::wstring sPaths;
                for (const auto &tUri : data_->selection.sources)
                {
                    auto tPath = Wide(tUri.path());
                    std::replace(tPath.begin(), tPath.end(), L'/', L'\\');
                    sPaths += tPath;
                    sPaths += L'\0';
                }
                sPaths += L'\0';
                std::vector<std::byte> arBuffer(sizeof(DROPFILES) + sPaths.size() * sizeof(wchar_t));
                auto *pDrop = reinterpret_cast<DROPFILES *>(arBuffer.data());
                pDrop->pFiles = sizeof(DROPFILES);
                pDrop->fWide = TRUE;
                std::memcpy(arBuffer.data() + sizeof(DROPFILES), sPaths.data(), sPaths.size() * sizeof(wchar_t));
                return GlobalData(arBuffer.data(), arBuffer.size(), pOutput);
            }
            if (pFormat->cfFormat == DescriptorFormat() || pFormat->cfFormat == ContentsFormat())
            {
                return runtime_->Invoke(
                    [this, tFormat = *pFormat, pOutput]
                    {
                        const HRESULT tListed = runtime_->Manifest(data_);
                        if (FAILED(tListed))
                        {
                            return tListed;
                        }
                        if (tFormat.cfFormat == ContentsFormat())
                        {
                            if (static_cast<std::size_t>(tFormat.lindex) >= data_->m_arEntries.size())
                            {
                                return DV_E_LINDEX;
                            }
                            if (data_->m_arEntries[tFormat.lindex].m_bDirectory)
                            {
                                return DV_E_LINDEX;
                            }
                            pOutput->pstm = new CFileStream(runtime_, data_, tFormat.lindex);
                            pOutput->tymed = TYMED_ISTREAM;
                            return S_OK;
                        }
                        pOutput->tymed = TYMED_HGLOBAL;
                        pOutput->hGlobal = data_->m_hDescriptors;
                        pOutput->pUnkForRelease = static_cast<IDataObject *>(this);
                        AddRef();
                        return S_OK;
                    });
            }
            std::scoped_lock tLock(m_tExtraMutex);
            const auto &tBytes = m_arExtra.at(pFormat->cfFormat);
            return GlobalData(tBytes.data(), tBytes.size(), pOutput);
        }
        catch (const std::bad_alloc &)
        {
            return E_OUTOFMEMORY;
        }
        catch (...)
        {
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override
    {
        return DATA_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *pOut) override
    {
        if (pOut)
        {
            pOut->ptd = nullptr;
        }
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC *pFormat, STGMEDIUM *pMedium, BOOL bRelease) override
    {
        if (!pFormat || !pMedium)
        {
            return E_POINTER;
        }
        if (pMedium->tymed != TYMED_HGLOBAL || !pMedium->hGlobal)
        {
            return DV_E_TYMED;
        }
        const SIZE_T tSize = GlobalSize(pMedium->hGlobal);
        if (!tSize || tSize > 1024 * 1024)
        {
            return E_INVALIDARG;
        }
        try
        {
            std::vector<std::byte> arCopy(tSize);
            const void *pSource = GlobalLock(pMedium->hGlobal);
            if (!pSource)
            {
                return E_OUTOFMEMORY;
            }
            std::memcpy(arCopy.data(), pSource, tSize);
            GlobalUnlock(pMedium->hGlobal);
            {
                std::scoped_lock tLock(m_tExtraMutex);
                m_arExtra[pFormat->cfFormat] = std::move(arCopy);
            }
            if (bRelease)
            {
                ReleaseStgMedium(pMedium);
            }
            return S_OK;
        }
        catch (...)
        {
            return E_OUTOFMEMORY;
        }
    }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD nDirection, IEnumFORMATETC **pOutput) override
    {
        if (nDirection != DATADIR_GET)
        {
            return E_NOTIMPL;
        }
        FORMATETC tFormats[] = {
            {static_cast<CLIPFORMAT>(SelectionFormat()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
            {static_cast<CLIPFORMAT>(PreferredFormat()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
            {static_cast<CLIPFORMAT>(m_bLocal ? CF_HDROP : DescriptorFormat()),
             nullptr,
             DVASPECT_CONTENT,
             -1,
             TYMED_HGLOBAL},
            {static_cast<CLIPFORMAT>(ContentsFormat()), nullptr, DVASPECT_CONTENT, 0, TYMED_ISTREAM}};
        return SHCreateStdEnumFmtEtc(m_bLocal ? 3 : 4, tFormats, pOutput);
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override
    {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override
    {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override
    {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE SetAsyncMode(BOOL bValue) override
    {
        m_bAsync.store(bValue);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAsyncMode(BOOL *pValue) override
    {
        if (!pValue)
        {
            return E_POINTER;
        }
        *pValue = m_bAsync.load();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx *) override
    {
        m_tActive.store(true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE InOperation(BOOL *pValue) override
    {
        if (!pValue)
        {
            return E_POINTER;
        }
        *pValue = m_tActive.load();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EndOperation(HRESULT tResult, IBindCtx *, DWORD) override
    {
        m_tActive.store(false);
        if (FAILED(tResult))
        {
            data_->cancelled->store(true);
            runtime_->Invoke(
                [tData = data_]
                {
                    for (auto &tReader : tData->m_arReaders)
                    {
                        if (auto tCurrent = tReader.lock())
                        {
                            tCurrent->m_pStream.reset();
                            tCurrent->m_pEndpoint.reset();
                        }
                    }
                    return S_OK;
                });
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> m_nRefs{1};
    std::atomic<BOOL> m_bAsync{TRUE}, m_tActive{FALSE};
    ComPtr<IUnknown> m_tMarshaler;
    std::shared_ptr<CRuntime> runtime_;
    std::shared_ptr<TExport> data_;
    std::uint64_t id_;
    bool m_bLocal{};
    std::mutex m_tExtraMutex;
    std::unordered_map<CLIPFORMAT, std::vector<std::byte>> m_arExtra;
};

class CDropSource final : public IDropSource
{
public:
    explicit CDropSource(std::shared_ptr<std::atomic_bool> pCancelled) : cancelled_(std::move(pCancelled))
    {
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID tIid, void **pOut) override
    {
        if (!pOut)
        {
            return E_POINTER;
        }
        *pOut = nullptr;
        if (tIid != IID_IUnknown && tIid != IID_IDropSource)
        {
            return E_NOINTERFACE;
        }
        *pOut = static_cast<IDropSource *>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++m_nRefs;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto tN = --m_nRefs;
        if (!tN)
        {
            delete this;
        }
        return tN;
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL bEscape, DWORD nKeys) override
    {
        return (bEscape || cancelled_->load()) ? DRAGDROP_S_CANCEL : ((nKeys & MK_LBUTTON) ? S_OK : DRAGDROP_S_DROP);
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override
    {
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

private:
    std::atomic<ULONG> m_nRefs{1};
    std::shared_ptr<std::atomic_bool> cancelled_;
};

class CDropTarget final : public IDropTarget
{
public:
    CDropTarget(std::shared_ptr<CRuntime> pRuntime, ShellFileDrag::DropCallback tCallback, std::function<void()> tLeave)
        : runtime_(std::move(pRuntime)), m_tCallback(std::move(tCallback)), m_tLeave(std::move(tLeave))
    {
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID tIid, void **pOut) override
    {
        if (!pOut)
        {
            return E_POINTER;
        }
        *pOut = nullptr;
        if (tIid != IID_IUnknown && tIid != IID_IDropTarget)
        {
            return E_NOINTERFACE;
        }
        *pOut = static_cast<IDropTarget *>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++m_nRefs;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto tN = --m_nRefs;
        if (!tN)
        {
            delete this;
        }
        return tN;
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject *pObject, DWORD, POINTL tPoint, DWORD *pEffect) override
    {
        if (!pObject || !pEffect)
        {
            return E_POINTER;
        }
        selection_ = {};
        try
        {
            FORMATETC tFormat{static_cast<CLIPFORMAT>(SelectionFormat()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            {
                TStorageMedium tMedium;
                if (SUCCEEDED(pObject->GetData(&tFormat, &tMedium.m_tValue)))
                {
                    if (tMedium.m_tValue.tymed == TYMED_HGLOBAL &&
                        GlobalSize(tMedium.m_tValue.hGlobal) >= sizeof(TSelectionToken))
                    {
                        TLockedGlobal tLocked(tMedium.m_tValue.hGlobal);
                        if (const auto *pToken = static_cast<const TSelectionToken *>(tLocked.data))
                        {
                            if (pToken->m_nProcess == GetCurrentProcessId())
                            {
                                if (auto tData = runtime_->Find(pToken->id))
                                {
                                    selection_ = tData->selection;
                                }
                            }
                        }
                    }
                }
            }
            if (selection_.sources.empty())
            {
                tFormat.cfFormat = CF_HDROP;
                TStorageMedium tMedium;
                if (SUCCEEDED(pObject->GetData(&tFormat, &tMedium.m_tValue)))
                {
                    if (tMedium.m_tValue.tymed == TYMED_HGLOBAL)
                    {
                        const auto tDrop = static_cast<HDROP>(tMedium.m_tValue.hGlobal);
                        const UINT nCount = DragQueryFileW(tDrop, 0xffffffff, nullptr, 0);
                        for (UINT nI = 0; nI < nCount; ++nI)
                        {
                            const UINT length = DragQueryFileW(tDrop, nI, nullptr, 0);
                            std::wstring sName(length + 1, L'\0');
                            DragQueryFileW(tDrop, nI, sName.data(), length + 1);
                            sName.resize(length);
                            auto tUri = FileUri::local(Utf8(sName));
                            selection_.sources.push_back(tUri);
                            const DWORD nAttributes = GetFileAttributesW(sName.c_str());
                            if (nAttributes != INVALID_FILE_ATTRIBUTES && (nAttributes & FILE_ATTRIBUTE_DIRECTORY))
                            {
                                selection_.directories.push_back(tUri);
                            }
                        }
                    }
                }
            }
            return Update(tPoint, pEffect, false);
        }
        catch (...)
        {
            *pEffect = DROPEFFECT_NONE;
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL tPoint, DWORD *pEffect) override
    {
        return Update(tPoint, pEffect, false);
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override
    {
        selection_ = {};
        try
        {
            m_tLeave();
            return S_OK;
        }
        catch (...)
        {
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject *, DWORD, POINTL tPoint, DWORD *pEffect) override
    {
        const auto tResult = Update(tPoint, pEffect, true);
        DragLeave();
        return tResult;
    }

private:
    HRESULT Update(POINTL tPoint, DWORD *pEffect, bool bDrop) noexcept
    {
        if (!pEffect)
        {
            return E_POINTER;
        }
        const bool bAllowed = (*pEffect & DROPEFFECT_COPY) != 0;
        *pEffect = DROPEFFECT_NONE;
        try
        {
            if (bAllowed && !selection_.sources.empty() && m_tCallback(selection_, {tPoint.x, tPoint.y}, bDrop))
            {
                *pEffect = DROPEFFECT_COPY;
            }
            return S_OK;
        }
        catch (...)
        {
            return E_FAIL;
        }
    }
    std::atomic<ULONG> m_nRefs{1};
    std::shared_ptr<CRuntime> runtime_;
    ShellFileDrag::DropCallback m_tCallback;
    std::function<void()> m_tLeave;
    ShellFileSelection selection_;
};
constexpr UINT_PTR tKDropTargetSubclass = 0x534c4444;
LRESULT CALLBACK
TargetSubclass(HWND hWindow, UINT nMessage, WPARAM nWparam, LPARAM nLparam, UINT_PTR, DWORD_PTR tContext)
{
    if (nMessage == WM_NCDESTROY)
    {
        reinterpret_cast<ShellFileDrag *>(tContext)->UnregisterTarget(hWindow);
    }
    return DefSubclassProc(hWindow, nMessage, nWparam, nLparam);
}
} // namespace

struct ShellFileDrag::Impl
{
    HRESULT m_tOle{OleInitialize(nullptr)};
    std::shared_ptr<CRuntime> runtime{std::make_shared<CRuntime>()};
    std::vector<HWND> m_hTargets;
};
ShellFileDrag::ShellFileDrag() : m_pImpl(std::make_unique<Impl>())
{
}
ShellFileDrag::~ShellFileDrag()
{
    Shutdown();
    if (SUCCEEDED(m_pImpl->m_tOle))
    {
        OleUninitialize();
    }
}
void ShellFileDrag::SetResolver(transfer::CancellableEndpointResolver tResolver)
{
    m_pImpl->runtime->SetResolver(std::move(tResolver));
}
HRESULT ShellFileDrag::CreateDataObject(ShellFileSelection tSelection, IDataObject **pOutput)
{
    if (!pOutput)
    {
        return E_POINTER;
    }
    *pOutput = nullptr;
    if (FAILED(m_pImpl->m_tOle))
    {
        return m_pImpl->m_tOle;
    }
    if (tSelection.sources.empty())
    {
        return E_INVALIDARG;
    }
    try
    {
        std::uint64_t nId{};
        auto tData = m_pImpl->runtime->NewExport(std::move(tSelection), nId);
        *pOutput = new CFileDataObject(m_pImpl->runtime, std::move(tData), nId);
        return S_OK;
    }
    catch (...)
    {
        return E_FAIL;
    }
}
HRESULT ShellFileDrag::Run(ShellFileSelection tSelection)
{
    ComPtr<IDataObject> tObject;
    const auto tCreated = CreateDataObject(std::move(tSelection), &tObject);
    if (FAILED(tCreated))
    {
        return tCreated;
    }
    ComPtr<IDropSource> tSource;
    tSource.Attach(new (std::nothrow) CDropSource(static_cast<CFileDataObject *>(tObject.Get())->Cancellation()));
    if (!tSource)
    {
        return E_OUTOFMEMORY;
    }
    DWORD nEffect{};
    const auto tResult = DoDragDrop(tObject.Get(), tSource.Get(), DROPEFFECT_COPY, &nEffect);
    if (tResult != DRAGDROP_S_DROP || nEffect == DROPEFFECT_NONE)
    {
        ComPtr<IDataObjectAsyncCapability> tAsync;
        if (SUCCEEDED(tObject.As(&tAsync)))
        {
            tAsync->EndOperation(E_ABORT, nullptr, 0);
        }
    }
    return tResult;
}
HRESULT
ShellFileDrag::RegisterTarget(HWND hWindow, DropCallback tCallback, std::function<void()> tLeave)
{
    if (FAILED(m_pImpl->m_tOle))
    {
        return m_pImpl->m_tOle;
    }
    ComPtr<IDropTarget> tTarget;
    const auto tCreated = CreateDropTarget(std::move(tCallback), std::move(tLeave), &tTarget);
    if (FAILED(tCreated))
    {
        return tCreated;
    }
    const auto tResult = RegisterDragDrop(hWindow, tTarget.Get());
    if (SUCCEEDED(tResult))
    {
        try
        {
            m_pImpl->m_hTargets.push_back(hWindow);
        }
        catch (...)
        {
            RevokeDragDrop(hWindow);
            return E_OUTOFMEMORY;
        }
        if (!SetWindowSubclass(hWindow, TargetSubclass, tKDropTargetSubclass, reinterpret_cast<DWORD_PTR>(this)))
        {
            UnregisterTarget(hWindow);
            return E_FAIL;
        }
    }
    return tResult;
}
HRESULT ShellFileDrag::CreateDropTarget(DropCallback tCallback, std::function<void()> tLeave, IDropTarget **pOutput)
{
    if (!pOutput)
    {
        return E_POINTER;
    }
    *pOutput = nullptr;
    if (!tCallback || !tLeave)
    {
        return E_INVALIDARG;
    }
    try
    {
        *pOutput = new CDropTarget(m_pImpl->runtime, std::move(tCallback), std::move(tLeave));
        return S_OK;
    }
    catch (...)
    {
        return E_OUTOFMEMORY;
    }
}
void ShellFileDrag::Shutdown() noexcept
{
    for (const auto tWindow : m_pImpl->m_hTargets)
    {
        if (IsWindow(tWindow))
        {
            RemoveWindowSubclass(tWindow, TargetSubclass, tKDropTargetSubclass);
            RevokeDragDrop(tWindow);
        }
    }
    m_pImpl->m_hTargets.clear();
    const auto tRuntime = m_pImpl->runtime;
    tRuntime->Shutdown();
}
ShellFileDrag::Diagnostics ShellFileDrag::diagnostics() const noexcept
{
    return m_pImpl->runtime->Diagnostics();
}
void ShellFileDrag::UnregisterTarget(HWND hWindow) noexcept
{
    if (std::erase(m_pImpl->m_hTargets, hWindow) != 0)
    {
        RemoveWindowSubclass(hWindow, TargetSubclass, tKDropTargetSubclass);
        RevokeDragDrop(hWindow);
    }
}
} // namespace SLink::ui::detail
