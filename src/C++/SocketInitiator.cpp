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
#include "SocketInitiator.h"

namespace FIX
{
SocketInitiator::SocketInitiator(Application &application, MessageStoreFactory &factory,
                                 const SessionSettings &settings) EXCEPT(ConfigError)
    : Initiator(application, factory, settings), m_connector(1), m_lastConnect(0), m_reconnectInterval(30),
      m_noDelay(false), m_sendBufSize(0), m_rcvBufSize(0)
{
}

SocketInitiator::SocketInitiator(Application &application, MessageStoreFactory &factory,
                                 const SessionSettings &settings, LogFactory &logFactory) EXCEPT(ConfigError)
    : Initiator(application, factory, settings, logFactory), m_connector(1), m_lastConnect(0), m_reconnectInterval(30),
      m_noDelay(false), m_sendBufSize(0), m_rcvBufSize(0)
{
}

SocketInitiator::~SocketInitiator()
{
    SocketConnections::iterator i;
    for (i = m_connections.begin(); i != m_connections.end(); ++i)
    {
        delete i->second;
    }

    for (i = m_pendingConnections.begin(); i != m_pendingConnections.end(); ++i)
    {
        delete i->second;
    }
}

void SocketInitiator::onConfigure(const SessionSettings &s) EXCEPT(ConfigError)
{
    // The socket options and the hosts are read from each session's settings when it connects (#150, #170, #365);
    // check every value now.
    rejectSocketQueuedWrites(s, "SocketInitiator");
    for (const SessionID &sessionID : s.getSessions())
    {
        const Dictionary &settings = s.get(sessionID);
        HostDetailsProvider::check(sessionID, settings);
        getSocketNoDelay(settings);
        getSocketBufferSize(settings, SOCKET_SEND_BUFFER_SIZE);
        getSocketBufferSize(settings, SOCKET_RECEIVE_BUFFER_SIZE);
        getSocketThreadAffinity(settings);
    }
}

void SocketInitiator::onInitialize(const SessionSettings &s) EXCEPT(RuntimeError) {}

void SocketInitiator::onStart()
{
    // This thread drives the connector's monitor for the run, and claims it before the run's first pass. A stop() can
    // end the run before that pass -- one made from a Log event in the connect() pass below (#264) -- and the monitor
    // still recorded the thread an earlier run blocked on it with: dropped from any other thread, a socket is only shut
    // down. The drain at the end then left the connection that pass made open, and an established one was reported
    // connected by the drain's own pass, where its session, enabled again by the stop(), made a Logon it had no
    // connection to send on (#250).
    m_connector.getMonitor().claim();
    connect();

    while (!isStopped())
    {
        m_connector.block(*this, false, 1.0);
        // Reconnects and session timers have one-second resolution, so sweep once a wall-clock
        // second rather than after every wakeup (#157). block() also sweeps when it waits a full
        // second with nothing ready; onTimeout() keeps the connect() passes to one a second.
        if (::time(0) != m_lastConnect)
        {
            onTimeout(m_connector);
        }
    }

    time_t start = 0;
    time_t now = 0;

    ::time(&start);
    while (isLoggedOn())
    {
        m_connector.block(*this);
        if (::time(&now) - 5 >= start)
        {
            break;
        }
    }

    // What the stop leaves -- a connection whose Logon was never answered, one still being made as the stop began, a
    // session still logged on at the cutoff -- is dropped, as the poll() path's drain drops it (#221). Left, each
    // stayed open until the initiator was deleted, and a session whose Logon went unanswered kept it sent: a restart's
    // new connection carried no Logon until LogonTimeout dropped it (#250). This thread claimed the monitor as the run
    // began, so each drop is queued for the drain's own pass, which reports and closes it.
    disconnectRemaining();
}

bool SocketInitiator::onPoll()
{
    // #221: once stopped, drain the logout a poll()-path stop() queued, as the reactor acceptors do (#203). stop()
    // left the sessions disabled, so the session timers below send each Logout and log a silent peer out after its
    // LogoutTimeout, and block() reads the answers. The 5 s cutoff is a member armed once, so it elapses: the local
    // re-armed every call that it replaces never fired. When no session is left logged on, or the cutoff passes,
    // disconnect whatever remains -- so a silent peer's onLogout arrives here -- and enable the sessions stop()
    // disabled. Stopped with no drain pending -- any other stop, or a drain already finished -- returns false at once.
    const bool draining = isStopped();
    if (draining)
    {
        if (!pollStopPending())
        {
            return false;
        }
        if (m_stopStart == 0)
        {
            ::time(&m_stopStart);
        }
    }

    // A pass even when nothing is left to drain: it makes this the thread that owns the connector's monitor -- start()
    // and block() finish a drain on whatever thread calls them -- so that disconnectRemaining()'s drops are queued for
    // its pass to report and close. From another thread a drop only shuts a socket down, and the socket then stays
    // open until later passes have read it at end of file and reported its drop, passes a poll() loop the drain ends
    // may never make.
    m_connector.block(*this, true);
    // Sweep once a wall-clock second here too, as onStart() does. block() sweeps only when the poll finds nothing
    // ready, which a busy connection may never let it.
    const time_t second = ::time(0);
    if (second != m_lastConnect)
    {
        onTimeout(m_connector);
    }

    if (!draining || (isLoggedOn() && second - 5 < m_stopStart))
    {
        return true;
    }
    disconnectRemaining();
    completePollStop();
    m_stopStart = 0;
    return false;
}

void SocketInitiator::onStop() {}

void SocketInitiator::disconnectRemaining()
{
    // What a stop leaves, at the end of the poll() path's drain (#221) and of onStart() (#250): a session still logged
    // on at the cutoff -- its onLogout arrives here -- one connected but not logged on, and one still connecting, which
    // stop() left disabled. A session's disconnect() drops its socket through the connection; the drop here covers a
    // connection its session no longer answers through. The pass after reports each drop, and onDisconnect() then
    // marks the session disconnected and deletes the connection, as for any other, so a restart connects every session
    // afresh.
    SocketMonitor &monitor = m_connector.getMonitor();
    SocketConnections remaining = m_connections;
    remaining.insert(m_pendingConnections.begin(), m_pendingConnections.end());
    for (const SocketConnections::value_type &entry : remaining)
    {
        if (Session *pSession = entry.second->getSession())
        {
            pSession->disconnect();
        }
        monitor.drop(entry.first);
    }
    m_connector.block(*this, true);
}

void SocketInitiator::doConnect(const SessionID &s, const Dictionary &d)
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
        std::string failure;
        socket_handle result = m_connector.connect(
            host.address, host.port, getSocketNoDelay(d), getSocketBufferSize(d, SOCKET_SEND_BUFFER_SIZE),
            getSocketBufferSize(d, SOCKET_RECEIVE_BUFFER_SIZE), host.sourceAddress, host.sourcePort, failure);
        if (result == INVALID_SOCKET_HANDLE)
        {
            if (!failure.empty())
            {
                log->onEvent(failure);
            }
            log->onEvent("Connection failed");
            return;
        }

