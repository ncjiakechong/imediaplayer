/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincmetrics.h
/// @brief   Lightweight lock-free runtime metrics for INC framework
/// @details Provides atomic counters for key performance indicators
///          without adding any locking overhead to the hot path.
///          All counters use relaxed memory ordering for minimal
///          impact on throughput.
///
/// Usage:
/// @code
///   // Snapshot metrics at any time
///   iINCMetrics::Snapshot snap = metrics.snapshot();
///
///   // Periodic delta reporting
///   iINCMetrics::Snapshot prev = metrics.snapshot();
///   // ... wait interval ...
///   iINCMetrics::Snapshot curr = metrics.snapshot();
///   iINCMetrics::Snapshot delta = curr - prev;
/// @endcode
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCMETRICS_H
#define IINCMETRICS_H

#include <core/global/imacro.h>
#include <core/thread/iatomiccounter.h>
#include <core/utils/istring.h>

namespace iShell {

/// @brief Lock-free runtime metrics for INC protocol layer
/// @details All counters are updated with relaxed atomics — zero contention
///          on the data path. Reads via snapshot() are eventually consistent.
class iINCMetrics
{
public:
    /// @brief Point-in-time snapshot of all counters (plain integers, cheap to copy)
    struct Snapshot {
        // --- Protocol layer ---
        xuint64 messagesSent;       ///< Total control messages sent
        xuint64 messagesReceived;   ///< Total control messages received
        xuint64 bytesSent;          ///< Total payload bytes sent (control + binary)
        xuint64 bytesReceived;      ///< Total payload bytes received
        xuint64 binaryFramesSent;   ///< Binary data frames sent (zero-copy or copy)
        xuint64 binaryFramesRecv;   ///< Binary data frames received
        xuint64 binaryFramesInvalid;        ///< Received binary frames dropped as malformed or not importable
        xuint64 binaryFramesUnknownChannel; ///< Received binary frames for a channel that is not open
        xuint64 sendQueueDrops;     ///< Messages dropped due to full send queue
        xuint64 sendQueuePeak;      ///< Peak send queue depth observed

        // --- Shared memory ---
        xuint64 shmHits;            ///< Binary sends that used zero-copy SHM path
        xuint64 shmMisses;          ///< Binary sends that fell back to data copy

        // --- Operation tracking ---
        xuint64 operationsCreated;  ///< Total operations allocated
        xuint64 operationsCompleted;///< Operations finished (done/failed/timeout/cancelled)
        xuint64 operationsTimeout;  ///< Operations that timed out

        Snapshot()
            : messagesSent(0), messagesReceived(0)
            , bytesSent(0), bytesReceived(0)
            , binaryFramesSent(0), binaryFramesRecv(0)
            , binaryFramesInvalid(0), binaryFramesUnknownChannel(0)
            , sendQueueDrops(0), sendQueuePeak(0)
            , shmHits(0), shmMisses(0)
            , operationsCreated(0), operationsCompleted(0), operationsTimeout(0)
        {}

        /// Compute delta between two snapshots
        Snapshot operator-(const Snapshot& prev) const {
            Snapshot d;
            d.messagesSent       = messagesSent       - prev.messagesSent;
            d.messagesReceived   = messagesReceived   - prev.messagesReceived;
            d.bytesSent          = bytesSent          - prev.bytesSent;
            d.bytesReceived      = bytesReceived      - prev.bytesReceived;
            d.binaryFramesSent   = binaryFramesSent   - prev.binaryFramesSent;
            d.binaryFramesRecv   = binaryFramesRecv   - prev.binaryFramesRecv;
            d.binaryFramesInvalid        = binaryFramesInvalid        - prev.binaryFramesInvalid;
            d.binaryFramesUnknownChannel = binaryFramesUnknownChannel - prev.binaryFramesUnknownChannel;
            d.sendQueueDrops     = sendQueueDrops     - prev.sendQueueDrops;
            d.sendQueuePeak      = sendQueuePeak;  // Peak is absolute, not delta
            d.shmHits            = shmHits            - prev.shmHits;
            d.shmMisses          = shmMisses          - prev.shmMisses;
            d.operationsCreated  = operationsCreated  - prev.operationsCreated;
            d.operationsCompleted= operationsCompleted- prev.operationsCompleted;
            d.operationsTimeout  = operationsTimeout  - prev.operationsTimeout;
            return d;
        }

        /// Adds the counters of other, keeping the higher queue peak instead of a sum
        void accumulate(const Snapshot& other) {
            messagesSent       += other.messagesSent;
            messagesReceived   += other.messagesReceived;
            bytesSent          += other.bytesSent;
            bytesReceived      += other.bytesReceived;
            binaryFramesSent   += other.binaryFramesSent;
            binaryFramesRecv   += other.binaryFramesRecv;
            binaryFramesInvalid        += other.binaryFramesInvalid;
            binaryFramesUnknownChannel += other.binaryFramesUnknownChannel;
            sendQueueDrops     += other.sendQueueDrops;
            sendQueuePeak      = (other.sendQueuePeak > sendQueuePeak) ? other.sendQueuePeak : sendQueuePeak;
            shmHits            += other.shmHits;
            shmMisses          += other.shmMisses;
            operationsCreated  += other.operationsCreated;
            operationsCompleted+= other.operationsCompleted;
            operationsTimeout  += other.operationsTimeout;
        }
    };

    iINCMetrics() { reset(); }

