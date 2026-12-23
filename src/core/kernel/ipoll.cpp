/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ipoll.cpp
/// @brief   defines a cross-platform polling mechanism for monitoring file descriptors for I/O events
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////

#include "core/global/imacro.h"

#include <ctime>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <sys/types.h>

#include "core/kernel/ipoll.h"
#include "core/io/ilog.h"

#ifdef IX_OS_WIN
#include <windows.h>

#define IX_WIN32_MSG_HANDLE 19981206
#else
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/select.h>
#endif

#ifdef IX_OS_LINUX
#include <sys/epoll.h>
#endif

#if defined(IX_OS_MACOS) || defined(IX_OS_FREEBSD) || defined(IX_OS_DARWIN) || defined(IX_OS_BSD4)
#include <sys/event.h>
#endif

#include <vector>
#include <list>
#include <unordered_set>
#include <unistd.h>

#define ILOG_TAG "ix_core"

namespace iShell {

// Distinguish a registered null userdata from an unregistered iPollFD (_private == nullptr).
static char s_nullUserdataSentinel;
static inline void* encodeUserdata(void* userdata) { return userdata ? userdata : &s_nullUserdataSentinel; }
static inline void* decodeUserdata(void* encoded) { return (encoded == &s_nullUserdataSentinel) ? IX_NULLPTR : encoded; }

// Not static: the kqueue backend leaves it unused.
inline int timeoutNsToMs(xint64 timeout)
{
    if (timeout < 0)
        return -1;
    if (timeout >= INT_MAX * 1000000LL)
        return INT_MAX;
    return static_cast<int>((timeout + 999999LL) / 1000000LL);
}

#ifdef IX_OS_WIN

class iPoller::Backend {
static int poll_rest (iPollFD *msg_fd,
           HANDLE  *handles,
           iPollFD *handle_to_fd[],
           int     nhandles,
           xint64     timeout,
           ReadyCallback onReady,
           void* context)
{
    DWORD ready;
    iPollFD *f;
    int recursed_result;

    if (msg_fd != IX_NULLPTR) {
        ready = MsgWaitForMultipleObjectsEx (nhandles, handles, timeout,
                   QS_ALLINPUT, MWMO_ALERTABLE);

        if (ready == WAIT_FAILED) {
            ilog_warn("MsgWaitForMultipleObjectsEx failed: ", ready);
        }
    } else if (nhandles == 0) {
      /* No handles to wait for, just the timeout */
        if (timeout == INFINITE)
            ready = WAIT_FAILED;
        else {
            /* Wait for the current process to die, more efficient than SleepEx(). */
            WaitForSingleObjectEx (GetCurrentProcess(), timeout, TRUE);
            ready = WAIT_TIMEOUT;
        }
    } else {
        ready = WaitForMultipleObjectsEx (nhandles, handles, FALSE, timeout, TRUE);
        if (ready == WAIT_FAILED) {
            ilog_warn ("WaitForMultipleObjectsEx failed: ", ready);
        }
    }

    if (ready == WAIT_FAILED)
        return -1;
    else if (ready == WAIT_TIMEOUT || ready == WAIT_IO_COMPLETION)
        return 0;
    else if (msg_fd != IX_NULLPTR && ready == WAIT_OBJECT_0 + nhandles) {
        msg_fd->pfd.revents |= IX_IO_IN;
        if (onReady)
            onReady(msg_fd, decodeUserdata(msg_fd->_private), context);

        /* If we have a timeout, or no handles to poll, be satisfied
        * with just noticing we have messages waiting.
        */
        if (timeout != 0 || nhandles == 0)
            return 1;

        /* If no timeout and handles to poll, recurse to poll them,
        * too.
        */
        recursed_result = poll_rest (IX_NULLPTR, handles, handle_to_fd, nhandles, 0, onReady, context);
        return (recursed_result == -1) ? -1 : 1 + recursed_result;
    } else if (ready >= WAIT_OBJECT_0 && ready < WAIT_OBJECT_0 + nhandles) {
        f = handle_to_fd[ready - WAIT_OBJECT_0];
        f->pfd.revents = f->pfd.events;
        if (onReady)
            onReady(f, decodeUserdata(f->_private), context);

        /* If no timeout and polling several handles, recurse to poll
        * the rest of them.
        */
        if (timeout == 0 && nhandles > 1) {
            /* Poll the handles with index > ready */
              HANDLE  *shorter_handles;
              iPollFD **shorter_handle_to_fd;
              int     shorter_nhandles;

              shorter_handles = &handles[ready - WAIT_OBJECT_0 + 1];
              shorter_handle_to_fd = &handle_to_fd[ready - WAIT_OBJECT_0 + 1];
              shorter_nhandles = nhandles - (ready - WAIT_OBJECT_0 + 1);

            recursed_result = poll_rest (IX_NULLPTR, shorter_handles, shorter_handle_to_fd, shorter_nhandles, 0, onReady, context);
            return (recursed_result == -1) ? -1 : 1 + recursed_result;
        }

        return 1;
    }

    return 0;
}

public:
    int addFd(iPollFD* fd) {
        m_fds.push_back(fd);
        return 0;
    }

