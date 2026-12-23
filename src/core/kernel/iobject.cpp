/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iobject.cpp
/// @brief   serves as the base class for all objects
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include <new>
#include <memory>
#include <mutex>
#include <cstring>
#ifdef IX_HAVE_CXX11
#include <algorithm>
#endif

#include "core/kernel/ievent.h"
#include "core/kernel/iobject.h"
#include "core/thread/ithread.h"
#include "core/utils/isharedptr.h"
#include "core/thread/isemaphore.h"
#include "core/kernel/icoreapplication.h"
#include "core/kernel/ieventdispatcher.h"
#include "thread/iorderedmutexlocker_p.h"
#include "core/utils/ivarlengtharray.h"
#include "core/global/iglobalstatic.h"
#include "kernel/itimerinfo.h"
#include "thread/ithread_p.h"
#include "core/io/ilog.h"

#define ILOG_TAG "ix_core"

namespace iShell {

struct _iConnectionList
{
    _iConnectionList(xuint64 signalHash, _iMemberFunction member)
        : hash(signalHash), last(IX_NULLPTR), signal(member), first(IX_NULLPTR) {}

    xuint64 hash;
    _iConnection* last;
    _iMemberFunction signal;
    iAtomicPointer<_iConnection> first;

    IX_DISABLE_COPY(_iConnectionList)
};

struct _iSignalBucketTable
{
    // Slots live in the same allocation, right behind the header.
    static _iSignalBucketTable* create(int bucketCount, _iSignalBucketTable* previousTable) {
        void* mem = ::operator new(sizeof(_iSignalBucketTable) + bucketCount * sizeof(_iConnectionList*));
        return new (mem) _iSignalBucketTable(bucketCount, previousTable);
    }

    static void destroyChain(_iSignalBucketTable* table) {
        while (IX_NULLPTR != table) {
            _iSignalBucketTable* previousTable = table->previous;
            ::operator delete(table);
            table = previousTable;
        }
    }

    _iConnectionList** buckets() { return reinterpret_cast<_iConnectionList**>(this + 1); }
    _iConnectionList* const* buckets() const { return reinterpret_cast<_iConnectionList* const*>(this + 1); }

    int size;
    _iSignalBucketTable* previous;

private:
    _iSignalBucketTable(int bucketCount, _iSignalBucketTable* previousTable)
        : size(bucketCount), previous(previousTable) {
        _iConnectionList** slots = buckets();
        for (int bucket = 0; bucket < bucketCount; ++bucket)
            slots[bucket] = IX_NULLPTR;
    }

    IX_DISABLE_COPY(_iSignalBucketTable)
};

struct iObject::_iObjectConnectionList
{
    _iObjectConnectionList();
    ~_iObjectConnectionList();

    xuint32 signalCount;
    iAtomicCounter<xint32> ref;
    iAtomicPointer<_iConnection> orphaned;
    iAtomicCounter<xuint64> currentConnectionId;
    iAtomicPointer<_iSignalBucketTable> signalBuckets;

    IX_DISABLE_COPY(_iObjectConnectionList)
};

class iMetaCallEvent : public iEvent
{
public:
    iMetaCallEvent(iSemaphore* semph = IX_NULLPTR, iThreadData* blockingCaller = IX_NULLPTR, bool* delivered = IX_NULLPTR);
    virtual ~iMetaCallEvent();

    void* arg(_iConnection* conn, void* arg, _iConnection::ArgumentWrapper wrapper, _iConnection::ArgumentDeleter deleter, bool userWrapper = true);

    bool* deliveredFlag;
    iSemaphore* semaphore;
    iThreadData* callerThread;
    _iConnection* connection;
    _iConnection::ArgumentWrapper argWrapper;
    _iConnection::ArgumentDeleter argDeleter;
    iVarLengthArray<char, 96> arguments; // inline arg buffer;
    union {
        char   buf[sizeof(_iConnectionHelper<IX_TYPEOF(&iObject::objectName), IX_TYPEOF(&iObject::objectName)>)];
        xint64 _align1;
        void*  _align2;
    } connStorage;
};

iMetaCallEvent::iMetaCallEvent(iSemaphore* semph, iThreadData* blockingCaller, bool* delivered)
    : iEvent(MetaCall)
    , deliveredFlag(delivered)
    , semaphore(semph)
    , callerThread(blockingCaller)
    , connection(IX_NULLPTR)
    , argWrapper(IX_NULLPTR)
    , argDeleter(IX_NULLPTR)
{}

iMetaCallEvent::~iMetaCallEvent()
{
    if (argDeleter)
        argDeleter(arguments.data(), false);

    if (connection)
        connection->deref();

    if (semaphore)
        semaphore->release();
}

const iThreadData* iThreadData::blockingCaller(const iEvent* event)
{
    return event->type() == iEvent::MetaCall ? static_cast<const iMetaCallEvent*>(event)->callerThread : IX_NULLPTR;
}

void* iMetaCallEvent::arg(_iConnection* conn, void* arg, _iConnection::ArgumentWrapper wrapper, _iConnection::ArgumentDeleter deleter, bool userWrapper)
{
    IX_ASSERT(!connection);
    connection = conn;

    if (!userWrapper) return arg;
    if (argWrapper) return arguments.data();

    IX_ASSERT(wrapper);
    int size = 0;
    argWrapper = wrapper;
    argWrapper(IX_NULLPTR, IX_NULLPTR, &size);
    if (size > 0) {
        arguments.resize(size);
        argWrapper(arg, arguments.data(), IX_NULLPTR);
        argDeleter = deleter; // Only a fully constructed tuple needs destruction.
    }

    return arguments.data();
}

static xuint64 hashSignal(_iMemberFunction signal)
{
    xuint64 _words[2] = { 0, 0 };
    IX_COMPILER_VERIFY(sizeof(signal) <= sizeof(_words));
    std::memcpy(_words, &signal, sizeof(signal));

    xuint64 hash = _words[0];
    if (_words[1]) hash ^= _words[1] + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);

    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    hash ^= hash >> 33;
    hash *= 0xc4ceb9fe1a85ec53ULL;
    return hash ^ (hash >> 33);
}

iMetaObject::iMetaObject(const char* className, const iMetaObject* super)
    : m_propertyCandidate(false)
    , m_propertyInited(false)
    , m_className(className)
    , m_superdata(super)
{}

bool iMetaObject::inherits(const iMetaObject *metaObject) const
{
    const iMetaObject *m = this;
    do {
        if (metaObject == m) return true;
    } while ((m = m->m_superdata));
    return false;
}

iObject* iMetaObject::cast(iObject *obj) const
{
    return (obj && obj->metaObject()->inherits(this)) ? obj : IX_NULLPTR;
}

const iObject* iMetaObject::cast(const iObject *obj) const
{
    return (obj && obj->metaObject()->inherits(this)) ? obj : IX_NULLPTR;
}

void iMetaObject::setProperty(const PropertyMap& ppt)
{
    if (m_propertyCandidate && m_propertyInited)
        return;

    m_propertyInited = m_propertyCandidate;
    m_propertyCandidate = true;
    m_property = ppt;
}

const _iProperty* iMetaObject::property(const iLatin1StringView& name) const
{
    if (!isPropertyReady())
        return IX_NULLPTR;

    PropertyMap::const_iterator it = m_property.find(name);
    if (it == m_property.end() || it->second.isNull())
        return IX_NULLPTR;

    return it->second.data();
}

