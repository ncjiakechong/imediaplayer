/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincoperation.cpp
/// @brief   async operation of INC(Inter Node Communication)
/// @details Tracks asynchronous operation state and result
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <core/inc/iincoperation.h>

namespace iShell {

iINCOperation::iINCOperation(xuint32 seqNum, OwnerCallback callback, void* ownerData)
    : iSharedData()
    , m_seqNum(seqNum)
    , m_state(STATE_RUNNING)
    , m_timeout(0)
    , m_errorCode(0)
    , m_blockID(0)
    , m_timerId(0)
    , m_finishedCallback(IX_NULLPTR)
    , m_finishedUserData(IX_NULLPTR)
    , m_ownerCallback(callback)
    , m_ownerData(ownerData)
{
}

iINCOperation::~iINCOperation()
{
}

void iINCOperation::doFree()
{
    IX_ASSERT(0 == m_timerId);
    m_ownerCallback(this, EVENT_DELETE, 0, m_ownerData);
}

void iINCOperation::cancel()
{
    if (STATE_RUNNING != m_state.value())
        return;

    m_ownerCallback(this, EVENT_CANCEL, 0, m_ownerData);
}

void iINCOperation::setTimeout(xint64 timeout)
{
    if (timeout <= 0 || STATE_RUNNING != m_state.value())
        return;

    // Clamp to 24 hours so operation timeouts stay bounded and ns/ms math never overflows.
    const xint64 maxMs = 24LL * 3600 * 1000;
    m_ownerCallback(this, EVENT_SET_TIMEOUT, timeout > maxMs ? maxMs : timeout, m_ownerData);
}

void iINCOperation::setFinishedCallback(FinishedCallback callback, void* userData)
{
    if (!callback) {
        // Completion may already have claimed the callback. Its argument
        // is published once and must stay intact until that call returns.
        m_finishedCallback = IX_NULLPTR;
        return;
    }

    m_finishedUserData = userData;
    m_finishedCallback = callback;
    if (m_state != STATE_RUNNING)
        invokeFinishedCallback();
}

void iINCOperation::invokeFinishedCallback()
{
    FinishedCallback callback = m_finishedCallback.load();
    if (!callback || !m_finishedCallback.testAndSet(callback, IX_NULLPTR))
        return;

    iSharedDataPointer<iINCOperation> guard(this);
    callback(this, m_finishedUserData);
}

void iINCOperation::setState(State st)
{
    if (st == STATE_RUNNING || !m_state.testAndSet(STATE_RUNNING, st))
        return;

    invokeFinishedCallback();
}

void iINCOperation::setResult(xint32 errorCode, const iByteArray& data)
{
    if (STATE_RUNNING != m_state.value())
        return;

    m_errorCode = errorCode;
    m_resultData = data;

    setState(errorCode == 0 ? STATE_DONE : STATE_FAILED);
}

iINCTagStruct iINCOperation::resultData() const
{
    iINCTagStruct result;
    result.setData(m_resultData);
    return result;
}

} // namespace iShell
