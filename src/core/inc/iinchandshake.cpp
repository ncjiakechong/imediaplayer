/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iinchandshake.cpp
/// @brief   Handshake protocol implementation
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <cstring>

#include <core/io/ilog.h>
#include <core/inc/iincerror.h>
#include <core/inc/iinctagstruct.h>
#include <core/inc/iinccontextconfig.h>
#include <core/inc/iincserverconfig.h>
#include <core/kernel/icoreapplication.h>
#include <core/utils/idatetime.h>

#include "inc/iinchandshake.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

// Handshake data serialization using iINCTagStruct
// Fields:
// - "protocol_version" (uint32)
// - "node_name" (string)
// - "node_id" (string)
// - "capabilities" (uint32)
// - "auth_token" (bytes, optional)

iByteArray iINCHandshake::serializeHandshakeData(const iINCHandshakeData& data)
{
    iINCTagStruct tags;

    // Serialize in fixed order (no keys - sequential format)
    tags.putUint32(data.protocolVersion);
    tags.putString(data.nodeName);
    tags.putString(data.nodeId);
    tags.putUint32(data.capabilities);

    // Optional auth token - use empty array if not present
    tags.putBytes(data.authToken);

    // Router extension fields
    tags.putString(data.targetServer);
    tags.putUint8(data.hopCount);

    return tags.data();
}

bool iINCHandshake::deserializeHandshakeData(const iByteArray& bytes, iINCHandshakeData& data)
{
    iINCTagStruct tags;
    tags.setData(bytes);

    // Protocol version (required)
    if (!tags.getUint32(data.protocolVersion)
        || !tags.getString(data.nodeName)
        || !tags.getString(data.nodeId)
        || !tags.getUint32(data.capabilities)) {
        // The caller reports the failed handshake
        ilog_debug("Failed to deserialize handshake");
        return false;
    }

    // Auth token (optional - may be empty)
    if (!tags.getBytes(data.authToken)) {
        // Ignore error for optional field
        data.authToken.clear();
    }

    // Router extension fields (optional for backward compatibility)
    if (!tags.getString(data.targetServer)) {
        data.targetServer.clear();
    }
    if (!tags.getUint8(data.hopCount)) {
        data.hopCount = 0;
    }

    return true;
}

iINCHandshake::iINCHandshake(Role role)
    : m_role(role)
    , m_state(STATE_IDLE)
    , m_errorCode(0)
    , m_contextConfig(IX_NULLPTR)
    , m_serverConfig(IX_NULLPTR)
{
    // Generate unique node ID using PID + timestamp
    m_localData.nodeId = iString::asprintf("node_%lld_%lld",
                                           (long long)iCoreApplication::applicationPid(),
                                           (long long)iDateTime::currentSecsSinceEpoch());
}

iINCHandshake::~iINCHandshake()
{
}

void iINCHandshake::setContextConfig(const iINCContextConfig* config)
{
    m_contextConfig = config;
    if (m_role == ROLE_CLIENT && config) {
        buildLocalDataFromConfig();
    }
}

void iINCHandshake::setServerConfig(const iINCServerConfig* config)
{
    m_serverConfig = config;
    if (m_role == ROLE_SERVER && config) {
        buildLocalDataFromConfig();
    }
}

