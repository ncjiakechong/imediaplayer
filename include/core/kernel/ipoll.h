/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ipoll.h
/// @brief   defines a cross-platform polling mechanism for monitoring file descriptors for I/O events
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IPOLL_H
#define IPOLL_H

#include <stdint.h>
#include <poll.h>
#include <core/global/iglobal.h>

namespace iShell {

typedef enum /*< flags >*/
{
    /* Event types that can be polled for.  These bits may be set in `events'
       to indicate the interesting event types; they will appear in `revents'
       to indicate the status of the file descriptor.  */
    IX_IO_IN  = POLLIN,      /* There is data to read.  */
    IX_IO_PRI = POLLPRI,     /* There is urgent data to read.  */
    IX_IO_OUT = POLLOUT,     /* Writing now will not block.  */

    /* Event types always implicitly polled for.  These bits need not be set in
       `events', but they will appear in `revents' to indicate the status of
       the file descriptor.  */
    IX_IO_ERR = POLLERR,     /* Error condition.  */
    IX_IO_HUP = POLLHUP,     /* Hung up.  */
    IX_IO_NVAL = POLLNVAL    /* Invalid polling request.  */
} iIOCondition;

/// A file descriptor watched by an iPoller, held by its owner (usually as a member of an event source).
/// Once registered, the record's address is what the kernel hands back, so it cannot be copied and must stay
/// alive until it is removed. Remove it before closing pfd.fd: the number may otherwise be reused meanwhile.
struct iPollFD
{
    iPollFD() : _private(IX_NULLPTR) { pfd.fd = -1; pfd.events = 0; pfd.revents = 0; }

    struct pollfd pfd;   ///< fd/events are set by the holder; revents is written by iPoller

private:
    void* _private;      ///< userdata given to iPoller::addFd(), handed back by iPoller::wait()

    friend class iPoller;
    IX_DISABLE_COPY(iPollFD)
};

class iPoller {
public:
    /// Called inside wait() once per ready fd, after its revents has been written (read and write merged).
    /// It may only record what it needs: running event source code or calling into this poller is not allowed.
    typedef void (*ReadyCallback)(iPollFD* fd, void* userdata, void* context);

    iPoller();
    ~iPoller();

    /// Register/Modify/Remove file descriptor.
    /// userdata is handed back by wait(); updateFd() and removeFd() refuse a different one.
    int addFd(iPollFD* fd, void* userdata);
    int removeFd(iPollFD* fd, void* userdata);
    int updateFd(iPollFD* fd, void* userdata);

    // Disable/Enable file descriptor for priority-based filtering
    int disableFd(iPollFD* fd);
    int enableFd(iPollFD* fd);

    /// Waits up to timeout nanoseconds (-1 waits forever) and reports every ready fd to onReady.
    /// The fds reported by the previous wait() get their revents reset first, so an fd that went idle reads 0.
    /// Returns the number of ready fds, or -1 on error.
    int wait(xint64 timeout, ReadyCallback onReady, void* context);

private:
    class Backend;      // platform implementation in ipoll.cpp; being nested it shares iPoller's access to iPollFD
    Backend* m_impl;

    IX_DISABLE_COPY(iPoller)
};

} // namespace iShell

#endif // IPOLL_H
