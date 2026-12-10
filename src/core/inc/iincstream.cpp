/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincstream.cpp
/// @brief   Shared memory stream implementation
/// @details High-performance large data transfer using shared memory
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <core/io/ilog.h>
#include <core/kernel/ievent.h>
#include <core/inc/iincstream.h>
#include <core/inc/iinccontext.h>
#include <core/inc/iincoperation.h>
#include <core/inc/iincerror.h>

#include "inc/iincprotocol.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

// Lightweight stream design:
// - No queues (delegates to iINCProtocol)
// - No shared memory management (uses protocol's mempool)
// - Simple channel abstraction for multiplexing
// - Channel ID allocated by server during attach()
// - Inspired by PulseAudio's pa_stream design
iINCStream::iINCStream(const iStringView& name, iINCContext* context, iObject* parent)
    : iINCChannel(name.toString(), parent)
    , m_context(context)
    , m_state(STATE_DETACHED)
    , m_reportedState(STATE_DETACHED)
    , m_mode(MODE_NONE)
    , m_channelId(0)  // Will be allocated by server during attach()
    , m_reattachTimerId(0)
    , m_reattachAttempts(0)
{
    IX_ASSERT(context != IX_NULLPTR);

    // Monitor context state changes
    iObject::connect(context, &iINCContext::stateChanged, this, &iINCStream::onContextStateChanged);
    iObject::connect(context, &iINCContext::streamOperationDone, this, &iINCStream::onChannelOperationFinished);
}

iINCStream::~iINCStream()
{
    if (m_reattachTimerId != 0) {
        killTimer(m_reattachTimerId);
        m_reattachTimerId = 0;
    }

    // CRITICAL: First detach to trigger graceful channel release
    if (m_channelId) m_context->unregisterChannel(m_channelId);
    detach();
    cancelChannelOp();
}

iINCStream::State iINCStream::state() const
{
    // Only a lost channel is reported as being attached again; detach() drops m_mode before DETACHING
    if (STATE_DETACHED != m_state) {
        return m_state;
    }

    if ((m_mode & MODE_READWRITE)
        && (m_reattachAttempts < m_context->m_config.maxReconnectAttempts())
        && (iINCContext::STATE_FAILED != m_context->state())
        && (iINCContext::STATE_TERMINATED != m_context->state())) {
        return STATE_ATTACHING;
    }

    return m_state;
}

void iINCStream::setState(State newState)
{
    m_state = newState;
    State current = state();
    if (current == m_reportedState) return;

    State previous = m_reportedState;
    m_reportedState = current;
    if (STATE_ATTACHED == m_state) { m_reattachAttempts = 0; }
    if (previous != current) { IEMIT stateChanged(previous, current); }
}

bool iINCStream::attach(Mode mode)
{
    if (m_state != STATE_DETACHED) {
        ilog_warn("[", objectName(), "][", m_channelId, "][*] Stream already attached or attaching");
        return false;
    }

    // Check if context is connected
    if (m_context->state() != iINCContext::STATE_CONNECTED) {
        ilog_error("[", objectName(), "][", m_channelId, "] Context not ready, state=", m_context->state());
        return false;
    }

    m_mode = mode;
    cancelChannelOp();
    setState(STATE_ATTACHING);

    // Request channel from server (async, non-blocking)
    iSharedDataPointer<iINCOperation> op = m_context->requestChannel(objectName(), mode);
    if (!op) {
        ilog_error("[", objectName(), "][", m_channelId, "] Failed to send channel request");
        setState(STATE_DETACHED);
        return false;
    }

    m_channelOp = op;
    op->setFinishedCallback(&iINCContext::onStreamOperationFinished, m_context);

    ilog_info("[", objectName(), "][", m_channelId, "] Stream entering ATTACHING state, waiting for server allocation");
    return true;  // Return immediately, don't wait
}

