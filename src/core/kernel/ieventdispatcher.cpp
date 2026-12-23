/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ieventdispatcher.cpp
/// @brief   an abstract base class responsible for managing and dispatching events
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include "core/kernel/ieventdispatcher.h"
#include "core/thread/ithread.h"
#include "thread/ithread_p.h"

namespace iShell {

iEventDispatcher* iEventDispatcher::instance(iThread *thread)
{
    iThreadData *data = thread ? iThread::get2(thread) : iThreadData::current();
    return data->dispatcher.load();
}

iEventDispatcher::iEventDispatcher(iObject *parent)
    : iObject(parent)
{}

iEventDispatcher::~iEventDispatcher()
{}

void iEventDispatcher::startingUp()
{}

void iEventDispatcher::closingDown()
{}

} // namespace iShell
