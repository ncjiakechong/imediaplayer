/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincthreadpool.cpp
/// @brief   IO threads of a listening INC server
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#include <algorithm>

#include <core/kernel/ideadlinetimer.h>
#include <core/kernel/ievent.h>
#include <core/thread/iatomicpointer.h>
#include <core/thread/ithread.h>
#include <core/io/ilog.h>

#include "inc/iincthreadpool.h"
#include "thread/ithread_p.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

static const xint64 NSECS_PER_MSEC = 1000LL * 1000LL;
/// How long the pool starts no thread after one failed to start
static const xint64 SPAWN_RETRY_DELAY = 1000 * NSECS_PER_MSEC;
/// How often the pool looks whether a thread asked to end has finished
static const int RETIRE_POLL_MS = 10;

static xint64 monotonicNow()
{
    return iDeadlineTimer::current(CoarseTimer).deadlineNSecs();
}

/// One thread of the pool
/// @details Its state hands it from one thread to another: the primary that leases it moves it
///          from IDLE or EMPTY to LEASED and gives it back as IDLE; the owning thread asks an IDLE
///          one to end as RETIRING, and empties the slot once the thread has ended. Threads only
///          reach the worker of a PRIMARY or LEASED slot from outside, and only while they are
///          counted in users, which retiring the slot waits out.
struct iINCThreadPool::Slot
{
    enum State { EMPTY, STARTING, IDLE, LEASED, PRIMARY, RETIRING };

    static const xuint32 DRAINING = 0x80000000u;
    static const xuint32 LOAD_MASK = 0x7fffffffu;

    Slot() : state(EMPTY), owner(-1), worker(IX_NULLPTR) {}

    iAtomicCounter<int> state;
    iAtomicCounter<int> users;          ///< Threads holding its worker through acquire() right now
    iAtomicCounter<xuint32> lease;      ///< Load handed to it, with DRAINING once it takes no more
    iAtomicCounter<int> owner;          ///< Slot of the primary that leased it, or -1
    iAtomicCounter<xint64> idleSince;
    iAtomicPointer<iThread> thread;
    iObject* worker;                    ///< Set before its state lets other threads reach it
};

iINCThreadPool::iINCThreadPool(const iString& name, const iString& threadName, int size, bool threaded, bool highPriority,
                               int idleTimeoutMs, WorkerFactory factory, IdleHandler idleHandler)
    : iObject(name)
    , m_factory(factory)
    , m_idleHandler(idleHandler)
    , m_threadName(threadName)
    , m_usesThreads(threaded)
    , m_highPriority(highPriority)
    , m_size(threaded ? std::max(size, 1) : 1)
    , m_idleTimeout(static_cast<xint64>(idleTimeoutMs) * NSECS_PER_MSEC)
    , m_primaries(0)
    , m_slots(new Slot[m_size])
    , m_stopping(0)
    , m_spawnRetryAt(0)
    , m_reapTimer(0)
    , m_finishTimer(0)
    , m_stopped(false)
{
}

iINCThreadPool::~iINCThreadPool()
{
    stop();

    // Workers go first: what is still posted to one may need the pool on its way out
    for (int i = 0; i < m_size; ++i) {
        delete m_slots[i].worker;
        m_slots[i].worker = IX_NULLPTR;
    }
    for (int i = 0; m_usesThreads && (i < m_size); ++i) {
        if (iThread* thread = m_slots[i].thread.load())
            disposeThread(thread);
    }
    delete[] m_slots;
}

bool iINCThreadPool::start(iObject* const* workers, int count)
{
    IX_ASSERT((0 == m_primaries) && (count > 0) && (count <= m_size));
    for (int i = 0; i < count; ++i)
        m_slots[i].worker = workers[i];
    m_primaries = count;

    for (int i = 0; i < count; ++i) {
        iThread* thread = m_usesThreads ? startThread(i) : iThread::currentThread();
        if (!thread)
            return false;

        m_slots[i].thread = thread;
        m_slots[i].state = Slot::PRIMARY;
    }

    // Moved once every thread runs, so a failed start leaves all of them here to be deleted
    for (int i = 0; m_usesThreads && (i < count); ++i)
        m_slots[i].worker->moveToThread(m_slots[i].thread.load());

    if ((m_idleTimeout > 0) && (m_size > m_primaries))
        m_reapTimer = startPreciseTimer(m_idleTimeout, 0, CoarseTimer);
    return true;
}

