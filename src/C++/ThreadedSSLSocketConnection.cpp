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

#include "Session.h"
#include "ThreadedSSLSocketAcceptor.h"
#include "ThreadedSSLSocketConnection.h"
#include "ThreadedSSLSocketInitiator.h"
#include "Utility.h"

#include <optional>

#ifndef _MSC_VER
#include <poll.h>
#endif

namespace FIX
{
ThreadedSSLSocketConnection::ThreadedSSLSocketConnection(socket_handle socket, SSL *ssl, Sessions sessions, Log *pLog)
    : m_socket(socket), m_ssl(ssl), m_pLog(pLog), m_sessions(sessions), m_pSession(0), m_disconnect(false),
      m_setupDeadline(::time(0) + SETUP_SECONDS)
{
#if _MSC_VER
    FD_ZERO(&m_fds);
    FD_SET(m_socket, &m_fds);
#endif
}

ThreadedSSLSocketConnection::ThreadedSSLSocketConnection(const SessionID &sessionID, socket_handle socket, SSL *ssl,
                                                         const std::string &address, short port, Log *pLog)
    : m_socket(socket), m_ssl(ssl), m_address(address), m_port(port), m_pLog(pLog),
      m_pSession(Session::lookupSession(sessionID)), m_disconnect(false)
{
#if _MSC_VER
    FD_ZERO(&m_fds);
    FD_SET(m_socket, &m_fds);
#endif
    if (m_pSession && !m_pSession->setResponder(this))
    {
        m_pSession = 0; // the initiator then gives this attempt up
    }
}

ThreadedSSLSocketConnection::~ThreadedSSLSocketConnection()
{
    if (m_pSession)
    {
        m_pSession->setResponder(0);
        Session::unregisterSession(m_pSession->getSessionID());
    }
}

bool ThreadedSSLSocketConnection::send(const std::string &message)
{
    int totalSent = 0;

    while (totalSent < (int)message.length())
    {
        errno = 0;
        int errCodeSSL = 0;
        int sent = 0;
        ERR_clear_error();

        // Cannot do concurrent SSL write and read as ssl context has to be
        // protected.
        {
            Locker locker(m_mutex);

            sent = SSL_write(m_ssl, message.c_str() + totalSent, message.length() - totalSent);
            if (sent <= 0)
            {
                errCodeSSL = SSL_get_error(m_ssl, sent);
            }
        }

        if (sent <= 0)
        {
            if ((errCodeSSL == SSL_ERROR_WANT_READ) || (errCodeSSL == SSL_ERROR_WANT_WRITE))
            {
                errno = EINTR;
                sent = 0;
            }
            else
            {
                std::string error = socket_error();

                m_pSession->getLog()->onEvent("SSL send error <" + IntConvertor::convert(errCodeSSL) + "> " + error);

                return false;
            }
        }

        totalSent += sent;
    }

    return true;
}

bool ThreadedSSLSocketConnection::connect()
{
    return socket_connect(getSocket(), m_address.c_str(), m_port, m_pSession ? m_pSession->getLogonTimeout() : 10) >= 0;
}

void ThreadedSSLSocketConnection::disconnect()
{
    m_disconnect = true;

    // Any thread can get here while this connection's own thread is inside
    // SSL_read, and an SSL object is not safe for concurrent use (#27). Shutting
    // the read side down first wakes that thread, or fails the read it is
    // blocked in, so it gives up m_mutex promptly; the write side stays open for
    // the close_notify. The TLS shutdown then runs under the lock, like every
    // other use of m_ssl. ssl_socket_close shuts the socket down but never
    // closes it: the BIO owns the fd.
    ::shutdown(m_socket, SHUT_RD);
    Locker locker(m_mutex);
    ssl_socket_close(m_socket, m_ssl);
}

bool ThreadedSSLSocketConnection::setupExpired()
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

bool ThreadedSSLSocketConnection::read()
{
    if (setupExpired())
    {
        return false;
    }

#if _MSC_VER
    struct timeval timeout = {1, 0};
    fd_set readset = m_fds;
#else
    int timeout = 1000; // 1000ms = 1 second
    struct pollfd pfd = {m_socket, POLLIN | POLLPRI, 0};
#endif

    try
    {
        // Wait for input (1 second timeout)
#if _MSC_VER
        int result = select(1 + m_socket, &readset, 0, 0, &timeout);
#else
        int result = poll(&pfd, 1, timeout);
#endif

        if (result > 0) // Something to read
        {
            bool pending = false;

            do
            {
                pending = false;
                errno = 0;
                int size = 0;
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

                        return true;
                    }
                    else
                    {
                        std::string error = socket_error();

                        if (m_pSession)
                        {
                            m_pSession->getLog()->onEvent("SSL read error <" + IntConvertor::convert(errCodeSSL) +
                                                          "> " + error);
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
        else if (result == 0 || errno == EINTR) // Timeout, or a signal handled on this thread
        {
            // An interrupted wait is no error, and the timer runs as on a timeout: see
            // ThreadedSocketConnection::pollDirect() (#238). An interrupted SSL_read() reports SSL_ERROR_WANT_READ,
            // taken above for "read again", and the next read resumes the record.
            if (m_pSession)
            {
                m_pSession->next(UtcTimeStamp::now());
            }
        }
        else // Error
        {
            throw SocketRecvFailed(result);
        }

        processStream();

        if (m_disconnect)
        {
            endDisconnected();
            return false;
        }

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

bool ThreadedSSLSocketConnection::readMessage(std::string &message) EXCEPT(SocketRecvFailed)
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

void ThreadedSSLSocketConnection::processStream()
{
    // What was read with a message that disconnected this connection is no longer for any session here: see
    // ThreadedSocketConnection::processStream() (#300).
    std::string message;
    while (!m_disconnect && readMessage(message))
    {
        if (!m_pSession)
        {
            if (!setSession(message))
            {
                disconnect();
                continue;
            }
        }
        try
        {
            m_pSession->next(message, UtcTimeStamp::now());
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

// See ThreadedSocketConnection::endDisconnected() (#300).
void ThreadedSSLSocketConnection::endDisconnected()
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

bool ThreadedSSLSocketConnection::setSession(const std::string &message)
{
    const std::optional<SessionID> named = namedSessionID(message);
    // Whether this connection may serve the session is settled before the session is taken, and before it is read: a
    // session it may not serve can belong to another owner, which may be destroying it meanwhile.
    Session *pSession = named && m_sessions.find(*named) != m_sessions.end() ? Session::lookupSession(*named) : nullptr;
    if (!pSession)
    {
        if (m_pLog)
        {
            m_pLog->onEvent("Session not found for incoming message: " + message);
            m_pLog->onIncoming(message);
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

#endif
