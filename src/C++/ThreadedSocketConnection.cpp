/****************************************************************************
** Copyright (c) 2001-2014
**
** This file is part of the QuickFIX FIX Engine
**
** This file may be distributed under the terms of the quickfixengine.org
** license as defined by quickfixengine.org and appearing in the file
** LICENSE included in the packaging of this file.
**
** This file is provided AS IS with NO WARRANTY OF ANY KIND, INCLUDING THE
** WARRANTY OF DESIGN, MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE.
**
** See http://www.quickfixengine.org/LICENSE for licensing information.
**
** Contact ask@quickfixengine.org if any conditions of this licensing are
** not clear to you.
**
****************************************************************************/

#include "config.h"

#include <cerrno>
#include <chrono>
#include <optional>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "Session.h"
#include "ThreadedSocketAcceptor.h"
#include "ThreadedSocketConnection.h"
#include "ThreadedSocketInitiator.h"
#include "Utility.h"

namespace FIX
{
ThreadedSocketConnection::ThreadedSocketConnection(socket_handle s, Sessions sessions, Log *pLog, bool queuedWrites,
                                                   bool busyPoll)
    : m_socket(s), m_pLog(pLog), m_sessions(sessions), m_pSession(0), m_disconnect(false),
      m_setupDeadline(::time(0) + SETUP_SECONDS),
      m_wakeFd(queuedWrites && !busyPoll ? ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC) : -1),
      m_queued(queuedWrites && (busyPoll || m_wakeFd >= 0)), m_busyPoll(busyPoll)
{
#if _MSC_VER
    FD_ZERO(&m_fds);
    FD_SET(m_socket, &m_fds);
#endif
    if (queuedWrites && !m_queued && m_pLog)
    {
        m_pLog->onEvent("SocketQueuedWrites=Y, but no eventfd could be made: this connection writes directly");
    }
    startBusyPoll();
}

ThreadedSocketConnection::ThreadedSocketConnection(const SessionID &sessionID, socket_handle s,
                                                   const std::string &address, short port, Log *pLog,
                                                   const std::string &sourceAddress, short sourcePort,
                                                   bool queuedWrites, bool busyPoll)
    : m_socket(s), m_address(address), m_port(port), m_sourceAddress(sourceAddress), m_sourcePort(sourcePort),
      m_pLog(pLog), m_pSession(Session::lookupSession(sessionID)), m_disconnect(false),
      m_wakeFd(queuedWrites && !busyPoll ? ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC) : -1),
      m_queued(queuedWrites && (busyPoll || m_wakeFd >= 0)), m_busyPoll(busyPoll)
{
#if _MSC_VER
    FD_ZERO(&m_fds);
    FD_SET(m_socket, &m_fds);
#endif
    if (queuedWrites && !m_queued)
    {
        Log *log = m_pSession ? m_pSession->getLog() : m_pLog;
        if (log)
        {
            log->onEvent("SocketQueuedWrites=Y, but no eventfd could be made: this connection writes directly");
        }
    }
    startBusyPoll();
    if (m_pSession && !m_pSession->setResponder(this))
    {
        m_pSession = 0; // the initiator then gives this attempt up
    }
}

ThreadedSocketConnection::~ThreadedSocketConnection()
{
    if (m_pSession)
    {
        m_pSession->setResponder(0);
        Session::unregisterSession(m_pSession->getSessionID());
    }
    if (m_wakeFd >= 0)
    {
        ::close(m_wakeFd);
    }
}

bool ThreadedSocketConnection::send(const std::string &msg) { return m_queued ? sendQueued(msg) : sendDirect(msg); }

