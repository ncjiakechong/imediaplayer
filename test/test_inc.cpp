/*
 * @file test_inc.cpp
 * @brief Demo: 1 Server sending to Multiple Clients (TCP + Shared Memory Broadcast)
 * @details Tests shared memory usage when 1 server sends to multiple clients (3+)
 *          Note: Uses broadcastEvent instead of iINCStream because iINCStream is client-side only.
 */

#include <core/inc/iincserver.h>
#include <core/inc/iincserverconfig.h>
#include <core/inc/iincrouter.h>
#include <core/inc/iincconnection.h>
#include <core/inc/iinccontext.h>
#include <core/inc/iincstream.h>
#include <core/inc/iincerror.h>
#include <core/inc/iincoperation.h>
#include <core/kernel/icoreapplication.h>
#include <core/kernel/itimer.h>
#include <core/kernel/ideadlinetimer.h>
#include <core/thread/iatomiccounter.h>
#include <core/thread/imutex.h>
#include <core/thread/ithread.h>
#include <core/io/ilog.h>
#include <cstdlib>
#include <time.h>
#include <vector>
#include <list>
#include <map>
#include <utility>

// Apart from the other test cases, whose lines would otherwise use up the rate ilog allows the tag
#define ILOG_TAG "inctest"

using namespace iShell;

struct PerfOptions {
    PerfOptions()
        : payloadBytes(63 * 1024)
        , inflightPerClient(3)
        , logIntervalMs(10000)
        , opTimeoutMs(50)
        , enableChecksum(true)
    {}
    xint32 payloadBytes;
    xint32 inflightPerClient;
    xint32 logIntervalMs;
    xint32 opTimeoutMs;
    bool enableChecksum;
};


static xint64 calculateChecksum(const char* data, size_t size) {
    xint64 checksum = 0;
    if (size >= 24) {
        // Head 8 bytes
        for (int i = 0; i < 8; ++i) checksum ^= (xint64)(unsigned char)data[i] << (i * 8);
        
        // Middle 8 bytes
        size_t midStart = (size / 2) - 4;
        for (int i = 0; i < 8; ++i) checksum ^= (xint64)(unsigned char)data[midStart + i] << (i * 8);

        // Tail 8 bytes
        size_t tailStart = size - 8;
        for (int i = 0; i < 8; ++i) checksum ^= (xint64)(unsigned char)data[tailStart + i] << (i * 8);
    } else {
        // Fallback for small buffers
        for (size_t i = 0; i < size; ++i) {
             checksum ^= (xint64)(unsigned char)data[i] << ((i % 8) * 8);
        }
    }
    // XOR with size to ensure length changes are detected
    checksum ^= size;
    return checksum;
}

static inline xint64 currentTimeMs() {
    return iDeadlineTimer::current().deadline();
}

static double megabytesPerSecond(xint64 bytes, xint64 ms) {
    return (ms > 0) ? (double)bytes / ms * 1000.0 / 1024.0 / 1024.0 : 0.0;
}

// Reads the CPU time of the IO thread it lives on, for the server's statistics per IO thread
class ThreadProbe : public iObject
{
    IX_OBJECT(ThreadProbe)
public:
    ThreadProbe() : connections(0), bytesAcked(0), cpuAtStart(0) {}

    /// CPU time (ns) of its thread, read there; 0 once that thread ended
    xint64 cpuTime() {
        xint64 nsecs = 0;
        if (iThread::currentThread() == thread())
            readCpuTime(&nsecs);
        else if (thread() && thread()->isRunning())
            invokeMethod(this, &ThreadProbe::readCpuTime, &nsecs, BlockingQueuedConnection);
        return nsecs;
    }

    void readCpuTime(xint64* nsecs) {
        struct timespec now;
        *nsecs = (0 == clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now)) ? (xint64)now.tv_sec * 1000000000LL + now.tv_nsec : 0;
    }

    /// Called on its thread, so that @a target can delete it
    void moveTo(iThread* target) { moveToThread(target); }

    int connections;                    ///< Clients whose stream its thread serves
    iAtomicCounter<xint64> bytesAcked;  ///< Acknowledged by the clients its thread serves, or handed over to them as copies nobody acknowledges
    xint64 cpuAtStart;                  ///< Its thread's CPU time when the transmission started
};

// Server: Sends data to all connected clients via sendBinaryData (simulating stream)
class StreamServer : public iINCServer
{
    IX_OBJECT(StreamServer)
public:
    struct ClientInfo {
        ClientInfo(iINCConnection* c = IX_NULLPTR, xuint32 id = 0, ThreadProbe* p = IX_NULLPTR)
            : conn(c), channelId(id), probe(p) {}
        iINCConnection* conn;
        xuint32 channelId;
        ThreadProbe* probe;     ///< Of the IO thread serving the connection
    };

