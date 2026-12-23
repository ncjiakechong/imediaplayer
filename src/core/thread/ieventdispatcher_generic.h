/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ieventdispatcher_generic.h
/// @brief   a implementation for all platform
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IEVENTDISPATCHER_GENERIC_H
#define IEVENTDISPATCHER_GENERIC_H

#include <list>
#include <map>
#include <vector>
#include <core/kernel/ipoll.h>
#include <core/thread/iwakeup.h>
#include <core/thread/icondition.h>
#include <core/thread/iatomiccounter.h>
#include <core/kernel/ieventdispatcher.h>
#include "kernel/itimerinfo.h"

namespace iShell {

class iThreadData;
class iWakeup;
class iPostEventSource;
class iTimerEventSource;

class iEventDispatcher_generic : public iEventDispatcher
{
    IX_OBJECT(iEventDispatcher_generic)
public:
    iEventDispatcher_generic(iObject* parent = IX_NULLPTR);
    ~iEventDispatcher_generic();

    virtual bool processEvents(iEventLoop::ProcessEventsFlags flags, int maxPriority = INT_MAX) IX_OVERRIDE;

    std::list<iTimerInfoList::TimerInfo> registeredTimers(iObject *object) const;

    virtual xint64 remainingTimeNSecs(int timerId) IX_OVERRIDE;

    virtual void wakeUp() IX_OVERRIDE;
    virtual void interrupt() IX_OVERRIDE;

protected:
    virtual void registerTimer(int timerId, xint64 interval, TimerType timerType, iObject *object, xintptr userdata) IX_OVERRIDE;
    virtual void unregisterTimer(int timerId) IX_OVERRIDE;
    virtual void unregisterTimers(iObject *object) IX_OVERRIDE;

    virtual int addEventSource(iEventSource* source) IX_OVERRIDE;
    virtual int removeEventSource(iEventSource* source) IX_OVERRIDE;
    virtual int addPoll(iPollFD* fd, iEventSource* source) IX_OVERRIDE;
    virtual int removePoll(iPollFD* fd, iEventSource* source) IX_OVERRIDE;
    virtual int updatePoll(iPollFD* fd, iEventSource* source) IX_OVERRIDE;

private:
    struct PollContext {
        std::vector<iEventSource *>* pendingDispatches;
        int maxPriority;
    };

    struct SourceBucket {
        std::list<iEventSource*> regularSources;
        std::list<iEventSource*> fdSources;
    };

    bool eventIterate(bool block, int maxPriority);
    void forEachPollAbove(int priority, void (*fn)(iPollFD*, void*), void* userdata);
    void eventPrepare(xint64* timeout, PollContext* pollCtx);
    void eventCheck(PollContext* pollCtx);
    bool eventDispatch(PollContext* pollCtx);
    static void addCandidate(iEventSource* source, PollContext* ctx);
    static void collectReadyFd(iPollFD* fd, void* userdata, void* context);

    int m_inCheckOrPrepare;
    int m_sourceCount;
    iAtomicCounter<int> m_interrupted;

    iWakeup m_wakeup;
    iPollFD m_wakeUpRec;

    iPostEventSource* m_postSource;
    iTimerEventSource* m_timerSource;
    iPoller m_poller;

    std::vector<iEventSource *> m_pendingDispatches;
    std::map<int, SourceBucket> m_sources;
};

} // namespace iShell

#endif // IEVENTDISPATCHER_GENERIC_H
