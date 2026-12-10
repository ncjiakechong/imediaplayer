/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincmessage.h
/// @brief   Message format definitions for INC protocol
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCMESSAGE_H
#define IINCMESSAGE_H

#include <core/utils/istring.h>
#include <core/utils/ibytearray.h>
#include <core/inc/iinctagstruct.h>
#include <core/kernel/ideadlinetimer.h>

namespace iShell {

/// @brief Message types in INC protocol
enum iINCMessageType {
    INC_MSG_INVALID         = 0,    ///< Invalid message type
    INC_MSG_HANDSHAKE       = (1 + 0) << 1,       ///< Initial handshake
    INC_MSG_HANDSHAKE_ACK   = ((1 +0) << 1) + 1,  ///< Handshake acknowledgement
    INC_MSG_AUTH            = ((1 + 1) << 1),     ///< Authentication request
    INC_MSG_AUTH_ACK        = ((1 + 1) << 1) + 1, ///< Authentication response
    INC_MSG_METHOD_CALL     = ((1 + 2) << 1),     ///< Method invocation
    INC_MSG_METHOD_REPLY    = ((1 + 2) << 1) + 1, ///< Method result (includes error code)
    INC_MSG_EVENT           = ((1 + 3) << 1),     ///< Event notification
    INC_MSG_SUBSCRIBE       = ((1 + 4) << 1),     ///< Subscribe to events
    INC_MSG_SUBSCRIBE_ACK   = ((1 + 4) << 1) + 1, ///< Subscribe acknowledgement
    INC_MSG_UNSUBSCRIBE     = ((1 + 5) << 1),     ///< Unsubscribe from events
    INC_MSG_UNSUBSCRIBE_ACK = ((1 + 5) << 1) + 1, ///< Unsubscribe acknowledgement
    INC_MSG_STREAM_OPEN     = ((1 + 6) << 1),     ///< Open shared memory stream
    INC_MSG_STREAM_OPEN_ACK = ((1 + 6) << 1) + 1, ///< Granted: uint32 channel id, bool SHM info, then the SHM fields; refused: only an int32 error code
    INC_MSG_STREAM_CLOSE    = ((1 + 7) << 1),     ///< Close shared memory stream
    INC_MSG_STREAM_CLOSE_ACK = ((1 + 7) << 1) + 1, ///< Close shared memory stream acknowledgement
    INC_MSG_BINARY_DATA     = ((1 + 8) << 1),     ///< Binary data with optional SHM reference
    INC_MSG_BINARY_DATA_ACK = ((1 + 8) << 1) + 1, ///< Binary data with optional SHM reference acknowledgement
    INC_MSG_PING            = ((1 + 9) << 1),     ///< Keepalive ping
    INC_MSG_PONG            = ((1 + 9) << 1) + 1, ///< Keepalive pong
    INC_MSG_BYEBYE          = ((1 + 10) << 1),    ///< Sender closes the connection once it is answered; payload: int32 error code
    INC_MSG_BYEBYE_ACK      = ((1 + 10) << 1) + 1 ///< Answers the BYEBYE of its sequence, carrying nothing; of sequence 0, the sender ends the connection at once, answered by nothing; payload: int32 error code
};

/// @brief Message flags for binary data transfer
enum iINCMessageFlags {
    INC_MSG_FLAG_NONE       = 0x00,     ///< No special flags
    INC_MSG_FLAG_SHM_DATA   = 0x01,     ///< Payload contains SHM reference instead of data
    INC_MSG_FLAG_COMPRESSED = 0x02,     ///< Payload is compressed (future use)
    INC_MSG_FLAG_NOACK      = 0x04      ///< Fire-and-forget message; receiver must not reply
};

/// @brief Message header structure (32 bytes, fixed size)
#pragma pack(push, 1)
struct iINCMessageHeader {
    xuint32 magic;              ///< Magic number (0x494E4300 - "INC\0")
    xuint16 protocolVersion;    ///< Protocol version
    xuint16 payloadVersion;     ///< Payload version
    xuint16 type;               ///< Message type (iINCMessageType)
    xuint16 flags;              ///< Message flags (iINCMessageFlags)
    xuint32 channelID;          ///< Channel ID
    xuint32 seqNum;             ///< Sequence number
    xuint32 length;             ///< Payload length (bytes)
    xint64  dts;                ///< Duration timestamp for message (nanoseconds, max=forever)

    /// Magic number for INC messages: "INC\0"
    static const xuint32 MAGIC;
    static const xint32 MAX_MESSAGE_SIZE;
};
#pragma pack(pop)

/// @brief Complete message with header and payload
class IX_CORE_EXPORT iINCMessage
{
public:
    // Removed default constructor - use iINCMessage(type, seqNum) instead
    iINCMessage(iINCMessageType type, xuint32 channelID, xuint32 seqNum);
    iINCMessage(const iINCMessage& other);
    iINCMessage& operator=(const iINCMessage& other);
    ~iINCMessage();

    /// Get message header as byte array
    /// This allows sending header separately for better performance
    iINCMessageHeader header() const;

    /// Validate message integrity
    /// @return true if message is valid
    bool isValid() const;

    // Accessors
    xuint16 flags() const { return m_flags; }
    iINCMessageType type() const { return m_type; }
    xuint32 sequenceNumber() const { return m_seqNum; }
    xuint16 protocolVersion() const { return m_protocolVersion; }
    xuint16 payloadVersion() const { return m_payloadVersion; }
    xuint32 channelID() const { return m_channelID; }
    iDeadlineTimer dts() const { iDeadlineTimer dts; dts.setPreciseDeadline(0, m_dts); return dts; }

    /// Get typed payload for type-safe reading/writing
    iINCTagStruct& payload() { return m_payload; }
    const iINCTagStruct& payload() const { return m_payload; }

    // Mutators
    void setType(iINCMessageType type) { m_type = type; }
    void setSequenceNumber(xuint32 seq) { m_seqNum = seq; }
    void setProtocolVersion(xuint16 ver) { m_protocolVersion = ver; }
    void setPayloadVersion(xuint16 ver) { m_payloadVersion = ver; }
    void setChannelID(xuint32 channel) { m_channelID = channel; }
    void setFlags(xuint16 flags) { m_flags = flags; }
    void setDTS(xint64 dts) { m_dts = dts; }
    xint32 parseHeader(iByteArrayView header);

    /// Set payload from iINCTagStruct
    void setPayload(const iINCTagStruct& payload) { m_payload = payload; }

    /// Set external file descriptor to send with this message (for SCM_RIGHTS)
    void setExtFd(int fd) { m_extFd = fd; }
    /// Get external file descriptor associated with this message
    int extFd() const { return m_extFd; }

    /// Clear message data
    void clear();

private:
    iINCMessageType m_type;
    int             m_extFd;
    xuint16         m_flags;
    xuint16         m_protocolVersion;
    xuint16         m_payloadVersion;
    xuint32         m_channelID;
    xuint32         m_seqNum;
    xint64          m_dts;
    iINCTagStruct   m_payload;      ///< Type-safe payload
};

} // namespace iShell

#endif // IINCMESSAGE_H
