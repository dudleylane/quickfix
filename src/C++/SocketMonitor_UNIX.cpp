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

#ifndef _MSC_VER

#include "config.h"

#include "SocketMonitor.h"
#include "Utility.h"
#include <algorithm>
#include <chrono>
#include <exception>
#include <iostream>
#include <set>

namespace FIX
{
namespace
{
clock_t monotonicMillis()
{
    return static_cast<clock_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
} // namespace

SocketMonitor::SocketMonitor(int timeout) : m_timeout(timeout)
{
    socket_init();

    std::pair<socket_handle, socket_handle> sockets = socket_createpair();
    m_signal = sockets.first;
    m_interrupt = sockets.second;
    socket_setnonblock(m_signal);
    socket_setnonblock(m_interrupt);
    m_readSockets.insert(m_interrupt);

    m_ticks = monotonicMillis();
}

SocketMonitor::~SocketMonitor()
{
    // The pair that wakes this monitor is closed without the shutdown that socket_close() makes. A process forked from
    // this one has a copy of the pair, which a shutdown would end as well: its monitor would never sleep in poll()
    // again (#339).
    m_readSockets.erase(m_interrupt);
    ::close(m_interrupt);
    ::close(m_signal);

    Sockets::iterator i;
    for (i = m_readSockets.begin(); i != m_readSockets.end(); ++i)
    {
        socket_close(*i);
    }

    // A socket accepted in the last poll pass is still in the connect set; it
    // moves to the read set only on its first POLLOUT (#29). The write set holds
    // nothing that is not in the read set.
    for (i = m_connectSockets.begin(); i != m_connectSockets.end(); ++i)
    {
        if (m_readSockets.find(*i) == m_readSockets.end())
        {
            socket_close(*i);
        }
    }

    // Dropped sockets whose drop was never reported are still open.
    while (!m_dropped.empty())
    {
        socket_close(m_dropped.front());
        m_dropped.pop();
    }

    socket_term();
}

bool SocketMonitor::addConnect(socket_handle s)
{
    socket_setnonblock(s);
    Sockets::iterator i = m_connectSockets.find(s);
    if (i != m_connectSockets.end())
    {
        return false;
    }

    m_connectSockets.insert(s);
    return true;
}

bool SocketMonitor::addRead(socket_handle s)
{
    socket_setnonblock(s);
    Sockets::iterator i = m_readSockets.find(s);
    if (i != m_readSockets.end())
    {
        return false;
    }

    m_readSockets.insert(s);
    return true;
}

bool SocketMonitor::addWrite(socket_handle s)
{
    if (m_readSockets.find(s) == m_readSockets.end())
    {
        return false;
    }

    socket_setnonblock(s);
    Sockets::iterator i = m_writeSockets.find(s);
    if (i != m_writeSockets.end())
    {
        return false;
    }

    m_writeSockets.insert(s);
    return true;
}

bool SocketMonitor::drop(socket_handle s)
{
    const std::thread::id owner = m_owner.load(std::memory_order_acquire);
    if (owner != std::thread::id() && owner != std::this_thread::get_id())
    {
        // Called from outside the thread that blocks on this monitor -- an
        // application thread, or the HTTP admin server resetting a session --
        // which may be walking the sets right now. Shutting the socket down is
        // safe from here and is all the drop needs: the blocking thread sees the
        // hang-up as a read event and drops the socket itself.
        ::shutdown(s, SHUT_RDWR);
        return true;
    }

    Sockets::iterator i = m_readSockets.find(s);
    Sockets::iterator j = m_writeSockets.find(s);
    Sockets::iterator k = m_connectSockets.find(s);

    if (i != m_readSockets.end() || j != m_writeSockets.end() || k != m_connectSockets.end())
    {
        // Shut the socket down now, so the peer sees the FIN when it always did,
        // but keep the descriptor until block() has reported the drop. The report
        // names the socket by number, and a number that is still open cannot be
        // handed to a socket created in the meantime -- by a connect() between
        // block() calls, or an accept() later in the same poll pass -- which the
        // report would otherwise tear down (#26).
        ::shutdown(s, SHUT_RDWR);
        m_readSockets.erase(s);
        m_writeSockets.erase(s);
        m_connectSockets.erase(s);
        m_dropped.push(s);
        return true;
    }
    return false;
}

inline int SocketMonitor::getTimeval(bool poll, double timeout)
{
    if (poll)
    {
        return 0;
    }

    timeout = m_timeout;

    if (!timeout)
    {
        return 0;
    }

    // m_ticks holds milliseconds on a monotonic clock.
    const clock_t now = monotonicMillis();
    const clock_t period = static_cast<clock_t>(timeout * 1000);
    const clock_t elapsed = now - m_ticks;
    if (elapsed >= period || elapsed < 0)
    {
        m_ticks = now;
        return static_cast<int>(period);
    }
    return static_cast<int>(period - elapsed);
}

bool SocketMonitor::sleepIfEmpty(bool poll)
{
    if (poll)
    {
        return false;
    }

    if (m_readSockets.empty() && m_writeSockets.empty() && m_connectSockets.empty())
    {
        process_sleep(m_timeout);
        return true;
    }
    else
    {
        return false;
    }
}

void SocketMonitor::signal(socket_handle socket) { socket_send(m_signal, (char *)&socket, sizeof(socket)); }

void SocketMonitor::unsignal(socket_handle s)
{
    Sockets::iterator i = m_writeSockets.find(s);
    if (i == m_writeSockets.end())
    {
        return;
    }

    m_writeSockets.erase(s);
}

void SocketMonitor::claim() { m_owner.store(std::this_thread::get_id(), std::memory_order_release); }

void SocketMonitor::block(Strategy &strategy, bool should_poll, double timeout)
{
    m_owner.store(std::this_thread::get_id(), std::memory_order_release);

    while (m_dropped.size())
    {
        const socket_handle dropped = m_dropped.front();
        strategy.onError(*this, dropped);
        m_dropped.pop();
        socket_close(dropped); // its report is out, so the number may be reused now
        if (m_dropped.size() == 0)
        {
            return;
        }
    }

    int pfds_size = m_readSockets.size() + m_connectSockets.size() + m_writeSockets.size();
    struct pollfd pfds[pfds_size];
    buildSet(m_readSockets, pfds, POLLPRI | POLLIN);
    buildSet(m_connectSockets, pfds + m_readSockets.size(), POLLOUT | POLLERR);
    buildSet(m_writeSockets, pfds + m_readSockets.size() + m_connectSockets.size(), POLLOUT);

    if (sleepIfEmpty(should_poll))
    {
        strategy.onTimeout(*this);
        return;
    }

    int result;
    do
    {
        result = poll(pfds, pfds_size, getTimeval(should_poll, timeout));
    } while (result < 0 && errno == EINTR);

    if (result == 0)
    {
        strategy.onTimeout(*this);
        return;
    }
    else if (result > 0)
    {
        processPollList(strategy, pfds, pfds_size);
    }
    else
    {
        strategy.onError(*this);
    }
}

void SocketMonitor::processRead(Strategy &strategy, socket_handle socket_fd)
{
    int s = socket_fd;
    if (s == m_interrupt)
    {
        socket_handle socket = 0;
        recv(s, (char *)&socket, sizeof(socket), 0);
        addWrite(socket);
    }
    else
    {
        strategy.onEvent(*this, s);
    }
}

void SocketMonitor::processWrite(Strategy &strategy, socket_handle socket_fd)
{
    socket_handle s = socket_fd;
    if (m_connectSockets.find(s) != m_connectSockets.end())
    {
        m_connectSockets.erase(s);
        m_readSockets.insert(s);
        strategy.onConnect(*this, s);
    }
    else
    {
        strategy.onWrite(*this, s);
    }
}

void SocketMonitor::processError(Strategy &strategy, socket_handle socket_fd) { strategy.onError(*this, socket_fd); }

void SocketMonitor::processPollList(Strategy &strategy, struct pollfd *pfds, unsigned pfds_size)
{
    for (unsigned i = 0; i < pfds_size; ++i)
    {
        // A socket in error is read before it is reported so, since the read says why. A reset reports POLLIN along
        // with POLLERR, but POLLERR alone if poll() comes at the moment the system processes it (#354).
        const bool failedRead = (pfds[i].revents & POLLERR) && m_readSockets.find(pfds[i].fd) != m_readSockets.end();
        if ((pfds[i].revents & POLLIN) || (pfds[i].revents & POLLPRI) || failedRead)
        {
            processRead(strategy, pfds[i].fd);
        }

        // A connect that fails, refused or timed out, reports POLLOUT along with POLLERR. Handled first, the POLLOUT
        // reported the socket connected before it was reported in error, and an initiator logged on into it (#246). A
        // socket still in the connect set is reported in error alone. An accepted one waits there too (#29), and an
        // acceptor's onConnect() does nothing, so the acceptors get the same calls as before.
        const bool failedConnect =
            (pfds[i].revents & POLLERR) && m_connectSockets.find(pfds[i].fd) != m_connectSockets.end();
        if ((pfds[i].revents & POLLOUT) && !failedConnect)
        {
            processWrite(strategy, pfds[i].fd);
        }
        if ((pfds[i].revents & POLLERR))
        {
            processError(strategy, pfds[i].fd);
        }
    }
}

void SocketMonitor::buildSet(const Sockets &sockets, struct pollfd *pfds, short events)
{
    Sockets::const_iterator iter;
    unsigned int i = 0;
    for (iter = sockets.begin(); iter != sockets.end(); ++iter)
    {
        pfds[i].fd = *iter;
        pfds[i].events = events;
        pfds[i].revents = 0;
        i += 1;
    }
}

} // namespace FIX

#endif