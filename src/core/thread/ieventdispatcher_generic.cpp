/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ieventdispatcher_generic.cpp
/// @brief   a implementation for all platform
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <limits>       // std::numeric_limits

#include "core/kernel/icoreapplication.h"
#include "core/kernel/ieventsource.h"
#include "core/thread/iwakeup.h"
#include "core/thread/ithread.h"
#include "core/io/ilog.h"
#include "core/kernel/ipoll.h"

#include "kernel/itimerinfo.h"
#include "thread/ieventdispatcher_generic.h"
#include "thread/ithread_p.h"

#define ILOG_TAG "ix_core"

namespace iShell {

class iPostEventSource : public iEventSource
{
public:
    iPostEventSource(int priority)
        : iEventSource(iLatin1StringView("iPostEventSource"), priority)
        , serialNumber(1)
        , lastSerialNumber(0) {}

    virtual bool prepare(xint64 *) IX_OVERRIDE
    {
        iThreadData *data = iThreadData::current();
        if (!data)
            return false;

        const bool canWait = data->canWaitLocked();
        return ((!canWait) || (serialNumber.value() != lastSerialNumber));
    }

    virtual bool check() IX_OVERRIDE
    {
        return prepare(IX_NULLPTR);
    }

    virtual bool dispatch() IX_OVERRIDE
    {
        lastSerialNumber = serialNumber.value();
        iCoreApplication::dispatchPostedEvents(IX_NULLPTR, 0);
        return true;
    }

    iAtomicCounter<int> serialNumber;
    int lastSerialNumber;
};

class iTimerEventSource : public iEventSource
{
public:
    iTimerEventSource(int priority) : iEventSource(iLatin1StringView("iTimerEventSource"), priority) {}

    virtual bool prepare(xint64 *timeout) IX_OVERRIDE
    {
        xint64 __dummy_timeout = -1;
        if (timerList.timerWait(__dummy_timeout)) {
            *timeout = __dummy_timeout;
        } else {
            *timeout = -1;
        }

        return (*timeout == 0);
    }

    virtual bool check() IX_OVERRIDE
    {
        timerList.updateCurrentTime();
        return timerList.existTimeout();
    }

    virtual bool dispatch() IX_OVERRIDE
    {
        timerList.activateTimers();
        return true;
    }