void iINCThreadPool::stop()
{
    if (m_stopped)
        return;

    m_stopped = true;
    m_stopping = 1;
    if (m_reapTimer) {
        killTimer(m_reapTimer);
        m_reapTimer = 0;
    }
    if (m_finishTimer) {
        killTimer(m_finishTimer);
        m_finishTimer = 0;
    }
    if (!m_usesThreads)
        return;

    // Primaries first: only they lease threads, so none starts once they have ended. A primary
    // whose thread failed to start has none.
    for (int i = 0; i < m_primaries; ++i) {
        if (iThread* thread = m_slots[i].thread.load())
            thread->exit();
    }
    for (int i = 0; i < m_primaries; ++i) {
        if (iThread* thread = m_slots[i].thread.load())
            thread->wait();
    }
    for (int i = m_primaries; i < m_size; ++i) {
        if (iThread* thread = m_slots[i].thread.load())
            thread->exit();
    }
    for (int i = m_primaries; i < m_size; ++i) {
        if (iThread* thread = m_slots[i].thread.load())
            thread->wait();
    }

    // Each brings along whatever was still posted to it
    iThread* current = iThread::currentThread();
    for (int i = 0; i < m_size; ++i) {
        if (m_slots[i].worker)
            m_slots[i].worker->moveToThread(current);
    }
}

iThread* iINCThreadPool::thread(int slot) const
{
    return m_slots[slot].thread.load();
}

iObject* iINCThreadPool::worker(int slot) const
{
    return m_slots[slot].worker;
}

iObject* iINCThreadPool::currentWorker() const
{
    // A thread's own slot cannot be retired while the thread is busy here
    iThread* current = iThread::currentThread();
    for (int i = 0; i < m_size; ++i) {
        if (m_slots[i].thread.load() == current)
            return m_slots[i].worker;
    }
    return IX_NULLPTR;
}

iObject* iINCThreadPool::acquire(int index)
{
    Slot& slot = m_slots[index];
    ++slot.users;
    const int state = slot.state.value();
    if ((Slot::PRIMARY == state) || (Slot::LEASED == state))
        return slot.worker;

    --slot.users;
    return IX_NULLPTR;
}

void iINCThreadPool::release(int index)
{
    --m_slots[index].users;
}

iThread* iINCThreadPool::startThread(int slot)
{
    iThread* thread = new iThread();
    iString name = m_threadName;
    if (slot > 0)
        name += iString::asprintf("#%d", slot);
    thread->setObjectName(name);
    thread->start(m_highPriority ? iThread::HighestPriority : iThread::InheritPriority);
    if (thread->isRunning())
        return thread;

    ilog_warn("[", objectName(), "] Could not start thread ", name);
    delete thread;
    return IX_NULLPTR;
}

void iINCThreadPool::disposeThread(iThread* thread)
{
    // An object made on the thread may outlive it, such as an operation a handler kept, and any
    // thread may still ask that object for its thread. So the thread is left to its data, which
    // deletes it along with itself once no object lives there, as it does an adopted thread: the
    // thread gives up the two references it holds on its data, the one it was created with and the
    // one it holds as an object living on its own thread. Its run gave back its own as it ended.
    iThreadData* data = iThread::get2(thread);
    data->deref();
    data->deref();
}

int iINCThreadPool::lease(int owner)
{
    if (m_stopping.value())
        return -1;

    // An idle thread is reused before a new one starts
    for (int i = m_primaries; i < m_size; ++i) {
        Slot& slot = m_slots[i];
        if (slot.state.testAndSet(Slot::IDLE, Slot::LEASED)) {
            slot.owner = owner;
            return i;
        }
    }

    // A thread that just failed to start would most likely fail again, once for every caller
    if (monotonicNow() < m_spawnRetryAt.value())
        return -1;

    for (int i = m_primaries; i < m_size; ++i) {
        Slot& slot = m_slots[i];
        if (!slot.state.testAndSet(Slot::EMPTY, Slot::STARTING))
            continue;

        // The thread runs its loop right away; what is posted to the worker waits for it there
        iThread* thread = startThread(i);
        if (!thread) {
            m_spawnRetryAt = monotonicNow() + SPAWN_RETRY_DELAY;
            slot.state = Slot::EMPTY;
            return -1;
        }

        iObject* worker = m_factory(m_slots[owner].worker, i);
        worker->moveToThread(thread);
        slot.worker = worker;
        slot.thread = thread;
        slot.owner = owner;
        slot.state = Slot::LEASED;
        return i;
    }

    return -1;
}

