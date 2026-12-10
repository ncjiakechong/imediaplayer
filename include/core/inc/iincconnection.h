/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincconnection.h
/// @brief   Server-side representation of a client connection
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCCONNECTION_H
#define IINCCONNECTION_H

#include <list>
#include <map>
#include <vector>
#if __cplusplus >= 201103L
#include <unordered_map>
#endif

#include <core/inc/iincmessage.h>
#include <core/inc/iincoperation.h>
#include <core/kernel/iobject.h>
#include <core/utils/ibytearray.h>
#include <core/utils/istring.h>

namespace iShell {

class iINCDevice;
class iINCServer;
class iINCContext;
class iINCProtocol;
class iINCConnection;
class iINCSupervisor;
struct iINCRouterBridge;

class IX_CORE_EXPORT iINCChannel : public iObject
{
    IX_OBJECT(iINCChannel)
public:
    /// Stream mode
    enum Mode {
        MODE_NONE   = 0x00,          ///< No access
        MODE_READ   = 0x01 << 0,    ///< Read-only (receive binary data)
        MODE_WRITE  = 0x01 << 1,    ///< Write-only (send binary data)
        MODE_READWRITE = MODE_READ | MODE_WRITE ///< Bidirectional
    };

    explicit iINCChannel(iObject* parent = IX_NULLPTR);
    iINCChannel(const iString& name, iObject* parent = IX_NULLPTR);
    virtual ~iINCChannel();

    virtual xuint32 channelId() const = 0;
    virtual Mode mode() const = 0;

protected:
    virtual void onBinaryDataReceived(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data) = 0;

    friend class iINCConnection;
    IX_DISABLE_COPY(iINCChannel)
};

/// @brief Represents a client connection on the server side
/// @details Each connected client has an associated iINCConnection object.
///          Server uses this to identify clients and send responses.
///
/// @par Threading
/// Lives on the server IO thread that serves it, for good. sendEvent() and pingpong() may be
/// called from any thread until clientDisconnected() for this connection has been delivered or
/// the server's close() was called; the methods marked "call from IO thread" belong to that IO
/// thread. The channel table is never shared between threads: it belongs to the IO thread on the
/// server, and to the context's thread on a client.
class IX_CORE_EXPORT iINCConnection : public iObject
{
    IX_OBJECT(iINCConnection)
public:
    /// Get unique connection identifier
    xuint32 connectionId() const { return m_connId; }

    /// Get client address (IP or pipe path)
    /// @param withScheme If true, prefix with transport scheme (e.g. "tcp://", "udp://")
    iString peerAddress(bool withScheme = false) const;

    /// Get client name (set during handshake)
    iString peerName() const { return m_peerName; }

    /// Get client protocol version
    xuint32 peerProtocolVersion() const { return m_peerProtocol; }

    /// Send event notification to this client (if subscribed)
    /// @param eventName Event identifier
    /// @param version Event version
    /// @param data Event payload
    void sendEvent(const iStringView& eventName, xuint16 version, const iByteArray& data);

    /// Ping-pong to verify client connectivity
    /// @return Operation handle for tracking (success = client alive, failure = timeout/disconnected)
    /// @note Server-side operation tracking - returns iINCOperation for async monitoring
    iSharedDataPointer<iINCOperation> pingpong();

    /// Release operation and associated resources (e.g. SHM slots)
    /// Called when operation is cancelled or timed out by the user
    void releaseOperation(iINCOperation* op);

    /// Check if client is subscribed to event pattern call from IO thread
    /// @param eventName Event name to check
    bool isSubscribed(const iStringView& eventName) const;

    /// Closes this connection at once without telling the peer, see byebye(); call from IO thread
    void close();

    /// Ends the connection, telling the peer why; call from IO thread
    /// @param graceful The peer receives an INC_MSG_BYEBYE and answers it with an INC_MSG_BYEBYE_ACK,
    ///        which closes the connection, as does its hanging up; one not answered within a second
    ///        is closed all the same. Until then nothing more is sent, and nothing the peer sends
    ///        but its answer is taken. Otherwise the peer receives an INC_MSG_BYEBYE_ACK of
    ///        sequence 0, which nothing answers, and the connection closes right after; input
    ///        still unread then may reset the connection and destroy the notice.
    /// @note Once a BYEBYE was said, the connection closes at once
    void byebye(xint32 errorCode, bool graceful = true);

    /// Check if connection is still active
    bool isConnected() const;

    /// Check if connection is to local
    bool isLocal() const;

    /// Check if channel is allocated call from IO thread
    bool isChannelAllocated(xuint32 channelId) const;

private: // signals
    /// Emitted when connection is closed
    void disconnected(iINCConnection* conn);

    /// Emitted when protocol message received (forwarded to server for handling)
    void messageReceived(iINCConnection* conn, iINCMessage msg);

    /// Emitted when device error occurs (forwarded to server for handling)
    void errorOccurred(iINCConnection* conn, xint32 errorCode);

private:
    iINCConnection(iINCDevice* device, xuint32 connId);
    virtual ~iINCConnection();

