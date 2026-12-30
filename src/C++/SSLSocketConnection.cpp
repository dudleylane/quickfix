/* ====================================================================
 * Copyright (c) 1998-2006 Ralf S. Engelschall. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following
 *    disclaimer in the documentation and/or other materials
 *    provided with the distribution.
 *
 * 3. All advertising materials mentioning features or use of this
 *    software must display the following acknowledgment:
 *    "This product includes software developed by
 *     Ralf S. Engelschall <rse@engelschall.com> for use in the
 *     mod_ssl project (http://www.modssl.org/)."
 *
 * 4. The names "mod_ssl" must not be used to endorse or promote
 *    products derived from this software without prior written
 *    permission. For written permission, please contact
 *    rse@engelschall.com.
 *
 * 5. Products derived from this software may not be called "mod_ssl"
 *    nor may "mod_ssl" appear in their names without prior
 *    written permission of Ralf S. Engelschall.
 *
 * 6. Redistributions of any form whatsoever must retain the following
 *    acknowledgment:
 *    "This product includes software developed by
 *     Ralf S. Engelschall <rse@engelschall.com> for use in the
 *     mod_ssl project (http://www.modssl.org/)."
 *
 * THIS SOFTWARE IS PROVIDED BY RALF S. ENGELSCHALL ``AS IS'' AND ANY
 * EXPRESSED OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL RALF S. ENGELSCHALL OR
 * HIS CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED
 * OF THE POSSIBILITY OF SUCH DAMAGE.
 * ====================================================================
 */

/* ====================================================================
 * Copyright (c) 1995-1999 Ben Laurie. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * 3. All advertising materials mentioning features or use of this
 *    software must display the following acknowledgment:
 *    "This product includes software developed by Ben Laurie
 *    for use in the Apache-SSL HTTP server project."
 *
 * 4. The name "Apache-SSL Server" must not be used to
 *    endorse or promote products derived from this software without
 *    prior written permission.
 *
 * 5. Redistributions of any form whatsoever must retain the following
 *    acknowledgment:
 *    "This product includes software developed by Ben Laurie
 *    for use in the Apache-SSL HTTP server project."
 *
 * THIS SOFTWARE IS PROVIDED BY BEN LAURIE ``AS IS'' AND ANY
 * EXPRESSED OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL BEN LAURIE OR
 * HIS CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED
 * OF THE POSSIBILITY OF SUCH DAMAGE.
 * ====================================================================
 */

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

#if (HAVE_SSL > 0)

#include <optional>

#include "SSLSocketAcceptor.h"
#include "SSLSocketConnection.h"
#include "SSLSocketInitiator.h"
#include "Session.h"
#include "SocketConnector.h"
#include "Utility.h"