    int removeFd(iPollFD* fd) {
        m_disabledFds.erase(fd);
        fd->pfd.revents = 0;
        for (std::vector<iPollFD*>::iterator it = m_fds.begin(); it != m_fds.end(); ++it) {
            if (*it == fd) {
                m_fds.erase(it);
                return 0;
            }
        }
        return -1;
    }

    int updateFd(iPollFD* /*fd*/) {
        // No special update needed as we rebuild the list on wait, 
        // effectively we just use the pointer which has updated events.
        return 0;
    }

    int disableFd(iPollFD* fd) {
        m_disabledFds.insert(fd);
        return 0;
    }

    int enableFd(iPollFD* fd) {
        m_disabledFds.erase(fd);
        return 0;
    }

    int wait(xint64 timeout, ReadyCallback onReady, void* context) {
        HANDLE handles[MAXIMUM_WAIT_OBJECTS];
        iPollFD *handle_to_fd[MAXIMUM_WAIT_OBJECTS];
        iPollFD *msg_fd = IX_NULLPTR;
        int nhandles = 0;
        int retval;

        size_t nfds = m_fds.size();
        for (size_t idx = 0; idx < nfds; ++idx) {
            iPollFD* f = m_fds[idx];
            if (m_disabledFds.count(f)) {
                f->pfd.revents = 0;
                continue;
            }
            if (f->pfd.fd == IX_WIN32_MSG_HANDLE && (f->pfd.events & IX_IO_IN)) {
                msg_fd = f;
            } else if (f->pfd.fd > 0) {
                if (nhandles == MAXIMUM_WAIT_OBJECTS) {
                    ilog_warn ("Too many handles to wait for!");
                    break;
                } else {
                  handle_to_fd[nhandles] = f;
                  handles[nhandles++] = (HANDLE) f->pfd.fd;
                }
            }
            f->pfd.revents = 0;
        }

        // change ns to ms
        if (timeout < 0) {
            timeout = INFINITE;
        } else {
            timeout = timeoutNsToMs(timeout);
        }

        /* Polling for several things? */
        if (nhandles > 1 || (nhandles > 0 && msg_fd != IX_NULLPTR)) {
            /* First check if one or several of them are immediately
            * available
            */
            retval = poll_rest (msg_fd, handles, handle_to_fd, nhandles, 0, onReady, context);

            /* If not, and we have a significant timeout, poll again with
            * timeout then. Note that this will return indication for only
            * one event, or only for messages.
            */
            if (retval == 0 && (timeout == INFINITE || timeout > 0))
                retval = poll_rest (msg_fd, handles, handle_to_fd, nhandles, timeout, onReady, context);
        } else {
            /* Just polling for one thing, so no need to check first if
            * available immediately
            */
            retval = poll_rest (msg_fd, handles, handle_to_fd, nhandles, timeout, onReady, context);
        }

        if (retval == -1) {
            for (size_t idx = 0; idx < nfds; ++idx) {
                iPollFD* f = m_fds[idx];
                f->pfd.revents = 0;
            }
        }

        return retval;
    }
    
private:
    std::vector<iPollFD*> m_fds;
    std::unordered_set<iPollFD*> m_disabledFds;
};

#elif defined(IX_OS_MAC) /* MACOS KQUEUE Fallback removal of Select */
// Previous Select implementation is removed in favor of Kqueue or Poll fallback.
// We keep this empty or remove the block completely.
// Since iPollerKqueue is defined later using the same macros, we can just close the elif here
// and move to the generic fallback.
// But wait, ipoll_mark_bad_fds etc were used by Select. 
// If removing Select, we remove those helpers too.

#endif 

#if !defined(IX_OS_WIN) && !defined(IX_OS_LINUX) && !defined(IX_OS_MACOS) && !defined(IX_OS_FREEBSD) && !defined(IX_OS_DARWIN) && !defined(IX_OS_BSD4)
// Common poll/ppoll implementation for non-windows platforms (Linux Fallback, QNX, etc)
// Note: Linux uses Epoll class below, Mac uses Kqueue class below. This is strictly fallback.

class iPoller::Backend {
public:
    int addFd(iPollFD* fd) {
        m_fds.push_back(fd);
        return 0;
    }

