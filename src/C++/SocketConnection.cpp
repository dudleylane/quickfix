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
#include <optional>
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

            // Whether this connection may serve the session its first message names is settled before the session is
            // taken, and before it is read: a session it may not serve can belong to another owner, which may be
            // destroying it meanwhile. So the name is checked against the port's sessions and the registry first, and
            // only then is the session looked up, among the acceptor's own.
            const std::optional<SessionID> named = namedSessionID(message);
            Session *pSession = nullptr;
            if (named && m_sessions.find(*named) != m_sessions.end() && !Session::isSessionRegistered(*named))
            {
                pSession = acceptor.getSession(*named);
            }
            if (!pSession)
            {
                if (acceptor.getLog())
                {
                    acceptor.getLog()->onEvent("Session not found for incoming message: " + message);
                    acceptor.getLog()->onIncoming(message);
                }
                server.getMonitor().drop(m_socket);
                return false;
            }

            // Enforce the acceptor's address allow-list before the first message is handed to the session, not after:
            // processing it first ran the application's callbacks and advanced session state for a peer that is then
            // refused. It is checked before the session is taken, as on the threaded transports.
            std::string remote_address;
            if (pSession->isAcceptor())
            {
                remote_address = socket_peername(m_socket);
                if (!pSession->getAllowedRemoteAddresses().empty() &&
                    !pSession->inAllowedRemoteAddresses(remote_address))
                {
                    pSession->getLog()->onEvent("Deny connections to the acceptor from " + remote_address);
                    server.getMonitor().drop(m_socket);
                    return false;
                }
            }

            m_pSession = acceptor.getSession(message, *this);
            if (!m_pSession)
            {
                server.getMonitor().drop(m_socket);
                return false;
            }
            if (m_pSession->isAcceptor())
            {
                m_pSession->getLog()->onEvent("Allows connections to the acceptor from " + remote_address);
            }

            m_pSession->next(message, UtcTimeStamp::now());
            Session::registerSession(m_pSession->getSessionID());
            // The rest of the read: what the counterparty sent right behind its Logon (#304).
            readMessages(server.getMonitor());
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
                // Nothing behind it is the session's either: a Logon would log it on over a dropped connection (#351).
                socketMonitor.drop(m_socket);
                return;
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