    struct SharedPacket {
        iByteArray data;
        xint64 checksum;
        iAtomicCounter<int> pending;
        SharedPacket(const iByteArray& d, xint64 c)
            : data(d)
            , checksum(c)
            , pending(0)
        {
        }
        SharedPacket(const SharedPacket& other)
            : data(other.data)
            , checksum(other.checksum)
            , pending(other.pending.value())
        {
        }
        SharedPacket& operator=(const SharedPacket& other) {
            if (this != &other) {
                data = other.data;
                checksum = other.checksum;
                pending = other.pending.value();
            }
            return *this;
        }
#if __cplusplus >= 201103L
        SharedPacket(SharedPacket&& other) noexcept
            : data(std::move(other.data))
            , checksum(other.checksum)
            , pending(other.pending.value())
        {
        }
        SharedPacket& operator=(SharedPacket&& other) noexcept {
            if (this != &other) {
                data = std::move(other.data);
                checksum = other.checksum;
                pending = other.pending.value();
            }
            return *this;
        }
#endif
    };

    struct CallbackContext {
        CallbackContext(StreamServer* s, SharedPacket* p, ThreadProbe* t)
            : server(s), packet(p), probe(t) {}
        StreamServer* server;
        SharedPacket* packet;
        ThreadProbe* probe;
    };

    StreamServer(int numClients, const PerfOptions& options, iObject* parent = IX_NULLPTR)
        : iINCServer(iString("Server"), parent)
        , m_numClients(numClients)
        , m_options(options)
        , m_startTime(0)
        , m_lastLogTime(0)
        , m_closing(0)
        , m_clientsLock(iMutex::Recursive)
        , m_bytesAtLastLog(0)
        , m_inflightPackets(0)
        , m_lastAckTime(0)
        , m_failedSends(0)
        , m_timedOutSends(0)
        , m_sampleTimer(IX_NULLPTR)
    {
        connect(this, &iINCServer::clientConnected, this, &StreamServer::onClientConnected);
        connect(this, &iINCServer::clientDisconnected, this, &StreamServer::onClientDisconnected);
        connect(this, &iINCServer::streamOpened, this, &StreamServer::onStreamOpened);
        connect(this, &iINCServer::streamClosed, this, &StreamServer::onStreamClosed);
    }

    ~StreamServer() {}

    // No drain here: iINCServer::close() is not virtual, and in combined mode the clients
    // ACK on this very thread, so blocking it would stall the completions we would wait for.
    // Teardown instead relies on the library cancelling every pending operation.
    void beginShutdown() {
        m_closing = 1;
    }

    bool start(const iString& url) {
        int result = listenOn(url);
        if (result != 0) {
            ilog_error("[Server] Failed to listen: ", result);
            return false;
        }
        ilog_info("[Server] Listening on ", url.toUtf8().constData());
        return true;
    }

    void printStats() {
        if (m_sampleTimer)
            m_sampleTimer->stop();

        // Logged at once, as it is with the rate ilog allows the tag spent that it matters most
        iString stats("[Server] ");
        if (m_startTime > 0) {
            // Clients that left ended the transmission with the last ACK; otherwise it lasts until now
            bool transmitting = false;
            {
                iMutex::ScopedLock lock(m_clientsLock);
                transmitting = !m_clients.empty();
            }
            const xint64 window = (transmitting ? currentTimeMs() : m_lastAckTime.value()) - m_startTime;
            const xint64 acked = bytesAcked();
            stats += iString::asprintf("Final Throughput: %f MB/s (Total: %lld bytes in %lld ms)\n  Sends failed/timed out: %lld/%lld",
                                       megabytesPerSecond(acked, window), (long long)acked, (long long)window,
                                       (long long)m_failedSends.value(), (long long)m_timedOutSends.value());
            for (size_t i = 0; i < m_probes.size(); ++i) {
                ThreadProbe* probe = m_probes[i];
                const xint64 cpuMs = (probe->cpuTime() - probe->cpuAtStart) / 1000000;
                stats += iString::asprintf("\n  IO thread %s: connections=%d throughput=%f MB/s cpu=%lld ms (%.1f%%)",
                                           probe->objectName().toUtf8().constData(), probe->connections,
                                           megabytesPerSecond(probe->bytesAcked.value(), window), (long long)cpuMs,
                                           (window > 0) ? 100.0 * cpuMs / window : 0.0);
            }
            stats += iString("\n  ");
        }
        stats += dumpMetrics(true);
        ilog_info(stats);
    }

