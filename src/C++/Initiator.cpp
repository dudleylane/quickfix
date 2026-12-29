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

#include "HttpServer.h"
#include "Initiator.h"
#include "Session.h"
#include "SessionFactory.h"
#include "Utility.h"
#include "scope_guard.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>

namespace FIX
{
namespace
{
// When an attempt to connect began, and how long ago: steady seconds, so a wall-clock step neither stalls nor rushes a
// retry.
int steadySeconds()
{
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// #264: a connect() pass this thread is in, linked to the one it runs within, if any, and whether a stop() of its
// initiator was made from one of the pass's callbacks -- a session's Log event -- with its force: the pass makes that
// stop() once it has released the initiator's lock.
struct ConnectPass
{
    const Initiator *initiator;
    ConnectPass *outer;
    bool stop;
    bool force;
};
thread_local ConnectPass *t_connectPasses = nullptr;

// #253: a first poll() this thread is initializing an initiator in, linked to the one it runs within, if any. A stop()
// made on this thread meanwhile -- from one of the initialization's callbacks, such as the Log events an SSL
// initiator's onInitialize() makes -- would wait on itself: it cancels the initialization instead, as one from
// start()'s does (#233). Not TransportThread, as in Acceptor.cpp: poll()'s caller is the application's thread.
struct PollInitialization
{
    const Initiator *initiator;
    PollInitialization *outer;
};
thread_local PollInitialization *t_pollInitializations = nullptr;

bool isInitializingInPoll(const Initiator *initiator)
{
    for (const PollInitialization *initialization = t_pollInitializations; initialization;
         initialization = initialization->outer)
    {
        if (initialization->initiator == initiator)
        {
            return true;
        }
    }
    return false;
}
} // namespace

Initiator::Initiator(Application &application, MessageStoreFactory &messageStoreFactory,
                     const SessionSettings &settings) EXCEPT(ConfigError)
    : m_threadid(0), m_application(application), m_messageStoreFactory(messageStoreFactory), m_settings(settings),
      m_pLogFactory(0), m_pLog(0), m_processing(false), m_firstPoll(true), m_stop(true)
{
    initialize();
}

Initiator::Initiator(Application &application, MessageStoreFactory &messageStoreFactory,
                     const SessionSettings &settings, LogFactory &logFactory) EXCEPT(ConfigError)
    : m_threadid(0), m_application(application), m_messageStoreFactory(messageStoreFactory), m_settings(settings),
      m_pLogFactory(&logFactory), m_pLog(logFactory.create()), m_processing(false), m_firstPoll(true), m_stop(true)
{
    initialize();
}

void Initiator::initialize() EXCEPT(ConfigError)
{
    // A throw anywhere here -- a bad setting, a duplicate session, an application's onCreate --
    // must not leave the sessions already created alive and registered: the constructor
    // fails, so the destructor that would delete them never runs.
    try
    {
        std::set<SessionID> sessions = m_settings.getSessions();
        std::set<SessionID>::iterator i;

        if (!sessions.size())
        {
            throw ConfigError("No sessions defined");
        }

        SessionFactory factory(m_application, m_messageStoreFactory, m_pLogFactory);

        for (i = sessions.begin(); i != sessions.end(); ++i)
        {
            if (m_settings.get(*i).getString("ConnectionType") == "initiator")
            {
                // connect() reads it on every tick, so a value that is not a number
                // fails here, as a ConfigError (#125).
                reconnectInterval(m_settings.get(*i));
                m_sessionIDs.insert(*i);
                m_sessions[*i] = factory.create(*i, m_settings.get(*i));
                setDisconnected(*i);
            }
        }

        if (!m_sessions.size())
        {
            throw ConfigError("No sessions defined for initiator");
        }
    }
    catch (...)
    {
        for (Sessions::value_type &session : m_sessions)
        {
            delete session.second;
        }
        m_sessions.clear();
        m_sessionIDs.clear();
        if (m_pLogFactory && m_pLog)
        {
            m_pLogFactory->destroy(m_pLog);
            m_pLog = 0;
        }
        throw;
    }
}

Initiator::~Initiator()
{
    Sessions::iterator i;
    for (i = m_sessions.begin(); i != m_sessions.end(); ++i)
    {
        delete i->second;
    }

    if (m_pLogFactory && m_pLog)
    {
        m_pLogFactory->destroy(m_pLog);
    }
}

Session *Initiator::getSession(const SessionID &sessionID, Responder &responder)
{
    Sessions::iterator i = m_sessions.find(sessionID);
    if (i != m_sessions.end())
    {
        return i->second->setResponder(&responder) ? i->second : 0;
    }
    return 0;
}

Session *Initiator::getSession(const SessionID &sessionID) const
{
    Sessions::const_iterator i = m_sessions.find(sessionID);
    if (i != m_sessions.end())
    {
        return i->second;
    }
    else
    {
        return 0;
    }
}

const Dictionary *const Initiator::getSessionSettings(const SessionID &sessionID) const
{
    try
    {
        return &m_settings.get(sessionID);
    }
    catch (ConfigError &)
    {
        return 0;
    }
}

void Initiator::connect()
{
    // A stop() made from one of the callbacks this pass makes -- a session's Log event, on this thread, under m_mutex
    // -- joined a threaded initiator's connection threads, each of which takes m_mutex as it starts and as it ends: the
    // join never returned. With none yet to join it returned, and the pass went on starting sessions, whose threads
    // nothing joined (#264). Such a stop() is recorded instead: the pass starts no further session, and the stop() is
    // made here once m_mutex is released -- on the thread start() spawned, or block()'s or poll()'s caller, as one made
    // from any other callback there is.
    ConnectPass pass{this, t_connectPasses, false, false};
    t_connectPasses = &pass;
    try
    {
        auto leave = sg::make_scope_guard([&pass]() { t_connectPasses = pass.outer; });
        Locker l(m_mutex);

        const int now = steadySeconds();

        // The sessions a pass starts: enabled, and within their hours.
        const auto wanted = [](Session *pSession)
        { return pSession && pSession->isEnabled() && pSession->isSessionTime(UtcTimeStamp::now()); };

        // An attempt counts as failed until its session logs on. What a session ran into before a logon, or before a
        // time in which it did not try, does not matter for its next host (#369).
        for (auto &[sessionID, attempt] : m_lastConnectAttempt)
        {
            if (attempt.failed)
            {
                Session *pSession = Session::lookupSession(sessionID);
                attempt.failed = wanted(pSession) && !pSession->isLoggedOn();
            }
        }

        SessionIDs disconnected = m_disconnected;
        SessionIDs::iterator i = disconnected.begin();
        for (; i != disconnected.end(); ++i)
        {
            // No session is started once a stop() is recorded, or one from another thread has set m_stop.
            if (pass.stop || isStopped())
            {
                break;
            }
            Session *pSession = Session::lookupSession(*i);
            if (wanted(pSession))
            {
                const Dictionary &settings = m_settings.get(*i);
                // Each session waits its own interval. The transports used to keep one
                // interval for all of them, set by whichever session connected last (#125).
                ConnectAttempts::const_iterator last = m_lastConnectAttempt.find(*i);
                if (last != m_lastConnectAttempt.end() && now - last->second.time < reconnectInterval(settings))
                {
                    continue;
                }
                ConnectAttempt &attempt = m_lastConnectAttempt[*i];
                attempt.time = now;
                doConnect(*i, settings);
                // Only now: doConnect() asks how the attempt before this one ended.
                attempt.failed = true;
            }
        }
    }
    catch (...)
    {
        if (pass.stop)
        {
            stop(pass.force);
        }
        throw;
    }
    // Made here, with m_mutex released -- or recorded again by an outer pass of this initiator on this thread, which
    // still holds it, and makes it in turn.
    if (pass.stop)
    {
        stop(pass.force);
    }
}

int Initiator::reconnectInterval(const Dictionary &settings)
{
    return settings.has(RECONNECT_INTERVAL) ? settings.getInt(RECONNECT_INTERVAL) : 30;
}

void Initiator::setPending(const SessionID &sessionID)
{
    Locker l(m_mutex);

    m_pending.insert(sessionID);
    m_connected.erase(sessionID);
    m_disconnected.erase(sessionID);
}

void Initiator::setConnected(const SessionID &sessionID)
{
    Locker l(m_mutex);

    m_pending.erase(sessionID);
    m_connected.insert(sessionID);
    m_disconnected.erase(sessionID);
}

void Initiator::setDisconnected(const SessionID &sessionID)
{
    Locker l(m_mutex);

    m_pending.erase(sessionID);
    m_connected.erase(sessionID);
    m_disconnected.insert(sessionID);
}

bool Initiator::isPending(const SessionID &sessionID) const
{
    Locker l(m_mutex);
    return m_pending.find(sessionID) != m_pending.end();
}

bool Initiator::isConnected(const SessionID &sessionID) const
{
    Locker l(m_mutex);
    return m_connected.find(sessionID) != m_connected.end();
}

bool Initiator::isDisconnected(const SessionID &sessionID) const
{
    Locker l(m_mutex);
    return m_disconnected.find(sessionID) != m_disconnected.end();
}

bool Initiator::lastAttemptFailed(const SessionID &sessionID) const
{
    Locker l(m_mutex);
    ConnectAttempts::const_iterator last = m_lastConnectAttempt.find(sessionID);
    return last != m_lastConnectAttempt.end() && last->second.failed;
}

bool Initiator::connectTimedOut(const SessionID &sessionID) const
{
    Locker l(m_mutex);
    ConnectAttempts::const_iterator last = m_lastConnectAttempt.find(sessionID);
    Session *pSession = Session::lookupSession(sessionID);
    // Longer than the limit by up to a second, as whole seconds are compared, and never shorter.
    return last != m_lastConnectAttempt.end() && pSession &&
           steadySeconds() - last->second.time > pSession->getLogonTimeout();
}

void Initiator::start() EXCEPT(ConfigError, RuntimeError)
{
    if (m_processing)
    {
        throw RuntimeError("Initiator::start called when already processing messages");
    }

    m_processing = true;
    // Reset on every way out until the thread spawned below takes over; its own guard resets it when onStart()
    // returns.
    auto processing = sg::make_scope_guard([this]() { m_processing = false; });
    if (!beginStart())
    {
        return;
    }
    // Ended on every way out, so that a stop() waiting for this initialization goes on (#233).
    auto initializing = sg::make_scope_guard([this]() { endStart(0); });
    {
        // The initiator's own thread while it initializes: a stop() from one of the initialization's callbacks would
        // wait on itself, so it cancels the start instead (#233).
        TransportThread own(this);
        onConfigure(m_settings);
        onInitialize(m_settings);

        // Counted in with the process's admin server, and recorded where stop() reads it, as in Acceptor::start()
        // (#287).
        bool counted = false;
        {
            std::lock_guard<std::mutex> lock(m_stopMutex);
            counted = m_countedByHttpServer;
        }
        if (!counted)
        {
            HttpServer::startGlobal(m_settings);
            std::lock_guard<std::mutex> lock(m_stopMutex);
            m_countedByHttpServer = true;
        }
    }

    thread_id thread = 0;
    if (!thread_spawn(&startThread, this, thread))
    {
        throw RuntimeError("Unable to spawn thread");
    }
    processing.dismiss();
    initializing.dismiss();
    if (endStart(thread))
    {
        // Cancelled by a stop() from a thread the initiator owns -- one of the initialization's own callbacks: stop
        // now, which joins the thread just spawned.
        stop();
    }
}

void Initiator::block() EXCEPT(ConfigError, RuntimeError)
{
    if (m_processing)
    {
        throw RuntimeError("Initiator::block called when already processing messages");
    }

    auto guard = sg::make_scope_guard([this]() { m_processing = false; });

    m_processing = true;
    if (!beginStart())
    {
        return;
    }
    // As in start(), until onStart() below takes over (#233).
    auto initializing = sg::make_scope_guard([this]() { endStart(0); });
    {
        TransportThread own(this);
        onConfigure(m_settings);
        onInitialize(m_settings);
    }
    initializing.dismiss();
    if (endStart(0))
    {
        // Cancelled by a stop() from the initialization's own callbacks: stop now. onStart() then finds the initiator
        // stopped and lets go of it, as after a start() stopped before its thread got going.
        stop();
    }

    // Dismissed before startThread(), whose own guard resets the mark when onStart() returns: reset again after that,
    // it could clear the mark of a start() another thread had begun meanwhile, as in Acceptor::block() (#231).
    guard.dismiss();
    startThread(this);
}

bool Initiator::poll() EXCEPT(ConfigError, RuntimeError)
{
    if (m_processing)
    {
        throw RuntimeError("Initiator::poll called when already processing messages");
    }

    auto guard = sg::make_scope_guard([this]() { m_processing = false; });

    m_processing = true;
    if (m_firstPoll)
    {
        // A stop() still under way: the poll() loses, as a start() does in beginStart() (#251). Initialized now, the
        // initiator ran onInitialize() beside onStop(), and that stop() returned with the initiator running again. It
        // returns false, which it would once stopped, and the next poll() initializes the initiator. m_stop is cleared
        // in the same hold.
        {
            std::lock_guard<std::mutex> lock(m_stopMutex);
            if (m_stopping)
            {
                return false;
            }
            m_stop = false;
            // Until endStart(), as in Acceptor::poll() (#233, #253): a stop() from another thread waits for the
            // initialization, and one from this thread, or from a thread the initiator owns, cancels it.
            m_initializing = true;
        }
        try
        {
            PollInitialization initialization{this, t_pollInitializations};
            t_pollInitializations = &initialization;
            auto leave = sg::make_scope_guard([&initialization]() { t_pollInitializations = initialization.outer; });
            onConfigure(m_settings);
            onInitialize(m_settings);
        }
        catch (...)
        {
            // Ended on every way out, so that a stop() waiting for the initialization goes on. A failed initialization
            // leaves the initiator reading as started, as a failed start() does (#287), so a stop() one of its
            // callbacks made meanwhile, which cancelled it, is made now: it stops the initiator, as it did itself
            // before the initialization was marked. Left to endStart(), it was lost, and that stop() did nothing, as
            // start()'s and block()'s still are (#295).
            if (endStart(0))
            {
                stop();
            }
            throw;
        }
        // Driven by poll() from here, before a stop() waiting for the initialization goes on, and before the first
        // connect() pass, which then runs as every later pass of a poll()-driven initiator does, in onPoll() (#280): a
        // stop() made during it -- from another thread, or from one of its Log events once the pass ends (#264) --
        // hands a reactor initiator's teardown to the drain the polls after it run, which closes the connection the
        // pass made (#250), and knows that as it begins (#251). Cleared after the pass, a stop() made from it took the
        // full teardown, whose onStop() is empty there: the connection stayed open. And a stop() made during the
        // initialization found the initiator running, tore it down beside onInitialize(), and returned with the
        // initialization still going (#253).
        m_firstPoll = false;
        if (endStart(0))
        {
            // Cancelled by a stop() from the initialization's own callbacks: stop now. The pass below then starts no
            // session, and a reactor initiator's onPoll() finishes the drain.
            stop();
        }
        connect();
    }

    return onPoll();
}

void Initiator::stop(bool force)
{
    // Made from a callback of a connect() pass of this initiator on this thread, which holds m_mutex: recorded, for the
    // pass to make once it has released m_mutex (#264).
    for (ConnectPass *pass = t_connectPasses; pass; pass = pass->outer)
    {
        if (pass->initiator == this)
        {
            pass->stop = true;
            pass->force = pass->force || force;
            return;
        }
    }
    // Whether this initiator's start() counted it in with the admin server, taken with the claim below (#287).
    bool counted = false;
    // One stop at a time (#174). A caller that finds one running waits for it to finish, so that when stop()
    // returns the transport's threads are joined and it may be destroyed; before, the second caller returned
    // at once, and two that arrived together both logged out and both joined the same threads. A transport's
    // own thread does not wait, since the stop running joins it: it returns at once, as every caller did.
    {
        std::unique_lock<std::mutex> lock(m_stopMutex);
        // A start(), block() or first poll() is initializing the initiator (#233, #253). Stopped now, onStop() ran
        // under onInitialize(), and the thread start() then spawned was never joined: a binding's close() freed the
        // initiator under it. Wait until the initialization has ended -- start() has recorded that thread -- and stop
        // the initiator as started. A thread the initiator owns -- start()'s or block()'s caller itself, in one of the
        // initialization's callbacks -- or poll()'s caller in one of them would wait on itself: it cancels the start
        // instead, which then stops the initiator.
        if (m_initializing)
        {
            if (TransportThread::isOwnedBy(this) || isInitializingInPoll(this))
            {
                m_startCancelled = true;
                return;
            }
            m_stopDone.wait(lock, [this]() { return !m_initializing; });
        }
        if (m_stopping)
        {
            if (!TransportThread::isOwnedBy(this))
            {
                m_stopDone.wait(lock, [this]() { return !m_stopping; });
                // That stop() may have been made on one of the initiator's own threads, which it could not join (#255).
                joinThreadsLeftByStop(lock);
            }
            return;
        }
        if (isStopped())
        {
            // A start() or block() that has not yet cleared m_stop would start the transport once this returned:
            // cancel it instead (#222, #221). Not from a callback the drain in beginStart() delivers, on its own
            // thread: that stop() belongs to the stop being finished, and does nothing, as it does while polling to
            // false.
            if (m_starting && !TransportThread::isOwnedBy(this))
            {
                m_startCancelled = true;
            }
            // A stop() made from a callback on one of the initiator's own threads -- the thread start() spawned, or a
            // threaded initiator's connection thread -- stopped it without joining that thread, which runs on and uses
            // the initiator until it ends. Returned at once, this let its caller destroy the initiator under it (#255).
            joinThreadsLeftByStop(lock);
            return;
        }
        // A start() or block() past beginStart()'s first hold, which found no stop() under way, and not yet past its
        // last would go on to start the initiator beside this stop()'s teardown, or once it had returned: cancel it, as
        // above for a stopped initiator (#251).
        if (m_starting)
        {
            m_startCancelled = true;
        }
        // Whether this stop() hands its teardown to the next poller below (#221): a reactor initiator poll() drives,
        // forced or not (#232). Known now, for a start() that meets this stop() under way: that start() waits for it
        // and finishes the drain (#251). What decides it holds while this stop() runs: no start gets past
        // beginStart(), no first poll() begins initializing, and one initializing as this stop() began was waited for
        // above, and cleared m_firstPoll before it let this go on, and before its first connect() pass (#253).
        m_stopLeavesDrain = pollDrainsStop() && !m_firstPoll && m_threadid == 0;
        m_stopping = true;
        counted = m_countedByHttpServer;
        m_countedByHttpServer = false;
    }
    // Released on every way out, after the sessions are logged on again below: the last touch of this, so a
    // waiter may destroy the transport as soon as it returns.
    auto claim = sg::make_scope_guard(
        [this]()
        {
            std::lock_guard<std::mutex> lock(m_stopMutex);
            m_stopping = false;
            m_stopLeavesDrain = false;
            m_stopDone.notify_all();
        });

    // Counted out only if start() counted this initiator in, as in Acceptor::stop(): block() and poll() never do, nor
    // does a start() that failed before HttpServer::startGlobal() returned, which leaves the initiator reading as
    // started (#287, #254).
    if (counted)
    {
        HttpServer::stopGlobal(m_settings);
    }

    std::vector<Session *> enabledSessions;

    SessionIDs connected;

    {
        Locker l(m_mutex);
        connected = m_connected;
    }

    SessionIDs::iterator i = connected.begin();
    for (; i != connected.end(); ++i)
    {
        Session *pSession = Session::lookupSession(*i);
        if (pSession && pSession->isEnabled())
        {
            enabledSessions.push_back(pSession);
            pSession->logout();
        }
    }

    // Every other session is disabled too: one down as the stop began, or one whose connection is still being made.
    // The transport's connect() passes go on until m_stop, which is set only after the wait below -- on start()'s
    // thread, on block()'s caller and, since #280, in a threaded initiator's poll() on another thread -- and each
    // starts an enabled session once its ReconnectInterval has passed. So a session down as the stop began was started
    // once its counterparty came up during the wait, and logged on: not among the connected ones, it got no Logout, and
    // the wait ran its full 10 s (#282). Disabled, it is started by no pass, and a connection already being made sends
    // no Logon. The stop's end, or the poll()-path drain's below, enables them again with the rest. Acceptor::stop()
    // disables every session of its own the same way.
    for (const Sessions::value_type &entry : m_sessions)
    {
        Session *pSession = entry.second;
        if (pSession->isEnabled())
        {
            enabledSessions.push_back(pSession);
            pSession->logout();
        }
    }

    // The next run starts over: what the attempts of this one ran into says nothing about the hosts by then (#369).
    // Done here, because with every session disabled no pass makes another attempt.
    {
        Locker l(m_mutex);
        for (ConnectAttempts::value_type &entry : m_lastConnectAttempt)
        {
            entry.second.failed = false;
        }
    }

    // #221: on the poll() path no thread drives the queued logout during the wait below -- it was idle for 10 s --
    // and setDisconnected() then emptied m_connected and the sessions were enabled again, discarding the Logout: the
    // session stayed logged on, its socket open, and the peer was never logged out. Hand the logout, the disconnect
    // and the re-enable to onPoll()'s stopped drain and return now; poll() drives it to completion, as #203 does for
    // the reactor acceptors. Only the reactor initiators drain in onPoll() (pollDrainsStop), and only when poll()
    // drives them: m_firstPoll being clear -- only poll() clears it, and start() and block() set it again -- rules out
    // block(), whose own onStart() tail drains, and m_threadid == 0 rules out a start() thread, which this stop must
    // still join. A forced stop() hands it over too (#232): force skips only the wait below, which this path does not
    // make, and the teardown below would leave the session logged on, its connection open and nothing reading it.
    // Every other transport tears down at once below, as before.
    if (pollDrainsStop() && !m_firstPoll)
    {
        // Decided under m_stopMutex, where a start() or block() taking the initiator over from poll() marks it no
        // longer poll()-driven: either that start() finds this drain pending, finishes it and is cancelled, or this
        // finds it marked and stops it below as any running start(), enabling the sessions above again with the rest.
        std::lock_guard<std::mutex> lock(m_stopMutex);
        if (!m_firstPoll && m_threadid == 0)
        {
            m_pollStopSessions = enabledSessions;
            m_pollStopPending = true;
            // A start() or block() under way here is taking the initiator over from poll(): this stop() cancels it,
            // as one made during its drain does (#222).
            if (m_starting)
            {
                m_startCancelled = true;
            }
            m_stop = true;
            return;
        }
    }

    if (!force)
    {
        for (int second = 1; second <= 10 && isLoggedOn(); ++second)
        {
            process_sleep(1);
        }
    }

    {
        Locker l(m_mutex);
        for (i = connected.begin(); i != connected.end(); ++i)
        {
            setDisconnected(Session::lookupSession(*i)->getSessionID());
        }
    }

    // Taken under m_stopMutex, where start() records it, together with setting m_stop (#233): a start() made once
    // onStart() has returned cannot have this stop() join, or forget, the thread it spawns. No start() or block() is
    // initializing here, not even one taking the initiator over from poll(), which they do without a stop (#221): this
    // stop() cancelled it as it began, or it finds this stop() under way and cancels itself (#251).
    thread_id thread = 0;
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        thread = m_threadid;
        m_stop = true;
        // onStop() below joins a connection thread an earlier stop() left (#255), and marks its own caller anew if it
        // is one.
        m_connectionThreadLeftByStop = false;
        if (thread_is_self(thread))
        {
            // Made on the thread start() spawned, from one of its callbacks: that thread cannot join itself --
            // pthread_join fails with EDEADLK -- and goes on running once this returns. Taken here, it was forgotten:
            // never joined, and a later stop() found the initiator stopped and returned at once (#255). Left recorded
            // instead, for a stop() from another thread to join, or for the thread to let go of as it ends.
            m_threadLeftByStop = true;
            thread = 0;
        }
        else
        {
            m_threadid = 0;
        }
    }
    onStop();
    if (thread)
    {
        thread_join(thread);
    }

