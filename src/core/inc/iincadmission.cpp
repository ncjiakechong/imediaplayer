/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincadmission.cpp
/// @brief   Connection admission and liveness rules of an INC server
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#include <algorithm>
#include <cstring>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <core/inc/iincserverconfig.h>
#include <core/io/ilog.h>

#include "inc/iincadmission.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

static const xint64 NSECS_PER_MSEC = 1000LL * 1000LL;
static const xint64 NSECS_PER_SEC = 1000LL * NSECS_PER_MSEC;

/// Far above any keepalive, latency probing or handshake retransmission, far below a flood
static const int MAX_PROBES_PER_SECOND = 100;
/// Sources without connections are erased once about this many, or half the table, piled up
static const int SWEEP_MIN_IDLE = 64;

/// A connection count holds the pending connections in its low half, the established ones in its high half
static const xuint64 PENDING_ONE = 1ULL;
static const xuint64 ESTABLISHED_ONE = 1ULL << 32;

static int pendingOf(xuint64 counts) { return static_cast<int>(counts & 0xffffffffULL); }
static int establishedOf(xuint64 counts) { return static_cast<int>(counts >> 32); }

static xuint64 fetchSub(iAtomicCounter<xuint64>& counter, xuint64 amount)
{
    xuint64 current = counter.value();
    while (!counter.testAndSet(current, current - amount, current)) {}
    return current;
}

static void raisePeak(iAtomicCounter<int>& peak, int value)
{
    int current = peak.value();
    while ((value > current) && !peak.testAndSet(current, value, current)) {}
}

iINCAdmission::Limits::Limits()
    : maxPending(0)
    , maxPendingPerSource(0)
    , maxEstablished(0)
    , maxEstablishedPerSource(0)
    , maxChannels(0)
    , maxSubscriptions(0)
    , maxPendingCalls(0)
    , callTimeout(0)
    , handshakeTimeout(0)
    , livenessTimeout(0)
    , maxProbesPerSecond(0)
{
}

iINCAdmission::Entry::Entry()
    : lastActivity(0)
    , probeWindow(0)
    , received(0)
    , probes(0)
    , established(false)
    , hasDeadline(false)
    , probed(false)
{
}

iINCAdmission::Ledger::Ledger(const Limits& limits, int sourceTables)
    : m_limits(limits)
    , m_gateHandler(IX_NULLPTR)
    , m_gateContext(IX_NULLPTR)
    , m_sources((sourceTables > 0) ? new Sources[sourceTables] : IX_NULLPTR)
    , m_sourceTables(std::max(sourceTables, 0))
{
}

iINCAdmission::Ledger::~Ledger()
{
    delete[] m_sources;
}

void iINCAdmission::Ledger::setGateHandler(GateHandler handler, void* context)
{
    m_gateHandler = handler;
    m_gateContext = context;
}

iINCAdmission::Sources* iINCAdmission::Ledger::sources(int index) const
{
    return ((index >= 0) && (index < m_sourceTables)) ? &m_sources[index] : IX_NULLPTR;
}

bool iINCAdmission::Ledger::isPendingFull(Transport transport) const
{
    return (m_limits.maxPending > 0) && (pendingOf(m_counts[transport].value()) >= m_limits.maxPending);
}

bool iINCAdmission::Ledger::isEstablishedFull(Transport transport) const
{
    return (m_limits.maxEstablished > 0) && (establishedOf(m_counts[transport].value()) >= m_limits.maxEstablished);
}

int iINCAdmission::Ledger::pendingCount(Transport transport) const
{
    return pendingOf(m_counts[transport].value());
}

int iINCAdmission::Ledger::establishedCount(Transport transport) const
{
    return establishedOf(m_counts[transport].value());
}

bool iINCAdmission::Ledger::chargePending(Transport transport)
{
    xuint64 counts = m_counts[transport].value();
    do {
        if ((m_limits.maxPending > 0) && (pendingOf(counts) >= m_limits.maxPending))
            return false;
    } while (!m_counts[transport].testAndSet(counts, counts + PENDING_ONE, counts));

    raisePeak(m_pendingPeak[transport], pendingOf(counts) + 1);
    notify(transport, counts, counts + PENDING_ONE);
    return true;
}

bool iINCAdmission::Ledger::promote(Transport transport)
{
    // One step moves the connection from pending to established, so it is never counted twice or missed
    xuint64 counts = m_counts[transport].value();
    do {
        IX_ASSERT(pendingOf(counts) > 0);
        if ((m_limits.maxEstablished > 0) && (establishedOf(counts) >= m_limits.maxEstablished))
            return false;
    } while (!m_counts[transport].testAndSet(counts, counts - PENDING_ONE + ESTABLISHED_ONE, counts));

    raisePeak(m_establishedPeak[transport], establishedOf(counts) + 1);
    notify(transport, counts, counts - PENDING_ONE + ESTABLISHED_ONE);
    return true;
}

