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

#include "PortSetting.h"
#include "SSLSocketInitiator.h"
#include "Session.h"
#include "Settings.h"
#include "UtilitySSL.h"

namespace FIX
{

int SSLSocketInitiator::passwordHandleCB(char *buf, int bufsize, int verify, void *instance)
{
    return reinterpret_cast<SSLSocketInitiator *>(instance)->passwordHandleCallback(buf, bufsize, verify);
}

SSLSocketInitiator::SSLSocketInitiator(Application &application, MessageStoreFactory &factory,
                                       const SessionSettings &settings) EXCEPT(ConfigError)
    : Initiator(application, factory, settings), m_connector(1), m_lastConnect(0), m_reconnectInterval(30),
      m_noDelay(false), m_sendBufSize(0), m_rcvBufSize(0), m_sslInit(false), m_ctx(0), m_cert(0), m_key(0)
{
}

SSLSocketInitiator::SSLSocketInitiator(Application &application, MessageStoreFactory &factory,
                                       const SessionSettings &settings, LogFactory &logFactory) EXCEPT(ConfigError)
    : Initiator(application, factory, settings, logFactory), m_connector(1), m_lastConnect(0), m_reconnectInterval(30),
      m_noDelay(false), m_sendBufSize(0), m_rcvBufSize(0), m_sslInit(false), m_ctx(0), m_cert(0), m_key(0)
{
}

SSLSocketInitiator::~SSLSocketInitiator()
{
    // Drop each socket before deleting its connection: the monitor owns the fd
    // and its destructor closes only the read set, so a connection still
    // connecting -- in the connect set -- would otherwise leak its fd now that
    // the connection's destructor no longer closes it (#25). m_connector is a
    // member, so its monitor is still alive here.
    SocketMonitor &monitor = m_connector.getMonitor();
    for (const SocketConnections::value_type &connection : m_connections)
    {
        monitor.drop(connection.first);
        delete connection.second;
    }

    for (const SocketConnections::value_type &connection : m_pendingConnections)
    {
        monitor.drop(connection.first);
        delete connection.second;
    }

    for (const SocketConnections::value_type &connection : m_pendingSSLHandshakes)
    {
        monitor.drop(connection.first);
        delete connection.second;
    }

    if (m_sslInit)
    {
        SSL_CTX_free(m_ctx);
        m_ctx = 0;
        ssl_term();
    }
}

void SSLSocketInitiator::onConfigure(const SessionSettings &s) EXCEPT(ConfigError)
{
    // The socket options and the hosts are read from each session's settings when it connects (#150, #170, #365);
    // check every value now.
    rejectSocketQueuedWrites(s, "SSLSocketInitiator");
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

void SSLSocketInitiator::onInitialize(const SessionSettings &s) EXCEPT(RuntimeError)
{
    if (m_sslInit)
    {
        return;
    }

    ssl_init();

    std::string errStr;

    /* set up the application context */
    if ((m_ctx = createSSLContext(false, s, errStr)) == 0)
    {
        throw RuntimeError(errStr);
    }

    if (m_cert && m_key)
    {
        if (SSL_CTX_use_certificate(m_ctx, m_cert) < 1)
        {
            ssl_term();
            throw RuntimeError("Failed to set certificate");
        }

        if (SSL_CTX_use_RSAPrivateKey(m_ctx, m_key) <= 0)
        {
            ssl_term();
            throw RuntimeError("Failed to set key");
        }
    }
    else if (!loadSSLCert(m_ctx, false, s, getLog(), SSLSocketInitiator::passwordHandleCB, this, errStr))
    {
        ssl_term();
        throw RuntimeError(errStr);
    }

    int verifyLevel;
    if (!loadCAInfo(m_ctx, false, s, getLog(), errStr, verifyLevel))
    {
        ssl_term();
        throw RuntimeError(errStr);
    }

    loadCRLInfo(m_ctx, s, getLog(), errStr);
    if (!errStr.empty())
    {
        ssl_term();
        throw RuntimeError(errStr);
    }

    m_sslInit = true;
}

void SSLSocketInitiator::onStart()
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

    // What the stop leaves -- a connection whose Logon was never answered, one still being made or in its TLS handshake
    // as the stop began, a session still logged on at the cutoff -- is dropped, as the poll() path's drain drops it
    // (#221). Left, each stayed open until the initiator was deleted, and a session whose Logon went unanswered kept it
    // sent: a restart's new connection carried no Logon until LogonTimeout dropped it (#250). This thread claimed the
    // monitor as the run began, so each drop is queued for the drain's own pass, which reports and closes it.
    disconnectRemaining();
}

bool SSLSocketInitiator::onPoll()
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

void SSLSocketInitiator::onStop() {}

void SSLSocketInitiator::disconnectRemaining()
{
    // What a stop leaves, at the end of the poll() path's drain (#221) and of onStart() (#250): a session still logged
    // on at the cutoff -- its onLogout arrives here -- one connected but not logged on, and one still connecting or in
    // its handshake, which stop() left disabled. A session's disconnect() drops its socket through the connection; the
    // drop here covers a connection its session no longer answers through. The pass after reports each drop, and
    // onDisconnect() then marks the session disconnected and deletes the connection, as for any other, so a restart
    // connects every session afresh.
    SocketMonitor &monitor = m_connector.getMonitor();
    SocketConnections remaining = m_connections;
    remaining.insert(m_pendingConnections.begin(), m_pendingConnections.end());
    remaining.insert(m_pendingSSLHandshakes.begin(), m_pendingSSLHandshakes.end());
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

void SSLSocketInitiator::doConnect(const SessionID &sessionID, const Dictionary &dictionary)
{
    try
    {

        Session *session = Session::lookupSession(sessionID);
        if (!session->isSessionTime(UtcTimeStamp::now()))
        {
            return;
        }

        Log *log = session->getLog();

        HostDetails host = m_hostDetailsProvider.getHost(sessionID, dictionary, lastAttemptFailed(sessionID));

        log->onEvent("Connecting to " + host.address + " on port " + IntConvertor::convert(host.port) + " (Source " +
                     host.sourceAddress + ":" + IntConvertor::convert(host.sourcePort) +
                     ") ReconnectInterval=" + IntConvertor::convert(reconnectInterval(dictionary)));
        // The TLS objects before the socket, so that failing to make them leaves nothing to undo.
        SSL *ssl = SSL_new(m_ctx);
        if (ssl == 0)
        {
            log->onEvent("Failed to create ssl object");
            return;
        }
        SSL_clear(ssl);
        BIO *sbio = BIO_new(BIO_s_socket());
        if (sbio == 0)
        {
            SSL_free(ssl);
            log->onEvent("BIO_new failed");
            return;
        }

        std::string failure;
        socket_handle result = m_connector.connect(host.address, host.port, getSocketNoDelay(dictionary),
                                                   getSocketBufferSize(dictionary, SOCKET_SEND_BUFFER_SIZE),
                                                   getSocketBufferSize(dictionary, SOCKET_RECEIVE_BUFFER_SIZE),
                                                   host.sourceAddress, host.sourcePort, failure);
        if (result == INVALID_SOCKET_HANDLE)
        {
            BIO_free(sbio);
            SSL_free(ssl);
            if (!failure.empty())
            {
                log->onEvent(failure);
            }
            log->onEvent("Connection failed");
            return;
        }

        log->onEvent("Socket created with handle:" + std::to_string(result));

        BIO_set_fd(sbio, result, BIO_NOCLOSE); // unfortunately OpenSSL assumes socket is int
        SSL_set_bio(ssl, sbio, sbio);

        // Set SNI hostname for TLS connections
        ssl_set_sni_hostname(ssl, host.address, log);
        ssl_set_peer_host(ssl, host.address, log);

        SSLSocketConnection *pSocketConnection =
            new SSLSocketConnection(*this, sessionID, result, ssl, &m_connector.getMonitor());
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
        setPending(sessionID);
    }
    catch (std::exception &ex)
    {
        getLog()->onEvent(sessionID.toString() + ": " + ex.what());
    }
}

SSLHandshakeStatus SSLSocketInitiator::handshakeSSL(SSLSocketConnection *connection)
{
    SSL *ssl = connection->sslObject();
    ERR_clear_error();
    // Do the SSL handshake.
    int rc = SSL_connect(ssl);
    if (rc <= 0)
    {
        int err = SSL_get_error(ssl, rc);
        if ((err == SSL_ERROR_WANT_READ) || (err == SSL_ERROR_WANT_WRITE))
        {
            errno = EINTR;

            if (err == SSL_ERROR_WANT_WRITE)
            {
                connection->subscribeToSocketWriteAvailableEvents();
            }
            return SSL_HANDSHAKE_IN_PROGRESS;
        }
        else if (err == SSL_ERROR_SYSCALL)
        {
            getLog()->onEvent("SSL_connect failed with SSL error " + IntConvertor::convert(err) + ". Error stack:");

            char errorBuffer[512];
            unsigned long systemError;

            while ((systemError = ERR_get_error()) != 0)
            {
                ERR_error_string_n(systemError, errorBuffer, sizeof(errorBuffer));
                getLog()->onEvent(errorBuffer);
            }
            getLog()->onEvent("End of error stack");

            getLog()->onEvent(socket_get_last_error());

            return SSL_HANDSHAKE_FAILED;
        }
        else
        {
            getLog()->onEvent("SSL_connect failed with SSL error " + IntConvertor::convert(err));
            return SSL_HANDSHAKE_FAILED;
        }
    }

    return SSL_HANDSHAKE_SUCCEDED;
}

void SSLSocketInitiator::onConnect(SocketConnector &connector, socket_handle socket)
{
    getLog()->onEvent("Socket connected handle: " + std::to_string(socket));

    time_t now;
    ::time(&now);

    SocketConnections::iterator i = m_pendingConnections.find(socket);
    if (i == m_pendingConnections.end())
    {
        return;
    }
    SSLSocketConnection *pSocketConnection = i->second;

    m_pendingConnections.erase(i);
    m_pendingSSLHandshakes[socket] = pSocketConnection;
    pSocketConnection->setHandshakeStartTime(now);

    handshakeSSLAndHandleConnection(connector, socket);
}

void SSLSocketInitiator::handshakeSSLAndHandleConnection(SocketConnector &connector, socket_handle socket)
{
    SocketConnections::iterator i = m_pendingSSLHandshakes.find(socket);
    if (i == m_pendingSSLHandshakes.end())
    {
        return;
    }
    SSLSocketConnection *pSocketConnection = i->second;

    SSLHandshakeStatus sslHandshakeStatus = handshakeSSL(pSocketConnection);

    if (sslHandshakeStatus == SSL_HANDSHAKE_SUCCEDED)
    {
        m_connections[socket] = pSocketConnection;
        m_pendingSSLHandshakes.erase(i);
        setConnected(pSocketConnection->getSession()->getSessionID());
        pSocketConnection->onTimeout();
    }
    else if (sslHandshakeStatus == SSL_HANDSHAKE_FAILED)
    {
        setDisconnected(pSocketConnection->getSession()->getSessionID());

        // Drop before deleting. The monitor owns this fd and nothing else closes
        // it now that the connection's destructor does not (#25); without the
        // drop the socket also stays in the monitor's read set. Upstream
        // 63deeff9 calls the connection's disconnect() here, which is private
        // in this fork and equivalent: no TLS session exists to shut down.
        connector.getMonitor().drop(pSocketConnection->getSocket());

        Session *pSession = pSocketConnection->getSession();
        if (pSession)
        {
            pSession->disconnect();
            setDisconnected(pSession->getSessionID());
        }

        delete pSocketConnection;
        m_pendingSSLHandshakes.erase(i);

        getLog()->onEvent("Socket deleted due to ssl handshake error");
    }
}

void SSLSocketInitiator::onWrite(SocketConnector &connector, socket_handle socket)
{
    SocketConnections::iterator iPendingSSL = m_pendingSSLHandshakes.find(socket);
    if (iPendingSSL != m_pendingSSLHandshakes.end())
    {
        SSLSocketConnection *pSocketConnection = iPendingSSL->second;
        pSocketConnection->unsignal();
        handshakeSSLAndHandleConnection(connector, socket);
        return;
    }

    SocketConnections::iterator i = m_connections.find(socket);
    if (i == m_connections.end())
    {
        return;
    }
    SSLSocketConnection *pSocketConnection = i->second;

    if (pSocketConnection->didReadFromSocketRequestToWrite())
    {
        pSocketConnection->read(connector);
    }

    if (pSocketConnection->processQueue())
    {
        pSocketConnection->unsignal();
    }
}

bool SSLSocketInitiator::onData(SocketConnector &connector, socket_handle socket)
{
    SocketConnections::iterator iPending = m_pendingSSLHandshakes.find(socket);
    if (iPending != m_pendingSSLHandshakes.end())
    {
        handshakeSSLAndHandleConnection(connector, socket);
        return true;
    }

    SocketConnections::iterator i = m_connections.find(socket);
    if (i == m_connections.end())
    {
        return false;
    }
    SSLSocketConnection *pSocketConnection = i->second;

    if (pSocketConnection->didProcessQueueRequestToRead())
    {
        pSocketConnection->processQueue();
        pSocketConnection->signal();
    }

    return pSocketConnection->read(connector);
}

void SSLSocketInitiator::onDisconnect(SocketConnector &, socket_handle socket)
{
    getLog()->onEvent("Socket disconnect " + std::to_string(socket));
    SocketConnections::iterator i = m_connections.find(socket);
    SocketConnections::iterator j = m_pendingConnections.find(socket);
    SocketConnections::iterator k = m_pendingSSLHandshakes.find(socket);

    SSLSocketConnection *pSocketConnection = 0;
    if (i != m_connections.end())
    {
        pSocketConnection = i->second;
    }
    if (j != m_pendingConnections.end())
    {
        pSocketConnection = j->second;
    }
    if (k != m_pendingSSLHandshakes.end())
    {
        pSocketConnection = k->second;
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

    if (pSession)
    {
        pSession->disconnect();
        setDisconnected(pSession->getSessionID());
    }

    delete pSocketConnection;
    m_connections.erase(socket);
    m_pendingConnections.erase(socket);
    m_pendingSSLHandshakes.erase(socket);
}

void SSLSocketInitiator::onError(SocketConnector &connector)
{
    getLog()->onEvent("Socket error " + socket_get_last_error());
    onTimeout(connector);
}

void SSLSocketInitiator::onTimeout(SocketConnector &)
{
    time_t now;
    ::time(&now);

    disconnectPendingSSLHandshakesThatTakeTooLong(now);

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
    if (now != m_lastConnect)
    {
        m_lastConnect = now;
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

void SSLSocketInitiator::disconnectPendingSSLHandshakesThatTakeTooLong(time_t now)
{
    SocketConnections::iterator iPendingSSL;
    for (iPendingSSL = m_pendingSSLHandshakes.begin(); iPendingSSL != m_pendingSSLHandshakes.end();)
    {
        FIX::SSLSocketConnection *pSocketConnection = iPendingSSL->second;

        if (pSocketConnection->getSecondsFromHandshakeStart(now) > 10)
        {
            getLog()->onEvent("SSL Handshake took too long to complete");

            setDisconnected(pSocketConnection->getSession()->getSessionID());

            Session *pSession = pSocketConnection->getSession();
            if (pSession)
            {
                pSession->disconnect();
                setDisconnected(pSession->getSessionID());
            }

            delete pSocketConnection;

            iPendingSSL = m_pendingSSLHandshakes.erase(iPendingSSL);
        }
        else
        {
            ++iPendingSSL;
        }
    }
}

int SSLSocketInitiator::passwordHandleCallback(char *buf, size_t bufsize, int verify)
{
    if (m_password.length() >= bufsize)
    {
        return -1;
    }

    memcpy(buf, m_password.c_str(), m_password.length());
    buf[m_password.length()] = '\0';
    return m_password.length();
}
} // namespace FIX

#endif