    iTimerInfoList timerList;
};


iEventDispatcher_generic::iEventDispatcher_generic(iObject *parent)
    : iEventDispatcher(parent)
    , m_inCheckOrPrepare(0)
    , m_sourceCount(0)
    , m_interrupted(0)
    , m_postSource(IX_NULLPTR)
    , m_timerSource(IX_NULLPTR)
{
    m_wakeup.getPollfd(&m_wakeUpRec);
    addPoll(&m_wakeUpRec, IX_NULLPTR);

    m_postSource = new iPostEventSource(IX_PRIORITY_DEFAULT);
    m_postSource->attach(this);

    m_timerSource = new iTimerEventSource(IX_PRIORITY_DEFAULT);
    m_timerSource->attach(this);
}

iEventDispatcher_generic::~iEventDispatcher_generic()
{
    m_timerSource->detach();
    m_timerSource->deref();
    m_timerSource = IX_NULLPTR;

    m_postSource->detach();
    m_postSource->deref();
    m_postSource = IX_NULLPTR;

    std::map<int, SourceBucket>::iterator mapIt;
    for (mapIt = m_sources.begin(); mapIt != m_sources.end(); ++mapIt) {
        SourceBucket& bucket = mapIt->second;

        while (!bucket.regularSources.empty()) {
            iEventSource* source = bucket.regularSources.front();
            if (IX_NULLPTR == source) {
                bucket.regularSources.pop_front();
                continue;
            }
            int result = source->detach();
            IX_ASSERT(result == 0);
            (void) result;
        }

        while (!bucket.fdSources.empty()) {
            iEventSource* source = bucket.fdSources.front();
            if (IX_NULLPTR == source) {
                bucket.fdSources.pop_front();
                continue;
            }
            int result = source->detach();
            IX_ASSERT(result == 0);
            (void) result;
        }
    }

    m_sourceCount = 0;
}

void iEventDispatcher_generic::wakeUp()
{
    ++m_postSource->serialNumber;
    m_wakeup.signal();
}

void iEventDispatcher_generic::interrupt()
{
    m_interrupted = 1;
    wakeUp();
}

bool iEventDispatcher_generic::processEvents(iEventLoop::ProcessEventsFlags flags, int maxPriority)
{
    if (m_inCheckOrPrepare) {
        ilog_warn("called recursively from within a source's check() or prepare() member.");
        return false;
    }

    const auto takeInterrupt = [this] {
        return m_interrupted.value() && m_interrupted.testAndSet(1, 0);
    };
    const bool canWait = (flags & iEventLoop::WaitForMoreEvents);
    if (takeInterrupt() && canWait)
        return false;

    for (;;) {
        const bool dispatched = eventIterate(canWait, maxPriority);
        // Consume an interrupt even when the same poll also delivered events.
        if (takeInterrupt() || dispatched || !canWait)
            return dispatched;
    }
}

void iEventDispatcher_generic::registerTimer(int timerId, xint64 interval, TimerType timerType, iObject *object, xintptr userdata)
{ m_timerSource->timerList.registerTimer(timerId, interval, timerType, object, userdata); }

void iEventDispatcher_generic::unregisterTimer(int timerId)
{ m_timerSource->timerList.unregisterTimer(timerId); }

void iEventDispatcher_generic::unregisterTimers(iObject *object)
{ m_timerSource->timerList.unregisterTimers(object); }

std::list<iTimerInfoList::TimerInfo> iEventDispatcher_generic::registeredTimers(iObject *object) const
{
    if (!object) {
        ilog_warn("invalid argument");
        return std::list<iTimerInfoList::TimerInfo>();
    }

    return m_timerSource->timerList.registeredTimers(object);
}

xint64 iEventDispatcher_generic::remainingTimeNSecs(int timerId)
{
    if (timerId <= 0) {
        ilog_warn("invalid timer id");
        return -1;
    }

    return m_timerSource->timerList.timerRemainingTime(timerId);
}

int iEventDispatcher_generic::addEventSource(iEventSource* source)
{
    if (thread() != iThread::currentThread()) {
        ilog_warn("source ", source->name(), " cannot be added from another thread");
        return -1;
    }

    source->ref();
    SourceBucket& bucket = m_sources[source->priority()];
    if ((source->flags() & IX_EVENT_SOURCE_DEFAULT_MASK) == IX_EVENT_SOURCE_DEFAULT_MASK)
        bucket.fdSources.push_back(source);
    else
        bucket.regularSources.push_back(source);
    ++m_sourceCount;
    return 0;
}

static bool unlinkSource(std::list<iEventSource*>& list, iEventSource* source, bool keepSlot)
{
    for (std::list<iEventSource*>::iterator it = list.begin(); it != list.end(); ++it) {
        if ((*it) != source)
            continue;

        if (keepSlot)
            *it = IX_NULLPTR;
        else
            list.erase(it);
        return true;
    }
    return false;
}

int iEventDispatcher_generic::removeEventSource(iEventSource* source)
{
    if (thread() != iThread::currentThread()) {
        ilog_warn("source ", source->name(), " cannot be removed from another thread");
        return -1;
    }

    std::map<int, SourceBucket>::iterator it;
    it = m_sources.find(source->priority());
    if (it == m_sources.end()) {
        return -1;
    }

    // A newly attached fd-only source stays in regularSources until eventCheck() moves it out.
    SourceBucket& bucket = it->second;
    if (unlinkSource(bucket.regularSources, source, m_inCheckOrPrepare > 0)
        || unlinkSource(bucket.fdSources, source, false)) {
        --m_sourceCount;
        source->deref();
    }

    IX_ASSERT(m_sourceCount >= 0);
    return 0;
}

int iEventDispatcher_generic::addPoll(iPollFD* fd, iEventSource* source)
{
    IX_ASSERT(fd);
    if (thread() != iThread::currentThread()) {
        ilog_warn("fd cannot be added from another thread");
        return -1;
    }

    return m_poller.addFd(fd, source);
}

int iEventDispatcher_generic::removePoll(iPollFD* fd, iEventSource* source)
{
    if (thread() != iThread::currentThread()) {
        ilog_warn("fd cannot be removed from another thread");
        return -1;
    }

    return m_poller.removeFd(fd, source);
}

int iEventDispatcher_generic::updatePoll(iPollFD* fd, iEventSource* source)
{
    if (thread() != iThread::currentThread()) {
        ilog_warn("fd cannot be updated from another thread");
        return -1;
    }

    return m_poller.updateFd(fd, source);
}

void iEventDispatcher_generic::eventPrepare(xint64* timeout, PollContext* pollCtx)
{
    /* Prepare non-fd-only sources */
    xint64 current_timeout = -1;

    std::map<int, SourceBucket>::iterator mapIt;
    for (mapIt = m_sources.begin(); mapIt != m_sources.end(); ++mapIt) {
        const int bucket_priority = mapIt->first;

        if (bucket_priority > pollCtx->maxPriority)
            break;

        std::list<iEventSource*>& list = mapIt->second.regularSources;

        std::list<iEventSource*>::iterator listIt;
        for (listIt = list.begin(); listIt != list.end();) {
            iEventSource* source = *listIt;
            if (IX_NULLPTR == source) {
                listIt = list.erase(listIt);
                continue;
            }
            ++listIt;
            source->ref();
            // Still ready from an earlier outranked round or an outer loop's batch: queue it here too.
            bool ready = (source->flags() & IX_EVENT_SOURCE_READY) != 0;
            xint64 sourceTimeout = -1;

            if (!ready && !(source->flags() & IX_EVENT_SOURCE_DEFAULT_PREPARE)) {
                ++m_inCheckOrPrepare;
                ready = source->detectablePrepare(&sourceTimeout);
                --m_inCheckOrPrepare;
            }

            if (source->dispatcher() != this) {
                source->deref();
                continue;
            }
            if (ready || (source->flags() & IX_EVENT_SOURCE_READY)) {
                addCandidate(source, pollCtx);
                current_timeout = 0;
            }
            source->deref();

            if (sourceTimeout < 0)
                continue;

            if (current_timeout < 0) {
                current_timeout = sourceTimeout;
            } else {
                current_timeout = std::min(current_timeout, sourceTimeout);
            }
        }
    }

    *timeout = pollCtx->pendingDispatches->empty() ? current_timeout : 0;
}

void iEventDispatcher_generic::eventCheck(PollContext* pollCtx)
{
    if (m_wakeUpRec.pfd.revents) {
        m_wakeup.acknowledge();
    }

    std::map<int, SourceBucket>::iterator mapIt;
    for (mapIt = m_sources.begin(); mapIt != m_sources.end(); ++mapIt) {
        const int bucket_priority = mapIt->first;

        if (bucket_priority > pollCtx->maxPriority)
            break;

        std::list<iEventSource*>& list = mapIt->second.regularSources;
        std::list<iEventSource*>::iterator listIt;
        for (listIt = list.begin(); listIt != list.end();) {
            iEventSource* source = *listIt;
            if (IX_NULLPTR == source) {
                listIt = list.erase(listIt);
                continue;
            }
            std::list<iEventSource*>::iterator cur = listIt++;
            if ((source->flags() & IX_EVENT_SOURCE_DEFAULT_MASK) == IX_EVENT_SOURCE_DEFAULT_MASK) {
                mapIt->second.fdSources.splice(mapIt->second.fdSources.end(), list, cur);
                continue;
            }
            if (source->flags() & IX_EVENT_SOURCE_READY)
                continue;

            source->ref();
            ++m_inCheckOrPrepare;
            bool result = source->detectableCheck();
            --m_inCheckOrPrepare;

            if ((source->dispatcher() == this) && result)
                addCandidate(source, pollCtx);

            // Neither prepare() nor check() is overridden: from now on only its fds make it ready.
            if ((*cur == source) && ((source->flags() & IX_EVENT_SOURCE_DEFAULT_MASK) == IX_EVENT_SOURCE_DEFAULT_MASK))
                mapIt->second.fdSources.splice(mapIt->second.fdSources.end(), list, cur);

            source->deref();
        }
    }
}

bool iEventDispatcher_generic::eventDispatch(PollContext* pollCtx)
{
    std::vector<iEventSource *>* pendingDispatches = pollCtx->pendingDispatches;
    IX_ASSERT(pendingDispatches);
    bool dispatched = false;
    const int maxPriority = pollCtx->maxPriority;
    std::vector<iEventSource*>::const_iterator it;

    for (it = pendingDispatches->begin(); it != pendingDispatches->end(); ++it) {
        bool need_deattch = false;
        iEventSource* source = *it;

        // Listed twice, detached, or already dispatched by a nested loop.
        if (source->dispatcher() != this || !(source->flags() & IX_EVENT_SOURCE_READY)) {
            source->deref();
            continue;
        }

        // Outranked by a higher-priority source: pure fd sources are re-polled next round,
        // while regular sources keep READY so one-shot prepare/check readiness is not lost.
        if (source->priority() > maxPriority) {
            if ((source->flags() & IX_EVENT_SOURCE_DEFAULT_MASK) == IX_EVENT_SOURCE_DEFAULT_MASK)
                source->setFlags(source->flags() & ~IX_EVENT_SOURCE_READY);
            source->deref();
            continue;
        }

        source->setFlags(source->flags() & ~IX_EVENT_SOURCE_READY);
        need_deattch = !source->detectableDispatch();
        dispatched = true;

        /* Note: this depends on the fact that we can't switch
         * sources from one main context to another */
        if (need_deattch)
            source->detach();

        source->deref();
    }

    return dispatched;
}

static void disablePollFd(iPollFD* fd, void* userdata)
{
    static_cast<iPoller*>(userdata)->disableFd(fd);
}

static void enablePollFd(iPollFD* fd, void* userdata)
{
    static_cast<iPoller*>(userdata)->enableFd(fd);
}

void iEventDispatcher_generic::addCandidate(iEventSource* source, PollContext* ctx)
{
    const int prio = source->priority();
    if (prio > ctx->maxPriority)
        return;

    ctx->maxPriority = prio;
    source->setFlags(source->flags() | IX_EVENT_SOURCE_READY);
    if (!ctx->pendingDispatches->empty() && ctx->pendingDispatches->back() == source)
        return;

    source->ref();
    ctx->pendingDispatches->push_back(source);
}

void iEventDispatcher_generic::collectReadyFd(iPollFD* fd, void* userdata, void* context)
{
    // userdata is the owning source; the dispatcher's own wakeup fd has none.
    if (IX_NULLPTR == userdata)
        return;

    iEventSource* source = static_cast<iEventSource*>(userdata);
    if ((source->flags() & IX_EVENT_SOURCE_DEFAULT_MASK) != IX_EVENT_SOURCE_DEFAULT_MASK)
        return;

    if ((fd->pfd.revents & (fd->pfd.events | IX_IO_ERR | IX_IO_HUP)) == 0)
        return;

    addCandidate(source, static_cast<PollContext*>(context));
}

void iEventDispatcher_generic::forEachPollAbove(int priority, void (*fn)(iPollFD*, void*), void* userdata)
{
    if (priority >= std::numeric_limits<int>::max())
        return;

    std::map<int, SourceBucket>::reverse_iterator it = m_sources.rbegin();
    std::map<int, SourceBucket>::reverse_iterator rend = m_sources.rend();
    for (; it != rend && it->first > priority; ++it) {
        SourceBucket& bucket = it->second;
        for (std::list<iEventSource*>::iterator src = bucket.regularSources.begin(); src != bucket.regularSources.end(); ++src) {
            if (*src) (*src)->pollIterate(fn, userdata);
        }
        for (std::list<iEventSource*>::iterator src = bucket.fdSources.begin(); src != bucket.fdSources.end(); ++src) {
            if (*src) (*src)->pollIterate(fn, userdata);
        }
    }
}

bool iEventDispatcher_generic::eventIterate(bool block, int maxPriority)
{
    xint64 timeout = -1;

    std::vector<iEventSource *> pendingDispatches;
    m_pendingDispatches.swap(pendingDispatches);
    pendingDispatches.clear();

    if (pendingDispatches.capacity() < (size_t)m_sourceCount) {
        pendingDispatches.reserve(m_sourceCount + 4);
    }

    PollContext pollCtx;
    pollCtx.pendingDispatches = &pendingDispatches;
    pollCtx.maxPriority = maxPriority;

    eventPrepare(&timeout, &pollCtx);

    if (!block)
        timeout = 0;

    // Without a limit from the caller, addCandidate() and eventCheck() already stop at the best
    // ready level, so fds only need masking when the caller asked for one.
    const bool masked = (maxPriority < std::numeric_limits<int>::max());
    const int maskPriority = pollCtx.maxPriority;
    if (masked)
        forEachPollAbove(maskPriority, disablePollFd, &m_poller);
    xint32 ret = m_poller.wait(timeout, collectReadyFd, &pollCtx);
    if (masked)
        forEachPollAbove(maskPriority, enablePollFd, &m_poller);
    if (ret < 0)
        ilog_warn("poll error:", ret);

    eventCheck(&pollCtx);
    const bool dispatched = eventDispatch(&pollCtx);

    pendingDispatches.clear();
    m_pendingDispatches.swap(pendingDispatches);
    return dispatched;
}

} // namespace iShell