iObject::iObject(iObject *parent)
    : m_isDeletingChildren(false)
    , m_deleteLaterCalled(0)
    , m_quitCalled(0)
    , m_blockSig(0)
    , m_postState(0)
    , m_inFlight(0)
    , m_postedEvents(0)
    , m_threadData(iThreadData::current())
    , m_parent(IX_NULLPTR)
    , m_currentChildBeingDeleted(IX_NULLPTR)
    , m_connectionLists(IX_NULLPTR)
    , m_senders(IX_NULLPTR)
    , m_currentSender(IX_NULLPTR)
    , m_signalSlotLock(iMutex::Recursive)
{
    m_threadData->ref();
    setParent(parent);
}

iObject::iObject(const iString& name, iObject* parent)
    : m_isDeletingChildren(false)
    , m_deleteLaterCalled(0)
    , m_quitCalled(0)
    , m_blockSig(0)
    , m_postState(0)
    , m_inFlight(0)
    , m_postedEvents(0)
    , m_objName(name)
    , m_threadData(iThreadData::current())
    , m_parent(IX_NULLPTR)
    , m_currentChildBeingDeleted(IX_NULLPTR)
    , m_connectionLists(IX_NULLPTR)
    , m_senders(IX_NULLPTR)
    , m_currentSender(IX_NULLPTR)
    , m_signalSlotLock(iMutex::Recursive)
{
    m_threadData->ref();
    setParent(parent);
}

iObject::~iObject()
{
    // Close both connect() and postEvent() before waiting for publishers.
    iMutex::ScopedLock lock(m_signalSlotLock);
    m_postState += iThreadData::Closing;
    // Disconnect may still unlink m_senders after we unlock, but
    // connectImpl() cannot add a connection once Closing is set.
    bool hadConnections = m_connectionLists.load() || m_senders;
    lock.unlock();

    iThreadData::AffinityGuard::waitIfMoving(this);
    while (m_postState.value() & iThreadData::AccessMask)
        iThread::yieldCurrentThread();

    m_blockSig = 0; // unblock signals so we always emit destroyed()

    // Closing + AccessMask == 0 guarantees all prior publications have landed
    // and further publications (including from destroyed()) are rejected.
    // Cancel the existing batch once, before any reentrant callbacks.
    if (m_postedEvents > 0) {
        iEvent* pendings = m_threadData.load()->takePostedEvents(this);

        // An event destructor can itself adopt another object.
        while (IX_NULLPTR != pendings) {
            iEvent* et = pendings;
            pendings = et->m_next;
            et->m_posted = false;
            --m_postedEvents;
            delete et;
        }
    }

    isharedpointer::ExternalRefCountData *refcount = m_refCount.load();
    if (refcount) {
        if (refcount->strongCount() > 0) {
            ilog_warn("iObject: shared iObject was deleted directly. The program is malformed and may crash.");
            // but continue deleting, it's too late to stop anyway
        }

        // indicate to all iWeakPtr that this iObject has now been deleted
        refcount->_strongRef.initializeUnsharable();
        refcount->weakDeref();
    }

    // Closing is already published under m_signalSlotLock, so no new outgoing
    // connection can attach; skip emitImpl() (and its TLS lookup) when empty.
    if (m_connectionLists.load())
        IEMIT destroyed(this);

    if (IX_NULLPTR != m_currentSender) {
        m_currentSender->receiverDeleted();
        m_currentSender = IX_NULLPTR;
    }

    if (hadConnections) {
        iMutex *signalSlotMutex = &m_signalSlotLock;
        iScopedLock<iMutex> locker(*signalSlotMutex);
        _iObjectConnectionList* connectionListsToRelease = IX_NULLPTR;
        _iConnection* orphanedToDelete = IX_NULLPTR;

        // disconnect all receivers
        _iObjectConnectionList* connectionLists = m_connectionLists.load();
        if (IX_NULLPTR != connectionLists) {
            // Stop any in-flight signal traversal (the sentinel makes activate break
            // promptly), then orphan every outgoing connection.
            connectionLists->currentConnectionId = 0;
            _iSignalBucketTable* signalBuckets = connectionLists->signalBuckets.load();
            _iConnectionList* const* slots = (IX_NULLPTR != signalBuckets) ? signalBuckets->buckets() : IX_NULLPTR;
            const int slotCount = (IX_NULLPTR != signalBuckets) ? signalBuckets->size : 0;
            for (int bucket = 0; bucket < slotCount; ++bucket) {
                _iConnectionList* connectionList = slots[bucket];
                if (IX_NULLPTR == connectionList)
                    continue;

                while (_iConnection *c = connectionList->first.load()) {
                    c->ref();
                    iObject* rcv = const_cast<iObject*>(c->_receiver.load());
                    if (IX_NULLPTR == rcv) {
                        connectionList->first = c->_nextConnectionList.load();
                        c->deref();
                        continue;
                    }

                    ++rcv->m_inFlight;
                    iMutex *m = &rcv->m_signalSlotLock;
                    bool needToUnlock = iOrderedMutexLocker::relock(signalSlotMutex, m);
                    if (c->_receiver.load() == rcv)
                        removeConnectionFromLists(connectionLists, connectionList, c);
                    if (needToUnlock)
                        m->unlock();
                    --rcv->m_inFlight;
                    c->deref();
                }
            }

            m_connectionLists = IX_NULLPTR;
            connectionListsToRelease = connectionLists;
        }

        /* Disconnect all senders:
         * This loop basically just does
         *     for (node = d->senders; node; node = node->next) { ... }
         *
         * We need to temporarily unlock the receiver mutex to destroy the functors or to lock the
         * sender's mutex. And when the mutex is released, node->next might be destroyed by another
         * thread. That's why we set node->prev to &node, that way, if node is destroyed, node will
         * be updated.
         */
        _iConnection *node = m_senders;
        while (node) {
            iObject *sender = const_cast<iObject*>(node->_sender);
            iMutex *m = &sender->m_signalSlotLock;
            node->_prev = &node;
            // Pin while holding our lock: the sender needs that lock to unlink node, so its destructor waits for us.
            ++sender->m_inFlight;
            bool needToUnlock = iOrderedMutexLocker::relock(signalSlotMutex, m);
            //the node has maybe been removed while the mutex was unlocked in relock?
            if ((IX_NULLPTR == node) || node->_sender != sender) {
                // We hold the wrong mutex
                IX_ASSERT(needToUnlock);
                m->unlock();
                --sender->m_inFlight;
                continue;
            }

            // Splice node out of the sender's per-signal list and move it onto the
            // sender's orphaned list (which inherits node's sender-side reference);
            // the sender reclaims it later when no activation is walking its list.
            _iObjectConnectionList* senderCd = sender->m_connectionLists.load();
            if (IX_NULLPTR != senderCd) {
                _iConnectionList* sl = findConnectionList(senderCd, node->_signal);
                if (IX_NULLPTR != sl) {
                    _iConnection* nn = node->_nextConnectionList.load();
                    if (sl->first.load() == node)
                        sl->first = nn;
                    if (sl->last == node)
                        sl->last = node->_prevConnectionList;
                    if (IX_NULLPTR != nn)
                        nn->_prevConnectionList = node->_prevConnectionList;
                    if (IX_NULLPTR != node->_prevConnectionList)
                        node->_prevConnectionList->_nextConnectionList = nn;
                    node->_prevConnectionList = IX_NULLPTR;
                }
            }

            // _next and _nextInOrphanList share storage; preserve receiver traversal first.
            _iConnection* nextNode = node->_next;
            node->_prev = IX_NULLPTR;
            node->_next = IX_NULLPTR;
            // Publish the disconnect only after splicing.
            node->_receiver = IX_NULLPTR;
            if (IX_NULLPTR != senderCd)
                addOrphaned(senderCd, node);
            if ((IX_NULLPTR != senderCd) && (1 == senderCd->ref)) {
                _iConnection* orphaned = takeOrphaned(senderCd);
                if (orphaned) {
                    _iConnection* tail = orphaned;
                    while (tail->_nextInOrphanList)
                        tail = tail->_nextInOrphanList;
                    tail->_nextInOrphanList = orphanedToDelete;
                    orphanedToDelete = orphaned;
                }
            }

            _iConnection* oldNode = node;
            node = nextNode;
            if (needToUnlock)
                m->unlock();

            --sender->m_inFlight;
            oldNode->deref();
        }

        locker.unlock();
        while (m_inFlight.value() > 0) { iThread::yieldCurrentThread(); }
        if (connectionListsToRelease) { releaseConnectionData(connectionListsToRelease); }
        deleteOrphaned(orphanedToDelete);
    }

    // delete children objects only after all connections are severed, so their
    // signals cannot reach this partially destroyed object
    // don't use iDeleteAll as the destructor of the child might
    // delete siblings
    m_isDeletingChildren = true;
    for (iObjectList::iterator it = m_children.begin(); it != m_children.end(); ++it) {
        m_currentChildBeingDeleted = *it;
        *it = IX_NULLPTR;
        delete m_currentChildBeingDeleted;
    }

    m_children.clear();
    m_currentChildBeingDeleted = IX_NULLPTR;
    m_isDeletingChildren = false;

    // remove it from parent object
    if (m_parent)
        setParent(IX_NULLPTR);

    do {
        if (m_runningTimers.empty())
            break;

        // Without a dispatcher (stopped, detached or never started) nothing is
        // scheduled, so whichever thread destroys the object returns the ids.
        iThreadData* data = m_threadData.load();
        iEventDispatcher* dispatcher = data->dispatcher.load();
        if (dispatcher && data != iThreadData::current(false)) {
            ilog_warn("Timers cannot be stopped from another thread");
            break;
        }

        if (dispatcher)
            dispatcher->unregisterTimers(this);
        for (const RunningTimer& timer : m_runningTimers)
            iTimerInfoList::releaseTimerId(timer.id);
    } while (false);

    while (m_inFlight.value() > 0 || (m_postState.value() & iThreadData::AccessMask))
        iThread::yieldCurrentThread();
    m_threadData->deref();
}