void iINCHandshake::buildLocalDataFromConfig()
{
    if (m_role == ROLE_CLIENT && m_contextConfig) {
        // Client: use configured protocol version
        m_localData.protocolVersion = m_contextConfig->protocolVersionCurrent();

        // Client capabilities based on configuration
        m_localData.capabilities = 0;

        if (!m_contextConfig->disableSharedMemory()) {
            m_localData.capabilities |= iINCHandshakeData::CAP_STREAM;
        }

        if (m_contextConfig->encryptionMethod() != iINCContextConfig::NoEncryption) {
            m_localData.capabilities |= iINCHandshakeData::CAP_ENCRYPTION;
        }

        // Always support multiplexing and file transfer
        m_localData.capabilities |= iINCHandshakeData::CAP_MULTIPLEXING;
        m_localData.capabilities |= iINCHandshakeData::CAP_FILE_TRANSFER;

    } else if (m_role == ROLE_SERVER && m_serverConfig) {
        // Server: use configured protocol version
        m_localData.protocolVersion = m_serverConfig->protocolVersionCurrent();

        // Server capabilities
        m_localData.capabilities = iINCHandshakeData::CAP_MULTIPLEXING |
                                   iINCHandshakeData::CAP_FILE_TRANSFER;

        if (!m_serverConfig->disableSharedMemory()) {
            m_localData.capabilities |= iINCHandshakeData::CAP_STREAM;
        }

        if (m_serverConfig->encryptionRequirement() != iINCServerConfig::Optional) {
            m_localData.capabilities |= iINCHandshakeData::CAP_ENCRYPTION;
        }
    }
}

void iINCHandshake::setLocalData(const iINCHandshakeData& data)
{
    m_localData = data;

    // Ensure we have a node ID
    if (m_localData.nodeId.isEmpty()) {
        m_localData.nodeId = iString::asprintf("node_%lld_%lld",
                                               (long long)iCoreApplication::applicationPid(),
                                               (long long)iDateTime::currentSecsSinceEpoch());
    }
}

iByteArray iINCHandshake::start()
{
    if (ROLE_CLIENT != m_role) {
        // Handshake error: Only client can start
        ilog_error("start() called on server-side handshake, role:", m_role);
        return iByteArray();
    }

    if (STATE_IDLE != m_state && STATE_SENDING != m_state) {
        // Already in progress (SENDING/COMPLETED/FAILED), return empty to indicate error
        ilog_warn("start() called but handshake already in progress, state:", m_state);
        return iByteArray();
    }

    m_state = STATE_SENDING;
    iByteArray data = serializeHandshakeData(m_localData);
    // Client starting handshake

    return data;
}

iByteArray iINCHandshake::processHandshake(const iByteArray& data)
{
    // Reject if handshake already completed or failed (prevent replay)
    if (m_state == STATE_COMPLETED || m_state == STATE_FAILED) {
        ilog_warn("processHandshake() called in terminal state:", m_state);
        return iByteArray();
    }

    // Parse remote handshake data using iINCTagStruct
    if (!deserializeHandshakeData(data, m_remoteData)) {
        m_state = STATE_FAILED;
        m_errorMessage = "Invalid handshake data format";
        m_errorCode = INC_ERROR_INVALID_MESSAGE;
        // Error: handshake failed
        return iByteArray();
    }

    // Received handshake from remote
    // Validate remote data against configuration
    if (!validateRemoteData()) {
        m_state = STATE_FAILED;
        // Error message set by validateRemoteData()
        if (!m_errorCode) m_errorCode = INC_ERROR_HANDSHAKE_FAILED;
        return iByteArray();
    }

    m_state = STATE_COMPLETED;
    if (ROLE_CLIENT == m_role) {
        return iByteArray();
    }

    // Server: received client handshake, send response
    return serializeHandshakeData(m_localData);
}

iByteArray iINCHandshake::response() const
{
    if ((ROLE_SERVER != m_role) || (STATE_COMPLETED != m_state))
        return iByteArray();

    return serializeHandshakeData(m_localData);
}