bool ThreadedSocketConnection::sendDirect(const std::string &msg)
{
    size_t totalSent = 0;
    while (totalSent < msg.length())
    {
        // A signal can interrupt a blocking send() after part of the message has gone, and
        // send() then returns a short count: continue with what remains, not the whole length
        // again from the advanced position, which read past the message onto the wire. One
        // interrupted before anything went returns EINTR and is simply retried.
        const ssize_t sent = socket_send(m_socket, msg.c_str() + totalSent, msg.length() - totalSent);
        if (sent < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        totalSent += static_cast<size_t>(sent);
    }

    return true;
}

bool ThreadedSocketConnection::sendQueued(const std::string &msg)
{
    bool wake;
    {
        std::unique_lock<std::mutex> lock(m_sendMutex);
        if (m_disconnect)
        {
            return false;
        }
        wake = m_sendQueue.empty();
        m_sendQueue.push_back(msg);
        m_sendQueueBytes += msg.size();
        // Past the bound, write the queue down here, as a blocking send does, once no other writer is busy;
        // the connection's thread writes only without blocking, so it gives the role up promptly.
        while (m_sendQueueBytes > SEND_QUEUE_LIMIT && !m_disconnect)
        {
            if (m_writing)
            {
                m_sendSpace.wait(lock,
                                 [this] { return !m_writing || m_sendQueueBytes <= SEND_QUEUE_LIMIT || m_disconnect; });
                continue;
            }
            m_writing = true;
            lock.unlock();
            bool ok = true;
            while (ok)
            {
                {
                    std::lock_guard<std::mutex> check(m_sendMutex);
                    if (m_sendQueueBytes <= SEND_QUEUE_LIMIT || m_disconnect)
                    {
                        break;
                    }
                }
                bool progress = false;
                ok = writeFront(true, progress);
            }
            lock.lock();
            m_writing = false;
            m_sendSpace.notify_all();
            if (!ok)
            {
                return false;
            }
        }
    }
    if (wake && !m_busyPoll)
    {
        // Only an empty queue needs a wake: otherwise the thread is writing it and drains it to empty. A spinning
        // thread looks at the queue on every turn.
        const eventfd_t one = 1;
        ::eventfd_write(m_wakeFd, one);
    }
    return true;
}

// SO_BUSY_POLL asks the kernel to poll the device queue for the reads that follow; on loopback it changes
// nothing, on a NIC that supports it it is the point. Best effort: an unprivileged process may be refused a
// value above net.core.busy_read, and the spin works without it.
void ThreadedSocketConnection::startBusyPoll()
{
    if (!m_busyPoll)
    {
        return;
    }
    const int microseconds = 50;
    if (::setsockopt(m_socket, SOL_SOCKET, SO_BUSY_POLL, &microseconds, sizeof(microseconds)) != 0)
    {
        Log *log = m_pSession ? m_pSession->getLog() : m_pLog;
        if (log)
        {
            log->onEvent("SocketBusyPoll=Y: SO_BUSY_POLL was refused; spinning without it");
        }
    }
}

void ThreadedSocketConnection::startQueuedWrites()
{
    if (m_queued)
    {
        socket_setnonblock(m_socket);
    }
}

// On this connection's thread: writes queued messages until the queue is empty or the socket would block,
// unless a sender holds the writer's role. Returns false if the socket failed.
bool ThreadedSocketConnection::writeQueued()
{
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        if (m_writing)
        {
            return true;
        }
        m_writing = true;
    }
    bool ok = true;
    bool more = true;
    while (ok && more)
    {
        {
            std::lock_guard<std::mutex> lock(m_sendMutex);
            more = !m_sendQueue.empty() && !m_disconnect;
        }
        if (more)
        {
            bool progress = false;
            ok = writeFront(false, progress);
            more = ok && progress; // no progress: the socket is full, come back on the next poll or turn
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_writing = false;
    }
    m_sendSpace.notify_all();
    return ok;
}

// The writer's role is held. Writes what remains of the front message, or as much as the socket takes;
// with wait, polls for room until it is written. Returns false if the socket failed.
bool ThreadedSocketConnection::writeFront(bool wait, bool &progress, time_t deadline)
{
    progress = false;
    const std::string *front;
    std::size_t offset;
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        if (m_sendQueue.empty() || m_disconnect)
        {
            return !m_disconnect;
        }
        front = &m_sendQueue.front();
        offset = m_sendOffset;
    }
    while (offset < front->length())
    {
        const ssize_t sent = socket_send(m_socket, front->c_str() + offset, front->length() - offset);
        if (sent < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK)
            {
                return false;
            }
            if (!wait)
            {
                break;
            }
            if (deadline && ::time(0) > deadline)
            {
                break;
            }
            struct pollfd pfd = {m_socket, POLLOUT, 0};
            if (::poll(&pfd, 1, 1000) < 0 && errno != EINTR)
            {
                return false;
            }
            if (m_disconnect)
            {
                return false;
            }
            continue;
        }
        offset += static_cast<std::size_t>(sent);
        progress = true;
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_sendOffset = offset;
    }
    if (offset == front->length())
    {
        {
            std::lock_guard<std::mutex> lock(m_sendMutex);
            m_sendQueueBytes -= front->length();
            m_sendQueue.pop_front();
            m_sendOffset = 0;
        }
        m_sendSpace.notify_all();
    }
    return true;
}