void iObject::deleteLater()
{
    // Avoid allocating a duplicate. postEvent() still arbitrates racing
    // callers and DeferredDelete events posted directly via m_deleteLaterCalled.
    if (m_deleteLaterCalled.value())
        return;

    iCoreApplication::postEvent(this, new iDeferredDeleteEvent());
}

bool iObject::blockSignals(bool block)
{
    bool previous = (0 != m_blockSig.value());
    m_blockSig = block ? 1 : 0;
    return previous;
}

iThread* iObject::thread() const
{
    iThreadData* current = iThreadData::current(false);
    if (current && m_threadData.load() == current) {
        iThreadData::AffinityGuard::waitIfMoving(this);
        return current->thread.load();
    }
    // Protect the gap between loading m_threadData and dereferencing it.
    // A concurrent adoption can drop the last reference to the old data.
    iThreadData::AffinityGuard guard(this, iThreadData::AffinityGuard::AllowClosing);
    return guard.data ? guard.data->thread.load() : IX_NULLPTR;
}

bool iObject::moveToThread(iThread* targetThread)
{
    struct ThreadDataRef {
        explicit ThreadDataRef(iThreadData* data) : data(data) { if (data) data->ref(); }
        ~ThreadDataRef() { if (data) data->deref(); }
        iThreadData* const data;
        IX_DISABLE_COPY(ThreadDataRef)
    };

    // Retain the source before the short-lived affinity reservation ends.
    // It can outlive both this object and its original iThread.
    ThreadDataRef source(iThreadData::AffinityGuard(this).data);
    iThreadData* from = source.data;
    if (!from)
        return false;
    if (targetThread == from->thread.load())
        return true;
    if (this == from->thread.load()) {
        ilog_warn("Cannot move a thread to another");
        return false;
    }

    iThreadData* caller = iThreadData::current();
    const bool adopting = (from != caller);
    if (adopting) {
        if (!targetThread || iThread::get2(targetThread) != caller) {
            ilog_warn("Current thread (", caller->thread.load(), ")"
                      " is not the object's thread (", from->thread.load(), ").\n"
                      "Cannot move to target thread (", targetThread, ")\n");
            return false;
        }
        if (!from->beginAdoption(this))
            return false;
    } else {
        if (m_parent) {
            ilog_warn("Cannot move objects with a parent");
            return false;
        }
        // Only the owner sets these bits, so nothing can slip in between.
        if (m_postState.value() & (iThreadData::Closing | iThreadData::PreparingMove))
            return false;
        m_postState += iThreadData::PreparingMove;
    }

    // ThreadChange handlers are user code: undo the reservation on every way out.
    struct Reservation {
        iObject* root;
        iThreadData* adopted;
        ~Reservation() {
            if (root) root->m_postState -= iThreadData::PreparingMove;
            if (adopted) adopted->endAdoption();
        }
    } reservation = { this, adopting ? from : IX_NULLPTR };

    ThreadDataRef target(targetThread ? iThread::get2(targetThread) : new iThreadData(0));
    if (targetThread && target.data->thread.load() != targetThread)
        return false;
    if (!setThreadData_helper(from, target.data))
        return false;
    reservation.root = IX_NULLPTR; // The commit has cleared it.
    return true;
}

void iObject::moveToThread_helper()
{
    iEvent e(iEvent::ThreadChange);
    this->event(&e);
    for (iObject* child : m_children) {
        if (child) child->moveToThread_helper();
    }
}

