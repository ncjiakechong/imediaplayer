/////////////////////////////////////////////////////////////////
/// Copyright 2018-2025
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincserverconfig.h
/// @brief   Server-side configuration for INC framework
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCSERVERCONFIG_H
#define IINCSERVERCONFIG_H

#include <core/utils/istring.h>

namespace iShell {

/// @brief Server-side configuration
/// @details Provides configuration options for INC server
/// @note Not a singleton - multiple instances can coexist (multi-server support)
/// @note Lightweight value object suitable for copying
class IX_CORE_EXPORT iINCServerConfig
{
public:
    /// Version negotiation policy
    enum VersionPolicy {
        Strict = 0,        ///< Exact version match required
        Compatible = 1,    ///< Within min-max range
        Permissive = 2     ///< Accept any version
    };

    /// Encryption requirement level
    enum EncryptionRequirement {
        Optional = 0,      ///< Encryption optional
        Preferred = 1,     ///< Prefer encrypted connections
        Required = 2       ///< Only encrypted connections
    };

    /// Constructor with default values
    iINCServerConfig();

    /// Destructor
    ~iINCServerConfig() {}

    /// Load configuration from file
    /// @param configFile Path to configuration file (empty = use default path)
    void load(const iString& configFile = iString());

    /// Serialize configuration to string (for debugging)
    iString dump() const;

    // ===== Protocol Version Policy =====
    VersionPolicy versionPolicy() const { return m_versionPolicy; }
    void setVersionPolicy(VersionPolicy policy) { m_versionPolicy = policy; }

    xuint16 protocolVersionCurrent() const { return m_protocolVersionCurrent; }
    xuint16 protocolVersionMin() const { return m_protocolVersionMin; }
    xuint16 protocolVersionMax() const { return m_protocolVersionMax; }
    void setProtocolVersionRange(xuint16 current, xuint16 min, xuint16 max) {
        m_protocolVersionCurrent = current;
        m_protocolVersionMin = min;
        m_protocolVersionMax = max;
    }

    // ===== Connection Limits =====
    // A client is a unix user or an IP address (IPv6 per /64). Loopback peers, peers running as
    // the server's own user and trustedClients() only count toward the global limits. Stream
    // (TCP, unix) and datagram (UDP, RTP) connections are counted apart, each against the full
    // limits, since the source of a datagram can be forged. The per-client limits count the
    // connections of listeners that accept on one IO thread together (see ioThreadPoolSize()); the
    // global limits cover the whole server. A value <= 0 is unlimited.

    /// Connections that completed their handshake; one more is refused with a BYEBYE of INC_ERROR_TOO_MANY_CONNS
    int maxConnections() const { return m_maxConnections; }
    void setMaxConnections(int max) { m_maxConnections = max; }

    /// Connections that completed their handshake, per client
    int maxConnectionsPerClient() const { return m_maxConnectionsPerClient; }
    void setMaxConnectionsPerClient(int max) { m_maxConnectionsPerClient = max; }

    /// Connections still in their handshake; while the limit is reached the server stops accepting
    /// and lets new connections wait in the listen backlog
    int maxPendingConnections() const { return m_maxPendingConnections; }
    void setMaxPendingConnections(int max) { m_maxPendingConnections = max; }

    /// Connections still in their handshake, per client; more are closed right after accept
    int maxPendingConnectionsPerClient() const { return m_maxPendingConnectionsPerClient; }
    void setMaxPendingConnectionsPerClient(int max) { m_maxPendingConnectionsPerClient = max; }

    /// Clients exempt from the per-client limits, such as a Router that brings many clients over
    /// one address; entries separated by ';': "192.0.2.7", "10.1.0.0/16", "2001:db8:1::/48" or
    /// "uid:1000". Malformed entries are logged and ignored when the server starts listening.
    iString trustedClients() const { return m_trustedClients; }
    void setTrustedClients(const iString& clients) { m_trustedClients = clients; }

