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
#include "ThreadedSocketInitiator.h"

namespace FIX
{
namespace
{
// #255: set on a thread of this transport whose own stop() -- made from a callback it runs -- left it running, its
// entry kept in m_threads. As it ends it takes itself out of the stopped transport, unless a later stop() has taken
// the entry to join it; any other thread of a stopped transport leaves its entry to the stop() that joins it.
thread_local bool t_leftByOwnStop = false;
} // namespace

ThreadedSocketInitiator::ThreadedSocketInitiator(Application &application, MessageStoreFactory &factory,
                                                 const SessionSettings &settings) EXCEPT(ConfigError)
    : Initiator(application, factory, settings), m_lastConnect(0), m_reconnectInterval(30), m_noDelay(false),
      m_sendBufSize(0), m_rcvBufSize(0)
{
    socket_init();
}

ThreadedSocketInitiator::ThreadedSocketInitiator(Application &application, MessageStoreFactory &factory,
                                                 const SessionSettings &settings, LogFactory &logFactory)
    EXCEPT(ConfigError)
    : Initiator(application, factory, settings, logFactory), m_lastConnect(0), m_reconnectInterval(30),
      m_noDelay(false), m_sendBufSize(0), m_rcvBufSize(0)
{
    socket_init();
}

ThreadedSocketInitiator::~ThreadedSocketInitiator() { socket_term(); }

void ThreadedSocketInitiator::onConfigure(const SessionSettings &s) EXCEPT(ConfigError)
{
    // The socket options and the hosts are read from each session's settings when it connects (#150, #170, #365);
    // check every value now.
    for (const SessionID &sessionID : s.getSessions())
    {
        const Dictionary &settings = s.get(sessionID);
        HostDetailsProvider::check(sessionID, settings);
        getSocketNoDelay(settings);
        getSocketBufferSize(settings, SOCKET_SEND_BUFFER_SIZE);
        getSocketBufferSize(settings, SOCKET_RECEIVE_BUFFER_SIZE);
        getSocketQueuedWrites(settings);
        getSocketBusyPoll(settings);
        getSocketThreadAffinity(settings);
    }
}

void ThreadedSocketInitiator::onInitialize(const SessionSettings &s) EXCEPT(RuntimeError) {}

void ThreadedSocketInitiator::onStart()
{
    while (!isStopped())
    {
        // connect() starts only the sessions whose own ReconnectInterval has passed (#125). Not under m_mutex, which
        // each connection thread takes as it starts and as it ends: a stop() made from one of connect()'s callbacks is
        // made once connect() is done, and joins them (#264). A stop() from another thread that comes between the
        // loop's check and a thread's spawn is met where doConnect() spawns it (#113).
        connect();
        if (isStopped())
        {
            break;
        }

        process_sleep(1);
    }
}

bool ThreadedSocketInitiator::onPoll()
{
    // Each session runs on a thread of its own, so a poll() has no event loop to run. It reconnects instead, as
    // onStart()'s loop does (#280): the same connect() pass, which starts only the sessions whose own
    // ReconnectInterval has passed (#125), and as often, once a wall-clock second. Before, only the first poll()
    // connected anything, and a session whose attempt failed, or whose connection dropped, stayed down. Once a second,
    // not on every call: a ReconnectInterval of 0 spaces nothing in connect(), and a pass costs many times the rest of
    // a poll(). Not once stopped: a poll() never undoes a stop() (#235). Still false, there being nothing else for a
    // poll() to run.
    const time_t second = ::time(0);
    if (second != m_lastConnect && !isStopped())
    {
        m_lastConnect = second;
        connect();
    }
    return false;
}

void ThreadedSocketInitiator::onStop()
{
    SocketToThread threads;
    SocketToThread::iterator i;
    bool leftCaller = false;

    // The logouts are waited for before m_mutex is taken: isLoggedOn() takes the initiator's lock, which connect()
    // holds when doConnect() takes this one (#264).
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

    {
        Locker l(m_mutex);

        threads = m_threads;
        m_threads.clear();
        // Made on one of this initiator's own threads, from a callback it runs (#255): that thread cannot join itself,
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
    // Shutting it down is what wakes the thread; closing it first would free the
    // number while the thread still used it, and the connection's failure path
    // would close it again (#28).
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
    threads.clear();
}

void ThreadedSocketInitiator::doConnect(const SessionID &s, const Dictionary &d)
{
    try
    {
        Session *session = Session::lookupSession(s);
        if (!session->isSessionTime(UtcTimeStamp::now()))
        {
            return;
        }

        Log *log = session->getLog();

        HostDetails host = m_hostDetailsProvider.getHost(s, d, lastAttemptFailed(s));

        log->onEvent("Connecting to " + host.address + " on port " + IntConvertor::convert(host.port) + " (Source " +
                     host.sourceAddress + ":" + IntConvertor::convert(host.sourcePort) +
                     ") ReconnectInterval=" + IntConvertor::convert(reconnectInterval(d)));

        socket_handle socket = socket_createConnector();
        if (socket == INVALID_SOCKET_HANDLE)
        {
            log->onEvent("Connection failed");
            return;
        }
        if (getSocketNoDelay(d))
        {
            socket_setsockopt(socket, TCP_NODELAY);
        }
        if (const int size = getSocketBufferSize(d, SOCKET_SEND_BUFFER_SIZE))
        {
            socket_setsockopt(socket, SO_SNDBUF, size);
        }
        if (const int size = getSocketBufferSize(d, SOCKET_RECEIVE_BUFFER_SIZE))
        {
            socket_setsockopt(socket, SO_RCVBUF, size);
        }

        ThreadedSocketConnection *pConnection =
            new ThreadedSocketConnection(s, socket, host.address, host.port, getLog(), host.sourceAddress,
                                         host.sourcePort, getSocketQueuedWrites(d), getSocketBusyPoll(d));

        if (!pConnection->getSession())
        {
            // The session could not take the connection, and its log says why.
            delete pConnection;
            socket_close(socket);
            log->onEvent("Connection failed");
            return;
        }

        ThreadPair *pair = new ThreadPair(this, pConnection);

        {
            // The thread waits for this lock before it reports anything, so the session is pending before then.
            Locker l(m_mutex);
            thread_id thread;
            // Not once stopped: stop() sets m_stop before onStop() takes m_threads under this lock, and a thread
            // spawned after that would never be joined (#113). Checked here, in the hold that records the thread, since
            // connect() no longer runs under this lock (#264).
            if (!isStopped() && thread_spawn(&socketThread, pair, thread))
            {
                addThread(socket, thread);
                setPending(s);
            }
            else
            {
                delete pair;
                pConnection->disconnect();
                delete pConnection;
                socket_close(socket);
                setDisconnected(s);
            }
        }
    }
    catch (std::exception &ex)
    {
        getLog()->onEvent(s.toString() + ": " + ex.what());
    }
}

void ThreadedSocketInitiator::addThread(socket_handle s, thread_id t)
{
    Locker l(m_mutex);

    m_threads[s] = t;
}

void ThreadedSocketInitiator::removeThread(socket_handle s)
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

THREAD_PROC ThreadedSocketInitiator::socketThread(void *p)
{
    ThreadPair *pair = reinterpret_cast<ThreadPair *>(p);

    ThreadedSocketInitiator *pInitiator = pair->first;
    TransportThread own(static_cast<const Initiator *>(pInitiator)); // stop() must not wait on this thread (#174)
    ThreadedSocketConnection *pConnection = pair->second;
    FIX::SessionID sessionID = pConnection->getSession()->getSessionID();
    FIX::Session *pSession = FIX::Session::lookupSession(sessionID);
    socket_handle socket = pConnection->getSocket();
    delete pair;

    pInitiator->lock();

    if (!pConnection->connect())
    {
        pInitiator->getLog()->onEvent("Connection failed");
        pConnection->disconnect();
        delete pConnection;
        // While registered: once removeThread() has detached this thread, onStop()
        // no longer waits for it, and the initiator may be destroyed under it.
        pInitiator->setDisconnected(sessionID);
        pInitiator->removeThread(socket);
        return 0;
    }

    pInitiator->setConnected(sessionID);
    pInitiator->getLog()->onEvent("Connection succeeded");
    pConnection->startQueuedWrites();

    if (const Dictionary *settings = pInitiator->getSessionSettings(sessionID))
    {
        pinThisThread(*settings, pSession->getLog());
    }

    pSession->next(UtcTimeStamp::now());

    while (pConnection->read())
    {
    }

    delete pConnection;
    // setDisconnected first, while onStop() would still join this thread; after
    // removeThread() the initiator may be gone.
    pInitiator->setDisconnected(sessionID);
    // Stopped, the entry is the joining stop()'s -- unless this thread's own stop() left it running (#255).
    if (!pInitiator->isStopped() || t_leftByOwnStop)
    {
        pInitiator->removeThread(socket);
    }
    return 0;
}
} // namespace FIX