    /// Only once close() returned: until then an acknowledgement still counts on its IO thread's probe
    void disposeProbes() {
        for (size_t i = 0; i < m_probes.size(); ++i) {
            ThreadProbe* probe = m_probes[i];
            iThread* thread = probe->thread();
            if (thread && (thread != iThread::currentThread()) && thread->isRunning())
                invokeMethod(probe, &ThreadProbe::moveTo, iThread::currentThread(), BlockingQueuedConnection);
            else
                probe->moveToThread(iThread::currentThread());  // Adopted from a thread that ended
            delete probe;
        }
        m_probes.clear();
    }

protected:
    void handleMethod(iINCConnection* conn, xuint32 seqNum, const iString&, xuint16, const iByteArray&) override {
        sendMethodReply(conn, seqNum, INC_OK, iByteArray());
    }

    void handleBinaryData(iINCConnection*, xuint32, xuint32, bool,
                          xint64, const iByteArray&) override {
        // Not used
    }

private:
    void onClientConnected(iINCConnection* connection) {
        ilog_info("[Server] Transport connected: ", connection->peerAddress());
    }

    void onClientDisconnected(iINCConnection* connection) {
        ilog_info("[Server] Client disconnected");
        
        // Remove all streams for this connection
        iMutex::ScopedLock lock(m_clientsLock);
        for (std::list<ClientInfo>::iterator it = m_clients.begin(); it != m_clients.end(); ) {
            if (it->conn == connection) {
                it = m_clients.erase(it);
            } else {
                ++it;
            }
        }
    }

    void onStreamOpened(iINCConnection* conn, xuint32 channelId, const iString& name, xuint32 mode) {
        if (mode & iINCChannel::MODE_READ) { // Client wants to read
            IX_ASSERT(conn->peerName() == iString("Client"));
            IX_ASSERT(name == iString("ClientStream"));
            ThreadProbe* probe = probeOf(conn->thread());
            ++probe->connections;
            size_t clientCount = 0;
            {
                iMutex::ScopedLock lock(m_clientsLock);
                m_clients.push_back(ClientInfo(conn, channelId, probe));
                clientCount = m_clients.size();
            }
            ilog_info("[Server] Stream opened: name=", name, ", channel=", channelId, ", IO thread ", probe->objectName());

            ilog_info("[Server] Client connected. Total clients: ", clientCount, "/", m_numClients);

            if (clientCount == (size_t)m_numClients) {
                ilog_info("[Server] All clients connected. Starting transmission...");
                startSending();
            }
        }
    }

    void onStreamClosed(iINCConnection* conn, xuint32 channelId) {
        ilog_info("[Server] Stream closed on channel ", channelId);
        iMutex::ScopedLock lock(m_clientsLock);
        for (std::list<ClientInfo>::iterator it = m_clients.begin(); it != m_clients.end(); ++it) {
            if (it->conn == conn && it->channelId == channelId) {
                m_clients.erase(it);
                break;
            }
        }
    }

    void startSending() {
        ilog_info("[Server] Starting data transmission...");
        // The statistics cover the transmission, not the clients connecting
        if (0 == m_startTime) {
            m_startTime = currentTimeMs();
            m_lastLogTime = m_startTime;
            m_lastAckTime = m_startTime;
            for (size_t i = 0; i < m_probes.size(); ++i)
                m_probes[i]->cpuAtStart = m_probes[i]->cpuTime();
            m_sampleTimer = new iTimer(this);
            connect(m_sampleTimer, &iTimer::timeout, this, &StreamServer::printSample);
            m_sampleTimer->start(m_options.logIntervalMs);
        }
        tryFillWindow();
    }

    /// The probe of the IO thread @a thread, made on first use
    ThreadProbe* probeOf(iThread* thread) {
        for (size_t i = 0; i < m_probes.size(); ++i) {
            if (m_probes[i]->thread() == thread)
                return m_probes[i];
        }
        ThreadProbe* probe = new ThreadProbe();
        probe->setObjectName(thread ? thread->objectName() : iString("?"));
        probe->moveToThread(thread);
        m_probes.push_back(probe);
        return probe;
    }

    xint64 bytesAcked() const {
        xint64 bytes = 0;
        for (size_t i = 0; i < m_probes.size(); ++i)
            bytes += m_probes[i]->bytesAcked.value();
        return bytes;
    }

