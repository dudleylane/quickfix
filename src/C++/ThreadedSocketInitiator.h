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

#ifndef FIX_THREADEDSOCKETINITIATOR_H
#define FIX_THREADEDSOCKETINITIATOR_H

#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786 4290)
#endif

#include "HostDetailsProvider.h"
#include "Initiator.h"
#include "ThreadedSocketConnection.h"
#include <map>

namespace FIX
{
/*! \addtogroup user
 *  @{
 */
/// Threaded Socket implementation of Initiator.
class ThreadedSocketInitiator : public Initiator
{
public:
    ThreadedSocketInitiator(Application &, MessageStoreFactory &, const SessionSettings &) EXCEPT(ConfigError);
    ThreadedSocketInitiator(Application &, MessageStoreFactory &, const SessionSettings &, LogFactory &)
        EXCEPT(ConfigError);

    virtual ~ThreadedSocketInitiator();

private:
    typedef std::map<socket_handle, thread_id> SocketToThread;
    typedef std::pair<ThreadedSocketInitiator *, ThreadedSocketConnection *> ThreadPair;

    void onConfigure(const SessionSettings &) EXCEPT(ConfigError);
    void onInitialize(const SessionSettings &) EXCEPT(RuntimeError);

    void onStart();
    bool onPoll();
    void onStop();

    void doConnect(const SessionID &s, const Dictionary &d);

    void addThread(socket_handle s, thread_id t);
    void removeThread(socket_handle s);
    void lock() { Locker l(m_mutex); }
    static THREAD_PROC socketThread(void *p);

    HostDetailsProvider m_hostDetailsProvider;
    // The wall-clock second of onPoll()'s last connect() pass (#280); each session's own reconnect timing is in
    // Initiator (#125). m_reconnectInterval is unused since #125, kept so the layout does not change before the next
    // soname bump.
    time_t m_lastConnect;
    int m_reconnectInterval;
    bool m_noDelay;    // unused since #150, which reads SocketNodelay per session; kept for the class layout
    int m_sendBufSize; // unused since #170, which reads it per session; kept for the class layout
    int m_rcvBufSize;  // unused since #170, which reads it per session; kept for the class layout
    SocketToThread m_threads;
    Mutex m_mutex;
};
/*! @} */
} // namespace FIX

#endif // FIX_THREADEDSOCKETINITIATOR_H