    int removeFd(iPollFD* fd) {
        m_disabledFds.erase(fd);
        fd->pfd.revents = 0;
        for (std::list<iPollFD*>::iterator it = m_fds.begin(); it != m_fds.end(); ++it) {
            if (*it != fd) continue;

            m_fds.erase(it);
            return 0;
        }
        return -1;
    }

    int updateFd(iPollFD* ) {
        return 0;
    }

    int disableFd(iPollFD* fd) {
        m_disabledFds.insert(fd);
        return 0;
    }

    int enableFd(iPollFD* fd) {
        m_disabledFds.erase(fd);
        return 0;
    }

    int wait(xint64 timeout, ReadyCallback onReady, void* context) {
        if (m_fds.size() > m_pollFds.size())
            m_pollFds.resize(m_fds.size());

        size_t i = 0;
        for (std::list<iPollFD*>::iterator it = m_fds.begin(); it != m_fds.end(); ++it, ++i) {
            bool disabledFd = !m_disabledFds.empty() && (m_disabledFds.count(*it) > 0);
            m_pollFds[i].fd = !disabledFd ? (*it)->pfd.fd : -1;
            m_pollFds[i].events = !disabledFd ? (*it)->pfd.events : 0;
            m_pollFds[i].revents = 0;
        }

        // Inline ppoll/poll logic
        int ret = 0;
        size_t nfds = m_fds.size();
        #if defined(IX_OS_LINUX) || defined(IX_OS_ANDROID) || defined(IX_OS_QNX)
        if (timeout < 0) {
             ret = ::poll(m_pollFds.data(), nfds, -1);
        } else {
             struct timespec timeout_ts;
             timeout_ts.tv_sec = timeout / (1000LL * 1000LL *1000LL);
             timeout_ts.tv_nsec = timeout % (1000LL * 1000LL *1000LL);
             ret = ::ppoll(m_pollFds.data(), nfds, &timeout_ts, IX_NULLPTR);
        }
        #else
        // Standard poll fallback (e.g. Mac/BSD if Kqueue fails, though we use Kqueue class)
        // Convert timeout to ms
        const int ms = timeoutNsToMs(timeout);
        ret = ::poll(m_pollFds.data(), nfds, ms);
        #endif

        if (ret < 0) return ret;

        i = 0;
        for (std::list<iPollFD*>::iterator it = m_fds.begin(); it != m_fds.end(); ++it, ++i) {
            iPollFD* fd = *it;
            fd->pfd.revents = m_pollFds[i].revents;
            if (onReady && fd->pfd.revents)
                onReady(fd, decodeUserdata(fd->_private), context);
        }
        return ret;
    }

private:
   std::list<iPollFD*> m_fds;
   std::vector<struct pollfd> m_pollFds;
   std::unordered_set<iPollFD*> m_disabledFds;
};
#endif

#if defined(IX_OS_LINUX)
class iPoller::Backend {
public:
    Backend() : m_epfd(-1), m_ready(0) {
        m_epfd = epoll_create1(EPOLL_CLOEXEC);
        if (m_epfd < 0) {
             ilog_error("epoll_create1 failed");
        }
        m_events.resize(16);
    }

