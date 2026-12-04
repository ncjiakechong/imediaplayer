/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ithread.h
/// @brief   provide an abstraction for managing threads of execution
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef ITHREAD_H
#define ITHREAD_H

#include <climits>

#include <core/kernel/iobject.h>
#include <core/thread/icondition.h>

namespace iShell {

class iThreadImpl;
class iThreadData;
class iEventLoop;
class iEventDispatcher;

class IX_CORE_EXPORT iThread : public iObject
{
    IX_OBJECT(iThread)
public:
    static int currentThreadId();
    static xintptr currentThreadHd();
    static iThread* currentThread();
    static void yieldCurrentThread();
    static iThreadData* get2(iThread *thread)
        { IX_CHECK_PTR(thread); return thread->m_data;}
    static void msleep(unsigned long);

    explicit iThread(iObject *parent = IX_NULLPTR);
    virtual ~iThread();

    enum Priority {
        IdlePriority,

        LowestPriority,
        LowPriority,
        NormalPriority,
        HighPriority,
        HighestPriority,

        TimeCriticalPriority,

        InheritPriority
    };

    void setPriority(Priority priority);
    Priority priority() const;

    bool isFinished() const;
    bool isRunning() const;

    void requestInterruption();
    bool isInterruptionRequested() const;

    void setStackSize(uint stackSize);
    uint stackSize() const;

    void exit(int retCode = 0);
    void start(Priority pri = InheritPriority);

    // default argument causes thread to block indefinetely
    bool wait(long time = -1);

    xintptr threadHd() const;

    iEventDispatcher* eventDispatcher() const;

protected:
    iThread(iThreadData* data, iObject *parent = IX_NULLPTR);

    virtual bool event(iEvent *e) IX_OVERRIDE;
    virtual void run();
    int exec();

private:
    bool m_running IX_GUARDED_BY(m_mutex);
    bool m_finished IX_GUARDED_BY(m_mutex);
    bool m_isInFinish IX_GUARDED_BY(m_mutex);

    bool m_exited IX_GUARDED_BY(m_mutex);
    int m_returnCode IX_GUARDED_BY(m_mutex);

    uint m_stackSize IX_GUARDED_BY(m_mutex);
    Priority m_priority IX_GUARDED_BY(m_mutex);

    iThreadData* m_data;
    iThreadImpl* m_impl;
    void* __pad[2];

    mutable iMutex m_mutex;
    iCondition m_doneCond;

    friend class iThreadImpl;
    IX_DISABLE_COPY(iThread)
};

} // namespace iShell

#endif // ITHREAD_H
