// IFileEndpoint 的 Reactor 封送门面实现。同步工作线程调用会转换为 Reactor 任务，
// 返回的读写流也保持相同线程亲和性和关闭语义。
#include "ssh/reactor_endpoint.hpp"

#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

namespace SLink::ssh
{
namespace
{

template <typename Value> class CSyncState final
{
public:
    template <typename Candidate> void Complete(Candidate &&tValue)
    {
        std::scoped_lock tLock(mutex_);
        if (m_bReady)
        {
            return;
        }
        m_tValue.emplace(std::forward<Candidate>(tValue));
        m_bReady = true;
        changed_.notify_all();
    }

    void fail(std::exception_ptr tError) noexcept
    {
        try
        {
            std::scoped_lock tLock(mutex_);
            if (m_bReady)
            {
                return;
            }
            m_tError = std::move(tError);
            m_bReady = true;
            changed_.notify_all();
        }
        catch (...)
        {
            // std::mutex failures are unrecoverable in practice. Keeping this
            // path noexcept is essential because fail() is also used by a
            // task-lifetime destructor.
        }
    }

    Value wait()
    {
        std::unique_lock tLock(mutex_);
        changed_.wait(tLock,
                      [this]
                      {
                          return m_bReady;
                      });
        if (m_tError)
        {
            std::rethrow_exception(m_tError);
        }
        return std::move(*m_tValue);
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<Value> m_tValue;
    std::exception_ptr m_tError;
    bool m_bReady{};
};

template <> class CSyncState<void> final
{
public:
    void Complete()
    {
        std::scoped_lock tLock(mutex_);
        if (m_bReady)
        {
            return;
        }
        m_bReady = true;
        changed_.notify_all();
    }

    void fail(std::exception_ptr tError) noexcept
    {
        try
        {
            std::scoped_lock tLock(mutex_);
            if (m_bReady)
            {
                return;
            }
            m_tError = std::move(tError);
            m_bReady = true;
            changed_.notify_all();
        }
        catch (...)
        {
        }
    }

    void wait()
    {
        std::unique_lock tLock(mutex_);
        changed_.wait(tLock,
                      [this]
                      {
                          return m_bReady;
                      });
        if (m_tError)
        {
            std::rethrow_exception(m_tError);
        }
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::exception_ptr m_tError;
    bool m_bReady{};
};

template <typename Value> class CTaskLifetime final
{
public:
    explicit CTaskLifetime(std::shared_ptr<CSyncState<Value>> pState)
        : state_(std::move(pState)), m_tCancellation(std::make_exception_ptr(ReactorEndpointError(
                                         {ErrorCode::cancelled, L"Network reactor cancelled the endpoint operation."})))
    {
    }

    ~CTaskLifetime()
    {
        state_->fail(m_tCancellation);
    }

private:
    std::shared_ptr<CSyncState<Value>> state_;
    std::exception_ptr m_tCancellation;
};

template <typename Function> using InvokeResult = std::invoke_result_t<Function &>;

template <typename Function>
InvokeResult<Function> InvokeSync(NetworkReactor &tReactor, const ReactorEndpointBinder *pBinder, Function tFunction)
{
    using Value = InvokeResult<Function>;
    static_assert(!std::is_reference_v<Value>);

    if (tReactor.is_reactor_thread())
    {
        if constexpr (std::is_void_v<Value>)
        {
            tFunction();
            return;
        }
        else
        {
            return tFunction();
        }
    }

    auto tState = std::make_shared<CSyncState<Value>>();
    auto tLifetime = std::make_shared<CTaskLifetime<Value>>(tState);
    ReactorTask tTask =
        [tState, tLifetime, pBinder, tFunction = std::move(tFunction)](const CancellationToken &tCancellation) mutable
    {
        try
        {
            if (pBinder && *pBinder)
            {
                auto tStatus = (*pBinder)(tCancellation);
                if (!tStatus)
                {
                    throw ReactorEndpointError(std::move(tStatus));
                }
            }
            if constexpr (std::is_void_v<Value>)
            {
                tFunction();
                tState->Complete();
            }
            else
            {
                tState->Complete(tFunction());
            }
        }
        catch (...)
        {
            tState->fail(std::current_exception());
        }
        return Status::ok();
    };

    try
    {
        const auto tHandle = tReactor.submit(std::move(tTask));
        (void)tHandle;
        tLifetime.reset();
    }
    catch (...)
    {
        tLifetime.reset();
        throw;
    }

    if constexpr (std::is_void_v<Value>)
    {
        tState->wait();
    }
    else
    {
        return tState->wait();
    }
}

template <typename Slot> void ReleaseSlot(NetworkReactor &tReactor, Slot *&tSlot) noexcept
{
    auto *pReleased = std::exchange(tSlot, nullptr);
    if (!pReleased)
    {
        return;
    }
    try
    {
        InvokeSync(tReactor,
                   nullptr,
                   [pReleased]
                   {
                       delete pReleased;
                   });
    }
    catch (...)
    {
        // The lifetime contract requires proxies to be gone before shutdown.
        // If it is violated, leaking is preferable to invoking a libssh2-backed
        // destructor on an arbitrary worker thread.
    }
}

struct ReadSlot final
{
    std::unique_ptr<transfer::IReadStream> m_pStream;
    ReactorEndpointBinder m_tBinder;
};

class ReactorReadStream final : public transfer::IReadStream
{
public:
    ReactorReadStream(NetworkReactor &tReactor, ReadSlot *pSlot) : reactor_(tReactor), slot_(pSlot)
    {
    }

    ~ReactorReadStream() override
    {
        ReleaseSlot(reactor_, slot_);
    }

    [[nodiscard]] std::size_t read(std::span<std::byte> arOutput) override
    {
        return InvokeSync(reactor_,
                          &slot_->m_tBinder,
                          [this, arOutput]
                          {
                              return slot_->m_pStream->read(arOutput);
                          });
    }

private:
    NetworkReactor &reactor_;
    ReadSlot *slot_{};
};

struct WriteSlot final
{
    std::unique_ptr<transfer::IWriteStream> m_pStream;
    ReactorEndpointBinder m_tBinder;
};

class ReactorWriteStream final : public transfer::IWriteStream
{
public:
    ReactorWriteStream(NetworkReactor &tReactor, WriteSlot *pSlot) : reactor_(tReactor), slot_(pSlot)
    {
    }

    ~ReactorWriteStream() override
    {
        ReleaseSlot(reactor_, slot_);
    }

    void set_cancellation_flag(std::shared_ptr<const std::atomic_bool> pFlag) override
    {
        InvokeSync(reactor_,
                   &slot_->m_tBinder,
                   [this, tFlag = std::move(pFlag)]() mutable
                   {
                       slot_->m_pStream->set_cancellation_flag(std::move(tFlag));
                   });
    }

    void write(std::span<const std::byte> arInput) override
    {
        InvokeSync(reactor_,
                   &slot_->m_tBinder,
                   [this, arInput]
                   {
                       slot_->m_pStream->write(arInput);
                   });
    }

    void flush() override
    {
        InvokeSync(reactor_,
                   &slot_->m_tBinder,
                   [this]
                   {
                       slot_->m_pStream->flush();
                   });
    }

private:
    NetworkReactor &reactor_;
    WriteSlot *slot_{};
};

} // namespace

ReactorEndpointError::ReactorEndpointError(Status tStatus)
    : std::runtime_error("Network reactor endpoint operation failed"), m_tStatus(std::move(tStatus))
{
}

class ReactorEndpoint::Impl final
{
public:
    struct TEndpointSlot final
    {
        std::shared_ptr<transfer::IFileEndpoint> m_pEndpoint;
        ReactorEndpointBinder m_tBinder;
    };

    Impl(NetworkReactor &tOwner, std::shared_ptr<transfer::IFileEndpoint> pEndpoint, ReactorEndpointBinder tBinder)
        : reactor(tOwner), slot(new TEndpointSlot{std::move(pEndpoint), std::move(tBinder)})
    {
    }

    ~Impl()
    {
        ReleaseSlot(reactor, slot);
    }

    NetworkReactor &reactor;
    TEndpointSlot *slot{};
};

ReactorEndpoint::ReactorEndpoint(NetworkReactor &tReactor,
                                 std::shared_ptr<transfer::IFileEndpoint> pEndpoint,
                                 ReactorEndpointBinder tBinder)
{
    if (!pEndpoint)
    {
        throw std::invalid_argument("ReactorEndpoint requires an endpoint");
    }
    m_pImpl = std::make_unique<Impl>(tReactor, std::move(pEndpoint), std::move(tBinder));
}

ReactorEndpoint::~ReactorEndpoint() = default;

bool ReactorEndpoint::try_release_async(std::shared_ptr<transfer::IFileEndpoint> &pOwner) noexcept
{
    if (pOwner.get() != this)
    {
        return false;
    }
    try
    {
        m_pImpl->reactor.release_on_reactor(pOwner);
        return true;
    }
    catch (...)
    {
        return false; // OOM/已停止时不夺走引用，也不回退到UI同步析构。
    }
}

bool ReactorEndpoint::accepts(const transfer::FileUri &tUri) const noexcept
{
    try
    {
        return InvokeSync(m_pImpl->reactor,
                          &m_pImpl->slot->m_tBinder,
                          [this, tUri]
                          {
                              return m_pImpl->slot->m_pEndpoint->accepts(tUri);
                          });
    }
    catch (...)
    {
        return false;
    }
}

bool ReactorEndpoint::available() const noexcept
{
    try
    {
        return InvokeSync(m_pImpl->reactor,
                          &m_pImpl->slot->m_tBinder,
                          [this]
                          {
                              return m_pImpl->slot->m_pEndpoint->available();
                          });
    }
    catch (...)
    {
        return false;
    }
}

std::vector<transfer::DirectoryEntry> ReactorEndpoint::list(const transfer::FileUri &tDirectory)
{
    return InvokeSync(m_pImpl->reactor,
                      &m_pImpl->slot->m_tBinder,
                      [this, tDirectory]
                      {
                          return m_pImpl->slot->m_pEndpoint->list(tDirectory);
                      });
}

transfer::FileStat ReactorEndpoint::stat(const transfer::FileUri &tUri)
{
    return InvokeSync(m_pImpl->reactor,
                      &m_pImpl->slot->m_tBinder,
                      [this, tUri]
                      {
                          return m_pImpl->slot->m_pEndpoint->stat(tUri);
                      });
}

bool ReactorEndpoint::exists(const transfer::FileUri &tUri)
{
    return InvokeSync(m_pImpl->reactor,
                      &m_pImpl->slot->m_tBinder,
                      [this, tUri]
                      {
                          return m_pImpl->slot->m_pEndpoint->exists(tUri);
                      });
}

std::unique_ptr<transfer::IReadStream> ReactorEndpoint::open_read(const transfer::FileUri &tUri,
                                                                  const std::uint64_t nOffset)
{
    auto *pSlot = InvokeSync(m_pImpl->reactor,
                             &m_pImpl->slot->m_tBinder,
                             [this, tUri, nOffset]
                             {
                                 return new ReadSlot{m_pImpl->slot->m_pEndpoint->open_read(tUri, nOffset),
                                                     m_pImpl->slot->m_tBinder};
                             });
    try
    {
        return std::make_unique<ReactorReadStream>(m_pImpl->reactor, pSlot);
    }
    catch (...)
    {
        ReleaseSlot(m_pImpl->reactor, pSlot);
        throw;
    }
}

std::unique_ptr<transfer::IWriteStream>
ReactorEndpoint::open_write(const transfer::FileUri &tUri, const std::uint64_t nOffset, const bool bTruncate)
{
    auto *pSlot = InvokeSync(m_pImpl->reactor,
                             &m_pImpl->slot->m_tBinder,
                             [this, tUri, nOffset, bTruncate]
                             {
                                 return new WriteSlot{m_pImpl->slot->m_pEndpoint->open_write(tUri, nOffset, bTruncate),
                                                      m_pImpl->slot->m_tBinder};
                             });
    try
    {
        return std::make_unique<ReactorWriteStream>(m_pImpl->reactor, pSlot);
    }
    catch (...)
    {
        ReleaseSlot(m_pImpl->reactor, pSlot);
        throw;
    }
}

void ReactorEndpoint::rename(const transfer::FileUri &tFrom, const transfer::FileUri &tTo, const bool bReplace)
{
    InvokeSync(m_pImpl->reactor,
               &m_pImpl->slot->m_tBinder,
               [this, tFrom, tTo, bReplace]
               {
                   m_pImpl->slot->m_pEndpoint->rename(tFrom, tTo, bReplace);
               });
}

void ReactorEndpoint::remove(const transfer::FileUri &tUri, const bool bRecursive)
{
    InvokeSync(m_pImpl->reactor,
               &m_pImpl->slot->m_tBinder,
               [this, tUri, bRecursive]
               {
                   m_pImpl->slot->m_pEndpoint->remove(tUri, bRecursive);
               });
}

void ReactorEndpoint::mkdir(const transfer::FileUri &tUri, const bool bRecursive)
{
    InvokeSync(m_pImpl->reactor,
               &m_pImpl->slot->m_tBinder,
               [this, tUri, bRecursive]
               {
                   m_pImpl->slot->m_pEndpoint->mkdir(tUri, bRecursive);
               });
}

void ReactorEndpoint::set_permissions(const transfer::FileUri &tUri, const std::uint32_t nPermissions)
{
    InvokeSync(m_pImpl->reactor,
               &m_pImpl->slot->m_tBinder,
               [this, tUri, nPermissions]
               {
                   m_pImpl->slot->m_pEndpoint->set_permissions(tUri, nPermissions);
               });
}

} // namespace SLink::ssh
