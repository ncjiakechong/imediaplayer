/////////////////////////////////////////////////////////////////
/// Copyright 2018-2025
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iinccontextconfig.h
/// @brief   Context configuration for INC framework
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCCONTEXTCONFIG_H
#define IINCCONTEXTCONFIG_H

#include <core/utils/istring.h>

namespace iShell {

/// @brief Context configuration
/// @details Provides configuration options for INC context connections
/// @note Not a singleton - multiple instances can coexist
/// @note Lightweight value object suitable for copying
class IX_CORE_EXPORT iINCContextConfig
{
public:
    /// Encryption method
    enum EncryptionMethod {
        NoEncryption = 0,
        TLS_1_2 = 1,
        TLS_1_3 = 2
    };

    /// Constructor with default values
    iINCContextConfig();

    /// Destructor
    ~iINCContextConfig() {}

    /// Load configuration from file
    /// @param configFile Path to configuration file (empty = use default path)
    void load(const iString& configFile = iString());

    /// Serialize configuration to string (for debugging)
    iString dump() const;

    // ===== Connection Settings =====

    iString defaultServer() const { return m_defaultServer; }
    void setDefaultServer(const iString& server) { m_defaultServer = server; }

    // ===== Protocol Version Negotiation =====

    xuint16 protocolVersionCurrent() const { return m_protocolVersionCurrent; }
    xuint16 protocolVersionMin() const { return m_protocolVersionMin; }
    xuint16 protocolVersionMax() const { return m_protocolVersionMax; }
    void setProtocolVersionRange(xuint16 current, xuint16 min, xuint16 max) {
        m_protocolVersionCurrent = current;
        m_protocolVersionMin = min;
        m_protocolVersionMax = max;
    }

    // ===== Transport Options =====

    bool disableSharedMemory() const { return m_disableSharedMemory; }
    void setDisableSharedMemory(bool disable) { m_disableSharedMemory = disable; }

    /// Size of this context's shared memory pool, at most 1 GiB; a server may lower it but never raise it
    xuint32 sharedMemorySize() const { return m_sharedMemorySize; }
    void setSharedMemorySize(xuint32 size) { m_sharedMemorySize = size; }

    xuint32 sharedMemoryBlockSize() const { return m_sharedMemoryBlockSize; }
    void setSharedMemoryBlockSize(xuint32 size) { m_sharedMemoryBlockSize = size; }

    xuint16 sharedMemoryType() const { return m_sharedMemoryType; }
    void setSharedMemoryType(xuint16 type) { m_sharedMemoryType = type; }

    iByteArray sharedMemoryName() const { return m_sharedMemoryName; }
    void setSharedMemoryName(const iByteArray& prefix) { m_sharedMemoryName = prefix; }

    // ===== Encryption Settings =====

    EncryptionMethod encryptionMethod() const { return m_encryptionMethod; }
    void setEncryptionMethod(EncryptionMethod method) { m_encryptionMethod = method; }

    iString certificatePath() const { return m_certificatePath; }
    void setCertificatePath(const iString& path) { m_certificatePath = path; }

    // ===== Auto-Connect Behavior =====

    bool autoReconnect() const { return m_autoReconnect; }
    void setAutoReconnect(bool enable) { m_autoReconnect = enable; }

    /// Base delay of the reconnect backoff: retry n waits a random time up to
    /// min(maxReconnectIntervalMs, reconnectIntervalMs * 2^n)
    int reconnectIntervalMs() const { return m_reconnectIntervalMs; }
    void setReconnectIntervalMs(int interval) { m_reconnectIntervalMs = interval; }

    /// Upper bound of the reconnect backoff
    int maxReconnectIntervalMs() const { return m_maxReconnectIntervalMs; }
    void setMaxReconnectIntervalMs(int interval) { m_maxReconnectIntervalMs = interval; }

    /// Reconnect attempts after a connection is lost or fails, reset once connected
    int maxReconnectAttempts() const { return m_maxReconnectAttempts; }
    void setMaxReconnectAttempts(int attempts) { m_maxReconnectAttempts = attempts; }

    // ===== Timeouts =====

    /// Time one connection attempt may take, from transport connect to completed handshake;
    /// <= 0 uses 3000 ms, since an attempt without a limit could wait forever
    int connectTimeoutMs() const { return m_connectTimeoutMs; }
    void setConnectTimeoutMs(int timeout) { m_connectTimeoutMs = timeout; }

    /// Protocol operation timeout (handshake, ping-pong, etc.)
    int protocolTimeoutMs() const { return m_protocolTimeoutMs; }
    void setProtocolTimeoutMs(int timeout) { m_protocolTimeoutMs = timeout; }

    // ===== Threading =====

    /// Enable IO thread for network operations (default: true)
    /// @note If disabled, all operations run in main thread (single-threaded mode)
    bool enableIOThread() const { return m_enableIOThread; }
    void setEnableIOThread(bool enable) { m_enableIOThread = enable; }

private:
    // Connection settings
    iString m_defaultServer;

    // Protocol version
    xuint16 m_protocolVersionCurrent;
    xuint16 m_protocolVersionMin;
    xuint16 m_protocolVersionMax;

    // Transport options
    bool m_disableSharedMemory;
    xuint16 m_sharedMemoryType;
    xuint32 m_sharedMemorySize;
    xuint32 m_sharedMemoryBlockSize;
    iByteArray m_sharedMemoryName;

    // Encryption settings
    EncryptionMethod m_encryptionMethod;
    iString m_certificatePath;

    // Auto-connect behavior
    bool m_autoReconnect;
    int m_reconnectIntervalMs;
    int m_maxReconnectIntervalMs;
    int m_maxReconnectAttempts;

    // Timeouts
    int m_connectTimeoutMs;
    int m_protocolTimeoutMs;

    // Threading
    bool m_enableIOThread;
};

} // namespace iShell

#endif // IINCCONTEXTCONFIG_H