    /// Enable shared memory
    iSharedDataPointer<iMemPool> mempool() const;
    void enableMempool(iSharedDataPointer<iMemPool> pool);

    bool matchesPattern(iStringView eventName, const iString& pattern) const;

    /// Allocate next sequence number (thread-safe)
    xuint32 nextSequence();

    /// Send INC message directly to peer
    iSharedDataPointer<iINCOperation> sendMessage(const iINCMessage& msg);

    /// Send binary data with zero-copy optimization via shared memory
    iSharedDataPointer<iINCOperation> sendBinaryData(xuint32 channel, xint64 pos, const iByteArray& data);

    /// Add subscription pattern (called by server internally)
    /// @param pattern Event pattern (e.g., "system.*")
    void addSubscription(const iString& pattern);

    /// Remove subscription pattern (called by server internally)
    /// @param pattern Event pattern to remove
    void removeSubscription(const iString& pattern);

    /// Allocate channel for stream
    /// @param channel Stream channel requested
    /// @return Allocated channel ID, or 0 if allocation failed
    xuint32 registerChannel(iINCChannel* channel);

    /// Release channel
    /// @param channelId Channel to release
    /// @return Allocated channel instance
    iINCChannel* unregisterChannel(xuint32 channelId);

    /// Mode of an allocated channel, or MODE_NONE
    iINCChannel::Mode channelMode(xuint32 channelId) const;

    /// Number of allocated channels
    int channelCount() const { return static_cast<int>(m_channels.size()); }

    /// Clear all allocated channels
    void clearChannels();

    /// Server side: frames passed to sendBinaryData() from any thread only go out on channels the
    /// client opened for reading, checked on the IO thread when they are queued
    void filterOutgoingFrames(bool enable);
    static bool isReadableChannel(void* connection, xuint32 channelId);

    /// What admitCall() makes of a call
    enum CallAdmission {
        CALL_ADMITTED,  ///< Hand it to the server
        CALL_REPEATED,  ///< Repeats the sequence of a call still waiting, whose reply answers it too
        CALL_REFUSED    ///< limit calls already wait for a reply
    };

    /// Counts a call handed to the server while limit > 0, which is also what lets it recognize a
    /// repeated call. A call unanswered for timeout ns no longer counts (<= 0: never). Call from IO thread.
    CallAdmission admitCall(xuint32 seqNum, int limit, xint64 timeout);

    /// Sends a method reply and settles the call it answers; runs on the IO thread
    void deliverReply(iINCMessage reply);

    /// Set handshake handler (server-side only)
    void setHandshakeHandler(class iINCHandshake* handshake);

    /// Clear handshake handler (server-side only)
    void clearHandshake();

    /// Set client name (called during handshake)
    void setPeerName(const iString& name) { m_peerName = name; }

    /// Set client protocol version (called during handshake)
    void setPeerProtocolVersion(xuint32 version) { m_peerProtocol = version; }

    void setConnectionId(xuint32 connId) { m_connId = connId; }

    void onErrorOccurred(xint32 errorCode);
    void onMessageReceived(const iINCMessage& msg);
    void onBinaryDataReceived(xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data);

    /// Closes a connection whose BYEBYE was answered, or went unanswered for too long
    static void onByebyeFinished(iINCOperation* operation, void* userData);

private:
    iINCProtocol* const     m_protocol;         // Owned protocol instance
    iINCSupervisor*         m_supervisor;       ///< Supervisor of the IO thread serving it; null on a client and once released
    iINCRouterBridge*       m_bridge;           ///< Set while an iINCRouter forwards it; IO thread only
    xuint32                 m_connId;           // Unique connection ID
    iString                 m_peerName;
    xuint32                 m_peerProtocol;
    iINCHandshake*          m_handshake;        // Handshake handler (server-side only)

    // Event subscription patterns
    std::vector<iString>    m_subscriptions;

    // Channel management
    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuint32, iINCChannel*> ChannelMap;
    #else
    typedef std::map<xuint32, iINCChannel*> ChannelMap;
    #endif
    ChannelMap m_channels;  ///< channelId -> channel, owned by one thread (see the class notes)

    /// Calls handed to the server that sendMethodReply() has not answered yet, tracked while a
    /// limit applies; IO thread only
    struct PendingCalls
    {
        struct Call { xint64 expiry; xuint32 sequence; };

        // Every call gets the same timeout, so arrival order is expiry order
        typedef std::list<Call> Queue;
        #if __cplusplus >= 201103L
        typedef std::unordered_map<xuint32, Queue::iterator> Index;
        #else
        typedef std::map<xuint32, Queue::iterator> Index;
        #endif

        Queue queue;
        Index index;
    };
    PendingCalls            m_pendingCalls;

    friend class iINCServer;
    friend class iINCRouter;
    friend class iINCContext;
    friend class iINCSupervisor;
    IX_DISABLE_COPY(iINCConnection)
};

} // namespace iShell

#endif // IINCCONNECTION_H