    /// Throughput of the last interval, what each IO thread did since the transmission started,
    /// and the server's counters, logged at once to spend a single line of the rate ilog allows
    void printSample() {
        const xint64 now = currentTimeMs();
        const xint64 acked = bytesAcked();
        iString sample = iString::asprintf("[Server] Throughput Interval(%ds): %f MB/s | Avg: %f MB/s (Total: %lld bytes)\n  Sample %lld ms",
                                           m_options.logIntervalMs / 1000, megabytesPerSecond(acked - m_bytesAtLastLog, now - m_lastLogTime),
                                           megabytesPerSecond(acked, now - m_startTime), (long long)acked, (long long)(now - m_startTime));
        m_lastLogTime = now;
        m_bytesAtLastLog = acked;
        for (size_t i = 0; i < m_probes.size(); ++i) {
            ThreadProbe* probe = m_probes[i];
            sample += iString::asprintf("\n  IO thread %s: connections=%d acked=%lld cpu=%lld ms", probe->objectName().toUtf8().constData(),
                                        probe->connections, (long long)probe->bytesAcked.value(),
                                        (long long)((probe->cpuTime() - probe->cpuAtStart) / 1000000));
        }
        sample += iString("\n  ") + dumpMetrics(false);
        ilog_info(sample);
    }

    /// What became of a packet sendBroadcastPacket() was given a slot of the window for
    enum SendResult {
        SEND_NOTHING,       ///< Nothing went out
        SEND_UNTRACKED,     ///< It went out, but no completion comes back: copies only, or sends that all ended at once
        SEND_TRACKED        ///< Its operations are in flight, and whichever of them ends last gives the slot back
    };

    /// Takes a slot of the window unless all of them are taken
    bool reserveSlot() {
        int inflight = m_inflightPackets.value();
        while (inflight < m_options.inflightPerClient) {
            if (m_inflightPackets.testAndSet(inflight, inflight + 1, inflight))
                return true;
        }
        return false;
    }

    // Completions refill the window from every IO thread at once, so a packet takes its slot before it
    // goes out, and the slot comes back once: no more than -i packets are ever in flight
    void tryFillWindow() {
        while ((0 == m_closing.value()) && reserveSlot()) {
            const SendResult sent = sendBroadcastPacket();
            if (SEND_TRACKED == sent)
                continue;

            m_inflightPackets--;
            // Without a completion to come back, nothing else refills the window
            if (SEND_UNTRACKED == sent)
                iTimer::singleShot(1, 0, this, &StreamServer::tryFillWindow);
            break;
        }
    }

    SendResult sendBroadcastPacket() {
        if (0 != m_closing.value()) return SEND_NOTHING;
        // Held while the packet goes out, as the server's thread adds and drops clients. An operation
        // that fails at once completes inline and may send the next packet from here: it is recursive.
        iMutex::ScopedLock lock(m_clientsLock);
        if (m_clients.empty()) return SEND_NOTHING;
        xint32 chunkSize = m_options.payloadBytes;

        // Try to acquire from SHM pool (retry a few times without fallback allocation)
        iByteArray data;
        for (int i = 0; i < 5 && data.isNull(); ++i) {
            data = acquireBuffer(chunkSize);
            if (data.isNull()) {
                iThread::msleep(1);
            }
        }
        if (data.isNull()) {
            ilog_warn("[Server] acquireBuffer returned no buffer after retries, skipping send");
            return SEND_NOTHING;
        }
        // T1.1: per-packet harness memset removed to unmask library
        // throughput. The checksum is computed on the block's actual bytes
        // and verified against those same bytes on the client, so buffer
        // content need not be initialized here.

        // Calculate checksum for verification
        xint64 checksum = m_options.enableChecksum ? calculateChecksum(data.constData(), data.size()) : 0;

        // Send to all clients with checksum in pos parameter
        SharedPacket* packet = new SharedPacket(data, checksum);
        // Hold the producer reference across the loop; completion may run during callback registration.
        packet->pending++;
        int successfulSends = 0;
        bool handedOver = false;
        for (std::list<ClientInfo>::iterator it = m_clients.begin(); it != m_clients.end(); ++it) {
            ClientInfo& client = *it;
            iSharedDataPointer<iINCOperation> op = sendBinaryData(client.conn, client.channelId, checksum, data);
            if (op) {
                op->setTimeout(m_options.opTimeoutMs);
                CallbackContext* ctx = new CallbackContext(this, packet, client.probe);
                packet->pending++;
                op->setFinishedCallback(&StreamServer::onPacketSent, ctx);
                successfulSends++;
            } else {
                // Non-SHM copy send is fire-and-forget and intentionally has no operation; it counts
                // as delivered once handed over.
                client.probe->bytesAcked += static_cast<xint64>(chunkSize);
                handedOver = true;
                successfulSends++;
            }
        }
        if (handedOver)
            m_lastAckTime = currentTimeMs();

        if (successfulSends == 0) {
            delete packet;
            return SEND_NOTHING;
        }
        if (--packet->pending == 0) {
            delete packet;
            return SEND_UNTRACKED;
        }
        return SEND_TRACKED;
    }

