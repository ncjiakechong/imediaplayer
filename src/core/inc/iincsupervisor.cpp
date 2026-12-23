/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincsupervisor.cpp
/// @brief   Supervision of the connections of one IO thread of an INC server
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#include <algorithm>

#include <core/inc/iincconnection.h>
#include <core/inc/iincerror.h>
#include <core/inc/iincserver.h>
#include <core/kernel/icoreapplication.h>
#include <core/kernel/ideadlinetimer.h>
#include <core/kernel/ievent.h>
#include <core/kernel/ieventdispatcher.h>
#include <core/utils/ivarlengtharray.h>
#include <core/io/ilog.h>

#include "inc/iincsupervisor.h"
#include "inc/iincthreadpool.h"
#include "inc/iincprotocol.h"

#define ILOG_TAG "ix_inc"

namespace iShell {

static const xint64 NSECS_PER_MSEC = 1000LL * 1000LL;
static const xint64 NSECS_PER_SEC = 1000LL * NSECS_PER_MSEC;

static const xint64 MIN_RESOURCE_BACKOFF = 100 * NSECS_PER_MSEC;
static const xint64 MAX_RESOURCE_BACKOFF = NSECS_PER_SEC;
static const xint64 MIN_KEEPALIVE_INTERVAL = 100 * NSECS_PER_MSEC;
/// How often an IO thread tells the others its connection counters, when there are others
static const int METRICS_PUBLISH_MS = 1000;

static xint64 monotonicNow()
{
    return iDeadlineTimer::current(CoarseTimer).deadlineNSecs();
}

static iINCAdmission::Source sourceOf(const iINCDevice* device)
{
    iINCAdmission::Source source;
    source.key = device->peerKey();
    source.trusted = device->isTrustedPeer();
    source.transport = device->isDatagram() ? iINCAdmission::DATAGRAM : iINCAdmission::STREAM;
    return source;
}

namespace {

/// Hands an accepted device to the IO thread that is to serve it
/// @details Owns the device, and the charge of its connection, until the thread takes them. Dropped
///          untaken, because that thread ended first or the pool was stopping, it closes the device
///          and gives the charge back.
///          It holds the ledger itself, since it goes with the supervisor it was posted to after that
///          supervisor let go of the ledger; the pool deletes that supervisor before itself.
class iINCHandoffEvent : public iEvent
{
public:
    iINCHandoffEvent(iINCThreadPool* pool, int slot, iINCAdmission::Ledger* ledger, iINCDevice* device,
                     xuint32 id, const iINCAdmission::Ticket& ticket)
        : iEvent(static_cast<unsigned short>(eventType()))
        , m_pool(pool)
        , m_ledger(ledger)
        , m_device(device)
        , m_ticket(ticket)
        , m_id(id)
        , m_slot(slot)
    {}

    ~iINCHandoffEvent()
    {
        if (IX_NULLPTR == m_device)
            return;

        // One left undelivered by an ended thread adopts the device here
        iThread* current = iThread::currentThread();
        if (m_device->thread() != current)
            m_device->moveToThread(current);
        m_device->close();
        m_device->deleteLater();
        iINCAdmission::refund(*m_ledger, m_ticket);
        m_pool->dropLoad(m_slot);
    }

    static int eventType()
    {
        static const int type = iEvent::registerEventType();
        return type;
    }

    iINCDevice* take()
    {
        iINCDevice* device = m_device;
        m_device = IX_NULLPTR;
        return device;
    }

    xuint32 id() const { return m_id; }
    const iINCAdmission::Ticket& ticket() const { return m_ticket; }

private:
    iINCThreadPool* m_pool;
    iSharedDataPointer<iINCAdmission::Ledger> m_ledger;
    iINCDevice* m_device;
    iINCAdmission::Ticket m_ticket;
    xuint32 m_id;
    int m_slot;

