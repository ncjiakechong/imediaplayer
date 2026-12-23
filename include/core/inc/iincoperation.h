/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincoperation.h
/// @brief   Async operation tracking with timeout support
///
/// @par Asynchronous Features:
/// - Non-blocking RPC with callbacks
/// - Operation state tracking (running/done/failed/timeout)
/// - Automatic timeout management via owning protocol's IO thread
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCOPERATION_H
#define IINCOPERATION_H

#include <core/utils/ishareddata.h>
#include <core/inc/iinctagstruct.h>
#include <core/thread/iatomiccounter.h>
#include <core/thread/iatomicpointer.h>

namespace iShell {

/// @brief Tracks asynchronous operation state and result
/// @details Each async operation returns an iSharedDataPointer<iINCOperation> for automatic lifecycle management.
///          Application can monitor state changes via callbacks and cancel operations.
///
/// @par Async Architecture:
/// - Non-blocking: All RPC operations return immediately
/// - Callback-driven: State changes trigger callbacks
/// - Timeout support: Automatic timeout driven by the owning protocol's IO thread
/// - Cancellable: Operations can be cancelled anytime
class IX_CORE_EXPORT iINCOperation : public iSharedData
{
public:
    /// Operation state
    enum State {
        STATE_RUNNING,      ///< Operation in progress
        STATE_DONE,         ///< Completed successfully
        STATE_FAILED,       ///< Failed with error
        STATE_TIMEOUT,      ///< Timed out
        STATE_CANCELLED     ///< Cancelled by user
    };

    /// Queue a local cancellation on the protocol's I/O thread, even when called there.
    /// If still running when handled, the operation completes as STATE_CANCELLED.
    /// This does not withdraw a submitted message; the server may still process it.
    /// Shared-memory leases remain held until acknowledgement or connection cleanup.
    void cancel();

    /// Get current state
    State getState() const { return m_state.value(); }

    /// Get sequence number
    xuint32 sequenceNumber() const { return m_seqNum; }

    /// Get error code (valid when state is FAILED)
    xint32 errorCode() const { return m_errorCode; }

    /// Get result data (valid when state is DONE)
    iINCTagStruct resultData() const;

    /// Set or update the timeout interval on the protocol's I/O thread.
    /// @param timeout Interval in milliseconds. Non-positive values are ignored;
    ///        values above 24 hours are clamped. The same effective interval keeps
    ///        the currently armed timer without resetting it.
    /// @note The interval starts when the I/O thread arms the timer.
    void setTimeout(xint64 timeout);

    /// Set callback for operation completion
    /// @param callback Function pointer to call when finished (IX_NULLPTR to clear)
    /// @param userData User data passed to callback
    /// Completion callbacks run on the owning protocol's I/O thread. Late registration
    /// on a finished operation still runs inline on the caller's thread.
    /// At most one non-null registration is allowed during this operation's lifetime.
    /// Registration and clearing must be serialized, but may race with completion.
    /// Clearing does not wait for an already claimed callback; its userData must remain alive.
    typedef void (*FinishedCallback)(iINCOperation* op, void* userData);
    void setFinishedCallback(FinishedCallback callback, void* userData = IX_NULLPTR);

private:
    enum OwnerEvent {
        EVENT_DELETE,
        EVENT_CANCEL,
        EVENT_SET_TIMEOUT
    };
    typedef void (*OwnerCallback)(iINCOperation* op, OwnerEvent event, xint64 timeout, void* ownerData);

    iINCOperation(xuint32 seqNum, OwnerCallback callback, void* ownerData);
    virtual ~iINCOperation();

    void setState(State st);
    void setResult(xint32 errorCode, const iByteArray& data);
    void invokeFinishedCallback();

    void doFree() IX_OVERRIDE;

    xuint32                 m_seqNum;
    iAtomicCounter<State>   m_state;   ///< The protocol publishes the terminal state and result to readers.
    xint64                  m_timeout; ///< Protocol-thread only; requested interval in ms (0 = none).

    // Result data
    iByteArray              m_resultData;
    xint32                  m_errorCode;
    xuint32                 m_blockID;
    int                     m_timerId;      ///< Protocol-thread only; 0 whenever not in m_operations

    typedef void CallbackFunction(iINCOperation*, void*);
    iAtomicPointer<CallbackFunction> m_finishedCallback;
    void*   m_finishedUserData;

    OwnerCallback           m_ownerCallback;
    void*                   m_ownerData;

    friend class iINCProtocol;
    IX_DISABLE_COPY(iINCOperation)
};

} // namespace iShell

#endif // IINCOPERATION_H
