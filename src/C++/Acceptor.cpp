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

#include "Acceptor.h"
#include "HttpServer.h"
#include "Session.h"
#include "SessionFactory.h"
#include "Utility.h"
#include "scope_guard.hpp"

#include <algorithm>
#include <fstream>

namespace FIX
{
namespace
{
// #253: a first poll() this thread is initializing an acceptor in, linked to the one it runs within, if any. A stop()
// made on this thread meanwhile -- from one of the initialization's callbacks, such as the Log events an SSL acceptor's
// onInitialize() makes -- would wait on itself: it cancels the initialization instead, as one from start()'s does
// (#233). Not TransportThread: the bindings read that mark to tell the acceptor's own threads from the application's,
// and poll()'s caller is the application's -- Java's binding would hold the acceptor as one a stop() made on its own
// thread left running (#255).
struct PollInitialization
{
    const Acceptor *acceptor;
    PollInitialization *outer;
};
thread_local PollInitialization *t_pollInitializations = nullptr;

bool isInitializingInPoll(const Acceptor *acceptor)
{
    for (const PollInitialization *initialization = t_pollInitializations; initialization;
         initialization = initialization->outer)
    {
        if (initialization->acceptor == acceptor)
        {
            return true;
        }
    }
    return false;
}
} // namespace

Acceptor::Acceptor(Application &application, MessageStoreFactory &messageStoreFactory, const SessionSettings &settings)
    EXCEPT(ConfigError)
    : m_threadid(0), m_application(application), m_messageStoreFactory(messageStoreFactory), m_settings(settings),
      m_pLogFactory(0), m_pLog(0), m_processing(false), m_firstPoll(true), m_stop(true)
{
    initialize();
}

Acceptor::Acceptor(Application &application, MessageStoreFactory &messageStoreFactory, const SessionSettings &settings,
                   LogFactory &logFactory) EXCEPT(ConfigError)
    : m_threadid(0), m_application(application), m_messageStoreFactory(messageStoreFactory), m_settings(settings),
      m_pLogFactory(&logFactory), m_pLog(logFactory.create()), m_processing(false), m_firstPoll(true), m_stop(true)
{
    initialize();
}

void Acceptor::initialize() EXCEPT(ConfigError)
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

        if (m_settings.get().has(MAX_PENDING_CONNECTIONS))
        {
            const int maxPending = m_settings.get().getInt(MAX_PENDING_CONNECTIONS);
            if (maxPending < 0)
            {
                throw ConfigError(std::string(MAX_PENDING_CONNECTIONS) + " must not be negative");
            }
            m_maxPendingConnections = maxPending;
        }

        SessionFactory factory(m_application, m_messageStoreFactory, m_pLogFactory);

        for (i = sessions.begin(); i != sessions.end(); ++i)
        {
            if (m_settings.get(*i).getString(CONNECTION_TYPE) == "acceptor")
            {
                m_sessionIDs.insert(*i);
                m_sessions[*i] = factory.create(*i, m_settings.get(*i));
            }
        }