bool ThreadedSocketConnection::connect()
{
    // The source is bound here, on the connection's thread, as resolving a name may block. One that cannot be resolved,
    // bound, or connected from fails the attempt, with the reason in the session's log: going on after a failed bind
    // connected from wherever the system chose (#245).
    const bool sourced = !m_sourceAddress.empty() || m_sourcePort != 0;
    std::string failure = sourced ? socket_bindSource(m_socket, m_sourceAddress, m_sourcePort) : "";
    if (failure.empty())
    {
        if (socket_connect(getSocket(), m_address.c_str(), m_port, m_pSession ? m_pSession->getLogonTimeout() : 10) >=
            0)
        {
            return true;
        }
        if (errno == ETIMEDOUT)
        {
            failure = "Timed out waiting for the connection";
        }
        else if (sourced)
        {
            failure = socket_sourceConnectError(m_sourceAddress, m_sourcePort);
        }
    }
    Log *log = m_pSession ? m_pSession->getLog() : m_pLog;
    if (!failure.empty() && log)
    {
        log->onEvent(failure);
    }
    return false;
}

void ThreadedSocketConnection::disconnect()
{
    // Any thread can get here -- Session::disconnect() through the responder, or
    // a transport's onStop -- while this connection's own thread polls the
    // socket. Shutting it down wakes that thread. Closing it would free the
    // number for reuse while the reader still used it, and the reader's failure
    // path would close it again (#28): the transport closes it, once, when it
    // retires the connection's thread.
    if (!m_queued)
    {
        m_disconnect = true;
        ::shutdown(m_socket, SHUT_RDWR);
        return;
    }

    // What was sent before the disconnect goes first -- a Logout's reply, say, which the session sends and
    // then disconnects -- as it does when every send writes at once. Take the writer's role and flush, for at
    // most FLUSH_SECONDS: a peer that has stopped reading cannot hold this. If another writer has the role --
    // this connection's thread between two polls, or a sender past the bound -- wait for it within the same
    // deadline, then flush what it left. Never giving up the queue to that window is the point: a sender
    // past the bound gives the role up after each message, and the connection's thread never blocks in a
    // write, but one past the bound on a peer that has stopped reading holds it until the deadline. Waiting
    // cannot deadlock: no writer takes the session's lock, and nothing that holds the role calls here.
    const time_t deadline = ::time(0) + FLUSH_SECONDS;
    bool flush = false;
    {
        std::unique_lock<std::mutex> lock(m_sendMutex);
        while (!m_disconnect && m_writing && ::time(0) <= deadline)
        {
            m_sendSpace.wait_for(lock, std::chrono::milliseconds(100));
        }
        if (!m_disconnect && !m_writing && !m_sendQueue.empty())
        {
            m_writing = true;
            flush = true;
        }
    }
    if (flush)
    {
        bool ok = true;
        bool progress = true;
        for (;;)
        {
            {
                std::lock_guard<std::mutex> lock(m_sendMutex);
                if (m_sendQueue.empty() || m_disconnect)
                {
                    break;
                }
            }
            if (!ok || !progress || ::time(0) > deadline)
            {
                break;
            }
            ok = writeFront(true, progress, deadline);
        }
    }
    // Senders waiting for queue space give up; what is still queued is freed with the connection, since
    // this connection's thread may be writing the front of it.
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_disconnect = true;
        if (flush)
        {
            m_writing = false;
        }
    }
    m_sendSpace.notify_all();
    ::shutdown(m_socket, SHUT_RDWR);
}

bool ThreadedSocketConnection::setupExpired()
{
    if (m_setupDeadline == 0)
    {
        return false;
    }
    if (m_pSession && m_pSession->receivedLogon())
    {
        m_setupDeadline = 0; // set up; from here on the session times itself
        return false;
    }
    if (::time(0) <= m_setupDeadline)
    {
        return false;
    }

    // Accepted, but not logged on in time: whether it sent nothing, an incomplete
    // message, or only messages that drew a reject, the connection and the
    // session it bound are freed for the counterparty.
    if (m_pSession)
    {
        m_pSession->getLog()->onEvent("Timed out a connection that did not log on");
        m_pSession->disconnect();
    }
    else
    {
        if (m_pLog)
        {
            m_pLog->onEvent("Timed out a connection that did not log on");
        }
        disconnect();
    }
    return true;
}

