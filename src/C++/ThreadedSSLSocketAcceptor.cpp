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
#include "ThreadedSSLSocketAcceptor.h"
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

int ThreadedSSLSocketAcceptor::passPhraseHandleCB(char *buf, int bufsize, int verify, void *instance)
{
    return reinterpret_cast<ThreadedSSLSocketAcceptor *>(instance)->passwordHandleCallback(buf, bufsize, verify);
}

ThreadedSSLSocketAcceptor::ThreadedSSLSocketAcceptor(Application &application, MessageStoreFactory &factory,
                                                     const SessionSettings &settings) EXCEPT(ConfigError)
    : Acceptor(application, factory, settings), m_sslInit(false), m_verify(SSL_CLIENT_VERIFY_NOTSET), m_ctx(0),
      m_revocationStore(0)
{
    socket_init();
}

ThreadedSSLSocketAcceptor::ThreadedSSLSocketAcceptor(Application &application, MessageStoreFactory &factory,
                                                     const SessionSettings &settings, LogFactory &logFactory)
    EXCEPT(ConfigError)
    : Acceptor(application, factory, settings, logFactory), m_sslInit(false), m_verify(SSL_CLIENT_VERIFY_NOTSET),
      m_ctx(0), m_revocationStore(0)
{
    socket_init();
}

ThreadedSSLSocketAcceptor::~ThreadedSSLSocketAcceptor()
{
    if (m_sslInit)
    {
        SSL_CTX_free(m_ctx);
        m_ctx = 0;
        ssl_term();
    }

    socket_term();
}

void ThreadedSSLSocketAcceptor::onConfigure(const SessionSettings &s) EXCEPT(ConfigError)
{
    std::set<SessionID> sessions = s.getSessions();
    std::set<SessionID>::iterator i;
    for (i = sessions.begin(); i != sessions.end(); ++i)
    {
        const Dictionary &settings = s.get(*i);
        getPortSetting(settings, SOCKET_ACCEPT_PORT, true);
        if (settings.has(SOCKET_REUSE_ADDRESS))
        {
            settings.getBool(SOCKET_REUSE_ADDRESS);
        }
    }
    rejectSocketQueuedWrites(s, "ThreadedSSLSocketAcceptor");
    checkSocketOptionsPerPort(s);
}