        if (!m_sessions.size())
        {
            throw ConfigError("No sessions defined for acceptor");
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

Acceptor::~Acceptor()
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

Session *Acceptor::getSession(const std::string &msg, Responder &responder)
{
    Message message;
    if (!message.setStringHeader(msg))
    {
        return 0;
    }

    try
    {
        auto const &beginString = message.getHeader().getField<BeginString>();
        auto const &clSenderCompID = message.getHeader().getField<SenderCompID>();
        auto const &clTargetCompID = message.getHeader().getField<TargetCompID>();

        SenderCompID senderCompID(clTargetCompID);
        TargetCompID targetCompID(clSenderCompID);
        SessionID sessionID(beginString, senderCompID, targetCompID);

        Sessions::iterator i = m_sessions.find(sessionID);
        if (i == m_sessions.end())
        {
            return 0;
        }

        // Only a Logon takes the session. Its log says what came instead, as it does on the threaded transports, whose
        // connections hand the session every first message (#307).
        MsgType msgType;
        if (!message.getHeader().getFieldIfSet(msgType) || msgType != MsgType_Logon)
        {
            i->second->getLog()->onIncoming(msg);
            i->second->getLog()->onEvent("Logon state is not valid for message");
            return 0;
        }
        return i->second->setResponder(&responder) ? i->second : 0;
    }
    catch (FieldNotFound &)
    {
    }
    return 0;
}

Session *Acceptor::getSession(const SessionID &sessionID) const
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

const Dictionary *const Acceptor::getSessionSettings(const SessionID &sessionID) const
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

void Acceptor::start() EXCEPT(ConfigError, RuntimeError)
{
    // The refusal of an acceptor started and not stopped since (#252), or none; read under m_stopMutex. Started by
    // poll(), which runs it between its calls (#222): initializing it again bound a second server on the port the first
    // still held, the first leaked, still listening, and poll() found no server and returned false from then on. Or by
    // start() or block(): a threaded acceptor's onStart() returns once its listeners run, so nothing marks it as
    // processing, and its second bind failed on the port its own listener held. A stop() under way is left to
    // beginStart(), which cancels the start (#251), as before.
    const auto started = [this]() -> const char *
    {
        if (m_stopping || isStopped())
        {
            return nullptr;
        }
        return m_firstPoll ? "Acceptor::start called on an acceptor start() or block() has started; stop() it first"
                           : "Acceptor::start called on an acceptor poll() has started; stop() it first";
    };
    // Refused first without the mark, so that a call refused here never holds it: holding it for the test, a refused
    // start() would turn away, as already processing, a poll() that the loop running the acceptor made meanwhile
    // (#252). Neither test lets the call in: the claim below does, and the test after it.
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        if (m_processing)
        {
            throw RuntimeError("Acceptor::start called when already processing messages");
        }
        if (const char *refusal = started())
        {
            throw RuntimeError(refusal);
        }
    }
    // Claimed in one step: tested, then set, two calls made at once could both find it clear, and both initialize the
    // acceptor (#294).
    if (m_processing.exchange(true))
    {
        throw RuntimeError("Acceptor::start called when already processing messages");
    }
    // Reset on every way out until the thread spawned below takes over; its own guard resets it when onStart()
    // returns. Made once claimed, so that a refused call never clears the mark of the call that holds it.
    auto processing = sg::make_scope_guard([this]() { m_processing = false; });
    // Tested again once claimed, where the finding holds: from then on only a stop() changes m_stop, so an acceptor
    // found stopped stays stopped until beginStart() starts it -- and a failed start (below) undoes only its own start.
    // Between the two tests another call may have started the acceptor, and let go of the mark.
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        if (const char *refusal = started())
        {
            throw RuntimeError(refusal);
        }
    }
    if (!beginStart())
    {
        return;
    }
    // Ended on every way out, so that a stop() waiting for this initialization goes on (#233).
    auto initializing = sg::make_scope_guard([this]() { endStart(0); });
    {
        // The acceptor's own thread while it initializes: a stop() from one of the initialization's callbacks would
        // wait on itself, so it cancels the start instead (#233).
        TransportThread own(this);
        // An initialization that throws leaves the acceptor stopped, as beginStart() found it (#252): set again in the
        // hold where stop() reads it, before endStart() lets a stop() waiting on this go on, to find nothing to stop.
        // It was left reading as started: a stop() made after the failure tore down a run that never was, counting out
        // an admin server it had not counted in (#287), and the refusal above would turn every later start(), block()
        // and poll() away. There is nothing for a stop() to release: each acceptor's onInitialize() releases what it
        // bound before it throws (#212, #60, #247). Dismissed once onInitialize() has returned: a start() that fails
        // after that has bound its ports, and leaves them to stop() (#286).
        auto stopped = sg::make_scope_guard(
            [this]()
            {
                std::lock_guard<std::mutex> lock(m_stopMutex);
                m_stop = true;
            });
        onConfigure(m_settings);
        onInitialize(m_settings);
        stopped.dismiss();

        // Counted in with the process's admin server, and recorded where stop() reads it: stop() counts out only a
        // transport that counted in, and one counts in at most once (#287).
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
        // Cancelled by a stop() from a thread the acceptor owns -- one of the initialization's own callbacks: stop now,
        // which joins the thread just spawned.
        stop();
    }
}

