/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincstream.h
/// @brief   Shared memory stream for large data transfer
/// @details Provides high-performance data transfer using shared memory
///
/// @par Zero-Copy Transfer:
/// - Uses shared memory (memfd/shm) for large data blocks
/// - Lock-free binary data transfer via iMemBlock
/// - Asynchronous write operations with callbacks
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCSTREAM_H
#define IINCSTREAM_H

#include <queue>
#include <list>

#include <core/kernel/iobject.h>
#include <core/inc/iinccontext.h>
#include <core/inc/iincconnection.h>
#include <core/utils/ibytearray.h>
#include <core/utils/istring.h>

namespace iShell {

/// @brief Lightweight channel abstraction for binary data transfer
/// @details Delegates to iINCProtocol for zero-copy binary data transfer.
///          Provides channel-based multiplexing over single connection.
///          Design inspired by PulseAudio's pa_stream architecture.
///
/// @par Shared Memory Features:
/// - Zero-copy data transfer using memfd/shm
/// - Memory pool: 2MB pools with 32 slots × 64KB
/// - Async write with bytesWritten() signal
/// - Lock-free binary block transfer
///
/// @par Threading
/// A stream lives on the thread of its iINCContext, which owns the connection's channel table.
class IX_CORE_EXPORT iINCStream : public iINCChannel
{
    IX_OBJECT(iINCStream)
public:
    /// Stream state
    enum State {
        STATE_DETACHED,     ///< Not attached to channel
        STATE_ATTACHING,    ///< Negotiating channel
        STATE_ATTACHED,     ///< Attached and ready for I/O
        STATE_DETACHING    ///< Releasing channel (waiting for server confirmation)
    };

    /// @brief Constructor
    /// @param name Stream name for identification and debugging
    /// @param context Associated INC context (owns the protocol)
    /// @param parent Parent object
    /// @note ChannelId will be allocated during attach() via server negotiation
    explicit iINCStream(const iStringView& name, iINCContext* context, iObject* parent = IX_NULLPTR);
    virtual ~iINCStream();

    /// Get stream state
    State state() const;
    Mode mode() const IX_OVERRIDE { return m_mode; }
    xuint32 channelId() const IX_OVERRIDE { return m_channelId; }

    /// Attach to channel for data transfer (async, returns immediately)
    /// @param mode Stream mode (read/write/bidirectional)
    /// @return true if request sent, false on immediate error
    /// @note This is async! Stream enters ATTACHING state immediately.
    ///       Listen to stateChanged(STATE_ATTACHED) to know when ready.
    ///       Listen to stateChanged(STATE_ERROR) if attachment failed.
    /// @example
    ///   stream->attach(MODE_READ);  // Returns immediately
    ///   connect(stream, &iINCStream::stateChanged, [](State state) {
    ///       if (state == STATE_ATTACHED) {
    ///           // Now ready to read/write
    ///       }
    ///   });
    bool attach(Mode mode = MODE_READWRITE);

    /// Detach from channel (async, returns immediately)
    /// @note Stream enters DETACHING state, waits for server confirmation.
    ///       Listen to stateChanged(STATE_DETACHED) to know when fully detached.
    ///       Safe to call multiple times. It also ends reattaching, of a stream still waiting to
    ///       be reattached too: the stream stays detached until attach() is called again.
    ///       Called while attaching, it detaches at once; a channel the server still grants is
    ///       closed when the grant arrives.
    /// @example
    ///   stream->detach();  // Returns immediately
    ///   connect(stream, &iINCStream::stateChanged, [](State state) {
    ///       if (state == STATE_DETACHED) {
    ///           // Now fully detached, safe to delete
    ///       }
    ///   });
    void detach();

    /// Write binary data to stream (delegates to protocol for zero-copy)
    /// @param data Data to write; an array from acquireBuffer() is sent without copying
    /// @return Operation for SHM writes; nullptr for successful NOACK copy writes
    /// @note Copy writes are fire-and-forget. SHM writes retain ACK-based block lifetime.
    /// @example
    ///   iByteArray data = stream->acquireBuffer(frame.size());
    ///   if (data.isNull()) data = frame;  // no shared memory: sent by copy
    ///   else memcpy(data.data(), frame.constData(), frame.size());
    ///   auto op = stream->write(0, data);
    ///   if (op) { // SHM path only
    ///       op->setFinishedCallback(onSharedBlockReleased, userData);
    ///   }
    iSharedDataPointer<iINCOperation> write(xint64 pos, const iByteArray& data);

    /// Shared memory from the negotiated pool for write(), or a null array when none is available
    /// @note Fill it through data() before writing it: it holds the only reference until then, so
    ///       data() writes the shared block in place. After the write, data() copies it first.
    iByteArray acquireBuffer(xsizetype size);

    /// Acknowledge data unless broadcast marks it as fire-and-forget.
    void ackDataReceived(xuint32 seqNum, bool broadcast, xint32 size);

    /// Check if stream is ready for writing
    bool canWrite() const { return (m_state == STATE_ATTACHED) && (m_mode & MODE_WRITE); }

// signals:
    /// Emitted when stream state changes
    /// @param previous Previous state before change
    /// @param current New current state
    void stateChanged(State previous, State current);

    /// Emitted when binary data is received; broadcast=true suppresses ACK.
    /// @param data May reference the sender's shared memory, which it keeps from returning to the
    ///        sender's pool while held; it is not NUL-terminated, and changing it copies it first
    void dataReceived(xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data);

    /// Emitted on error
    void error(int errorCode);

private:
    /// Handle binary data received from protocol layer
    void onBinaryDataReceived(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data) IX_OVERRIDE;

    /// Channel operation completed on the context thread; ignored unless this stream owns it
    void onChannelOperationFinished(iSharedDataPointer<iINCOperation> operation);

    void channelAllocationFinished(iSharedDataPointer<iINCOperation> operation);
    void channelReleaseFinished(iSharedDataPointer<iINCOperation> operation);

    /// Handle context state changes
    void onContextStateChanged(iINCContext::State previous, iINCContext::State current);

    /// Cancels the channel request in flight, whose callback would come back to the stream
    void cancelChannelOp();

    /// Set state and emit stateChanged signal with previous state
    void setState(State newState);

    void scheduleReattach();
    bool event(iEvent* e) IX_OVERRIDE;


    iINCContext* const      m_context;      ///< Never null; the stream must not be used once the context is deleted
    State                   m_state;        ///< Where the channel is; state() reports DETACHED as ATTACHING while a reattach is due
    State                   m_reportedState;  ///< The state() that stateChanged() reported last
    Mode                    m_mode;         ///< The mode attach() asked for, which a lost channel is reattached in; MODE_NONE once detach() is called
    xuint32                 m_channelId;    ///< Channel ID for routing (0 = not allocated)

    // Reattaching a lost channel, by the reconnect settings of the context's configuration
    int                     m_reattachTimerId;
    int                     m_reattachAttempts;  ///< Since the channel was last attached; they end at maxReconnectAttempts()

    iSharedDataPointer<iINCOperation> m_channelOp;  ///< The STREAM_OPEN or STREAM_CLOSE request in flight; its callback goes through the context

    friend class iINCContext;
    IX_DISABLE_COPY(iINCStream)
};

} // namespace iShell

#endif // IINCSTREAM_H
