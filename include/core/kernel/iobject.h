/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    iobject.h
/// @brief   serves as the base class for all objects
/// @details provides fundamental functionalities such as object naming,
///          parent-child relationships, threading, property management,
///          and a signal/slot mechanism for inter-object communication.
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IOBJECT_H
#define IOBJECT_H

#include <set>
#include <map>
#include <string>
#include <cstdarg>
#if __cplusplus >= 201103L
#include <unordered_set>
#include <unordered_map>
#endif

#include <core/thread/iatomicpointer.h>
#include <core/utils/ivarlengtharray.h>
#include <core/kernel/iobjectdefs_impl.h>

namespace iShell {

class iThread;
class iThreadData;
class iEvent;

namespace isharedpointer {
struct ExternalRefCountData;
}

/**
 * @brief Base of the object model: meta object, properties, signal/slot, cross-thread
 * method invocation, object trees and timers.
 *
 * Signal -> Slot:
 * - Args number is adapted from Signal to Slot, E.g signal(A, B) -> slot(A)
 * - Args type is adapted from Signal to Slot, E.g signal(float) -> slot(int)
 * - Return value from Slot to Signal
 * - Slot support override function
 * - Support lambda and unary function as slot
 * - Signal transmission
 *
 * Connection types:
 * - AutoConnection: direct when the receiver shares the emitting thread, queued otherwise
 * - DirectConnection: always invoked immediately, in the emitting thread
 * - QueuedConnection: posted as an event, invoked in the receiver's affinity thread
 * - BlockingQueuedConnection: queued, and the emitter blocks until the slot returns;
 *   a same-thread receiver would deadlock, so that case only warns
 * - UniqueConnection: flag OR'd onto the above; rejected for lambdas and functors,
 *   which carry no identity to compare a duplicate against
 *
 * Object tree:
 * - A parent owns its children and destroys them from its own destructor
 * - Children follow their parent across moveToThread()
 *
 * Threading and lifetime contract:
 * - An iObject is destroyed in its affinity thread; from any other thread use
 *   deleteLater(), which posts a deferred-delete event to that thread
 * - Callers keep an object alive for the duration of cross-thread postEvent(), signal,
 *   and invokeMethod calls that reference it
 * - A cross-thread DirectConnection runs in the emitting thread, so its receiver must
 *   remain alive until the direct call returns
 * - blockSignals() suppresses emission, but the destructor clears it so that
 *   destroyed() is always delivered
 * - A slot, event handler or callback releases the emitter, or anything that owns it,
 *   only through deleteLater()
 * - Code that continues after emitting or calling out re-finds container entries by key;
 *   iterators and raw pointers taken before the call may be stale
 */
class IX_CORE_EXPORT iObject
{
    typedef iObject IX_ThisType;
    // IX_OBJECT(iObject)
    // IPROPERTY_BEGIN
    // IPROPERTY_ITEM("objectName", IREAD objectName, IWRITE setObjectName, INOTIFY objectNameChanged)
    // IPROPERTY_END
public:
    iObject(iObject* parent = IX_NULLPTR);
    iObject(const iString& name, iObject* parent = IX_NULLPTR);

    /// Destroy in the object's affinity thread; use deleteLater() from other threads.
    /// A stopped thread's queue can be cleaned up after wait(), never while it is finishing.
    virtual ~iObject();

    void deleteLater();

    void setObjectName(const iString& name);
    const iString& objectName() const { return m_objName; }

    /// SIGNALS start
    void objectNameChanged(iString name);
    void destroyed(iObject* obj);
    /// SIGNALS end

    inline bool signalsBlocked() const { return 0 != m_blockSig.value(); }
    bool blockSignals(bool block);

    void setParent(iObject *parent);

    typedef std::list<iObject *> iObjectList;
    inline const iObjectList& children() const { return m_children; }