// Validate the tree, notify it, then hand it off in one step: detach timers,
// freeze and rebind every node, collect its events, publish them as one batch
// and open the gates again.
bool iObject::setThreadData_helper(iThreadData* from, iThreadData* to)
{
    const bool adopting = (from != iThreadData::current(false));
    iThread* const targetThread = to->thread.load();

    // Breadth-first: timer restores stay parent-first and the gates open children-first.
    iVarLengthArray<iObject*, 8> tree;
    tree.append(this);
    for (int i = 0; i < tree.size(); ++i) {
        iObject* node = tree[i];
        if (node->m_threadData.load() != from || (node->m_postState.value() & iThreadData::Closing))
            return false;
        for (iObject* child : node->m_children) {
            if (child) tree.append(child);
        }
    }

    // Handlers may start or stop timers, but must not alter the tree's parent/child links.
    moveToThread_helper();
    if (targetThread && to->thread.load() != targetThread)
        return false;

    // Build the restore chain before detaching timers; prepending in reverse keeps breadth-first order.
    struct RestoreList {
        iEvent* head;
        ~RestoreList() {
            while (head) {
                iEvent* next = head->m_next;
                delete head;
                head = next;
            }
        }
    } restores = { IX_NULLPTR };
    if (targetThread) {
        for (int i = tree.size() - 1; i >= 0; --i) {
            iObject* node = tree[i];
            if (node->m_runningTimers.empty())
                continue;
            iEvent* restore = new iEvent(iEvent::None);
            restore->m_internal = true;
            restore->m_receiver = node;
            restore->m_next = restores.head;
            restores.head = restore;
        }
    }

    // Drop the schedules on the old owner before freezing the tree. The
    // objects keep their IDs and parameters until the target restores them.
    iEventDispatcher* srcDispatcher = adopting ? IX_NULLPTR : from->dispatcher.load();
    for (iObject* node : tree) {
        if (node->m_runningTimers.empty())
            continue;
        for (RunningTimer& timer : node->m_runningTimers)
            timer.registered = false;
        if (srcDispatcher)
            srcDispatcher->unregisterTimers(node);
    }

    // The running owner already has exclusive access to the source queue.
    std::unique_lock<iMutex> queueLock(from->ownership, std::defer_lock);
    if (adopting)
        queueLock.lock();

    struct UnfreezeGuard {
        const iVarLengthArray<iObject*, 8>& tree;
        int count;
        void release() {
            // Children first. Never dereference a node after opening its gate.
            while (count > 0)
                tree[--count]->m_postState -= iThreadData::Moving;
        }
        ~UnfreezeGuard() { release(); }
    } unfreeze = {tree, 0};

    bool hasPending = false;
    for (iObject* node : tree) {
        node->m_postState += iThreadData::Moving;
        ++unfreeze.count;
        while (node->m_postState.value() & iThreadData::AccessMask)
            iThread::yieldCurrentThread();
        hasPending |= node->m_postedEvents.value() > 0;
        if (node->m_currentSender) {
            node->m_currentSender->receiverDeleted();
            node->m_currentSender = IX_NULLPTR;
        }
        to->ref();
        node->m_threadData = to;
        from->deref(); // moveToThread retains the source throughout the handoff.
    }

    // What the source queue still holds for receivers that no longer live there is this
    // tree's. An incoming batch never matches: its receivers are rebound before it lands.
    iEvent* batch = IX_NULLPTR;
    if (hasPending) {
        batch = from->postEventList.take([](const iObject* receiver, const void* source) {
            return receiver->m_threadData.load() != source;
        }, from);
    }

    // Retire calls that would block their own caller and superseded restores.
    // Keep the order of all other events; deletion depths are thread-local.
    iEvent* retired = IX_NULLPTR;
    iEvent** link = &batch;
    while (iEvent* event = *link) {
        if (iThreadData::blockingCaller(event) == to
            || (event->m_internal && event->type() == iEvent::None)) {
            *link = event->m_next;
            event->m_next = retired;
            retired = event;
            event->m_posted = false;
            --event->m_receiver->m_postedEvents;
            continue;
        }
        if (event->type() == iEvent::DeferredDelete)
            static_cast<iDeferredDeleteEvent*>(event)->reset();
        link = &event->m_next;
    }

    // Only count new restores at commit, after extracting the old queue.
    for (iEvent* restore = restores.head; restore; restore = restore->m_next) {
        restore->m_posted = true;
        ++restore->m_receiver->m_postedEvents;
    }
    *link = restores.head;
    restores.head = IX_NULLPTR;
    m_postState -= iThreadData::PreparingMove;

    // Publish before unfreeze, and unfreeze before releasing the adoption lock.
    const bool wake = to->postEventList.pushChain(batch);
    unfreeze.release();
    if (queueLock.owns_lock())
        queueLock.unlock();

    // The target may already have destroyed the receiver. Only local data and
    // the retained target are safe here. Argument destructors can call user code.
    if (wake)
        to->wakeUpDispatcher();
    bool cancelledCall = false;
    while (retired) {
        iEvent* event = retired;
        retired = event->m_next;
        cancelledCall |= event->type() == iEvent::MetaCall;
        delete event;
    }
    if (cancelledCall)
        ilog_warn("BlockingQueuedConnection cancelled: its receiver moved to the calling thread");
    return true;
}

void iObject::reregisterTimers()
{
    iEventDispatcher* dispatcher = m_threadData->dispatcher.load();
    if (!dispatcher)
        return;

    // A stop or restart queued before this event takes precedence, even on ID reuse.
    for (RunningTimer& timer : m_runningTimers) {
        if (timer.registered)
            continue;
        dispatcher->registerTimer(timer.id, timer.interval, static_cast<TimerType>(timer.type), this, timer.userdata);
        timer.registered = true;
    }
}

int iObject::startTimer(int msec, xintptr userdata, TimerType timerType)
{
    return startPreciseTimer(msec * 1000LL * 1000LL, userdata, timerType);
}

int iObject::startPreciseTimer(xint64 nsec, xintptr userdata, TimerType timerType)
{
    if (nsec < 0) {
        ilog_warn("Timers cannot have negative intervals");
        return 0;
    }

    iThreadData* data = m_threadData.load();
    if (data != iThreadData::current(false)) {
        ilog_warn("Timers cannot be started from another thread");
        return 0;
    }

    iThreadData::AffinityGuard::waitIfMoving(this);
    iEventDispatcher* dispatcher = data->dispatcher.load();
    if (!dispatcher) {
        ilog_warn("Timers can only be used with threads started with iThread");
        return 0;
    }

    const int id = iTimerInfoList::allocateTimerId();
    if (id <= 0) {
        ilog_warn("failed to allocate timer id");
        return 0;
    }

    // Record first: a record without a schedule is harmless, the reverse is not.
    const RunningTimer timer = { id, static_cast<xuint8>(timerType), true, nsec, userdata };
    m_runningTimers.push_back(timer);
    dispatcher->registerTimer(id, nsec, timerType, this, userdata);
    return id;
}

void iObject::killTimer(int id)
{
    if (id <= 0) {
        ilog_warn("invalid timer id");
        return;
    }

    iThreadData* data = m_threadData.load();
    if (data != iThreadData::current(false)) {
        ilog_warn("Timers cannot be stopped from another thread");
        return;
    }
    iThreadData::AffinityGuard::waitIfMoving(this);

    for (RunningTimer& timer : m_runningTimers) {
        if (timer.id != id)
            continue;

        iEventDispatcher* dispatcher = data->dispatcher.load();
        if (timer.registered && dispatcher)
            dispatcher->unregisterTimer(id);
        timer = m_runningTimers.back();
        m_runningTimers.pop_back();
        // The schedule may be gone (e.g. after restart), but the ID is ours.
        iTimerInfoList::releaseTimerId(id);
        return;
    }

    ilog_warn("Error: timer id ", id,
              " is not valid for object ", this,
              " (", objectName(), "), timer has not been killed");
}

void iObject::setParent(iObject *o)
{
    if (o == m_parent)
        return;

    // object hierarchies are constrained to a single thread, but ignore the thread object itself
    if (o && (m_threadData != o->m_threadData) && (this != m_threadData->thread)) {
        ilog_warn("Cannot set parent, new parent is in a different thread");
        return;
    }

    if (m_parent) {
        if ((m_postState.value() & iThreadData::Closing)
            && m_parent->m_isDeletingChildren
            && (m_parent->m_currentChildBeingDeleted == this)) {
            // don't do anything since deleteChildren() already
            // cleared our entry in parent->children.
        } else {
            iObjectList::iterator it = std::find(m_parent->m_children.begin(), m_parent->m_children.end(), this);
            if (it == m_parent->m_children.end()) {
                // already unlinked: a ChildRemoved handler is reparenting us from the outer call
            } else if (m_parent->m_isDeletingChildren) {
                *it = IX_NULLPTR;
            } else {
                iObject* oldParent = m_parent;
                oldParent->m_children.erase(it);
                iChildEvent e(iEvent::ChildRemoved, this);
                oldParent->event(&e);
                // The handler reparented us itself, and that nested call already finished the move.
                if (m_parent != oldParent)
                    return;
            }
        }
    }

    m_parent = o;

    if (m_parent) {
        m_parent->m_children.push_back(this);
        iChildEvent e(iEvent::ChildAdded, this);
        m_parent->event(&e);
    }
}