    for (Session *session : enabledSessions)
    {
        session->logon();
    }
}

void Initiator::joinThreadsLeftByStop(std::unique_lock<std::mutex> &lock)
{
    thread_id thread = 0;
    if (m_threadLeftByStop && !thread_is_self(m_threadid))
    {
        thread = m_threadid;
        m_threadid = 0;
        m_threadLeftByStop = false;
    }
    // On a thread the initiator owns this can only be the connection thread left -- the stop() that left it joined
    // every other -- which cannot join itself.
    const bool connection = m_connectionThreadLeftByStop && !TransportThread::isOwnedBy(this);
    if (connection)
    {
        m_connectionThreadLeftByStop = false;
    }
    if (thread == 0 && !connection)
    {
        return;
    }
    // Claimed as a stop under way, until the thread is joined: another stop() waits for this one, as for any (#174),
    // and a start() made meanwhile is cancelled, as one meeting any stop() under way is (#251).
    m_stopping = true;
    lock.unlock();
    auto release = sg::make_scope_guard(
        [this, &lock]()
        {
            lock.lock();
            m_stopping = false;
            m_stopDone.notify_all();
        });
    if (thread)
    {
        thread_join(thread);
    }
    if (connection)
    {
        // Run from a thread other than the one left, onStop() joins it and closes its socket.
        onStop();
    }
}

void Initiator::setConnectionThreadLeftByStop()
{
    std::lock_guard<std::mutex> lock(m_stopMutex);
    m_connectionThreadLeftByStop = true;
}

void Initiator::endThread()
{
    std::lock_guard<std::mutex> lock(m_stopMutex);
    if (m_threadLeftByStop && thread_is_self(m_threadid))
    {
        // A stop() made on this thread left it recorded, and no stop() from another thread has taken it to join. None
        // can once this hold is released, which is this thread's last use of the initiator: it lets itself go instead.
        m_threadid = 0;
        m_threadLeftByStop = false;
        thread_detach(thread_self());
    }
    // In the same hold, so that a start(), block() or poll() -- refused until this clears -- never finds the thread
    // still recorded.
    m_processing = false;
}

bool Initiator::beginStart()
{
    // From here until m_stop clears, a stop() finds the transport stopped and does nothing, and this then starts it.
    // Finishing a poll()-path stop below takes up to 5 s, so a stop() was lost that way in earnest -- and a binding's
    // close(), which stops and then waits for the start() or block() in progress, freed the transport that call went
    // on to start, or waited for ever on it. So a stop() in that time records itself, and the start is cancelled once
    // the drain is done: start() or block() returns, the transport still stopped (#222, #221).
    bool drain = false;
    {
        std::unique_lock<std::mutex> lock(m_stopMutex);
        // A stop() still under way cancels the start (#251). The run it stops may already have let go of m_processing
        // -- its onStart() has returned -- while onStop(), the join and logging the sessions on again have not
        // finished. Started now, the initiator ran onInitialize() beside onStop(), and that stop() returned with this
        // run going on a thread it had not joined. Waiting for the stop() and then starting would end no better: the
        // initiator running once both had returned, which a binding's close() frees or waits on for ever, as above. So
        // the start loses, as one a stop() overlaps does above and in #233, and returns at once -- unless that stop()
        // hands its teardown to the next poller (m_stopLeavesDrain). Returned at once, the start left that drain to a
        // poll() that may never come: the sessions disabled, the peer never logged out. Such a stop() runs no onStop()
        // and no callback of its own, and returns as soon as it has handed over, so the start waits for it and finishes
        // the drain below, cancelled, as one a stop() overlaps during its drain is. Nor does it stop the admin server:
        // a poll() run never counts the initiator in with it, so its stop() counts nothing out (#287) -- unless a
        // start() that failed to spawn its thread left the initiator counted in, with no stop() since (#286). Counted
        // out, the last count's stop() joined the admin server's thread, which runs a session reset's toAdmin() and
        // onLogout(), and this start waited through them (#254). Not on a thread the initiator owns, which never waits
        // here.
        bool cancelled = false;
        if (m_stopping)
        {
            if (!m_stopLeavesDrain || TransportThread::isOwnedBy(this))
            {
                return false;
            }
            m_stopDone.wait(lock, [this]() { return !m_stopping; });
            cancelled = true;
        }
        m_starting = true;
        m_startCancelled = cancelled;
        // Decided in the same hold: with the initiator stopped and no stop() under way, none begins before this start
        // clears m_stop -- one made meanwhile records itself, as above -- so the drain never runs beside onStop().
        drain = !m_firstPoll && isStopped();
    }
    auto starting = sg::make_scope_guard(
        [this]()
        {
            std::lock_guard<std::mutex> lock(m_stopMutex);
            m_starting = false;
        });

    // A stop() of an initiator poll() was running leaves its logout to onPoll() (#221): the Logout, the wait for the
    // answer, the disconnect and enabling the sessions again all happen in the polls after it, until poll() returns
    // false. Restarted before then, the initiator would connect sessions still disabled, beside connections still
    // logging out. Finish the stop as polling to false would -- up to 5 s while a peer stays logged on. The drain's
    // callbacks run on this thread, marked as the transport's own: a stop() from one of them belongs to the stop being
    // finished, not to this start, and does nothing, as it does while polling to false.
    for (;;)
    {
        if (drain)
        {
            TransportThread own(this);
            while (onPoll())
            {
                process_sleep(0.01);
            }
            m_firstPoll = true;
        }

        // Under m_stopMutex, where stop() reads isStopped(): a stop() either came in before this, and cancels the
        // start, or finds the transport started and stops it. One under way here has cancelled this start: one under
        // way when it began cancelled it above, and one begun since found it marked and cancelled it. So m_initializing
        // is never set while a stop() runs, and a stop() waits on entry for it to clear (#233, #251).
        std::unique_lock<std::mutex> lock(m_stopMutex);
        // One begun since the first hold, which cancelled this start as it began, may not yet have handed over the
        // drain it leaves: wait for it, as there, and finish that drain below (#251).
        if (m_stopping && m_stopLeavesDrain && !TransportThread::isOwnedBy(this))
        {
            m_stopDone.wait(lock, [this]() { return !m_stopping; });
        }
        if (m_pollStopPending)
        {
            // A stop() of the initiator this start() is taking over from poll() came in after the decision above, and
            // left a drain: finish it too. That stop() cancelled this start, and runs no onStop() to drain beside.
            drain = !m_firstPoll && isStopped();
            continue;
        }
        starting.dismiss();
        m_starting = false;
        if (m_startCancelled)
        {
            m_startCancelled = false;
            return false;
        }
        // No longer poll()-driven: a later stop() tears down this start() or block(), and a later poll() initializes
        // the initiator again. Set here, with m_stop, so that a stop() deciding under this lock whether poll() drives
        // the initiator sees both or neither -- including for one poll() started, which start() or block() takes over
        // without a stop and goes on running.
        m_firstPoll = true;
        m_stop = false;
        // Until endStart(): a stop() from another thread waits for the initialization, and one from a thread this
        // initiator owns cancels it (#233).
        m_initializing = true;
        return true;
    }
}
bool Initiator::endStart(thread_id thread)
{
    std::lock_guard<std::mutex> lock(m_stopMutex);
    // Only a thread start() spawned is recorded. block() runs on its caller's thread, and a start() or block() whose
    // initialization threw spawned none -- as one made on an initiator still running can, if its onStart() has
    // returned and so nothing marks it as processing. Recording "none" then lost the running run's thread, and no
    // stop() joined it, as in Acceptor::endStart().
    if (thread)
    {
        m_threadid = thread;
    }
    m_initializing = false;
    const bool cancelled = m_startCancelled;
    m_startCancelled = false;
    m_stopDone.notify_all();
    return cancelled;
}

void Initiator::completePollStop()
{
    std::lock_guard<std::mutex> lock(m_stopMutex);
    for (Session *session : m_pollStopSessions)
    {
        session->logon();
    }
    m_pollStopSessions.clear();
    m_pollStopPending = false;
}

bool Initiator::isLoggedOn() const
{
    Locker l(m_mutex);

    SessionIDs connected = m_connected;
    SessionIDs::iterator i = connected.begin();
    for (; i != connected.end(); ++i)
    {
        if (Session::lookupSession(*i)->isLoggedOn())
        {
            return true;
        }
    }
    return false;
}

THREAD_PROC Initiator::startThread(void *p)
{
    Initiator *pInitiator = static_cast<Initiator *>(p);
    auto guard = sg::make_scope_guard([pInitiator]() { pInitiator->endThread(); });
    TransportThread own(pInitiator);
    pInitiator->onStart();
    return 0;
}
} // namespace FIX