void iINCAdmission::Ledger::release(Transport transport, bool pending)
{
    const xuint64 amount = pending ? PENDING_ONE : ESTABLISHED_ONE;
    const xuint64 before = fetchSub(m_counts[transport], amount);
    notify(transport, before, before - amount);
}

void iINCAdmission::Ledger::notify(Transport transport, xuint64 before, xuint64 after)
{
    if (!m_gateHandler || (m_limits.maxPending <= 0))
        return;

    const bool wasFull = pendingOf(before) >= m_limits.maxPending;
    const bool isFull = pendingOf(after) >= m_limits.maxPending;
    if (wasFull != isFull)
        m_gateHandler(m_gateContext, transport, isFull);
}

iINCAdmission::Sources::Sources()
{
}

const iINCAdmission::Sources::Load* iINCAdmission::Sources::find(const iINCPeerKey& key) const
{
    LoadMap::const_iterator it = m_loads.find(key);
    return (it != m_loads.end()) ? &it->second : IX_NULLPTR;
}

iINCAdmission::Sources::Load* iINCAdmission::Sources::acquire(const iINCPeerKey& key)
{
    const int idle = m_idle.value();
    if (idle >= std::max(SWEEP_MIN_IDLE, static_cast<int>(m_loads.size() / 2))) {
        sweep();
        m_idle -= idle;
    }

    // A source keeps its address while others are added, so the connections hold on to it
    return &m_loads.insert(std::make_pair(key, Load(this))).first->second;
}

void iINCAdmission::Sources::sweep()
{
    // Only this thread adds connections to a source, so one found without any stays without
    for (LoadMap::iterator it = m_loads.begin(); it != m_loads.end();) {
        if (it->second.isIdle())
            m_loads.erase(it++);
        else
            ++it;
    }
}

iINCAdmission::iINCAdmission(const Limits& limits, Ledger& ledger, Sources* sources)
    : m_limits(limits)
    , m_ledger(&ledger)
    , m_sources(sources)
    , m_localEstablished(0)
{
}

iINCAdmission::Limits iINCAdmission::limitsOf(const iINCServerConfig& config)
{
    Limits limits;
    limits.maxPending = config.maxPendingConnections();
    limits.maxPendingPerSource = config.maxPendingConnectionsPerClient();
    limits.maxEstablished = config.maxConnections();
    limits.maxEstablishedPerSource = config.maxConnectionsPerClient();
    limits.maxChannels = config.maxChannelsPerConnection();
    limits.maxSubscriptions = config.maxSubscriptionsPerConnection();
    limits.maxPendingCalls = config.maxPendingCallsPerConnection();
    limits.callTimeout = static_cast<xint64>(config.clientTimeoutMs()) * NSECS_PER_MSEC;
    limits.handshakeTimeout = static_cast<xint64>(config.handshakeTimeoutMs()) * NSECS_PER_MSEC;
    limits.livenessTimeout = static_cast<xint64>(config.clientTimeoutMs()) * NSECS_PER_MSEC;
    limits.maxProbesPerSecond = MAX_PROBES_PER_SECOND;

    const std::list<iString> entries = config.trustedClients().split(iString(";"), iShell::SkipEmptyParts);
    for (std::list<iString>::const_iterator it = entries.begin(); it != entries.end(); ++it) {
        const iString entry = it->trimmed();
        if (entry.isEmpty())
            continue;

        TrustedRange range;
        if (parseTrustedRange(entry, range))
            limits.trusted.push_back(range);
        else
            ilog_warn("Ignoring malformed trusted client \"", entry, "\"");
    }

    return limits;
}

static xuint64 prefixMask(int bits, int width)
{
    return (bits <= 0) ? 0 : ((~0ULL << (width - bits)) & (~0ULL >> (64 - width)));
}

