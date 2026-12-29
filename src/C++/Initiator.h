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

#ifndef FIX_INITIATOR_H
#define FIX_INITIATOR_H

#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786 4290)
#endif

#include "Application.h"
#include "Exceptions.h"
#include "Log.h"
#include "MessageStore.h"
#include "Mutex.h"
#include "Responder.h"
#include "Session.h"
#include "SessionSettings.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace FIX
{
class Client;

/**
 * Base for classes which act as an initiator for establishing connections.
 *
 * Most users will not need to implement one of these.  The default
 * SocketInitiator implementation will be used in most cases.
 */
class Initiator
{
public:
    Initiator(Application &, MessageStoreFactory &, const SessionSettings &) EXCEPT(ConfigError);
    Initiator(Application &, MessageStoreFactory &, const SessionSettings &, LogFactory &) EXCEPT(ConfigError);

    virtual ~Initiator();

    /// Start initiator.
    /// With an HttpAcceptPort, start() also counts the initiator in with the process's admin server, as
    /// Acceptor::start() does, and stop() counts it out again. block() and poll() neither count a transport in nor,
    /// since #287, out: they run no admin server.
    void start() EXCEPT(ConfigError, RuntimeError);
    /// Block on the initiator
    void block() EXCEPT(ConfigError, RuntimeError);
    /// Poll the initiator. The first call initializes it and connects its sessions, as does the first after a start()
    /// or block() run has stopped (#221); one made while a stop() is still under way returns false instead, and leaves
    /// that to the next (#251). A reactor initiator (SocketInitiator, SSLSocketInitiator) then runs one pass of its
    /// event loop, and returns true until it is stopped. After a stop(), forced or not (#232), the next polls finish
    /// the stop (#221) and return false once it is done, and so does every poll() after that, connecting nothing: the
    /// initiator stays stopped until a start() or block(), so a loop that keeps polling after false never undoes its
    /// own stop() (#235).
    /// A threaded initiator (ThreadedSocketInitiator, ThreadedSSLSocketInitiator) never returns true from poll(): each
    /// session runs on a thread of its own, between polls, until stop(). A poll() reconnects instead, as start() does:
    /// once a wall-clock second, it starts again a session that is down -- its attempt failed, or its connection
    /// dropped -- once the session's own ReconnectInterval has passed (#280). So poll one on after false for as long as
    /// it should run: a loop that polls only while poll() returns true polls it once, and a session that then goes down
    /// stays down.
    /// Like start()'s, a first poll()'s initialization is waited for by a stop() from another thread, and cancelled by
    /// one from its own callbacks -- an SSL initiator's Log events -- in which case poll() stops the initiator once it
    /// has initialized. Its first connect() pass comes after that, and is stopped as any later one is (#233, #253).
    bool poll() EXCEPT(ConfigError, RuntimeError);

    /// Stop initiator. force skips stop()'s own wait, up to 10 s, for the sessions to log out first. A reactor
    /// initiator poll() drives makes no such wait: stop(), forced or not, leaves the logout to the polls after it
    /// (#221, #232).
    void stop(bool force = false);

    /// Check to see if any sessions are currently logged on
    bool isLoggedOn() const;

    Session *getSession(const SessionID &sessionID, Responder &);

    const std::set<SessionID> &getSessions() const { return m_sessionIDs; }
    Session *getSession(const SessionID &sessionID) const;
    const Dictionary *const getSessionSettings(const SessionID &sessionID) const;

    bool has(const SessionID &id) const { return m_sessions.find(id) != m_sessions.end(); }

    bool isStopped() const { return m_stop; }

public:
    Application &getApplication() const { return m_application; }
    MessageStoreFactory &getMessageStoreFactory() const { return m_messageStoreFactory; }

    Log *getLog()
    {
        if (m_pLog)
        {
            return m_pLog;
        }
        return &m_nullLog;
    }

protected:
    void setPending(const SessionID &);
    void setConnected(const SessionID &);
    void setDisconnected(const SessionID &);

    bool isPending(const SessionID &) const;
    bool isConnected(const SessionID &) const;
    bool isDisconnected(const SessionID &) const;
    /// Whether the session's last attempt to connect has led to no logon, for doConnect()'s choice of a host (#369).
    bool lastAttemptFailed(const SessionID &) const;
    /// Whether the session's last attempt to connect began longer ago than its LogonTimeout, for a reactor to end an
    /// attempt that is still waiting for its connection (#370).
    bool connectTimedOut(const SessionID &) const;
    /// Starts each disconnected session whose ReconnectInterval has passed since
    /// its last attempt; the transports call it on every tick.
    void connect();
    /// A session's ReconnectInterval in seconds: its own, [DEFAULT]'s, or 30.
    static int reconnectInterval(const Dictionary &);

private:
    void initialize() EXCEPT(ConfigError);

    /// Implemented to configure acceptor
    virtual void onConfigure(const SessionSettings &) EXCEPT(ConfigError) {};
    /// Implemented to initialize initiator
    virtual void onInitialize(const SessionSettings &) EXCEPT(RuntimeError) {};
    /// Implemented to start connecting to targets.
    virtual void onStart() = 0;
    /// Implemented to connect and poll for events.
    virtual bool onPoll() = 0;
    /// Implemented to stop a running initiator.
    virtual void onStop() = 0;
    /// Implemented to connect a session to its target.
    virtual void doConnect(const SessionID &, const Dictionary &) = 0;
    /// True on a transport whose onPoll() runs the #221 stopped-logout drain (the reactor initiators); false
    /// otherwise, so stop() tears those down itself.
    virtual bool pollDrainsStop() const { return false; }

    static THREAD_PROC startThread(void *p);
    /// What start() and block() do before configuring: finish a poll()-path stop, then clear m_stop and mark the
    /// initiator as initializing -- unless a stop() is under way, or comes in meanwhile, either of which cancels the
    /// start, once that stop() and the drain it leaves, if any, are finished. Returns whether to go on (#222, #221,
    /// #233, #251).
    bool beginStart();
    /// Ends what beginStart() began, or a first poll()'s first hold: records the thread start() spawned, if any, clears
    /// the initializing mark and wakes a stop() waiting on it. Returns whether a stop() from a thread it owns, or from
    /// poll()'s caller, cancelled the start meanwhile; the caller then stops the initiator (#233, #253).
    bool endStart(thread_id thread);
    /// Joins what a stop() made on one of the initiator's own threads, from a callback it runs, left running (#255),
    /// claiming a stop meanwhile so that another caller waits for it too: the thread start() spawned, left recorded --
    /// unless this is that thread -- and a connection thread onStop() left, which onStop() joins when run again --
    /// unless this is a thread the initiator owns. Called with m_stopMutex held through lock, and returns with it held.
    void joinThreadsLeftByStop(std::unique_lock<std::mutex> &lock);
    /// The last thing the thread running onStart() does: let go of processing, and, if a stop() made on it left it
    /// recorded and no stop() has taken it since, detach itself, since nothing will join it (#255).
    void endThread();

    typedef std::set<SessionID> SessionIDs;
    struct ConnectAttempt
    {
        // When connect() made it, in steady-clock seconds, so each session waits its own ReconnectInterval (#125).
        int time = 0;
        // It has led to no logon. Cleared once the session has been logged on since, or has stopped trying: disabled,
        // outside its hours, or its initiator stopped (#369).
        bool failed = false;
    };
    typedef std::map<SessionID, ConnectAttempt> ConnectAttempts;
    typedef std::map<SessionID, Session *> Sessions;

    Sessions m_sessions;
    SessionIDs m_sessionIDs;
    SessionIDs m_pending;
    SessionIDs m_connected;
    SessionIDs m_disconnected;
    // Each session's last attempt to connect. Under m_mutex. It is the slot of
    // upstream's m_sessionState, which nothing used, so the layout is unchanged.
    ConnectAttempts m_lastConnectAttempt;

    // The thread start() spawned: recorded, and taken by stop(), under m_stopMutex (#233).
    thread_id m_threadid;
    Application &m_application;
    MessageStoreFactory &m_messageStoreFactory;

protected:
    SessionSettings m_settings;

    /// Whether a poll()-path stop() has left its logout to onPoll()'s drain, which has not finished (#221).
    bool pollStopPending() const { return m_pollStopPending; }
    /// Re-enables the sessions a poll()-path stop() disabled for the drain, and ends the drain; onPoll() calls it once
    /// the drain has finished (#221).
    void completePollStop();
    /// For onStop(), when it runs on one of the initiator's connection threads -- a stop() from a callback that thread
    /// runs -- and leaves that thread running, since it cannot join itself: a later stop() from a thread the initiator
    /// does not own runs onStop() again, to join it (#255).
    void setConnectionThreadLeftByStop();

private:
    LogFactory *m_pLogFactory;
    Log *m_pLog;
    NullLog m_nullLog;
    std::atomic<bool> m_processing;
    std::atomic<bool> m_firstPoll;
    std::atomic<bool> m_stop;
    // A stop in progress, claimed under m_stopMutex: a second stop() waits on m_stopDone for it to finish
    // rather than returning while the first still joins the transport's threads (#174).
    std::mutex m_stopMutex;
    std::condition_variable m_stopDone;
    bool m_stopping = false;
    // #255: a stop() made on the thread start() spawned, from a callback it runs, cannot join its own thread, and
    // leaves it recorded in m_threadid. A stop() from another thread joins it, or, if none comes first, it detaches
    // itself as it ends. Guarded by m_stopMutex. Placed in m_stopping's padding: the layout is unchanged.
    bool m_threadLeftByStop = false;
    // #255: onStop() ran on a threaded initiator's connection thread and left it running; a stop() from a thread the
    // initiator does not own runs onStop() again, to join it. Guarded by m_stopMutex. Also in m_stopping's padding.
    bool m_connectionThreadLeftByStop = false;
    // #287: this initiator's start() counted it in with the process's admin server (HttpServer::startGlobal()), and no
    // stop() has counted it out since; stop() counts out only then. Guarded by m_stopMutex. Also in m_stopping's
    // padding.
    bool m_countedByHttpServer = false;
    // #221: on the poll() path stop() leaves these sessions disabled and hands the logout drain to onPoll();
    // completePollStop() re-enables them, and clears m_pollStopPending, when the drain ends. The sessions are guarded
    // by m_stopMutex; the flag is written under it too, and read by onPoll() without it.
    std::vector<Session *> m_pollStopSessions;
    std::atomic<bool> m_pollStopPending{false};
    // #222, #221: a start() or block() has not yet cleared m_stop -- finishing a poll()-path stop takes it up to 5 s --
    // so a stop() now, which finds the transport stopped, would be lost; it sets m_startCancelled instead, and the
    // start returns without starting. A stop() that finds the transport running then does the same (#251): it would
    // otherwise tear the transport down while the start went on to start it. Both guarded by m_stopMutex.
    bool m_starting = false;
    bool m_startCancelled = false;
    // #233: a start() or block() has cleared m_stop and not yet recorded the thread that runs the initiator -- the one
    // start() spawns, or block()'s own, just before onStart(). A stop() then ran onStop() under onInitialize() and had
    // no thread to join, so one from another thread now waits on m_stopDone until this clears; one from a thread the
    // initiator owns, which would wait on itself, cancels the start instead. A first poll() sets it too, for its
    // onConfigure() and onInitialize(), where poll()'s caller cancels as an owned thread does (#253). Guarded by
    // m_stopMutex.
    bool m_initializing = false;
    // #251: the stop() under way hands its teardown to the next poller (#221) -- decided as it begins, and cleared with
    // m_stopping. A start() that meets it under way waits for it and finishes that drain, where a start() that meets
    // any other stop() returns at once. Guarded by m_stopMutex.
    bool m_stopLeavesDrain = false;
    mutable Mutex m_mutex;
};
/*! @} */
} // namespace FIX

#endif // FIX_INITIATOR_H