void Acceptor::block() EXCEPT(ConfigError, RuntimeError)
{
    // As in start() (#222, #252).
    const auto started = [this]() -> const char *
    {
        if (m_stopping || isStopped())
        {
            return nullptr;
        }
        return m_firstPoll ? "Acceptor::block called on an acceptor start() or block() has started; stop() it first"
                           : "Acceptor::block called on an acceptor poll() has started; stop() it first";
    };
    // Refused first without the mark, as in start() (#252).
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        if (m_processing)
        {
            throw RuntimeError("Acceptor::block called when already processing messages");
        }
        if (const char *refusal = started())
        {
            throw RuntimeError(refusal);
        }
    }
    // Claimed in one step, as in start() (#294).
    if (m_processing.exchange(true))
    {
        throw RuntimeError("Acceptor::block called when already processing messages");
    }
    // Reset on every way out until startThread() takes over, as start() resets it in its catch: a cancelled start, or
    // an onConfigure() or onInitialize() that throws -- a bind failure -- leaves the acceptor as a failed start() does,
    // so it can be started, blocked or polled again. It stayed marked as processing, and each of those threw (#231).
    // Dismissed before startThread(), whose own guard resets it when onStart() returns: reset again after that, it
    // could clear the mark of a start() another thread had begun meanwhile. Made once claimed, as in start().
    auto guard = sg::make_scope_guard([this]() { m_processing = false; });
    // Tested again once claimed, as in start().
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        if (const char *refusal = started())
        {
            throw RuntimeError(refusal);
        }
    }
    // Finish a poll()-path stop first, as start() does (#222).
    if (!beginStart())
    {
        return;
    }
    // As in start(), until onStart() below takes over (#233).
    auto initializing = sg::make_scope_guard([this]() { endStart(0); });
    {
        TransportThread own(this);
        // An initialization that throws leaves the acceptor stopped, as in start() (#252).
        auto stopped = sg::make_scope_guard(
            [this]()
            {
                std::lock_guard<std::mutex> lock(m_stopMutex);
                m_stop = true;
            });
        onConfigure(m_settings);
        onInitialize(m_settings);
        stopped.dismiss();
    }
    initializing.dismiss();
    if (endStart(0))
    {
        // Cancelled by a stop() from the initialization's own callbacks: stop now. onStart() then finds the acceptor
        // stopped and lets go of it, as after a start() stopped before its thread got going.
        stop();
    }

    guard.dismiss();
    startThread(this);
}

