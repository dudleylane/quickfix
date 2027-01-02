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
#include "Session.h"
#include "Settings.h"
#include "ThreadedSSLSocketInitiator.h"
#include "UtilitySSL.h"

#include <chrono>
#include <fcntl.h>
#include <poll.h>

namespace FIX
{
namespace
{
// #255: set on a thread of this transport whose own stop() -- made from a callback it runs -- left it running, its
// entry kept in m_threads. As it ends it takes itself out of the stopped transport, unless a later stop() has taken
// the entry to join it; any other thread of a stopped transport leaves its entry to the stop() that joins it.
thread_local bool t_leftByOwnStop = false;

// What a connection thread starts from. The source travels here, for the thread to bind, because
// ThreadedSSLSocketConnection has no member to keep it in, and adding one would change an exported class's layout.
struct ConnectionStart
{
    ThreadedSSLSocketInitiator *initiator;
    ThreadedSSLSocketConnection *connection;
    std::string sourceAddress;
    int sourcePort;
};
} // namespace

int ThreadedSSLSocketInitiator::passwordHandleCB(char *buf, int bufsize, int verify, void *instance)
{
    return reinterpret_cast<ThreadedSSLSocketInitiator *>(instance)->passwordHandleCallback(buf, bufsize, verify);
}

ThreadedSSLSocketInitiator::ThreadedSSLSocketInitiator(Application &application, MessageStoreFactory &factory,
                                                       const SessionSettings &settings) EXCEPT(ConfigError)
    : Initiator(application, factory, settings), m_lastConnect(0), m_reconnectInterval(30), m_noDelay(false),
      m_sendBufSize(0), m_rcvBufSize(0), m_sslInit(false), m_ctx(0), m_cert(0), m_key(0)
{
    socket_init();
}

ThreadedSSLSocketInitiator::ThreadedSSLSocketInitiator(Application &application, MessageStoreFactory &factory,
                                                       const SessionSettings &settings, LogFactory &logFactory)
    EXCEPT(ConfigError)
    : Initiator(application, factory, settings, logFactory), m_lastConnect(0), m_reconnectInterval(30),
      m_noDelay(false), m_sendBufSize(0), m_rcvBufSize(0), m_sslInit(false), m_ctx(0), m_cert(0), m_key(0)
{
    socket_init();
}

ThreadedSSLSocketInitiator::~ThreadedSSLSocketInitiator()
{
    if (m_sslInit)
    {
        SSL_CTX_free(m_ctx);
        m_ctx = 0;
        ssl_term();
    }

    socket_term();
}

void ThreadedSSLSocketInitiator::onConfigure(const SessionSettings &s) EXCEPT(ConfigError)
{
    // The socket options and the hosts are read from each session's settings when it connects (#150, #170, #365);
    // check every value now.
    rejectSocketQueuedWrites(s, "ThreadedSSLSocketInitiator");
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

void ThreadedSSLSocketInitiator::onInitialize(const SessionSettings &s) EXCEPT(RuntimeError)
{
    if (m_sslInit)
    {
        return;
    }

    ssl_init();

    std::string errStr;

    /* set up the application context */
    if ((m_ctx = createSSLContext(false, m_settings, errStr)) == 0)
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
    else if (!loadSSLCert(m_ctx, false, m_settings, getLog(), ThreadedSSLSocketInitiator::passwordHandleCB, this,
                          errStr))
    {
        ssl_term();
        throw RuntimeError(errStr);
    }

    int verifyLevel;
    if (!loadCAInfo(m_ctx, false, m_settings, getLog(), errStr, verifyLevel))
    {
        ssl_term();
        throw RuntimeError(errStr);
    }

    loadCRLInfo(m_ctx, m_settings, getLog(), errStr);
    if (!errStr.empty())
    {
        ssl_term();
        throw RuntimeError(errStr);
    }

    m_sslInit = true;
}

void ThreadedSSLSocketInitiator::onStart()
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

bool ThreadedSSLSocketInitiator::onPoll()
{
    // As ThreadedSocketInitiator::onPoll() (#280): the connect() pass onStart()'s loop makes, once a wall-clock second,
    // until the initiator is stopped; still false.
    const time_t second = ::time(0);
    if (second != m_lastConnect && !isStopped())
    {
        m_lastConnect = second;
        connect();
    }
    return false;
}

void ThreadedSSLSocketInitiator::onStop()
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

    // Nothing is closed, and no SSL object touched, until its thread has been
    // joined: a connection thread may be inside SSL_read, and an SSL object is not
    // safe for concurrent use (#27). Shutting a socket down is what wakes its
    // thread -- only the read side for a connection, so the write side stays open
    // for the close_notify sent once the thread is gone.
    for (i = threads.begin(); i != threads.end(); ++i)
    {
        ::shutdown(i->first.first, i->first.second != 0 ? SHUT_RD : SHUT_RDWR);
    }
    for (i = threads.begin(); i != threads.end(); ++i)
    {
        if (thread_is_self(i->second))
        {
            // Left running above, its SSL object still in use. Shut down with the rest, so that its loop ends once the
            // callback returns; the object is freed, closing the socket, when the thread is retired.
            continue;
        }
        thread_join(i->second);
        ssl_socket_close(i->first.first, i->first.second);
        if (i->first.second != 0)
        {
            SSL_free(i->first.second);
        }
    }
    threads.clear();
}

void ThreadedSSLSocketInitiator::doConnect(const SessionID &s, const Dictionary &d)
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