    // Runs where the operation ends, inline from iINCOperation::setState(): on the connection's IO
    // thread when the client answers, on the thread that sent the packet when it times out. It refills
    // the window right there, under the lock m_clients takes against the server thread: a queue hop
    // back to that thread instead cost ~34% throughput.
    static void onPacketSent(iINCOperation* op, void* userData) {
        CallbackContext* ctx = static_cast<CallbackContext*>(userData);
        if (!ctx) {
            return;
        }
        
        if (op) {
            iINCOperation::State state = op->getState();

            // During shutdown the protocol destructor cancels every operation still pending, by when
            // the connections may be gone. Nothing refills the window any more, so only the callback
            // context is cleaned up.
            if (state == iINCOperation::STATE_CANCELLED) {
                if (ctx->packet) {
                    if (--ctx->packet->pending == 0) {
                        delete ctx->packet;
                    }
                }
                delete ctx;
                return;
            }

            if (state == iINCOperation::STATE_FAILED) {
                const xint32 errorCode = op->errorCode();
                if (errorCode == INC_ERROR_DISCONNECTED && ctx->server && ctx->server->m_closing.value()) {
                    ilog_debug("[Server] Send cancelled during shutdown");
                } else {
                    if (ctx->server)
                        ++ctx->server->m_failedSends;
                    ilog_warn("[Server] Send operation failed, error code: ", errorCode);
                }
            } else if (state == iINCOperation::STATE_TIMEOUT) {
                if (ctx->server)
                    ++ctx->server->m_timedOutSends;
                ilog_warn("[Server] Send operation timeout");
            } else if (state == iINCOperation::STATE_DONE) {
                // The client answers with what it took of the frame, or -1 when it refused it
                xint32 written = -1;
                iINCTagStruct result = op->resultData();
                if (ctx->packet && result.getInt32(written) && (written >= 0)
                    && (static_cast<xsizetype>(written) <= ctx->packet->data.size())) {
                    if (ctx->probe)
                        ctx->probe->bytesAcked += static_cast<xint64>(written);
                } else {
                    if (ctx->server)
                        ++ctx->server->m_failedSends;
                    ilog_warn("[Server] Send refused by the client: ", written);
                }
            }
        }
        
        if (ctx->packet) {
            if (--ctx->packet->pending == 0) {
                if (ctx->server) {
                    ctx->server->onPacketCompleted();
                }
                delete ctx->packet;
            }
        }
        delete ctx;
    }

    void onPacketCompleted() {
        m_lastAckTime = currentTimeMs();
        m_inflightPackets--;
        tryFillWindow();
    }

    int m_numClients;
    PerfOptions m_options;
    xint64 m_startTime;                         ///< When the transmission started
    xint64 m_lastLogTime;
    iAtomicCounter<int> m_closing;
    // Changed by the server's thread alone, and read by the IO threads that send the next packet
    iMutex m_clientsLock;
    std::list<ClientInfo> m_clients;
    xint64 m_bytesAtLastLog;
    iAtomicCounter<int> m_inflightPackets;      ///< Slots of the window taken: packets in flight, and those about to go out
    iAtomicCounter<xint64> m_lastAckTime;       ///< When a packet was last acknowledged, or handed over as copies nobody acknowledges
    iAtomicCounter<xint64> m_failedSends;
    iAtomicCounter<xint64> m_timedOutSends;
    std::vector<ThreadProbe*> m_probes;         ///< One per IO thread serving a client; the server's thread alone
    iTimer* m_sampleTimer;
};

// Client: Receives data from server
class StreamClient : public iINCContext
{
    IX_OBJECT(StreamClient)
public:
    StreamClient(int id, const PerfOptions& options, iObject* parent = IX_NULLPTR)
        : iINCContext(iString("Client"), parent)
        , m_id(id)
        , m_options(options)
        , m_totalBytes(0)
        , m_startTime(0)
        , m_stream(IX_NULLPTR)
        , m_lastLogTime(0)
        , m_bytesAtLastLog(0)
    {
        connect(this, &iINCContext::stateChanged, this, &StreamClient::onStateChanged);
    }

    ~StreamClient() {}

