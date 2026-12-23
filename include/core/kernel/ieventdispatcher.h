/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ieventdispatcher.h
/// @brief   an abstract base class responsible for managing and dispatching events
/// @details handles timer events, manages event sources, and dispatches events to objects
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IEVENTDISPATCHER_H
#define IEVENTDISPATCHER_H

#include <climits>
#include <core/kernel/ipoll.h>
#include <core/kernel/ieventloop.h>

namespace iShell {

class iObject;
class iThread;
class iEventSource;

class IX_CORE_EXPORT iEventDispatcher : public iObject
{
    IX_OBJECT(iEventDispatcher)
public:
    explicit iEventDispatcher(iObject* parent = IX_NULLPTR);
    virtual ~iEventDispatcher();

    static iEventDispatcher *instance(iThread *thread = IX_NULLPTR);

    virtual bool processEvents(iEventLoop::ProcessEventsFlags flags, int maxPriority = INT_MAX) = 0;

    virtual xint64 remainingTimeNSecs(int timerId) = 0;

    virtual void wakeUp() = 0;
    virtual void interrupt() = 0;

    virtual void startingUp();
    virtual void closingDown();

protected:
    // Schedule for the timers of iObject, which owns their ids and parameters.
    // Called on the owner thread only; iObject checks that.
    virtual void registerTimer(int timerId, xint64 interval, TimerType timerType, iObject *object, xintptr userdata) = 0;
    virtual void unregisterTimer(int timerId) = 0;
    virtual void unregisterTimers(iObject *object) = 0;

    virtual int addEventSource(iEventSource* source) = 0;
    virtual int removeEventSource(iEventSource* source) = 0;
    virtual int addPoll(iPollFD* fd, iEventSource* source) = 0;
    virtual int removePoll(iPollFD* fd, iEventSource* source) = 0;
    virtual int updatePoll(iPollFD* fd, iEventSource* source) = 0;

private:
    friend class iObject;
    friend class iEventSource;
    IX_DISABLE_COPY(iEventDispatcher)
};

} // namespace iShell

#endif // IEVENTDISPATCHER_H
