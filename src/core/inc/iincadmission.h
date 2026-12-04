/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincadmission.h
/// @brief   Connection admission and liveness supervision of an INC server
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCADMISSION_H
#define IINCADMISSION_H

#include <list>
#include <map>
#include <vector>
#if __cplusplus >= 201103L
#include <functional>
#include <unordered_map>
#endif

#include <core/kernel/iobject.h>
#include <core/utils/istring.h>

#include "inc/iincdevice.h"
#include "thread/icacheallocator.h"

namespace iShell {

class iINCConnection;
class iINCServerConfig;

/// @brief Admission and liveness rules of an INC server, free of I/O and timers
/// @details A connection is pending from accept until its handshake succeeds, then established.
///          Pending and established connections have separate global and per-source limits.
///          Stream and datagram connections are counted apart: anyone can forge the source of a
///          datagram, so datagram peers never take capacity that stream clients rely on.
///          Connections from the same source key share the per-source limits; trusted peers,
///          sources in a trusted range and peers without a key only count toward the global ones.
///          Every call takes the current time, so a fake clock can drive it.
class IX_CORE_EXPORT iINCAdmission
{
public:
    enum Transport { STREAM, DATAGRAM, TRANSPORT_COUNT };

    /// Sources exempt from the per-source limits: the keys of one kind that match a masked prefix
    struct TrustedRange
    {
        TrustedRange() : mask(0) {}

        bool contains(const iINCPeerKey& key) const
        { return (key.kind == prefix.kind) && ((key.value & mask) == prefix.value); }

        iINCPeerKey prefix;
        xuint64 mask;
    };

    struct Limits
    {
        Limits();

        int maxPending;               ///< Pending connections per transport; <= 0 is unlimited
        int maxPendingPerSource;      ///< Pending connections per source and transport; <= 0 is unlimited
        int maxEstablished;           ///< Established connections per transport; <= 0 is unlimited
        int maxEstablishedPerSource;  ///< Established connections per source and transport; <= 0 is unlimited
        int maxChannels;              ///< Streams one connection may have open; <= 0 is unlimited
        int maxSubscriptions;         ///< Event patterns one connection may hold; <= 0 is unlimited
        int maxPendingCalls;          ///< Unanswered method calls of one connection; <= 0 is unlimited
        xint64 callTimeout;           ///< ns after which an unanswered call stops counting; <= 0 never
        xint64 handshakeTimeout;      ///< ns from accept to a completed handshake; <= 0 never expires
        xint64 livenessTimeout;       ///< ns without inbound messages or write progress; <= 0 never expires
        int maxProbesPerSecond;       ///< PINGs and handshakes a peer may send per second; <= 0 is unlimited
        std::vector<TrustedRange> trusted;
    };

    /// Where a connection comes from, as the limits see it
    struct Source
    {
        Source() : trusted(false), transport(STREAM) {}

        iINCPeerKey key;      ///< Null while the peer is unknown
        bool trusted;         ///< Exempt from the per-source limits
        Transport transport;
    };

    enum Verdict {
        ADMITTED,
        REJECTED_PENDING_FULL,
        REJECTED_PENDING_PER_SOURCE,
        REJECTED_ESTABLISHED_FULL,
        REJECTED_ESTABLISHED_PER_SOURCE
    };

    enum Liveness {
        LIVE,     ///< Nothing to do
        PROBE,    ///< Quiet for half the timeout: ask the peer with a PING
        DEAD,     ///< Still quiet a full timeout after the last message, despite the PING
        STALLED   ///< Data queued for the peer made no write progress for the whole timeout
    };

    explicit iINCAdmission(const Limits& limits);

    /// The limits a server configuration sets; malformed trusted ranges are logged and skipped
    static Limits limitsOf(const iINCServerConfig& config);

    /// Parses "a.b.c.d[/bits]", an IPv6 prefix "x:y::[/bits]" or "uid:N". An IPv6 range is never
    /// narrower than /64, since IPv6 clients are told apart by /64.
    static bool parseTrustedRange(const iString& text, TrustedRange& range);

