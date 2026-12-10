/////////////////////////////////////////////////////////////////
/// Copyright 2018-2026
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iincsupervisor.h
/// @brief   Supervision of the connections of one IO thread of an INC server
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IINCSUPERVISOR_H
#define IINCSUPERVISOR_H

#include <map>
#include <vector>
#if __cplusplus >= 201103L
#include <unordered_map>
#endif

#include <core/kernel/iobject.h>
#include <core/thread/iatomiccounter.h>
#include <core/utils/ibytearray.h>
#include <core/utils/ishareddata.h>
#include <core/utils/istring.h>

#include "inc/iincadmission.h"
#include "inc/iincmetrics.h"

namespace iShell {

class iINCConnection;
class iINCThreadPool;
class iINCServer;

/// @brief Supervises the connections of one IO thread of an iINCServer
/// @details Lives on its thread, next to the connections it serves: it keeps the table the server
///          finds them in, their handshake deadlines and their keepalive. On a thread that a
///          listener accepts on, it runs the listener as well: it charges every new connection,
///          spreads stream connections over the threads of the listener's cluster, stops
///          accepting while the stream pending table is full or descriptors run out, and retires
///          listeners that fail for good. It shares the ledger of the listening session with the
///          supervisors of the other IO threads, which run in the iINCThreadPool of the session.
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

    /// @param session Listening session of the server; what it tells the server's thread carries it
    /// @param slot Its slot in the pool, whose thread it is moved to
    /// @param ledger Ledger of the listening session; a slot the session accepts connections on counts
    ///        them per source in the ledger's table with its index
    iINCSupervisor(iINCServer* server, xuint32 session, iINCThreadPool* pool, int slot, iINCAdmission::Ledger* ledger);
    ~iINCSupervisor();

    /// The supervisor of a slot that the supervisor owner leased; the pool's worker factory
    static iObject* createMember(iObject* owner, int slot);

    /// A slot that the supervisor owner leased has no connection left; the pool's idle handler, any thread
    static void memberIdle(iObject* owner, int slot);

    /// The stream pending table of the session of the pool filled up or made room again; the
    /// ledger's gate handler, any thread
    static void onPendingGate(void* pool, iINCAdmission::Transport transport, bool full);

    int slot() const { return m_slot; }
    xuint32 session() const { return m_session; }
    const iINCAdmission::Limits& limits() const { return m_admission.limits(); }
    iINCAdmission::Ledger* ledger() const { return m_ledger.data(); }

    /// Accepts the connections of a listener; call before startListening()
    /// @param maxThreads Threads its connections may be spread over, this one included
    /// @param spawnThreshold Connections the least busy of those threads serves before another is leased
    void addListener(iINCDevice* listener, int maxThreads, int spawnThreshold);

    /// Starts monitoring its listeners; call on its thread once the pool runs it. A listener that cannot
    /// be monitored is retired like one that fails later. Does nothing once the pool stops.
    void startListening();

    /// The connection with that id that this thread serves, or null
    iINCConnection* connection(xuint32 id) const;

    /// Adds a connection the server set up on this thread
    void insert(iINCConnection* conn);

    /// Forgets a connection this thread was handed but that the server could not set up
    void forget(xuint32 id);

    /// Forgets a connection that is gone and gives back what it counted; false if this thread does
    /// not serve it. Call unload() once the server has torn the connection down.
    /// @param established Set to whether its handshake had completed
    bool release(const iINCConnection* conn, bool* established);

    /// A connection that release() forgot is torn down; once this thread serves none, it may go
    /// back to the pool
    void unload();

    /// The connection finished its handshake; false means it must be refused
    bool establish(const iINCConnection* conn);

    bool isEstablished(xuint32 id) const { return m_admission.isEstablished(id); }

    /// Counts a PING or handshake of the connection; false means it floods
    bool allowProbe(const iINCConnection* conn);

    /// The server said BYEBYE to the connection: the answer or the BYEBYE's own timeout ends it, no
    /// longer its handshake deadline or keepalive; it counts until release()
    void stopTiming(const iINCConnection* conn);

    /// Counts an event for dumpMetrics() and logs it as a notice, a level ilog still limits, since
    /// peers can repeat most events at will
    void record(Event event);
    void record(Event event, const iINCConnection* conn, const iString& detail = iString());
    void record(Event event, const iINCDevice* device, const iString& detail = iString());

    /// Stops its timers and leaves its listeners and the pool alone from now on; call on its own thread
    void shutdown();

    /// Takes a connection out of its table, for the server to close after shutdown(); null once none is left
    iINCConnection* takeConnection();

    /// Sends an event to the subscribers among its connections; call on its thread
    void deliverEvent(iString name, xuint16 version, iByteArray data);

    /// Adds up the counters of its connections; call on its thread
    void collectMetrics(bool perConnection, iINCMetricsTally* tally);

    /// Adds the counters its thread last published, at most a second ago; any thread
    void addPublished(iINCMetricsTally* tally) const;

    /// The stream pending table filled up or made room again; any thread
    void requestGateUpdate();

protected:
    bool event(iEvent* e) IX_OVERRIDE;

private:
    /// A listener that accepts on this thread, with the threads it leased
    struct Cluster
    {
        iINCDevice* listener;
        std::vector<int> members;   ///< Leased slots, this one excluded
        int maxThreads;
        int spawnThreshold;         ///< Connections the least busy of its threads serves before it leases another
        bool live;
    };

    void onNewConnection(iINCDevice* device);
    void onListenerError(xint32 errorCode);
    bool count(Event event);
    void report(Event event, const iString& peer, const iString& detail) const;
    void attach(iINCDevice* device, xuint32 id, const iINCAdmission::Ticket& ticket);
    void drop(xuint32 id, bool* established);
    int pick(Cluster& cluster);
    bool hasSpareThread(const Cluster& cluster) const;
    void shrink(Cluster& cluster);
    void onMemberIdle(int slot);
    void applyGateUpdate();
    void retireListener(iINCDevice* listener, xint32 errorCode);
    void pauseForResources();
    void updateAcceptGate();
    void armDeadlineTimer();
    void expireHandshakes();
    void checkLiveness();
    void publishMetrics();

    iINCServer*             m_server;
    iINCThreadPool*         m_pool;
    const int               m_slot;
    const xuint32           m_session;          ///< Listening session it serves; what it tells the server's thread carries it
    iSharedDataPointer<iINCAdmission::Ledger> m_ledger;   ///< Declared before the admission, which counts in it
    iINCAdmission           m_admission;
    #if __cplusplus >= 201103L
    typedef std::unordered_map<xuint32, iINCConnection*> ConnectionMap;
    #else
    typedef std::map<xuint32, iINCConnection*> ConnectionMap;
    #endif
    ConnectionMap           m_connections;
    std::vector<Cluster>    m_clusters;
    xint64                  m_keepaliveInterval;
    xint64                  m_resourceBackoff;
    int                     m_deadlineTimer;
    int                     m_keepaliveTimer;
    int                     m_resumeTimer;
    int                     m_publishTimer;
    bool                    m_acceptPaused;
    bool                    m_resourcePaused;
    bool                    m_shuttingDown;
    iAtomicCounter<int>     m_gateUpdatePosted;
    iINCMetrics             m_published;        ///< Counters of its connections, for the other IO threads
    iAtomicCounter<xuint64> m_publishedConnections;

    IX_DISABLE_COPY(iINCSupervisor)
};

} // namespace iShell

#endif // IINCSUPERVISOR_H
