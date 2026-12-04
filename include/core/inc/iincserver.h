/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincserver.h
/// @brief   Server base class for INC framework
/// @details INC Framework Core Features:
///          - Asynchronous: Event-driven async message processing
///          - Shared Memory: Zero-copy data streams for large payloads
///          - Lock-Free: Lock-free queues for concurrent client handling
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCSERVER_H
#define IINCSERVER_H

#include <map>
#include <vector>
#if __cplusplus >= 201103L
#include <unordered_map>
#endif

#include <core/inc/iincserverconfig.h>
#include <core/inc/iincconnection.h>
#include <core/thread/ithread.h>
#include <core/utils/ibytearray.h>
#include <core/utils/isharedptr.h>
#include <core/utils/istring.h>
#include <core/io/imemblock.h>

namespace iShell {

class iINCEngine;
class iINCDevice;
class iINCServer;
class iINCSupervisor;

class IX_CORE_EXPORT _iINCPStream : public iINCChannel
{
    IX_OBJECT(_iINCPStream)

public:
    _iINCPStream(iINCServer* server, xuint32 channelId, iString name, Mode mode, iObject* parent = IX_NULLPTR);

    xuint32 channelId() const IX_OVERRIDE { return m_channelId; }
    Mode mode() const IX_OVERRIDE { return m_mode; }

protected:
    void onBinaryDataReceived(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data) IX_OVERRIDE;

private:
    Mode m_mode;
    xuint32 m_channelId;
    iINCServer* m_server;
    IX_DISABLE_COPY(_iINCPStream)
};

/// @brief Server base class for handling client connections
/// @details Subclass should override handleMethod() to implement service logic.
///          Owns its own iINCEngine instance.
///
/// @par Threading
/// - listenOn(), close() and setConfig() belong to the thread that owns the server, and all
///   signals are delivered there.
/// - The handle*() and onConnection*() overrides run on the IO thread, which is the owner
///   thread when the IO thread is disabled; connection() is only available there.
/// - sendMethodReply(), sendBinaryReply(), sendBinaryData(), broadcastEvent(), acquireBuffer()
///   and dumpMetrics() may be called from any thread while the server is listening; close()
///   must not run concurrently with them.
///
/// @par Connection Lifecycle
/// An accepted connection is pending until its handshake completes within
/// iINCServerConfig::handshakeTimeoutMs(), then established. Pending and established
/// connections have separate limits, and stream and datagram connections are counted apart.
/// Established connections that stay quiet are pinged (iINCServerConfig::clientTimeoutMs()).
/// A connection refused at its handshake, or closed because its handshake took too long, it
/// stopped answering or it broke the protocol, is told why with an INC_MSG_BYEBYE first (see
/// iINCConnection::byebye()). One refused right at accept, or one that stopped reading, is
/// closed without a BYEBYE. A client that says BYEBYE itself is closed at once, also during its
/// handshake, so a datagram client frees its slot without waiting for clientTimeoutMs().
/// clientConnected() fires at accept, clientReady() once the handshake was admitted; allocate
/// per-client resources at clientReady().
///
/// @par Performance Features:
/// - **Asynchronous**: Non-blocking event-driven architecture
/// - **Shared Memory**: iINCStream for efficient large data transfer
/// - **Lock-Free**: No locks; connection state belongs to the IO thread, and calls from other
///   threads reach it as queued work
class IX_CORE_EXPORT iINCServer : public iObject
{
    IX_OBJECT(iINCServer)
public:
    /// @brief Constructor
    /// @param name Server name
    /// @param parent Parent object
    /// @note Creates its own iINCEngine internally
    explicit iINCServer(const iStringView& name, iObject *parent = IX_NULLPTR);
    virtual ~iINCServer();

    /// Start listening on specified URL(s)
    /// @param url Format: "tcp://0.0.0.0:port" or "pipe:///path/to/socket"
    ///            Multiple URLs can be separated by semicolons:
    ///            "unix:///tmp/inc.sock;tcp://0.0.0.0:5000;udp://0.0.0.0:5001"
    /// @return 0 on success, negative on error
    int listenOn(const iStringView& url);

