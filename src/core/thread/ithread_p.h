/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ithread_p.h
/// @brief   thread helper class
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef ITHREAD_P_H
#define ITHREAD_P_H

#include <list>
#if __cplusplus >= 201103L
#include <unordered_map>
#endif

#include <core/kernel/iobject.h>
#include <core/thread/ithread.h>
#include <core/thread/iatomicpointer.h>
#include <core/thread/imutex.h>
#include <core/thread/icondition.h>
#include <core/utils/irefcount.h>

namespace iShell {

class iThread;
class iEvent;
class iEventLoop;
class iEventDispatcher;
class iThreadData;

// The posted event queue of one thread. It owns two tiers of storage:
//  - intake: a lock-free MPSC stack that any thread may publish a chain to
//  - queued: the owner's priority-sorted delivery buffer
// drain() is what moves events from the first tier into the second.
//
// Elements are bare iEvent*: receiver and priority travel inside the event.
//
// Threading contract:
//  1. Only pushChain() is concurrent. The active owner alone consumes, or
//     after it stops, an adopter under iThreadData::ownership.
//  2. Each dispatch frame protects the prefix it saw on entry. A nested drain
//     can extend the list, but cannot extend an outer frame's work.
//  3. A consumed slot is tombstoned until no frame protects it. Each frame
//     leaves the unprotected suffix sorted for the next insertion.
class iPostEventList
{
    typedef std::list<iEvent*> List;
    typedef List::iterator iterator;

public:
    typedef bool (*ReceiverPredicate)(const iObject* receiver, const void* ctx);

    explicit iPostEventList(iThreadData* owner);
    ~iPostEventList();

    // Publish a chain in delivery order from any thread. A true result means
    // the caller must wake the dispatcher after releasing its posting guard.
    bool pushChain(iEvent* events);

    // Detach, in delivery order, every event matching `match`.
    iEvent* take(ReceiverPredicate match, const void* ctx = IX_NULLPTR);
    bool hasPendingDeletesAtExit() const;
    // Normal dispatch only. An explicit DeferredDelete flush also accepts
    // equal depths; that is decided per event by DispatchFrame::next().
    bool hasEligibleDeferredDelete(int loopLevel, int scopeLevel) const
    { return deferredDeleteReady(m_maxDeferredLevel, m_hasZeroLevelDeferred, loopLevel, loopLevel + scopeLevel); }

    // Count only the queued tier, including any slots protected by a frame.
    int size() const { return int(m_queued.size()); }
    bool intakeEmpty() const { return IX_NULLPTR == m_intake.load(); }
    bool empty() const { return m_queued.empty() && intakeEmpty(); }

    // Owner thread only. Each frame has its own cursor; nested delivery leaves
    // null slots for the outer cursor to skip.
    class DispatchFrame {
    public:
        explicit DispatchFrame(iPostEventList& queue);
        ~DispatchFrame();
        iEvent* next(iObject* receiver, int eventType);

    private:
        iPostEventList& m_queue;
        const iterator m_previousLast;
        iterator m_next;
        IX_DISABLE_COPY(DispatchFrame)
    };
private:
    // A deletion posted at depth `posted` may run once the owner unwinds below it,
    // or, if posted outside any loop, from inside any loop.
    static bool deferredDeleteReady(int posted, bool outsideLoop, int loopLevel, int current)
    { return posted > current || (outsideLoop && loopLevel > 0); }
    static iEvent* reverse(iEvent* head);
    static bool higherPriority(const iEvent* a, const iEvent* b);
    iEvent* sweep(ReceiverPredicate match = IX_NULLPTR, const void* ctx = IX_NULLPTR);
    iterator suffixBegin() { return m_protectedLast == m_queued.end() ? m_queued.begin() : std::next(m_protectedLast); }
    void sortSuffix();
    void drain();

    iThreadData* const     m_owner;
    List                   m_queued;
    iAtomicPointer<iEvent> m_intake;
    iterator               m_protectedLast;
    int                    m_maxDeferredLevel;
    bool                   m_hasZeroLevelDeferred;
};

class iThreadData
{
public:
    iThreadData(int initialRefCount = 1);
    ~iThreadData();

    static iThreadData *current(bool createIfNecessary = true);
    static void clearCurrentThreadData();