    IX_DISABLE_COPY(iINCHandoffEvent)
};

struct LivenessFinding
{
    xuint32 connId;
    iINCAdmission::Liveness liveness;
};

} // namespace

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

iINCSupervisor::iINCSupervisor(iINCServer* server, xuint32 session, iINCThreadPool* pool, int slot, iINCAdmission::Ledger* ledger)
    : iObject(pool->objectName())
    , m_server(server)
    , m_pool(pool)
    , m_slot(slot)
    , m_session(session)
    , m_ledger(ledger)
    , m_admission(ledger->limits(), *ledger, ledger->sources(slot))
    , m_keepaliveInterval(std::max(ledger->limits().livenessTimeout / 4, MIN_KEEPALIVE_INTERVAL))
    , m_resourceBackoff(MIN_RESOURCE_BACKOFF)
    , m_deadlineTimer(0)
    , m_keepaliveTimer(0)
    , m_resumeTimer(0)
    , m_publishTimer(0)
    , m_acceptPaused(false)
    , m_resourcePaused(false)
    , m_shuttingDown(false)
    , m_gateUpdatePosted(0)
    , m_publishedConnections(0)
{
}

iINCSupervisor::~iINCSupervisor()
{
    // A thread that adopted it after its own thread finished returns the timer ids here
    shutdown();
}

iObject* iINCSupervisor::createMember(iObject* owner, int slot)
{
    // It serves connections the owner accepted, so it belongs to the same session
    const iINCSupervisor* primary = static_cast<const iINCSupervisor*>(owner);
    return new iINCSupervisor(primary->m_server, primary->m_session, primary->m_pool, slot, primary->m_ledger.data());
}

void iINCSupervisor::memberIdle(iObject* owner, int slot)
{
    invokeMethod(static_cast<iINCSupervisor*>(owner), &iINCSupervisor::onMemberIdle, slot, iShell::QueuedConnection);
}

void iINCSupervisor::onPendingGate(void* context, iINCAdmission::Transport transport, bool full)
{
    // A datagram listener never stops reading; it refuses new peers itself. Room made while the
    // session closes down concerns no thread of it any more.
    iINCThreadPool* pool = static_cast<iINCThreadPool*>(context);
    if ((iINCAdmission::STREAM != transport) || pool->isStopping())
        return;

    if (full)
        static_cast<iINCSupervisor*>(pool->worker(0))->record(EVENT_ACCEPT_PAUSED_PENDING);
    for (int i = 0; i < pool->primaries(); ++i)
        static_cast<iINCSupervisor*>(pool->worker(i))->requestGateUpdate();
}

void iINCSupervisor::addListener(iINCDevice* listener, int maxThreads, int spawnThreshold)
{
    Cluster cluster;
    cluster.listener = listener;
    cluster.maxThreads = std::max(maxThreads, 1);
    cluster.spawnThreshold = std::max(spawnThreshold, 1);
    cluster.live = true;
    m_clusters.push_back(cluster);
    iObject::connect(listener, &iINCDevice::newConnection, this, &iINCSupervisor::onNewConnection, iShell::DirectConnection);
    iObject::connect(listener, &iINCDevice::errorOccurred, this, &iINCSupervisor::onListenerError, iShell::DirectConnection);
}

void iINCSupervisor::startListening()
{
    // Posted before the pool stopped, it may still come after it, also to the owner thread
    if (m_shuttingDown || m_pool->isStopping())
        return;

    iEventDispatcher* dispatcher = iEventDispatcher::instance();
    for (size_t i = 0; i < m_clusters.size(); ++i) {
        iINCDevice* listener = m_clusters[i].listener;
        if (!dispatcher || !listener->startEventMonitoring(dispatcher))
            retireListener(listener, INC_ERROR_INTERNAL);
    }
}

iINCConnection* iINCSupervisor::connection(xuint32 id) const
{
    ConnectionMap::const_iterator it = m_connections.find(id);
    return (it != m_connections.end()) ? it->second : IX_NULLPTR;
}

void iINCSupervisor::insert(iINCConnection* conn)
{
    m_connections[conn->connectionId()] = conn;
    armDeadlineTimer();
    // The other IO threads read these counters instead of waiting for this one
    if (!m_publishTimer && !m_shuttingDown && (m_pool->size() > 1))
        m_publishTimer = startTimer(METRICS_PUBLISH_MS, 0, CoarseTimer);
}

void iINCSupervisor::forget(xuint32 id)
{
    drop(id, IX_NULLPTR);
    unload();
}

bool iINCSupervisor::release(const iINCConnection* conn, bool* established)
{
    const xuint32 id = conn->connectionId();
    ConnectionMap::iterator it = m_connections.find(id);
    if ((it == m_connections.end()) || (it->second != conn))
        return false;

    m_connections.erase(it);
    drop(id, established);
    return true;
}

void iINCSupervisor::drop(xuint32 id, bool* established)
{
    m_admission.remove(id, established);
    if (m_keepaliveTimer && (0 == m_admission.localEstablished())) {
        killTimer(m_keepaliveTimer);
        m_keepaliveTimer = 0;
    }
    if (m_publishTimer && m_connections.empty()) {
        killTimer(m_publishTimer);
        m_publishTimer = 0;
        publishMetrics();
    }
}

void iINCSupervisor::unload()
{
    if (m_shuttingDown)
        return;

    m_pool->dropLoad(m_slot);

    // A quieter primary may leave its cluster threads to spare
    for (size_t i = 0; i < m_clusters.size(); ++i) {
        if (!m_clusters[i].members.empty())
            shrink(m_clusters[i]);
    }
}

bool iINCSupervisor::establish(const iINCConnection* conn)
{
    if (m_shuttingDown)
        return true;

    switch (m_admission.establish(conn->connectionId(), monotonicNow())) {
    case iINCAdmission::ADMITTED:
        break;
    case iINCAdmission::REJECTED_ESTABLISHED_FULL:
        record(EVENT_REJECTED_ESTABLISHED_FULL, conn);
        return false;
    case iINCAdmission::REJECTED_ESTABLISHED_PER_SOURCE:
        record(EVENT_REJECTED_ESTABLISHED_PER_CLIENT, conn);
        return false;
    default:
        // Its handshake deadline passed, so it is on its way out already
        return false;
    }

    if (!m_keepaliveTimer && (m_admission.limits().livenessTimeout > 0))
        m_keepaliveTimer = startPreciseTimer(m_keepaliveInterval, 0, CoarseTimer);
    return true;
}

bool iINCSupervisor::allowProbe(const iINCConnection* conn)
{
    if (m_admission.allowProbe(conn->connectionId(), monotonicNow()))
        return true;

    record(EVENT_PROBE_FLOOD, conn);
    return false;
}

void iINCSupervisor::stopTiming(const iINCConnection* conn)
{
    m_admission.stopTiming(conn->connectionId());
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

bool iINCSupervisor::count(Event event)
{
    // A session that shut down counts nothing, as a new one may already be under way
    if (m_shuttingDown)
        return false;

    ++m_server->m_events[event];
    return IX_NULLPTR != EVENT_MESSAGES[event];
}

void iINCSupervisor::report(Event event, const iString& peer, const iString& detail) const
{
    if (detail.isEmpty())
        ilog_notice("[", objectName(), "][", peer, "] ", EVENT_MESSAGES[event]);
    else
        ilog_notice("[", objectName(), "][", peer, "] ", EVENT_MESSAGES[event], ": ", detail);
}

void iINCSupervisor::shutdown()
{
    m_shuttingDown = true;
    if (m_deadlineTimer) killTimer(m_deadlineTimer);
    if (m_keepaliveTimer) killTimer(m_keepaliveTimer);
    if (m_resumeTimer) killTimer(m_resumeTimer);
    if (m_publishTimer) killTimer(m_publishTimer);
    m_deadlineTimer = 0;
    m_keepaliveTimer = 0;
    m_resumeTimer = 0;
    m_publishTimer = 0;

    for (size_t i = 0; i < m_clusters.size(); ++i)
        iObject::disconnect(m_clusters[i].listener, IX_NULLPTR, this, IX_NULLPTR);
    m_clusters.clear();
}

iINCConnection* iINCSupervisor::takeConnection()
{
    if (m_connections.empty())
        return IX_NULLPTR;

    ConnectionMap::iterator it = m_connections.begin();
    iINCConnection* conn = it->second;
    m_connections.erase(it);
    return conn;
}

void iINCSupervisor::deliverEvent(iString name, xuint16 version, iByteArray data)
{
    // A failed send closes its connection, which erases it from the table
    iVarLengthArray<xuint32, 16> subscribers;
    for (ConnectionMap::const_iterator it = m_connections.begin(); it != m_connections.end(); ++it) {
        if (it->second->isSubscribed(name))
            subscribers.append(it->first);
    }

    for (int i = 0; i < subscribers.size(); ++i) {
        ConnectionMap::iterator it = m_connections.find(subscribers[i]);
        if (it != m_connections.end())
            it->second->sendEvent(name, version, data);
    }
}

void iINCSupervisor::collectMetrics(bool perConnection, iINCMetricsTally* tally)
{
    for (ConnectionMap::const_iterator it = m_connections.begin(); it != m_connections.end(); ++it) {
        const iINCConnection* conn = it->second;
        const iINCMetrics::Snapshot s = conn->m_protocol->metrics().snapshot();
        tally->add(s);
        if (!perConnection)
            continue;

        tally->detail += iString::asprintf(
            "\n  [%s#%u] msg tx/rx=%llu/%llu bytes tx/rx=%llu/%llu "
            "bin tx/rx=%llu/%llu binDropped invalid/unknownChannel=%llu/%llu shm hit/miss=%llu/%llu "
            "ops new/done/timeout=%llu/%llu/%llu "
            "queueDrops=%llu queuePeak=%llu",
            conn->peerName().toUtf8().constData(),
            (unsigned)conn->connectionId(),
            (unsigned long long)s.messagesSent, (unsigned long long)s.messagesReceived,
            (unsigned long long)s.bytesSent, (unsigned long long)s.bytesReceived,
            (unsigned long long)s.binaryFramesSent, (unsigned long long)s.binaryFramesRecv,
            (unsigned long long)s.binaryFramesInvalid, (unsigned long long)s.binaryFramesUnknownChannel,
            (unsigned long long)s.shmHits, (unsigned long long)s.shmMisses,
            (unsigned long long)s.operationsCreated, (unsigned long long)s.operationsCompleted,
            (unsigned long long)s.operationsTimeout,
            (unsigned long long)s.sendQueueDrops, (unsigned long long)s.sendQueuePeak);
    }
}

void iINCSupervisor::requestGateUpdate()
{
    if (iThread::currentThread() == thread()) {
        updateAcceptGate();
        return;
    }

    // One queued update reads every change made before it runs
    if (m_gateUpdatePosted.testAndSet(0, 1))
        invokeMethod(this, &iINCSupervisor::applyGateUpdate, iShell::QueuedConnection);
}

void iINCSupervisor::applyGateUpdate()
{
    m_gateUpdatePosted = 0;
    updateAcceptGate();
}

void iINCSupervisor::onMemberIdle(int slot)
{
    if (m_shuttingDown)
        return;

    for (size_t i = 0; i < m_clusters.size(); ++i) {
        Cluster& cluster = m_clusters[i];
        if (std::find(cluster.members.begin(), cluster.members.end(), slot) != cluster.members.end()) {
            shrink(cluster);
            return;
        }
    }
}

bool iINCSupervisor::hasSpareThread(const Cluster& cluster) const
{
    // The cluster can do with one thread less once the others would be at most half as busy as the threshold
    xuint32 total = m_pool->load(m_slot);
    int active = 1;
    for (size_t i = 0; i < cluster.members.size(); ++i) {
        total += m_pool->load(cluster.members[i]);
        if (!m_pool->isDraining(cluster.members[i]))
            ++active;
    }
    return (active > 1) && (total <= static_cast<xuint32>((active - 1) * cluster.spawnThreshold / 2));
}

void iINCSupervisor::shrink(Cluster& cluster)
{
    // This thread alone hands the cluster's threads connections and changes its members, so loads only drop
    // meanwhile. A thread serving none goes back to the pool at once, drained or not: another listener may need it.
    for (size_t i = 0; i < cluster.members.size();) {
        const int member = cluster.members[i];
        if (0 == m_pool->load(member)) {
            cluster.members.erase(cluster.members.begin() + i);
            m_pool->giveBack(member);
        } else {
            ++i;
        }
    }

    // Of those still serving some, the quietest takes no new connections while the cluster can do without it
    while (hasSpareThread(cluster)) {
        int quietest = -1;
        for (size_t i = 0; i < cluster.members.size(); ++i) {
            const int member = cluster.members[i];
            if (!m_pool->isDraining(member) && ((quietest < 0) || (m_pool->load(member) < m_pool->load(quietest))))
                quietest = member;
        }
        m_pool->drain(quietest);
    }
}

int iINCSupervisor::pick(Cluster& cluster)
{
    shrink(cluster);

    int best = m_slot;
    xuint32 bestLoad = m_pool->load(m_slot);
    for (size_t i = 0; i < cluster.members.size(); ++i) {
        const int member = cluster.members[i];
        if (!m_pool->isDraining(member) && (m_pool->load(member) < bestLoad)) {
            best = member;
            bestLoad = m_pool->load(member);
        }
    }
    if (bestLoad < static_cast<xuint32>(cluster.spawnThreshold))
        return best;

    // Every thread is busy: one still draining is taken back before another one is leased
    int revived = -1;
    for (size_t i = 0; i < cluster.members.size(); ++i) {
        const int member = cluster.members[i];
        if (m_pool->isDraining(member) && (m_pool->load(member) < ((revived < 0) ? bestLoad : m_pool->load(revived))))
            revived = member;
    }
    if (revived >= 0) {
        m_pool->undrain(revived);
        return revived;
    }

    if (static_cast<int>(cluster.members.size()) + 1 < cluster.maxThreads) {
        const int leased = m_pool->lease(m_slot);
        if (leased >= 0) {
            cluster.members.push_back(leased);
            return leased;
        }
    }
    return best;
}

void iINCSupervisor::onNewConnection(iINCDevice* device)
{
    if (!device)
        return;

    Cluster* cluster = IX_NULLPTR;
    for (size_t i = 0; i < m_clusters.size(); ++i) {
        if (m_clusters[i].listener == sender())
            cluster = &m_clusters[i];
    }
    // The session takes on no connection once its pool stops
    if (m_shuttingDown || m_pool->isStopping() || !cluster) {
        device->close();
        device->deleteLater();
        return;
    }

    // Admission counts the connection as pending until its handshake completes
    iINCAdmission::Ticket ticket;
    const iINCAdmission::Verdict verdict = m_admission.charge(sourceOf(device), monotonicNow(), ticket);
    if (iINCAdmission::ADMITTED != verdict) {
        record((iINCAdmission::REJECTED_PENDING_FULL == verdict) ? EVENT_REJECTED_PENDING_FULL : EVENT_REJECTED_PENDING_PER_CLIENT, device);
        device->close();
        device->deleteLater();
        return;
    }

    record(EVENT_ACCEPTED, device);
    m_resourceBackoff = MIN_RESOURCE_BACKOFF;
    const xuint32 id = m_server->nextId();

    // The peers of a datagram listener share its socket, so they stay on its thread
    const int target = device->isDatagram() ? m_slot : pick(*cluster);
    m_pool->addLoad(target);
    if (target == m_slot) {
        attach(device, id, ticket);
        return;
    }

    // Not monitored yet, the device stays quiet until the thread it moves to sets it up
    if (!device->moveToThread(m_pool->thread(target))) {
        device->close();
        device->deleteLater();
        iINCAdmission::refund(*m_ledger, ticket);
        m_pool->dropLoad(target);
        return;
    }
    iCoreApplication::postEvent(m_pool->worker(target), new iINCHandoffEvent(m_pool, target, m_ledger.data(), device, id, ticket));
}

void iINCSupervisor::attach(iINCDevice* device, xuint32 id, const iINCAdmission::Ticket& ticket)
{
    m_admission.track(id, ticket);
    m_server->attachConnection(this, device, id);
}

bool iINCSupervisor::event(iEvent* e)
{
    if (iINCHandoffEvent::eventType() == e->type()) {
        iINCHandoffEvent* handoff = static_cast<iINCHandoffEvent*>(e);
        // One that arrives once the pool stops is discarded with the event, which closes the device
        if (!m_shuttingDown && !m_pool->isStopping())
            attach(handoff->take(), handoff->id(), handoff->ticket());
        return true;
    }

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
        checkLiveness();
        return true;
    }

    if (timerId == m_resumeTimer) {
        killTimer(m_resumeTimer);
        m_resumeTimer = 0;
        m_resourcePaused = false;
        updateAcceptGate();
        return true;
    }

    if (timerId == m_publishTimer) {
        publishMetrics();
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
    if (m_shuttingDown)
        return;

    Cluster* cluster = IX_NULLPTR;
    for (size_t i = 0; i < m_clusters.size(); ++i) {
        if ((m_clusters[i].listener == listener) && m_clusters[i].live)
            cluster = &m_clusters[i];
    }
    if (!cluster)
        return;

    // The other listeners keep serving; only the failed socket is given up, and with a datagram
    // listener the connections of its peers, which all use that socket
    cluster->live = false;
    ilog_error("[", objectName(), "] Listener failed with error ", errorCode);
    listener->close();
    // The server counts the listeners of its session on its own thread, and closes once none is left
    invokeMethod(m_server, &iINCServer::onListenerRetired, m_session, errorCode, iShell::QueuedConnection);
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

    const bool pause = m_resourcePaused || m_admission.isPendingFull(iINCAdmission::STREAM);
    if (pause == m_acceptPaused)
        return;

    // Waiting connections stay in the listen backlog instead of displacing those mid-handshake
    m_acceptPaused = pause;
    for (size_t i = 0; i < m_clusters.size(); ++i) {
        // Every peer of a datagram listener shares its socket, so it keeps reading and refuses new peers instead
        const Cluster& cluster = m_clusters[i];
        if (cluster.live && !cluster.listener->isDatagram())
            cluster.listener->configEventAbility(!pause, false);
    }
}

void iINCSupervisor::armDeadlineTimer()
{
    if (m_deadlineTimer || m_shuttingDown)
        return;

    const xint64 deadline = m_admission.nextDeadline();
    if (deadline < 0)
        return;

    const xint64 delay = deadline - monotonicNow();
    m_deadlineTimer = startPreciseTimer((delay > 0) ? delay : 0, 0, PreciseTimer);
}

void iINCSupervisor::expireHandshakes()
{
    // Each one leaves the admission before its connection hears of it, which may close it right away
    const xint64 now = monotonicNow();
    xuint32 id = 0;
    while (m_admission.takeExpired(now, &id)) {
        ConnectionMap::iterator it = m_connections.find(id);
        if (it == m_connections.end())
            continue;

        iINCConnection* conn = it->second;
        record(EVENT_HANDSHAKE_TIMEOUT, conn);
        conn->byebye(INC_ERROR_TIMEOUT, false);
    }

    armDeadlineTimer();
}

void iINCSupervisor::checkLiveness()
{
    // Acting on a connection may close it and edit the table, so every connection is rated first
    const xint64 now = monotonicNow();
    iVarLengthArray<LivenessFinding, 16> findings;
    for (ConnectionMap::const_iterator it = m_connections.begin(); it != m_connections.end(); ++it) {
        const iINCConnection* conn = it->second;
        const iINCProtocol* protocol = conn->m_protocol;
        LivenessFinding finding;
        finding.connId = it->first;
        finding.liveness = m_admission.checkLiveness(it->first, protocol->metrics().messagesReceived(), protocol->writeBlockedSince(), now);
        switch (finding.liveness) {
        case iINCAdmission::PROBE:   record(EVENT_KEEPALIVE_PROBE, conn); break;
        case iINCAdmission::DEAD:    record(EVENT_KEEPALIVE_TIMEOUT, conn); break;
        case iINCAdmission::STALLED: record(EVENT_WRITE_STALL, conn); break;
        default: continue;
        }
        findings.append(finding);
    }

    for (int i = 0; i < findings.size(); ++i) {
        ConnectionMap::iterator it = m_connections.find(findings[i].connId);
        if (it == m_connections.end())
            continue;

        iINCConnection* conn = it->second;
        switch (findings[i].liveness) {
        case iINCAdmission::PROBE:
            // Liveness counts whatever traffic the probe brings back, so nothing waits for its PONG
            conn->m_protocol->forwardMessage(iINCMessage(INC_MSG_PING, conn->connectionId(), conn->m_protocol->nextSequence()));
            break;
        case iINCAdmission::DEAD:
            conn->byebye(INC_ERROR_TIMEOUT, false);
            break;
        default:
            // Nothing reaches a peer that stopped reading, not even a BYEBYE
            conn->close();
            break;
        }
    }
}

void iINCSupervisor::publishMetrics()
{
    iINCMetricsTally tally;
    collectMetrics(false, &tally);
    m_published.store(tally.totals);
    m_publishedConnections = tally.connections;
}

void iINCSupervisor::addPublished(iINCMetricsTally* tally) const
{
    tally->add(m_published.snapshot(), m_publishedConnections.value());
}

} // namespace iShell