bool iINCHandshake::validateRemoteData()
{
    do {
        if (m_role != ROLE_CLIENT || !m_contextConfig) break;

        // Client validating server version
        xuint16 serverVersion = m_remoteData.protocolVersion;

        if (serverVersion < m_contextConfig->protocolVersionMin()
            || serverVersion > m_contextConfig->protocolVersionMax()) {
            m_errorCode = INC_ERROR_PROTOCOL_MISMATCH;
            m_errorMessage = iString::asprintf(
                "Incompatible server protocol version: server=%u, acceptable range=[%u, %u]",
                serverVersion,
                m_contextConfig->protocolVersionMin(),
                m_contextConfig->protocolVersionMax());
            return false;
        }

        // Check encryption requirement
        if (m_contextConfig->encryptionMethod() != iINCContextConfig::NoEncryption) {
            if (!m_remoteData.hasCapability(iINCHandshakeData::CAP_ENCRYPTION)) {
                m_errorCode = INC_ERROR_HANDSHAKE_FAILED;
                m_errorMessage = "Server does not support required encryption";
                return false;
            }
        }

        return true;
    } while (false);

    do {
        if (m_role != ROLE_SERVER || !m_serverConfig) break;

        // Server validating client version
        xuint16 clientVersion = m_remoteData.protocolVersion;

        switch (m_serverConfig->versionPolicy()) {
        case iINCServerConfig::Strict:
            if (clientVersion != m_serverConfig->protocolVersionCurrent()) {
                m_errorCode = INC_ERROR_PROTOCOL_MISMATCH;
                m_errorMessage = iString::asprintf(
                    "Strict version policy: client=%u, required=%u",
                    clientVersion,
                    m_serverConfig->protocolVersionCurrent());
                return false;
            }
            break;

        case iINCServerConfig::Compatible:
            if (clientVersion < m_serverConfig->protocolVersionMin() ||
                clientVersion > m_serverConfig->protocolVersionMax()) {
                m_errorCode = INC_ERROR_PROTOCOL_MISMATCH;
                m_errorMessage = iString::asprintf(
                    "Incompatible client protocol version: client=%u, acceptable range=[%u, %u]",
                    clientVersion,
                    m_serverConfig->protocolVersionMin(),
                    m_serverConfig->protocolVersionMax());
                return false;
            }
            break;

        case iINCServerConfig::Permissive:
            if (clientVersion < m_serverConfig->protocolVersionMin() ||
                clientVersion > m_serverConfig->protocolVersionMax()) {
                ilog_notice("Client version ", clientVersion,
                            " outside acceptable range, allowing anyway (permissive policy)");
            }
            break;
        }

        // Check encryption requirement
        switch (m_serverConfig->encryptionRequirement()) {
        case iINCServerConfig::Required:
            if (!m_remoteData.hasCapability(iINCHandshakeData::CAP_ENCRYPTION)) {
                m_errorCode = INC_ERROR_HANDSHAKE_FAILED;
                m_errorMessage = "Client does not support required encryption";
                return false;
            }
            break;

        case iINCServerConfig::Preferred:
            if (!m_remoteData.hasCapability(iINCHandshakeData::CAP_ENCRYPTION)) {
                ilog_notice("Client does not support encryption, falling back to plain connection");
            }
            break;

        case iINCServerConfig::Optional:
            // Accept any encryption capability
            break;
        }

        return true;
    } while (false);

    // No configuration provided, use legacy compatibility check
    if (!isCompatible(m_localData.protocolVersion, m_remoteData.protocolVersion)) {
        m_errorCode = INC_ERROR_PROTOCOL_MISMATCH;
        m_errorMessage = iString::asprintf("Incompatible protocol version: local=%u, remote=%u",
                                            m_localData.protocolVersion,
                                            m_remoteData.protocolVersion);
        return false;
    }

    return true;
}

bool iINCHandshake::isCompatible(xuint32 clientVersion, xuint32 serverVersion)
{
    // Same major version is compatible
    // Version format: 0xMMMMmmpp (MMMM=major, mm=minor, pp=patch)
    xuint32 clientMajor = (clientVersion >> 16) & 0xFFFF;
    xuint32 serverMajor = (serverVersion >> 16) & 0xFFFF;

    // For now, require exact match (we're at version 1)
    // In future, can implement backward compatibility
    return clientMajor == serverMajor;
}

xuint32 iINCHandshake::negotiatedCapabilities() const
{
    if (m_state != STATE_COMPLETED) {
        return 0;
    }

    // Intersection of local and remote capabilities
    return m_localData.capabilities & m_remoteData.capabilities;
}

} // namespace iShell