    iThread* thread() const;
    /// Move from the owner thread, or adopt into the caller after the old
    /// thread has stopped. Children and pending events move as a single batch.
    /// Known conflicts (parented, reentrant move, foreign-thread child) are
    /// rejected before ThreadChange. ThreadChange handlers must not modify the
    /// migrating tree's parent/child links; a pending BlockingQueuedConnection
    /// from targetThread is cancelled and fails cleanly instead of deadlocking.
    bool moveToThread(iThread *targetThread);

    // Most OS do not support nanoseconds timers, and it will roundup to milliseconds
    int startPreciseTimer(xint64 nsec, xintptr userdata = 0, TimerType timerType = CoarseTimer);
    int startTimer(int msec, xintptr userdata = 0, TimerType timerType = CoarseTimer);
    void killTimer(int id);

    iVariant property(const char *name) const;
    bool setProperty(const char *name, const iVariant& value);

    template<typename Func>
    bool observeProperty(const char *name, const typename FunctionPointer<Func>::Object* obj, Func slot) {
        typedef FunctionPointer<Func> FuncType;
        typedef void (FuncType::Object::*SignalFunc)(iVariant);
        IX_COMPILER_VERIFY(int(FuncType::ArgumentCount) <= 1);

        _iConnectionHelper<SignalFunc, Func> conn(this, IX_NULLPTR, true, obj, slot, true, AutoConnection);
        return observePropertyImp(name, conn);
    }

    /// Connect a signal to a slot(member function or unary function or lambda/functor)
    template <typename Func1, typename Func2, typename Object>
    static inline bool connect(const typename FunctionPointer<Func1>::Object *sender, Func1 signal, const Object *receiver, Func2 slot, ConnectionType type = AutoConnection) {
        enum { IsFunctor = (FunctionPointer<Func2>::ArgumentCount == -1) };

        typedef FunctionPointer<Func1> SignalType;
        typedef typename SlotResolver<Func2, IsFunctor>::Type SlotType;

        // compilation error if receiver type is not compatible with slot object type.
        IX_COMPILER_VERIFY((is_convertible< const Object *, const typename SlotType::Object *>::value));
        // compilation error if the slot requires more arguments than the signal provides.
        IX_COMPILER_VERIFY((int(SignalType::ArgumentCount) >= int(SlotType::ArgumentCount)) && (int(SlotType::ArgumentCount) >= 0));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<SlotType::ArgumentCount, typename SignalType::Arguments::Type, typename SlotType::Arguments::Type>::value));
        // Return type of the slot is not compatible with the return type of the signal.
        IX_COMPILER_VERIFY(IsFunctor || (is_convertible<typename SlotType::ReturnType, typename SignalType::ReturnType>::value) || (is_convertible<void, typename SlotType::ReturnType>::value));

        if (IsFunctor && (type & UniqueConnection))
            return false;

