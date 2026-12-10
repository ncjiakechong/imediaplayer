/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    irtpdevice.h
/// @brief   RTP-over-UDP transport device for the INC framework.
///          Mirrors iUDPDevice but adds RTP packetization/reassembly so a
///          single INC message may span multiple datagrams (fragmentation).
/// @version 1.0
/////////////////////////////////////////////////////////////////
#ifndef IRTPDEVICE_H
#define IRTPDEVICE_H

#include <map>
#include <vector>
#include <sys/uio.h>
#if __cplusplus >= 201103L
#include <unordered_map>
#endif

#include <core/utils/istring.h>
#include <core/utils/ibytearray.h>
#include "inc/iincdevice.h"

namespace iShell {

class iEventSource;
class iEventDispatcher;
class iRtpClientDevice;
class iINCMessage;
struct iRtpHeader;

/// @brief Puts the INC messages of one RTP source back together from their fragments
/// @details The fragments of a message share a timestamp and carry consecutive sequence numbers; a
///          gap drops the message. Once its INC header is in, the message gets a buffer of exactly
///          its size, so later fragments never move it and its payload pins no more than the message.
class iRtpReassembler
{
public:
    iRtpReassembler();

    /// Takes a copy of a fragment's payload; true when it completed a message, which is then in *msg
    bool add(const iRtpHeader& header, const char* data, xsizetype size, iINCMessage* msg);
    void reset();

private:
    iByteArray m_accum;
    xuint32    m_timestamp;
    xuint16    m_expectSeq;
    bool       m_have;
};

/// @brief RTP-over-UDP INC transport device.
/// @details A datagram transport (like iUDPDevice) whose wire format is RTP
///          (RFC3550). Each INC message is serialized to [header][payload] and
///          fragmented across one or more RTP packets (same SSRC + timestamp,
///          increasing sequence number, marker bit on the final fragment).
///          The receiver reassembles fragments by timestamp + marker and emits
///          messageReceived(). This allows messages larger than a single UDP
///          datagram, which plain iUDPDevice cannot carry.
class IX_CORE_EXPORT iRtpDevice : public iINCDevice
{
    IX_OBJECT(iRtpDevice)
    friend class iRtpEventSource;
public:
    static const char* SCHEME;  ///< "rtp"

    /// How far a message sent as RTP fragments got; a fragment that would block goes out again unchanged
    struct Fragments
    {
        Fragments() : offset(0), total(0), maxPayload(0), timestamp(0), message(0), seq(0), active(false) {}

        xsizetype offset;       ///< Into [INC header][payload]
        xsizetype total;
        xsizetype maxPayload;
        xuint32   timestamp;
        xuint32   message;      ///< INC sequence number of the message
        xuint16   seq;          ///< Of the next fragment
        bool      active;
    };

    explicit iRtpDevice(Role role, iObject* parent = IX_NULLPTR);
    virtual ~iRtpDevice();

    // --- Client mode ---
    int connectToHost(const iString& host, xuint16 port);
    virtual xint64 writeMessage(const iINCMessage& msg, xint64 offset) IX_OVERRIDE;

    // --- Server mode ---
    /// Accepts a local IP, wildcard or interface name. Explicit interface binding
    /// fails if the platform or permissions cannot enforce the restriction.
    int bindOn(const iString& address, xuint16 port);

    /// Drain the socket: decode RTP packets, reassemble, emit messageReceived().
    void processRx();
    void processTx();

    // --- Common ---
    iString peerAddress(bool withScheme = false) const IX_OVERRIDE;
    bool isLocal() const IX_OVERRIDE;
    bool isDatagram() const IX_OVERRIDE { return true; }

    iString localAddress() const { return m_localAddr; }
    xuint16 localPort() const { return m_localPort; }
    int socketDescriptor() const { return m_sockfd; }

    bool startEventMonitoring(iEventDispatcher* dispatcher) IX_OVERRIDE;
    void configEventAbility(bool read, bool write) IX_OVERRIDE;
    int  eventAbility() const { return m_monitorEvents; }
    void eventAbilityUpdate();

    bool setNonBlocking(bool nonBlocking);

    /// Configure the maximum RTP payload (fragment) size in bytes.
    void setMaxPayloadSize(xsizetype bytes) { if (bytes > 0) m_maxPayload = bytes; }
    xsizetype maxPayloadSize() const { return m_maxPayload; }

    // iIODevice interface
    bool isSequential() const IX_OVERRIDE { return true; }
    xint64 bytesAvailable() const IX_OVERRIDE;
    /// A listener also ends its peers: each one reports INC_ERROR_DISCONNECTED to its owner, the
    /// receiver of newConnection(), which closes it. Peers are never deleted here.
    void close() IX_OVERRIDE;

    int getSocketError();

    // --- Server multi-client support ---
    /// Send one RTP datagram, gathered from iov, to a specific client address (sockaddr_storage*).
    virtual xint64 sendToClient(const void* clientSockaddr, const struct iovec* iov, int count);
    /// Remove a client device from the routing table (called when it closes).
    void removeClient(iRtpClientDevice* client);

    /// Sends msg as RTP fragments, resuming where tx stands, to client, or to this device's peer when
    /// null. Each fragment goes out behind its RTP header straight from the message. Returns the
    /// message size once all went out, 0 when one would block, and -1 on failure.
    xint64 sendFragments(Fragments& tx, const iINCMessage& msg, xuint32 ssrc, xuint16& seq,
                         xuint32& timestamp, const void* client);

protected:
    iByteArray readData(xint64 maxlen, xint64* readErr) IX_OVERRIDE;
    xint64 writeData(const iByteArray& data) IX_OVERRIDE;
    /// Send one RTP datagram, gathered from iov, to the peer.
    virtual xint64 sendDatagram(const struct iovec* iov, int count);

private:
    bool createSocket(int family);
    bool setSocketOptions();
    void updateLocalInfo();
    bool bindToInterface(const char* ifname);
    void updatePeerFromRaw(const void* srcAddr);   ///< sockaddr_storage*
    void closePeers();

    int            m_sockfd;
    int            m_addrFamily;
    bool           m_isConnected;
    iString        m_peerAddr;
    xuint16        m_peerPort;
    iString        m_localAddr;
    xuint16        m_localPort;
    iEventSource*  m_eventSource;
    int            m_monitorEvents;

    // RTP transmit state
    xuint32        m_ssrc;
    xuint16        m_txSeq;
    xuint32        m_txTimestamp;
    xsizetype      m_maxPayload;
    Fragments      m_tx;

    // RTP receive state
    iByteArray     m_rxBuffer;      ///< Every datagram is received into it; reassembly copies out of it
    iRtpReassembler m_rx;

    // Server multi-client routing (per-peer iRtpClientDevice)
    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuint64, iRtpClientDevice*> ClientMap;
    #else
    typedef std::map<xuint64, iRtpClientDevice*> ClientMap;
    #endif
    ClientMap m_addrToChannel;

    IX_DISABLE_COPY(iRtpDevice)
};

} // namespace iShell

#endif // IRTPDEVICE_H
