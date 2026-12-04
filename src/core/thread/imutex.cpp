/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    imutex.cpp
/// @brief   provide mutual exclusion mechanisms for thread synchronization
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include "core/global/imacro.h"

#ifdef IX_HAVE_CXX11
#include <chrono>
#include <mutex>
#include <thread>
#else
#include <pthread.h>
#include <sys/time.h>
#endif

#include "core/thread/imutex.h"
#include "core/io/ilog.h"

#define ILOG_TAG "ix_core"

namespace iShell {

#ifdef IX_HAVE_CXX11

class iMutexImpl
{
public:
    iMutexImpl(bool fast) : m_fast(fast) {
        if (m_fast) new (getFast()) std::mutex();
        else new (getRecur()) std::recursive_mutex();
    }

    ~iMutexImpl() {
        if (m_fast) getFast()->~mutex();
        else getRecur()->~recursive_mutex();
    }

    // The primitive itself: the analysis cannot see that m_fast selects the same mutex for unlock.
    IX_NO_THREAD_SAFETY_ANALYSIS inline int lockImpl() {
        if (m_fast) { getFast()->lock(); return 0; }
        else { getRecur()->lock(); return 0; }
    }

    // libc++ timed mutexes pair a mutex with a condition variable on every lock;
    // timed tryLock is rare, so poll instead of paying that on the hot path.
    inline int tryLockImpl(long milliseconds) {
        if (tryOnce()) return 0;
        if (milliseconds <= 0) return -1;
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
        do {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            if (tryOnce()) return 0;
        } while (std::chrono::steady_clock::now() < deadline);
        return -1;
    }

    IX_NO_THREAD_SAFETY_ANALYSIS inline int unlockImpl() {
        if (m_fast) { getFast()->unlock(); return 0; }
        else { getRecur()->unlock(); return 0; }
    }

private:
    bool tryOnce() { return m_fast ? getFast()->try_lock() : getRecur()->try_lock(); }

    bool m_fast;
    typedef std::aligned_union<0, std::mutex, std::recursive_mutex>::type MutexStorage;
    MutexStorage m_storage;

    std::mutex* getFast() { return reinterpret_cast<std::mutex*>(&m_storage); }
    std::recursive_mutex* getRecur() { return reinterpret_cast<std::recursive_mutex*>(&m_storage); }
};

#else

class iMutexImpl
{
public:
    iMutexImpl(bool fast)
    {
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);

        pthread_mutexattr_settype(&attr, fast ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_RECURSIVE);

        if (pthread_mutex_init(&m_mutex, &attr)) {
            ilog_error("pthread_mutex_init error");
        }

        pthread_mutexattr_destroy(&attr);
    }

    ~iMutexImpl()
    {
        pthread_mutex_destroy(&m_mutex);
    }

    inline int lockImpl()
    {
        return pthread_mutex_lock(&m_mutex);
    }

    inline int tryLockImpl(long milliseconds)
    {
        if (0 == milliseconds) {
            return - pthread_mutex_trylock(&m_mutex);
        }

        struct timespec abstime;
        struct timeval tv;

        gettimeofday(&tv, IX_NULLPTR);
        abstime.tv_sec  = tv.tv_sec + milliseconds / 1000;
        abstime.tv_nsec = tv.tv_usec*1000 + (milliseconds % 1000)*1000000;
        if (abstime.tv_nsec >= 1000000000)
        {
            abstime.tv_nsec -= 1000000000;
            abstime.tv_sec++;
        }

        int rc = - pthread_mutex_timedlock(&m_mutex, &abstime);
        if (rc < 0) {
            ilog_error("pthread_mutex_timedlock error ", rc);
        }

        return rc;
    }

    inline int unlockImpl()
    {
        return - pthread_mutex_unlock(&m_mutex);
    }

private:
    pthread_mutex_t m_mutex;
};

#endif

iMutex::iMutex(RecursionMode mode)
    : m_recMode(mode)
{
    IX_COMPILER_VERIFY(sizeof(iMutexImpl) <= sizeof(__pad));
    new (__pad) iMutexImpl(NonRecursive == mode);
}

iMutex::~iMutex()
{
    // Since we used placement new on __pad, we must manually call the destructor
    // and NOT use 'delete', which would attempt to free stack memory.
    impl()->~iMutexImpl();
}

int iMutex::lock()
{ return impl()->lockImpl(); }

int iMutex::tryLock(long milliseconds)
{ return impl()->tryLockImpl(milliseconds); }

int iMutex::unlock()
{ return impl()->unlockImpl(); }

} // namespace iShell
