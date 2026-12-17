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

#include "SocketConnector.h"
#include "Utility.h"
#ifndef _MSC_VER
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif
#include <iostream>

namespace FIX
{
/// Handles events from SocketMonitor for client connections.
class ConnectorWrapper : public SocketMonitor::Strategy
{
public:
    ConnectorWrapper(SocketConnector &connector, SocketConnector::Strategy &strategy)
        : m_connector(connector), m_strategy(strategy)
    {
    }

private:
    virtual void onConnect(SocketMonitor &, socket_handle socket) override
    {
        m_strategy.onConnect(m_connector, socket);
    }

    virtual void onWrite(SocketMonitor &, socket_handle socket) override { m_strategy.onWrite(m_connector, socket); }

    virtual void onEvent(SocketMonitor &monitor, socket_handle socket) override
    {
        if (!m_strategy.onData(m_connector, socket))
        {
            m_strategy.onDisconnect(m_connector, socket);
            // The strategy's disconnect drops the socket through the connection's session, unless another thread
            // disconnected that session first: its drop, off the thread in block(), could only shut the socket down,
            // and the session no longer answers through the connection. Left registered, the socket would be reported
            // at end of file by every block() -- a CPU spin -- and never closed (#236). Dropped here, it is closed once
            // the drop is reported, as an acceptor's is. When the connection dropped it already, drop() finds it in no
            // set and does nothing.
            monitor.drop(socket);
        }
    }

    virtual void onError(SocketMonitor &monitor, socket_handle socket) override
    {
        // A socket in error is dropped at once -- left registered, poll()
        // reports it on every block(): a CPU spin that re-fires onDisconnect and
        // never closes the fd (upstream 63deeff9). The strategy is told only
        // from the dropped-socket queue, which re-invokes this method on the
        // next block(), where drop() returns false. That is also how it hears
        // of a socket a connection dropped itself when its session ended, so
        // every drop is reported exactly once whoever made it.
        //
        // Upstream 30622fa6 guards the other way, `if (drop) notify`, and that
        // suppresses the self-dropped case: the initiator never deletes the
        // connection or marks the session disconnected, so it never
        // reconnects. SocketConnectorTests' self_dropped_connection_is_reported_once
        // fails under it.
        if (!monitor.drop(socket))
        {
            m_strategy.onDisconnect(m_connector, socket);
        }
    }

    virtual void onError(SocketMonitor &) override { m_strategy.onError(m_connector); }

    virtual void onTimeout(SocketMonitor &) override { m_strategy.onTimeout(m_connector); };

    SocketConnector &m_connector;
    SocketConnector::Strategy &m_strategy;
};

SocketConnector::SocketConnector(int timeout) : m_monitor(timeout) {}

// INVALID_SOCKET_HANDLE if the connect could not be started; the socket enters the monitor only once it has.
socket_handle SocketConnector::connect(const std::string &address, int port, bool noDelay, int sendBufSize,
                                       int rcvBufSize, const std::string &sourceAddress, int sourcePort)
{
    std::string failure;
    return connect(address, port, noDelay, sendBufSize, rcvBufSize, sourceAddress, sourcePort, failure);
}

socket_handle SocketConnector::connect(const std::string &address, int port, bool noDelay, int sendBufSize,
                                       int rcvBufSize, const std::string &sourceAddress, int sourcePort,
                                       std::string &failure)
{
    failure.clear();
    const char *resolved = socket_hostname(address.c_str());
    if (resolved == 0)
    {
        return INVALID_SOCKET_HANDLE;
    }
    const std::string hostname = resolved;

    socket_handle socket = socket_createConnector();
    if (socket == INVALID_SOCKET_HANDLE)
    {
        return INVALID_SOCKET_HANDLE;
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
    // A source that cannot be resolved or bound fails the attempt: going on would connect from wherever the system
    // chose (#245).
    const bool sourced = !sourceAddress.empty() || sourcePort != 0;
    if (sourced)
    {
        failure = socket_bindSource(socket, sourceAddress, sourcePort);
        if (!failure.empty())
        {
            socket_close(socket);
            return INVALID_SOCKET_HANDLE;
        }
    }
    socket_setnonblock(socket);
    if (socket_connect(socket, hostname.c_str(), port) != 0 && errno != EINPROGRESS)
    {
        if (sourced)
        {
            failure = socket_sourceConnectError(sourceAddress, sourcePort);
        }
        socket_close(socket);
        return INVALID_SOCKET_HANDLE;
    }
    m_monitor.addConnect(socket);
    return socket;
}

socket_handle SocketConnector::connect(const std::string &address, int port, bool noDelay, int sendBufSize,
                                       int rcvBufSize, Strategy &strategy)
{
    socket_handle socket = connect(address, port, noDelay, sendBufSize, rcvBufSize, "", 0);
    return socket;
}

void SocketConnector::block(Strategy &strategy, bool poll, double timeout)
{
    ConnectorWrapper wrapper(*this, strategy);
    m_monitor.block(wrapper, poll, timeout);
}
} // namespace FIX