void ThreadedSSLSocketAcceptor::onInitialize(const SessionSettings &s) EXCEPT(RuntimeError)
{
    if (!m_sslInit)
    {

        ssl_init();

        std::string errStr;

        /* set up the application context */
        if ((m_ctx = createSSLContext(true, m_settings, errStr)) == 0)
        {
            ssl_term();
            throw RuntimeError(errStr);
        }

        if (!loadSSLCert(m_ctx, true, m_settings, getLog(), ThreadedSSLSocketAcceptor::passPhraseHandleCB, this,
                         errStr))
        {
            ssl_term();
            throw RuntimeError(errStr);
        }

        if (!loadCAInfo(m_ctx, true, m_settings, getLog(), errStr, m_verify))
        {
            ssl_term();
            throw RuntimeError(errStr);
        }

        m_revocationStore = loadCRLInfo(m_ctx, m_settings, getLog(), errStr);
        if (!m_revocationStore && !errStr.empty())
        {
            ssl_term();
            throw RuntimeError(errStr);
        }

        m_sslInit = true;
    }

    uint16_t port = 0;
    std::set<int> ports;

    // The listeners this call has filed in m_sockets, released if the loop does not reach its end -- a port that fails
    // to bind -- as in ThreadedSocketAcceptor (#247): only those still filed, and never the rest of m_sockets.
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

    std::set<SessionID> sessions = s.getSessions();
    std::set<SessionID>::iterator i = sessions.begin();
    for (; i != sessions.end(); ++i)
    {
        const Dictionary &settings = s.get(*i);
        port = getPortSetting(settings, SOCKET_ACCEPT_PORT, true);

        m_portToSessions[port].insert(*i);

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

void ThreadedSSLSocketAcceptor::onStart()
{
    Sockets sockets;
    {
        Locker l(m_mutex);
        sockets = m_sockets;
    }
    Sockets::iterator i;
    for (i = sockets.begin(); i != sockets.end(); ++i)
    {
        Locker l(m_mutex);
        // This runs on start()'s own thread, so stop() can come first. It sets m_stop
        // before onStop() takes m_threads under this lock, and a thread made after that
        // would never be joined and would outlive the acceptor (#113).
        if (isStopped())
        {
            return;
        }
        int port = m_socketToPort[*i];
        AcceptorThreadInfo *info = new AcceptorThreadInfo(this, *i, port);
        thread_id thread;
        thread_spawn(&socketAcceptorThread, info, thread);
        addThread(SocketKey(*i, 0), thread);
    }
}

bool ThreadedSSLSocketAcceptor::onPoll() { return false; }

void ThreadedSSLSocketAcceptor::onStop()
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
    // A listener stop() reached before its accept thread was made has no thread to close it.
    for (const Sockets::value_type &listener : listeners)
    {
        if (threads.find(SocketKey(listener, 0)) == threads.end())
        {
            ssl_socket_close(listener, 0);
        }
    }
}

void ThreadedSSLSocketAcceptor::addThread(SocketKey s, thread_id t)
{
    Locker l(m_mutex);

    m_threads[s] = t;
}

void ThreadedSSLSocketAcceptor::removeThread(SocketKey s)
{
    Locker l(m_mutex);
    SocketToThread::iterator i = m_threads.find(s);
    if (i != m_threads.end())
    {
        thread_detach(i->second);
        if (i->first.second != 0)
        {
            SSL_free(i->first.second); // its BIO closes the socket
        }
        else
        {
            // A listener, which no SSL object owns: its accept thread retires itself only when its own stop() left it
            // running (#255), and the listener goes with it.
            socket_close(i->first.first);
        }
        m_threads.erase(i);
    }
}

THREAD_PROC ThreadedSSLSocketAcceptor::socketAcceptorThread(void *p)
{
    AcceptorThreadInfo *info = reinterpret_cast<AcceptorThreadInfo *>(p);

    ThreadedSSLSocketAcceptor *pAcceptor = info->m_pAcceptor;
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

        SSL *ssl = SSL_new(pAcceptor->sslContext());
        ThreadedSSLSocketConnection *pConnection =
            new ThreadedSSLSocketConnection(socket, ssl, sessions, pAcceptor->getLog());
        SSL_clear(ssl);
        BIO *sBio = BIO_new_socket(socket, BIO_CLOSE); // unfortunately OpenSSL uses int as socket handle
        SSL_set_bio(ssl, sBio, sBio);
        SSL_set_verify_result(ssl, X509_V_OK);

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
            // -- so it is closed here instead (freeing the SSL object closes it, through its BIO), and accepting ends.
            if (pAcceptor->isStopped())
            {
                delete info;
                delete pConnection;
                SSL_free(ssl);
                break;
            }

            thread_id thread;
            ++pAcceptor->m_pendingConnections; // the connection thread gives it back
            if (!thread_spawn(&socketConnectionThread, info, thread))
            {
                --pAcceptor->m_pendingConnections;
                delete info;
                delete pConnection;
                SSL_free(ssl);
            }
            else
            {
                pAcceptor->addThread(SocketKey(socket, ssl), thread);
            }
        }
    }

    // Stopped, the entry is the joining stop()'s -- unless this thread's own stop() left it running (#255).
    if (!pAcceptor->isStopped() || t_leftByOwnStop)
    {
        pAcceptor->removeThread(SocketKey(s, 0));
    }

    return 0;
}

THREAD_PROC ThreadedSSLSocketAcceptor::socketConnectionThread(void *p)
{
    ConnectionThreadInfo *info = reinterpret_cast<ConnectionThreadInfo *>(p);

    ThreadedSSLSocketAcceptor *pAcceptor = info->m_pAcceptor;
    ThreadedSSLSocketConnection *pConnection = info->m_pConnection;
    TransportThread own(static_cast<const Acceptor *>(pAcceptor)); // stop() must not wait on this thread (#174)
    delete info;

    socket_handle socket = pConnection->getSocket();

    int refused = 0;
    {
        PeerCertificateNotes certificate(pConnection->sslObject());
        refused = acceptSSLConnection(pConnection->getSocket(), pConnection->sslObject(), pAcceptor->getLog(),
                                      pAcceptor->m_verify);
        certificate.log(pAcceptor->getLog());
    }
    if (refused != 0)
    {
        if (pAcceptor->getLog())
        {
            pAcceptor->getLog()->onEvent("Failed to accept new SSL connection");
        }
        --pAcceptor->m_pendingConnections;
        SSL *ssl = pConnection->sslObject();
        delete pConnection;
        // Stopped, the entry is the joining stop()'s -- unless this thread's own stop() left it running (#255).
        if (!pAcceptor->isStopped() || t_leftByOwnStop)
        {
            pAcceptor->removeThread(SocketKey(socket, ssl));
        }
        return 0;
    }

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
    SSL *ssl = pConnection->sslObject();
    delete pConnection;
    // Stopped, the entry is the joining stop()'s -- unless this thread's own stop() left it running (#255).
    if (!pAcceptor->isStopped() || t_leftByOwnStop)
    {
        pAcceptor->removeThread(SocketKey(socket, ssl));
    }
    return 0;
}

int ThreadedSSLSocketAcceptor::passwordHandleCallback(char *buf, size_t bufsize, int verify)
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