bool iINCAdmission::parseTrustedRange(const iString& text, TrustedRange& range)
{
    const iString entry = text.trimmed();
    bool ok = false;
    if (entry.startsWith(iLatin1StringView("uid:"))) {
        const xuint32 uid = entry.mid(4).toUInt(&ok);
        if (!ok)
            return false;

        range.prefix = iINCPeerKey(iINCPeerKey::KIND_USER, uid);
        range.mask = ~0ULL;
        return true;
    }

    int bits = -1;
    iString address = entry;
    const xsizetype slash = entry.indexOf(iChar('/'));
    if (slash >= 0) {
        bits = entry.mid(slash + 1).toInt(&ok);
        if (!ok || (bits < 0))
            return false;
        address = entry.left(slash);
    }

    const iByteArray latin = address.toLatin1();
    struct in_addr ipv4;
    struct in6_addr ipv6;
    if (1 == ::inet_pton(AF_INET, latin.constData(), &ipv4)) {
        if (bits > 32)
            return false;
    } else if (1 == ::inet_pton(AF_INET6, latin.constData(), &ipv6)) {
        if (bits > 128)
            return false;

        if (IN6_IS_ADDR_V4MAPPED(&ipv6)) {
            // Peers on a dual-stack listener are known by their IPv4 address
            std::memcpy(&ipv4, ipv6.s6_addr + 12, sizeof(ipv4));
            bits = (bits < 0) ? 32 : std::max(bits - 96, 0);
        } else {
            xuint64 prefix = 0;
            for (int i = 0; i < 8; ++i)
                prefix = (prefix << 8) | ipv6.s6_addr[i];
            const int width = ((bits < 0) || (bits > 64)) ? 64 : bits;
            range.mask = prefixMask(width, 64);
            range.prefix = iINCPeerKey(iINCPeerKey::KIND_IPV6, prefix & range.mask);
            return true;
        }
    } else {
        return false;
    }

    range.mask = prefixMask((bits < 0) ? 32 : bits, 32);
    range.prefix = iINCPeerKey(iINCPeerKey::KIND_IPV4, ntohl(ipv4.s_addr) & range.mask);
    return true;
}

bool iINCAdmission::isCharged(const Source& source) const
{
    // Without a per-source limit nobody reads the counts of a source, so none is kept
    if ((m_limits.maxPendingPerSource <= 0) && (m_limits.maxEstablishedPerSource <= 0))
        return false;
    if (source.trusted || source.key.isNull())
        return false;

    for (size_t i = 0; i < m_limits.trusted.size(); ++i) {
        if (m_limits.trusted[i].contains(source.key))
            return false;
    }
    return true;
}

iINCAdmission::Verdict iINCAdmission::charge(const Source& source, xint64 now, Ticket& ticket)
{
    IX_ASSERT(m_sources);
    const Transport transport = source.transport;
    if (m_ledger->isPendingFull(transport))
        return REJECTED_PENDING_FULL;

    // Only this thread adds pending connections to its sources, so the count checked here cannot grow before it is raised
    const bool charged = isCharged(source);
    if (charged && (m_limits.maxPendingPerSource > 0)) {
        const Sources::Load* load = m_sources->find(source.key);
        if (load && (pendingOf(load->counts[transport].value()) >= m_limits.maxPendingPerSource))
            return REJECTED_PENDING_PER_SOURCE;
    }

    if (!m_ledger->chargePending(transport))
        return REJECTED_PENDING_FULL;

    ticket.transport = transport;
    ticket.load = charged ? m_sources->acquire(source.key) : IX_NULLPTR;
    ticket.acceptedAt = now;
    if (ticket.load)
        ticket.load->counts[transport] += PENDING_ONE;
    return ADMITTED;
}

void iINCAdmission::refund(Ledger& ledger, const Ticket& ticket)
{
    release(ledger, ticket, true);
}

void iINCAdmission::track(xuint32 id, const Ticket& ticket)
{
    const std::pair<EntryMap::iterator, bool> inserted = m_entries.insert(std::make_pair(id, Entry()));
    IX_ASSERT(inserted.second);
    Entry& entry = inserted.first->second;
    entry.ticket = ticket;
    entry.lastActivity = ticket.acceptedAt;
    entry.probeWindow = ticket.acceptedAt;
    if (m_limits.handshakeTimeout <= 0)
        return;

    // Connections reach the thread serving them in about the order they were accepted, so the search ends early
    const Deadline deadline = { ticket.acceptedAt + m_limits.handshakeTimeout, id };
    DeadlineQueue::iterator at = m_deadlines.end();
    while (at != m_deadlines.begin()) {
        DeadlineQueue::iterator previous = at;
        if ((--previous)->at <= deadline.at)
            break;
        at = previous;
    }
    entry.deadline = m_deadlines.insert(at, deadline);
    entry.hasDeadline = true;
}

iINCAdmission::Verdict iINCAdmission::accept(xuint32 id, const Source& source, xint64 now)
{
    if (m_entries.find(id) != m_entries.end())
        return ADMITTED;

    Ticket ticket;
    const Verdict verdict = charge(source, now, ticket);
    if (ADMITTED == verdict)
        track(id, ticket);
    return verdict;
}

