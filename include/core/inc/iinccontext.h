/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iinccontext.h
/// @brief   Client connection context with auto-reconnect
/// @details INC (Inter Node Communication) Framework - Core Features:
///          - Asynchronous Operations: Non-blocking async RPC with callback
///          - Shared Memory: Zero-copy large data transfer via shared memory streams
///          - Lock-Free: Lock-free queue for high-performance message passing
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCCONTEXT_H
#define IINCCONTEXT_H

#include <core/inc/iinccontextconfig.h>
#include <core/inc/iincconnection.h>
#include <core/inc/iincerror.h>
#include <core/thread/ithread.h>
#include <core/utils/ibytearray.h>
#include <core/utils/istring.h>

namespace iShell {

class iINCEngine;

/// @brief Client-side connection context
/// @details Manages connection lifecycle, async operations, and auto-reconnect.
///          Owns its own iINCEngine instance.
///
/// @par Threading
/// Every method, and every iINCStream attached to the context, belongs to the thread that owns
/// the context. With the IO thread enabled the connection runs there, and results and signals
/// are delivered back to the owner thread.
///
/// @par Reconnecting
/// A connection that fails, or that the server ends with a BYEBYE, is retried as configured in
/// iINCContextConfig, with all the retries again after every connectTo(); the reason the server
/// gives is logged as a warning. A refusal no retry can
/// change (INC_ERROR_PROTOCOL_MISMATCH, INC_ERROR_HANDSHAKE_FAILED, INC_ERROR_AUTH_FAILED,
/// INC_ERROR_ACCESS_DENIED, INC_ERROR_SERVER_NOT_FOUND or INC_ERROR_HOP_LIMIT_EXCEEDED, from the
/// server or from the context checking the server's handshake) leaves the context in
/// STATE_FAILED; a refused direct attempt still falls back to the router given to connectTo().
/// Slots of stateChanged() and disconnected() may call connectTo(): the context then schedules no
/// retry of its own, and drops whatever the replaced connection still had queued.
///
/// @par Key Features:
/// - **Asynchronous**: Non-blocking async RPC calls with callbacks
/// - **Shared Memory**: Zero-copy binary data transfer via iINCStream
/// - **Lock-Free**: High-performance lock-free message queues
class IX_CORE_EXPORT iINCContext : public iObject
{
    IX_OBJECT(iINCContext)
public:
    /// Connection state
    enum State {
        STATE_READY,          ///< ready
        STATE_CONNECTING,     ///< Establishing connection
        STATE_AUTHORIZING,    ///< Authenticating
        STATE_CONNECTED,      ///< Connected
        STATE_FAILED,         ///< Connection failed
        STATE_TERMINATED      ///< Connection closed
    };

    /// @brief Constructor
    /// @param name Client application name
    /// @param parent Parent object
    /// @note Creates its own iINCEngine internally
    explicit iINCContext(const iStringView& name, iObject *parent = IX_NULLPTR);
    virtual ~iINCContext();

    /// Set context configuration
    /// @param config Configuration object
    /// @note Ignored while a connection is being set up or up, since its IO thread reads the
    ///       configuration; between attempts it applies from the next one. A context that gave up,
    ///       in STATE_FAILED or STATE_TERMINATED, stays so; connectTo() starts over under it.
    void setConfig(const iINCContextConfig& config);

    /// Connect to server at specified URL
    /// Always tries direct connection to serverUrl first.
    /// If direct connection fails asynchronously (e.g. handshake rejected),
    /// falls back to connecting through routerUrl.
    /// Once a method succeeds, it is solidified for reconnection.
    /// @param serverUrl Target server URL (e.g. "tcp://host:port")
    /// @param routerUrl Optional Router URL for fallback
    /// @return 0 on success (connection attempt started), negative on error
    int connectTo(const iStringView& serverUrl, const iStringView& routerUrl = iStringView());

    /// Tells the server the connection ends, in a BYEBYE_ACK that is not answered, then closes it at once
    void close();

    /// Get current connection state
    State state() const;

    /// Subscribe to server events matching pattern
    /// @param pattern Event name pattern (e.g., "system.*")
    /// @return Operation handle for tracking
    iSharedDataPointer<iINCOperation> subscribe(iStringView pattern);

    /// Unsubscribe from event pattern
    /// @param pattern Event pattern to unsubscribe
    iSharedDataPointer<iINCOperation> unsubscribe(iStringView pattern);

    /// Ping-pong to verify peer connectivity
    /// @return Operation handle for tracking (success = peer alive, failure = timeout/disconnected)
    iSharedDataPointer<iINCOperation> pingpong();

    /// Get server protocol version
    xuint32 getServerProtocolVersion() const { return m_connection ? m_connection->peerProtocolVersion() : 0; }

    /// Get server name
    iString getServerName() const { return m_connection ? m_connection->peerName() : iString(); }

    /// Check if connection is to local server
    bool isLocal() const;

// signals:
    /// Emitted when connection state changes
    /// @param previous Previous state before change
    /// @param current New current state
    void stateChanged(State previous, State current);
    void disconnected();
    void eventReceived(iString eventName, xuint16 version, iByteArray data);

protected:
    bool event(iEvent* e) IX_OVERRIDE;

    /// Access the dedicated I/O thread after connectTo() creates it.
    iThread* ioThread() const { return m_ioThread; }

    /// Call remote method asynchronously (protected - for subclass use)
    /// @param method Method name
    /// @param version Method version for compatibility control
    /// @param args Serialized arguments
    /// @param timeout Operation timeout in ms (0 = no timeout)
    /// @return Operation handle for tracking
    /// @note Subclasses should wrap this with typed method calls
    iSharedDataPointer<iINCOperation> callMethod(iStringView method, xuint16 version, const iByteArray& args, xint64 timeout = 1000);

private:
    void onMessageReceived(iINCConnection* conn, const iINCMessage& msg);
    void onErrorOccurred(iINCConnection* conn, xint32 errorCode);

