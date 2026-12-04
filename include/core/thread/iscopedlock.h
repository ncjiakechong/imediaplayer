/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    scopedlock.h
/// @brief   provide RAII (Resource Acquisition Is Initialization) wrappers for mutexes
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef ISCOPEDLOCK_H
#define ISCOPEDLOCK_H

#include <stdint.h>
#include <core/global/imacro.h>
#include <core/global/iglobal.h>

namespace iShell {

template <class M>
class IX_SCOPED_CAPABILITY iScopedLock
    /// A class that simplifies thread synchronization
    /// with a mutex.
    /// The constructor accepts a Mutex (and optionally
    /// a timeout value in milliseconds) and locks it.
    /// The destructor unlocks the mutex.
{
public:
    IX_ALWAYS_INLINE explicit iScopedLock(M& mutex) IX_ACQUIRE(mutex): m_mutex(xuintptr(&mutex))
    {
        IX_ASSERT((m_mutex & xuintptr(1u)) == xuintptr(0));
        mutex.lock();
        m_mutex |= xuintptr(1u);
    }

    IX_ALWAYS_INLINE ~iScopedLock() IX_RELEASE() { unlock(); }

    // The analysis cannot follow the tagged pointer; callers still see the annotations.
    IX_NO_THREAD_SAFETY_ANALYSIS IX_ALWAYS_INLINE void unlock() IX_RELEASE()
    {
        if ((m_mutex & xuintptr(1u)) == xuintptr(1u)) {
            m_mutex &= ~xuintptr(1u);
            mutex()->unlock();
        }
    }

    IX_NO_THREAD_SAFETY_ANALYSIS IX_ALWAYS_INLINE void relock() IX_ACQUIRE()
    {
        if ((m_mutex & xuintptr(1u)) == xuintptr(0u)) {
            mutex()->lock();
            m_mutex |= xuintptr(1u);
        }
    }

    IX_ALWAYS_INLINE M* mutex() const
    { return reinterpret_cast<M*>(m_mutex & ~xuintptr(1u)); }

private:
    xuintptr m_mutex;

    iScopedLock();
    IX_DISABLE_COPY(iScopedLock)
};


template <class M>
class iScopedUnlock
    /// A class that simplifies thread synchronization
    /// with a mutex.
    /// The constructor accepts a Mutex and unlocks it.
    /// The destructor locks the mutex.
{
public:
    IX_ALWAYS_INLINE iScopedUnlock(M& mutex, bool unlockNow = true): m_mutex(&mutex)
    { if (unlockNow) m_mutex->unlock(); }

    IX_ALWAYS_INLINE ~iScopedUnlock()
    { m_mutex->lock(); }

private:
    M* m_mutex;

    iScopedUnlock();
    IX_DISABLE_COPY(iScopedUnlock)
};

} // namespace iShell

#endif // ISCOPEDLOCK_H