    /// Take a consistent snapshot (relaxed reads — eventually consistent)
    Snapshot snapshot() const {
        Snapshot s;
        s.messagesSent       = m_messagesSent.value();
        s.messagesReceived   = m_messagesReceived.value();
        s.bytesSent          = m_bytesSent.value();
        s.bytesReceived      = m_bytesReceived.value();
        s.binaryFramesSent   = m_binaryFramesSent.value();
        s.binaryFramesRecv   = m_binaryFramesRecv.value();
        s.binaryFramesInvalid        = m_binaryFramesInvalid.value();
        s.binaryFramesUnknownChannel = m_binaryFramesUnknownChannel.value();
        s.sendQueueDrops     = m_sendQueueDrops.value();
        s.sendQueuePeak      = m_sendQueuePeak.value();
        s.shmHits            = m_shmHits.value();
        s.shmMisses          = m_shmMisses.value();
        s.operationsCreated  = m_operationsCreated.value();
        s.operationsCompleted= m_operationsCompleted.value();
        s.operationsTimeout  = m_operationsTimeout.value();
        return s;
    }

    /// Messages received so far, without copying the other counters
    xuint64 messagesReceived() const { return m_messagesReceived.value(); }

    /// Takes over every counter of a snapshot, for counters a thread publishes to the others
    void store(const Snapshot& s) {
        m_messagesSent       = s.messagesSent;
        m_messagesReceived   = s.messagesReceived;
        m_bytesSent          = s.bytesSent;
        m_bytesReceived      = s.bytesReceived;
        m_binaryFramesSent   = s.binaryFramesSent;
        m_binaryFramesRecv   = s.binaryFramesRecv;
        m_binaryFramesInvalid        = s.binaryFramesInvalid;
        m_binaryFramesUnknownChannel = s.binaryFramesUnknownChannel;
        m_sendQueueDrops     = s.sendQueueDrops;
        m_sendQueuePeak      = s.sendQueuePeak;
        m_shmHits            = s.shmHits;
        m_shmMisses          = s.shmMisses;
        m_operationsCreated  = s.operationsCreated;
        m_operationsCompleted= s.operationsCompleted;
        m_operationsTimeout  = s.operationsTimeout;
    }

    /// Reset all counters to zero
    void reset() {
        m_messagesSent       = 0;
        m_messagesReceived   = 0;
        m_bytesSent          = 0;
        m_bytesReceived      = 0;
        m_binaryFramesSent   = 0;
        m_binaryFramesRecv   = 0;
        m_binaryFramesInvalid        = 0;
        m_binaryFramesUnknownChannel = 0;
        m_sendQueueDrops     = 0;
        m_sendQueuePeak      = 0;
        m_shmHits            = 0;
        m_shmMisses          = 0;
        m_operationsCreated  = 0;
        m_operationsCompleted= 0;
        m_operationsTimeout  = 0;
    }

    // --- Increment helpers (one atomic add each) ---
    void onMessageSent(xuint64 bytes)    { ++m_messagesSent; m_bytesSent += bytes; }
    void onMessageReceived(xuint64 bytes){ ++m_messagesReceived; m_bytesReceived += bytes; }
    void onBinaryFrameSent(xuint64 bytes){ ++m_binaryFramesSent; m_bytesSent += bytes; }
    void onBinaryFrameRecv(xuint64 bytes){ ++m_binaryFramesRecv; m_bytesReceived += bytes; }
    void onBinaryFrameInvalid()          { ++m_binaryFramesInvalid; }
    void onBinaryFrameUnknownChannel()   { ++m_binaryFramesUnknownChannel; }
    void onSendQueueDrop()               { ++m_sendQueueDrops; }
    void onSendQueueDepth(xuint64 depth) {
        xuint64 cur = m_sendQueuePeak.value();
        while (depth > cur && !m_sendQueuePeak.testAndSet(cur, depth, cur)) {}
    }
    void onShmHit()                      { ++m_shmHits; }
    void onShmMiss()                     { ++m_shmMisses; }
    void onOperationCreated()            { ++m_operationsCreated; }
    void onOperationCompleted()          { ++m_operationsCompleted; }
    void onOperationTimeout()            { ++m_operationsTimeout; }

private:
    iAtomicCounter<xuint64> m_messagesSent;
    iAtomicCounter<xuint64> m_messagesReceived;
    iAtomicCounter<xuint64> m_bytesSent;
    iAtomicCounter<xuint64> m_bytesReceived;
    iAtomicCounter<xuint64> m_binaryFramesSent;
    iAtomicCounter<xuint64> m_binaryFramesRecv;
    iAtomicCounter<xuint64> m_binaryFramesInvalid;
    iAtomicCounter<xuint64> m_binaryFramesUnknownChannel;
    iAtomicCounter<xuint64> m_sendQueueDrops;
    iAtomicCounter<xuint64> m_sendQueuePeak;
    iAtomicCounter<xuint64> m_shmHits;
    iAtomicCounter<xuint64> m_shmMisses;
    iAtomicCounter<xuint64> m_operationsCreated;
    iAtomicCounter<xuint64> m_operationsCompleted;
    iAtomicCounter<xuint64> m_operationsTimeout;

    IX_DISABLE_COPY(iINCMetrics)
};

/// Counters of the connections of one or more IO threads, as iINCServer::dumpMetrics() reports them
struct iINCMetricsTally
{
    iINCMetricsTally() : connections(0) {}

    /// Adds the counters of connections, the highest queue peak in place of a sum
    void add(const iINCMetrics::Snapshot& snapshot, xuint64 count = 1)
    {
        totals.accumulate(snapshot);
        connections += count;
    }

    iINCMetrics::Snapshot totals;
    xuint64 connections;
    iString detail;     ///< One line per connection, when asked for
};

} // namespace iShell

#endif // IINCMETRICS_H