    const Limits& limits() const { return m_limits; }

    /// Registers a pending connection; its handshake deadline starts now and is never extended
    Verdict accept(xuint32 id, const Source& source, xint64 now);

    /// Moves a connection to established, registering it if it was never accepted; the established
    /// limits are checked against @a source as it is known at the handshake
    Verdict establish(xuint32 id, const Source& source, xint64 now);

    /// Forgets a connection; unknown ids are ignored
    void remove(xuint32 id);

    bool isPendingFull(Transport transport) const;
    bool isEstablished(xuint32 id) const;
    int pendingCount(Transport transport) const { return m_pending[transport]; }
    int establishedCount(Transport transport) const { return m_established[transport]; }
    int pendingPeak(Transport transport) const { return m_pendingPeak[transport]; }
    int establishedPeak(Transport transport) const { return m_establishedPeak[transport]; }

    /// Earliest handshake deadline, or -1 when none is pending
    xint64 nextDeadline() const;

    /// Removes the pending connections whose deadline passed, oldest first, and appends their ids
    void takeExpired(xint64 now, std::vector<xuint32>& expired);

    /// Rates an established connection from its count of received messages and from when its
    /// queued writes last made progress (0 when nothing is queued)
    Liveness checkLiveness(xuint32 id, xuint64 received, xint64 writeBlockedSince, xint64 now);

    /// Counts a PING or handshake; false once the peer went over its budget for the current second
    bool allowProbe(xuint32 id, xint64 now);

private:
    struct Deadline
    {
        xint64 at;
        xuint32 id;
    };
    typedef std::list<Deadline, iCacheAllocator<Deadline> > DeadlineQueue;

    struct Entry
    {
        Entry();

        iINCPeerKey source;              ///< Null when not charged to a source
        DeadlineQueue::iterator deadline;
        xint64 lastActivity;
        xint64 probeWindow;
        xuint64 received;
        int probes;
        Transport transport;
        bool established;
        bool hasDeadline;
        bool probed;
    };

    struct Load
    {
        Load();
        bool isIdle() const;

        int pending[TRANSPORT_COUNT];
        int established[TRANSPORT_COUNT];
    };

    #if __cplusplus >= 201103L
    struct KeyHash
    {
        size_t operator()(const iINCPeerKey& key) const
        { return std::hash<xuint64>()(key.value ^ (static_cast<xuint64>(key.kind) << 62)); }
    };
    typedef std::unordered_map<xuint32, Entry, std::hash<xuint32>, std::equal_to<xuint32>,
                               iCacheAllocator<std::pair<const xuint32, Entry> > > EntryMap;
    typedef std::unordered_map<iINCPeerKey, Load, KeyHash, std::equal_to<iINCPeerKey>,
                               iCacheAllocator<std::pair<const iINCPeerKey, Load> > > LoadMap;
    #else
    typedef std::map<xuint32, Entry> EntryMap;
    typedef std::map<iINCPeerKey, Load> LoadMap;
    #endif

    bool isCharged(const Source& source) const;
    void release(const iINCPeerKey& source, Transport transport, bool pending);