void ThreadedSocketConnection::pollDirect()
{
#if _MSC_VER
    struct timeval timeout = {1, 0};
    fd_set readset = m_fds;
#else
    int timeout = 1000; // 1000ms = 1 second
    struct pollfd pfd = {m_socket, POLLIN | POLLPRI, 0};
#endif

    // Wait for input (1 second timeout)
#if _MSC_VER
    int result = select(0, &readset, 0, 0, &timeout);
#else
    int result = poll(&pfd, 1, timeout);
#endif

    if (result > 0) // Something to read
    {
        // We can read without blocking
        ssize_t size = socket_recv(m_socket, m_buffer, sizeof(m_buffer));
        if (size <= 0)
        {
            // A signal handled while the read waited read nothing; it is not a socket error.
            if (size < 0 && errno == EINTR)
            {
                return;
            }
            throw SocketRecvFailed(size);
        }
        m_parser.addToStream(m_buffer, size);
    }
    else if (result == 0 || errno == EINTR) // Timeout, or a signal handled on this thread
    {
        // poll() is not restarted after a signal handler, SA_RESTART or not, and an interrupted wait is no socket
        // error: taken for one, every signal landing on this thread ended the connection (#238). The session's timer
        // runs as when the wait times out. Before logon, or while the peer sends nothing, nothing else runs it, and
        // signals arriving once a second or more often would keep the wait from ever timing out.
        if (m_pSession)
        {
            m_pSession->next(UtcTimeStamp::now());
        }
    }
    else // Error
    {
        throw SocketRecvFailed(result);
    }
}

// One turn of the spin (SocketBusyPoll=Y): what is queued with SocketQueuedWrites=Y, a read that does not wait, then
// the session's timer if a new second has begun. Without queued writes the socket stays blocking, for the senders'
// direct writes; only this read is MSG_DONTWAIT. A disconnect's shutdown() makes it return 0, which ends the connection
// as a failed read always has. The write comes first so that what the last turn's input drew is not behind another
// read; the look takes no lock because senders would queue behind a thread doing nothing else, and a value it misses
// is seen on the next turn.
void ThreadedSocketConnection::pollBusy()
{
    if (m_queued && m_sendQueueBytes.load(std::memory_order_relaxed) != 0 && !writeQueued())
    {
        throw SocketRecvFailed(-1);
    }

    const ssize_t size = ::recv(m_socket, m_buffer, sizeof(m_buffer), MSG_DONTWAIT);
    if (size > 0)
    {
        m_parser.addToStream(m_buffer, size);
    }
    else if (size == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
    {
        throw SocketRecvFailed(size);
    }

    const time_t second = ::time(0);
    if (m_pSession && second != m_lastTimerSweep)
    {
        m_lastTimerSweep = second;
        m_pSession->next(UtcTimeStamp::now());
    }
}

void ThreadedSocketConnection::pollQueued()
{
    bool queued;
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        queued = !m_sendQueue.empty();
    }
    struct pollfd pfds[2] = {{m_socket, static_cast<short>(POLLIN | POLLPRI | (queued ? POLLOUT : 0)), 0},
                             {m_wakeFd, POLLIN, 0}};

    // Wait for input, for room to write what is queued, or for a wake from send() (1 second timeout)
    const int result = poll(pfds, 2, 1000);

    if (result > 0)
    {
        if (pfds[1].revents & POLLIN)
        {
            eventfd_t count;
            ::eventfd_read(m_wakeFd, &count);
        }
        if (pfds[0].revents & (POLLIN | POLLPRI | POLLHUP | POLLERR))
        {
            const ssize_t size = socket_recv(m_socket, m_buffer, sizeof(m_buffer));
            if (size > 0)
            {
                m_parser.addToStream(m_buffer, size);
            }
            else if (!(size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)))
            {
                throw SocketRecvFailed(size);
            }
        }
    }
    else if (result < 0 && errno != EINTR) // Error
    {
        throw SocketRecvFailed(result);
    }

    if (!writeQueued())
    {
        throw SocketRecvFailed(-1);
    }

    // The session's timer runs once a wall-clock second, whether or not the poll timed out: wakes from
    // send() could otherwise keep it from ever timing out.
    const time_t second = ::time(0);
    if (m_pSession && second != m_lastTimerSweep)
    {
        m_lastTimerSweep = second;
        m_pSession->next(UtcTimeStamp::now());
    }
}