void iINCStream::detach()
{
    // The channel is no longer wanted: nothing reattaches it, and state() reports what it really is
    m_mode = MODE_NONE;
    if (m_reattachTimerId != 0) {
        killTimer(m_reattachTimerId);
        m_reattachTimerId = 0;
    }

    if (m_state == STATE_DETACHED || m_state == STATE_DETACHING) {
        // A lost channel waiting to be reattached was reported as ATTACHING
        setState(m_state);
        return;
    }

    // Cancel pending attach if still in progress
    // Just transition to DETACHED state - the operation callback will check state
    cancelChannelOp();
    if (m_state == STATE_ATTACHING) {
        ilog_info("[", objectName(), "][", m_channelId, "] Detach called during attach, transitioning to DETACHED");
        m_channelId = 0;
        setState(STATE_DETACHED);
        return;
    }

    // Must be in ATTACHED or ERROR state
    if (0 == m_channelId) {
        ilog_info("[", objectName(), "][0] Stream detached (no channel allocated)");
        setState(STATE_DETACHED);
        return;
    }

    // Enter DETACHING state
    setState(STATE_DETACHING);

    iSharedDataPointer<iINCOperation> op = m_context->releaseChannel(m_channelId);
    if (!op) {
        // Failed to send release request, force detach
        ilog_error("[", objectName(), "][", m_channelId, "] Failed to send release request, force detach");
        m_context->unregisterChannel(m_channelId);
        m_channelId = 0;
        setState(STATE_DETACHED);
        return;
    }

    m_channelOp = op;
    op->setFinishedCallback(&iINCContext::onStreamOperationFinished, m_context);
    ilog_info("[", objectName(), "][", m_channelId, "] Stream entering DETACHING state");
}

iSharedDataPointer<iINCOperation> iINCStream::write(xint64 pos, const iByteArray& data)
{
    if (m_state != STATE_ATTACHED || !(m_mode & MODE_WRITE)) {
        ilog_warn("[", objectName(), "][", m_channelId, "] Stream not ready for writing");
        return iSharedDataPointer<iINCOperation>();
    }

    if (!m_context->m_connection) {
        ilog_error("[", objectName(), "][", m_channelId, "] No protocol available");
        return iSharedDataPointer<iINCOperation>();
    }

    // Delegate to protocol for zero-copy binary data transfer
    // sendBinaryData now returns seqNum for tracking
    return m_context->sendBinaryData(m_channelId, pos, data);
}

iByteArray iINCStream::acquireBuffer(xsizetype size)
{
    return m_context->acquireBuffer(size);
}

void iINCStream::onBinaryDataReceived(iINCConnection*, xuint32 /*channelId*/, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data)
{
    invokeMethod(this, &iINCStream::dataReceived, seqNum, broadcast, pos, data);
}

void iINCStream::ackDataReceived(xuint32 seqNum, bool broadcast, xint32 size)
{
    if (broadcast) return;

    m_context->ackDataReceived(m_channelId, seqNum, size);
}

void iINCStream::onChannelOperationFinished(iSharedDataPointer<iINCOperation> operation)
{
    if (operation != m_channelOp)
        return;
    m_channelOp.reset();

    if (STATE_ATTACHING == m_state)
        channelAllocationFinished(operation);
    else if (STATE_DETACHING == m_state)
        channelReleaseFinished(operation);
}

void iINCStream::channelAllocationFinished(iSharedDataPointer<iINCOperation> operation)
{
    iINCStream* stream = this;
    iINCOperation* op = operation.data();

    // Check operation failed or timeout
    if (iINCOperation::STATE_FAILED == op->getState() || iINCOperation::STATE_TIMEOUT == op->getState()) {
        ilog_error("[", stream->objectName(), "][", stream->m_channelId, "][", op->sequenceNumber(),
                    "] Channel allocation failed with error code:", op->errorCode());
        iObject::invokeMethod(stream, &iINCStream::setState, STATE_DETACHED);
        iObject::invokeMethod(stream, &iINCStream::error, op->errorCode());
        iObject::invokeMethod(stream, &iINCStream::scheduleReattach);
        return;
    }

    // Operation cancelled
    if (iINCOperation::STATE_DONE != op->getState()) {
        return;
    }

    // A server at its channel limit answers with just an error code; a channel may free up later
    xint32 refusal = INC_OK;
    iINCTagStruct status = op->resultData();
    if (status.getInt32(refusal)) {
        ilog_warn("[", stream->objectName(), "][", stream->m_channelId, "][", op->sequenceNumber(),
                    "] Channel allocation refused with error code:", refusal);
        iObject::invokeMethod(stream, &iINCStream::setState, STATE_DETACHED);
        iObject::invokeMethod(stream, &iINCStream::error, refusal);
        iObject::invokeMethod(stream, &iINCStream::scheduleReattach);
        return;
    }

    // Parse channel ID from result (use iINCTagStruct for type-safe parsing)
    xuint32 channelId = 0;
    bool peerWantsShmNegotiation = false;
    iINCTagStruct result = op->resultData();

    if (!result.getUint32(channelId)
        || !result.getBool(peerWantsShmNegotiation)) {
        ilog_error("[", stream->objectName(), "][", stream->m_channelId, "][", op->sequenceNumber(),
                    "] Failed to parse channel allocated");
        iObject::invokeMethod(stream, &iINCStream::setState, STATE_DETACHED);
        iObject::invokeMethod(stream, &iINCStream::error, INC_ERROR_INVALID_MESSAGE);
        return;
    }

    IX_ASSERT(STATE_ATTACHING == stream->m_state);
    stream->m_channelId = channelId;
    // A negotiated SHM pool was already enabled on the IO thread when this ACK was read.
    ilog_info("[", stream->objectName(), "][", stream->m_channelId, "][", op->sequenceNumber(),
                "] Stream attached, mode=", stream->m_mode, " SHM negotiation=", peerWantsShmNegotiation);
    stream->m_context->registerChannel(stream);
    iObject::invokeMethod(stream, &iINCStream::setState, STATE_ATTACHED);
}

