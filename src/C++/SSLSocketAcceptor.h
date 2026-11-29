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

/* -*- C++ -*- */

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

#ifndef FIX_SSLSOCKETACCEPTOR_H
#define FIX_SSLSOCKETACCEPTOR_H

// Defines HAVE_SSL for a program built against an SSL-enabled install (#63); within the library's
// own build, and in builds with no build tree, config.h or -DHAVE_SSL does instead.
#ifndef SWIG // SWIG cannot evaluate __has_include; the wrappers' builds pass -DHAVE_SSL=1 themselves
#if __has_include("QuickFIXBuildConfig.h")
#include "QuickFIXBuildConfig.h"
#endif
#endif

#ifndef HAVE_SSL
#error SSLSocketAcceptor.h included, but HAVE_SSL not defined
#endif

#ifdef HAVE_SSL

#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786 4290)
#endif

#include "Acceptor.h"
#include "SSLSocketConnection.h"
#include "SocketServer.h"

namespace FIX
{
/// Socket implementation of Acceptor.
class SSLSocketAcceptor : public Acceptor, SocketServer::Strategy
{
    friend class SSLSocketConnection;

public:
    SSLSocketAcceptor(Application &, MessageStoreFactory &, const SessionSettings &) EXCEPT(ConfigError);
    SSLSocketAcceptor(Application &, MessageStoreFactory &, const SessionSettings &, LogFactory &) EXCEPT(ConfigError);

    virtual ~SSLSocketAcceptor();

    void setPassword(const std::string &pwd) { m_password.assign(pwd); }

    int passwordHandleCallback(char *buf, size_t bufsize, int verify);

    static int passPhraseHandleCB(char *buf, int bufsize, int verify, void *instance);

private:
    bool readSettings(const SessionSettings &);

    typedef std::set<SessionID> Sessions;
    typedef std::map<int, Sessions> PortToSessions;
    typedef std::map<socket_handle, SSLSocketConnection *> SocketConnections;

    // A connection whose TLS handshake has not completed yet. The reactor steps
    // it whenever its socket is ready, and it becomes a connection proper once
    // the handshake completes and the client passes checkSSLClient().
    struct PendingHandshake
    {
        SSLSocketConnection *connection;
        int port;
    };
    typedef std::map<socket_handle, PendingHandshake> PendingHandshakes;
    enum HandshakeStep
    {
        HANDSHAKE_IN_PROGRESS,
        HANDSHAKE_FAILED,
        HANDSHAKE_COMPLETE
    };

    void onConfigure(const SessionSettings &) EXCEPT(ConfigError);
    void onInitialize(const SessionSettings &) EXCEPT(RuntimeError);

    void onStart();
    bool onPoll();
    void onStop();
    bool pollDrainsStop() const { return true; }

    void onConnect(SocketServer &, socket_handle, socket_handle);
    void onWrite(SocketServer &, socket_handle);
    bool onData(SocketServer &, socket_handle);
    void onDisconnect(SocketServer &, socket_handle);
    void onError(SocketServer &);
    void onTimeout(SocketServer &);

    HandshakeStep stepHandshake(SSLSocketConnection *);
    bool advanceHandshake(SocketServer &, PendingHandshakes::iterator);
    void abandonHandshake(SocketServer &, PendingHandshakes::iterator, const std::string &reason);
    /// Disconnect every remaining connection's session through the normal path, so it drops the
    /// connection as its responder, then delete the connections. Must run while the server and
    /// its monitor still exist.
    void disconnectRemaining();
    /// Accepted connections still in their handshake, or past it but without a
    /// session that has received a logon.
    size_t pendingConnections() const;
    void expireSetup();

    SocketServer *m_pServer;
    PortToSessions m_portToSessions;
    SocketConnections m_connections;
    PendingHandshakes m_pendingHandshakes;
    time_t m_lastSetupSweep;
    // #203: the deadline for the stopped-poll() logout drain, armed once on
    // entering the stopped state; 0 when not draining.
    time_t m_stopStart = 0;

    bool m_sslInit;
    int m_verify;
    SSL_CTX *m_ctx;
    X509_STORE *m_revocationStore;
    std::string m_password;
};
/*! @} */
} // namespace FIX

#endif
#endif // FIX_SSLSOCKETACCEPTOR_H