    Limits m_limits;
    EntryMap m_entries;
    LoadMap m_loads;
    DeadlineQueue m_deadlines;  ///< Deadlines are accept time plus a constant, so arrival order is deadline order
    int m_pending[TRANSPORT_COUNT];
    int m_established[TRANSPORT_COUNT];
    int m_pendingPeak[TRANSPORT_COUNT];
    int m_establishedPeak[TRANSPORT_COUNT];
};

/// @brief Applies the admission policy for one listening session of an iINCServer
/// @details Lives on the server's IO thread, next to the connections it watches. It owns the
///          handshake deadline, keepalive and accept-backoff timers, stops accepting while the
///          stream pending table is full or descriptors run out, retires listeners that fail for
///          good, and keeps the counters that dumpMetrics() reports. It knows connections only by
///          id and asks the server, through its signals, for whatever must happen to them.
class IX_CORE_EXPORT iINCSupervisor : public iObject
{
    IX_OBJECT(iINCSupervisor)
public:
    enum Event {
        EVENT_ACCEPTED,
        EVENT_REJECTED_PENDING_FULL,
        EVENT_REJECTED_PENDING_PER_CLIENT,
        EVENT_REJECTED_ESTABLISHED_FULL,
        EVENT_REJECTED_ESTABLISHED_PER_CLIENT,
        EVENT_HANDSHAKE_FAILED,
        EVENT_HANDSHAKE_TIMEOUT,
        EVENT_PROTOCOL_VIOLATION,
        EVENT_MALFORMED_REQUEST,
        EVENT_UNHANDLED_MESSAGE,
        EVENT_KEEPALIVE_PROBE,
        EVENT_KEEPALIVE_TIMEOUT,
        EVENT_WRITE_STALL,
        EVENT_PROBE_FLOOD,
        EVENT_CHANNEL_QUOTA,
        EVENT_SUBSCRIPTION_QUOTA,
        EVENT_CALL_QUOTA,
        EVENT_REPEATED_CALL,
        EVENT_ACCEPT_PAUSED_PENDING,
        EVENT_ACCEPT_PAUSED_RESOURCE,
        EVENT_COUNT
    };

    /// @param session Listening session of the server, echoed by listenersLost()
    iINCSupervisor(const iString& serverName, xuint32 session, const iINCAdmission::Limits& limits,
                   const std::vector<iINCDevice*>& listeners);
    ~iINCSupervisor();

    const iINCAdmission::Limits& limits() const { return m_policy.limits(); }

    /// A device was accepted; false means it must be closed
    bool admit(xuint32 id, const iINCDevice* device);

    /// The connection finished its handshake; false means it must be refused
    bool establish(xuint32 id, const iINCDevice* device);

    /// The connection is gone
    void release(xuint32 id);

    bool isEstablished(xuint32 id) const { return m_policy.isEstablished(id); }

    /// Counts a PING or handshake of the connection; false means it floods
    bool allowProbe(const iINCConnection* conn);

    /// Rates an established connection for livenessCheckDue() and counts what needs doing
    iINCAdmission::Liveness checkLiveness(const iINCConnection* conn, xuint64 received, xint64 writeBlockedSince);

    /// Counts an event for dumpMetrics() and logs it as a notice, a level ilog still limits, since
    /// peers can repeat most events at will
    void record(Event event);
    void record(Event event, const iINCConnection* conn, const iString& detail = iString());
    void record(Event event, const iINCDevice* device, const iString& detail = iString());

    /// Stops its timers and leaves the listeners alone from now on; call on its own thread
    void shutdown();

    /// One line of admission counters for dumpMetrics()
    iString metrics() const;

// signals:
    /// A pending connection did not complete its handshake in time; it no longer counts as pending
    void handshakeExpired(xuint32 id);

    /// Time to rate every established connection with checkLiveness()
    void livenessCheckDue();

    /// The last listener failed for good
    void listenersLost(xuint32 session, xint32 errorCode);

protected:
    bool event(iEvent* e) IX_OVERRIDE;

private:
    bool count(Event event);
    void report(Event event, const iString& peer, const iString& detail);
    void onListenerError(xint32 errorCode);
    void retireListener(iINCDevice* listener, xint32 errorCode);
    void pauseForResources();
    void updateAcceptGate();
    void armDeadlineTimer();
    void expireHandshakes();

    xuint32                 m_session;
    iINCAdmission           m_policy;
    std::vector<iINCDevice*> m_listeners;   ///< Every listener of the session, for metrics
    std::vector<iINCDevice*> m_liveListeners;
    xint64                  m_keepaliveInterval;
    xint64                  m_resourceBackoff;
    int                     m_deadlineTimer;
    int                     m_keepaliveTimer;
    int                     m_resumeTimer;
    bool                    m_acceptPaused;
    bool                    m_resourcePaused;
    bool                    m_shuttingDown;
    xuint64                 m_counters[EVENT_COUNT];

    IX_DISABLE_COPY(iINCSupervisor)
};

} // namespace iShell

#endif // IINCADMISSION_H