    /// Stop server and close all connections
    void close();

    /// Check if server is listening
    bool isListening() const { return m_listening; }

    /// Set server configuration
    /// @param config Configuration object
    /// @note Ignored while listening, since the IO thread reads it; call before listenOn()
    void setConfig(const iINCServerConfig& config);

    /// Get connection by ID; IO thread only
    /// @param connId Connection identifier
    /// @return Connection object, or nullptr if not found or called from another thread
    iINCConnection* connection(xuint32 connId) const;

    /// Format aggregated metrics from all connection protocols
    /// @param perConnection If true, also include per-connection breakdown
    /// @note Off the IO thread this blocks until the IO thread has collected the metrics
    iString dumpMetrics(bool perConnection = false) const;

// signals:
    /// Emitted when a client connection is accepted, before its handshake
    void clientConnected(iINCConnection* conn);

    /// Emitted when a client completed its handshake and was admitted
    void clientReady(iINCConnection* conn);

    /// Emitted when client disconnects
    void clientDisconnected(iINCConnection* conn);

    /// Emitted when stream/channel is opened by a client
    /// @param conn Client connection that requested the channel
    /// @param channelId Allocated channel identifier
    /// @param mode Channel mode (MODE_READ, MODE_WRITE, or both)
    void streamOpened(iINCConnection* conn, xuint32 channelId, iString name, xuint32 mode);

    /// Emitted when stream/channel is closed by a client
    /// @param conn Client connection that released the channel
    /// @param channelId Channel identifier that was released
    void streamClosed(iINCConnection* conn, xuint32 channelId);

protected:
    /// Override this to handle method calls from clients
    /// @param conn Client connection (identifies sender)
    /// @param seqNum Sequence number (CRITICAL: needed for async replies!)
    /// @param method Method name
    /// @param version Method version
    /// @param args Method arguments
    /// @return Method result (will be sent to client immediately)
    /// @note For async processing:
    ///       1. Store seqNum and conn for later
    ///       2. Return empty iByteArray immediately
    ///       3. When done, call sendMethodReply(conn, seqNum, result)
    /// @note Answer every call exactly once: calls still waiting for sendMethodReply() count
    ///       against iINCServerConfig::maxPendingCallsPerConnection() for up to
    ///       iINCServerConfig::clientTimeoutMs(), and a call that repeats the sequence of one of
    ///       them is not handed over again
    virtual void handleMethod(iINCConnection* conn, xuint32 seqNum, const iString& method, xuint16 version, const iByteArray& args) = 0;
    void sendMethodReply(iINCConnection* conn, xuint32 seqNum, xint32 errorCode, const iByteArray& result);

    /// Override this to handle binary data received from a client on a channel
    /// @param conn Client connection that sent the data
    /// @param channelId Channel identifier
    /// @param seqNum Sequence number from the message
    /// @param broadcast True for fire-and-forget data; do not reply
    /// @param data Binary data payload; it may reference the client's shared memory, which it keeps
    ///        from returning to the client's pool while held, and it is not NUL-terminated
    /// @note For async processing:
    ///       1. Store seqNum and conn for later
    ///       2. When done, call sendBinaryReply(conn, channelId, seqNum, broadcast, written)
    iSharedDataPointer<iINCOperation> sendBinaryData(iINCConnection* conn, xuint32 channel, xint64 pos, const iByteArray& data);
    virtual void handleBinaryData(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, const iByteArray& data) = 0;
    void sendBinaryReply(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint32 written);

    /// Called when a message is received from a client connection
    /// @note Override in iINCRouter to intercept and forward messages
    virtual void onConnectionMessageReceived(iINCConnection* conn, const iINCMessage& msg);
    virtual void onConnectionClosed(iINCConnection* conn);