        _iConnectionHelper<Func1, Func2, IsFunctor> conn(sender, signal, true, receiver, slot, true, type);
        return connectImpl(conn);
    }

    /// connect to a function pointer (not a member)
    /// NOTICE: forbid lambda function because lambda can't be correct disconnect without receiver arg
    template <typename Func1, typename Func2>
    static inline bool connect(const typename FunctionPointer<Func1>::Object *sender, Func1 signal, Func2 slot) {
        typedef FunctionPointer<Func1> SignalType;
        typedef FunctionPointer<Func2> SlotType;

        // compilation error if the slot requires more arguments than the signal provides.
        IX_COMPILER_VERIFY((int(SignalType::ArgumentCount) >= int(SlotType::ArgumentCount)) && (int(SlotType::ArgumentCount) >= 0));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<SlotType::ArgumentCount, typename SignalType::Arguments::Type, typename SlotType::Arguments::Type>::value));
        // Return type of the slot is not compatible with the return type of the signal.
        IX_COMPILER_VERIFY((is_convertible<typename SlotType::ReturnType, typename SignalType::ReturnType>::value) || (is_convertible<void, typename SlotType::ReturnType>::value));

        _iConnectionHelper<Func1, Func2> conn(sender, signal, true, IX_NULLPTR, slot, true, DirectConnection);
        return connectImpl(conn);
    }

    /// Disconnect signal/slot link
    template <typename Obj1, typename Func1, typename Obj2, typename Func2>
    static inline bool disconnect(Obj1 sender, Func1 signal, Obj2 receiver, Func2 slot) {
        typedef FunctionHelper<Obj1, Func1> SignalHelper;
        typedef FunctionHelper<Obj2, Func2> SlotHelper;

        enum { IsFunctor = (FunctionPointer< typename SlotHelper::Function >::ArgumentCount == -1) };
        typedef FunctionPointer<typename SignalHelper::Function> SignalType;
        typedef typename SlotResolver<typename SlotHelper::Function, IsFunctor>::Type SlotType;

        // compilation error if the slot requires more arguments than the signal provides.
        IX_COMPILER_VERIFY((int(SignalType::ArgumentCount) >= int(SlotType::ArgumentCount)) && (int(SlotType::ArgumentCount) >= 0));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<SlotType::ArgumentCount, typename SignalType::Arguments::Type, typename SlotType::Arguments::Type>::value));
        // Return type of the slot is not compatible with the return type of the signal.
        IX_COMPILER_VERIFY(IsFunctor || (is_convertible<typename SlotType::ReturnType, typename SignalType::ReturnType>::value) || (is_convertible<void, typename SlotType::ReturnType>::value));

        _iConnectionHelper<typename SignalHelper::Function, typename SlotHelper::Function, IsFunctor> conn(sender, SignalHelper::safeFunc(signal), SignalHelper::valid,
                                                                                            receiver, SlotHelper::safeFunc(slot), SlotHelper::valid,
                                                                                            AutoConnection);
        return disconnectImpl(conn);
    }

    /// Invokes the member on the object obj.
    /// Returns true if the member could be invoked.
    /// Returns false if there is no such member or the parameters did not match.
    /// The invocation can be either synchronous or asynchronous, depending on type:
    ///   If type is DirectConnection, the member will be invoked immediately.
    ///   If type is QueuedConnection, a iEvent will be sent and the member is invoked as soon as the application enters the main event loop.
    ///   If type is AutoConnection, the member is invoked synchronously if obj lives in the same thread as the caller; otherwise it will invoke the member asynchronously.
    ///
    /// You can pass up to eight arguments (arg0, arg1, arg2, arg3, arg4, arg5, arg6, arg7, arg8) to the member function.
    template<typename Func>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func, ConnectionType type = AutoConnection) {
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, IX_NULLPTR);
    }

    template<typename Func, typename Arg1>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func,
                            Arg1 a1, ConnectionType type = AutoConnection) {
        typedef FunctionPointer<Func> InvokeType;
        typedef void (iObject::*ArgFunc)(Arg1);
        typedef FunctionPointer<ArgFunc> ArgumentsType;

        // compilation error if the arguments does not match.
        IX_COMPILER_VERIFY((int(InvokeType::ArgumentCount) == int(ArgumentsType::ArgumentCount)));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<ArgumentsType::ArgumentCount, typename ArgumentsType::Arguments::Type, typename InvokeType::Arguments::Type>::value));

        typename InvokeType::Arguments args(a1);
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, &args);
    }

    template<typename Func, typename Arg1, typename Arg2>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func,
                             Arg1 a1, Arg2 a2, ConnectionType type = AutoConnection) {
        typedef FunctionPointer<Func> InvokeType;
        typedef void (iObject::*ArgFunc)(Arg1, Arg2);
        typedef FunctionPointer<ArgFunc> ArgumentsType;

        // compilation error if the arguments does not match.
        IX_COMPILER_VERIFY((int(InvokeType::ArgumentCount) == int(ArgumentsType::ArgumentCount)));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<ArgumentsType::ArgumentCount, typename ArgumentsType::Arguments::Type, typename InvokeType::Arguments::Type>::value));

        typename InvokeType::Arguments args(a1, a2);
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, &args);
    }

    template<typename Func, typename Arg1, typename Arg2, typename Arg3>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func,
                             Arg1 a1, Arg2 a2, Arg3 a3, ConnectionType type = AutoConnection) {
        typedef FunctionPointer<Func> InvokeType;
        typedef void (iObject::*ArgFunc)(Arg1, Arg2, Arg3);
        typedef FunctionPointer<ArgFunc> ArgumentsType;

        // compilation error if the arguments does not match.
        IX_COMPILER_VERIFY((int(InvokeType::ArgumentCount) == int(ArgumentsType::ArgumentCount)));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<ArgumentsType::ArgumentCount, typename ArgumentsType::Arguments::Type, typename InvokeType::Arguments::Type>::value));

        typename InvokeType::Arguments args(a1, a2, a3);
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, &args);
    }

    template<typename Func, typename Arg1, typename Arg2, typename Arg3, typename Arg4>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func,
                             Arg1 a1, Arg2 a2, Arg3 a3, Arg4 a4, ConnectionType type = AutoConnection) {
        typedef FunctionPointer<Func> InvokeType;
        typedef void (iObject::*ArgFunc)(Arg1, Arg2, Arg3, Arg4);
        typedef FunctionPointer<ArgFunc> ArgumentsType;

        // compilation error if the arguments does not match.
        IX_COMPILER_VERIFY((int(InvokeType::ArgumentCount) == int(ArgumentsType::ArgumentCount)));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<ArgumentsType::ArgumentCount, typename ArgumentsType::Arguments::Type, typename InvokeType::Arguments::Type>::value));

        typename InvokeType::Arguments args(a1, a2, a3, a4);
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, &args);
    }

    template<typename Func, typename Arg1, typename Arg2, typename Arg3, typename Arg4, typename Arg5>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func,
                             Arg1 a1, Arg2 a2, Arg3 a3, Arg4 a4, Arg5 a5, ConnectionType type = AutoConnection) {
        typedef FunctionPointer<Func> InvokeType;
        typedef void (iObject::*ArgFunc)(Arg1, Arg2, Arg3, Arg4, Arg5);
        typedef FunctionPointer<ArgFunc> ArgumentsType;

        // compilation error if the arguments does not match.
        IX_COMPILER_VERIFY((int(InvokeType::ArgumentCount) == int(ArgumentsType::ArgumentCount)));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<ArgumentsType::ArgumentCount, typename ArgumentsType::Arguments::Type, typename InvokeType::Arguments::Type>::value));

        typename InvokeType::Arguments args(a1, a2, a3, a4, a5);
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, &args);
    }

    template<typename Func, typename Arg1, typename Arg2, typename Arg3, typename Arg4, typename Arg5, typename Arg6>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func,
                             Arg1 a1, Arg2 a2, Arg3 a3, Arg4 a4, Arg5 a5, Arg6 a6, ConnectionType type = AutoConnection) {
        typedef FunctionPointer<Func> InvokeType;
        typedef void (iObject::*ArgFunc)(Arg1, Arg2, Arg3, Arg4, Arg5, Arg6);
        typedef FunctionPointer<ArgFunc> ArgumentsType;

        // compilation error if the arguments does not match.
        IX_COMPILER_VERIFY((int(InvokeType::ArgumentCount) == int(ArgumentsType::ArgumentCount)));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<ArgumentsType::ArgumentCount, typename ArgumentsType::Arguments::Type, typename InvokeType::Arguments::Type>::value));

        typename InvokeType::Arguments args(a1, a2, a3, a4, a5, a6);
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, &args);
    }

    template<typename Func, typename Arg1, typename Arg2, typename Arg3, typename Arg4, typename Arg5, typename Arg6, typename Arg7>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func,
                             Arg1 a1, Arg2 a2, Arg3 a3, Arg4 a4, Arg5 a5, Arg6 a6, Arg7 a7, ConnectionType type = AutoConnection) {
        typedef FunctionPointer<Func> InvokeType;
        typedef void (iObject::*ArgFunc)(Arg1, Arg2, Arg3, Arg4, Arg5, Arg6, Arg7);
        typedef FunctionPointer<ArgFunc> ArgumentsType;

        // compilation error if the arguments does not match.
        IX_COMPILER_VERIFY((int(InvokeType::ArgumentCount) == int(ArgumentsType::ArgumentCount)));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<ArgumentsType::ArgumentCount, typename ArgumentsType::Arguments::Type, typename InvokeType::Arguments::Type>::value));

        typename InvokeType::Arguments args(a1, a2, a3, a4, a5, a6, a7);
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, &args);
    }

    template<typename Func, typename Arg1, typename Arg2, typename Arg3, typename Arg4, typename Arg5, typename Arg6, typename Arg7, typename Arg8>
    static bool invokeMethod(typename FunctionPointer<Func>::Object *obj, Func func,
                             Arg1 a1, Arg2 a2, Arg3 a3, Arg4 a4, Arg5 a5, Arg6 a6, Arg7 a7, Arg8 a8, ConnectionType type = AutoConnection) {
        typedef FunctionPointer<Func> InvokeType;
        typedef void (iObject::*ArgFunc)(Arg1, Arg2, Arg3, Arg4, Arg5, Arg6, Arg7, Arg8);
        typedef FunctionPointer<ArgFunc> ArgumentsType;

        // compilation error if the arguments does not match.
        IX_COMPILER_VERIFY((int(InvokeType::ArgumentCount) == int(ArgumentsType::ArgumentCount)));
        // Signal and slot arguments are not compatible.
        IX_COMPILER_VERIFY((CheckCompatibleArguments<ArgumentsType::ArgumentCount, typename ArgumentsType::Arguments::Type, typename InvokeType::Arguments::Type>::value));

        typename InvokeType::Arguments args(a1, a2, a3, a4, a5, a6, a7, a8);
        _iConnectionHelper<Func, Func> conn(obj, func, true, obj, func, true, type);
        return invokeMethodImpl(conn, &args);
    }

    virtual const iMetaObject *metaObject() const;

