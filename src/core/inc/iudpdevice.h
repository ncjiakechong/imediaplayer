/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iudpdevice.h
/// @brief   UDP transport for datagram-based communication
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IUDPDEVICE_H
#define IUDPDEVICE_H

#include <map>
#if __cplusplus >= 201103L
#include <unordered_map>
#endif

#include <core/utils/istring.h>
#include "inc/iincdevice.h"

namespace iShell {

class iEventSource;
class iUDPClientDevice;

/// @brief UDP transport for datagram-based communication
/// @details Unified for both client and server modes.
///          Key features:
///          - Connectionless (no connect/accept)
///          - Datagram-oriented (message boundaries preserved)
///          - Uses iIODevice::m_buffer to solve datagram fragmentation
///          - Compatible with existing iINCProtocol without modification
class IX_CORE_EXPORT iUDPDevice : public iINCDevice
{
    IX_OBJECT(iUDPDevice)
    friend class iUDPEventSource;  // Allow EventSource to access m_serverAccepted
public:
    static const char* SCHEME;  ///< "udp"

    /// @brief Create UDP device
    /// @param role Device role (client or server, mainly for semantic purposes)
    /// @param parent Parent object
    explicit iUDPDevice(Role role, iObject *parent = IX_NULLPTR);
    virtual ~iUDPDevice();

    // --- Client Mode Methods ---

    /// Connect to remote server (sets default destination for send)
    /// @note UDP "connect" only sets default peer, doesn't establish connection
    /// @param host Server hostname or IP
    /// @param port Server port
    /// @return 0 on success, negative on error
    int connectToHost(const iString& host, xuint16 port);

    virtual xint64 writeMessage(const iINCMessage& msg, xint64 offset) IX_OVERRIDE;
    void processRx();

    // --- Server Mode Methods ---

    /// Bind to local address and start receiving (server mode)
    /// @param address Bind address (e.g., "0.0.0.0" for all interfaces)
    /// @param port Port number
    /// @return 0 on success, negative on error
    int bindOn(const iString& address, xuint16 port);

    // --- Common Methods ---

    /// Get peer address (format: "IP:port")
    /// @note For unconnected sockets, returns last received peer
    iString peerAddress(bool withScheme = false) const IX_OVERRIDE;

    /// Get peer IP address only
    iString peerIpAddress() const { return m_peerAddr; }
    xuint16 peerPort() const { return m_peerPort; }

    /// Get local address
    iString localAddress() const { return m_localAddr; }
    xuint16 localPort() const { return m_localPort; }

    /// Get socket descriptor (for internal use by EventSource)
    int socketDescriptor() const { return m_sockfd; }

    /// Start EventSource monitoring
    /// Must be called AFTER connecting signals to avoid race conditions
    /// @param dispatcher The EventDispatcher to attach to. Must not be nullptr
    bool startEventMonitoring(iEventDispatcher* dispatcher) IX_OVERRIDE;

    /// Configure event monitoring capabilities
    /// @param read Enable/disable read event monitoring
    /// @param write Enable/disable write event monitoring
    void configEventAbility(bool read, bool write) IX_OVERRIDE;
    int  eventAbility() const { return m_monitorEvents; }
    void eventAbilityUpdate();

    /// Set socket to non-blocking mode
    bool setNonBlocking(bool nonBlocking);

    /// Set SO_BROADCAST option (enable broadcast packets)
    bool setBroadcast(bool broadcast);

    /// Get maximum datagram size (typically 65507 for IPv4)
    static xint64 maxDatagramSize() { return 65507; }

    // --- Multi-Client Support (Server Mode) ---
    
    /// Send data to specific address (server mode)
    /// @param data Data to send
    /// @param addr Destination address
    /// @return Bytes sent, or -1 on error
    xint64 sendTo(iUDPClientDevice* client, const iINCMessage& msg);
    
    /// Remove client from tracking (called when client device closes)
    /// @param client Client device pointer
    void removeClient(iUDPClientDevice* client);

    // iIODevice interface
    bool isSequential() const IX_OVERRIDE { return true; }
    xint64 bytesAvailable() const IX_OVERRIDE;
    /// A listener also ends its peers: each one reports INC_ERROR_DISCONNECTED to its owner, the
    /// receiver of newConnection(), which closes it. Peers are never deleted here.
    void close() IX_OVERRIDE;

    bool isLocal() const IX_OVERRIDE;
    bool isDatagram() const IX_OVERRIDE { return true; }

    int getSocketError();

    /// Pack sockaddr_storage into xuint64 key for client lookup
    static xuint64 packAddrKey(const struct sockaddr_storage& addr);

    /// @brief Extract IP string and port from sockaddr_storage (IPv4/IPv6)
    static void addrToString(const struct sockaddr_storage& ss, iString& outAddr, xuint16& outPort);

    /// @brief Check if a sockaddr_storage represents a loopback address
    static bool isLoopback(const struct sockaddr_storage& ss);

protected:
    /// Read complete UDP datagram
    /// @note Always reads entire datagram, uses iIODevice::m_buffer for fragmentation
    iByteArray readData(xint64 maxlen, xint64* readErr) IX_OVERRIDE;
    
    /// Write UDP datagram
    xint64 writeData(const iByteArray& data) IX_OVERRIDE;

private:
    bool createSocket(int family);
    bool setSocketOptions();
    void updatePeerInfo(const struct sockaddr_storage& addr);
    void updateLocalInfo();
    void closePeers();

    /// Receives one datagram into m_rxBuffer; returns its size, or -1 once none is left or reading failed
    xsizetype receiveDatagram(struct sockaddr_storage* from);

    /// A listener hands a datagram to the peer of its source, announcing a new source with
    /// newConnection() first
    void routeDatagram(const struct sockaddr_storage& from, const char* data, xsizetype size);

    int                 m_sockfd;
    int                 m_addrFamily;   ///< AF_INET or AF_INET6
    iString             m_peerAddr;
    xuint16             m_peerPort;
    iString             m_localAddr;
    xuint16             m_localPort;
    bool                m_isConnected;  ///< Whether socket has default peer (via connect)
    iEventSource*       m_eventSource;  ///< Internal EventSource

    int                 m_monitorEvents;

    // Multi-client support (server mode only)
    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuint64, iUDPClientDevice*> ClientMap;
    #else
    typedef std::map<xuint64, iUDPClientDevice*> ClientMap;
    #endif
    ClientMap m_addrToChannel;  ///< Client address -> channel ID mapping

    iByteArray m_rxBuffer;      ///< Every datagram is received into it; messages copy their payload out

    IX_DISABLE_COPY(iUDPDevice)
};

} // namespace iShell

#endif // IUDPDEVICE_H
