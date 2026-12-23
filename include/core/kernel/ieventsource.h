/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ieventsource.h
/// @brief   generate events and notifying the event loop when they are ready to be processed
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IEVENTSOURCE_H
#define IEVENTSOURCE_H

#include <list>
#include <core/kernel/ipoll.h>
#include <core/utils/ilatin1stringview.h>
#include <core/thread/iatomiccounter.h>

namespace iShell {

class iEventDispatcher;

typedef enum
{
  IX_EVENT_SOURCE_READY = 1 << 0,
  IX_EVENT_SOURCE_CAN_RECURSE = 1 << 1,
  IX_EVENT_SOURCE_BLOCKED = 1 << 2,
  IX_EVENT_SOURCE_DEFAULT_CHECK = 1 << 3,
  IX_EVENT_SOURCE_DEFAULT_PREPARE = 1 << 4,
  IX_EVENT_SOURCE_DEFAULT_MASK = IX_EVENT_SOURCE_DEFAULT_CHECK | IX_EVENT_SOURCE_DEFAULT_PREPARE
} iEventSourceFlags;

/// Well-known priority levels for event sources.
/// Lower numeric values indicate higher priority (dispatched first).
enum iEventSourcePriority
{
    IX_PRIORITY_HIGH        = -100,   ///< High priority (e.g. urgent signals)
    IX_PRIORITY_DEFAULT     = 0,      ///< Default priority (timers, posted events, INC transports)
    IX_PRIORITY_IO          = 100,    ///< Behind posted events and timers: such sources wait while those keep firing
    IX_PRIORITY_LOW         = 200     ///< Low priority (idle tasks)
};

class IX_CORE_EXPORT iEventSource
{
public:
    bool ref();
    bool deref();

    bool isAttached() const { return (IX_NULLPTR != m_dispatcher); }
    int attach(iEventDispatcher* dispatcher);
    int detach();

    /// The iPollFD stays owned by the caller (usually a member of the derived source). It must outlive its
    /// registration, and be removed (removePoll() or detach()) before its fd is closed.
    int addPoll(iPollFD* fd);
    int removePoll(iPollFD* fd);
    int updatePoll(iPollFD* fd);
    void pollIterate(void (*fn)(iPollFD*, void*), void* userdata) const;

    int priority() const { return m_priority; }

    int flags() const { return m_flags; }
    void setFlags(int flags) { m_flags = (m_flags & IX_EVENT_SOURCE_DEFAULT_MASK) | (flags & ~IX_EVENT_SOURCE_DEFAULT_MASK); }

    iLatin1StringView name() const { return m_name; }
    iEventDispatcher* dispatcher() const { return m_dispatcher; }

    /**
     * Called before all the file descriptors are polled. If the
     * source can determine that it is ready here (without waiting for the
     * results of the poll() call) it should return %TRUE. It can also return
     * a @timeout_ value which should be the maximum timeout (in nanoseconds)
     * which should be passed to the poll() call. The actual timeout used will
     * be -1 if all sources returned -1, or it will be the minimum of all
     * the @timeout_ values returned which were >= 0.  Since this may
     * be %IX_NULLPTR, in which case the effect is as if the function always returns
     * %FALSE with a timeout of -1.
     */
    bool detectablePrepare(xint64 *timeout_);

    /**
     * Called after all the file descriptors are polled. The source
     * should return %TRUE if it is ready to be dispatched. Note that some
     * time may have passed since the previous prepare function was called,
     * so the source should be checked again here.
     *
     * The default implementation reports readiness when any registered poll
     * descriptor has pending events. A source that overrides neither prepare()
     * nor check() is driven directly from its poll descriptors by the generic
     * dispatcher once discovered on its first iteration.
     */
    bool detectableCheck();

    /**
     * Called to dispatch the event source, after it has returned
     * %TRUE in either its @prepare or its @check function.
     * The return value of the @dispatch function
     * should be removed(%FALSE) or continue to keep it(%TRUE).
     */
    bool detectableDispatch();

protected:
    iEventSource(iLatin1StringView name, int priority);
    virtual ~iEventSource();

private:
    /// to handle prepare/check/dispatch for derived classes
    virtual bool prepare(xint64 *timeout_);
    virtual bool check();
    virtual bool dispatch();

    iLatin1StringView m_name;
    iAtomicCounter<int> m_refCount;
    int m_priority;
    int m_flags;

    iEventDispatcher*   m_dispatcher;
    std::list<iPollFD*> m_pollFds;

    IX_DISABLE_COPY(iEventSource)
};

} // namespace iShell

#endif // IEVENTSOURCE_H