        socket_handle socket = socket_createConnector();
        if (socket == INVALID_SOCKET_HANDLE)
        {
            BIO_free(sbio);
            SSL_free(ssl);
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

        BIO_set_fd(sbio, socket, BIO_CLOSE); // unfortunately OpenSSL uses int for socket handles
        SSL_set_bio(ssl, sbio, sbio);

        // Set SNI hostname for TLS connections
        ssl_set_sni_hostname(ssl, host.address, log);
        ssl_set_peer_host(ssl, host.address, log);

        ThreadedSSLSocketConnection *pConnection =
            new ThreadedSSLSocketConnection(s, socket, ssl, host.address, host.port, getLog());

        if (!pConnection->getSession())
        {
            // The session could not take the connection, and its log says why.
            delete pConnection;
            SSL_free(ssl);
            log->onEvent("Connection failed");
            return;
        }

        ConnectionStart *start = new ConnectionStart{this, pConnection, host.sourceAddress, host.sourcePort};

        {
            // The thread waits for this lock before it reports anything, so the session is pending before then.
            Locker l(m_mutex);
            thread_id thread;
            // Not once stopped: stop() sets m_stop before onStop() takes m_threads under this lock, and a thread
            // spawned after that would never be joined (#113). Checked here, in the hold that records the thread, since
            // connect() no longer runs under this lock (#264).
            if (!isStopped() && thread_spawn(&socketThread, start, thread))
            {
                addThread(SocketKey(socket, ssl), thread);
                setPending(s);
            }
            else
            {
                delete start;
                pConnection->disconnect();
                delete pConnection;
                SSL_free(ssl);
                setDisconnected(s);
            }
        }
    }
    catch (std::exception &ex)
    {
        getLog()->onEvent(s.toString() + ": " + ex.what());
    }
}

void ThreadedSSLSocketInitiator::addThread(SocketKey s, thread_id t)
{
    Locker l(m_mutex);

    m_threads[s] = t;
}

void ThreadedSSLSocketInitiator::removeThread(SocketKey s)
{
    Locker l(m_mutex);
    SocketToThread::iterator i = m_threads.find(s);

    if (i != m_threads.end())
    {
        thread_detach(i->second);
        if (i->first.second != 0)
        {
            SSL_free(i->first.second);
        }
        m_threads.erase(i);
    }
}