void iINCThreadPool::giveBack(int index)
{
    Slot& slot = m_slots[index];
    slot.owner = -1;
    slot.lease = 0;
    slot.idleSince = monotonicNow();
    slot.state = Slot::IDLE;
}

xuint32 iINCThreadPool::load(int slot) const
{
    return m_slots[slot].lease.value() & Slot::LOAD_MASK;
}

void iINCThreadPool::addLoad(int slot)
{
    ++m_slots[slot].lease;
}

void iINCThreadPool::dropLoad(int index)
{
    Slot& slot = m_slots[index];
    const xuint32 before = slot.lease--;
    if ((1 != (before & Slot::LOAD_MASK)) || (index < m_primaries) || m_stopping.value())
        return;

    // The primary that leased it gives it back, unless it handed it more load meanwhile
    const int owner = slot.owner.value();
    if (owner >= 0)
        m_idleHandler(m_slots[owner].worker, index);
}

void iINCThreadPool::drain(int slot)
{
    iAtomicCounter<xuint32>& lease = m_slots[slot].lease;
    xuint32 current = lease.value();
    while (!lease.testAndSet(current, current | Slot::DRAINING, current)) {}
}

void iINCThreadPool::undrain(int slot)
{
    iAtomicCounter<xuint32>& lease = m_slots[slot].lease;
    xuint32 current = lease.value();
    while (!lease.testAndSet(current, current & ~Slot::DRAINING, current)) {}
}

bool iINCThreadPool::isDraining(int slot) const
{
    return 0 != (m_slots[slot].lease.value() & Slot::DRAINING);
}

void iINCThreadPool::threadCounts(int* active, int* idle) const
{
    *active = 0;
    *idle = 0;
    for (int i = 0; m_usesThreads && (i < m_size); ++i) {
        const int state = m_slots[i].state.value();
        if ((Slot::PRIMARY == state) || (Slot::LEASED == state) || (Slot::STARTING == state))
            ++*active;
        else if ((Slot::IDLE == state) || (Slot::RETIRING == state))
            ++*idle;
    }
}

bool iINCThreadPool::event(iEvent* e)
{
    if (iEvent::Timer == e->type()) {
        const int timerId = static_cast<iTimerEvent*>(e)->timerId();
        if (timerId == m_reapTimer) {
            reap();
            return true;
        }
        if (timerId == m_finishTimer) {
            finishRetiring();
            return true;
        }
    }

    return iObject::event(e);
}

void iINCThreadPool::reap()
{
    // An idle thread is asked to end and left to it, since it may still run a handler that waits for
    // this thread. A thread holding the worker is let finish first, as it may wait for a call to it.
    const xint64 now = monotonicNow();
    for (int i = m_primaries; i < m_size; ++i) {
        Slot& slot = m_slots[i];
        if ((Slot::IDLE != slot.state.value()) || ((now - slot.idleSince.value()) < m_idleTimeout)
            || (slot.users.value() > 0) || !slot.state.testAndSet(Slot::IDLE, Slot::RETIRING))
            continue;

        // Leased and given back since the checks above, it may count a thread that saw it leased, or
        // be idle too briefly. Once retiring no thread starts holding it, so checking again settles it.
        if ((0 == slot.users.value()) && ((now - slot.idleSince.value()) >= m_idleTimeout))
            slot.thread.load()->exit();
        else
            slot.state = Slot::IDLE;
    }
    finishRetiring();
}

void iINCThreadPool::finishRetiring()
{
    bool retiring = false;
    for (int i = m_primaries; i < m_size; ++i) {
        Slot& slot = m_slots[i];
        if (Slot::RETIRING != slot.state.value())
            continue;

        iThread* thread = slot.thread.load();
        if (!thread->wait(0)) {
            retiring = true;
            continue;
        }

        // It brings along whatever was still posted to it, which goes away with it
        slot.worker->moveToThread(iThread::currentThread());
        delete slot.worker;
        slot.worker = IX_NULLPTR;
        slot.thread = IX_NULLPTR;
        disposeThread(thread);
        slot.state = Slot::EMPTY;
    }

    if (retiring && !m_finishTimer) {
        m_finishTimer = startTimer(RETIRE_POLL_MS, 0, CoarseTimer);
    } else if (!retiring && m_finishTimer) {
        killTimer(m_finishTimer);
        m_finishTimer = 0;
    }
}

} // namespace iShell