    // ===== Per-Connection Quotas (<= 0 is unlimited) =====

    /// Streams one connection may have open; a further STREAM_OPEN is answered with an
    /// INC_MSG_STREAM_OPEN_ACK that carries only the int32 INC_ERROR_RESOURCE_UNAVAILABLE
    int maxChannelsPerConnection() const { return m_maxChannelsPerConnection; }
    void setMaxChannelsPerConnection(int max) { m_maxChannelsPerConnection = max; }

    /// Event patterns one connection may subscribe to; a further SUBSCRIBE is answered with INC_ERROR_RESOURCE_UNAVAILABLE
    int maxSubscriptionsPerConnection() const { return m_maxSubscriptionsPerConnection; }
    void setMaxSubscriptionsPerConnection(int max) { m_maxSubscriptionsPerConnection = max; }

    /// Method calls of one connection still waiting for sendMethodReply(); further calls fail at
    /// once with INC_ERROR_RESOURCE_UNAVAILABLE. A call left unanswered for clientTimeoutMs()
    /// stops counting, so a server that drops some calls does not lock a client out for good.
    /// While the limit is on, a call repeating the sequence of one still waiting is dropped, so a
    /// duplicated datagram never runs a call twice; <= 0 turns both off.
    int maxPendingCallsPerConnection() const { return m_maxPendingCallsPerConnection; }
    void setMaxPendingCallsPerConnection(int max) { m_maxPendingCallsPerConnection = max; }

    // ===== Resource Limits =====
    xuint32 sharedMemorySize() const { return m_sharedMemorySize; }
    void setSharedMemorySize(xuint32 size) { m_sharedMemorySize = size; }

    xuint32 sharedMemoryBlockSize() const { return m_sharedMemoryBlockSize; }
    void setSharedMemoryBlockSize(xuint32 size) { m_sharedMemoryBlockSize = size; }

    bool disableSharedMemory() const { return m_disableSharedMemory; }
    void setDisableSharedMemory(bool disable) { m_disableSharedMemory = disable; }

    xuint16 sharedMemoryType() const { return m_sharedMemoryType; }
    void setSharedMemoryType(xuint16 type) { m_sharedMemoryType = type; }

    iByteArray sharedMemoryName() const { return m_sharedMemoryName; }
    void setSharedMemoryName(const iByteArray& name) { m_sharedMemoryName = name; }

    // ===== Security =====
    EncryptionRequirement encryptionRequirement() const { return m_encryptionRequirement; }
    void setEncryptionRequirement(EncryptionRequirement req) { m_encryptionRequirement = req; }

    iString certificatePath() const { return m_certificatePath; }
    void setCertificatePath(const iString& path) { m_certificatePath = path; }

    iString privateKeyPath() const { return m_privateKeyPath; }
    void setPrivateKeyPath(const iString& path) { m_privateKeyPath = path; }

    // ===== Timeouts =====

    /// Time from accept until the handshake must be complete; traffic does not extend it (<= 0: no limit)
    int handshakeTimeoutMs() const { return m_handshakeTimeoutMs; }
    void setHandshakeTimeoutMs(int timeout) { m_handshakeTimeoutMs = timeout; }

    /// Liveness of established connections (<= 0: disabled). A peer that sent nothing for half of
    /// it is pinged; it is closed once nothing arrived for all of it, or once data queued for it
    /// made no progress for all of it.
    int clientTimeoutMs() const { return m_clientTimeoutMs; }
    void setClientTimeoutMs(int timeout) { m_clientTimeoutMs = timeout; }

    /// @deprecated Not used by the server; kept for source compatibility
    int exitIdleTimeMs() const { return m_exitIdleTimeMs; }
    void setExitIdleTimeMs(int time) { m_exitIdleTimeMs = time; }

    /// Protocol operation timeout (handshake, ping-pong, etc.)
    int protocolTimeoutMs() const { return m_protocolTimeoutMs; }
    void setProtocolTimeoutMs(int timeout) { m_protocolTimeoutMs = timeout; }

