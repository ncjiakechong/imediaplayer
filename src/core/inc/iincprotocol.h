/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincprotocol.h
/// @brief   Protocol layer with message queuing and flow control
///
/// @par Lock-Free Features:
/// - Lock-free message queue for high-performance RPC
/// - Zero-copy binary transfer via shared memory references
/// - Atomic sequence number generation
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCPROTOCOL_H
#define IINCPROTOCOL_H

#include <map>
#include <queue>
#if __cplusplus >= 201103L
#include <unordered_map>
#endif

#include <core/io/imemblock.h>
#include <core/kernel/iobject.h>
#include <core/thread/iatomicpointer.h>
#include <core/inc/iincmessage.h>
#include <core/inc/iincoperation.h>
#include "inc/iincmetrics.h"
#include <core/utils/ifreelist.h>
#include "thread/icacheallocator.h"
#include "inc/iincdevice.h"

namespace iShell {

class iINCOperationPool;

/// @brief Protocol layer for message encoding/decoding and zero-copy binary data transfer
/// @details Unified for both client and server.
///          Manages sequence numbers, message queuing, and flow control.
///          Supports zero-copy binary data transfer via shared memory when possible.
///
/// @par Architecture Features:
/// - **Lock-Free**: Atomic sequence number generation, lock-free message queuing
/// - **Shared Memory**: Zero-copy binary transfer via iMemBlock/iMemExport
/// - **Asynchronous**: Non-blocking sendMessage() with iINCOperation tracking
class IX_CORE_EXPORT iINCProtocol : public iObject
{
    IX_OBJECT(iINCProtocol)
public:
    /// @brief Constructor
    /// @param device INC transport device (takes ownership)
    /// @param passthrough If true, forward binary data as raw messages (no SHM decode)
    /// @param parent Parent object
    /// @note Protocol role is derived from device->role()
    iINCProtocol(iINCDevice* device, bool passthrough, iObject *parent = IX_NULLPTR);
    virtual ~iINCProtocol();

    /// Allocate next sequence number (thread-safe)
    xuint32 nextSequence();

    /// Send message (queued if device not ready)
    /// @return iINCOperation pointer for tracking the request, or nullptr on error
    /// @note A request repeating the sequence of one still in flight is not sent; its operation
    ///       fails with INC_ERROR_SEQUENCE_ERROR, as the reply belongs to the one in flight
    iSharedDataPointer<iINCOperation> sendMessage(const iINCMessage& msg);

    /// Sends a message whose reply no operation here waits for, such as a request forwarded for
    /// another peer that waits itself, or a keepalive probe that only needs traffic back; a request
    /// the receiver never answers leaves nothing behind
    void forwardMessage(const iINCMessage& msg);

    /// Send binary data with zero-copy optimization via shared memory
    /// @param channel Channel identifier for routing
    /// @param data Binary data to send (uses SHM reference if backed by mempool)
    /// @return Operation for SHM sends; nullptr for successful NOACK copy sends
    /// @note Attempts zero-copy via iMemExport if data is backed by iMemBlock.
    ///       Copy fallback is fire-and-forget and allocates no iINCOperation.
    iSharedDataPointer<iINCOperation> sendBinaryData(xuint32 channel, bool broadcast, xint64 pos, const iByteArray& data);

    /// Memory from @a pool that sendBinaryData() sends without copying, or a null array when the
    /// pool cannot provide @a size bytes
    /// @note The array holds the only reference, so data() writes the block in place; once the block
    ///       is shared, as with a sent array, data() copies it first like for any shared array.
    static iByteArray acquireBuffer(iMemPool* pool, xsizetype size);

    /// Flush send queue (write pending messages)
    void flush();

    /// Get underlying transport device
    iINCDevice* device() const { return m_device; }

    /// Enable shared memory with existing pool
    void enableMempool(iSharedDataPointer<iMemPool> pool);
    iSharedDataPointer<iMemPool> mempool() const { return iSharedDataPointer<iMemPool>(m_memPool.load()); }

    /// Get runtime metrics for this protocol instance
    const iINCMetrics& metrics() const { return m_metrics; }
    iINCMetrics& metrics() { return m_metrics; }

    /// Coarse monotonic time (ns) since queued data last made write progress, or 0 when nothing waits
    xint64 writeBlockedSince() const { return m_writeBlockedSince; }

    /// Decides whether a binary frame may still go out on a channel
    typedef bool (*ChannelFilter)(void* owner, xuint32 channel);

    /// sendBinaryData() frames for channels the filter refuses are dropped once they reach this
    /// protocol's thread, which is where the owner keeps its channel table; their operations fail
    /// with INC_ERROR_CHANNEL. Set and cleared on that thread.
    void setChannelFilter(ChannelFilter filter, void* owner);

    /// Half-closes the device once everything queued so far is written, as after a BYEBYE: a message
    /// sent from then on fails with INC_ERROR_DISCONNECTED, and of what the peer sends only its
    /// BYEBYE or BYEBYE_ACK is taken. Call on this protocol's thread
    void closeWrite();

    /// Release operation and associated resources (e.g. SHM slots)
    /// Called when operation is cancelled or timed out by the user
    void releaseOperation(iINCOperation* op);

