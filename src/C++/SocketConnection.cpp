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
#include <poll.h>

#include "Session.h"
#include "SocketAcceptor.h"
#include "SocketConnection.h"
#include "SocketConnector.h"
#include "SocketInitiator.h"
#include "Utility.h"

namespace FIX
{
SocketConnection::SocketConnection(socket_handle s, Sessions sessions, SocketMonitor *pMonitor)
    : m_socket(s), m_sendLength(0), m_sessions(sessions), m_pSession(0), m_pMonitor(pMonitor),
      m_setupStartTime(::time(0))
{
#ifdef _MSC_VER
    FD_ZERO(&m_fds);
    FD_SET(m_socket, &m_fds);
#endif
}

SocketConnection::SocketConnection(SocketInitiator &i, const SessionID &sessionID, socket_handle s,
                                   SocketMonitor *pMonitor)
    : m_socket(s), m_sendLength(0), m_pSession(i.getSession(sessionID, *this)), m_pMonitor(pMonitor),
      m_setupStartTime(::time(0))
{
#ifdef _MSC_VER
    FD_ZERO(&m_fds);
    FD_SET(m_socket, &m_fds);
#endif
    m_sessions.insert(sessionID);
}

SocketConnection::~SocketConnection()
{
    if (m_pSession)
    {
        Session::unregisterSession(m_pSession->getSessionID());
    }
}

bool SocketConnection::send(const std::string &message)
{
    Locker l(m_mutex);

    // With nothing queued, send straight from the caller's buffer and queue only what the socket did
    // not take: copying every message into the queue first cost an allocation per send (#156).
    if (m_sendQueue.empty())
    {
        const ssize_t result = socket_send(m_socket, message.c_str(), message.length());
        const std::size_t sent = result > 0 ? static_cast<std::size_t>(result) : 0;
        if (sent == message.length())
        {
            return true;
        }
        m_sendQueue.push_back(message.substr(sent));
        m_sendLength = 0;
        signal();
        return true;
    }

    m_sendQueue.push_back(message);
    processQueue();
    signal();
    return true;
}

bool SocketConnection::processQueue()
{
    Locker l(m_mutex);

    // The socket is non-blocking (SocketMonitor sets it when it adds the socket), so a full socket shows
    // as a short or failed send; no poll() is needed first. Drain until the socket stops taking data
    // rather than one message per wakeup, which drained a backlog of n over n reactor passes (#156).
    while (!m_sendQueue.empty())
    {
        const std::string &msg = m_sendQueue.front();
        const ssize_t result = socket_send(m_socket, msg.c_str() + m_sendLength, msg.length() - m_sendLength);
        if (result <= 0)
        {
            return false;
        }
        m_sendLength += result;
        if (m_sendLength < msg.length())
        {
            return false;
        }
        m_sendLength = 0;
        m_sendQueue.pop_front();
    }
    return true;
}

void SocketConnection::disconnect()
{
    m_disconnect = true;
    if (m_pMonitor)
    {
        m_pMonitor->drop(m_socket);
    }
}

bool SocketConnection::read(SocketConnector &s)
{
    if (!m_pSession)
    {
        return false;
    }

    try
    {
        readFromSocket();
        readMessages(s.getMonitor());
    }
    catch (SocketRecvFailed &e)
    {
        m_pSession->getLog()->onEvent(e.what());
        return false;
    }
    catch (MessageParseError &e)
    {
        m_pSession->getLog()->onEvent(e.what());
        return false;
    }
    return true;
}

bool SocketConnection::read(SocketAcceptor &acceptor, SocketServer &server)
{
    std::string message;
    try
    {
        if (!m_pSession)
        {
            // onData is called only when the socket is readable, so read once and
            // return to the reactor if the first message is not complete yet.
            // Looping here on a private poll() instead held the reactor's only
            // thread for as long as a peer chose to dribble its first message; the
            // acceptor's setup-deadline sweep now bounds a pre-session connection.
            readFromSocket();
            if (!readMessage(message))
            {
                return true;
            }

            m_pSession = Session::lookupSession(message, true);
            if (!isValidSession())
            {
                m_pSession = 0;
                if (acceptor.getLog())
                {
                    acceptor.getLog()->onEvent("Session not found for incoming message: " + message);
                    acceptor.getLog()->onIncoming(message);
                }
            }
            if (m_pSession)
            {
                m_pSession = acceptor.getSession(message, *this);
            }
            if (!m_pSession)
            {
                server.getMonitor().drop(m_socket);
                return false;
            }

            // Enforce the acceptor's address allow-list before the first message is handed to the
            // session, not after: processing it first ran the application's callbacks and advanced
            // session state for a peer that is then refused.
            if (m_pSession->isAcceptor())
            {
                std::string remote_address = socket_peername(m_socket);
                if (!m_pSession->getAllowedRemoteAddresses().empty() &&
                    !m_pSession->inAllowedRemoteAddresses(remote_address))
                {
                    m_pSession->getLog()->onEvent("Deny connections to the acceptor from " + remote_address);
                    server.getMonitor().drop(m_socket);
                    return false;
                }
                m_pSession->getLog()->onEvent("Allows connections to the acceptor from " + remote_address);
            }

            m_pSession->next(message, UtcTimeStamp::now());
            Session::registerSession(m_pSession->getSessionID());
            return true;
        }
        else
        {
            readFromSocket();
            readMessages(server.getMonitor());
            return true;
        }
    }
    catch (SocketRecvFailed &e)
    {
        if (m_pSession)
        {
            m_pSession->getLog()->onEvent(e.what());
        }
        server.getMonitor().drop(m_socket);
    }
    catch (InvalidMessage &)
    {
        server.getMonitor().drop(m_socket);
    }
    catch (MessageParseError &e)
    {
        if (m_pSession)
        {
            m_pSession->getLog()->onEvent(e.what());
        }
        else if (acceptor.getLog())
        {
            acceptor.getLog()->onEvent(e.what());
        }
        server.getMonitor().drop(m_socket);
    }
    return false;
}

bool SocketConnection::isValidSession()
{
    if (m_pSession == 0)
    {
        return false;
    }
    SessionID sessionID = m_pSession->getSessionID();
    if (Session::isSessionRegistered(sessionID))
    {
        return false;
    }
    return !(m_sessions.find(sessionID) == m_sessions.end());
}

void SocketConnection::readFromSocket() EXCEPT(SocketRecvFailed)
{
    ssize_t size = socket_recv(m_socket, m_buffer, sizeof(m_buffer));
    if (size <= 0)
    {
        throw SocketRecvFailed(size);
    }
    m_parser.addToStream(m_buffer, size);
}

bool SocketConnection::readMessage(std::string &msg)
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

void SocketConnection::readMessages(SocketMonitor &socketMonitor)
{
    if (!m_pSession)
    {
        return;
    }

    // What was read with a message that disconnected the session -- its counterparty's Logout, say -- is no longer the
    // session's: its connection is going. Handed on, a Logon among it logged the session on again with no connection
    // (#300).
    std::string message;
    while (!m_disconnect && readMessage(message))
    {
        try
        {
            m_pSession->next(message, UtcTimeStamp::now());
        }
        catch (InvalidMessage &)
        {
            if (!m_pSession->isLoggedOn())
            {
                socketMonitor.drop(m_socket);
            }
        }
    }
}

void SocketConnection::onTimeout()
{
    if (m_pSession)
    {
        m_pSession->next(UtcTimeStamp::now());
    }
}
} // namespace FIX