iINCAdmission::Verdict iINCAdmission::establish(xuint32 id, xint64 now)
{
    EntryMap::iterator it = m_entries.find(id);
    if (it == m_entries.end())
        return REJECTED_NOT_PENDING;

    Entry& entry = it->second;
    if (entry.established)
        return ADMITTED;

    const Transport transport = entry.ticket.transport;
    if (m_ledger->isEstablishedFull(transport))
        return REJECTED_ESTABLISHED_FULL;

    // The source counts the connection as established before the ledger does, and as pending until the
    // ledger agreed: a racing thread may find it counted twice and refuse, but never finds it missing
    Sources::Load* load = entry.ticket.load;
    if (load) {
        iAtomicCounter<xuint64>& counts = load->counts[transport];
        xuint64 current = counts.value();
        do {
            if ((m_limits.maxEstablishedPerSource > 0) && (establishedOf(current) >= m_limits.maxEstablishedPerSource))
                return REJECTED_ESTABLISHED_PER_SOURCE;
        } while (!counts.testAndSet(current, current + ESTABLISHED_ONE, current));
    }

    if (!m_ledger->promote(transport)) {
        if (load) load->counts[transport] -= ESTABLISHED_ONE;
        return REJECTED_ESTABLISHED_FULL;
    }
    if (load)
        load->counts[transport] -= PENDING_ONE;

    // Keepalive takes over from the handshake deadline
    if (entry.hasDeadline)
        m_deadlines.erase(entry.deadline);
    entry.hasDeadline = (m_limits.livenessTimeout > 0);
    entry.established = true;
    entry.received = 0;
    entry.lastActivity = now;
    entry.probed = false;
    ++m_localEstablished;
    return ADMITTED;
}

void iINCAdmission::remove(xuint32 id, bool* established)
{
    EntryMap::iterator it = m_entries.find(id);
    if (established)
        *established = (it != m_entries.end()) && it->second.established;
    if (it == m_entries.end())
        return;

    const Ticket ticket = it->second.ticket;
    const bool pending = !it->second.established;
    if (!pending)
        --m_localEstablished;
    else if (it->second.hasDeadline)
        m_deadlines.erase(it->second.deadline);
    m_entries.erase(it);

    // Last, since the ledger may tell other threads about the room this makes
    release(*m_ledger, ticket, pending);
}

void iINCAdmission::release(Ledger& ledger, const Ticket& ticket, bool pending)
{
    ledger.release(ticket.transport, pending);
    Sources::Load* load = ticket.load;
    if (!load)
        return;

    // Once a source has no connection left its owner may erase it at any moment, so nothing touches it afterwards
    Sources* owner = load->owner;
    const xuint64 amount = pending ? PENDING_ONE : ESTABLISHED_ONE;
    if (fetchSub(load->counts[ticket.transport], amount) == amount)
        ++owner->m_idle;
}

bool iINCAdmission::isEstablished(xuint32 id) const
{
    EntryMap::const_iterator it = m_entries.find(id);
    return (it != m_entries.end()) && it->second.established;
}

xint64 iINCAdmission::nextDeadline() const
{
    return m_deadlines.empty() ? -1 : m_deadlines.front().at;
}

bool iINCAdmission::takeExpired(xint64 now, xuint32* id)
{
    if (m_deadlines.empty() || (m_deadlines.front().at > now))
        return false;

    *id = m_deadlines.front().id;
    remove(*id);
    return true;
}

iINCAdmission::Liveness iINCAdmission::checkLiveness(xuint32 id, xuint64 received, xint64 writeBlockedSince, xint64 now)
{
    if (m_limits.livenessTimeout <= 0)
        return LIVE;

    EntryMap::iterator it = m_entries.find(id);
    if ((it == m_entries.end()) || !it->second.established || !it->second.hasDeadline)
        return LIVE;

    Entry& entry = it->second;
    if ((writeBlockedSince > 0) && ((now - writeBlockedSince) >= m_limits.livenessTimeout))
        return STALLED;

    if (received != entry.received) {
        entry.received = received;
        entry.lastActivity = now;
        entry.probed = false;
        return LIVE;
    }

    // Only a peer that was asked and still stayed silent is given up
    const xint64 idle = now - entry.lastActivity;
    if (!entry.probed && (idle >= (m_limits.livenessTimeout / 2))) {
        entry.probed = true;
        return PROBE;
    }

    return (entry.probed && (idle >= m_limits.livenessTimeout)) ? DEAD : LIVE;
}

void iINCAdmission::stopTiming(xuint32 id)
{
    EntryMap::iterator it = m_entries.find(id);
    if (it == m_entries.end())
        return;

    // Only a pending connection's deadline is queued
    Entry& entry = it->second;
    if (entry.hasDeadline && !entry.established)
        m_deadlines.erase(entry.deadline);
    entry.hasDeadline = false;
}

bool iINCAdmission::allowProbe(xuint32 id, xint64 now)
{
    if (m_limits.maxProbesPerSecond <= 0)
        return true;

    EntryMap::iterator it = m_entries.find(id);
    if (it == m_entries.end())
        return true;

    Entry& entry = it->second;
    if ((now - entry.probeWindow) >= NSECS_PER_SEC) {
        entry.probeWindow = now;
        entry.probes = 0;
    }

    return ++entry.probes <= m_limits.maxProbesPerSecond;
}

} // namespace iShell