    ~Backend() {
        if (m_epfd >= 0) ::close(m_epfd);
    }

    int addFd(iPollFD* fd) {
        struct epoll_event ev;
        ev.events = static_cast<unsigned short>(fd->pfd.events);
        ev.data.ptr = fd;
        return epoll_ctl(m_epfd, EPOLL_CTL_ADD, fd->pfd.fd, &ev);
    }

    int removeFd(iPollFD* fd) {
        for (int i = 0; i < m_ready; ++i) {
            if (m_events[i].data.ptr == fd)
                m_events[i].data.ptr = IX_NULLPTR;
        }
        fd->pfd.revents = 0;
        return disableFd(fd);
    }

    int updateFd(iPollFD* fd) {
        struct epoll_event ev;
        ev.events = static_cast<unsigned short>(fd->pfd.events);
        ev.data.ptr = fd;
        return epoll_ctl(m_epfd, EPOLL_CTL_MOD, fd->pfd.fd, &ev);
    }

    int disableFd(iPollFD* fd) {
        if (!fd->_private)
            return -1;
        // epoll reports HUP and ERR even with an empty interest mask.
        const int ret = epoll_ctl(m_epfd, EPOLL_CTL_DEL, fd->pfd.fd, IX_NULLPTR);
        return ret < 0 && errno == ENOENT ? 0 : ret;
    }

    int enableFd(iPollFD* fd) {
        if (!fd->_private)
            return -1;
        const int ret = addFd(fd);
        return ret < 0 && errno == EEXIST ? updateFd(fd) : ret;
    }

    int wait(xint64 timeout, ReadyCallback onReady, void* context) {
        // Clear revents for the fds that reported events last round
        for (int i = 0; i < m_ready; ++i) {
            iPollFD* fd = (iPollFD*)m_events[i].data.ptr;
            if (fd) fd->pfd.revents = 0;
        }
        m_ready = 0;

        const int ms = timeoutNsToMs(timeout);

        int nfds = epoll_wait(m_epfd, m_events.data(), m_events.size(), ms);
        if (nfds < 0) return -1;
        m_ready = nfds;

        for (int i=0; i<nfds; ++i) {
            iPollFD* fd = (iPollFD*)m_events[i].data.ptr;
            if (!fd) continue;
            fd->pfd.revents = static_cast<short>(m_events[i].events);
            if (onReady) onReady(fd, decodeUserdata(fd->_private), context);
        }

        if (nfds >= (int)m_events.size()) {
            m_events.resize(m_events.size() + 4);
        }

        return nfds;
    }

private:
    int m_epfd;
    std::vector<struct epoll_event> m_events;
    int m_ready;
};
#endif 

#if defined(IX_OS_MACOS) || defined(IX_OS_FREEBSD) || defined(IX_OS_DARWIN) || defined(IX_OS_BSD4)
class iPoller::Backend {
public:
    Backend() : m_kqfd(-1) {
        m_kqfd = kqueue();
        if (m_kqfd < 0) {
             ilog_error("kqueue failed");
        }
        m_events.resize(16);
        // Pre-size the scratch buffers. clear() keeps a vector's capacity, so
        // once these are reserved the steady-state event loop queues changes and
        // tracks ready fds without ever hitting the heap (they only grow if the
        // fd count exceeds these hints, and never shrink/thrash afterwards).
        m_changes.reserve(32);
        m_active.reserve(16);
    }