bool ThreadedSocketConnection::read()
{
    if (setupExpired())
    {
        return false;
    }

    try
    {
        if (m_busyPoll)
        {
            pollBusy();
        }
        else if (m_queued)
        {
            pollQueued();
        }
        else
        {
            pollDirect();
        }

        processStream();
        return true;
    }
    catch (SocketRecvFailed &e)
    {
        if (m_disconnect)
        {
            endDisconnected();
            return false;
        }

        if (m_pSession)
        {
            m_pSession->getLog()->onEvent(e.what());
            m_pSession->disconnect();
        }
        else
        {
            disconnect();
        }

        return false;
    }
    catch (MessageParseError &e)
    {
        if (m_disconnect)
        {
            endDisconnected();
            return false;
        }

        if (m_pSession)
        {
            m_pSession->getLog()->onEvent(e.what());
            m_pSession->disconnect();
        }
        else
        {
            disconnect();
        }

        return false;
    }
}

bool ThreadedSocketConnection::readMessage(std::string &msg) EXCEPT(SocketRecvFailed)
{
    try
    {
        return m_parser.readFixMessage(msg);
    }
    catch (MessageParseError &)
    {
    }
    return true;
}

void ThreadedSocketConnection::processStream()
{
    // What was read with a message that disconnected this connection -- the counterparty's Logout, say -- is no longer
    // for any session here: handed on, a Logon among it logged a session on with no connection (#300).
    std::string msg;
    while (!m_disconnect && readMessage(msg))
    {
        if (!m_pSession)
        {
            if (!setSession(msg))
            {
                disconnect();
                continue;
            }
        }
        try
        {
            m_pSession->next(msg, UtcTimeStamp::now());
        }
        catch (InvalidMessage &)
        {
            if (!m_pSession->isLoggedOn())
            {
                disconnect();
                return;
            }
        }
    }
}

// This connection was disconnected -- by its session, by another thread through the session, or by itself -- and
// its thread is ending. The session answers through it no longer, so a session still logged on here logged on while
// the disconnect was being made: a Logon its own callbacks answered by disconnecting, or one that another thread's
// disconnect raced. Nothing else would log it out: the connection's teardown only clears the responder and
// unregisters the session (#300).
void ThreadedSocketConnection::endDisconnected()
{
    if (m_pSession && (m_pSession->receivedLogon() || m_pSession->sentLogon()))
    {
        m_pSession->disconnect();
    }
}

namespace
{
// The session a connection's first message names, as Session::lookupSession(message, true) reads it: the message's
// BeginString, with its SenderCompID and TargetCompID swapped.
std::optional<SessionID> namedSessionID(const std::string &message)
{
    Message parsed;
    if (!parsed.setStringHeader(message))
    {
        return std::nullopt;
    }
    try
    {
        const Header &header = parsed.getHeader();
        const std::string &beginString = FIELD_GET_REF(header, BeginString);
        const std::string &senderCompID = FIELD_GET_REF(header, SenderCompID);
        const std::string &targetCompID = FIELD_GET_REF(header, TargetCompID);
        return SessionID(beginString, targetCompID, senderCompID);
    }
    catch (FieldNotFound &)
    {
        return std::nullopt;
    }
}
} // namespace

bool ThreadedSocketConnection::setSession(const std::string &msg)
{
    const std::optional<SessionID> named = namedSessionID(msg);
    // Whether this connection may serve the session is settled before the session is taken, and before it is read: a
    // session it may not serve can belong to another owner, which may be destroying it meanwhile.
    Session *pSession = named && m_sessions.find(*named) != m_sessions.end() ? Session::lookupSession(*named) : nullptr;
    if (!pSession)
    {
        if (m_pLog)
        {
            m_pLog->onEvent("Session not found for incoming message: " + msg);
            m_pLog->onIncoming(msg);
        }
        return false;
    }

    const SessionID &sessionID = *named;
    std::string remote_address;
    if (pSession->isAcceptor())
    {
        remote_address = socket_peername(m_socket);
        if (!pSession->getAllowedRemoteAddresses().empty() && !pSession->inAllowedRemoteAddresses(remote_address))
        {
            pSession->getLog()->onEvent("Deny connections to the acceptor from " + remote_address);
            return false;
        }
    }

    // see if the session frees up within 5 seconds
    for (int i = 1; i <= 5; i++)
    {
        if (!Session::isSessionRegistered(sessionID))
        {
            m_pSession = Session::registerSession(sessionID);
        }
        if (m_pSession)
        {
            break;
        }
        process_sleep(1);
    }

    if (!m_pSession)
    {
        return false;
    }

    if (m_pSession->isAcceptor())
    {
        m_pSession->getLog()->onEvent("Allows connections to the acceptor from " + remote_address);
    }
    if (!m_pSession->setResponder(this))
    {
        Session::unregisterSession(sessionID);
        m_pSession = 0;
        return false;
    }
    return true;
}

} // namespace FIX
