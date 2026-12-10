/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincthreadpool.h
/// @brief   IO threads of a listening INC server
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCTHREADPOOL_H
#define IINCTHREADPOOL_H

#include <core/kernel/iobject.h>
#include <core/thread/iatomiccounter.h>
#include <core/utils/istring.h>

namespace iShell {

class iThread;

/// @brief Threads that each run a worker: primaries that run for as long as the pool does, and
///        threads that a primary leases while it has load to hand them
/// @details Every slot runs one worker, an object the pool owns that lives on the slot's thread. The
///          primaries run the workers given to start(). A primary leases another slot while it has
///          load for it, and gives it back once the slot's load is gone, after which any primary may
///          lease it again. A slot leased without a thread gets one, and a worker from the factory;
///          one left idle for the idle timeout is asked to end, and nobody waits for it. An ended
///          thread's iThread goes with the last object living on it, such as an operation a handler
///          made there, since any thread may still ask such an object for it; it may outlive the pool.
///
///          No lock is shared between the threads. A slot changes hands through its atomic state,
///          its load is atomic, and any thread reaches a worker between acquire() and release(),
///          which keep the slot from being retired meanwhile.
///
///          The pool lives on its owning thread, which deletes it after stop(); its workers go with it,
///          before anything else of the pool. Without threads it has a single slot, whose worker runs
///          on the owning thread.
class IX_CORE_EXPORT iINCThreadPool : public iObject
{
    IX_OBJECT(iINCThreadPool)
public:
    /// Makes the worker of a slot that the worker owner leased; called on the owner's thread
    typedef iObject* (*WorkerFactory)(iObject* owner, int slot);
    /// The load of a slot that the worker owner leased is gone; called on any thread
    typedef void (*IdleHandler)(iObject* owner, int slot);

    /// @param threadName Name of the thread of slot 0; the thread of slot n is named threadName#n
    /// @param size Slots, one when without threads
    /// @param idleTimeoutMs How long a slot no primary leases keeps its thread; <= 0 for ever
    iINCThreadPool(const iString& name, const iString& threadName, int size, bool threaded, bool highPriority,
                   int idleTimeoutMs, WorkerFactory factory, IdleHandler idleHandler);
    ~iINCThreadPool();

    /// Starts a thread for each primary, which runs workers[i] from then on
    /// @return false if a thread could not be started; stop() then ends those that were. The pool
    ///         owns the workers either way.
    bool start(iObject* const* workers, int count);

    /// Ends every thread; the workers, and everything posted to them, then belong to the calling thread
    void stop();
    bool isStopping() const { return 0 != m_stopping.value(); }

    /// Whether workers run on threads of their own rather than on the owning thread
    bool usesThreads() const { return m_usesThreads; }

    int size() const { return m_size; }
    int primaries() const { return m_primaries; }
    iThread* thread(int slot) const;

    /// The worker of a slot, for its own thread, for a primary that holds the slot, either as its own
    /// or by a lease with load on it, and for the owning thread after stop()
    iObject* worker(int slot) const;

    /// The worker running on the calling thread, or null on a thread not in the pool
    iObject* currentWorker() const;

    /// The worker of a slot that a primary runs or leases, held for any thread until release(); null
    /// for any other slot, which needs no release()
    iObject* acquire(int slot);
    void release(int slot);

    /// Takes a slot for a primary, an idle one before a new one; -1 when the pool is used up. Call on
    /// the primary's thread, like giveBack() and the load calls but dropLoad().
    int lease(int owner);
    void giveBack(int slot);

    /// Load handed to a slot and not yet gone
    xuint32 load(int slot) const;
    void addLoad(int slot);

    /// Some load of the slot is gone; any thread. A leased slot left without any tells the primary
    /// that leased it.
    void dropLoad(int slot);

    /// Stops handing a leased slot load
    void drain(int slot);
    void undrain(int slot);
    bool isDraining(int slot) const;

    /// Slots run or leased by a primary, and slots waiting in the pool with a thread
    void threadCounts(int* active, int* idle) const;

protected:
    bool event(iEvent* e) IX_OVERRIDE;

private:
    struct Slot;

    /// Leaves a thread that has ended to its data, which deletes it with the last object living there
    static void disposeThread(iThread* thread);
    iThread* startThread(int slot);
    void reap();
    void finishRetiring();

    const WorkerFactory m_factory;
    const IdleHandler m_idleHandler;
    const iString m_threadName;
    const bool m_usesThreads;
    const bool m_highPriority;
    const int m_size;
    const xint64 m_idleTimeout;
    int m_primaries;            ///< Slots the workers given to start() run on; the others are leased
    Slot* m_slots;
    iAtomicCounter<int> m_stopping;
    iAtomicCounter<xint64> m_spawnRetryAt;  ///< No thread is started before then, after one failed to
    int m_reapTimer;
    int m_finishTimer;          ///< Runs while a thread asked to end has not finished yet
    bool m_stopped;

    IX_DISABLE_COPY(iINCThreadPool)
};

} // namespace iShell

#endif // IINCTHREADPOOL_H