void iObject::setObjectName(const iString &name)
{
    if (name == m_objName)
        return;

    m_objName = name;
    IEMIT objectNameChanged(m_objName);
}

void iObject::objectNameChanged(iString name) ISIGNAL(objectNameChanged, name)
void iObject::destroyed(iObject* obj) ISIGNAL(destroyed, obj)

_iConnection* iObject::takeOrphaned(_iObjectConnectionList* connectionLists)
{
    if (IX_NULLPTR == connectionLists->orphaned.load())
        return IX_NULLPTR;
    return connectionLists->orphaned.exchange(IX_NULLPTR);
}

void iObject::deleteOrphaned(_iConnection* c)
{
    while (c) {
        _iConnection* next = c->_nextInOrphanList;
        c->_nextInOrphanList = IX_NULLPTR;
        c->deref();
        c = next;
    }
}

void iObject::drainOrphaned(_iObjectConnectionList* connectionLists)
{
    deleteOrphaned(takeOrphaned(connectionLists));
}

void iObject::addOrphaned(_iObjectConnectionList* connectionLists, _iConnection* c)
{
    _iConnection* head = IX_NULLPTR;
    do {
        head = connectionLists->orphaned.load();
        c->_nextInOrphanList = head;
    } while (!connectionLists->orphaned.testAndSet(head, c));
}

iObject::_iObjectConnectionList::_iObjectConnectionList()
    : signalCount(0), ref(1), orphaned(IX_NULLPTR), currentConnectionId(0), signalBuckets(IX_NULLPTR)
{}

iObject::_iObjectConnectionList::~_iObjectConnectionList()
{
    _iSignalBucketTable* table = signalBuckets.load();
    if (IX_NULLPTR == table)
        return;

    _iConnectionList* const* slots = table->buckets();
    for (int bucket = 0; bucket < table->size; ++bucket)
        delete slots[bucket];

    _iSignalBucketTable::destroyChain(table);
}

static void insertConnectionList(_iSignalBucketTable* table, _iConnectionList* list)
{
    _iConnectionList** slots = table->buckets();
    const xuint32 mask = static_cast<xuint32>(table->size) - 1;
    xuint32 bucket = static_cast<xuint32>(list->hash) & mask;
    while (IX_NULLPTR != slots[bucket])
        bucket = (bucket + 1) & mask;
    slots[bucket] = list;
}

static _iConnectionList* probeConnectionList(_iSignalBucketTable* table, xuint64 hash, _iMemberFunction signal)
{
    if (IX_NULLPTR == table)
        return IX_NULLPTR;

    _iConnectionList* const* slots = table->buckets();
    const xuint32 mask = static_cast<xuint32>(table->size) - 1;
    xuint32 bucket = static_cast<xuint32>(hash) & mask;
    for (int probe = 0; probe < table->size; ++probe) {
        _iConnectionList* list = slots[bucket];
        if (IX_NULLPTR == list)
            return IX_NULLPTR;
        if ((list->hash == hash) && (list->signal == signal))
            return list;
        bucket = (bucket + 1) & mask;
    }
    return IX_NULLPTR;
}

_iConnectionList* iObject::findConnectionList(_iObjectConnectionList* connectionLists, _iMemberFunction signal)
{
    if (IX_NULLPTR == connectionLists)
        return IX_NULLPTR;

    // A published table never changes, so acquiring it is the only synchronisation needed.
    return probeConnectionList(connectionLists->signalBuckets.load(), hashSignal(signal), signal);
}

_iConnectionList* iObject::ensureConnectionList(_iObjectConnectionList* connectionLists, _iMemberFunction signal)
{
    const xuint64 hash = hashSignal(signal);
    _iSignalBucketTable* previous = connectionLists->signalBuckets.load();
    _iConnectionList* existing = probeConnectionList(previous, hash, signal);
    if (IX_NULLPTR != existing)
        return existing;

    _iConnectionList* candidate = new _iConnectionList(hash, signal);
    const xuint32 count = ++connectionLists->signalCount;

    // Kept at most half full so a probe always reaches an empty slot.
    int size = (IX_NULLPTR != previous) ? previous->size : 8;
    while (static_cast<xuint32>(size / 2) < count)
        size *= 2;

    _iSignalBucketTable* table = _iSignalBucketTable::create(size, previous);
    if (IX_NULLPTR != previous) {
        _iConnectionList* const* slots = previous->buckets();
        for (int bucket = 0; bucket < previous->size; ++bucket) {
            if (IX_NULLPTR != slots[bucket])
                insertConnectionList(table, slots[bucket]);
        }
    }
    insertConnectionList(table, candidate);
    connectionLists->signalBuckets = table;

    // emit takes its reference before it loads the table, so ref == 1 after publishing proves
    // that no emit can still be probing the tables this one replaced.
    if (1 == connectionLists->ref) {
        _iSignalBucketTable* retired = table->previous;
        table->previous = IX_NULLPTR;
        _iSignalBucketTable::destroyChain(retired);
    }

    return candidate;
}

void iObject::removeConnectionFromLists(_iObjectConnectionList* connectionLists, _iConnectionList* connectionList, _iConnection* c)
{
    if (IX_NULLPTR == c->_receiver.load())
        return;

    // Unlink from the receiver's senders list (caller holds the receiver lock).
    if (IX_NULLPTR != c->_prev) {
        *c->_prev = c->_next;
        if (IX_NULLPTR != c->_next)
            c->_next->_prev = c->_prev;
        c->_prev = IX_NULLPTR;
        c->_next = IX_NULLPTR;
    }

    // Splice out of the sender's per-signal list, but keep c->_nextConnectionList
    // intact so a concurrent emit that is mid-traversal can still advance past c.
    if (IX_NULLPTR != connectionList) {
        _iConnection* n = c->_nextConnectionList.load();
        if (connectionList->first.load() == c)
            connectionList->first = n;
        if (connectionList->last == c)
            connectionList->last = c->_prevConnectionList;
        if (IX_NULLPTR != n)
            n->_prevConnectionList = c->_prevConnectionList;
        if (IX_NULLPTR != c->_prevConnectionList)
            c->_prevConnectionList->_nextConnectionList = n;
        c->_prevConnectionList = IX_NULLPTR;
    }

    // Publish the disconnect only after the node has been spliced out, so a null
    // receiver reliably implies "already removed from the per-signal list".
    c->_receiver = IX_NULLPTR;

    // Move c onto the deferred-reclaim list. It leaves two active lists and joins
    // one orphaned list, so drop exactly one reference here; the orphaned list
    // holds the last one until drainOrphaned() reclaims it.
    addOrphaned(connectionLists, c);
    c->deref();
}