protected:
    struct iMetaObjectHolder
    {
        iMetaObjectHolder(xuint64 typeHash, const char* className, const iMetaObject* super)
            : hash(typeHash), mo(registerMetaObject(typeHash, className, super)) {}
        ~iMetaObjectHolder() { unregisterMetaObject(hash); }

        xuint64 hash;
        iMetaObject* mo;
        IX_DISABLE_COPY(iMetaObjectHolder)
    };

    void initProperty(iMetaObject* mobj) const;
    virtual bool event(iEvent *e);

    template <typename ReturnType>
    typename enable_if<_iFuncRequiresRet<ReturnType>::value, ReturnType>::type emitHelper(const char* name, _iMemberFunction signal, void* args) {
        ReturnType ret = TYPEWRAPPER_DEFAULTVALUE(ReturnType);
        emitImpl(name, signal, args, &ret);
        return ret;
    }

    template <typename ReturnType>
    typename enable_if<!_iFuncRequiresRet<ReturnType>::value, ReturnType>::type emitHelper(const char* name, _iMemberFunction signal, void* args) {
        IX_COMPILER_VERIFY((is_same<ReturnType, void>::value));
        emitImpl(name, signal, args, IX_NULLPTR);
    }

    iObject *sender() const;

private:
    struct _iSender
    {
        _iSender(iObject *receiver, iObject *sender, bool record);
        ~_iSender();
        void receiverDeleted();

        _iSender *_previous;
        iObject *_receiver;
        iObject *_sender;
    };

    struct _iObjectConnectionList;

    bool observePropertyImp(const char* name, _iConnection &conn);
    void emitImpl(const char* name, _iMemberFunction signal, void* args, void* ret);
    static bool connectImpl(const _iConnection& conn);
    static bool disconnectImpl(const _iConnection& conn);

    bool disconnectHelper(_iConnectionList* connectionList, const _iConnection& conn);

    // Splice c out of both its lists and move it onto connectionLists->orphaned for
    // deferred reclaim; drainOrphaned frees everything parked there once no
    // activation is walking the list.
    static void removeConnectionFromLists(_iObjectConnectionList* connectionLists, _iConnectionList* connectionList, _iConnection* c);
    static void addOrphaned(_iObjectConnectionList* connectionLists, _iConnection* c);
    static void deleteOrphaned(_iConnection* orphaned);
    static void drainOrphaned(_iObjectConnectionList* connectionLists);
    static _iConnection* takeOrphaned(_iObjectConnectionList* connectionLists);
    static void releaseConnectionData(_iObjectConnectionList* connectionLists);
    static _iConnectionList* findConnectionList(_iObjectConnectionList* connectionLists, _iMemberFunction signal);
    static _iConnectionList* ensureConnectionList(_iObjectConnectionList* connectionLists, _iMemberFunction signal);

    void moveToThread_helper();
    bool setThreadData_helper(iThreadData* from, iThreadData* to);
    void reregisterTimers();

    // The object owns its timers; a dispatcher only schedules them. registered
    // says whether the current one has been asked to.
    struct RunningTimer {
        int id;
        xuint8 type;
        bool registered;
        xint64 interval;
        xintptr userdata;
    };

    static bool invokeMethodImpl(const _iConnection& c, void* args);

    static iMetaObject* registerMetaObject(xuint64 typeHash, const char* className, const iMetaObject* super);
    static void unregisterMetaObject(xuint64 typeHash);

    bool m_isDeletingChildren : 1;
    iAtomicCounter<xuint8> m_deleteLaterCalled;
    iAtomicCounter<xuint8> m_quitCalled;
    iAtomicCounter<xuint8> m_blockSig;

    mutable iAtomicCounter<int> m_postState;
    iAtomicCounter<int> m_inFlight;
    iAtomicCounter<int> m_postedEvents;

    iString     m_objName;

    iAtomicPointer< isharedpointer::ExternalRefCountData > m_refCount;
    iAtomicPointer<iThreadData> m_threadData;

    iObject* m_parent;
    iObject* m_currentChildBeingDeleted;
    iObjectList m_children;

    // linked list of connections connected to this object
    iAtomicPointer<_iObjectConnectionList> m_connectionLists;
    _iConnection* m_senders;
    _iSender*  m_currentSender;
    iMutex     m_signalSlotLock;

    iVarLengthArray<RunningTimer, 2> m_runningTimers;

    IX_DISABLE_COPY(iObject)
    friend class iThreadData;
    friend class iCoreApplication;
    friend struct isharedpointer::ExternalRefCountData;
};

template <class T>
inline T iobject_cast(iObject *object) {
    typedef typename class_wrapper<T>::CLASSTYPE ObjType;
    const ObjType* target = IX_NULLPTR;
    // metaObject is a static const function for each iObject, so we use it to cast via NULL point
    return static_cast<T>(target->ObjType::metaObject()->cast(object));
}

template <class T>
inline T iobject_cast(const iObject *object) {
    typedef typename class_wrapper<T>::CLASSTYPE ObjType;
    const ObjType* target = IX_NULLPTR;
    // metaObject is a static const function for each iObject, so we use it to cast via NULL point
    return static_cast<T>(target->ObjType::metaObject()->cast(object));
}

} // namespace iShell

#endif // IOBJECT_H