    void printStats() {
        xint64 now = currentTimeMs();
        xint64 diff = now - m_startTime;
        if (diff > 0 && m_startTime > 0) {
            double speed = (double)m_totalBytes / diff * 1000.0 / 1024.0 / 1024.0;
            ilog_info("[Client ", m_id, "] Final Throughput: ", speed, " MB/s (Total: ", m_totalBytes, " bytes in ", diff, " ms)");
        }
    }

private:
    void onStateChanged(iINCContext::State prev, iINCContext::State curr) {
        if (curr == iINCContext::STATE_CONNECTED) {
            ilog_info("[Client ", m_id, "] Connected! Attaching stream...");
            
            m_stream = new iINCStream(iString("ClientStream"), this, this);
            connect(m_stream, &iINCStream::dataReceived, this, &StreamClient::onDataReceived);
            m_stream->attach(iINCChannel::MODE_READ);
            
            m_startTime = currentTimeMs();
        }
    }

    void onDataReceived(xuint32 seqNum, bool broadcast, xint64 pos, iByteArray data) {
        if (data.size() > 1024*1024) {
             ilog_warn("[Client ", m_id, "] Received huge data: ", data.size());
        }

        if (m_options.enableChecksum) {
            // Verify checksum (pos contains the checksum)
            xint64 calculatedChecksum = calculateChecksum(data.constData(), data.size());
            if (calculatedChecksum != pos) {
                ilog_error("[Client ", m_id, "] Checksum mismatch! Expected: ", pos, ", Calculated: ", calculatedChecksum, ", Size: ", data.size());
            }
        }

        m_totalBytes += data.size();

        // ACK the received data to free up SHM slots on server
        if (m_stream) {
            m_stream->ackDataReceived(seqNum, broadcast, data.size());
        }
        
        xint64 now = currentTimeMs();
        if (m_lastLogTime == 0) m_lastLogTime = now; // Init on first data

        if (now - m_lastLogTime > m_options.logIntervalMs) {
            xint64 intervalTime = now - m_lastLogTime;
            m_lastLogTime = now;
            xint64 diff = now - m_startTime;
            
            xint64 intervalBytes = m_totalBytes - m_bytesAtLastLog;
            m_bytesAtLastLog = m_totalBytes;

            if (diff > 0 && intervalTime > 0) {
                double avgSpeed = (double)m_totalBytes / diff * 1000.0 / 1024.0 / 1024.0;
                double intervalSpeed = (double)intervalBytes / intervalTime * 1000.0 / 1024.0 / 1024.0;
                ilog_info("[Client ", m_id, "] Throughput Interval(", m_options.logIntervalMs / 1000, "s): ", intervalSpeed, " MB/s | Avg: ", avgSpeed, " MB/s");
            }
        }
    }

    int m_id;
    PerfOptions m_options;
    xint64 m_totalBytes;
    xint64 m_startTime;
    iINCStream* m_stream;
    xint64 m_lastLogTime;
    xint64 m_bytesAtLastLog;
};

class IncTestController : public iObject
{
    IX_OBJECT(IncTestController)
public:
    IncTestController(StreamServer* server, std::vector<StreamClient*> clients, void (*callback)(), iObject* parent = IX_NULLPTR)
        : iObject(parent)
        , m_server(server)
        , m_clients(clients)
        , m_callback(callback)
        , m_finished(false)
    {
    }

    void finish() {
        if (m_finished) {
            return;
        }
        m_finished = true;

        ilog_info("====================================================");
        ilog_info("Application terminated. Final Statistics:");
        ilog_info("====================================================");

        if (m_server) {
            m_server->beginShutdown();
            m_server->printStats();
        }

        for (size_t i = 0; i < m_clients.size(); ++i) {
            StreamClient* client = m_clients[i];
            if (!client) {
                continue;
            }
            client->printStats();
            client->deleteLater();
        }
        m_clients.clear();

        // Closed now rather than with the application, whose end its IO threads would still run into
        if (m_server) {
            m_server->close();
            m_server->disposeProbes();
            m_server = IX_NULLPTR;
        }

        ilog_info("====================================================");

        if (m_callback) {
            m_callback();
        }
    }

    void onTimeout() {
        finish();
    }

private:
    StreamServer* m_server;
    std::vector<StreamClient*> m_clients;
    void (*m_callback)();
    bool m_finished;
};