void iObject::releaseConnectionData(_iObjectConnectionList* connectionLists)
{
    // Freeze the retired batch before checking readers, keeping our reference throughout.
    _iConnection* orphaned = takeOrphaned(connectionLists);
	do {
        if (!orphaned) break;

        const xint32 references = connectionLists->ref.value();
        if ((1 == references) || ((2 == references) && (0 != connectionLists->currentConnectionId.value()))) {
            deleteOrphaned(orphaned);
			break;
        }

        _iConnection* tail = orphaned;
        while (tail->_nextInOrphanList)
            tail = tail->_nextInOrphanList;

        _iConnection* head = IX_NULLPTR;
        do {
            head = connectionLists->orphaned.load();
            tail->_nextInOrphanList = head;
        } while (!connectionLists->orphaned.testAndSet(head, orphaned));
    } while (false);

    if (0 == --connectionLists->ref) {
        drainOrphaned(connectionLists);
        delete connectionLists;
    }
}

iObject* iObject::sender() const
{
    if (!m_currentSender)
        return IX_NULLPTR;

    iScopedLock<iMutex> locker(const_cast<iObject*>(this)->m_signalSlotLock);
    return m_currentSender->_sender;
}

bool iObject::connectImpl(const _iConnection& conn)
{
    int connType = conn._type & Connection_PrimaryMask;
    if (!connType
        || (connType & (connType - 1))
        || (IX_NULLPTR == conn._sender)
        || (IX_NULLPTR == conn._receiver)
        || (IX_NULLPTR == conn._signal)) {
        ilog_warn("invalid null parameter");
        return false;
    }

    if (conn.compare(&conn)) {
        ilog_warn("invalid argument for connecting same signal/slot");
        return false;
    }

    iObject *s = const_cast<iObject*>(conn._sender);
    iObject *r = const_cast<iObject*>(conn._receiver.load());

    // Clone outside the signal locks so user functor copies do not run while holding them.
    struct Release {
        void operator()(_iConnection* c) const { c->deref(); }
    };
    std::unique_ptr<_iConnection, Release> copy(conn.clone());

    iOrderedMutexLocker locker(&s->m_signalSlotLock, &r->m_signalSlotLock);
    if ((s->m_postState.value() | r->m_postState.value()) & iThreadData::Closing)
        return false;

    do {
        if (!(conn._type & UniqueConnection) || (IX_NULLPTR == conn._slot)) break;

        _iObjectConnectionList* connectionLists = s->m_connectionLists.load();
        _iConnectionList* connectionList = findConnectionList(connectionLists, conn._signal);
        if (IX_NULLPTR == connectionList) break;

        _iConnection* c2 = connectionList->first.load();
        while (c2) {
            if ((IX_NULLPTR != c2->_receiver.load()) && conn.compare(c2))
                return false;

            c2 = c2->_nextConnectionList.load();
        }
    } while(false);

    if (IX_NULLPTR == r->m_threadData.load())
        return false;

    _iObjectConnectionList* connectionLists = s->m_connectionLists.load();
    if (IX_NULLPTR == connectionLists) {
        connectionLists = new _iObjectConnectionList();
        s->m_connectionLists = connectionLists;
    }

    _iConnectionList* connectionlist = ensureConnectionList(connectionLists, conn._signal);
    _iConnection* c = copy.release();
    c->ref(); // sender and receiver each own one reference

    // Writers are serialized by the sender lock. Publish this id only after the
    // connection is fully linked so lock-free emitters never observe a partial node.
    const xuint64 connectionId = connectionLists->currentConnectionId.value() + 1;
    c->_id = connectionId;
    c->_nextConnectionList = IX_NULLPTR;
    c->_prev = &(r->m_senders);
    c->_next = *c->_prev;
    *c->_prev = c;
    if (c->_next)
        c->_next->_prev = &c->_next;

    if (connectionlist->last) {
        _iConnection* previous = connectionlist->last;
        c->_prevConnectionList = previous;
        connectionlist->last = c;
        previous->_nextConnectionList = c;
    } else {
        c->_prevConnectionList = IX_NULLPTR;
        connectionlist->last = c;
        connectionlist->first = c;
    }

    connectionLists->currentConnectionId = connectionId;

    locker.unlock();

    return true;
}

// Whether the receiver's mutex is held depends on the address order iOrderedMutexLocker::relock() sees.
IX_NO_THREAD_SAFETY_ANALYSIS bool iObject::disconnectHelper(_iConnectionList* connectionList, const _iConnection &conn)
{
    _iObjectConnectionList* connectionLists = m_connectionLists.load();
    if (IX_NULLPTR == connectionList)
        return false;

    bool success = false;
    _iConnection* c = connectionList->first.load();
    if (IX_NULLPTR != c)
        c->ref();

    while (c) {
        // removeConnectionFromLists keeps c->_nextConnectionList intact, so the
        // successor is still reachable after c has been spliced out.
        _iConnection* next = c->_nextConnectionList.load();
        if (IX_NULLPTR != next)
            next->ref();

        const iObject* rcv = c->_receiver.load();
        if ((IX_NULLPTR != rcv)
            && c->compare(&conn)) {
            iObject* receiver = const_cast<iObject*>(rcv);
            ++receiver->m_inFlight;
            iMutex *receiverMutex = &receiver->m_signalSlotLock;
            // need to relock this receiver and sender in the correct order
            bool needToUnlock = iOrderedMutexLocker::relock(&m_signalSlotLock, receiverMutex);
            if (c->_receiver.load() == receiver) {
                removeConnectionFromLists(connectionLists, connectionList, c);
                success = true;
            }
            if (needToUnlock)
                receiverMutex->unlock();
            --receiver->m_inFlight;
        }

        c->deref();
        c = next;
    }

    return success;
}

bool iObject::disconnectImpl(const _iConnection& conn)
{
    if (IX_NULLPTR == conn._sender) {
        ilog_warn("invalid null parameter");
        return false;
    }

    iObject *s = const_cast<iObject*>(conn._sender);
    iMutex *senderMutex = &s->m_signalSlotLock;
    iScopedLock<iMutex> locker(*senderMutex);

    _iObjectConnectionList* connectionLists = s->m_connectionLists.load();
    if (IX_NULLPTR == connectionLists)
        return false;

    // Reclaim like emitImpl(): releaseConnectionData() drops this reference and frees orphans no emit can reach.
    ++connectionLists->ref;

    bool success = false;
    if (IX_NULLPTR == conn._signal) {
        // relock() may release the sender lock while a concurrent connect publishes a new table.
        iVarLengthArray<_iConnectionList*, 8> lists;
        _iSignalBucketTable* signalBuckets = connectionLists->signalBuckets.load();
        if (IX_NULLPTR != signalBuckets) {
            _iConnectionList* const* slots = signalBuckets->buckets();
            for (int bucket = 0; bucket < signalBuckets->size; ++bucket) {
                if (IX_NULLPTR != slots[bucket])
                    lists.append(slots[bucket]);
            }
        }

        for (int i = 0; i < lists.size(); ++i) {
            _iConnectionList* list = lists[i];
            if ((IX_NULLPTR != list->first.load()) && s->disconnectHelper(list, conn))
                success = true;
        }
    } else {
        _iConnectionList* list = findConnectionList(connectionLists, conn._signal);
        if (s->disconnectHelper(list, conn))
            success = true;
    }

    locker.unlock();
    releaseConnectionData(connectionLists);

    return success;
}