    /// Counts a connection whose handshake succeeded as established; call before acknowledging it
    /// @return false if a connection limit refused it; the connection then says BYEBYE
    bool admitEstablished(iINCConnection* conn);

    /// Refuses a client's handshake with a BYEBYE of errorCode; any peer can provoke this, so it
    /// is counted in dumpMetrics(), and the reason only logged, at a bounded rate
    void refuseHandshake(iINCConnection* conn, xint32 errorCode, const iString& reason);

    /// Ends a connection that broke the protocol with a BYEBYE of INC_ERROR_PROTOCOL_ERROR,
    /// counted and logged like refuseHandshake()
    void closeOnViolation(iINCConnection* conn, const iString& reason);

    /// Override this to handle subscription requests
    /// @param conn Client connection
    /// @param pattern Event pattern (e.g., "system.*")
    /// @return true to allow, false to deny
    virtual bool handleSubscribe(iINCConnection* conn, const iString& pattern);

    /// Broadcast event to all subscribed clients
    /// @param eventName Event identifier
    /// @param version Event version
    /// @param data Event payload
    void broadcastEvent(const iStringView& eventName, xuint16 version, const iByteArray& data);

    /// Shared memory from the global pool for sendBinaryData(), or a null array when none is available
    /// @note Fill it through data() before sending it: it holds the only reference until then, so
    ///       data() writes the shared block in place. After sending, data() copies it first.
    iByteArray acquireBuffer(xsizetype size);

    iThread* ioThread() const { return m_ioThread; }
    iINCEngine* engine() const { return m_engine; }

private:
    void handleCustomer(xintptr action);
    iString collectMetrics(bool perConnection) const;
    void handleListenersLost(xuint32 session, xint32 errorCode);
    void expireHandshake(xuint32 connId);
    void checkLiveness();
    void handleNewConnection(iINCDevice* clientDevice);
    void onClientDisconnected(iINCConnection* conn);
    void notifyClientDisconnected(iSharedPtr<iObject> connection);
    void dispatchConnectionMessage(iINCConnection* conn, const iINCMessage& msg);
    void replyMethod(iINCConnection* conn, xuint32 seqNum, xint32 errorCode, const iByteArray& result);
    void handleHandshake(iINCConnection* conn, const iINCMessage& msg);
    void handleMethodCall(iINCConnection* conn, const iINCMessage& msg);
    void handleStreamOpen(iINCConnection* conn, const iINCMessage& msg);
    void handleStreamClose(iINCConnection* conn, const iINCMessage& msg);
    void handleSubscribeRequest(iINCConnection* conn, const iINCMessage& msg);
    void handleUnsubscribeRequest(iINCConnection* conn, const iINCMessage& msg);
    void onConnectionBinaryData(iINCConnection* conn, xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data);
    void onConnectionErrorOccurred(iINCConnection* conn, xint32 errorCode);

    bool            m_listening;
    xuint32         m_listenSession;    ///< Counts listenOn() calls, so stale notices of a closed session are ignored
    iINCServerConfig m_config;          ///< Server configuration
    iINCEngine*     m_engine;           ///< Owned engine instance
    iThread*        m_ioThread;         ///< Thread for handling I/O operations
    iINCSupervisor* m_supervisor;       ///< Admission and liveness of this listening session; lives on the IO thread
    iAtomicCounter<xuint32> m_nextChannelId;    ///< Global channel ID generator (server-wide unique, thread-safe atomic)
    std::vector<iINCDevice*> m_listenDevices;  ///< Listening sockets in ioThread

    // Connection tracking
    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuint32, iINCConnection*> ConnectionMap;
    #else
    typedef std::map<xuint32, iINCConnection*> ConnectionMap;
    #endif
    ConnectionMap m_connections;  ///< work in ioThread

    iSharedDataPointer<iMemPool> m_globalPool;

    friend class _iINCPStream;
    IX_DISABLE_COPY(iINCServer)
};

} // namespace iShell

#endif // IINCSERVER_H