    ~Backend() {
        if (m_kqfd >= 0) ::close(m_kqfd);
    }

    // add/update/enable/disable only queue the filter changes; they are applied
    // in a single kevent() together with the next wait(). This collapses the
    // per-fd disable/enable dance the dispatcher performs on every loop
    // iteration (for priority filtering) into one syscall instead of 2*N.
    int addFd(iPollFD* fd) {
        fd->pfd.revents = 0;
        queueChange(fd->pfd.fd, EVFILT_READ,  EV_ADD | ((fd->pfd.events & IX_IO_IN)  ? EV_ENABLE : EV_DISABLE), fd);
        // Skip pre-adding EVFILT_WRITE for null-userdata fds (e.g. a wakeup
        // kqueue/pipe fd) unless IX_IO_OUT is requested, avoiding an EV_ERROR
        // receipt; updateFd() still adds EVFILT_WRITE on demand if enabled later.
        if (decodeUserdata(fd->_private) || (fd->pfd.events & IX_IO_OUT))
            queueChange(fd->pfd.fd, EVFILT_WRITE, EV_ADD | ((fd->pfd.events & IX_IO_OUT) ? EV_ENABLE : EV_DISABLE), fd);
        return 0;
    }

    int removeFd(iPollFD* fd) {
        fd->pfd.revents = 0;

        for (std::vector<iPollFD*>::iterator it = m_active.begin(); it != m_active.end(); ) {
            if (*it == fd) it = m_active.erase(it);
            else ++it;
        }

        // Apply both deletes after earlier changes, before the caller frees fd.
        queueChange(fd->pfd.fd, EVFILT_READ, EV_DELETE, fd);
        queueChange(fd->pfd.fd, EVFILT_WRITE, EV_DELETE, fd);
        return flushChanges();
    }

    int updateFd(iPollFD* fd) {
        queueChange(fd->pfd.fd, EVFILT_READ,  (fd->pfd.events & IX_IO_IN)  ? (EV_ADD | EV_ENABLE) : EV_DISABLE, fd);
        queueChange(fd->pfd.fd, EVFILT_WRITE, (fd->pfd.events & IX_IO_OUT) ? (EV_ADD | EV_ENABLE) : EV_DISABLE, fd);
        return 0;
    }

    int disableFd(iPollFD* fd) {
        queueChange(fd->pfd.fd, EVFILT_READ,  EV_DISABLE, fd);
        queueChange(fd->pfd.fd, EVFILT_WRITE, EV_DISABLE, fd);
        return 0;
    }

    int enableFd(iPollFD* fd) {
        return updateFd(fd);
    }