    // ===== Performance =====
    bool highPriority() const { return m_highPriority; }
    void setHighPriority(bool enable) { m_highPriority = enable; }

    int niceLevel() const { return m_niceLevel; }
    void setNiceLevel(int level) { m_niceLevel = level; }

    // ===== Threading =====
    // Each listen URL forms a cluster: its listener accepts on one IO thread, and its stream
    // connections are served on up to clusterThreads() threads leased from a pool shared by all
    // listeners. Every cluster uses the same settings. An accepted connection stays on the thread
    // it was given. With more than one IO thread, the handle*() overrides of different
    // connections may run concurrently.

    /// Runs the server's I/O on threads of its own; without them, on the thread that owns the server
    bool enableIOThread() const { return m_enableIOThread; }
    void setEnableIOThread(bool enable) { m_enableIOThread = enable; }

    /// IO threads of the whole server (default 1: every listener shares one). Listeners accept on
    /// threads of their own while there are enough, and share them round robin otherwise.
    int ioThreadPoolSize() const { return m_ioThreadPoolSize; }
    void setIOThreadPoolSize(int size) { m_ioThreadPoolSize = size; }

    /// Threads one listener serves its connections on, the one it accepts on included (default 1).
    /// A datagram listener always uses one, since its peers share the listener's socket.
    int clusterThreads() const { return m_clusterThreads; }
    void setClusterThreads(int threads) { m_clusterThreads = threads; }

    /// Connections the least busy thread of a listener serves before the listener leases another
    /// (default 64). A leased thread goes back to the pool once it serves no connection, where any
    /// listener may lease it; one the listener can do without takes no new connections.
    int clusterSpawnThreshold() const { return m_clusterSpawnThreshold; }
    void setClusterSpawnThreshold(int connections) { m_clusterSpawnThreshold = connections; }

    /// How long a pool thread no listener uses waits before it ends (<= 0: never, the default)
    int ioThreadIdleTimeoutMs() const { return m_ioThreadIdleTimeoutMs; }
    void setIOThreadIdleTimeoutMs(int timeout) { m_ioThreadIdleTimeoutMs = timeout; }

private:
    // Protocol version policy
    VersionPolicy m_versionPolicy;
    xuint16 m_protocolVersionCurrent;
    xuint16 m_protocolVersionMin;
    xuint16 m_protocolVersionMax;

    // Connection limits
    int m_maxConnections;
    int m_maxConnectionsPerClient;
    int m_maxPendingConnections;
    int m_maxPendingConnectionsPerClient;
    iString m_trustedClients;

    // Per-connection quotas
    int m_maxChannelsPerConnection;
    int m_maxSubscriptionsPerConnection;
    int m_maxPendingCallsPerConnection;

    // Resource limits
    bool m_disableSharedMemory;
    xuint16 m_sharedMemoryType;
    xuint32 m_sharedMemorySize;  // 4 MB
    xuint32 m_sharedMemoryBlockSize;
    iByteArray m_sharedMemoryName;  // Default shared memory name

    // Security
    EncryptionRequirement m_encryptionRequirement;
    iString m_certificatePath;
    iString m_privateKeyPath;

    // Timeouts
    int m_handshakeTimeoutMs;  // 10 seconds
    int m_clientTimeoutMs;  // 60 seconds
    int m_exitIdleTimeMs;      // Never exit
    int m_protocolTimeoutMs; // 500ms for protocol operations (handshake, ping-pong)

    // Performance
    bool m_highPriority;
    int m_niceLevel;

    // Threading
    bool m_enableIOThread;  // Default: enabled for thread safety
    int m_ioThreadPoolSize;
    int m_clusterThreads;
    int m_clusterSpawnThreshold;
    int m_ioThreadIdleTimeoutMs;
};

} // namespace iShell

#endif // IINCSERVERCONFIG_H