THREAD_PROC ThreadedSSLSocketInitiator::socketThread(void *p)
{
    ConnectionStart *start = static_cast<ConnectionStart *>(p);

    ThreadedSSLSocketInitiator *pInitiator = start->initiator;
    TransportThread own(static_cast<const Initiator *>(pInitiator)); // stop() must not wait on this thread (#174)
    ThreadedSSLSocketConnection *pConnection = start->connection;
    FIX::SessionID sessionID = pConnection->getSession()->getSessionID();
    FIX::Session *pSession = FIX::Session::lookupSession(sessionID);
    socket_handle socket = pConnection->getSocket();
    const std::string sourceAddress = start->sourceAddress;
    const int sourcePort = start->sourcePort;
    delete start;

    pInitiator->lock();

    // The source is bound here, on the connection's thread, as resolving a name may block, as ThreadedSocketConnection
    // binds it. One that cannot be resolved, bound, or connected from fails the attempt, with the reason in the
    // session's log. This transport never bound one before (#245).
    const bool sourced = !sourceAddress.empty() || sourcePort != 0;
    std::string failure = sourced ? socket_bindSource(socket, sourceAddress, sourcePort) : "";
    bool connected = false;
    if (failure.empty())
    {
        connected = pConnection->connect();
        if (!connected && errno == ETIMEDOUT)
        {
            failure = "Timed out waiting for the connection";
        }
        else if (!connected && sourced)
        {
            failure = socket_sourceConnectError(sourceAddress, sourcePort);
        }
    }
    if (!connected)
    {
        if (!failure.empty())
        {
            (pSession ? pSession->getLog() : pInitiator->getLog())->onEvent(failure);
        }
        pInitiator->getLog()->onEvent("Connection failed");
        pConnection->disconnect();
        SSL *ssl = pConnection->sslObject();
        delete pConnection;
        // While registered: once removeThread() has detached this thread, onStop()
        // no longer waits for it, and the initiator may be destroyed under it.
        pInitiator->setDisconnected(sessionID);
        pInitiator->removeThread(SocketKey(socket, ssl));
        return 0;
    }

    // Do the SSL handshake, stepped on the socket made non-blocking for it, as acceptSSLConnection() steps an
    // acceptor's: SSL_connect() returns SSL_ERROR_WANT_READ or SSL_ERROR_WANT_WRITE until the server has answered, and
    // the thread waits for the socket in poll(), up to ten seconds from the start, as long as the reactor initiator and
    // the acceptors give a handshake (#248). On the blocking socket, a server that accepted the connection and never
    // answered held the thread in SSL_connect() for as long as the initiator ran, and a socket timeout would not bound
    // it: one call reads until it has a whole record, however slowly it comes. A signal handler without SA_RESTART
    // interrupts poll(), which then waits for the time left (#249). A stop() shuts the read side down, which wakes a
    // wait to read and fails the handshake; a wait to write, for a server that does not read, ends at the deadline.
    const int socketFlags = ::fcntl(socket, F_GETFL, 0);
    ::fcntl(socket, F_SETFL, socketFlags | O_NONBLOCK);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    int rc = 0;
    int err = SSL_ERROR_NONE;
    bool tooLong = false;
    {
        PeerCertificateNotes certificate(pConnection->sslObject());
        for (;;)
        {
            ERR_clear_error();
            rc = SSL_connect(pConnection->sslObject());
            err = rc <= 0 ? SSL_get_error(pConnection->sslObject(), rc) : SSL_ERROR_NONE;
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
            {
                break;
            }
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0)
            {
                tooLong = true;
                break;
            }
            pollfd ready = {socket, static_cast<short>(err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT), 0};
            if (::poll(&ready, 1, static_cast<int>(left.count())) < 0 && errno != EINTR)
            {
                break;
            }
        }
        const std::vector<std::string> reasons = sslFailureReasons(err);
        ::fcntl(socket, F_SETFL, socketFlags);
        if (rc <= 0)
        {
            pInitiator->getLog()->onEvent(tooLong ? std::string("SSL Handshake took too long to complete")
                                                  : "SSL_connect failed with SSL error " + IntConvertor::convert(err));
            for (const std::string &reason : reasons)
            {
                pInitiator->getLog()->onEvent("SSL failure reason: " + reason);
            }
        }
        certificate.log(pInitiator->getLog());
    }
    if (rc <= 0)
    {
        pConnection->disconnect();
        SSL *ssl = pConnection->sslObject();
        delete pConnection;
        // While registered: once removeThread() has detached this thread, onStop()
        // no longer waits for it, and the initiator may be destroyed under it.
        pInitiator->setDisconnected(sessionID);
        pInitiator->removeThread(SocketKey(socket, ssl));
        return 0;
    }

    pInitiator->setConnected(sessionID);
    pInitiator->getLog()->onEvent("Connection succeeded");

    if (const Dictionary *settings = pInitiator->getSessionSettings(sessionID))
    {
        pinThisThread(*settings, pSession->getLog());
    }

    pSession->next(UtcTimeStamp::now());

    while (pConnection->read())
    {
    }

    SSL *ssl = pConnection->sslObject();
    delete pConnection;
    // setDisconnected first, while onStop() would still join this thread; after
    // removeThread() the initiator may be gone.
    pInitiator->setDisconnected(sessionID);
    // Stopped, the entry is the joining stop()'s -- unless this thread's own stop() left it running (#255).
    if (!pInitiator->isStopped() || t_leftByOwnStop)
    {
        pInitiator->removeThread(SocketKey(socket, ssl));
    }
    return 0;
}

int ThreadedSSLSocketInitiator::passwordHandleCallback(char *buf, size_t bufsize, int verify)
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
