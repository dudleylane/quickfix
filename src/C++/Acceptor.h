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

#ifndef FIX_ACCEPTOR_H
#define FIX_ACCEPTOR_H

#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786 4290)
#endif

#include "Application.h"
#include "Exceptions.h"
#include "Log.h"
#include "MessageStore.h"
#include "Responder.h"
#include "SessionSettings.h"
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace FIX
{
class Client;
class Session;

/**
 * Base for classes which act as an acceptor for incoming connections.
 *
 * Most users will not need to implement one of these.  The default
 * SocketAcceptor implementation will be used in most cases.
 */
class Acceptor
{
public:
    Acceptor(Application &, MessageStoreFactory &, const SessionSettings &) EXCEPT(ConfigError);
    Acceptor(Application &, MessageStoreFactory &, const SessionSettings &, LogFactory &) EXCEPT(ConfigError);

    virtual ~Acceptor();

    Log *getLog()
    {
        if (m_pLog)
        {
            return m_pLog;
        }
        return &m_nullLog;
    }

    /// Start acceptor, on a thread of its own. Refused, with a RuntimeError, while another start(), block() or poll()
    /// is processing, and on an acceptor started and not stopped since: by poll() (#222), or by start() or block(),
    /// which a threaded acceptor outlives (#252). One that meets a stop() under way returns without starting (#251).
    /// One whose initialization throws -- a bind failure -- leaves the acceptor stopped, to be started again (#231,
    /// #252).
    /// With an HttpAcceptPort, start() also counts the acceptor in with the process's admin server, which runs while
    /// any transport start() counted in is running, and stop() counts it out again. block() and poll() neither count
    /// a transport in nor, since #287, out: they run no admin server.
    void start() EXCEPT(ConfigError, RuntimeError);
    /// Run the acceptor on the calling thread until it is stopped, refused as start() is. A threaded acceptor
    /// (ThreadedSocketAcceptor, ThreadedSSLSocketAcceptor) runs its listeners on threads of their own, so its block()
    /// returns once they run, as its start() does, and the acceptor runs on until stop() (#252).
    void block() EXCEPT(ConfigError, RuntimeError);
    /// Poll the acceptor. The first call initializes it, as does the first after a start() or block() run has stopped
    /// (#222); one made while a stop() is still under way returns false instead, and leaves that to the next (#251). A
    /// reactor acceptor (SocketAcceptor, SSLSocketAcceptor) then runs one pass of its event loop, and returns true
    /// until it is stopped. After a stop(), forced or not (#232), the next polls finish the stop (#203) and return
    /// false once it is done, and so does every poll() after that, initializing nothing: the acceptor stays stopped,
    /// its port closed, until a start() or block(), so a loop that keeps polling after false never undoes its own
    /// stop() (#235).
    /// A threaded acceptor (ThreadedSocketAcceptor, ThreadedSSLSocketAcceptor) runs under start() or block(), not
    /// poll(): poll() never returns true on it, the first binding its ports but accepting no connection on them, and
    /// stop() closes them.
    /// A first poll() is refused, with a RuntimeError, on an acceptor start() or block() has started and nothing has
    /// stopped since, and like start() leaves the acceptor stopped if its initialization throws (#252). Like start()'s,
    /// its initialization is waited for by a stop() from another thread, and cancelled by one from its own callbacks --
    /// an SSL acceptor's Log events -- in which case poll() stops the acceptor once it has initialized (#233, #253).
    bool poll() EXCEPT(ConfigError, RuntimeError);

    /// Stop acceptor. force skips stop()'s own wait, up to 10 s, for the sessions to log out first. A reactor acceptor
    /// poll() drives makes no such wait: stop(), forced or not, leaves the logout to the polls after it (#203, #232).
    void stop(bool force = false);

    /// Check to see if any sessions are currently logged on
    bool isLoggedOn() const;

    Session *getSession(const std::string &msg, Responder &);

    const std::set<SessionID> &getSessions() const { return m_sessionIDs; }
    Session *getSession(const SessionID &sessionID) const;
    const Dictionary *const getSessionSettings(const SessionID &sessionID) const;

    bool has(const SessionID &id) const { return m_sessions.find(id) != m_sessions.end(); }

    bool isStopped() const { return m_stop; }

    /// How many accepted connections that have not logged on yet the acceptor
    /// holds at once (MaxPendingConnections); a new one beyond it is refused.
    /// 0, the default, means no limit.
    int getMaxPendingConnections() const { return m_maxPendingConnections; }

    Application &getApplication() const { return m_application; }
    MessageStoreFactory &getMessageStoreFactory() const { return m_messageStoreFactory; }

private:
    void initialize() EXCEPT(ConfigError);

    /// Implemented to configure acceptor
    virtual void onConfigure(const SessionSettings &) EXCEPT(ConfigError) {};
    /// Implemented to initialize acceptor. A throw from it, or from onConfigure(), fails the start(), block() or poll()
    /// that called it and leaves the acceptor stopped, with no onStop() to follow, even from a later stop(): release
    /// what the call made before throwing, as each acceptor here does (#212, #60, #247, #252).
    virtual void onInitialize(const SessionSettings &) EXCEPT(RuntimeError) {};
    /// Implemented to start listening for connections.
    virtual void onStart() = 0;
    /// Implemented to connect and poll for events.
    virtual bool onPoll() = 0;
    /// Implemented to stop a running acceptor.
    virtual void onStop() = 0;
    /// True on a transport whose onPoll() runs the #203 stopped-logout drain (the
    /// reactor acceptors); false otherwise, so stop() tears those down itself.
    virtual bool pollDrainsStop() const { return false; }

    static THREAD_PROC startThread(void *p);
    /// What start() and block() do before configuring: finish a poll()-path stop, then clear m_stop and mark the
    /// acceptor as initializing -- unless a stop() is under way, or comes in meanwhile, either of which cancels the
    /// start, once that stop() and the drain it leaves, if any, are finished. Returns whether to go on (#222, #233,
    /// #251).
    bool beginStart();
    /// Ends what beginStart() began, or a first poll()'s first hold: records the thread start() spawned, if any, clears
    /// the initializing mark and wakes a stop() waiting on it. Returns whether a stop() from a thread it owns, or from
    /// poll()'s caller, cancelled the start meanwhile; the caller then stops the acceptor (#233, #253).
    bool endStart(thread_id thread);
    /// Joins what a stop() made on one of the acceptor's own threads, from a callback it runs, left running (#255),
    /// claiming a stop meanwhile so that another caller waits for it too: the thread start() spawned, left recorded --
    /// unless this is that thread -- and a connection thread onStop() left, which onStop() joins when run again --
    /// unless this is a thread the acceptor owns. Called with m_stopMutex held through lock, and returns with it held.
    void joinThreadsLeftByStop(std::unique_lock<std::mutex> &lock);
    /// The last thing the thread running onStart() does: let go of processing, and, if a stop() made on it left it
    /// recorded and no stop() has taken it since, detach itself, since nothing will join it (#255).
    void endThread();

    typedef std::set<SessionID> SessionIDs;
    typedef std::map<SessionID, Session *> Sessions;

    // The thread start() spawned: recorded, and taken by stop(), under m_stopMutex (#233).
    thread_id m_threadid;
    Sessions m_sessions;
    SessionIDs m_sessionIDs;
    Application &m_application;
    MessageStoreFactory &m_messageStoreFactory;

protected:
    SessionSettings m_settings;

    /// Re-enable the sessions a poll()-path stop() left disabled for the drain,
    /// called by onPoll() once the drain has finished (#203).
    void completePollStop();
    /// For onStop(), when it runs on one of the acceptor's connection threads -- a stop() from a callback that thread
    /// runs -- and leaves that thread running, since it cannot join itself: a later stop() from a thread the acceptor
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
    // #255: onStop() ran on a threaded acceptor's connection thread and left it running; a stop() from a thread the
    // acceptor does not own runs onStop() again, to join it. Guarded by m_stopMutex. Also in m_stopping's padding.
    bool m_connectionThreadLeftByStop = false;
    // #287: this acceptor's start() counted it in with the process's admin server (HttpServer::startGlobal()), and no
    // stop() has counted it out since; stop() counts out only then. Guarded by m_stopMutex. Also in m_stopping's
    // padding.
    bool m_countedByHttpServer = false;
    // #203: on the poll() path stop() leaves these enabled sessions disabled and
    // hands the logout drain to onPoll(); completePollStop() re-enables them when
    // the drain ends. Guarded by m_stopMutex.
    std::vector<Session *> m_pollStopSessions;
    // #222: a start() or block() has not yet cleared m_stop -- finishing a poll()-path stop takes it up to 5 s --
    // so a stop() now, which finds the transport stopped, would be lost; it sets m_startCancelled instead, and the
    // start returns without starting. A stop() that finds the transport running then does the same (#251): it would
    // otherwise tear the transport down while the start went on to start it. Both guarded by m_stopMutex.
    bool m_starting = false;
    bool m_startCancelled = false;
    // #233: a start() or block() has cleared m_stop and not yet recorded the thread that runs the acceptor -- the one
    // start() spawns, or block()'s own, just before onStart(). A stop() then ran onStop() under onInitialize() and had
    // no thread to join, so one from another thread now waits on m_stopDone until this clears; one from a thread the
    // acceptor owns, which would wait on itself, cancels the start instead. A first poll() sets it too, for its
    // onConfigure() and onInitialize(), where poll()'s caller cancels as an owned thread does (#253). Guarded by
    // m_stopMutex.
    bool m_initializing = false;
    // #251: the stop() under way hands its teardown to the next poller (#203) -- decided as it begins, and cleared with
    // m_stopping. A start() that meets it under way waits for it and finishes that drain, where a start() that meets
    // any other stop() returns at once. Guarded by m_stopMutex.
    bool m_stopLeavesDrain = false;
    int m_maxPendingConnections = 0;
};
/*! @} */
} // namespace FIX

#endif // FIX_ACCEPTOR_H