namespace FIX
{
SSLSocketConnection::SSLSocketConnection(socket_handle socket, SSL *ssl, Sessions sessions, SocketMonitor *pMonitor)
    : m_socket(socket), m_ssl(ssl), m_sendLength(0), m_sessions(sessions), m_pSession(0), m_pMonitor(pMonitor)
{
#ifdef _MSC_VER
    FD_ZERO(&m_fds);
    FD_SET(m_socket, &m_fds);
#endif
}

SSLSocketConnection::SSLSocketConnection(SSLSocketInitiator &initiator, const SessionID &sessionID,
                                         socket_handle socket, SSL *ssl, SocketMonitor *pMonitor)
    : m_socket(socket), m_ssl(ssl), m_sendLength(0), m_pSession(initiator.getSession(sessionID, *this)),
      m_pMonitor(pMonitor)
{
#ifdef _MSC_VER
    FD_ZERO(&m_fds);
    FD_SET(m_socket, &m_fds);
#endif
    m_sessions.insert(sessionID);
}

SSLSocketConnection::~SSLSocketConnection()
{
    if (m_pSession)
    {
        Session::unregisterSession(m_pSession->getSessionID());
    }

    // The fd is the SocketMonitor's (the BIO is BIO_NOCLOSE): it closes it when
    // it drops the socket, which happens on either side of this destructor.
    // Closing it here as well closed every SSL connection's fd twice (#25).
    // SSL_free does no fd I/O with BIO_NOCLOSE; close_notify is sent from
    // disconnect(), while the fd is still ours.
    SSL_free(m_ssl);
}

bool SSLSocketConnection::send(const std::string &message)
{
    Locker l(m_mutex);

    m_sendQueue.push_back(message);
    processQueue();
    signal();
    return true;
}

bool SSLSocketConnection::processQueue()
{
    Locker l(m_mutex);

    m_processQueueNeedsToReadData = false;

    // The socket is non-blocking (SocketMonitor sets it when it adds the socket), so SSL_write reports a
    // full socket as SSL_ERROR_WANT_WRITE; no poll() is needed first. Drain until the socket stops taking
    // data rather than one message per wakeup (#156).
    while (!m_sendQueue.empty())
    {
        const std::string &message = m_sendQueue.front();

        errno = 0;
        int errCodeSSL = 0;
        int sent = 0;
        ERR_clear_error();

        sent = SSL_write(m_ssl, message.c_str() + m_sendLength, message.length() - m_sendLength);

        if (sent > 0)
        {
            m_sendLength += sent;

            if (m_sendLength == message.length())
            {
                m_sendLength = 0;
                m_sendQueue.pop_front();
            }
            continue;
        }

        errCodeSSL = SSL_get_error(m_ssl, sent);

        if ((errCodeSSL == SSL_ERROR_WANT_READ) || (errCodeSSL == SSL_ERROR_WANT_WRITE))
        {
            errno = EINTR;
            sent = 0;

            if (errCodeSSL == SSL_ERROR_WANT_WRITE)
            {
                return false;
            }
            else
            {
                m_processQueueNeedsToReadData = true;
                return true; // we may have more to write but we want to read first, so unsignal for now
            }
        }
        else
        {
            std::string error = socket_error();
            m_pSession->getLog()->onEvent("SSL send error <" + IntConvertor::convert(errCodeSSL) + "> " + error);

            return false;
        }
    }
    return true;
}

bool SSLSocketConnection::didProcessQueueRequestToRead() const
{
    Locker l(m_mutex);
    return m_processQueueNeedsToReadData;
}

void SSLSocketConnection::disconnect()
{
    m_disconnect = true;

    // Send close_notify before dropping: drop() closes the fd, and the number
    // can be reused at once, so TLS I/O afterwards could reach an unrelated
    // descriptor -- which is what the destructor used to do on this path. One
    // unidirectional shutdown, only after a completed handshake: a
    // bidirectional one would block waiting to read the peer's reply.
    {
        Locker l(m_mutex);
        if (m_ssl && SSL_is_init_finished(m_ssl) && !(SSL_get_shutdown(m_ssl) & SSL_SENT_SHUTDOWN))
        {
            SSL_shutdown(m_ssl);
        }
    }

    if (m_pMonitor)
    {
        m_pMonitor->drop(m_socket);
    }
}

bool SSLSocketConnection::read(SocketConnector &connector)
{
    if (!m_pSession)
    {
        return false;
    }

    try
    {
        readFromSocket();
        readMessages(connector.getMonitor());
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

bool SSLSocketConnection::read(SSLSocketAcceptor &acceptor, SocketServer &server)
{
    std::string message;
    try
    {
        if (!m_pSession)
        {
            // One read per readiness for the first message, returning to the
            // reactor while it is incomplete; readFromSocket drains what the SSL
            // object already holds. Looping here on a private poll() held the
            // reactor's only thread. The acceptor's setup-deadline sweep bounds a
            // connection that never completes a first message.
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

            // Enforce the acceptor's address allow-list before the first message is handed to the session, and before
            // the session is taken. The plain reactor acceptor does the same; this path did not check at all.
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

void SSLSocketConnection::readFromSocket() EXCEPT(SocketRecvFailed)
{
    bool pending = false;

    m_readFromSocketNeedsToWriteData = false;
    do
    {
        pending = false;
        errno = 0;
        ssize_t size = 0;
        int errCodeSSL = 0;
        ERR_clear_error();

        // Cannot do concurrent SSL write and read as ssl context has to be
        // protected.
        {
            Locker locker(m_mutex);

            size = SSL_read(m_ssl, m_buffer, sizeof(m_buffer));
            if (size <= 0)
            {
                errCodeSSL = SSL_get_error(m_ssl, size);
            }
            else if (SSL_pending(m_ssl) > 0)
            {
                pending = true;
            }
        }

        if (size <= 0)
        {
            if ((errCodeSSL == SSL_ERROR_WANT_READ) || (errCodeSSL == SSL_ERROR_WANT_WRITE))
            {
                errno = EINTR;
                size = 0;

                if (errCodeSSL == SSL_ERROR_WANT_WRITE)
                {
                    Locker locker(m_mutex);
                    m_readFromSocketNeedsToWriteData = true;
                    subscribeToSocketWriteAvailableEvents();
                }

                return;
            }
            else
            {
                std::string error = socket_error();

                if (m_pSession)
                {
                    m_pSession->getLog()->onEvent("SSL read error <" + IntConvertor::convert(errCodeSSL) + "> " +
                                                  error);
                }
                else
                {
                    std::cerr << UtcTimeStampConvertor::convert(UtcTimeStamp::now()) << "SSL read error <"
                              << IntConvertor::convert(errCodeSSL) << "> " << error << std::endl;
                }

                throw SocketRecvFailed(size);
            }
        }

        m_parser.addToStream(m_buffer, size);
    } while (pending);
}

bool SSLSocketConnection::didReadFromSocketRequestToWrite() const
{
    Locker locker(m_mutex);
    return m_readFromSocketNeedsToWriteData;
}

bool SSLSocketConnection::readMessage(std::string &message)
{
    try
    {
        return m_parser.readFixMessage(message);
    }
    catch (MessageParseError &)
    {
    }
    return true;
}

void SSLSocketConnection::readMessages(SocketMonitor &socketMonitor)
{
    if (!m_pSession)
    {
        return;
    }

    // What was read with a message that disconnected the session is no longer the session's: see
    // SocketConnection::readMessages() (#300).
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

void SSLSocketConnection::onTimeout()
{
    if (m_pSession)
    {
        m_pSession->next(UtcTimeStamp::now());
    }
}

} // namespace FIX

#endif
