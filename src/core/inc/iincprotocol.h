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

    /// Queues an INC_MSG_BYEBYE telling the peer that this side closes the connection, and why
    /// @note Nothing is sent once the device closed
    void sendByebye(xuint32 channel, xint32 errorCode);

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

    /// Half-closes the device once everything queued so far is written; messages sent after
    /// this are dropped with INC_ERROR_DISCONNECTED
    void closeWrite();

    /// Release operation and associated resources (e.g. SHM slots)
    /// Called when operation is cancelled or timed out by the user
    void releaseOperation(iINCOperation* op);

    /// Cancel all pending operations with the given error code.
    /// Called when the connection is closing to unblock waiting callers.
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

    static void operationDeleter(iINCOperation* op, void* userData);
    void releaseLease(iINCOperation* op);

    /// Lives on the stack around user callbacks, which may delete the protocol; the destructor flags every live one.
    struct DeleteGuard {
        explicit DeleteGuard(iINCProtocol* protocol) : owner(protocol), outer(protocol->m_deleteGuard), deleted(false) { protocol->m_deleteGuard = this; }
        ~DeleteGuard() { if (!deleted) owner->m_deleteGuard = outer; }
        iINCProtocol* owner;
        DeleteGuard* outer;
        bool deleted;
    };

    iINCDevice*             m_device;
    iAtomicCounter<xuint32> m_seqCounter;

    // Message queuing
    std::queue<iINCMessage> m_sendQueue;

    bool                    m_isPassthrough;
    int                     m_cachedPeerMemFd;

    // Partial write buffer (for incomplete writes)
    xint64                  m_partialSendOffset;  ///< Bytes already sent
    xint64                  m_writeBlockedSince;
    bool                    m_writeClosing;       ///< closeWrite() was called
    bool                    m_writeShut;          ///< The device was half-closed

    ChannelFilter           m_channelFilter;
    void*                   m_channelFilterOwner;

    // Shared memory support for zero-copy binary transfer
    iByteArray              m_pollName;
    iAtomicPointer<iMemPool> m_memPool;
    iAtomicPointer<iMemImport> m_memImport;

    // Operation tracking (centralized in protocol layer) with custom allocator
    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuint32, iINCOperation*, 
                     std::hash<xuint32>, std::equal_to<xuint32>,
                     iCacheAllocator<std::pair<const xuint32, iINCOperation*> > > OperationsMap;
    #else
    typedef std::map<xuint32, iINCOperation*, std::less<xuint32> > OperationsMap;
    #endif
    OperationsMap               m_operations;  ///< Maps seqNum -> operation (uses lock-free pool)
    iSharedDataPointer<iINCOperationPool> m_opPool;

    iINCMetrics                 m_metrics;     ///< Per-connection metrics (lock-free)
    DeleteGuard*                m_deleteGuard;

    IX_DISABLE_COPY(iINCProtocol)
};

} // namespace iShell

#endif // IINCPROTOCOL_H