// SecureBuffer 的锁页分配、不可优化清零、移动和释放实现。
#include "storage/secure_buffer.h"

#ifndef _WIN32
#error SecureBuffer is a Windows-only implementation
#endif

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <new>
#include <utility>

namespace SLink::storage
{

void SecureZero(std::span<std::byte> arBytes) noexcept
{
    if (!arBytes.empty())
    {
        SecureZeroMemory(arBytes.data(), arBytes.size());
    }
}

SecureBuffer::SecureBuffer(std::size_t nSize) : size_(nSize)
{
    if (nSize == 0)
    {
        return;
    }
    data_ = static_cast<std::byte *>(VirtualAlloc(nullptr, nSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (data_ == nullptr)
    {
        size_ = 0;
        throw std::bad_alloc();
    }
    m_bLocked = VirtualLock(data_, size_) != FALSE;
    if (!m_bLocked)
    {
        SecureZeroMemory(data_, size_);
        VirtualFree(data_, 0, MEM_RELEASE);
        data_ = nullptr;
        size_ = 0;
        throw std::bad_alloc();
    }
}

SecureBuffer::~SecureBuffer()
{
    release();
}

SecureBuffer::SecureBuffer(SecureBuffer &&tOther) noexcept
    : data_(std::exchange(tOther.data_, nullptr)), size_(std::exchange(tOther.size_, 0)),
      m_bLocked(std::exchange(tOther.m_bLocked, false))
{
}

SecureBuffer &SecureBuffer::operator=(SecureBuffer &&tOther) noexcept
{
    if (this != &tOther)
    {
        release();
        data_ = std::exchange(tOther.data_, nullptr);
        size_ = std::exchange(tOther.size_, 0);
        m_bLocked = std::exchange(tOther.m_bLocked, false);
    }
    return *this;
}

void SecureBuffer::clear() noexcept
{
    SecureZero(bytes());
}

void SecureBuffer::release() noexcept
{
    if (data_ == nullptr)
    {
        return;
    }
    clear();
    if (m_bLocked)
    {
        VirtualUnlock(data_, size_);
    }
    VirtualFree(data_, 0, MEM_RELEASE);
    data_ = nullptr;
    size_ = 0;
    m_bLocked = false;
}

} // namespace SLink::storage
