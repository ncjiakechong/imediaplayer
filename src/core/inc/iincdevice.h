/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincdevice.h
/// @brief   Base class for INC transport devices
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCDEVICE_H
#define IINCDEVICE_H

#include <core/io/iiodevice.h>
#include <core/inc/iincmessage.h>
#include <core/thread/iatomiccounter.h>

struct sockaddr_storage;

namespace iShell {

class iEventDispatcher;

/// @brief Who a peer is for the server's per-client limits
/// @details An IPv4 address, the /64 prefix of an IPv6 address (a host usually owns a whole
///          prefix), or the user of a local peer; null while the peer is unknown.
struct iINCPeerKey
{
    enum Kind { KIND_NONE, KIND_IPV4, KIND_IPV6, KIND_USER };

    iINCPeerKey() : value(0), kind(KIND_NONE) {}
    iINCPeerKey(Kind k, xuint64 v) : value(v), kind(k) {}

    bool isNull() const { return KIND_NONE == kind; }
    bool operator==(const iINCPeerKey& other) const { return (kind == other.kind) && (value == other.value); }
    bool operator!=(const iINCPeerKey& other) const { return !(*this == other); }
    bool operator<(const iINCPeerKey& other) const { return (kind != other.kind) ? (kind < other.kind) : (value < other.value); }

    xuint64 value;  ///< Host-order IPv4 address, IPv6 prefix or user id
    Kind kind;
};

/// @brief Base class for INC transport devices
/// @details Provides common interface for TCP and Pipe devices
class IX_CORE_EXPORT iINCDevice : public iIODevice
{
    IX_OBJECT(iINCDevice)
public:
    /// @brief Role of the device
    enum Role {
        ROLE_CLIENT,    ///< Client connection (connect to remote)
        ROLE_SERVER     ///< Server socket (accept connections)
    };

    /// @brief What a failed socket call means for a server that keeps serving other peers
    enum SocketFailure {
        FAILURE_RETRY,      ///< Nothing to do yet (EAGAIN)
        FAILURE_TRANSIENT,  ///< Only this call or this peer failed
        FAILURE_RESOURCE,   ///< The process or system ran out of descriptors or memory
        FAILURE_FATAL       ///< The socket itself is unusable
    };

    /// Classifies the errno of a failed accept() or recv()
    static SocketFailure classifySocketError(int error);

    /// @brief Constructor
    /// @param role Device role (client or server)
    /// @param parent Parent object
    explicit iINCDevice(Role role, iObject *parent = IX_NULLPTR);
    virtual ~iINCDevice();

    /// Get device role
    Role role() const { return m_role; }

    /// Get peer address (for logging/debugging)
    /// @param withScheme If true, prefix with transport scheme (e.g. "tcp://", "unix://", "udp://")
    /// @return Peer address string (format depends on transport: "IP:port" for TCP, "path" for Unix socket)
    virtual iString peerAddress(bool withScheme = false) const = 0;

    /// get connction is in local domain
    virtual bool isLocal() const = 0;

    /// Datagram transports carry every peer of a listener over the listener's one socket
    virtual bool isDatagram() const { return false; }

    /// Client identity the server's per-client limits count against
    const iINCPeerKey& peerKey() const { return m_peerKey; }

    /// Loopback peers and peers running as the server's own user only count toward global limits
    bool isTrustedPeer() const { return m_trustedPeer; }

    /// Stream transports send a FIN after the queued data and keep reading; others ignore it
    virtual void shutdownWrite() {}

    /// Listener only: a datagram from an unknown peer is dropped unless it starts a HANDSHAKE
    void setHandshakeRequired(bool required) { m_handshakeRequired = required; }

    /// Datagrams dropped because an unknown peer did not start with a HANDSHAKE; any thread
    xuint64 rejectedDatagrams() const { return m_rejectedDatagrams.value(); }

    /// Start async event monitoring (attach EventSource to dispatcher)
    /// @details Must be called AFTER connecting signals to ensure no events are missed.
    ///          This separates device creation from event monitoring activation.
    /// @param dispatcher The EventDispatcher to attach to. Must not be nullptr
    /// @return true on success, false if dispatcher is nullptr or attachment fails
    virtual bool startEventMonitoring(iEventDispatcher* dispatcher) = 0;

    /// Configure event monitoring capabilities
    /// @details Controls which I/O events should be monitored by the EventSource.
    ///          This hides the internal EventSource implementation from external code.
    /// @param read Enable/disable read event monitoring
    /// @param write Enable/disable write event monitoring
    virtual void configEventAbility(bool read, bool write) = 0;

    /// Write message to device
    /// @param msg Message object to write
    /// @param offset Offset in message payload
    /// @return Bytes written or -1 on error
    virtual xint64 writeMessage(const iINCMessage& msg, xint64 offset) = 0;

// signals:
    /// @brief New connection signal (server mode)
    /// @param client The newly connected client device
    /// @details Emitted when a new client connection is accepted.
    ///          The client device is a child of this server device.
    void newConnection(iINCDevice* client);

    /// Signal emitted when a complete message is received
    void messageReceived(iINCMessage msg);

    void connected();
    void disconnected();
    void errorOccurred(xint32 errorCode);

protected:
    void setPeerIdentity(const iINCPeerKey& key, bool trusted);

    /// Identity of an IP peer; loopback peers are trusted
    void setPeerIdentity(const struct sockaddr_storage& address);

    /// For a listener, whether a datagram from an unknown peer may open a connection
    bool acceptsNewPeer(const char* data, xint64 size);

private:
    Role m_role;  ///< Device role (client or server)
    bool m_trustedPeer;
    bool m_handshakeRequired;
    iAtomicCounter<xuint64> m_rejectedDatagrams;
    iINCPeerKey m_peerKey;

    IX_DISABLE_COPY(iINCDevice)
};

} // namespace iShell

#endif // IINCDEVICE_H