void iObject::emitImpl(const char* name, _iMemberFunction signal, void *args, void* ret)
{
    if (0 != m_blockSig.value())
        return;

    iThreadData* currentThreadData = iThreadData::current(false);
    const bool inSenderThread = (currentThreadData && currentThreadData == this->m_threadData.load());

    // ~iObject() runs on the object's own thread by contract, so only a cross-thread emit
    // can race it. Announce before loading the list: the destructor publishes the null and
    // only then reads the count, so either it waits for us or we see the null and bail.
    if (!inSenderThread)
        ++m_inFlight;

    // Reference the data before resolving the signal: reclaiming orphaned connections and
    // retired bucket tables is gated on this count.
    _iObjectConnectionList* connectionLists = m_connectionLists.load();
    if (IX_NULLPTR != connectionLists)
        ++connectionLists->ref;

    if (!inSenderThread)
        --m_inFlight;

    if (IX_NULLPTR == connectionLists)
        return;

    // Slots and argument copies are user code: give the reference back on every way out.
    struct Release {
        void operator()(_iObjectConnectionList* lists) const { releaseConnectionData(lists); }
    };
    std::unique_ptr<_iObjectConnectionList, Release> reference(connectionLists);

    const xuint64 highestId = connectionLists->currentConnectionId;
    _iConnectionList* connectionList = highestId ? findConnectionList(connectionLists, signal) : IX_NULLPTR;
    _iConnection* conn = connectionList ? connectionList->first.load() : IX_NULLPTR;
    if (IX_NULLPTR == conn)
        return;

    if (!currentThreadData)
        currentThreadData = iThreadData::current();

    if (!inSenderThread) {
        ilog_info("obj[", this, " ", objectName(), "@", metaObject()->className(), "::", name, "] signal not emit at sender thread");
    }

    do {
        // The destructor sets currentConnectionId to 0 to stop emission promptly.
        if (0 == connectionLists->currentConnectionId.value())
            break;

        // ids increase monotonically in list order, so once we pass the
        // snapshot every remaining node is newer than this emission.
        if (conn->_id > highestId)
            break;

        const uint _type = conn->_type & Connection_PrimaryMask;
        iObject* receiver = IX_NULLPTR;
        bool receiverInSameThread = false;
        if (DirectConnection == _type) {
            receiver = const_cast<iObject*>(conn->_receiver.load());
            if (IX_NULLPTR == receiver) continue;
            receiverInSameThread = (currentThreadData == receiver->m_threadData.load());
        } else {
            // Pin cross-thread receivers until publication. A local queued
            // connection may re-enter destruction in the compression hook.
            iScopedLock<iMutex> locker(m_signalSlotLock);
            receiver = const_cast<iObject*>(conn->_receiver.load());
            if (IX_NULLPTR == receiver) continue;
            receiverInSameThread = (currentThreadData == receiver->m_threadData.load());
            if (!receiverInSameThread)
                ++receiver->m_inFlight;
        }

        if ((AutoConnection == _type && receiverInSameThread)
            || (DirectConnection == _type)) {
            if (receiverInSameThread)
                iThreadData::AffinityGuard::waitIfMoving(receiver);
            // No per-connection pin needed: orphan reclaim is gated on the connection data
            // reference this emission already holds, and that is the only path that frees c.
            // The receiver is deliberately not pinned. On its own thread nothing can be
            // destroying it while we run; across threads DirectConnection runs the slot in
            // the emitting thread, so keeping the receiver alive is the caller's contract -
            // pinning it here would instead hang any slot that deletes its own receiver.
            iMetaCallEvent propertyArg;
            _iSender sender(receiver, this, receiverInSameThread);
            conn->emits(propertyArg.arg(IX_NULLPTR, args, conn->_argWrapper, conn->_argDeleter, conn->_isArgAdapter), ret);
        } else {
            if (BlockingQueuedConnection == _type && receiverInSameThread) {
                ilog_warn("obj[", this, " ", objectName(), "@", metaObject()->className(), "::", name, "] Dead lock detected while activating a BlockingQueuedConnection: "
                    "receiver ", receiver, " ", receiver->objectName(), "@", receiver->metaObject()->className());
                continue;
            }

            struct Unpin {
                void operator()(iObject* pinned) const { --pinned->m_inFlight; }
            };
            std::unique_ptr<iObject, Unpin> pin(receiverInSameThread ? IX_NULLPTR : receiver);
            if (BlockingQueuedConnection != _type) {
                std::unique_ptr<iMetaCallEvent> event(new iMetaCallEvent);
                conn->ref();
                event->arg(conn, args, conn->_argWrapper, conn->_argDeleter);
                iCoreApplication::postEvent(receiver, event.release());
                continue;
            }

            iSemaphore semaphore;
            std::unique_ptr<iMetaCallEvent> event(new iMetaCallEvent(&semaphore, currentThreadData));
            conn->ref();
            event->arg(conn, args, conn->_argWrapper, conn->_argDeleter);
            iCoreApplication::postEvent(receiver, event.release());
            pin.reset();
            semaphore.acquire();
        }
    } while ((conn = conn->_nextConnectionList.load()) != IX_NULLPTR);
}

struct iMetaObjectNode
{
    iMetaObjectNode(const char* className, const iMetaObject* super)
        : mo(className, super), ref(0) {}
    iMetaObject mo;
    int ref; // live registrants (one per translation unit / library referencing the type)
};

#if __cplusplus >= 201103L
typedef std::unordered_map<xuint64, iMetaObjectNode*> iMetaObjectMap;
#else
typedef std::map<xuint64, iMetaObjectNode*> iMetaObjectMap;
#endif

struct iMetaObjectRegistry
{
    iMutex         lock;
    iMetaObjectMap map;

    ~iMetaObjectRegistry() {
        for (iMetaObjectMap::iterator it = map.begin(); it != map.end(); ++it)
            delete it->second;
    }
};

IX_GLOBAL_STATIC(iMetaObjectRegistry, _metaObjectRegistry)

iMetaObject* iObject::registerMetaObject(xuint64 typeHash, const char* className, const iMetaObject* super)
{
    iScopedLock<iMutex> locker(_metaObjectRegistry->lock);
    iMetaObjectNode*& node = _metaObjectRegistry->map[typeHash];
    if (IX_NULLPTR == node)
        node = new iMetaObjectNode(className, super);

    ++node->ref;
    return &node->mo;
}

void iObject::unregisterMetaObject(xuint64 typeHash)
{
    // The registry itself may already be gone during static teardown (order is unspecified).
    if (_metaObjectRegistry.isDestroyed())
        return;

    iScopedLock<iMutex> locker(_metaObjectRegistry->lock);
    iMetaObjectMap::iterator it = _metaObjectRegistry->map.find(typeHash);
    if (it == _metaObjectRegistry->map.end())
        return;

    iMetaObjectNode* node = it->second;
    if (0 == --node->ref) {
        _metaObjectRegistry->map.erase(it);
        delete node;
    }
}

const iMetaObject* iObject::metaObject() const
{
    static iMetaObjectHolder staticHolder(ix_type_hash<iObject>(), "iObject", IX_NULLPTR);
    iMetaObject* mo = staticHolder.mo;
    if (!mo->isPropertyReady()) {
        PropertyMap ppt;
        mo->setProperty(ppt);
        iObject::initProperty(mo);
        // protected for non-initProperty object
        mo->setProperty(ppt);
    }

    return mo;
}

iVariant iObject::property(const char *name) const
{
    const iMetaObject* mo = metaObject();
    const char* className = mo->className();

    do {
        const _iProperty* tProperty = mo->property(iLatin1StringView(name));
        if (IX_NULLPTR == tProperty)
            continue;

        return tProperty->_get(tProperty, this);
    } while ((mo = mo->superClass()));

    ilog_warn("obj[", objectName(), "@", className, "] property[", name, "] not found!");
    return iVariant();
}

