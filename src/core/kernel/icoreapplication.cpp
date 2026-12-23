/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    icoreapplication.cpp
/// @brief   central class for managing the lifecycle and event handling of an application
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <memory>
#include <core/thread/iatomiccounter.h>
#include <core/thread/iatomicpointer.h>
#include "core/kernel/ieventdispatcher.h"
#include "core/kernel/icoreapplication.h"
#include "core/kernel/ieventloop.h"
#include "core/thread/ithread.h"
#include "core/kernel/ievent.h"
#include "core/io/imemtrap.h"
#include "thread/ithread_p.h"
#include "core/io/ilog.h"

#if defined(IX_OS_WIN)
#include <windows.h>

#include "thread/ieventdispatcher_generic.h"
#elif defined(IX_OS_UNIX)
#include <unistd.h>
#include <sys/types.h>

#include "thread/ieventdispatcher_generic.h"
#ifdef IBUILD_HAVE_GLIB
#include "thread/ieventdispatcher_glib.h"
#endif
#else
#error "What system is this?"
#endif

#define ILOG_TAG "ix_core"

namespace iShell {

// class iMemoryPool {};

iCoreApplication* iCoreApplication::s_self = IX_NULLPTR;

iCoreApplication::iCoreApplication(int argc, char** argv)
    : m_aboutToQuitEmitted(false)
    , m_argc(argc)
    , m_argv(argv)
{
    static const char *const empty = "";
    if (argc == 0 || argv == IX_NULLPTR) {
        argc = 0;
        argv = const_cast<char **>(&empty);
    }
    s_self = this;
    init();
}

iCoreApplication::~iCoreApplication()
{
    dispatchPostedEvents(IX_NULLPTR, iEvent::DeferredDelete);
    m_threadData->destroyDispatcher();
    dispatchPostedEvents(IX_NULLPTR, iEvent::DeferredDelete);

    s_self = IX_NULLPTR;
}

void iCoreApplication::init()
{
    iMemTrap::install();

    iEventDispatcher* dispatcher;
    dispatcher = m_threadData->dispatcher.load();
    bool needStarting = false;
    if (IX_NULLPTR == dispatcher) {
        dispatcher = doCreateEventDispatcher();
        needStarting = true;
    }

    m_threadData->dispatcher = dispatcher;

    if (needStarting && IX_NULLPTR != dispatcher)
        dispatcher->startingUp();

}

std::list<iString> iCoreApplication::arguments()
{
    std::list<iString> list;

    if (!s_self) {
        ilog_warn("iCoreApplication::arguments: Please instantiate the iCoreApplication object first");
        return list;
    }

    const int ac = s_self->m_argc;
    char ** const av = s_self->m_argv;

    for (int a = 0; a < ac; ++a) {
        list.push_back(iString::fromLocal8Bit(iByteArray(av[a])));
    }

    return list;
}

bool iCoreApplication::event(iEvent* e)
{
    if (e->type() == iEvent::Quit) {
        exit();
        return true;
    }

    return iObject::event(e);
}

bool iCoreApplication::notify(iObject* receiver, iEvent* event)
{
    return doNotify(receiver, event);
}

iEventDispatcher* iCoreApplication::eventDispatcher() const
{
    return m_threadData->dispatcher.load();
}

iEventDispatcher* iCoreApplication::createEventDispatcher()
{
    iCoreApplication* app = instance();
    if (!app) {
        ilog_warn("no application");
        return IX_NULLPTR;
    }

    return app->doCreateEventDispatcher();
}

iEventDispatcher* iCoreApplication::doCreateEventDispatcher() const
{
    iEventDispatcher* dispatcher = IX_NULLPTR;

    #if 0 // ifdef IBUILD_HAVE_GLIB
    dispatcher = new iEventDispatcher_Glib();
    #else
    dispatcher = new iEventDispatcher_generic();
    #endif

    return dispatcher;
}

int iCoreApplication::exec()
{
    iThreadData *threadData = s_self->m_threadData;
    if (threadData != iThreadData::current()) {
        ilog_warn(s_self->objectName(), ": Must be called from the main thread");
        return -1;
    }
    if (!threadData->eventLoops.empty()) {
        ilog_warn(s_self->objectName(), ": The event loop is already running");
        return -1;
    }

    threadData->quitNow = false;
    iEventLoop eventLoop;
    int returnCode = eventLoop.exec();
    threadData->quitNow = false;

    if (s_self)
        s_self->execCleanup();

    return returnCode;
}


// Cleanup after eventLoop is done executing in iCoreApplication::exec().
// This is for use cases in which iCoreApplication is instantiated by a
// library and not by an application executable, for example, Active X
// servers.

void iCoreApplication::execCleanup()
{
    if (!m_aboutToQuitEmitted)
        IEMIT aboutToQuit();
    m_aboutToQuitEmitted = true;
    dispatchPostedEvents(IX_NULLPTR, iEvent::DeferredDelete);
}

void iCoreApplication::quit()
{
    exit(0);
}

void iCoreApplication::exit(int retCode)
{
    if (!s_self)
        return;

    iThreadData *data = s_self->m_threadData;
    data->quitNow = true;

    iMutex::ScopedLock _lock(data->loopLock);
    for (std::list<iEventLoop *>::iterator it = data->eventLoops.begin();
         it != data->eventLoops.end(); ++it) {
        iEventLoop* eventLoop = *it;
        eventLoop->exit(retCode);
    }
}

bool iCoreApplication::threadRequiresCoreApplication()
{
    iThreadData *data = iThreadData::current(false);
    if (!data)
        return true;    // default setting

    return data->requiresCoreApplication;
}

bool iCoreApplication::doNotify(iObject *receiver, iEvent *event)
{
    if (IX_NULLPTR == receiver) {                        // serious error
        ilog_warn("Unexpected null receiver");
        return true;
    }

    // deliver the event
    return receiver->event(event);
}

bool iCoreApplication::sendEvent(iObject *receiver, iEvent *event)
{
    if (!receiver || !event)
        return false;
    iThreadData::AffinityGuard::waitIfMoving(receiver);

    iThreadData* current = iThreadData::current();
    iScopedScopeLevelCounter scope(current);
    // Only the migration code posts an internal None. A public None is ordinary.
    if (event->m_internal && event->type() == iEvent::None) {
        receiver->reregisterTimers();
        return true;
    }

    if (!current->requiresCoreApplication)
        return doNotify(receiver, event);

    return s_self && s_self->notify(receiver, event);
}

void iCoreApplication::postEvent(iObject *receiver, iEvent *event, int priority)
{
    if (!receiver || !event) {
        ilog_warn("Cannot post a null event or post to a null receiver");
        delete event;
        return;
    }

    std::unique_ptr<iEvent> pending(event);
    if (event->type() == iEvent::DeferredDelete || event->type() == iEvent::Quit) {
        // Built-in atomic coalescing runs unconditionally (even on the first post
        // or without an application instance), independent of compressEvent().
        iAtomicCounter<xuint8>& flag = event->type() == iEvent::DeferredDelete
            ? receiver->m_deleteLaterCalled : receiver->m_quitCalled;
        if (flag.value() || !flag.testAndSet(0, 1))
            return;
    } else if (s_self && receiver->m_postedEvents && s_self->compressEvent(event, receiver)) {
        pending.release();
        return;
    }

    iThreadData* wakeTarget = IX_NULLPTR;
    do {
        iThreadData::AffinityGuard posting(receiver);
        iThreadData* data = posting.data;
        if (!data)
            return; // Closing. Destroy pending only after dropping the guard.

        if (event->type() == iEvent::DeferredDelete && data == iThreadData::current(false)) {
            // A foreign callback (e.g. GLib) inside exec() may have no
            // recorded scope. Keep deletion out of its nested processEvents().
            iDeferredDeleteEvent* deletion = static_cast<iDeferredDeleteEvent*>(event);
            deletion->ll = data->loopLevel;
            deletion->sl = data->scopeLevel;
            if (!deletion->sl && deletion->ll)
                deletion->sl = 1;
        }

        // A move can make a blocking call local between argument copy and publication.
        if (event->type() == iEvent::MetaCall && iThreadData::blockingCaller(event) == data)
            break;

        event->m_posted = true;
        event->m_internal = false;
        event->m_receiver = receiver;
        event->m_priority = priority;
        event->m_next = IX_NULLPTR;
        ++receiver->m_postedEvents;
        if (!data->postEventList.pushChain(pending.release()))
            return;
        data->ref();
        wakeTarget = data;
    } while (false);

    if (!wakeTarget) {
        pending.reset();
        ilog_warn("BlockingQueuedConnection cancelled: its receiver moved to the calling thread");
        return;
    }

    wakeTarget->wakeUpDispatcher();
    wakeTarget->deref();
}

void iCoreApplication::dispatchPostedEvents(iObject *receiver, int event_type)
{
    if (-1 == event_type) {
        // we were called by an obsolete event dispatcher.
        event_type = 0;
    }

    iThreadData* threadData = iThreadData::current();
    if (receiver) {
        if (receiver->m_threadData.load() != threadData) {
            ilog_warn("Cannot send posted events for objects in another thread");
            return;
        }
        // The new affinity can be visible just before its batch is linked.
        // A directed flush must wait before taking its intake snapshot.
        iThreadData::AffinityGuard::waitIfMoving(receiver);
        if (!receiver->m_postedEvents)
            return;
    }

    iPostEventList::DispatchFrame frame(threadData->postEventList);
    while (iEvent* e = frame.next(receiver, event_type)) {
        std::unique_ptr<iEvent> delivery(e);
        e->m_posted = false;
        iObject* r = e->m_receiver;
        --r->m_postedEvents;
        IX_ASSERT(r->m_postedEvents >= 0);
        if (e->type() == iEvent::Quit)
            r->m_quitCalled = 0;

        // Publication already established the owner for this slot.
        sendEvent(r, e);
    }
}

bool iCoreApplication::compressEvent(iEvent *, iObject *)
{
    return false;
}

xint64 iCoreApplication::applicationPid()
{
#if defined(IX_OS_WIN)
    return GetCurrentProcessId();
#elif defined(IX_OS_VXWORKS)
    return (xint64)taskIdCurrent;
#else
    return getpid();
#endif
}

void iCoreApplication::aboutToQuit() ISIGNAL(aboutToQuit)

} // namespace iShell