void iINCStream::channelReleaseFinished(iSharedDataPointer<iINCOperation> operation)
{
    iINCStream* stream = this;
    iINCOperation* op = operation.data();

    // Operation cancelled
    if (iINCOperation::STATE_CANCELLED == op->getState()) {
        return;
    }

    // Complete detach regardless of operation result
    IX_ASSERT(STATE_DETACHING == stream->m_state);
    ilog_info("[", stream->objectName(), "][", stream->m_channelId, "][", op->sequenceNumber(),
                "] Stream fully detached");
    stream->m_context->unregisterChannel(stream->m_channelId);
    stream->m_channelId = 0;

    iObject::invokeMethod(stream, &iINCStream::setState, STATE_DETACHED);
}

void iINCStream::onContextStateChanged(iINCContext::State /*previous*/, iINCContext::State current)
{
    if (iINCContext::STATE_CONNECTED == current) {
        scheduleReattach();
        return;  // Not an error state, ignore
    } else if ((iINCContext::STATE_FAILED == current) || (iINCContext::STATE_TERMINATED == current)) {
        scheduleReattach();
    } else {}

    cancelChannelOp();
    setState(STATE_DETACHED);
    m_channelId = 0;
}

void iINCStream::scheduleReattach()
{
    // Cancel existing timer if any
    if (m_reattachTimerId != 0) {
        killTimer(m_reattachTimerId);
        m_reattachTimerId = 0;
    }

    // Only a channel still wanted is reattached, and only while the context still connects
    if (!(m_mode & MODE_READWRITE)
        || (iINCContext::STATE_FAILED == m_context->state())
        || (iINCContext::STATE_TERMINATED == m_context->state())) {
        return;
    }

    const iINCContextConfig& config = m_context->m_config;
    if (m_reattachAttempts >= config.maxReconnectAttempts()) {
        ilog_warn("[", objectName(), "] Reattach attempts exceed limit ", m_reattachAttempts);
        return;
    }

    m_reattachTimerId = startTimer(config.reconnectIntervalMs(), 0, CoarseTimer);
}

bool iINCStream::event(iEvent* e)
{
    do {
        if (e->type() != iEvent::Timer) break;

        iTimerEvent* te = static_cast<iTimerEvent*>(e);
        if (te->timerId() != m_reattachTimerId) break;

        killTimer(m_reattachTimerId);
        m_reattachTimerId = 0;
        ++m_reattachAttempts;

        ilog_info("[", objectName(), "] Attempting reattach ", m_reattachAttempts, " times");
        // Failed, schedule another reattach if enabled
        if (!attach(m_mode)) {
            scheduleReattach();
        }

        return true;
    } while (false);

    return iObject::event(e);
}

void iINCStream::cancelChannelOp()
{
    if (!m_channelOp)
        return;

    iSharedDataPointer<iINCOperation> op;
    op.swap(m_channelOp);
    op->setFinishedCallback(IX_NULLPTR, IX_NULLPTR);
    op->cancel();
}

void iINCStream::stateChanged(State previous, State current) ISIGNAL(stateChanged, previous, current)

void iINCStream::dataReceived(xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data) ISIGNAL(dataReceived, seqNum, broadcast, pos, data)

void iINCStream::error(int errorCode) ISIGNAL(error, errorCode)

} // namespace iShell