        SocketConnection *pSocketConnection = new SocketConnection(*this, s, result, &m_connector.getMonitor());
        if (!pSocketConnection->getSession())
        {
            // The session could not take the connection, and its log says why.
            delete pSocketConnection;
            m_connector.getMonitor().drop(result);
            log->onEvent("Connection failed");
            return;
        }

        // Pending only once the connection that reports the attempt's outcome is recorded.
        m_pendingConnections[result] = pSocketConnection;
        setPending(s);
    }
    catch (std::exception &ex)
    {
        getLog()->onEvent(s.toString() + ": " + ex.what());
    }
}

void SocketInitiator::onConnect(SocketConnector &, socket_handle s)
{
    SocketConnections::iterator i = m_pendingConnections.find(s);
    if (i == m_pendingConnections.end())
    {
        return;
    }
    SocketConnection *pSocketConnection = i->second;

    m_connections[s] = pSocketConnection;
    m_pendingConnections.erase(i);
    setConnected(pSocketConnection->getSession()->getSessionID());
    pSocketConnection->onTimeout();
}

void SocketInitiator::onWrite(SocketConnector &connector, socket_handle s)
{
    SocketConnections::iterator i = m_connections.find(s);
    if (i == m_connections.end())
    {
        return;
    }
    SocketConnection *pSocketConnection = i->second;
    if (pSocketConnection->processQueue())
    {
        pSocketConnection->unsignal();
    }
}

bool SocketInitiator::onData(SocketConnector &connector, socket_handle s)
{
    SocketConnections::iterator i = m_connections.find(s);
    if (i == m_connections.end())
    {
        return false;
    }
    SocketConnection *pSocketConnection = i->second;
    return pSocketConnection->read(connector);
}

void SocketInitiator::onDisconnect(SocketConnector &, socket_handle s)
{
    SocketConnections::iterator i = m_connections.find(s);
    SocketConnections::iterator j = m_pendingConnections.find(s);

    SocketConnection *pSocketConnection = 0;
    if (i != m_connections.end())
    {
        pSocketConnection = i->second;
    }
    if (j != m_pendingConnections.end())
    {
        pSocketConnection = j->second;
    }
    if (!pSocketConnection)
    {
        return;
    }

    Session *pSession = pSocketConnection->getSession();
    // A connection still pending never connected: its attempt failed, and is logged as doConnect() logs one whose
    // connect() fails at once. Logged before the session can be attempted again (#246).
    if (j != m_pendingConnections.end() && pSession)
    {
        pSession->getLog()->onEvent("Connection failed");
    }

    setDisconnected(pSocketConnection->getSession()->getSessionID());

    if (pSession)
    {
        pSession->disconnect();
        setDisconnected(pSession->getSessionID());
    }

    delete pSocketConnection;
    m_connections.erase(s);
    m_pendingConnections.erase(s);
}

void SocketInitiator::onError(SocketConnector &connector) { onTimeout(connector); }

void SocketInitiator::onTimeout(SocketConnector &)
{
    // An attempt to connect is given as long as the answer to a Logon. Dropped after that, it is reported as failed by
    // the monitor's next pass. The kernel took over two minutes to give up on a host that did not answer, and the next
    // host was not tried before (#370).
    for (const SocketConnections::value_type &pending : m_pendingConnections)
    {
        Session *pSession = pending.second->getSession();
        if (pSession && connectTimedOut(pSession->getSessionID()) && m_connector.getMonitor().drop(pending.first))
        {
            pSession->getLog()->onEvent("Timed out waiting for the connection");
        }
    }

    // The session timers run at every call, a connect() pass at most once a wall-clock second (#157). poll()'s block()
    // polls with a zero timeout, so every poll that finds nothing ready calls this, and a pass at each let a
    // ReconnectInterval of 0, which spaces nothing, attempt a down session every few polls (#283). connect() starts
    // only the sessions whose own ReconnectInterval has passed (#125). Not once stopped: a poll()-path stop's drain
    // (#221) and onStart()'s tail are logging the sessions out, and nothing would drive a connection started then.
    const time_t second = ::time(0);
    if (second != m_lastConnect)
    {
        m_lastConnect = second;
        if (!isStopped())
        {
            connect();
        }
    }

    SocketConnections::iterator i;
    for (i = m_connections.begin(); i != m_connections.end(); ++i)
    {
        i->second->onTimeout();
    }
}

} // namespace FIX