static void printIncUsage() {
    ilog_info("Usage: imediaplayertest --inc [options]\n"
              "  -t <sec>        : timeout (seconds), 0 = no timeout\n"
              "  -u <url>        : server url (default: unix:///tmp/imediaplayer_inc.sock)\n"
              "  -r <url>        : router url (client connects via this router)\n"
              "  --router <url>  : start router on <url>, proxy to server -u\n"
              "  -n <num>        : number of clients\n"
              "  -s <mb>         : shared memory size (MB)\n"
              "  -p <kb>         : payload size per packet (KB, default 63)\n"
              "  -i <num>        : inflight packets per client (default 3)\n"
              "  -l <sec>        : log interval (seconds, default 10)\n"
              "  -o <ms>         : send operation timeout (ms, default 50)\n"
              "  --io-threads <n>: server IO threads (pool size, default 1)\n"
              "  --cluster <n>   : server IO threads one listener spreads its connections over (default 1)\n"
              "  --spawn <n>     : connections a server IO thread takes before its listener uses another (default 64)\n"
              "  --no-checksum   : disable checksum verification\n"
              "  --server        : server-only\n"
              "  --client        : client-only\n"
              "  -h, --help      : show help");
}

int test_inc_pref(void (*callback)())
{

    std::list<iShell::iString> argsList = iShell::iCoreApplication::arguments();
    std::vector<iShell::iString> args(argsList.begin(), argsList.end());

    bool enableInc = false;

    // Parse arguments
    int timeoutSec = 5;
    int numClients = 3;
    int shmSizeMB = 32; // Default 32MB
    #ifdef __ANDROID__
    iString url = "unix:///data/local/tmp/imediaplayer_inc.sock";
    #else
    iString url = "unix:///tmp/imediaplayer_inc.sock";
    #endif
    bool isServer = false;
    bool isClient = false;
    bool disableShm = false;
    iString routerListenUrl;  // --router <url>: start router on this address
    iString routerConnectUrl; // -r <url>: client connects via this router
    PerfOptions options;
    int ioThreads = 0;        // 0 keeps the server's default, as for the two below
    int clusterThreads = 0;
    int spawnThreshold = 0;

    for (size_t i = 1; i < args.size(); ++i) {
        iString arg = args[i];
        if (arg == "--inc") {
            enableInc = true;
        } else if (arg == "-t" && i + 1 < args.size()) {
            timeoutSec = atoi(args[++i].toUtf8().constData());
        } else if (arg == "-u" && i + 1 < args.size()) {
            url = args[++i];
        } else if (arg == "-r" && i + 1 < args.size()) {
            routerConnectUrl = args[++i];
        } else if (arg == "--router" && i + 1 < args.size()) {
            routerListenUrl = args[++i];
        } else if (arg == "-n" && i + 1 < args.size()) {
            numClients = atoi(args[++i].toUtf8().constData());
        } else if (arg == "-s" && i + 1 < args.size()) {
            shmSizeMB = atoi(args[++i].toUtf8().constData());
        } else if (arg == "-p" && i + 1 < args.size()) {
            options.payloadBytes = atoi(args[++i].toUtf8().constData()) * 1024;
        } else if (arg == "-i" && i + 1 < args.size()) {
            options.inflightPerClient = atoi(args[++i].toUtf8().constData());
        } else if (arg == "-l" && i + 1 < args.size()) {
            options.logIntervalMs = atoi(args[++i].toUtf8().constData()) * 1000;
        } else if (arg == "-o" && i + 1 < args.size()) {
            options.opTimeoutMs = atoi(args[++i].toUtf8().constData());
        } else if (arg == "--io-threads" && i + 1 < args.size()) {
            ioThreads = atoi(args[++i].toUtf8().constData());
        } else if (arg == "--cluster" && i + 1 < args.size()) {
            clusterThreads = atoi(args[++i].toUtf8().constData());
        } else if (arg == "--spawn" && i + 1 < args.size()) {
            spawnThreshold = atoi(args[++i].toUtf8().constData());
        } else if (arg == "--no-shm") {
            disableShm = true;
        } else if (arg == "--no-checksum") {
            options.enableChecksum = false;
        } else if (arg == "--server") {
            isServer = true;
        } else if (arg == "--client") {
            isClient = true;
        } else if (arg == "-h" || arg == "--help") {
            printIncUsage();
            return -1;
        }
    }

    if (!enableInc) {
        return -1;
    }

    // Default to both if neither specified (backward compatibility)
    if (!isServer && !isClient) {
        isServer = true;
        isClient = true;
    }

    if (numClients <= 0) numClients = 1;
    if (shmSizeMB <= 0) shmSizeMB = 32;
    if (options.payloadBytes <= 0) options.payloadBytes = 63 * 1024;
    if (options.inflightPerClient <= 0) options.inflightPerClient = 1;
    if (options.logIntervalMs <= 0) options.logIntervalMs = 10000;
    if (options.opTimeoutMs <= 0) options.opTimeoutMs = 50;

    ilog_info("====================================================");
    ilog_info("Demo: Stream Shared Memory Test");
    ilog_info("====================================================");
    ilog_info("Configuration:");
    ilog_info("  Mode: ", (isServer && isClient) ? "Combined" : (isServer ? "Server Only" : "Client Only"));
    ilog_info("  URL: ", url.toUtf8().constData());
    if (!routerListenUrl.isEmpty()) ilog_info("  Router Listen: ", routerListenUrl.toUtf8().constData());
    if (!routerConnectUrl.isEmpty()) ilog_info("  Router Connect: ", routerConnectUrl.toUtf8().constData());
    ilog_info("  Timeout: ", timeoutSec, " seconds");
    if (isServer) ilog_info("  Num Clients (Expected): ", numClients);
    ilog_info("  SHM Size: ", shmSizeMB, " MB");
    ilog_info("  Payload: ", options.payloadBytes / 1024, " KB");
    ilog_info("  Inflight/Client: ", options.inflightPerClient);
    ilog_info("  Log Interval: ", options.logIntervalMs / 1000, " seconds");
    ilog_info("  Op Timeout: ", options.opTimeoutMs, " ms");
    ilog_info("  Checksum: ", options.enableChecksum ? "ON" : "OFF");
    ilog_info("====================================================");

    iCoreApplication* app = iCoreApplication::instance();
    StreamServer* server = IX_NULLPTR;
    iINCRouter* router = IX_NULLPTR;
    std::vector<StreamClient*> clients;

    if (isServer) {
        // Create server
        server = new StreamServer(numClients, options, app);
        
        // Configure shared memory
        iINCServerConfig config;
        config.setSharedMemorySize(shmSizeMB * 1024 * 1024);
        // a payload that does not fit one slot cannot be pool-allocated and silently
        // degrades to a copy, so size the slot to the payload instead
        config.setSharedMemoryBlockSize((xuint32)options.payloadBytes + 1024);
        config.setDisableSharedMemory(disableShm);
        if (ioThreads > 0) config.setIOThreadPoolSize(ioThreads);
        if (clusterThreads > 0) config.setClusterThreads(clusterThreads);
        if (spawnThreshold > 0) config.setClusterSpawnThreshold(spawnThreshold);
        ilog_info("  Server IO Threads: ", config.ioThreadPoolSize(), ", cluster ", config.clusterThreads(),
                  ", spawn at ", config.clusterSpawnThreshold());
        server->setConfig(config);

        if (!server->start(url)) {
            ilog_error("Failed to start server!");
            delete server;
            return -1;
        }
    }

    // Start Router if --router specified
    if (!routerListenUrl.isEmpty()) {
        router = new iINCRouter(iString("Router"), app);
        iINCServerConfig routerCfg;
        routerCfg.setEnableIOThread(true);
        router->setConfig(routerCfg);
        router->addRoute(iString(".*"), url);

        if (router->listenOn(routerListenUrl) != 0) {
            ilog_error("Failed to start router on ", routerListenUrl.toUtf8().constData());
            delete router;
            return -1;
        }
        ilog_info("[Router] Listening on ", routerListenUrl.toUtf8().constData(), " -> ", url.toUtf8().constData());
    }

    if (isClient) {
        for (int i = 0; i < numClients; ++i) {
            StreamClient* client = new StreamClient(i + 1, options, app);
            int ret;
            if (!routerConnectUrl.isEmpty()) {
                // When connecting via router, handshake takes longer due to extra hop
                iINCContextConfig ctxCfg;
                ctxCfg.setProtocolTimeoutMs(3000);
                ctxCfg.setMaxReconnectAttempts(10);
                client->setConfig(ctxCfg);
                // Connect via router: serverUrl=url, routerUrl=routerConnectUrl
                ret = client->connectTo(url, routerConnectUrl);
                ilog_info("[Client ", i+1, "] Connecting via router ", routerConnectUrl.toUtf8().constData(), " -> ", url.toUtf8().constData());
            } else {
                iINCContextConfig ctxCfg;
                ctxCfg.setDisableSharedMemory(disableShm);
                ctxCfg.setSharedMemoryBlockSize((xuint32)options.payloadBytes + 1024);
                client->setConfig(ctxCfg);
                ret = client->connectTo(url);
            }
            if (ret < 0) {
                ilog_error("Client ", i+1, " failed to connect");
                delete client;
            } else {
                clients.push_back(client);
            }
        }
    }

    IncTestController* controller = new IncTestController(server, std::move(clients), callback, app);

    if (timeoutSec > 0) {
        iTimer* quitTimer = new iTimer(controller);
        quitTimer->setSingleShot(true);
        quitTimer->start(timeoutSec * 1000);
        iObject::connect(quitTimer, &iTimer::timeout, controller, &IncTestController::onTimeout);
    }

    return 0;
}
