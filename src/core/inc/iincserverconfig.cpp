/////////////////////////////////////////////////////////////////
/// Copyright 2018-2025
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincserverconfig.cpp
/// @brief   Server-side configuration implementation
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <core/io/ilog.h>
#include <core/inc/iincserverconfig.h>

#define ILOG_TAG "ix_inc"

namespace iShell {

iINCServerConfig::iINCServerConfig()
    : m_versionPolicy(Compatible)
    , m_protocolVersionCurrent(1)
    , m_protocolVersionMin(1)
    , m_protocolVersionMax(1)
    , m_maxConnections(100)
    , m_maxConnectionsPerClient(10)
    , m_maxPendingConnections(32)
    , m_maxPendingConnectionsPerClient(8)
    , m_maxChannelsPerConnection(256)
    , m_maxSubscriptionsPerConnection(256)
    , m_maxPendingCallsPerConnection(256)
    , m_disableSharedMemory(false)
    #ifdef __ANDROID__
    , m_sharedMemoryType(MEMTYPE_SHARED_MEMFD | MEMTYPE_PRIVATE)
    #else
    , m_sharedMemoryType(MEMTYPE_SHARED_POSIX | MEMTYPE_PRIVATE)
    #endif
    , m_sharedMemorySize(4 * 1024 * 1024)
    , m_sharedMemoryBlockSize(0)
    , m_sharedMemoryName("ix-shm")
    , m_encryptionRequirement(Optional)
    , m_handshakeTimeoutMs(10000)
    , m_clientTimeoutMs(60000)
    , m_exitIdleTimeMs(-1)
    , m_protocolTimeoutMs(500)
    , m_highPriority(false)
    , m_niceLevel(-11)
    , m_enableIOThread(true)
    , m_ioThreadPoolSize(1)
    , m_clusterThreads(1)
    , m_clusterSpawnThreshold(64)
    , m_ioThreadIdleTimeoutMs(0)
{
}

void iINCServerConfig::load(const iString& configFile)
{
    // Configuration structure is fully defined with 14+ fields (see dump() method).
    // File parsing is not yet implemented - currently using default values.
    // Supported fields: listenAddress, systemInstance, versionPolicy, protocolVersion*,
    // maxConnections*, maxPendingConnections*, trustedClients, per-connection quotas,
    // sharedMemory settings, maxMessageSize, encryptionRequirement, handshakeTimeout,
    // clientTimeout, priority settings, enableIOThread and the IO thread pool
    // TODO: Add JSON/INI/YAML parser to load configuration from file
    if (!configFile.isEmpty()) {
        ilog_warn(ILOG_TAG, "Config file specified but parsing not implemented:", configFile);
    }
}

iString iINCServerConfig::dump() const
{
    static const char* policyNames[] = { "Strict", "Compatible", "Permissive" };
    static const char* encryptNames[] = { "Optional", "Preferred", "Required" };

    iString result = "=== INC Server Configuration ===\n";

    result += iString::asprintf("Version Policy: %s\n", policyNames[m_versionPolicy]);
    result += iString::asprintf("Protocol Version: %d (range: %d-%d)\n",
                                m_protocolVersionCurrent, m_protocolVersionMin, m_protocolVersionMax);
    result += iString::asprintf("Max Connections: %d\n", m_maxConnections);
    result += iString::asprintf("Max Connections Per Client: %d\n", m_maxConnectionsPerClient);
    result += iString::asprintf("Max Pending Connections: %d\n", m_maxPendingConnections);
    result += iString::asprintf("Max Pending Connections Per Client: %d\n", m_maxPendingConnectionsPerClient);
    result += iString("Trusted Clients: ") + m_trustedClients + iString("\n");
    result += iString::asprintf("Max Channels Per Connection: %d\n", m_maxChannelsPerConnection);
    result += iString::asprintf("Max Subscriptions Per Connection: %d\n", m_maxSubscriptionsPerConnection);
    result += iString::asprintf("Max Pending Calls Per Connection: %d\n", m_maxPendingCallsPerConnection);
    result += iString::asprintf("Disable SHM: %s\n", m_disableSharedMemory ? "true" : "false");
    result += iString::asprintf("SHM Size: %d bytes\n", m_sharedMemorySize);
    result += iString::asprintf("SHM Name: %s\n", m_sharedMemoryName.constData());
    result += iString::asprintf("Encryption Requirement: %s\n", encryptNames[m_encryptionRequirement]);
    result += iString::asprintf("Handshake Timeout: %d ms\n", m_handshakeTimeoutMs);
    result += iString::asprintf("Client Timeout: %d ms\n", m_clientTimeoutMs);
    result += iString::asprintf("Exit Idle Time: %d ms\n", m_exitIdleTimeMs);
    result += iString::asprintf("High Priority: %s\n", m_highPriority ? "true" : "false");
    result += iString::asprintf("Nice Level: %d\n", m_niceLevel);
    result += iString::asprintf("Enable IO Thread: %s\n", m_enableIOThread ? "true" : "false");
    result += iString::asprintf("IO Thread Pool Size: %d\n", m_ioThreadPoolSize);
    result += iString::asprintf("Cluster Threads: %d\n", m_clusterThreads);
    result += iString::asprintf("Cluster Spawn Threshold: %d\n", m_clusterSpawnThreshold);
    result += iString::asprintf("IO Thread Idle Timeout: %d ms\n", m_ioThreadIdleTimeoutMs);

    return result;
}

} // namespace iShell
