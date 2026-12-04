/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincadmission.cpp
/// @brief   Connection admission and liveness supervision of an INC server
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#include <algorithm>
#include <cstring>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <core/inc/iincconnection.h>
#include <core/inc/iincerror.h>
#include <core/inc/iincserverconfig.h>
#include <core/kernel/ideadlinetimer.h>
#include <core/kernel/ievent.h>
#include <core/io/ilog.h>

#include "inc/iincadmission.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

static const xint64 NSECS_PER_MSEC = 1000LL * 1000LL;
static const xint64 NSECS_PER_SEC = 1000LL * NSECS_PER_MSEC;

/// Far above any keepalive, latency probing or handshake retransmission, far below a flood
static const int MAX_PROBES_PER_SECOND = 100;
static const xint64 MIN_RESOURCE_BACKOFF = 100 * NSECS_PER_MSEC;
static const xint64 MAX_RESOURCE_BACKOFF = NSECS_PER_SEC;
static const xint64 MIN_KEEPALIVE_INTERVAL = 100 * NSECS_PER_MSEC;

static xint64 monotonicNow()
{
    return iDeadlineTimer::current(CoarseTimer).deadlineNSecs();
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
    , transport(STREAM)
    , established(false)
    , hasDeadline(false)
    , probed(false)
{
}

iINCAdmission::Load::Load()
{
    for (int i = 0; i < TRANSPORT_COUNT; ++i) {
        pending[i] = 0;
        established[i] = 0;
    }
}

bool iINCAdmission::Load::isIdle() const
{
    for (int i = 0; i < TRANSPORT_COUNT; ++i) {
        if ((pending[i] > 0) || (established[i] > 0))
            return false;
    }
    return true;
}

iINCAdmission::iINCAdmission(const Limits& limits)
    : m_limits(limits)
{
    for (int i = 0; i < TRANSPORT_COUNT; ++i) {
        m_pending[i] = 0;
        m_established[i] = 0;
        m_pendingPeak[i] = 0;
        m_establishedPeak[i] = 0;
    }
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
    if (source.trusted || source.key.isNull())
        return false;

    for (size_t i = 0; i < m_limits.trusted.size(); ++i) {
        if (m_limits.trusted[i].contains(source.key))
            return false;
    }
    return true;
}

iINCAdmission::Verdict iINCAdmission::accept(xuint32 id, const Source& source, xint64 now)
{
    if (m_entries.find(id) != m_entries.end())
        return ADMITTED;

    const Transport transport = source.transport;
    if (isPendingFull(transport))
        return REJECTED_PENDING_FULL;

    const bool charged = isCharged(source);
    if (charged && (m_limits.maxPendingPerSource > 0)) {
        LoadMap::const_iterator load = m_loads.find(source.key);
        if ((load != m_loads.end()) && (load->second.pending[transport] >= m_limits.maxPendingPerSource))
            return REJECTED_PENDING_PER_SOURCE;
    }

    Entry& entry = m_entries[id];
    entry.transport = transport;
    if (charged) {
        entry.source = source.key;
        ++m_loads[source.key].pending[transport];
    }
    if (m_limits.handshakeTimeout > 0) {
        Deadline deadline = { now + m_limits.handshakeTimeout, id };
        entry.deadline = m_deadlines.insert(m_deadlines.end(), deadline);
        entry.hasDeadline = true;
    }
    entry.lastActivity = now;
    entry.probeWindow = now;

    if (++m_pending[transport] > m_pendingPeak[transport])
        m_pendingPeak[transport] = m_pending[transport];
    return ADMITTED;
}

iINCAdmission::Verdict iINCAdmission::establish(xuint32 id, const Source& source, xint64 now)
{
    EntryMap::iterator it = m_entries.find(id);
    if ((it != m_entries.end()) && it->second.established)
        return ADMITTED;

    const Transport transport = source.transport;
    if ((m_limits.maxEstablished > 0) && (m_established[transport] >= m_limits.maxEstablished))
        return REJECTED_ESTABLISHED_FULL;

    const bool charged = isCharged(source);
    if (charged && (m_limits.maxEstablishedPerSource > 0)) {
        LoadMap::const_iterator load = m_loads.find(source.key);
        if ((load != m_loads.end()) && (load->second.established[transport] >= m_limits.maxEstablishedPerSource))
            return REJECTED_ESTABLISHED_PER_SOURCE;
    }

    if (it == m_entries.end()) {
        it = m_entries.insert(std::make_pair(id, Entry())).first;
        it->second.probeWindow = now;
    } else {
        Entry& pending = it->second;
        if (pending.hasDeadline) {
            m_deadlines.erase(pending.deadline);
            pending.hasDeadline = false;
        }
        release(pending.source, pending.transport, true);
        --m_pending[pending.transport];
    }

    Entry& entry = it->second;
    entry.transport = transport;
    entry.source = charged ? source.key : iINCPeerKey();
    if (charged) ++m_loads[source.key].established[transport];
    entry.established = true;
    entry.received = 0;
    entry.lastActivity = now;
    entry.probed = false;

    if (++m_established[transport] > m_establishedPeak[transport])
        m_establishedPeak[transport] = m_established[transport];
    return ADMITTED;
}

void iINCAdmission::remove(xuint32 id)
{
    EntryMap::iterator it = m_entries.find(id);
    if (it == m_entries.end())
        return;

    Entry& entry = it->second;
    if (entry.established) {
        --m_established[entry.transport];
    } else {
        --m_pending[entry.transport];
        if (entry.hasDeadline) m_deadlines.erase(entry.deadline);
    }
    release(entry.source, entry.transport, !entry.established);
    m_entries.erase(it);
}

void iINCAdmission::release(const iINCPeerKey& source, Transport transport, bool pending)
{
    if (source.isNull())
        return;

    LoadMap::iterator load = m_loads.find(source);
    if (load == m_loads.end())
        return;

    if (pending) --load->second.pending[transport];
    else --load->second.established[transport];
    if (load->second.isIdle())
        m_loads.erase(load);
}

bool iINCAdmission::isPendingFull(Transport transport) const
{
    return (m_limits.maxPending > 0) && (m_pending[transport] >= m_limits.maxPending);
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

void iINCAdmission::takeExpired(xint64 now, std::vector<xuint32>& expired)
{
    while (!m_deadlines.empty() && (m_deadlines.front().at <= now)) {
        const xuint32 id = m_deadlines.front().id;
        expired.push_back(id);
        remove(id);
    }
}

iINCAdmission::Liveness iINCAdmission::checkLiveness(xuint32 id, xuint64 received, xint64 writeBlockedSince, xint64 now)
{
    if (m_limits.livenessTimeout <= 0)
        return LIVE;

    EntryMap::iterator it = m_entries.find(id);
    if ((it == m_entries.end()) || !it->second.established)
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

// Indexed by iINCSupervisor::Event; events without a message are only counted.
static const char* const EVENT_MESSAGES[] = {
    IX_NULLPTR,
    "Refused connection: too many connections in handshake",
    "Refused connection: too many connections in handshake from this client",
    "Refused handshake: connection limit reached",
    "Refused handshake: connection limit of this client reached",
    "Refused handshake",
    "Closed connection: handshake not completed in time",
    "Closed connection: protocol violation",
    "Rejected malformed request",
    "Ignored message of a type the server does not handle",
    IX_NULLPTR,
    "Closed connection: peer stopped answering",
    "Closed connection: peer stopped reading",
    "Closed connection: too many pings or handshakes",
    "Refused stream: channel limit of the connection reached",
    "Refused subscription: subscription limit of the connection reached",
    "Refused method call: too many calls awaiting a reply",
    IX_NULLPTR,
    "Paused accepting: too many connections in handshake",
    "Paused accepting: out of descriptors or memory"
};
IX_COMPILER_VERIFY(sizeof(EVENT_MESSAGES) / sizeof(EVENT_MESSAGES[0]) == iINCSupervisor::EVENT_COUNT);

static iINCAdmission::Source sourceOf(const iINCDevice* device)
{
    iINCAdmission::Source source;
    source.key = device->peerKey();
    source.trusted = device->isTrustedPeer();
    source.transport = device->isDatagram() ? iINCAdmission::DATAGRAM : iINCAdmission::STREAM;
    return source;
}

iINCSupervisor::iINCSupervisor(const iString& serverName, xuint32 session, const iINCAdmission::Limits& limits, const std::vector<iINCDevice*>& listeners)
    : iObject(serverName)
    , m_session(session)
    , m_policy(limits)
    , m_listeners(listeners)
    , m_liveListeners(listeners)
    , m_keepaliveInterval(std::max(limits.livenessTimeout / 4, MIN_KEEPALIVE_INTERVAL))
    , m_resourceBackoff(MIN_RESOURCE_BACKOFF)
    , m_deadlineTimer(0)
    , m_keepaliveTimer(0)
    , m_resumeTimer(0)
    , m_acceptPaused(false)
    , m_resourcePaused(false)
    , m_shuttingDown(false)
{
    for (int i = 0; i < EVENT_COUNT; ++i)
        m_counters[i] = 0;

    for (size_t i = 0; i < m_listeners.size(); ++i)
        iObject::connect(m_listeners[i], &iINCDevice::errorOccurred, this, &iINCSupervisor::onListenerError, iShell::DirectConnection);
}

iINCSupervisor::~iINCSupervisor()
{
    // A thread that adopted it after its own thread finished returns the timer ids here
    shutdown();
}

bool iINCSupervisor::admit(xuint32 id, const iINCDevice* device)
{
    if (m_shuttingDown)
        return false;

    const iINCAdmission::Verdict verdict = m_policy.accept(id, sourceOf(device), monotonicNow());
    if (iINCAdmission::ADMITTED != verdict) {
        record((iINCAdmission::REJECTED_PENDING_FULL == verdict) ? EVENT_REJECTED_PENDING_FULL : EVENT_REJECTED_PENDING_PER_CLIENT, device);
        return false;
    }

    record(EVENT_ACCEPTED, device);
    m_resourceBackoff = MIN_RESOURCE_BACKOFF;
    armDeadlineTimer();
    updateAcceptGate();
    return true;
}

bool iINCSupervisor::establish(xuint32 id, const iINCDevice* device)
{
    const iINCAdmission::Verdict verdict = m_policy.establish(id, sourceOf(device), monotonicNow());
    if (iINCAdmission::ADMITTED != verdict) {
        record((iINCAdmission::REJECTED_ESTABLISHED_FULL == verdict) ? EVENT_REJECTED_ESTABLISHED_FULL : EVENT_REJECTED_ESTABLISHED_PER_CLIENT, device);
        return false;
    }

    if (!m_keepaliveTimer && !m_shuttingDown && (m_policy.limits().livenessTimeout > 0))
        m_keepaliveTimer = startPreciseTimer(m_keepaliveInterval, 0, CoarseTimer);
    updateAcceptGate();
    return true;
}

void iINCSupervisor::release(xuint32 id)
{
    m_policy.remove(id);
    if (m_keepaliveTimer && (0 == m_policy.establishedCount(iINCAdmission::STREAM))
        && (0 == m_policy.establishedCount(iINCAdmission::DATAGRAM))) {
        killTimer(m_keepaliveTimer);
        m_keepaliveTimer = 0;
    }
    updateAcceptGate();
}

bool iINCSupervisor::allowProbe(const iINCConnection* conn)
{
    if (m_policy.allowProbe(conn->connectionId(), monotonicNow()))
        return true;

    record(EVENT_PROBE_FLOOD, conn);
    return false;
}

iINCAdmission::Liveness iINCSupervisor::checkLiveness(const iINCConnection* conn, xuint64 received, xint64 writeBlockedSince)
{
    const iINCAdmission::Liveness liveness = m_policy.checkLiveness(conn->connectionId(), received, writeBlockedSince, monotonicNow());
    switch (liveness) {
    case iINCAdmission::PROBE:   record(EVENT_KEEPALIVE_PROBE, conn); break;
    case iINCAdmission::DEAD:    record(EVENT_KEEPALIVE_TIMEOUT, conn); break;
    case iINCAdmission::STALLED: record(EVENT_WRITE_STALL, conn); break;
    default: break;
    }
    return liveness;
}

bool iINCSupervisor::count(Event event)
{
    ++m_counters[event];
    return IX_NULLPTR != EVENT_MESSAGES[event];
}

void iINCSupervisor::report(Event event, const iString& peer, const iString& detail)
{
    if (detail.isEmpty())
        ilog_notice("[", objectName(), "][", peer, "] ", EVENT_MESSAGES[event]);
    else
        ilog_notice("[", objectName(), "][", peer, "] ", EVENT_MESSAGES[event], ": ", detail);
}

void iINCSupervisor::record(Event event)
{
    if (count(event))
        report(event, iString(), iString());
}

void iINCSupervisor::record(Event event, const iINCConnection* conn, const iString& detail)
{
    if (count(event))
        report(event, conn->peerAddress(), detail);
}

void iINCSupervisor::record(Event event, const iINCDevice* device, const iString& detail)
{
    if (count(event))
        report(event, device->peerAddress(), detail);
}

void iINCSupervisor::shutdown()
{
    m_shuttingDown = true;
    if (m_deadlineTimer) killTimer(m_deadlineTimer);
    if (m_keepaliveTimer) killTimer(m_keepaliveTimer);
    if (m_resumeTimer) killTimer(m_resumeTimer);
    m_deadlineTimer = 0;
    m_keepaliveTimer = 0;
    m_resumeTimer = 0;
}

iString iINCSupervisor::metrics() const
{
    xuint64 droppedDatagrams = 0;
    for (size_t i = 0; i < m_listeners.size(); ++i)
        droppedDatagrams += m_listeners[i]->rejectedDatagrams();

    return iString::asprintf(
        "\n  admission: pending stream/datagram=%d/%d (peak %d/%d) established stream/datagram=%d/%d (peak %d/%d) "
        "accepted=%llu refused pending full/per-client=%llu/%llu established full/per-client=%llu/%llu "
        "handshakeFailures=%llu handshakeTimeouts=%llu protocolViolations=%llu "
        "malformedRequests=%llu unhandledMessages=%llu keepalive probes/timeouts=%llu/%llu "
        "writeStalls=%llu pingFloods=%llu quota channels/subscriptions/calls=%llu/%llu/%llu repeatedCalls=%llu "
        "acceptPauses pending/resource=%llu/%llu datagramsDropped=%llu",
        m_policy.pendingCount(iINCAdmission::STREAM), m_policy.pendingCount(iINCAdmission::DATAGRAM),
        m_policy.pendingPeak(iINCAdmission::STREAM), m_policy.pendingPeak(iINCAdmission::DATAGRAM),
        m_policy.establishedCount(iINCAdmission::STREAM), m_policy.establishedCount(iINCAdmission::DATAGRAM),
        m_policy.establishedPeak(iINCAdmission::STREAM), m_policy.establishedPeak(iINCAdmission::DATAGRAM),
        (unsigned long long)m_counters[EVENT_ACCEPTED],
        (unsigned long long)m_counters[EVENT_REJECTED_PENDING_FULL],
        (unsigned long long)m_counters[EVENT_REJECTED_PENDING_PER_CLIENT],
        (unsigned long long)m_counters[EVENT_REJECTED_ESTABLISHED_FULL],
        (unsigned long long)m_counters[EVENT_REJECTED_ESTABLISHED_PER_CLIENT],
        (unsigned long long)m_counters[EVENT_HANDSHAKE_FAILED],
        (unsigned long long)m_counters[EVENT_HANDSHAKE_TIMEOUT],
        (unsigned long long)m_counters[EVENT_PROTOCOL_VIOLATION],
        (unsigned long long)m_counters[EVENT_MALFORMED_REQUEST],
        (unsigned long long)m_counters[EVENT_UNHANDLED_MESSAGE],
        (unsigned long long)m_counters[EVENT_KEEPALIVE_PROBE],
        (unsigned long long)m_counters[EVENT_KEEPALIVE_TIMEOUT],
        (unsigned long long)m_counters[EVENT_WRITE_STALL],
        (unsigned long long)m_counters[EVENT_PROBE_FLOOD],
        (unsigned long long)m_counters[EVENT_CHANNEL_QUOTA],
        (unsigned long long)m_counters[EVENT_SUBSCRIPTION_QUOTA],
        (unsigned long long)m_counters[EVENT_CALL_QUOTA],
        (unsigned long long)m_counters[EVENT_REPEATED_CALL],
        (unsigned long long)m_counters[EVENT_ACCEPT_PAUSED_PENDING],
        (unsigned long long)m_counters[EVENT_ACCEPT_PAUSED_RESOURCE],
        (unsigned long long)droppedDatagrams);
}

bool iINCSupervisor::event(iEvent* e)
{
    if (iEvent::Timer != e->type())
        return iObject::event(e);

    const int timerId = static_cast<iTimerEvent*>(e)->timerId();
    if (timerId == m_deadlineTimer) {
        killTimer(m_deadlineTimer);
        m_deadlineTimer = 0;
        expireHandshakes();
        return true;
    }

    if (timerId == m_keepaliveTimer) {
        IEMIT livenessCheckDue();
        return true;
    }

    if (timerId == m_resumeTimer) {
        killTimer(m_resumeTimer);
        m_resumeTimer = 0;
        m_resourcePaused = false;
        updateAcceptGate();
        return true;
    }

    return iObject::event(e);
}

void iINCSupervisor::onListenerError(xint32 errorCode)
{
    if (INC_ERROR_RESOURCE_UNAVAILABLE == errorCode) {
        pauseForResources();
        return;
    }

    retireListener(static_cast<iINCDevice*>(sender()), errorCode);
}

void iINCSupervisor::retireListener(iINCDevice* listener, xint32 errorCode)
{
    std::vector<iINCDevice*>::iterator it = std::find(m_liveListeners.begin(), m_liveListeners.end(), listener);
    if (it == m_liveListeners.end())
        return;

    // The other listeners keep serving; only the failed socket is given up, and with a datagram
    // listener the connections of its peers, which all use that socket
    m_liveListeners.erase(it);
    ilog_error("[", objectName(), "] Listener failed with error ", errorCode, ", ",
               static_cast<int>(m_liveListeners.size()), " listener(s) left");
    listener->close();

    if (m_liveListeners.empty() && !m_shuttingDown)
        IEMIT listenersLost(m_session, errorCode);
}

void iINCSupervisor::pauseForResources()
{
    if (m_resourcePaused || m_shuttingDown)
        return;

    // Accepting again right away would spin on the same EMFILE; back off until descriptors free up
    m_resourcePaused = true;
    record(EVENT_ACCEPT_PAUSED_RESOURCE);
    m_resumeTimer = startPreciseTimer(m_resourceBackoff, 0, PreciseTimer);
    m_resourceBackoff = std::min(m_resourceBackoff * 2, MAX_RESOURCE_BACKOFF);
    updateAcceptGate();
}

void iINCSupervisor::updateAcceptGate()
{
    if (m_shuttingDown)
        return;

    const bool pause = m_resourcePaused || m_policy.isPendingFull(iINCAdmission::STREAM);
    if (pause == m_acceptPaused)
        return;

    // Waiting connections stay in the listen backlog instead of displacing those mid-handshake
    m_acceptPaused = pause;
    if (pause && !m_resourcePaused)
        record(EVENT_ACCEPT_PAUSED_PENDING);

    for (size_t i = 0; i < m_liveListeners.size(); ++i) {
        // Every peer of a datagram listener shares its socket, so it keeps reading and refuses new peers instead
        if (!m_liveListeners[i]->isDatagram())
            m_liveListeners[i]->configEventAbility(!pause, false);
    }
}

void iINCSupervisor::armDeadlineTimer()
{
    if (m_deadlineTimer || m_shuttingDown)
        return;

    const xint64 deadline = m_policy.nextDeadline();
    if (deadline < 0)
        return;

    const xint64 delay = deadline - monotonicNow();
    m_deadlineTimer = startPreciseTimer((delay > 0) ? delay : 0, 0, PreciseTimer);
}

void iINCSupervisor::expireHandshakes()
{
    std::vector<xuint32> expired;
    m_policy.takeExpired(monotonicNow(), expired);
    for (size_t i = 0; i < expired.size(); ++i)
        IEMIT handshakeExpired(expired[i]);

    armDeadlineTimer();
    updateAcceptGate();
}

void iINCSupervisor::handshakeExpired(xuint32 id) ISIGNAL(handshakeExpired, id)

void iINCSupervisor::livenessCheckDue() ISIGNAL(livenessCheckDue)

void iINCSupervisor::listenersLost(xuint32 session, xint32 errorCode) ISIGNAL(listenersLost, session, errorCode)

} // namespace iShell
