/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    itimerinfo.cpp
/// @brief   timer subsystem utility class
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include "core/global/imacro.h"
#include "core/io/ilog.h"
#include "core/kernel/iobject.h"
#include "core/kernel/ievent.h"
#include "core/kernel/ideadlinetimer.h"
#include "core/kernel/icoreapplication.h"
#include "core/utils/ifreelist.h"

#include "kernel/itimerinfo.h"

#define ILOG_TAG "ix_core"

namespace iShell {

// IDs are process-wide so a timer can keep its ID when it changes threads.
struct iTimerIdFreeListConstants
{
    enum
    {
        InitialNextValue = 1,
        IndexMask = 0x0000ffff,
        SerialMask = static_cast<xuint32>(~IndexMask & ~0x80000000),
        SerialCounter = IndexMask + 1,
        MaxIndex = IndexMask,
        BlockCount = 6
    };

    static const int Sizes[BlockCount];
};

enum {
    Offset0 = 0x00000000,
    Offset1 = 0x00000040,
    Offset2 = 0x00000100,
    Offset3 = 0x00000800,
    Offset4 = 0x00001000,
    Offset5 = 0x00008000,

    Size0 = Offset1 - Offset0,
    Size1 = Offset2 - Offset1,
    Size2 = Offset3 - Offset2,
    Size3 = Offset4 - Offset3,
    Size4 = Offset5 - Offset4,
    Size5 = iTimerIdFreeListConstants::MaxIndex - Offset5
};

const int iTimerIdFreeListConstants::Sizes[iTimerIdFreeListConstants::BlockCount] = {
    Size0,
    Size1,
    Size2,
    Size3,
    Size4,
    Size5
};

typedef iFreeList<void, iTimerIdFreeListConstants> iTimerIdFreeList;
static iTimerIdFreeList timerIdFreeList;

int iTimerInfoList::allocateTimerId()
{ return timerIdFreeList.next(); }

void iTimerInfoList::releaseTimerId(int timerId)
{
    if (timerId > 0)
        timerIdFreeList.release(timerId);
}

static xint64 roundToSecs(xint64 interval)
{
    // The very coarse timer is based on full second precision, so we want to
    // round the interval to the closest second, rounding 500ms up to 1s.
    //
    // std::chrono::round() wouldn't work with all multiples of 500 because for the
    // middle point it would round to even:
    // value  round()  wanted
    // 500      0        1
    // 1500     2        2
    // 2500     2        3

    xint64 secs = interval / (1000LL * 1000LL * 1000LL) * (1000LL * 1000LL * 1000LL); // convert to seconds
    const xint64 frac = interval - secs;
    if (frac >= (500LL * 1000LL * 1000LL))
        secs += (1000LL * 1000LL * 1000LL); // add one second if the fraction is >= 500ms
    return secs;
}

iTimerInfoList::iTimerInfoList()
    : m_currentTime(0)
{}

iTimerInfoList::~iTimerInfoList()
{
    while (!m_timers.empty())
        eraseTimer(m_timers.begin());
}

xint64 iTimerInfoList::updateCurrentTime()
{
    m_currentTime = iDeadlineTimer::current(PreciseTimer).deadlineNSecs();
    return m_currentTime;
}

/*
  Returns the place, within [front, back), after every timer expiring no later than timeout, so
  that timers expiring together fire in the order they were set.
*/
iTimerInfoList::TimerContainer::iterator iTimerInfoList::timerPosition(xint64 timeout, TimerContainer::iterator front, TimerContainer::iterator back)
{
    // Most timers go next to one end: one set now for a usual interval after the others, one due
    // at once before them. A long timer waiting at the back, or one already due at the front, would
    // turn a search from the other end into a walk over every timer, so the place is looked for
    // from both ends at once: those before front expire no later than timeout, those from back on later.
    while (front != back) {
        if (timeout < front->timeout)
            return front;
        ++front;
        if (front == back)
            break;

        TimerContainer::iterator last = back;
        --last;
        if (!(timeout < last->timeout))
            return back;
        back = last;
    }
    return back;
}

static void calculateCoarseTimerTimeout(iTimerInfoList::TimerInfo &t, xint64 currentTime)
{
    // The coarse timer works like this:
    //  - interval under 40 ms: round to even
    //  - between 40 and 99 ms: round to multiple of 4
    //  - otherwise: try to wake up at a multiple of 25 ms, with a maximum error of 5%
    //
    // We try to wake up at the following second-fraction, in order of preference:
    //    0 ms
    //  500 ms
    //  250 ms or 750 ms
    //  200, 400, 600, 800 ms
    //  other multiples of 100
    //  other multiples of 50
    //  other multiples of 25
    //
    // The objective is to make most timers wake up at the same time, thereby reducing CPU wakeups.

    xint64 interval = xint64((t.interval + 999999LL) / (1000LL * 1000LL)); // convert to milliseconds
    xint64 timeout = xint64((t.timeout + 999999LL) / (1000LL * 1000LL)); // convert to milliseconds
    xint64 msec = xint64(timeout % 1000LL);
    xint64 timeoutInSecs = xint64(timeout / 1000LL);
    IX_ASSERT(interval >= 20);

    // Calculate how much we can round and still keep within 5% error
    xint64 absMaxRounding = interval / 20;

    if (interval < 100 && interval != 25 && interval != 50 && interval != 75) {
        // special mode for timers of less than 100 ms
        if (interval < 50) {
            // round to even
            // round towards multiples of 50 ms
            bool roundUp = (msec % 50) >= 25;
            msec >>= 1;
            msec |= uint(roundUp);
            msec <<= 1;
        } else {
            // round to multiple of 4
            // round towards multiples of 100 ms
            bool roundUp = (msec % 100) >= 50;
            msec >>= 2;
            msec |= uint(roundUp);
            msec <<= 2;
        }
    } else {
        xint64 min = std::max<xint64>(0, msec - absMaxRounding);
        xint64 max = std::min<xint64>(1000u, msec + absMaxRounding);

        // find the boundary that we want, according to the rules above
        // extra rules:
        // 1) whatever the interval, we'll take any round-to-the-second timeout
        if (min == 0) {
            msec = 0;
            goto recalculate;
        } else if (max == 1000) {
            msec = 1000;
            goto recalculate;
        }

        xint64 wantedBoundaryMultiple;

        // 2) if the interval is a multiple of 500 ms and > 5000 ms, we'll always round
        //    towards a round-to-the-second
        // 3) if the interval is a multiple of 500 ms, we'll round towards the nearest
        //    multiple of 500 ms
        if ((interval % 500) == 0) {
            if (interval >= 5000) {
                msec = msec >= 500 ? max : min;
                goto recalculate;
            } else {
                wantedBoundaryMultiple = 500;
            }
        } else if ((interval % 50) == 0) {
            // 4) same for multiples of 250, 200, 100, 50
            xint64 mult50 = interval / 50;
            if ((mult50 % 4) == 0) {
                // multiple of 200
                wantedBoundaryMultiple = 200;
            } else if ((mult50 % 2) == 0) {
                // multiple of 100
                wantedBoundaryMultiple = 100;
            } else if ((mult50 % 5) == 0) {
                // multiple of 250
                wantedBoundaryMultiple = 250;
            } else {
                // multiple of 50
                wantedBoundaryMultiple = 50;
            }
        } else {
            wantedBoundaryMultiple = 25;
        }

        xint64 base = msec / wantedBoundaryMultiple * wantedBoundaryMultiple;
        xint64 middlepoint = base + wantedBoundaryMultiple / 2;
        if (msec < middlepoint)
            msec = std::max(base, min);
        else
            msec = std::min(base + wantedBoundaryMultiple, max);
    }

recalculate:
    t.timeout = (timeoutInSecs * 1000LL + msec) * (1000LL * 1000LL); // convert to nanoseconds
    if (t.timeout < currentTime)
        t.timeout += t.interval;
}

static void calculateNextTimeout(iTimerInfoList::TimerInfo &t, xint64 currentTime)
{
    switch (t.timerType) {
    case PreciseTimer:
    case CoarseTimer:
        t.timeout += t.interval;
        if (t.timeout < currentTime) {
            t.timeout = currentTime;
            t.timeout += t.interval;
        }

        if (t.timerType == CoarseTimer)
            calculateCoarseTimerTimeout(t, currentTime);
        return;

    case VeryCoarseTimer:
        // we don't need to take care of the microsecond component of t.interval
        t.timeout += t.interval;
        if (t.timeout <= currentTime)
            t.timeout = roundToSecs(currentTime + t.interval);

        return;
    }
}

/*
  Returns the time to wait for the next timer, or null if no timers
  are waiting.
*/
bool iTimerInfoList::timerWait(xint64 &tm)
{
    xint64 currentTime = updateCurrentTime();

    // Find first waiting timer not already active
    const TimerInfo *t = IX_NULLPTR;
    for (TimerContainer::const_iterator it = m_timers.begin(); it != m_timers.end(); ++it) {
        if (!it->activateRef) {
            t = &(*it);
            break;
        }
    }

    if (!t)
      return false;

    if (currentTime < t->timeout) {
        // time to wait
        tm = t->timeout - currentTime;
    } else {
        // no time to wait
        tm  = 0;
    }

    return true;
}

/*
  Returns the timer's remaining time in milliseconds with the given timerId, or
  null if there is nothing left. If the timer id is not found in the list, the
  returned value will be -1. If the timer is overdue, the returned value will be 0.
*/
xint64 iTimerInfoList::timerRemainingTime(int timerId)
{
    xint64 currentTime = updateCurrentTime();
    for (TimerContainer::const_iterator it = m_timers.begin(); it != m_timers.end(); ++it) {
        if (it->id != timerId) continue;

        // time to wait
        if (currentTime < it->timeout) {
            return it->timeout - currentTime;
        } else {
            return 0;
        }
    }

    ilog_warn("timer id %i not found", timerId);
    return -1;
}

void iTimerInfoList::registerTimer(int timerId, xint64 interval, TimerType timerType, iObject *object, xintptr userdata)
{
    // correct the timer type first
    if (timerType == CoarseTimer) {
        // this timer has up to 5% coarseness
        // so our boundaries are 20 ms and 20 s
        // below 20 ms, 5% inaccuracy is below 1 ms, so we convert to high precision
        // above 20 s, 5% inaccuracy is above 1 s, so we convert to VeryCoarseTimer
        if (interval >= (20 * 1000 * 1000LL * 1000LL)) // 20 seconds in nanoseconds
            timerType = VeryCoarseTimer;
        else if (interval <= (20 * 1000LL * 1000LL)) // 20 milliseconds in nanoseconds
            timerType = PreciseTimer;
    }

    TimerInfo t;
    t.id = timerId;
    t.interval = interval;
    t.userdata = userdata;
    t.timerType = timerType;
    t.obj = object;

    xint64 expected = updateCurrentTime() + interval;

    switch (timerType) {
    case PreciseTimer:
        // high precision timer is based on millisecond precision
        // so no adjustment is necessary
        t.timeout = expected;
        break;

    case CoarseTimer:
        t.timeout = expected;
        calculateCoarseTimerTimeout(t, m_currentTime);
        break;

    case VeryCoarseTimer:
        // the very coarse timer is based on full second precision,
        // so we keep the interval in seconds (round to closest second)
        t.interval = roundToSecs(t.interval);
        t.timeout = roundToSecs(m_currentTime + interval);
        break;
    }

    m_timers.insert(timerPosition(t.timeout, m_timers.begin(), m_timers.end()), t);
}

iTimerInfoList::TimerContainer::iterator iTimerInfoList::eraseTimer(TimerContainer::iterator it)
{
    if (it->id == m_firstTimerInfo.id)
        m_firstTimerInfo = TimerInfo();
    if (it->activateRef)
        *(it->activateRef) = IX_NULLPTR;
    return m_timers.erase(it);
}

void iTimerInfoList::unregisterTimer(int timerId)
{
    // Stopped timers are often an in-flight alarm at the front or one just
    // armed at the back, so search from both ends.
    TimerContainer::iterator front = m_timers.begin();
    TimerContainer::iterator back = m_timers.end();
    while (front != back) {
        if (front->id == timerId) {
            eraseTimer(front);
            return;
        }
        if (++front == back)
            return;
        if ((--back)->id == timerId) {
            eraseTimer(back);
            return;
        }
    }
}

void iTimerInfoList::unregisterTimers(iObject *object)
{
    for (TimerContainer::iterator it = m_timers.begin(); it != m_timers.end(); ) {
        if (it->obj == object)
            it = eraseTimer(it);
        else
            ++it;
    }
}

std::list<iTimerInfoList::TimerInfo> iTimerInfoList::registeredTimers(iObject *object) const
{
    std::list<TimerInfo> list;
    for (TimerContainer::const_iterator it = m_timers.begin(); it != m_timers.end(); ++it) {
        if (it->obj == object)
            list.push_back(*it);
    }

    return list;
}

/*
    Activate pending timers, returning how many where activated.
*/
int iTimerInfoList::activateTimers()
{
    if (m_timers.size() <= 0)
        return 0; // nothing to do

    int n_act = 0, maxCount = 0;
    m_firstTimerInfo = TimerInfo();

    xint64 currentTime = updateCurrentTime();

    // Find out how many timer have expired
    for (TimerContainer::const_iterator it = m_timers.begin(); it != m_timers.end(); ++it) {
        if (currentTime < it->timeout)
            break;
        maxCount++;
    }

    //fire the timers.
    while (maxCount--) {
        if (m_timers.size() <= 0)
            break;

        TimerContainer::iterator cur_it = m_timers.begin();
        if (currentTime < cur_it->timeout)
            break; // no timer has expired

        if (0 == m_firstTimerInfo.id) {
            m_firstTimerInfo = *cur_it;
        } else if (m_firstTimerInfo.id == cur_it->id) {
            // avoid sending the same timer multiple times
            break;
        } else if (cur_it->interval <= m_firstTimerInfo.interval) {
            m_firstTimerInfo = *cur_it;
        }

        // determine next timeout time
        calculateNextTimeout(*cur_it, currentTime);

        // Move the node itself, so an outer activation's tracker keeps pointing at it.
        TimerContainer::iterator rest = cur_it;
        ++rest;
        m_timers.splice(timerPosition(cur_it->timeout, rest, m_timers.end()), m_timers, cur_it);
        if (cur_it->interval > 0)
            n_act++;

        TimerInfo *tracker = &(*cur_it);
        if (!tracker->activateRef) {
            // send event, but don't allow it to recurse
            tracker->activateRef = &tracker;

            iTimerEvent e(tracker->id, tracker->userdata);
            iCoreApplication::sendEvent(tracker->obj, &e);

            if (tracker)
                tracker->activateRef = IX_NULLPTR;
        }
    }

    m_firstTimerInfo = TimerInfo();
    return n_act;
}

bool iTimerInfoList::existTimeout()
{
    if (m_timers.empty())
        return false;
    if (m_currentTime < m_timers.front().timeout)
        return false;

    return true;
}

} // namespace iShell