bool Acceptor::beginStart()
{
    // From here until m_stop clears, a stop() finds the transport stopped and does nothing, and this then starts it.
    // Finishing a poll()-path stop below takes up to 5 s, so a stop() was lost that way in earnest -- and a binding's
    // close(), which stops and then waits for the start() or block() in progress, freed the transport that call went
    // on to start, or waited for ever on it (#222). So a stop() in that time records itself, and the start is
    // cancelled once the drain is done: start() or block() returns, the transport still stopped.
    bool drain = false;
    {
        std::unique_lock<std::mutex> lock(m_stopMutex);
        // A stop() still under way cancels the start (#251). The run it stops may already have let go of m_processing
        // -- its onStart() has returned -- while onStop(), the join and logging the sessions on again have not
        // finished. Started now, the acceptor ran onInitialize() beside onStop(), and that stop() returned with this
        // run going on a thread it had not joined. Waiting for the stop() and then starting would end no better: the
        // acceptor running once both had returned, which a binding's close() frees or waits on for ever, as above. So
        // the start loses, as one a stop() overlaps does above and in #233, and returns at once -- unless that stop()
        // hands its teardown to the next poller (m_stopLeavesDrain). Returned at once, the start left that drain to a
        // poll() that may never come: the sessions disabled, the peer never logged out. Such a stop() runs no onStop()
        // and no callback of its own, and returns as soon as it has handed over, so the start waits for it and finishes
        // the drain below, cancelled, as one a stop() overlaps during its drain is. Nor does it stop the admin server:
        // poll() never counts the acceptor in with it, so its stop() counts nothing out (#287). Counted out, the last
        // count's stop() joined the admin server's thread, which runs a session reset's toAdmin() and onLogout(), and
        // this start waited through them (#254). Not on a thread the acceptor owns, which never waits here.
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
        // Decided in the same hold: with the acceptor stopped and no stop() under way, none begins before this start
        // clears m_stop -- one made meanwhile records itself, as above -- so the drain never runs beside onStop().
        drain = !m_firstPoll && isStopped();
    }
    auto starting = sg::make_scope_guard(
        [this]()
        {
            std::lock_guard<std::mutex> lock(m_stopMutex);
            m_starting = false;
        });

    // A stop() of an acceptor poll() was running leaves its teardown to onPoll() (#203): the Logout, the wait for the
    // answer, the disconnect, closing the server and logging the sessions on again all happen in the polls after it,
    // until poll() returns false. Restarted before then, the acceptor bound a new server beside the old one, which
    // still held the port, and its sessions stayed disabled (#222). Finish the stop as polling to false would -- up to
    // 5 s while a peer stays logged on -- after which the acceptor is no longer poll()-driven: a later stop() tears
    // down the start, and a later poll() initializes it again. The drain's callbacks run on this thread, marked as
    // the transport's own: a stop() from one of them belongs to the stop being finished, not to this start, and does
    // nothing, as it does while polling to false.
    if (drain)
    {
        TransportThread own(this);
        while (onPoll())
        {
            process_sleep(0.01);
        }
        m_firstPoll = true;
    }

    // Under m_stopMutex, where stop() reads isStopped(): a stop() either came in before this, and cancels the start,
    // or finds the transport started and stops it. One under way here has cancelled this start: one under way when it
    // began cancelled it above, and one begun since found it marked and cancelled it. So m_initializing is never set
    // while a stop() runs, and a stop() waits on entry for it to clear (#233, #251). None begun since the first hold
    // leaves a drain to finish: start() and block() refuse an acceptor poll() is running, and none can begin polling
    // while this start is processing.
    std::lock_guard<std::mutex> lock(m_stopMutex);
    starting.dismiss();
    m_starting = false;
    if (m_startCancelled)
    {
        m_startCancelled = false;
        return false;
    }
    m_stop = false;
    // Until endStart(): a stop() from another thread waits for the initialization, and one from a thread this
    // acceptor owns cancels it (#233).
    m_initializing = true;
    return true;
}
bool Acceptor::endStart(thread_id thread)
{
    std::lock_guard<std::mutex> lock(m_stopMutex);
    // Only a thread start() spawned is recorded. block() runs on its caller's thread, and a start() or block() whose
    // initialization threw spawned none. Recording "none" for such a start lost the thread of a run still going -- a
    // threaded acceptor's, whose onStart() returns once its listeners run, which a second start() then found
    // unmarked, until #252 refused it -- and no stop() joined that thread.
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

bool Acceptor::poll() EXCEPT(ConfigError, RuntimeError)
{
    // Processing for the whole call, onPoll() included, as a start() thread and block() are for theirs (#222). The
    // callbacks a reactor pass delivers run inside it, so a start(), block() or poll() that one of them makes -- or
    // that another thread makes meanwhile -- is refused, as it is during those. Released before onPoll(), as it was,
    // such a start() initialized the acceptor again under the pass delivering it: it overwrote the server that pass
    // was using, and the bind failed on the port that server still held. Claimed in one step, as in start() (#294).
    if (m_processing.exchange(true))
    {
        throw RuntimeError("Acceptor::poll called when already processing messages");
    }
    auto guard = sg::make_scope_guard([this]() { m_processing = false; });

    if (m_firstPoll)
    {
        // A stop() still under way: the poll() loses, as a start() does in beginStart() (#251). Initialized now, the
        // acceptor ran onInitialize() beside onStop(), and that stop() returned with the acceptor running again. It
        // returns false, which it would once stopped, and the next poll() initializes the acceptor. m_stop is cleared
        // in the same hold.
        {
            std::lock_guard<std::mutex> lock(m_stopMutex);
            if (m_stopping)
            {
                return false;
            }
            // Started by start() or block() and not stopped since: a threaded acceptor, whose onStart() returns once
            // its listeners run, so nothing marks it as processing. Initialized again, it failed to bind the ports its
            // own listeners held (#252). Tested once claimed, unlike start()'s first test, with m_firstPoll, which only
            // the call holding the mark changes. A first poll() refused here holds the mark only until it throws, and
            // an acceptor start() or block() has started makes no call of its own that it could refuse meanwhile.
            if (!isStopped())
            {
                throw RuntimeError("Acceptor::poll called on an acceptor start() or block() has started; "
                                   "stop() it first");
            }
            m_stop = false;
            // Until endStart(), as for start() and block() (#233): a stop() from another thread waits for the
            // initialization, and one from this thread -- one of the initialization's own callbacks -- or from a thread
            // the acceptor owns cancels it (#253). Unmarked, a stop() meanwhile tore the acceptor down beside
            // onInitialize() and returned with the initialization still going; a threaded acceptor's listeners bound
            // after its onStop() stayed bound, with no thread to accept on them, on an acceptor that read as stopped.
            m_initializing = true;
        }
        try
        {
            PollInitialization initialization{this, t_pollInitializations};
            t_pollInitializations = &initialization;
            auto leave = sg::make_scope_guard([&initialization]() { t_pollInitializations = initialization.outer; });
            // An initialization that throws leaves the acceptor stopped, as in start(), so a later poll() initializes
            // it again (#252). Set before endStart() below lets a stop() waiting on the initialization go on.
            auto stopped = sg::make_scope_guard(
                [this]()
                {
                    std::lock_guard<std::mutex> lock(m_stopMutex);
                    m_stop = true;
                });
            onConfigure(m_settings);
            onInitialize(m_settings);
            stopped.dismiss();
        }
        catch (...)
        {
            // Ended on every way out, so that a stop() waiting for the initialization goes on, to find the acceptor
            // stopped. A stop() one of the initialization's callbacks made meanwhile, which cancelled it, is made now,
            // and finds the same.
            if (endStart(0))
            {
                stop();
            }
            throw;
        }
        // Driven by poll() from here, before a stop() waiting for the initialization goes on: it hands its teardown to
        // the drain the polls after it run, as for any reactor acceptor poll() drives, and knows that as it begins
        // (#251). Cleared after the initialization, with nothing marking it, m_firstPoll changed under such a stop()
        // between that prediction and its decision (#253).
        m_firstPoll = false;
        if (endStart(0))
        {
            // Cancelled by a stop() from the initialization's own callbacks: stop now. A reactor acceptor hands its
            // teardown to the drain onPoll() runs below, which closes the server the initialization built; a threaded
            // one closes its listeners here.
            stop();
        }
    }

    return onPoll();
}

void Acceptor::stop(bool force)
{
    // Whether this acceptor's start() counted it in with the admin server, taken with the claim below (#287).
    bool counted = false;
    // One stop at a time (#174). A caller that finds one running waits for it to finish, so that when stop()
    // returns the transport's threads are joined and it may be destroyed; before, the second caller returned
    // at once, and two that arrived together both logged out and both joined the same threads. A transport's
    // own thread does not wait, since the stop running joins it: it returns at once, as every caller did.
    {
        std::unique_lock<std::mutex> lock(m_stopMutex);
        // A start(), block() or first poll() is initializing the acceptor (#233, #253). Stopped now, onStop() ran under
        // onInitialize(), and the thread start() then spawned was never joined: a binding's close() freed the acceptor
        // under it. Wait until the initialization has ended -- start() has recorded that thread -- and stop the
        // acceptor as started. A thread the acceptor owns -- start()'s or block()'s caller itself, in one of the
        // initialization's callbacks -- or poll()'s caller in one of them would wait on itself: it cancels the start
        // instead, which then stops the acceptor.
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
                // That stop() may have been made on one of the acceptor's own threads, which it could not join (#255).
                joinThreadsLeftByStop(lock);
            }
            return;
        }
        if (isStopped())
        {
            // A start() or block() that has not yet cleared m_stop would start the transport once this returned:
            // cancel it instead (#222). Not from a callback the drain in beginStart() delivers, on its own thread:
            // that stop() belongs to the stop being finished, and does nothing, as it does while polling to false.
            if (m_starting && !TransportThread::isOwnedBy(this))
            {
                m_startCancelled = true;
            }
            // A stop() made from a callback on one of the acceptor's own threads -- the thread start() spawned, or a
            // threaded acceptor's connection thread -- stopped it without joining that thread, which runs on and uses
            // the acceptor until it ends. Returned at once, this let its caller destroy the acceptor under it (#255).
            joinThreadsLeftByStop(lock);
            return;
        }
        // A start() or block() past beginStart()'s first hold, which found no stop() under way, and not yet past its
        // last would go on to start the acceptor beside this stop()'s teardown, or once it had returned: cancel it, as
        // above for a stopped acceptor (#251).
        if (m_starting)
        {
            m_startCancelled = true;
        }
        // Whether this stop() hands its teardown to the next poller below (#203): a reactor acceptor poll() drives,
        // forced or not (#232). Known now, for a start() that meets this stop() under way: that start() waits for it
        // and finishes the drain (#251). What decides it holds while this stop() runs: no start gets past
        // beginStart(), no first poll() begins initializing, and one initializing as this stop() began was waited for
        // above, and cleared m_firstPoll before it let this go on (#253).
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

    // Counted out only if start() counted this acceptor in: block() and poll() never do, nor does a start() that failed
    // before HttpServer::startGlobal() returned. Counted out by every stop() that found the acceptor running, such an
    // acceptor stopped and deleted the admin server another transport's start() ran, under that transport -- and a
    // poll()-driven one's stop() joined the admin server's thread under a start() waiting for that stop() (#287, #254).
    if (counted)
    {
        HttpServer::stopGlobal(m_settings);
    }

    std::vector<Session *> enabledSessions;

    Sessions sessions = m_sessions;
    Sessions::iterator i = sessions.begin();
    for (; i != sessions.end(); ++i)
    {
        Session *pSession = Session::lookupSession(i->first);
        if (pSession && pSession->isEnabled())
        {
            enabledSessions.push_back(pSession);
            pSession->logout();
            Session::unregisterSession(pSession->getSessionID());
        }
    }

    // #203: on the poll() path there is no reactor thread to drive the queued
    // logout during the wait below, and re-enabling the sessions afterwards would
    // discard it before any poll() could send it -- so the peer never sees a
    // Logout and poll() spins. Hand the logout, the disconnect and the re-enable
    // to onPoll()'s stopped drain and return now; poll() drives it to completion.
    // Only the reactor acceptors drain in onPoll() (pollDrainsStop), and only when
    // poll() drives them: m_threadid == 0 rules out a start() thread (which this
    // stop must still join), and m_firstPoll being clear -- only poll() clears it,
    // and start() and block() set it again (#222) -- rules out block(), whose own
    // onStart() tail drains. A forced stop() hands it over too (#232): force skips
    // only the wait below, which this path does not make, and the teardown below
    // would log the sessions on again at once, discarding the Logout with no thread
    // to send it. Every other transport tears down at once below, as before.
    // m_threadid is read under m_stopMutex, where start() records it (#233).
    if (pollDrainsStop() && !m_firstPoll)
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        if (m_threadid == 0)
        {
            m_pollStopSessions = enabledSessions;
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

    // Taken under m_stopMutex, where start() records it, together with setting m_stop (#233): a start() made once
    // onStart() has returned cannot have this stop() join, or forget, the thread it spawns.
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
            // never joined, and a later stop() found the acceptor stopped and returned at once (#255). Left recorded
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

void Acceptor::joinThreadsLeftByStop(std::unique_lock<std::mutex> &lock)
{
    thread_id thread = 0;
    if (m_threadLeftByStop && !thread_is_self(m_threadid))
    {
        thread = m_threadid;
        m_threadid = 0;
        m_threadLeftByStop = false;
    }
    // On a thread the acceptor owns this can only be the connection thread left -- the stop() that left it joined every
    // other -- which cannot join itself.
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

void Acceptor::setConnectionThreadLeftByStop()
{
    std::lock_guard<std::mutex> lock(m_stopMutex);
    m_connectionThreadLeftByStop = true;
}

void Acceptor::endThread()
{
    std::lock_guard<std::mutex> lock(m_stopMutex);
    if (m_threadLeftByStop && thread_is_self(m_threadid))
    {
        // A stop() made on this thread left it recorded, and no stop() from another thread has taken it to join. None
        // can once this hold is released, which is this thread's last use of the acceptor: it lets itself go instead.
        m_threadid = 0;
        m_threadLeftByStop = false;
        thread_detach(thread_self());
    }
    // In the same hold, so that a start(), block() or poll() -- refused until this clears -- never finds the thread
    // still recorded.
    m_processing = false;
}

void Acceptor::completePollStop()
{
    std::lock_guard<std::mutex> lock(m_stopMutex);
    for (Session *session : m_pollStopSessions)
    {
        session->logon();
    }
    m_pollStopSessions.clear();
}

bool Acceptor::isLoggedOn() const
{
    Sessions sessions = m_sessions;
    for (Sessions::value_type const &sessionIDWithSession : sessions)
    {
        if (sessionIDWithSession.second->isLoggedOn())
        {
            return true;
        }
    }
    return false;
}

THREAD_PROC Acceptor::startThread(void *p)
{
    Acceptor *pAcceptor = static_cast<Acceptor *>(p);
    auto guard = sg::make_scope_guard([pAcceptor]() { pAcceptor->endThread(); });
    TransportThread own(pAcceptor);
    pAcceptor->onStart();
    return 0;
}
} // namespace FIX