    /// Fails every operation in flight with @a errorCode and drops what is queued, for a connection
    /// that closes. Nothing is written from then on, not even the FIN of closeWrite(), and a message
    /// sent, also from the callback of one of those operations, fails at once with INC_ERROR_DISCONNECTED.
    void cancelAllOperations(int errorCode);

// signals:
    /// Emitted when binary data is received (routed by channel ID)
    /// @param channel Channel identifier for routing to appropriate stream
    /// @param seqNum Sequence number from the message
    /// @param broadcast True for NOACK non-SHM data; no ACK must be sent
    /// @param data Binary data (reference-counted, safe for async processing)
    void binaryDataReceived(xuint32 channel, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data);
    void messageReceived(iINCMessage msg);
    void errorOccurred(xint32 errorCode);

protected:
    bool event(iEvent* e) IX_OVERRIDE;

private:
    void onMessageReceived(const iINCMessage& msg);
    void onReadyWrite();
    void onDeviceConnected();  // Handle device connected signal
    /// @param filtered A sendBinaryData() frame, which the channel filter checks
    /// @param tracked Whether a request gets an operation that waits for its reply
    iSharedDataPointer<iINCOperation> sendMessageWithBlock(const iINCMessage& msg, xuint32 blockId, bool filtered, bool tracked);
    void sendMessageImpl(iINCMessage msg, iSharedDataPointer<iINCOperation> op, bool filtered);

    /// Process received binary data message
    void processBinaryDataMessage(const iINCMessage& msg);
    bool processDirectBinaryData(const iINCMessage& msg, xuint32 channel, xuint32 seqNum, bool broadcast, xint64& pos);
    bool processSHMBinaryData(const iINCMessage& msg, xuint32 channel, xuint32 seqNum, bool broadcast, xint64& pos);
    /// Counts a received binary frame that cannot be delivered, and refuses it unless the sender waits for no answer
    void rejectBinaryFrame(xuint32 channel, xuint32 seqNum, bool broadcast);

    static void onOperationEvent(iINCOperation* op, iINCOperation::OwnerEvent event, xint64 timeout, void* ownerData);
    void setOperationTimeout(iSharedDataPointer<iINCOperation> op, xint64 timeout);
    void cancelOperation(iSharedDataPointer<iINCOperation> op);
    void armOperationTimer(iINCOperation* op);
    void stopOperationTimer(iINCOperation* op);
    void releaseLease(iINCOperation* op);

    /// Lives on the stack around user callbacks, which may delete the protocol; the destructor flags every live one.
    struct DeleteGuard {
        explicit DeleteGuard(iINCProtocol* protocol) : owner(protocol), outer(protocol->m_deleteGuard), deleted(false) { protocol->m_deleteGuard = this; }
        ~DeleteGuard() { if (!deleted) owner->m_deleteGuard = outer; }
        iINCProtocol* owner;
        DeleteGuard* outer;
        bool deleted;
    };

    /// What the write side still does
    enum WriteState {
        WRITE_OPEN,         ///< Takes messages and writes them
        WRITE_DRAINING,     ///< closeWrite(): takes no more, writes what is queued, then half-closes
        WRITE_SHUT,         ///< Half-closed once what was queued went out
        WRITE_ABORTED       ///< cancelAllOperations() or destruction: takes and writes nothing, not even a FIN
    };

    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuint32, iINCOperation*,
                     std::hash<xuint32>, std::equal_to<xuint32>,
                     iCacheAllocator<std::pair<const xuint32, iINCOperation*> > > OperationsMap;
    #else
    typedef std::map<xuint32, iINCOperation*, std::less<xuint32> > OperationsMap;
    #endif

    // Set once built
    iINCDevice* const       m_device;               ///< The transport; the protocol deletes it
    const bool              m_isPassthrough;        ///< A Router's: binary frames go up as plain messages, their shared memory unresolved

    // Any thread
    iAtomicCounter<xuint32> m_seqCounter;           ///< Next sequence number; 0 is skipped
    iSharedDataPointer<iINCOperationPool> m_opPool; ///< Storage of operations, holding the pool and exporter their leases need
    iAtomicPointer<iMemPool> m_memPool;             ///< m_opPool's pool, stored last by enableMempool() to publish it, for mempool()
    iAtomicPointer<iMemImport> m_memImport;         ///< Resolves the peer's shared memory references; published by enableMempool()
    iINCMetrics             m_metrics;              ///< Lock-free; senders also count on their own threads

    // This protocol's thread
    std::queue<iINCMessage> m_sendQueue;            ///< Messages not written out in full yet
    xint64                  m_partialSendOffset;    ///< Bytes of the front message written so far
    xint64                  m_writeBlockedSince;    ///< See writeBlockedSince()
    WriteState              m_writeState;
    OperationsMap           m_operations;           ///< Requests by sequence number, waiting for their reply
    ChannelFilter           m_channelFilter;        ///< See setChannelFilter()
    void*                   m_channelFilterOwner;
    int                     m_cachedPeerMemFd;      ///< Memory fd the peer last passed along a message, for imports; -1 before
    DeleteGuard*            m_deleteGuard;          ///< Innermost guard around a callback that may delete the protocol

    IX_DISABLE_COPY(iINCProtocol)
};

} // namespace iShell

#endif // IINCPROTOCOL_H