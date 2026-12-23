/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    itimerinfo.h
/// @brief   timer subsystem utility class
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef ITIMERINFO_H
#define ITIMERINFO_H

#include <list>
#include <core/global/inamespace.h>
#include "thread/icacheallocator.h"

namespace iShell {

class iObject;

class iTimerInfoList
{
public:
    // internal timer info
    struct TimerInfo {
        int id;           // - timer identifier
        xintptr userdata; // - userdata
        TimerType timerType; // - timer type
        xint64 interval;     // - timer interval in nanoseconds
        xint64 timeout;  // - when to actually fire
        iObject *obj;     // - object to receive event
        TimerInfo **activateRef; // - ref from activateTimers

        TimerInfo() : id(0), userdata(0), timerType(PreciseTimer), interval(0), timeout(0), obj(IX_NULLPTR), activateRef(IX_NULLPTR) {}
    };

    iTimerInfoList();
    ~iTimerInfoList();

    xint64 updateCurrentTime();

    bool timerWait(xint64&);

    xint64 timerRemainingTime(int timerId);

    static int allocateTimerId();
    static void releaseTimerId(int timerId);

    // The list borrows ids: whoever allocated one releases it.
    void registerTimer(int timerId, xint64 interval, TimerType timerType, iObject *object, xintptr userdata);
    void unregisterTimer(int timerId);
    void unregisterTimers(iObject *object);
    std::list<TimerInfo> registeredTimers(iObject *object) const;

    int activateTimers();

    bool existTimeout();

private:
    // Pool the timer-list nodes through the project's lock-free cache allocator,
    // so arming/stopping a timer recycles a node instead of hitting the heap.
    typedef std::list<TimerInfo, iCacheAllocator<TimerInfo> > TimerContainer;

    TimerContainer::iterator timerPosition(xint64 timeout, TimerContainer::iterator front, TimerContainer::iterator back);
    TimerContainer::iterator eraseTimer(TimerContainer::iterator it);

    xint64 m_currentTime; // nanosecond

    // state variables used by activateTimers()
    TimerInfo m_firstTimerInfo;
    TimerContainer m_timers;
};

} // namespace iShell

#endif // ITIMERINFO_H