    void handleHandshakeAck(iINCConnection* conn, const iINCMessage& msg);
    void handleStreamOpenAck(iINCConnection* conn, const iINCMessage& msg);
    void releaseUnclaimedChannel(iINCConnection* conn, xuint32 channelId);
    void handleEvent(iINCConnection* conn, const iINCMessage& msg);
    void handleByebye(iINCConnection* conn, xint32 errorCode, xuint32 answer);
    /// Takes the context up once the handshake of conn succeeded, on the context's thread
    void handshakeCompleted(iINCConnection* conn);
    /// Ends the retries after a refusal no retry can change; a refused direct attempt still leaves
    /// the router given to connectTo(), and only it, to be tried
    void noteFinalRefusal(xint32 errorCode);
    void scheduleReconnect();

    /// Delay before the next reconnect attempt: exponential backoff with full jitter
    xint64 nextReconnectDelay();

    /// Ends the session in @a state at once; with @a sayByebye the server is told why first, in a
    /// BYEBYE_ACK of @a errorCode, which it would not learn from a datagram transport until its timeout.
    void doClose(State state, bool sayByebye = false, xint32 errorCode = INC_OK, xuint32 answer = 0);

    /// Establish transport connection and start handshake to the given URL
    int doConnect(const iStringView& url);

    /// Set state and emit stateChanged signal with previous state
    void setState(State newState);

    /// Request channel allocation from server (async, non-blocking)
    /// @param mode Channel mode (MODE_READ, MODE_WRITE, or both)
    /// @return Operation handle to track async request
    /// @note Returns immediately, set callback to get result
    iSharedDataPointer<iINCOperation> requestChannel(const iString& name, xuint32 mode);

    /// Request channel release to server (async, non-blocking)
    /// @param channelId Channel ID to release
    /// @return Operation handle to track async request
    /// @note Returns immediately, set callback to get result
    iSharedDataPointer<iINCOperation> releaseChannel(xuint32 channelId);

    /// Register channel for stream
    xuint32 registerChannel(iINCChannel* channel);

    /// Unregister channel for stream
    iINCChannel* unregisterChannel(xuint32 channelId);

    /// Send binary data with zero-copy optimization via shared memory
    iSharedDataPointer<iINCOperation> sendBinaryData(xuint32 channel, xint64 pos, const iByteArray& data);

    /// Shared memory from the connection's pool for sendBinaryData(), or a null array
    iByteArray acquireBuffer(xsizetype size);

    /// feedback server that data chunk has been received
    void ackDataReceived(xuint32 channel, xuint32 seqNum, xint32 size);

    static void onHandshakeTimeout(iINCOperation* operation, void* userData);
    void handshakeOperationFinished(iSharedDataPointer<iINCOperation> operation);

    /// Stream channel operations complete on any thread; this hops back to the context thread.
    static void onStreamOperationFinished(iINCOperation* operation, void* userData);
    void streamOperationFinished(iSharedDataPointer<iINCOperation> operation);
    void streamOperationDone(iSharedDataPointer<iINCOperation> operation);

    /// Channel lookup and stream delivery run on the context thread, never the IO thread.
    void onBinaryDataReceived(xuint32 channelId, xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data);

    /// Which way connectTo() reaches the server: directly first, then by turns through the router
    /// given, until one way answers, which reconnecting keeps from then on
    enum ConnectPath {
        PATH_NONE,          ///< connectTo() was not called yet
        PATH_TRY_DIRECT,
        PATH_TRY_ROUTER,
        PATH_DIRECT,        ///< The server answered directly; reconnecting goes direct only
        PATH_ROUTER         ///< The router answered, or the server refused this client directly; reconnecting goes through the router only
    };

    /// Whether the current or the next attempt goes through the router
    bool viaRouter() const { return (PATH_TRY_ROUTER == m_connectPath) || (PATH_ROUTER == m_connectPath); }
    /// Whether the direct attempt is under way or failed, with the router still to be tried
    bool routerFallbackDue() const { return (PATH_TRY_DIRECT == m_connectPath) && !m_routerUrl.isEmpty(); }

    iINCContextConfig m_config;     ///< Read by the IO thread while a connection lives, its handshake through a pointer
    iINCEngine* const m_engine;     ///< Owned engine
    iINCConnection* m_connection;   ///< connection handler
    iThread*        m_ioThread;     ///< IO thread for network operations
    State           m_state;        ///< Where the connection is; state() reports FAILED and TERMINATED as CONNECTING while a retry is due
    State           m_reportedState;   ///< The state() that stateChanged() reported last
    iString         m_serverUrl;       ///< Target server URL from connectTo
    iString         m_routerUrl;       ///< Router URL from connectTo
    ConnectPath     m_connectPath;

    // Auto-reconnect timer ID (using iObject::startTimer/killTimer)
    int             m_reconnectTimerId;
    int             m_reconnectAttempts;  ///< Retries since connectTo() or the last connection; they set the backoff and end at maxReconnectAttempts(), at once after close() or a refusal no retry can change
    int             m_connectTimerId;   ///< Bounds the current connection attempt
    xuint32         m_jitterState;      ///< Per-context PRNG, so contexts dropped together do not retry together

    iSharedDataPointer<iINCOperation> m_handshakeOp;  ///< The handshake request in flight, whose callback comes back to this context

    friend class iINCStream;
    IX_DISABLE_COPY(iINCContext)
};

} // namespace iShell

#endif // IINCCONTEXT_H
