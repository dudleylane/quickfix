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

#include "PortSetting.h"
#include "Session.h"
#include "Settings.h"
#include "ThreadedSocketAcceptor.h"
#include "Utility.h"
#include "scope_guard.hpp"

#include <vector>

namespace FIX
{
namespace
{
// #255: set on a thread of this transport whose own stop() -- made from a callback it runs -- left it running, its
// entry kept in m_threads. As it ends it takes itself out of the stopped transport, unless a later stop() has taken
// the entry to join it; any other thread of a stopped transport leaves its entry to the stop() that joins it.
thread_local bool t_leftByOwnStop = false;
} // namespace

ThreadedSocketAcceptor::ThreadedSocketAcceptor(Application &application, MessageStoreFactory &factory,
                                               const SessionSettings &settings) EXCEPT(ConfigError)
    : Acceptor(application, factory, settings)
{
    socket_init();
}

ThreadedSocketAcceptor::ThreadedSocketAcceptor(Application &application, MessageStoreFactory &factory,
                                               const SessionSettings &settings, LogFactory &logFactory)
    EXCEPT(ConfigError)
    : Acceptor(application, factory, settings, logFactory)
{
    socket_init();
}

ThreadedSocketAcceptor::~ThreadedSocketAcceptor() { socket_term(); }

void ThreadedSocketAcceptor::onConfigure(const SessionSettings &sessionSettings) EXCEPT(ConfigError)
{
    for (const SessionID &sessionID : sessionSettings.getSessions())
    {
        const Dictionary &settings = sessionSettings.get(sessionID);
        getPortSetting(settings, SOCKET_ACCEPT_PORT, true);
        if (settings.has(SOCKET_REUSE_ADDRESS))
        {
            settings.getBool(SOCKET_REUSE_ADDRESS);
        }
    }
    checkSocketOptionsPerPort(sessionSettings);
}

void ThreadedSocketAcceptor::onInitialize(const SessionSettings &sessionSettings) EXCEPT(RuntimeError)
{
    uint16_t port = 0;
    std::set<int> ports;

    // The listeners this call has filed in m_sockets. A port that fails to bind, or anything else thrown before the
    // loop ends, releases them, as the reactor acceptors release a partly bound server (#212, #60): left filed, they
    // stayed bound with no accept thread until a stop(), and a retried start() or block() failed on the first of them;
    // destroyed without a stop(), the acceptor kept them bound until the process exited (#247). Nothing else releases
    // them now: the failure leaves the acceptor stopped, and a stop() then has nothing to tear down (#252). Only those
    // still filed are closed: a stop() made during a first poll(), whose initialization it does not wait for (#253),
    // takes m_sockets and closes them itself. Never the rest of m_sockets: those would be a running acceptor's
    // listeners, in use by their threads, which another start() reached here until #252 refused it.
    std::vector<socket_handle> filed;
    auto release = sg::make_scope_guard(
        [this, &filed]()
        {
            Locker l(m_mutex);
            for (const socket_handle socket : filed)
            {
                if (m_sockets.erase(socket))
                {
                    m_socketToPort.erase(socket);
                    socket_close(socket);
                }
            }
        });

    for (const SessionID &sessionID : sessionSettings.getSessions())
    {
        const Dictionary &settings = sessionSettings.get(sessionID);
        port = getPortSetting(settings, SOCKET_ACCEPT_PORT, true);

        m_portToSessions[port].insert(sessionID);

        if (ports.find(port) != ports.end())
        {
            continue;
        }
        ports.insert(port);

        const bool reuseAddress = settings.has(SOCKET_REUSE_ADDRESS) ? settings.getBool(SOCKET_REUSE_ADDRESS) : true;

        const bool noDelay = getSocketNoDelay(settings);

        const int sendBufSize = getSocketBufferSize(settings, SOCKET_SEND_BUFFER_SIZE);

        const int rcvBufSize = getSocketBufferSize(settings, SOCKET_RECEIVE_BUFFER_SIZE);

        socket_handle socket = socket_createAcceptor(port, reuseAddress);
        if (socket == INVALID_SOCKET_HANDLE)
        {
            SocketException e;
            socket_close(socket);
            throw RuntimeError("Unable to create, bind, or listen to port " + IntConvertor::convert(port) + " (" +
                               e.what() + ")");
        }
        if (noDelay)
        {
            socket_setsockopt(socket, TCP_NODELAY);
        }
        if (sendBufSize)
        {
            socket_setsockopt(socket, SO_SNDBUF, sendBufSize);
        }
        if (rcvBufSize)
        {
            socket_setsockopt(socket, SO_RCVBUF, rcvBufSize);
        }

        // onInitialize runs on block()'s own thread (the Ruby binding drives it that way, #206), so a
        // stop() from another thread can run onStop() before this bind. Take m_mutex, which onStop() and
        // onStart() also hold, so the write no longer races them; and if stop() has already run, close this
        // listener rather than insert it -- onStop() swapped m_sockets before it existed and onStart() will
        // skip it, so nothing else would ever close it, and the port would stay bound until exit (#211).
        {
            Locker l(m_mutex);
            if (isStopped())
            {
                socket_close(socket);
                continue;
            }
            m_socketToPort[socket] = port;
            m_sockets.insert(socket);
            filed.push_back(socket);
        }
    }
    release.dismiss();
}

void ThreadedSocketAcceptor::onStart()
{
    Sockets sockets;
    {
        Locker l(m_mutex);
        sockets = m_sockets;
    }
    for (const Sockets::value_type &socket : sockets)
    {
        Locker l(m_mutex);
        // This runs on start()'s own thread, so stop() can come first. It sets m_stop
        // before onStop() takes m_threads under this lock, and a thread made after that
        // would never be joined and would outlive the acceptor (#113).
        if (isStopped())
        {
            return;
        }
        int port = m_socketToPort[socket];
        AcceptorThreadInfo *info = new AcceptorThreadInfo(this, socket, port);
        thread_id thread;
        thread_spawn(&socketAcceptorThread, info, thread);
        addThread(socket, thread);
    }
}

bool ThreadedSocketAcceptor::onPoll() { return false; }

void ThreadedSocketAcceptor::onStop()
{
    SocketToThread threads;
    SocketToThread::iterator i;
    Sockets listeners;
    bool leftCaller = false;

    {
        Locker l(m_mutex);

        time_t start = 0;
        time_t now = 0;

        ::time(&start);
        while (isLoggedOn())
        {
            if (::time(&now) - 5 >= start)
            {
                break;
            }
        }

        threads = m_threads;
        m_threads.clear();
        // The listeners go with this run: onInitialize makes new ones for the next start(),
        // and a closed number left here would get an accept thread on whatever reused it,
        // and be closed again by the next stop() (#113).
        listeners.swap(m_sockets);
        m_socketToPort.clear();
        // Made on one of this acceptor's own threads, from a callback it runs (#255): that thread cannot join itself,
        // and runs on with its socket -- in the callback, then in its loop. Its entry stays, for a later stop() to
        // join, or for the thread to take out as it ends.
        for (const SocketToThread::value_type &entry : threads)
        {
            if (thread_is_self(entry.second))
            {
                m_threads.insert(entry);
                leftCaller = true;
            }
        }
    }
    if (leftCaller)
    {
        t_leftByOwnStop = true;
        setConnectionThreadLeftByStop();
    }

    // Each thread's socket is closed here only after the thread has been joined.
    // Shutting it down is what wakes the thread, from accept() or poll(); closing
    // it first would free the number while the thread still used it, and a
    // connection thread's failure path would close it again (#28).
    for (i = threads.begin(); i != threads.end(); ++i)
    {
        ::shutdown(i->first, SHUT_RDWR);
    }
    for (i = threads.begin(); i != threads.end(); ++i)
    {
        if (thread_is_self(i->second))
        {
            // Left running above. Shut down with the rest, so that its loop ends once the callback returns; its
            // socket is closed when the thread is retired.
            continue;
        }
        thread_join(i->second);
        socket_close(i->first);
    }
    // A listener stop() reached before its accept thread was made has no thread to close it.
    for (const Sockets::value_type &listener : listeners)
    {
        if (threads.find(listener) == threads.end())
        {
            socket_close(listener);
        }
    }
}

void ThreadedSocketAcceptor::addThread(socket_handle s, thread_id t)
{
    Locker l(m_mutex);

    m_threads[s] = t;
}

void ThreadedSocketAcceptor::removeThread(socket_handle s)
{
    Locker l(m_mutex);
    SocketToThread::iterator i = m_threads.find(s);
    if (i != m_threads.end())
    {
        thread_detach(i->second);
        m_threads.erase(i);

        // The socket is retired with its thread, under the same lock: m_threads
        // is keyed by the fd number, which is free for reuse once it is closed,
        // so erasing the entry first means no new socket can collide with it.
        socket_close(s);
    }
}

THREAD_PROC ThreadedSocketAcceptor::socketAcceptorThread(void *p)
{
    AcceptorThreadInfo *info = reinterpret_cast<AcceptorThreadInfo *>(p);

    ThreadedSocketAcceptor *pAcceptor = info->m_pAcceptor;
    socket_handle s = info->m_socket;
    TransportThread own(static_cast<const Acceptor *>(pAcceptor)); // stop() must not wait on this thread (#174)
    int port = info->m_port;
    delete info;

    // An accepted socket inherits TCP_NODELAY and the buffer sizes from the listener, which
    // onInitialize set. Copying them on with getsockopt and setsockopt doubled each buffer -- Linux
    // reports twice the size set -- and, with no size configured, fixed the kernel's default size,
    // which turns off its buffer autotuning (#170).
    while (!pAcceptor->isStopped())
    {
        socket_handle socket = socket_accept(s);
        if (socket == INVALID_SOCKET_HANDLE)
        {
            if (pAcceptor->isStopped())
            {
                break; // stop() closed the listener to wake this accept
            }
            // A transient accept() failure -- the process's descriptor limit, say -- must not end
            // the accept loop and leave the acceptor silently deaf. Log it and keep listening,
            // backing off so a persistent failure does not spin the thread; the reactor acceptor
            // likewise continues past a failed accept.
            if (pAcceptor->getLog())
            {
                std::stringstream stream;
                stream << "accept() failed on port " << port << "; still listening";
                pAcceptor->getLog()->onEvent(stream.str());
            }
            process_sleep(1);
            continue;
        }

        // MaxPendingConnections: past the limit a new connection is refused at once,
        // so connections that never log on cannot exhaust threads and descriptors.
        // Logged-on sessions do not count against it.
        const int maxPending = pAcceptor->getMaxPendingConnections();
        if (maxPending > 0 && pAcceptor->m_pendingConnections.load() >= maxPending)
        {
            if (pAcceptor->getLog())
            {
                pAcceptor->getLog()->onEvent("Refused a connection from " + std::string(socket_peername(socket)) +
                                             ": " + std::to_string(maxPending) + " connections are waiting to log on");
            }
            socket_close(socket);
            continue;
        }

        Sessions sessions = pAcceptor->m_portToSessions[port];

        // SocketQueuedWrites and SocketBusyPoll are per port, like the other socket options: every session on
        // it has the same.
        const Dictionary *settings = sessions.empty() ? 0 : pAcceptor->getSessionSettings(*sessions.begin());
        ThreadedSocketConnection *pConnection = new ThreadedSocketConnection(
            socket, sessions, pAcceptor->getLog(), settings && getSocketQueuedWrites(*settings),
            settings && getSocketBusyPoll(*settings));

        ConnectionThreadInfo *info = new ConnectionThreadInfo(pAcceptor, pConnection);

        {
            Locker l(pAcceptor->m_mutex);

            std::stringstream stream;
            stream << "Accepted connection from " << socket_peername(socket) << " on port " << port;

            if (pAcceptor->getLog())
            {
                pAcceptor->getLog()->onEvent(stream.str());
            }

            // stop() sets the stopped flag before onStop() snapshots m_threads under this
            // mutex, and it joins only that snapshot. A connection accepted as stop() begins
            // would be spawned after the snapshot -- never joined, its socket never closed
            // -- so it is closed here instead, and accepting ends.
            if (pAcceptor->isStopped())
            {
                delete info;
                delete pConnection;
                socket_close(socket);
                break;
            }

            thread_id thread;
            ++pAcceptor->m_pendingConnections; // the connection thread gives it back
            if (!thread_spawn(&socketConnectionThread, info, thread))
            {
                --pAcceptor->m_pendingConnections;
                delete info;
                delete pConnection;
                socket_close(socket);
            }
            else
            {
                pAcceptor->addThread(socket, thread);
            }
        }
    }

    // Stopped, the entry is the joining stop()'s -- unless this thread's own stop() left it running (#255).
    if (!pAcceptor->isStopped() || t_leftByOwnStop)
    {
        pAcceptor->removeThread(s);
    }

    return 0;
}

THREAD_PROC ThreadedSocketAcceptor::socketConnectionThread(void *p)
{
    ConnectionThreadInfo *info = reinterpret_cast<ConnectionThreadInfo *>(p);

    ThreadedSocketAcceptor *pAcceptor = info->m_pAcceptor;
    ThreadedSocketConnection *pConnection = info->m_pConnection;
    TransportThread own(static_cast<const Acceptor *>(pAcceptor)); // stop() must not wait on this thread (#174)
    delete info;

    socket_handle socket = pConnection->getSocket();
    pConnection->startQueuedWrites();

    bool pending = true;
    bool pinned = false;
    while (pConnection->read())
    {
        // The session, and so its SocketThreadAffinity, is known once the first message has bound one.
        if (!pinned && pConnection->getSession())
        {
            pinned = true;
            if (const Dictionary *settings = pAcceptor->getSessionSettings(pConnection->getSession()->getSessionID()))
            {
                pinThisThread(*settings, pConnection->getSession()->getLog());
            }
        }
        if (pending && pConnection->getSession() && pConnection->getSession()->receivedLogon())
        {
            pending = false;
            --pAcceptor->m_pendingConnections;
        }
    }
    if (pending)
    {
        --pAcceptor->m_pendingConnections;
    }
    delete pConnection;
    // Stopped, the entry is the joining stop()'s -- unless this thread's own stop() left it running (#255).
    if (!pAcceptor->isStopped() || t_leftByOwnStop)
    {
        pAcceptor->removeThread(socket);
    }
    return 0;
}
} // namespace FIX
