/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ithread.cpp
/// @brief   implement an abstraction for managing threads of execution
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <memory>
#include <algorithm>

#include "core/thread/ithread.h"
#include "core/kernel/icoreapplication.h"
#include "core/kernel/ideadlinetimer.h"
#include "core/kernel/ieventloop.h"
#include "core/kernel/ievent.h"
#include "core/kernel/iobject.h"
#include "core/kernel/ieventdispatcher.h"
#include "thread/ithread_p.h"
#include "core/io/ilog.h"

#define ILOG_TAG "ix_core"

namespace iShell {

iThreadData::iThreadData(int initialRefCount)
    : quitNow(false)
    , isAdopted(false)
    , requiresCoreApplication(true)
    , loopLevel(0)
    , scopeLevel(0)
    , postEventList(this)
    , canWait(1)
    , m_ref(initialRefCount)
    , m_stopped(true)
    , m_adoptions(0)
    , m_dispatcherUsers(0)
{}

iThreadData::~iThreadData()
{
    // ~iThread() sets thread to nullptr, so if it isn't null here, it's
    // because we're being run before the main object itself. This can only
    // happen for iAdoptedThread.
    iThread *t = thread;
    thread = IX_NULLPTR;
    delete t;

    destroyDispatcher();

    // whatever is still queued is disposed of by ~iPostEventList
}

void iThreadData::wakeUpDispatcher()
{
    ++m_dispatcherUsers;
    iEventDispatcher* eventDispatcher = dispatcher.load();
    if (eventDispatcher)
        eventDispatcher->wakeUp();
    --m_dispatcherUsers;
}

void iThreadData::interruptDispatcher()
{
    ++m_dispatcherUsers;
    iEventDispatcher* eventDispatcher = dispatcher.load();
    if (eventDispatcher)
        eventDispatcher->interrupt();
    --m_dispatcherUsers;
}

void iThreadData::destroyDispatcher()
{
    iEventDispatcher* eventDispatcher = dispatcher.exchange(IX_NULLPTR);
    if (!eventDispatcher)
        return;

    // Unpublish before waiting so new producers cannot acquire the retiring dispatcher.
    while (m_dispatcherUsers.value() != 0)
        iThread::yieldCurrentThread();
    eventDispatcher->closingDown();
    delete eventDispatcher;
}

void iThreadData::ownerStarted()
{
    IX_ASSERT(m_stopped);
    m_stopped = false;
}

bool iThreadData::beginAdoption(iObject* root)
{
    // Serialize with other adopters and iThread::start(). Confirm this thread
    // has stopped before reading non-atomic tree links such as root->m_parent.
    iMutex::ScopedLock lock(ownership);
    if (!m_stopped || root->m_threadData.load() != this)
        return false;
    if (root->m_postState.value() & (Closing | Moving | PreparingMove))
        return false;
    if (root->m_parent) {
        lock.unlock();
        ilog_warn("Cannot move objects with a parent");
        return false;
    }

    ++m_adoptions;
    root->m_postState += PreparingMove;
    return true;
}

void iThreadData::waitForAdoptions()
{
    // start() has already closed admission. Do not hold iThread::m_mutex
    // here: a ThreadChange callback on the adopter may query this thread.
    iMutex::ScopedLock lock(ownership);
    while (m_adoptions)
        m_adoptionDone.wait(ownership, -1);
}

void iThreadData::endAdoption()
{
    iMutex::ScopedLock lock(ownership);
    if (!--m_adoptions)
        m_adoptionDone.broadcast();
}

static bool matchReceiver(const iObject* candidate, const void* target)
{
    return candidate == target;
}

iEvent* iThreadData::takePostedEvents(iObject* receiver)
{
    if (!receiver)
        return IX_NULLPTR;
    if (this == current(false))
        return postEventList.take(matchReceiver, receiver);

    // After wait(), different threads can still adopt or destroy different
    // objects on this same queue. A restart waits for any existing adopters.
    iMutex::ScopedLock lock(ownership);
    if (!m_stopped && !m_adoptions) {
        ilog_warn("Cannot remove posted events for objects in another thread");
        return IX_NULLPTR;
    }
    return postEventList.take(matchReceiver, receiver);
}

void iThreadData::finishPostedEvents()
{
    do {
        iCoreApplication::dispatchPostedEvents(IX_NULLPTR, iEvent::DeferredDelete);
    } while (postEventList.hasPendingDeletesAtExit());

    iMutex::ScopedLock lock(ownership);
    m_stopped = true;
}

bool iPostEventList::hasPendingDeletesAtExit() const
{
    // A nested take() may have drained a late deletion past the last frame's
    // boundary. The sweep summarized the entire queued tier, including it.
    if (m_hasZeroLevelDeferred || m_maxDeferredLevel)
        return true;

    // Only this consumer can unlink nodes. Publishers can prepend but never
    // change the chain we captured. Do not chase an ordinary post flood.
    for (iEvent* e = m_intake.load(); e; e = e->m_next) {
        if (e->type() == iEvent::DeferredDelete)
            return true;
    }
    return false;
}

iPostEventList::iPostEventList(iThreadData* owner)
    : m_owner(owner)
    , m_protectedLast(m_queued.end())
    , m_maxDeferredLevel(0)
    , m_hasZeroLevelDeferred(false)
{}

iPostEventList::~iPostEventList()
{
    // At thread-data teardown only the events are ours. Their receivers may be gone.
    iEvent* head = m_intake.exchange(IX_NULLPTR);
    while (IX_NULLPTR != head) {
        iEvent* event = head;
        head = event->m_next;
        event->m_posted = false;
        delete event;
    }

    for (iterator it = m_queued.begin(); it != m_queued.end(); ++it) {
        iEvent* event = *it;
        *it = IX_NULLPTR;
        if (IX_NULLPTR == event)
            continue;

        event->m_posted = false;
        delete event;
    }
}

iEvent* iPostEventList::reverse(iEvent* head)
{
    iEvent* result = IX_NULLPTR;
    while (head) {
        iEvent* next = head->m_next;
        head->m_next = result;
        result = head;
        head = next;
    }
    return result;
}

bool iPostEventList::pushChain(iEvent* events)
{
    if (!events)
        return false;

    // take() returns oldest first. Publish the entire batch in stack order,
    // changing only its tail on retries. A single post needs no reversal.
    iEvent* tail = events;
    iEvent* first = events->m_next ? reverse(events) : events;
    for (;;) {
        iEvent* head = m_intake.load();
        tail->m_next = head;
        if (m_intake.testAndSet(head, first))
            break;
    }

    // Publish before testing canWait. The consumer rechecks the intake after
    // arming it, so an active batch only needs a load here.
    return m_owner->canWait.value() && m_owner->canWait.testAndSet(1, 0);
}

bool iPostEventList::higherPriority(const iEvent* a, const iEvent* b)
{
    return a->m_priority > b->m_priority;
}

void iPostEventList::drain()
{
    if (intakeEmpty())
        return;

    List batch;
    bool sorted = true;
    iEvent* ordered = reverse(m_intake.exchange(IX_NULLPTR));
    while (IX_NULLPTR != ordered) {
        iEvent* event = ordered;
        ordered = event->m_next;
        event->m_next = IX_NULLPTR;

        if (!batch.empty() && higherPriority(event, batch.back()))
            sorted = false;
        batch.push_back(event);
    }

    if (suffixBegin() != m_queued.end() && higherPriority(batch.front(), m_queued.back()))
        sorted = false;
    m_queued.splice(m_queued.end(), batch);
    if (!sorted)
        sortSuffix();
}

// Stable, so equal priorities keep posting order. Nodes are relinked in place:
// the protected prefix and every frame's cursor stay valid.
void iPostEventList::sortSuffix()
{
    List suffix;
    suffix.splice(suffix.end(), m_queued, suffixBegin(), m_queued.end());
    suffix.sort(higherPriority);
    m_queued.splice(m_queued.end(), suffix);
}

iPostEventList::DispatchFrame::DispatchFrame(iPostEventList& queue)
    : m_queue(queue)
    , m_previousLast(queue.m_protectedLast)
    , m_next(queue.m_queued.end())
{
    // A migrated batch is linked only after all affinities are installed.
    // Acquiring the intake is sufficient, even on an already running target.
    m_queue.drain();
    if (!m_queue.m_queued.empty()) {
        m_queue.m_protectedLast = std::prev(m_queue.m_queued.end());
        m_next = m_queue.m_queued.begin();
    }
}

iPostEventList::DispatchFrame::~DispatchFrame()
{
    m_queue.m_protectedLast = m_previousLast;
    m_queue.sweep();
}

iEvent* iPostEventList::DispatchFrame::next(iObject* receiver, int eventType)
{
    while (m_next != m_queue.m_queued.end()) {
        iterator current = m_next;
        m_next = (current == m_queue.m_protectedLast) ? m_queue.m_queued.end() : std::next(current);
        iEvent*& slot = *current;
        iEvent* event = slot;
        if (!event || (receiver && event->m_receiver != receiver)
            || (eventType && eventType != event->type()))
            continue;

        if (event->type() == iEvent::DeferredDelete) {
            const iDeferredDeleteEvent* deletion = static_cast<iDeferredDeleteEvent*>(event);
            const iThreadData* owner = m_queue.m_owner;
            const int posted = deletion->loopLevel() + deletion->scopeLevel();
            const int currentDepth = owner->loopLevel + owner->scopeLevel;
            // Leave blocked deletions in place. An explicit flush may also
            // deliver at the same depth; a normal pass must wait for unwinding.
            if (!deferredDeleteReady(posted, !deletion->loopLevel(), owner->loopLevel, currentDepth)
                && !(eventType == iEvent::DeferredDelete && posted == currentDepth))
                continue;
        }

        // Retire before calling out: a nested frame must not see this event again.
        slot = IX_NULLPTR;
        return event;
    }
    return IX_NULLPTR;
}

iEvent* iPostEventList::take(ReceiverPredicate match, const void* ctx)
{
    if (!match)
        return IX_NULLPTR;
    drain();
    return sweep(match, ctx);
}

// Both dispatch and take() change the set of pending events. Rebuild the wait
// predicate from survivors in the same pass that removes the consumed slots.
iEvent* iPostEventList::sweep(ReceiverPredicate match, const void* ctx)
{
    iEvent* head = IX_NULLPTR;
    iEvent** tail = &head;
    const iEvent* previous = IX_NULLPTR;
    bool sorted = true;
    bool canWait = true;
    m_maxDeferredLevel = 0;
    m_hasZeroLevelDeferred = false;

    bool protectedSlot = (m_protectedLast != m_queued.end());
    for (iterator it = m_queued.begin(); it != m_queued.end(); ) {
        const bool isProtected = protectedSlot;
        if (isProtected && it == m_protectedLast)
            protectedSlot = false;

        iEvent* event = *it;
        if (event && match && match(event->m_receiver, ctx)) {
            // Keep delivery order for cancellation and for pushChain() on migration.
            event->m_next = IX_NULLPTR;
            *tail = event;
            tail = &event->m_next;
            *it = IX_NULLPTR;
            event = IX_NULLPTR;
        }

        if (!event) {
            if (isProtected)
                ++it;
            else
                it = m_queued.erase(it);
            continue;
        }

        if (!isProtected) {
            if (previous && higherPriority(event, previous))
                sorted = false;
            previous = event;
        }

        if (event->type() == iEvent::DeferredDelete) {
            const iDeferredDeleteEvent* deletion = static_cast<iDeferredDeleteEvent*>(event);
            m_maxDeferredLevel = std::max(m_maxDeferredLevel, deletion->loopLevel() + deletion->scopeLevel());
            m_hasZeroLevelDeferred |= deletion->loopLevel() == 0;
        } else {
            canWait = false;
        }
        ++it;
    }

    // A frame releases its prefix in front of what nested drains appended.
    // Each part is sorted, their join may not be.
    if (!sorted)
        sortSuffix();

    // Never take an already armed wakeup from a publisher: take() can run
    // after the dispatcher has decided to sleep. Only an active consumer
    // needs to rearm and check for a post that saw the old zero.
    if (canWait && !m_owner->canWait.value()) {
        m_owner->canWait = 1;
        if (!intakeEmpty())
            m_owner->canWait = 0;
    }

    return head;
}

bool iThreadData::deref()
{
    // to void recursive
    if (m_ref.value() <= 0)
        return true;

    if (!m_ref.deref()) {
        delete this;
        return false;
    }

    return true;
}

iThread* iThread::currentThread()
{
    iThreadData *data = iThreadData::current();
    IX_ASSERT(data != IX_NULLPTR);
    return data->thread;
}

iEventDispatcher* iThread::eventDispatcher() const
{
    return m_data->dispatcher.load();
}

bool iThread::wait(long time)
{
    const iDeadlineTimer deadline(time < 0 ? -1 : time);
    iMutex::ScopedLock lock(m_mutex);

    if (iThreadData::current(false) == m_data) {
        ilog_warn("Thread tried to wait on itself");
        return false;
    }

    if (m_finished || !m_running)
        return true;

    while (m_running) {
        const xint64 remaining = deadline.remainingTime();
        if (remaining == 0)
            return false;
        if (m_doneCond.wait(m_mutex, static_cast<long>(remaining)) != 0 && m_running)
            return false;
    }
    return true;
}

iThread::iThread(iObject *parent)
    : iObject(IX_NULLPTR)
    , m_running(false)
    , m_finished(false)
    , m_isInFinish(false)
    , m_exited(false)
    , m_returnCode(-1)
    , m_stackSize(0)
    , m_priority(InheritPriority)
    , m_data(new iThreadData())
    , m_impl(IX_NULLPTR)
{
    IX_COMPILER_VERIFY(sizeof(iThreadImpl) <= sizeof(__pad));
    m_impl = new (__pad) iThreadImpl(this);

    m_data->thread = this;
    moveToThread(this);
    setParent(parent);
}

iThread::iThread(iThreadData* data, iObject *parent)
    : iObject(IX_NULLPTR)
    , m_running(false)
    , m_finished(false)
    , m_isInFinish(false)
    , m_exited(false)
    , m_returnCode(-1)
    , m_stackSize(0)
    , m_priority(InheritPriority)
    , m_data(data)
    , m_impl(IX_NULLPTR)
{
    IX_COMPILER_VERIFY(sizeof(iThreadImpl) <= sizeof(__pad));
    m_impl = new (__pad) iThreadImpl(this);

    if (!data)
        m_data = new iThreadData();

    m_running = m_data->isAdopted;
    if (m_running) {
        iMutex::ScopedLock lock(m_data->ownership);
        m_data->ownerStarted();
    }
    m_data->thread = this;
    moveToThread(this);
    setParent(parent);
}

iThread::~iThread()
{
    iMutex::ScopedLock lock(m_mutex);
    if (m_isInFinish) {
        m_mutex.unlock();
        wait();
        m_mutex.lock();
    }

    // The native thread still dereferences this object after run() returns.
    IX_ASSERT_X(!m_running || m_finished || m_data->isAdopted,
                "iThread destroyed while thread is still running");

    m_data->thread = IX_NULLPTR;
    if (m_impl) {
        // Since we used placement new on __pad, we must manually call the destructor
        // and NOT use 'delete', which would attempt to free stack memory.
        m_impl->~iThreadImpl();
        m_impl = IX_NULLPTR;
    }

    m_data->deref();
}

xintptr iThread::threadHd() const
{
    return m_data->threadHd;
}

void iThread::setPriority(Priority priority)
{
    iMutex::ScopedLock lock(m_mutex);
    if (!m_running) {
        ilog_warn("Cannot set priority, thread is not running");
        return;
    }
    m_priority = priority;
    m_impl->setPriority();
}

iThread::Priority iThread::priority() const
{
    iMutex::ScopedLock lock(m_mutex);
    return m_priority;
}

bool iThread::isFinished() const
{
    iMutex::ScopedLock lock(m_mutex);
    return m_finished || m_isInFinish;

}

bool iThread::isRunning() const
{
    iMutex::ScopedLock lock(m_mutex);
    return m_running && !m_isInFinish;
}

void iThread::setStackSize(uint stackSize)
{
    iMutex::ScopedLock lock(m_mutex);
    IX_ASSERT(!m_running);
    m_stackSize = stackSize;
}

uint iThread::stackSize() const
{
    iMutex::ScopedLock lock(m_mutex);
    return m_stackSize;
}

void iThread::exit(int retCode)
{
    iMutex::ScopedLock _lockThis(m_mutex);
    m_exited = true;
    m_returnCode = retCode;
    m_data->quitNow = true;

    iMutex::ScopedLock  _lockData(m_data->loopLock);
    for (std::list<iEventLoop *>::iterator it = m_data->eventLoops.begin(); it != m_data->eventLoops.end(); ++it) {
        iEventLoop* eventLoop = *it;
        eventLoop->exit(retCode);
    }
}

bool iThread::event(iEvent *e)
{
    if (e->type() == iEvent::Quit) {
        exit();
        return true;
    }

    return iObject::event(e);
}

void iThread::start(Priority pri)
{
    iMutex::ScopedLock lock(m_mutex);

    if (m_isInFinish)
        m_doneCond.wait(m_mutex, -1);

    if (m_running)
        return;

    // Serialize with adoption. The entry point takes m_mutex before running,
    // so a failed native start never closes adoption admission.
    iMutex::ScopedLock ownership(m_data->ownership);
    m_running = true;
    m_finished = false;
    m_returnCode = 0;
    m_exited = false;
    m_priority = pri;

    if (m_impl->start()) {
        m_data->ownerStarted();
    } else {
        ilog_warn("Thread creation error");
        m_running = false;
        m_finished = false;
        m_data->threadHd = (xintptr)IX_NULLPTR;
    }
}

int iThread::exec()
{
    iMutex::ScopedLock lock(m_mutex);
    m_data->quitNow = false;
    if (m_exited) {
        m_exited = false;
        return m_returnCode;
    }
    lock.unlock();

    iEventLoop loop;
    int returnCode = loop.exec();

    lock.relock();
    m_exited = false;
    m_returnCode = -1;

    return returnCode;
}

void iThread::run()
{
    exec();
}

} // namespace iShell
