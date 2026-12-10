/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincadmission.h
/// @brief   Connection admission and liveness rules of an INC server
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

#include <core/thread/iatomiccounter.h>
#include <core/utils/ishareddata.h>
#include <core/utils/istring.h>

#include "inc/iincdevice.h"
#include "thread/icacheallocator.h"

namespace iShell {

class iINCServerConfig;

/// @brief Admission and liveness rules of an INC server, free of I/O and timers
/// @details A connection is pending from accept until its handshake succeeds, then established.
///          Pending and established connections have separate global and per-source limits.
///          Stream and datagram connections are counted apart: anyone can forge the source of a
///          datagram, so datagram peers never take capacity that stream clients rely on.
///          Connections from the same source key share the per-source limits; trusted peers,
///          sources in a trusted range and peers without a key only count toward the global ones.
///          Every call takes the current time, so a fake clock can drive it.
///
///          Several IO threads apply the rules at once without a lock. The global counts are in
///          a Ledger they share, the per-source counts in the Sources of the thread that accepted
///          the connection, and both change by atomic operations only. The rest of a connection's
///          state belongs to the policy of the thread serving it: charge() counts a connection on
///          the thread that accepts it, and track() registers it on the thread that serves it.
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
        REJECTED_ESTABLISHED_PER_SOURCE,
        REJECTED_NOT_PENDING        ///< Never accepted, expired or removed
    };

    enum Liveness {
        LIVE,     ///< Nothing to do
        PROBE,    ///< Quiet for half the timeout: ask the peer with a PING
        DEAD,     ///< Still quiet a full timeout after the last message, despite the PING
        STALLED   ///< Data queued for the peer made no write progress for the whole timeout
    };

    class Sources;

    /// @brief What the IO threads of a listening server share: its limits, its connection counts, and
    ///        the per-source counts of each thread that accepts connections
    /// @details A supervisor holds it, and so does a connection on its way to another IO thread, so it
    ///          goes with the last of them whichever IO thread that is.
    class IX_CORE_EXPORT Ledger : public iSharedData
    {
    public:
        /// Called on whichever thread filled the pending table of a transport or made room in it
        typedef void (*GateHandler)(void* context, Transport transport, bool full);

        /// @param sourceTables Threads accepting connections, each counting them per source in a table of its own
        explicit Ledger(const Limits& limits, int sourceTables = 0);
        ~Ledger();

        /// Call before the first connection is charged
        void setGateHandler(GateHandler handler, void* context);

        const Limits& limits() const { return m_limits; }

        /// The per-source table of the accepting thread with that index, or null for any other thread
        Sources* sources(int index) const;

        bool isPendingFull(Transport transport) const;
        int pendingCount(Transport transport) const;
        int establishedCount(Transport transport) const;
        int pendingPeak(Transport transport) const { return m_pendingPeak[transport].value(); }
        int establishedPeak(Transport transport) const { return m_establishedPeak[transport].value(); }

    private:
        bool isEstablishedFull(Transport transport) const;
        bool chargePending(Transport transport);
        bool promote(Transport transport);
        void release(Transport transport, bool pending);
        void notify(Transport transport, xuint64 before, xuint64 after);

        const Limits m_limits;
        GateHandler m_gateHandler;
        void* m_gateContext;
        Sources* m_sources;
        const int m_sourceTables;
        iAtomicCounter<xuint64> m_counts[TRANSPORT_COUNT];  ///< Pending in the low half, established in the high half
        iAtomicCounter<int> m_pendingPeak[TRANSPORT_COUNT];
        iAtomicCounter<int> m_establishedPeak[TRANSPORT_COUNT];

        friend class iINCAdmission;
        IX_DISABLE_COPY(Ledger)
    };

    /// @brief Per-source counts of the connections that the listeners of one thread accept
    /// @details Only that thread adds a source, and only it erases one that no connection counts
    ///          against any more. Any thread counts through the source its connection holds, which
    ///          stays in place while other sources come and go.
    class IX_CORE_EXPORT Sources
    {
    public:
        /// The connections of one source; only the thread owning its table makes it count one more
        struct Load
        {
            explicit Load(Sources* table) : owner(table) {}

            bool isIdle() const
            {
                for (int i = 0; i < TRANSPORT_COUNT; ++i) {
                    if (0 != counts[i].value())
                        return false;
                }
                return true;
            }

            Sources* owner;
            iAtomicCounter<xuint64> counts[TRANSPORT_COUNT];  ///< Packed like the ledger's
        };

        Sources();

    private:
        #if __cplusplus >= 201103L
        struct KeyHash
        {
            size_t operator()(const iINCPeerKey& key) const
            { return std::hash<xuint64>()(key.value ^ (static_cast<xuint64>(key.kind) << 62)); }
        };
        typedef std::unordered_map<iINCPeerKey, Load, KeyHash, std::equal_to<iINCPeerKey>,
                                   iCacheAllocator<std::pair<const iINCPeerKey, Load> > > LoadMap;
        #else
        typedef std::map<iINCPeerKey, Load> LoadMap;
        #endif

        const Load* find(const iINCPeerKey& key) const;
        Load* acquire(const iINCPeerKey& key);
        void sweep();

        LoadMap m_loads;
        iAtomicCounter<int> m_idle;  ///< Sources left without connections since the last sweep, about

        friend class iINCAdmission;
        IX_DISABLE_COPY(Sources)
    };

    /// What accepting a connection charged; it goes along to the thread that serves the connection
    struct Ticket
    {
        Ticket() : transport(STREAM), load(IX_NULLPTR), acceptedAt(0) {}

        Transport transport;
        Sources::Load* load;    ///< Counts of its source; null when it is not charged to one
        xint64 acceptedAt;      ///< Start of its handshake deadline
    };

    /// The policy of one IO thread of a server: counts go to the ledger its threads share, and the
    /// connections this thread accepts are charged to its sources
    /// @param sources Null on a thread that accepts no connection, which never calls charge()
    iINCAdmission(const Limits& limits, Ledger& ledger, Sources* sources);

    /// The limits a server configuration sets; malformed trusted ranges are logged and skipped
    static Limits limitsOf(const iINCServerConfig& config);

    /// Parses "a.b.c.d[/bits]", an IPv6 prefix "x:y::[/bits]" or "uid:N". An IPv6 range is never
    /// narrower than /64, since IPv6 clients are told apart by /64.
    static bool parseTrustedRange(const iString& text, TrustedRange& range);

    const Limits& limits() const { return m_limits; }

    /// Counts a new connection as pending; call on the thread that accepted it
    Verdict charge(const Source& source, xint64 now, Ticket& ticket);

    /// Gives back what charge() counted for a connection that was never registered; any thread
    static void refund(Ledger& ledger, const Ticket& ticket);

    /// Registers a charged connection that this thread serves; its handshake deadline runs from
    /// the charge and is never extended
    void track(xuint32 id, const Ticket& ticket);

    /// charge() and track() at once
    Verdict accept(xuint32 id, const Source& source, xint64 now);

    /// Moves a pending connection to established, counted against the source it was accepted from
    Verdict establish(xuint32 id, xint64 now);

    /// Forgets a connection and gives back what it counted; unknown ids are ignored
    /// @param established Set to whether it was established, if given
    void remove(xuint32 id, bool* established = IX_NULLPTR);

    bool isPendingFull(Transport transport) const { return m_ledger->isPendingFull(transport); }
    bool isEstablished(xuint32 id) const;
    int pendingCount(Transport transport) const { return m_ledger->pendingCount(transport); }
    int establishedCount(Transport transport) const { return m_ledger->establishedCount(transport); }
    int pendingPeak(Transport transport) const { return m_ledger->pendingPeak(transport); }
    int establishedPeak(Transport transport) const { return m_ledger->establishedPeak(transport); }

    /// Established connections registered with this policy
    int localEstablished() const { return m_localEstablished; }

    /// Earliest handshake deadline, or -1 when none is pending
    xint64 nextDeadline() const;

    /// Removes the pending connection whose deadline passed first
    /// @param id Set to its id
    /// @return false when no deadline has passed
    bool takeExpired(xint64 now, xuint32* id);

    /// Rates an established connection from its count of received messages and from when its
    /// queued writes last made progress (0 when nothing is queued)
    Liveness checkLiveness(xuint32 id, xuint64 received, xint64 writeBlockedSince, xint64 now);

    /// Neither the handshake deadline nor the liveness rating ends a connection from now on, as one
    /// that said BYEBYE is ended by the answer or its own timeout; it counts until remove()
    void stopTiming(xuint32 id);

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

        Ticket ticket;
        DeadlineQueue::iterator deadline;
        xint64 lastActivity;
        xint64 probeWindow;
        xuint64 received;
        int probes;
        bool established;
        bool hasDeadline;   ///< Pending: its handshake deadline is queued; established: keepalive rates it. See stopTiming()
        bool probed;
    };

    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuint32, Entry, std::hash<xuint32>, std::equal_to<xuint32>,
                               iCacheAllocator<std::pair<const xuint32, Entry> > > EntryMap;
    #else
    typedef std::map<xuint32, Entry> EntryMap;
    #endif

    bool isCharged(const Source& source) const;
    static void release(Ledger& ledger, const Ticket& ticket, bool pending);

    Limits m_limits;
    Ledger* m_ledger;
    Sources* m_sources;
    EntryMap m_entries;
    DeadlineQueue m_deadlines;  ///< Ordered by deadline; connections arrive in about that order
    int m_localEstablished;

    IX_DISABLE_COPY(iINCAdmission)
};

} // namespace iShell

#endif // IINCADMISSION_H