bool iObject::setProperty(const char *name, const iVariant& value)
{
    const iMetaObject* mo = metaObject();
    const char* className = mo->className();

    do {
        const _iProperty* tProperty = mo->property(iLatin1StringView(name));
        if (IX_NULLPTR == tProperty)
            continue;

        bool ret = tProperty->_set(tProperty, this, value);
        if (!ret) ilog_warn("obj[", objectName(), "@", className, "] property[", name, "] no set function!");

        return ret;
    } while ((mo = mo->superClass()));

    ilog_warn("obj[", objectName(), "@", className, "] property[", name, "] not found!");
    return false;
}

bool iObject::observePropertyImp(const char* name, _iConnection& conn)
{
    const iMetaObject* mo = metaObject();
    const char* className = mo->className();

    do {
        const _iProperty* tProperty = mo->property(iLatin1StringView(name));
        if (IX_NULLPTR == tProperty)
            continue;

        conn.setSignal(this, tProperty->_signalRaw);
        conn._argWrapper = tProperty->_argWrapper;
        conn._argDeleter = tProperty->_argDeleter;
        conn._isArgAdapter = true;

        bool ret = connectImpl(conn);
        if (!ret) ilog_warn("obj[", objectName(), "@", className, "] property[", name, "] no signal func!");

        return ret;
    } while ((mo = mo->superClass()));

    ilog_warn("obj[", objectName(), "@", className, "] property[", name, "] not found!");
    return false;
}

void iObject::initProperty(iMetaObject* mobj) const
{
    const iMetaObject* _mobj = iObject::metaObject();
    if (_mobj != mobj)
        return;

    PropertyMap pptImp;
    pptImp.insert(PropertyMap::value_type(
                        iLatin1StringView("objectName"),
                        iSharedPtr<_iProperty>(newProperty(_iProperty::E_READ, &iObject::objectName,
                                                           _iProperty::E_WRITE, &iObject::setObjectName,
                                                           _iProperty::E_NOTIFY, &iObject::objectNameChanged))));

    mobj->setProperty(pptImp);
}

static void iDeleteInEventHandler(iObject* obj)
{
    delete  obj;
}

bool iObject::event(iEvent *e)
{
    IX_ASSERT(e);
    switch (e->type()) {
    case iEvent::MetaCall: {
        iMetaCallEvent* event = static_cast<iMetaCallEvent*>(e);
        _iSender sender(const_cast<iObject*>(this), const_cast<iObject*>(event->connection->_sender), true);
        event->connection->emits(event->arguments.data(), IX_NULLPTR);
        if (event->deliveredFlag)
            *event->deliveredFlag = true;
        break;
    }

    case iEvent::ThreadChange:
    case iEvent::ChildAdded:
    case iEvent::ChildRemoved:
        break;

    case iEvent::DeferredDelete:
        iDeleteInEventHandler(this);
        break;

    default:
        return false;
    }

    return true;
}

bool iObject::invokeMethodImpl(const _iConnection& c, void* args)
{
    iObject* const receiver = const_cast<iObject*>(c._receiver.load());
    if ((IX_NULLPTR == receiver) || (IX_NULLPTR == c._signal))
        return false;

    const int connectionType = c._type & Connection_PrimaryMask;
    if (!connectionType
        || (connectionType & (connectionType - 1))
        || (c._type & ~Connection_PrimaryMask))
        return false;

    iThreadData* currentThreadData = iThreadData::current();
    const bool receiverInSameThread = (currentThreadData == receiver->m_threadData.load());

    // determine if this connection should be sent immediately or
    // put into the event queue
    uint _type = connectionType;
    if ((AutoConnection == _type && receiverInSameThread)
        || (DirectConnection == _type)) {
        if (receiverInSameThread)
            iThreadData::AffinityGuard::waitIfMoving(receiver);
        _iSender sender(const_cast<iObject*>(receiver), const_cast<iObject*>(c._sender), receiverInSameThread);
        c.emits(args, IX_NULLPTR);
        return true;
    } else if (_type == BlockingQueuedConnection) {
        if (receiverInSameThread) {
            ilog_warn("iObject Dead lock detected while activating a BlockingQueuedConnection: "
                "receiver ", receiver, " ", receiver->objectName(), "@", receiver->metaObject()->className());
            return false;
        }

        iSemaphore semaphore;
        bool delivered = false;
        _iConnection* connection = const_cast<_iConnection*>(&c);
        connection->ref();
        std::unique_ptr<iMetaCallEvent> event(new iMetaCallEvent(&semaphore, currentThreadData, &delivered));
        event->arg(connection, args, connection->_argWrapper, connection->_argDeleter);
        iCoreApplication::postEvent(receiver, event.release());
        semaphore.acquire();
        return delivered;
    }

    std::unique_ptr<iMetaCallEvent> event(new iMetaCallEvent);
    _iConnection* _cloned = c.clone(event->connStorage.buf, static_cast<int>(sizeof(event->connStorage.buf)));
    event->arg(_cloned, args, _cloned->_argWrapper, _cloned->_argDeleter);
    iCoreApplication::postEvent(receiver, event.release());
    return true;
}

_iConnection::_iConnection(ImplFn impl, ConnectionType type, xuint16 signalSize, xuint16 slotSize)
    : _isArgAdapter(false)
    , _placementNew(false)
    , _signalSize(signalSize)
    , _slotSize(slotSize)
    , _type(type)
    , _id(0)
    , _ref(1)
    , _nextConnectionList(IX_NULLPTR)
    , _prevConnectionList(IX_NULLPTR)
    , _next(IX_NULLPTR)
    , _prev(IX_NULLPTR)
    , _sender(IX_NULLPTR)
    , _receiver(IX_NULLPTR)
    , _impl(impl)
    , _argWrapper(IX_NULLPTR)
    , _argDeleter(IX_NULLPTR)
    , _signal(IX_NULLPTR)
    , _slot(IX_NULLPTR)
    , _slotObj(IX_NULLPTR)
{
}

_iConnection::~_iConnection()
{
}

void _iConnection::ref()
{
    if (_ref.value() <= 0) ilog_warn("error: ", _ref.value());

    ++_ref;
}

void _iConnection::deref()
{
    if (0 == --_ref) {
        IX_ASSERT(_impl);
        _impl(Destroy, this, IX_NULLPTR, IX_NULLPTR, IX_NULLPTR);
    }
}

void _iConnection::setSignal(const iObject* sender, _iMemberFunction signal)
{
    _sender = sender;
    _signal = signal;
}

iObject::_iSender::_iSender(iObject *receiver, iObject *sender, bool record)
    : _previous(IX_NULLPTR), _receiver(record ? receiver : IX_NULLPTR), _sender(sender)
{
    if (IX_NULLPTR != _receiver) {
        _previous = _receiver->m_currentSender;
        _receiver->m_currentSender = this;
    }
}
iObject::_iSender::~_iSender()
{
    if (IX_NULLPTR != _receiver)
        _receiver->m_currentSender = _previous;
}
void iObject::_iSender::receiverDeleted()
{
    _iSender *s = this;
    while (IX_NULLPTR != s) {
        s->_receiver = IX_NULLPTR;
        s = s->_previous;
        IX_ASSERT(s != this);
    }
}

} // namespace iShell