    // Owner thread only: loop and callback depth may fall without a new post.
    bool canWaitLocked() const
    { return canWait.value() != 0 && !postEventList.hasEligibleDeferredDelete(loopLevel, scopeLevel); }
    inline bool ref() { return m_ref.ref(true); }
    bool deref();

    // Short-lived affinity reads and queue publications enter AccessMask.
    // Signal lifetime pins can span user code and remain in m_inFlight.
    enum PostState {
        PreparingMove = 1 << 28, // ThreadChange active; prevents concurrent move
        Moving        = 1 << 29, // Commit freeze; blocks new AffinityGuard entries
        Closing       = 1 << 30, // ~iObject() started; rejects connect & postEvent
        AccessMask    = PreparingMove - 1
    };

    // The object owns a reference to its thread data. Borrow it until the
    // publication/read finishes; the mover closes this gate before replacing it.
    // Never hold a reservation across a callback, wakeup or event destruction.
    struct AffinityGuard {
        enum Mode {
            RejectClosing, // Publications and moves: return null once ~iObject() begins
            AllowClosing   // Non-mutating reads (e.g. thread()): still safe until deref()
        };

        explicit AffinityGuard(const iObject* object, Mode mode = RejectClosing) : object(object) {
            for (;;) {
                const int state = object->m_postState++;
                if (!(state & Moving)) {
                    data = (mode == RejectClosing && (state & Closing)) ? IX_NULLPTR : object->m_threadData.load();
                    return;
                }
                --object->m_postState;
                waitIfMoving(object);
            }
        }
        ~AffinityGuard() { --object->m_postState; }

        // A direct call on the new owner can observe its own thread data before
        // the old owner has published the batch. Only this receiver can block.
        static inline void waitIfMoving(const iObject* object) {
            while (object->m_postState.value() & Moving)
                iThread::yieldCurrentThread();
        }

        const iObject* const object;
        iThreadData* data;
    private:
        IX_DISABLE_COPY(AffinityGuard)
    };

    static const iThreadData* blockingCaller(const iEvent* event);
    void wakeUpDispatcher();
    void interruptDispatcher();
    void destroyDispatcher();
    void ownerStarted() IX_REQUIRES(ownership);
    void finishPostedEvents();
    bool beginAdoption(iObject* root);
    void waitForAdoptions();
    void endAdoption();
    iEvent* takePostedEvents(iObject* receiver);

    // Serializes stopped-thread adoption/cleanup and lifecycle transitions.
    // Neither normal postEvent() nor active-owner moveToThread() locks this.
    iMutex ownership;

    iAtomicCounter<int>             quitNow; // exit() publishes before acquiring loopLock
    bool                            isAdopted;
    bool                            requiresCoreApplication;

    int                             loopLevel;
    int                             scopeLevel;

    std::list<iEventLoop *>         eventLoops;
    iPostEventList                  postEventList;
    iAtomicPointer<iEventDispatcher> dispatcher;
    iAtomicCounter<xintptr>         threadHd;
    iAtomicPointer<iThread>         thread;
    iAtomicCounter<int>             canWait;
    iMutex                          loopLock;

    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuintptr, void*> TLSMap;
    #else
    typedef std::map<xuintptr, void*> TLSMap;
    #endif
    TLSMap                          tls;
private:
    iRefCount                       m_ref;
    bool                            m_stopped IX_GUARDED_BY(ownership);
    int                             m_adoptions IX_GUARDED_BY(ownership);
    iCondition                      m_adoptionDone;
    iAtomicCounter<int>             m_dispatcherUsers;
};

class iScopedScopeLevelCounter
{
    iThreadData *threadData;
public:
    inline iScopedScopeLevelCounter(iThreadData *threadData)
        : threadData(threadData)
    { ++threadData->scopeLevel; }
    inline ~iScopedScopeLevelCounter()
    { --threadData->scopeLevel; }
};

class iThreadImpl {
public:
    iThreadImpl(iThread* thread) : m_thread(thread), m_platform(IX_NULLPTR) {}
    ~iThreadImpl();

    bool start();
    void quit();
    void setPriority();

    void internalThreadFunc();
private:
    iThread* m_thread;
    void*    m_platform;
};

} // namespace iShell

#endif // ITHREAD_P_H