    int wait(xint64 timeout, ReadyCallback onReady, void* context) {
        // Clear revents only for the fds that actually reported events last
        // round, instead of walking the whole fd set on every wait.
        for (size_t i = 0; i < m_active.size(); ++i)
            m_active[i]->pfd.revents = 0;
        m_active.clear();

        struct timespec ts;
        struct timespec* pts = IX_NULLPTR;
        if (timeout >= 0) {
            ts.tv_sec = timeout / 1000000000;
            ts.tv_nsec = timeout % 1000000000;
            pts = &ts;
        }

        int nfds = 0;
        for (int attempt = 0; attempt < 2; ++attempt) {
            // The eventlist must also have room for any per-change error receipts
            // produced by the queued changelist.
            if (m_events.size() < m_changes.size() + 16)
                m_events.resize(m_changes.size() + 16);

            struct kevent* changes = m_changes.empty() ? IX_NULLPTR : m_changes.data();
            int nchanges = (int)m_changes.size();
            nfds = kevent(m_kqfd, changes, nchanges, m_events.data(), (int)m_events.size(), pts);
            m_changes.clear();
            if (nfds < 0) return -1;

            for (int i = 0; i < nfds; ++i) {
                // EV_ERROR entries are receipts for changelist operations that
                // failed (e.g. enabling a filter on an already-removed fd); they are
                // not I/O conditions. Real socket errors/disconnects arrive as
                // EV_EOF on the read/write filter, handled below.
                if (m_events[i].flags & EV_ERROR)
                    continue;

                iPollFD* fd = (iPollFD*)m_events[i].udata;
                if (!fd) continue;

                if (fd->pfd.revents == 0)
                    m_active.push_back(fd);

                if (EVFILT_READ == m_events[i].filter) {
                    fd->pfd.revents |= IX_IO_IN;
                } else if (EVFILT_WRITE == m_events[i].filter) {
                    fd->pfd.revents |= IX_IO_OUT;
                }

                if (m_events[i].flags & EV_EOF) {
                    fd->pfd.revents |= IX_IO_HUP;
                }
            }

            if (nchanges == 0 || nfds == 0 || !m_active.empty())
                break;
        }

        if (onReady) {
            for (size_t i = 0; i < m_active.size(); ++i) {
                iPollFD* fd = m_active[i];
                onReady(fd, decodeUserdata(fd->_private), context);
            }
        }

        if (nfds >= (int)m_events.size()) {
            m_events.resize(m_events.size() + 4);
        }

        return static_cast<int>(m_active.size());
    }

private:
    void queueChange(int ident, int filter, unsigned int flags, iPollFD* udata) {
        struct kevent kev;
        EV_SET(&kev, ident, filter, flags, 0, 0, udata);
        m_changes.push_back(kev);
    }

    int flushChanges() {
        // Receipts keep a missing filter from aborting later changes, without
        // consuming pending I/O events. Only synchronous removals need them.
        if (m_events.size() < m_changes.size())
            m_events.resize(m_changes.size());
        for (struct kevent& change : m_changes)
            change.flags |= EV_RECEIPT;
        const int count = static_cast<int>(m_changes.size());
        const struct timespec now = { 0, 0 };
        const int ret = kevent(m_kqfd, m_changes.data(), count, m_events.data(), count, &now);
        m_changes.clear();
        return ret < 0 ? -1 : 0;
    }

    int m_kqfd;
    std::vector<struct kevent> m_events;
    std::vector<struct kevent> m_changes;
    std::vector<iPollFD*> m_active;
};
#endif

iPoller::iPoller() : m_impl(new Backend()) {}

iPoller::~iPoller() {
    delete m_impl;
}

int iPoller::addFd(iPollFD* fd, void* userdata) {
    if (IX_NULLPTR != fd->_private)
        return -1;   // already registered for an owner

    fd->_private = encodeUserdata(userdata);
    fd->pfd.revents = 0;
    int ret = m_impl->addFd(fd);
    if (ret < 0)
        fd->_private = IX_NULLPTR;
    return ret;
}

int iPoller::removeFd(iPollFD* fd, void* userdata) {
    if (fd->_private != encodeUserdata(userdata))
        return -1;

    int ret = m_impl->removeFd(fd);
    fd->_private = IX_NULLPTR;
    return ret;
}

int iPoller::updateFd(iPollFD* fd, void* userdata) {
    if (fd->_private != encodeUserdata(userdata))
        return -1;

    return m_impl->updateFd(fd);
}

int iPoller::disableFd(iPollFD* fd) {
    return m_impl->disableFd(fd);
}

int iPoller::enableFd(iPollFD* fd) {
    return m_impl->enableFd(fd);
}

int iPoller::wait(xint64 timeout, ReadyCallback onReady, void* context) {
    return m_impl->wait(timeout, onReady, context);
}

} // namespace iShell
