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

// #233: a stop() while start() or block() is initializing the transport -- after beginStart() has cleared m_stop, and
// before the thread that runs the transport is recorded. Stand-in transports, an Acceptor and an Initiator with no
// sockets, hold the initialization open in onInitialize() and record what onStart() and onStop() do, so each case is
// deterministic. Before the fix, a stop() from another thread ran onStop() under onInitialize() and returned without
// joining the thread start() went on to spawn, which then ran onStart() on whatever the caller had done with the
// transport; a stop() from one of the initialization's own callbacks did the same from inside it. An initiator has one
// more way into the window: #221 lets start() and block() take it over from poll() without a stop, so a stop() can
// already be under way, past its check on entry, when the start begins -- which #251 now cancels.
//
// #251, the other way round: a start(), block() or first poll() made while a stop() is still tearing the transport down
// -- the stopped run's onStart() has returned, so processing is let go, but onStop() still runs. It initialized the
// transport beside onStop(), and the stop() returned with the new run going on a thread it had not joined. Now the
// start loses, as it does to a stop() that overlaps it any other way: it returns without starting, and the transport is
// stopped once both have returned. The stand-ins' onStop() holds on after waking onStart(), to keep that teardown open.
//
// #255: a stop() made on the thread start() spawned -- from a callback it runs -- cannot join that thread, which runs
// on after it: in the callback, then in the rest of onStart(). That stop() forgot it: a stop() from another thread
// found the transport stopped and returned at once, while the thread ran on in the transport its caller could now
// destroy, and nothing ever joined it. The stand-ins' onStart() runs duringStart, which stops the transport and goes on
// a while. A threaded transport's onStop(), made on one of its connection threads, cannot join that thread either; the
// stand-ins' onStart() can spawn one, running duringConnection, which their onStop() leaves when made on it.

#include "config.h"

#include <Acceptor.h>
#include <Application.h>
#include <Exceptions.h>
#include <Initiator.h>
#include <MessageStore.h>
#include <Responder.h>
#include <Session.h>
#include <SessionSettings.h>
#include <Utility.h>
#include <fix42/Logon.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"

using namespace FIX;

namespace
{
using Clock = std::chrono::steady_clock;

bool waitFor(const std::function<bool()> &done, std::chrono::milliseconds limit = std::chrono::milliseconds(5000))
{
    const Clock::time_point deadline = Clock::now() + limit;
    while (!done())
    {
        if (Clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

double secondsSince(Clock::time_point begin) { return std::chrono::duration<double>(Clock::now() - begin).count(); }

// Holds a thread on after the function it ran has returned: destroyed as the thread ends, it sleeps for ms, then sets
// *ended.
struct LingerAtThreadEnd
{
    int ms = 0;
    std::atomic<bool> *ended = nullptr;
    ~LingerAtThreadEnd()
    {
        if (ended)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            *ended = true;
        }
    }
};

// What both stand-ins record. onInitialize() runs duringInitialize on the starting thread; onStart() runs until the
// transport is stopped, as a reactor does; onStop() notes whether it ran while onInitialize() did.
class Probe
{
public:
    std::function<void()> duringInitialize;
    // Run first in onStart(), on the thread that runs the transport: as a callback a reactor's pass delivers.
    std::function<void()> duringStart;
    // Run in an acceptor's onPoll(), on the thread that called poll().
    std::function<void()> duringPoll;
    std::atomic<bool> initializing{false};
    std::atomic<bool> stopOverlappedInitialize{false};
    std::atomic<int> startsEntered{0};
    std::atomic<int> startsReturned{0};
    // onStart() returns at once instead, as a threaded acceptor's does once it has spawned its listeners: the transport
    // goes on running with nothing marking it as processing. The thread that ran it takes lingerOnEndMs more to end,
    // so a stop() that joins it returns only once threadEnded is set. Set before the transport starts.
    bool startReturnsAtOnce = false;
    int lingerOnEndMs = 0;
    std::atomic<bool> threadEnded{false};
    // How long onStop() goes on once it has woken onStart(): a stop() still tearing the transport down (#251).
    std::atomic<int> holdAfterStopMs{0};
    std::atomic<bool> inStop{false};
    std::atomic<bool> initializedDuringStop{false};
    std::atomic<int> initializations{0};
    // #255, as a threaded transport has them: a connection thread, which onStart() spawns, marked as the transport's
    // own, to run duringConnection -- a callback that stops the transport. onStop() made on it leaves it running, as a
    // threaded transport's does, since it cannot join itself; made on any other thread, onStop() joins it. Set before
    // the transport starts.
    std::function<void()> duringConnection;
    std::atomic<int> stops{0};

    Probe() = default;
    Probe(const Probe &) = delete;
    Probe &operator=(const Probe &) = delete;
    ~Probe()
    {
        // Never destroyed joinable, whatever a case found.
        if (m_connection.joinable())
        {
            m_connection.join();
        }
    }

    void initialize()
    {
        ++initializations;
        if (inStop)
        {
            initializedDuringStop = true;
        }
        initializing = true;
        struct Done
        {
            std::atomic<bool> &flag;
            ~Done() { flag = false; }
        } done{initializing};
        if (duringInitialize)
        {
            duringInitialize();
        }
    }

    template <class Transport> void start(const Transport &transport)
    {
        ++startsEntered;
        if (duringStart)
        {
            duringStart();
        }
        if (duringConnection)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_connection = std::thread(
                [owner = transport.owner(), during = duringConnection]()
                {
                    TransportThread own(owner);
                    during();
                });
        }
        if (startReturnsAtOnce)
        {
            thread_local LingerAtThreadEnd linger;
            linger.ms = lingerOnEndMs;
            linger.ended = &threadEnded;
            ++startsReturned;
            return;
        }
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_stopped.wait_for(lock, std::chrono::seconds(10), [&transport]() { return transport.isStopped(); });
        }
        ++startsReturned;
    }

    // Returns whether it ran on the connection thread, which it then leaves running.
    bool stop()
    {
        ++stops;
        inStop = true;
        if (initializing)
        {
            stopOverlappedInitialize = true;
        }
        bool onConnection = false;
        std::thread connection;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_connection.joinable())
            {
                if (m_connection.get_id() == std::this_thread::get_id())
                {
                    onConnection = true;
                }
                else
                {
                    connection = std::move(m_connection);
                }
            }
        }
        m_stopped.notify_all();
        std::this_thread::sleep_for(std::chrono::milliseconds(holdAfterStopMs.load()));
        if (connection.joinable())
        {
            connection.join();
        }
        inStop = false;
        return onConnection;
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_stopped;
    std::thread m_connection; // guarded by m_mutex
};

SessionSettings probeSettings(bool initiator)
{
    // A session ID of its own for each transport: one a failing case leaves behind stays registered.
    static std::atomic<int> next{0};
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=" << (initiator ? "initiator" : "acceptor")
           << "\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n[SESSION]\nBeginString=FIX.4.2\n"
           << "SenderCompID=STOPDURINGSTART" << ++next << "\nTargetCompID=PEER\n";
    return SessionSettings(config);
}

class ProbeAcceptor : public Acceptor
{
public:
    static constexpr bool initiator = false;
    ProbeAcceptor(Application &application, MessageStoreFactory &factory, const SessionSettings &settings)
        : Acceptor(application, factory, settings)
    {
    }
    const void *owner() const { return static_cast<const Acceptor *>(this); }
    Probe probe;

private:
    void onInitialize(const SessionSettings &) EXCEPT(RuntimeError) override { probe.initialize(); }
    void onStart() override { probe.start(*this); }
    bool onPoll() override
    {
        if (probe.duringPoll)
        {
            probe.duringPoll();
        }
        return false;
    }
    void onStop() override
    {
        if (probe.stop())
        {
            setConnectionThreadLeftByStop();
        }
    }
};

class ProbeInitiator : public Initiator
{
public:
    static constexpr bool initiator = true;
    ProbeInitiator(Application &application, MessageStoreFactory &factory, const SessionSettings &settings)
        : Initiator(application, factory, settings)
    {
    }
    const void *owner() const { return static_cast<const Initiator *>(this); }
    bool connected(const SessionID &sessionID) const { return isConnected(sessionID); }
    bool disconnected(const SessionID &sessionID) const { return isDisconnected(sessionID); }
    Probe probe;

private:
    void onInitialize(const SessionSettings &) EXCEPT(RuntimeError) override { probe.initialize(); }
    void onStart() override { probe.start(*this); }
    bool onPoll() override { return false; }
    void onStop() override
    {
        if (probe.stop())
        {
            setConnectionThreadLeftByStop();
        }
    }
    // Connected at once. Only poll() connects here, in the take-over case, which logs the session on itself.
    void doConnect(const SessionID &sessionID, const Dictionary &) override { setConnected(sessionID); }
};

// A stand-in initiator whose stop() leaves its teardown to the next poller, as a reactor initiator's does when poll()
// drives it (#221), and whose onPoll() finishes that drain at once. stop() asks pollDrainsStop() as it begins, to
// record whether it will leave a drain (#251), and again where it decides, once it has logged the sessions out: the
// first call made with the session logged out waits until release(), holding that stop() under way.
class DrainingInitiator : public ProbeInitiator
{
public:
    using ProbeInitiator::ProbeInitiator;
    // Whether a stop() has reached its decision, where it is held until release().
    bool held() const { return m_held; }
    void release()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_released = true;
        }
        m_release.notify_all();
    }
    bool drainPending() const { return pollStopPending(); }

private:
    bool pollDrainsStop() const override
    {
        if (!m_held && sessionLoggedOut())
        {
            m_held = true;
            std::unique_lock<std::mutex> lock(m_mutex);
            m_release.wait_for(lock, std::chrono::seconds(10), [this]() { return m_released; });
        }
        return true;
    }
    bool onPoll() override
    {
        if (isStopped() && pollStopPending())
        {
            completePollStop();
        }
        return false;
    }
    bool sessionLoggedOut() const
    {
        for (const SessionID &sessionID : getSessions())
        {
            Session *session = Session::lookupSession(sessionID);
            if (session && !session->isEnabled())
            {
                return true;
            }
        }
        return false;
    }

    mutable std::atomic<bool> m_held{false};
    mutable std::mutex m_mutex;
    mutable std::condition_variable m_release;
    bool m_released = false;
};

// What the session the take-over case logs on sends goes here, and is dropped.
struct NullResponder : public Responder
{
    bool send(const std::string &) override { return true; }
    void disconnect() override {}
};

// The counterparty's answer to the session's Logon.
FIX42::Logon peerLogon(const SessionID &sessionID)
{
    FIX42::Logon logon;
    logon.set(EncryptMethod(0));
    logon.set(HeartBtInt(30));
    Header &header = logon.getHeader();
    header.setField(SenderCompID(sessionID.getTargetCompID().getValue()));
    header.setField(TargetCompID(sessionID.getSenderCompID().getValue()));
    header.setField(SendingTime(UtcTimeStamp::now()));
    header.setField(MsgSeqNum(1));
    header.setField(BodyLength(logon.bodyLength()));
    logon.getTrailer().setField(CheckSum(logon.checkSum()));
    return logon;
}

// The transport with what it refers to. Shared with the thread that starts it, so that a thread a failing case
// leaves behind keeps it alive rather than using it freed.
template <class Transport> struct Rig
{
    NullApplication application;
    MemoryStoreFactory factory;
    Transport transport;
    Rig() : transport(application, factory, probeSettings(Transport::initiator)) {}
};

enum class Call
{
    start,
    block,
    poll
};

const char *callName(Call call) { return call == Call::start ? "start()" : call == Call::block ? "block()" : "poll()"; }

// Runs start(), block() or poll() on a thread of its own.
template <class Transport> class Starter
{
public:
    Starter(const std::shared_ptr<Rig<Transport>> &rig, bool viaBlock)
        : Starter(rig, viaBlock ? Call::block : Call::start)
    {
    }
    Starter(const std::shared_ptr<Rig<Transport>> &rig, Call call) : m_state(std::make_shared<State>())
    {
        std::shared_ptr<State> state = m_state;
        m_thread = std::thread(
            [rig, state, call]()
            {
                try
                {
                    state->calling = true;
                    if (call == Call::start)
                    {
                        rig->transport.start();
                    }
                    else if (call == Call::block)
                    {
                        rig->transport.block();
                    }
                    else
                    {
                        const bool polled = rig->transport.poll();
                        std::lock_guard<std::mutex> lock(state->mutex);
                        state->polled = polled ? "returned true" : "returned false";
                    }
                }
                catch (const std::exception &e)
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->error = e.what();
                }
                state->returned = true;
            });
    }
    Starter(const Starter &) = delete;
    Starter &operator=(const Starter &) = delete;
    ~Starter()
    {
        // One that never returns is left running, with the transport it keeps, rather than waited on for ever.
        if (returned(std::chrono::seconds(2)))
        {
            m_thread.join();
        }
        else
        {
            m_thread.detach();
        }
    }

    bool returned(std::chrono::milliseconds limit)
    {
        std::shared_ptr<State> state = m_state;
        return waitFor([state]() { return state->returned.load(); }, limit);
    }
    // Whether the thread has reached its call, from where it is a few instructions from the transport's first lock.
    bool calling() const { return m_state->calling; }
    std::string error()
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->error;
    }
    // For poll(): "returned true" or "returned false", once it has returned without throwing.
    std::string polled()
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->polled;
    }

private:
    struct State
    {
        std::atomic<bool> calling{false};
        std::atomic<bool> returned{false};
        std::mutex mutex;
        std::string error;
        std::string polled;
    };
    std::shared_ptr<State> m_state;
    std::thread m_thread;
};

// Before the fix the thread start() spawned could run onStart() after the case had finished checking: stop the
// transport if a failing case left it running, and let that thread end before the transport goes, so that the case
// reports rather than crashes.
template <class Transport> void settle(Rig<Transport> &rig)
{
    rig.transport.stop();
    Probe &probe = rig.transport.probe;
    waitFor([&probe]() { return probe.startsReturned.load() == probe.startsEntered.load(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

// A stop() from another thread while start(), block() or a first poll() initializes waits for the initialization, then
// stops the transport as started: onStop() does not run under onInitialize(), and when stop() returns the thread
// start() spawned -- which ran onStart() -- has been joined. poll() runs no onStart(); it returns false, the transport
// stopped once both have returned. Before #253 a first poll()'s initialization was not marked: the stop() tore the
// transport down under onInitialize() and returned at once.
template <class Transport> void checkAStopFromAnotherThreadWaitsForTheInitialization(Call call)
{
    INFO(callName(call));
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    std::shared_ptr<std::atomic<int>> phase = std::make_shared<std::atomic<int>>(0);
    transport.probe.duringInitialize = [phase]()
    {
        *phase = 1;
        waitFor([phase]() { return phase->load() == 2; });
        // Time for the stop() below to reach the transport while this still initializes.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    };

    Starter<Transport> starter(rig, call);
    REQUIRE(waitFor([phase]() { return phase->load() == 1; }));
    *phase = 2;
    transport.stop();
    const int returnedAtStop = transport.probe.startsReturned;
    const bool initializingAtStop = transport.probe.initializing;

    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK_FALSE(initializingAtStop);
    CHECK(transport.isStopped());
    if (call == Call::start)
    {
        CHECK(returnedAtStop == 1);
    }
    REQUIRE(starter.returned(std::chrono::seconds(5)));
    CHECK(starter.error() == "");
    if (call == Call::poll)
    {
        CHECK(starter.polled() == "returned false");
    }
    settle(*rig);
    const int started = call == Call::poll ? 0 : 1;
    CHECK(transport.probe.startsEntered == started);
    CHECK(transport.probe.startsReturned == started);
    CHECK(transport.probe.stops == 1);
}

// A stop() from one of the initialization's own callbacks, on the calling thread, would wait on itself: it returns at
// once and cancels the start, which stops the transport -- start(), block() or poll() returns with it stopped, and with
// start()'s thread joined. poll() stops it once onInitialize() has returned, and returns false. Before #253 a first
// poll()'s callback tore the transport down from inside onInitialize().
template <class Transport> void checkAStopFromTheInitializationCancelsTheStart(Call call)
{
    INFO(callName(call));
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    Transport *self = &transport;
    std::shared_ptr<std::atomic<double>> stopSeconds = std::make_shared<std::atomic<double>>(-1);
    transport.probe.duringInitialize = [self, stopSeconds]()
    {
        const Clock::time_point begin = Clock::now();
        self->stop();
        *stopSeconds = secondsSince(begin);
    };

    std::string polled;
    {
        Starter<Transport> starter(rig, call);
        if (!starter.returned(std::chrono::seconds(10)))
        {
            FAIL(callName(call) << " never returned: the stop() made from its initialization waited on itself");
        }
        CHECK(starter.error() == "");
        polled = starter.polled();
    }
    const int returnedAtStart = transport.probe.startsReturned;

    CHECK(*stopSeconds >= 0);
    CHECK(*stopSeconds < 1.0);
    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.isStopped());
    if (call == Call::poll)
    {
        CHECK(polled == "returned false");
        CHECK(returnedAtStart == 0);
        CHECK(transport.probe.stops == 1);
        if constexpr (Transport::initiator)
        {
            // The first connect() pass, made after that stop(), starts no session.
            CHECK_FALSE(transport.connected(*transport.getSessions().begin()));
        }
    }
    else
    {
        CHECK(returnedAtStart == 1);
    }
    settle(*rig);
    CHECK(transport.probe.startsEntered == (call == Call::poll ? 0 : 1));
}

// A stop() from another thread the transport owns does not wait for the start either: it returns at once, while the
// initialization is still under way, and the start ends with the transport stopped.
template <class Transport> void checkAStopFromAnotherOwnedThreadDoesNotWait(Call call)
{
    INFO(callName(call));
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    Transport *self = &transport;
    std::shared_ptr<std::atomic<double>> stopSeconds = std::make_shared<std::atomic<double>>(-1);
    transport.probe.duringInitialize = [self, stopSeconds]()
    {
        std::thread owned(
            [self, stopSeconds]()
            {
                TransportThread own(self->owner());
                const Clock::time_point begin = Clock::now();
                self->stop();
                *stopSeconds = secondsSince(begin);
            });
        // Held open until that stop() returns, or for 2 s: one that waited for the initialization returns only after.
        if (waitFor([stopSeconds]() { return stopSeconds->load() >= 0; }, std::chrono::seconds(2)))
        {
            owned.join();
        }
        else
        {
            owned.detach();
        }
    };

    std::string polled;
    {
        Starter<Transport> starter(rig, call);
        REQUIRE(starter.returned(std::chrono::seconds(10)));
        CHECK(starter.error() == "");
        polled = starter.polled();
    }
    const int returnedAtStart = transport.probe.startsReturned;
    REQUIRE(waitFor([stopSeconds]() { return stopSeconds->load() >= 0; }, std::chrono::seconds(10)));

    CHECK(*stopSeconds < 1.0);
    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.isStopped());
    if (call == Call::poll)
    {
        CHECK(polled == "returned false");
        CHECK(returnedAtStart == 0);
        CHECK(transport.probe.stops == 1);
    }
    else
    {
        CHECK(returnedAtStart == 1);
    }
    settle(*rig);
    CHECK(transport.probe.startsEntered == (call == Call::poll ? 0 : 1));
}

// A stop() waiting for an initialization that then throws -- a bind failure, say -- goes on, and the transport ends
// stopped. An acceptor's failed initialization has left it stopped by then (#252), so that stop() finds nothing to tear
// down and runs no onStop(): the failure sets it stopped before letting the stop() go on.
template <class Transport> void checkAStopWaitingForAFailedInitializationGoesOn(Call call)
{
    INFO(callName(call));
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    std::shared_ptr<std::atomic<int>> phase = std::make_shared<std::atomic<int>>(0);
    transport.probe.duringInitialize = [phase]()
    {
        *phase = 1;
        waitFor([phase]() { return phase->load() == 2; });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        throw RuntimeError("the initialization failed");
    };

    Starter<Transport> starter(rig, call);
    REQUIRE(waitFor([phase]() { return phase->load() == 1; }));
    *phase = 2;
    // On a thread of its own, which keeps the transport: one left waiting would otherwise hang the case.
    std::shared_ptr<std::atomic<bool>> stopped = std::make_shared<std::atomic<bool>>(false);
    std::thread stopper(
        [rig, stopped]()
        {
            rig->transport.stop();
            *stopped = true;
        });
    const bool stopReturned = waitFor([stopped]() { return stopped->load(); });
    if (stopReturned)
    {
        stopper.join();
    }
    else
    {
        stopper.detach();
    }

    CHECK(stopReturned);
    REQUIRE(starter.returned(std::chrono::seconds(5)));
    CHECK(starter.error().find("the initialization failed") != std::string::npos);
    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.isStopped());
    CHECK(transport.probe.startsEntered == 0);
    if constexpr (!Transport::initiator)
    {
        CHECK(transport.probe.stops == 0);
    }
}

// A stop() from one of the initialization's own callbacks, which cancels it, still stops the transport when the
// initialization then throws: an acceptor's failure leaves it stopped (#252), and the stop() finds nothing to tear
// down; an initiator's leaves it reading as started (#287), and poll() makes the cancelled stop() once the
// initialization has thrown, so onStop() runs, after onInitialize(). Dropped with the cancellation, that stop() would
// have done nothing, where it tore the initiator down itself before a first poll()'s initialization was marked (#253).
template <class Transport> void checkAStopFromAFailingInitializationStillStops(Call call)
{
    INFO(callName(call));
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    Transport *self = &transport;
    std::shared_ptr<std::atomic<double>> stopSeconds = std::make_shared<std::atomic<double>>(-1);
    transport.probe.duringInitialize = [self, stopSeconds]()
    {
        const Clock::time_point begin = Clock::now();
        self->stop();
        *stopSeconds = secondsSince(begin);
        throw RuntimeError("the initialization failed");
    };

    {
        Starter<Transport> starter(rig, call);
        if (!starter.returned(std::chrono::seconds(10)))
        {
            FAIL(callName(call) << " never returned: the stop() made from its initialization waited on itself");
        }
        CHECK(starter.error().find("the initialization failed") != std::string::npos);
    }

    CHECK(*stopSeconds >= 0);
    CHECK(*stopSeconds < 1.0);
    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.isStopped());
    CHECK(transport.probe.startsEntered == 0);
    CHECK(transport.probe.stops == (Transport::initiator ? 1 : 0));
}

// A start() or block() made on a transport still running -- here one whose onStart() returned at once, as a threaded
// acceptor's does, so nothing marks it as processing. An acceptor refuses it as started and not stopped, before
// initializing anything (#252). An initiator, none of whose own onStart() returns before it is stopped, initializes
// again and fails there, as a second bind of a threaded acceptor's port did. Either way the thread of the run going is
// still the one stop() joins: stop() returns only once that thread has ended. The first version of #233's change
// recorded "no thread" as the start failed, and stop() returned with that thread still running, never to be joined.
template <class Transport> void checkAFailedStartOnARunningTransportKeepsItsThread(bool viaBlock)
{
    INFO((viaBlock ? "block()" : "start()"));
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    Probe &probe = transport.probe;
    probe.startReturnsAtOnce = true;
    probe.lingerOnEndMs = 1000;
    transport.start();
    REQUIRE(waitFor([&probe]() { return probe.startsReturned.load() == 1; }));
    REQUIRE_FALSE(transport.isStopped());

    probe.duringInitialize = []() { throw RuntimeError("the port is already bound"); };
    // Refused as already processing until the thread start() spawned has let go, just after onStart() returns.
    std::string error;
    for (int attempt = 0; attempt < 200; ++attempt)
    {
        error.clear();
        try
        {
            viaBlock ? transport.block() : transport.start();
        }
        catch (const std::exception &e)
        {
            error = e.what();
        }
        if (error.find("already processing") == std::string::npos)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if constexpr (Transport::initiator)
    {
        CHECK(error.find("the port is already bound") != std::string::npos);
    }
    else
    {
        CHECK(error.find("start() or block() has started; stop() it first") != std::string::npos);
        CHECK(probe.initializations == 1);
        CHECK_FALSE(transport.isStopped());
    }

    // On a thread of its own, left with the transport it keeps if it never returns.
    std::shared_ptr<std::atomic<bool>> stopReturned = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> endedWhenStopReturned = std::make_shared<std::atomic<bool>>(false);
    std::thread stopper(
        [rig, stopReturned, endedWhenStopReturned]()
        {
            rig->transport.stop();
            *endedWhenStopReturned = rig->transport.probe.threadEnded.load();
            *stopReturned = true;
        });
    const bool returned = waitFor([stopReturned]() { return stopReturned->load(); });
    if (returned)
    {
        stopper.join();
    }
    else
    {
        stopper.detach();
    }
    REQUIRE(returned);
    CHECK(*endedWhenStopReturned);
    // Not freed under that thread, which writes to the probe as it ends, whatever the case found.
    REQUIRE(waitFor([&probe]() { return probe.threadEnded.load(); }));
    CHECK(transport.isStopped());
}

// What a stop() made on the running thread does, step by step (#255).
struct OwnStop
{
    std::atomic<bool> started{false};      // start() has returned, so the thread it spawned is recorded
    std::atomic<bool> stopReturned{false}; // the stop() made on the running thread has returned
    std::atomic<bool> threadDone{false};   // duringStart has finished: the thread is leaving onStart()
};

// duringStart for these cases: once start() has recorded the thread -- a stop() before that cancels the start (#233)
// -- stop the transport on it, as a callback would, then go on for goOnMs, as the callback and onStart()'s tail do.
template <class Transport>
std::function<void()> stopOnTheRunningThread(Transport *self, const std::shared_ptr<OwnStop> &own, int goOnMs)
{
    return [self, own, goOnMs]()
    {
        waitFor([own]() { return own->started.load(); });
        self->stop();
        own->stopReturned = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(goOnMs));
        own->threadDone = true;
    };
}

// A stop() from another thread, made once the running thread's own stop() has returned, returns only once that thread
// has ended: joined, so that the transport may be destroyed. It returned at once, the thread still running.
template <class Transport> void checkALaterStopJoinsTheThreadAStopOnItLeft()
{
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    std::shared_ptr<OwnStop> own = std::make_shared<OwnStop>();
    transport.probe.duringStart = stopOnTheRunningThread(&transport, own, 300);
    transport.start();
    own->started = true;
    REQUIRE(waitFor([own]() { return own->stopReturned.load(); }));
    REQUIRE(transport.isStopped());

    transport.stop();
    CHECK(own->threadDone);
    // Not freed under that thread if the case failed.
    REQUIRE(waitFor([own]() { return own->threadDone.load(); }));
    settle(*rig);
}

// A stop() from another thread made while the running thread's own stop() is still under way waits for that stop(), as
// any does (#174) -- and then for the thread, which that stop() could not join. It returned once the stop() had.
template <class Transport> void checkAStopWaitingForAStopOnTheRunningThreadJoinsIt()
{
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    Probe &probe = transport.probe;
    std::shared_ptr<OwnStop> own = std::make_shared<OwnStop>();
    probe.holdAfterStopMs = 300; // the running thread's stop() stays under way in onStop()
    probe.duringStart = stopOnTheRunningThread(&transport, own, 300);
    transport.start();
    own->started = true;
    REQUIRE(waitFor([&probe]() { return probe.inStop.load(); }));

    transport.stop();
    CHECK(own->stopReturned);
    CHECK(own->threadDone);
    REQUIRE(waitFor([own]() { return own->threadDone.load(); }));
    probe.holdAfterStopMs = 0;
    settle(*rig);
}

// A thread a stop() on it left, and which no stop() from another thread has taken by the time it ends, detaches itself,
// since nothing else would join it. ThreadSanitizer reports a thread that ends neither joined nor detached -- a thread
// leak, as every such stop() left one -- so under it that is this case's check. Everywhere, the transport then starts
// again, and stops with the new run's thread joined.
template <class Transport> void checkAThreadAStopOnItLeftLetsItselfGo()
{
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    Probe &probe = transport.probe;
    std::shared_ptr<OwnStop> own = std::make_shared<OwnStop>();
    probe.duringStart = stopOnTheRunningThread(&transport, own, 0);
    transport.start();
    own->started = true;
    REQUIRE(waitFor([own]() { return own->threadDone.load(); }));
    REQUIRE(waitFor([&probe]() { return probe.startsReturned.load() == 1; }));

    // start() is refused while the thread still processes, until it lets go as it ends.
    probe.duringStart = nullptr;
    bool restarted = false;
    for (int attempt = 0; attempt < 200 && !restarted; ++attempt)
    {
        try
        {
            transport.start();
            restarted = true;
        }
        catch (const RuntimeError &)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    REQUIRE(restarted);
    REQUIRE(waitFor([&probe]() { return probe.startsEntered.load() == 2; }));
    transport.stop();
    CHECK(probe.startsReturned == 2);
    CHECK(transport.isStopped());
    settle(*rig);
}

// #255, as the threaded transports have it: a stop() made on one of the transport's connection threads, from a callback
// that thread runs, cannot join it in onStop(), which leaves it running and says so. A stop() from another thread made
// once that stop() has returned runs onStop() again, which joins the thread: it returned at once, the thread still
// running. A second stop() on the connection thread, which finds the transport stopped, runs nothing again: onStop()
// there could not join it either.
template <class Transport> void checkALaterStopRunsOnStopAgainForAConnectionThreadItsStopLeft()
{
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    Probe &probe = transport.probe;
    std::shared_ptr<OwnStop> own = std::make_shared<OwnStop>();
    std::shared_ptr<std::atomic<int>> stopsAfterItsSecond = std::make_shared<std::atomic<int>>(0);
    probe.startReturnsAtOnce = true; // as a threaded transport's onStart() does once it has spawned its threads
    probe.duringConnection = [self = &transport, own, stopsAfterItsSecond]()
    {
        waitFor([own]() { return own->started.load(); });
        self->stop();
        own->stopReturned = true;
        self->stop();
        *stopsAfterItsSecond = self->probe.stops.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        own->threadDone = true;
    };
    transport.start();
    own->started = true;
    REQUIRE(waitFor([own]() { return own->stopReturned.load(); }));
    REQUIRE(transport.isStopped());

    transport.stop();
    CHECK(own->threadDone);
    CHECK(probe.stops == 2);
    REQUIRE(waitFor([own]() { return own->threadDone.load(); }));
    CHECK(*stopsAfterItsSecond == 1);
    settle(*rig);
}

// The same, made while the connection thread's stop() is still under way: a stop() from another thread waits for it, as
// any does (#174), then runs onStop() again, which joins the thread the first one left. It returned once the first
// stop() had.
template <class Transport> void checkAStopWaitingForAStopOnAConnectionThreadRunsOnStopAgain()
{
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    Transport &transport = rig->transport;
    Probe &probe = transport.probe;
    std::shared_ptr<OwnStop> own = std::make_shared<OwnStop>();
    probe.startReturnsAtOnce = true;
    probe.holdAfterStopMs = 300; // the connection thread's stop() stays under way in onStop()
    probe.duringConnection = stopOnTheRunningThread(&transport, own, 300);
    transport.start();
    own->started = true;
    REQUIRE(waitFor([&probe]() { return probe.inStop.load(); }));

    transport.stop();
    CHECK(own->stopReturned);
    CHECK(own->threadDone);
    REQUIRE(waitFor([own]() { return own->threadDone.load(); }));
    probe.holdAfterStopMs = 0;
    settle(*rig);
}

// Joins a thread once it has set done, or, if it has not within 15 s, leaves it running with what it keeps.
struct JoinOnceDone
{
    std::thread &thread;
    std::shared_ptr<std::atomic<bool>> done;
    ~JoinOnceDone()
    {
        std::shared_ptr<std::atomic<bool>> finished = done;
        if (waitFor([finished]() { return finished->load(); }, std::chrono::seconds(15)))
        {
            thread.join();
        }
        else
        {
            thread.detach();
        }
    }
};

// An initiator's start() or block() can take it over from poll() while a stop() is under way (#221) -- here a stop()
// held past its check on entry by a session logged on through the stand-in: nothing answers the Logout, so stop()
// waits up to 10 s, in one-second steps, until the case disconnects the session. The start is cancelled, as one made
// during any stop()'s teardown is (#251): it returns at once without initializing, and the initiator is stopped once
// that stop() returns, whether it came from another thread or from one the initiator owns. Before, the start
// initialized beside that stop(), which waited for it where it takes the thread (#233).
void checkAStartTakingOverFromPollWhileAStopIsUnderWay(bool viaBlock, bool fromOwnedThread)
{
    INFO((viaBlock ? "block()" : "start()") << (fromOwnedThread ? ", stop() from an owned thread" : ""));
    static NullResponder responder; // outlives every session given it
    std::shared_ptr<Rig<ProbeInitiator>> rig = std::make_shared<Rig<ProbeInitiator>>();
    ProbeInitiator &transport = rig->transport;
    REQUIRE(transport.getSessions().size() == 1);
    const SessionID sessionID = *transport.getSessions().begin();
    Session *session = Session::lookupSession(sessionID);
    REQUIRE(session != nullptr);

    transport.poll(); // poll() drives the initiator from here, its session connected
    REQUIRE_FALSE(transport.isStopped());
    REQUIRE(transport.connected(sessionID));
    REQUIRE(transport.probe.initializations == 1);
    session->setResponder(&responder);
    session->next(UtcTimeStamp::now());
    session->next(peerLogon(sessionID), UtcTimeStamp::now());
    REQUIRE(session->isLoggedOn());

    std::shared_ptr<std::atomic<bool>> stopReturned = std::make_shared<std::atomic<bool>>(false);
    std::thread stopper(
        [rig, fromOwnedThread, stopReturned]()
        {
            if (fromOwnedThread)
            {
                TransportThread own(rig->transport.owner());
                rig->transport.stop();
            }
            else
            {
                rig->transport.stop();
            }
            *stopReturned = true;
        });
    // Joined once that stop() returns, or left with the transport it keeps.
    JoinOnceDone join{stopper, stopReturned};

    // Past the check on entry once it has logged the session out, and waiting for the logout.
    REQUIRE(waitFor([session]() { return !session->isEnabled(); }));
    bool stopRunningWhenTheStartReturned = false;
    {
        Starter<ProbeInitiator> starter(rig, viaBlock);
        REQUIRE(starter.returned(std::chrono::seconds(5)));
        stopRunningWhenTheStartReturned = !stopReturned->load();
        CHECK(starter.error() == "");
    }
    CHECK(stopRunningWhenTheStartReturned);
    // The logout that stop() waits for ends: it goes on, and stops the initiator.
    session->disconnect();
    REQUIRE(waitFor([stopReturned]() { return stopReturned->load(); }, std::chrono::seconds(15)));

    CHECK(transport.isStopped());
    CHECK(transport.probe.initializations == 1);
    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.probe.startsEntered == 0);
    settle(*rig);
}

// A start() or block() that meets a stop() which leaves a drain -- one handing its teardown to the next poller (#221)
// -- waits for that stop() to hand over, finishes the drain and returns cancelled (#251). Returned at once, as from any
// other teardown, it left the drain to a poll() that may never come: the session disabled for good, the peer never
// logged out. A forced stop() leaves the same drain on the poll() path (#232), and a start() that meets one waits for
// it the same way; it used to leave none, and the start returned at once.
void checkAStartMeetingAStopThatLeavesADrain(bool viaBlock, bool force)
{
    INFO((viaBlock ? "block()" : "start()") << (force ? ", stop(true)" : ", stop()"));
    std::shared_ptr<Rig<DrainingInitiator>> rig = std::make_shared<Rig<DrainingInitiator>>();
    DrainingInitiator &transport = rig->transport;
    REQUIRE(transport.getSessions().size() == 1);
    Session *session = Session::lookupSession(*transport.getSessions().begin());
    REQUIRE(session != nullptr);

    transport.poll(); // poll() drives the initiator from here
    REQUIRE_FALSE(transport.isStopped());
    REQUIRE(transport.probe.initializations == 1);

    std::shared_ptr<std::atomic<bool>> stopReturned = std::make_shared<std::atomic<bool>>(false);
    std::thread stopper(
        [rig, force, stopReturned]()
        {
            rig->transport.stop(force);
            *stopReturned = true;
        });
    JoinOnceDone join{stopper, stopReturned};
    // Let go however the case ends, before the stopper is joined.
    struct Release
    {
        DrainingInitiator &transport;
        ~Release() { transport.release(); }
    } release{transport};

    REQUIRE(waitFor([&transport]() { return transport.held(); }));
    CHECK_FALSE(session->isEnabled());
    bool returnedWhileHeld = false;
    {
        Starter<DrainingInitiator> starter(rig, viaBlock);
        REQUIRE(waitFor([&starter]() { return starter.calling(); }));
        // Not at all while a stop() that leaves a drain is held, forced or not, here for a second, by when the start
        // has long reached the transport's lock.
        returnedWhileHeld = starter.returned(std::chrono::seconds(1));
        transport.release();
        CHECK(starter.returned(std::chrono::seconds(5)));
        CHECK(starter.error() == "");
    }
    CHECK_FALSE(returnedWhileHeld);
    REQUIRE(waitFor([stopReturned]() { return stopReturned->load(); }));

    // Stopped and not started again, its drain finished: the session enabled, nothing pending.
    CHECK(transport.isStopped());
    CHECK(transport.probe.initializations == 1);
    CHECK(transport.probe.startsEntered == 0);
    CHECK(session->isEnabled());
    CHECK_FALSE(transport.drainPending());
    settle(*rig);
}

// A stop() from another thread while a first poll() initializes the initiator waits for the initialization, as one does
// for start()'s (#233, #253), and poll() drives the initiator by the time it goes on: the stop() knows as it begins
// that it hands its teardown to the drain the polls after it run, and a start() that meets it under way waits for it
// and finishes that drain (#251). Unmarked, the initialization went on under the stop(), which found the initiator not
// yet poll()-driven as it began and recorded no drain, though its decision, made once the poll() had finished, left
// one: the start() returned at once, the drain left to a poll() that may never come, the session disabled.
void checkAStopDuringAFirstPollsInitializationLeavesTheDrainItRecorded()
{
    std::shared_ptr<Rig<DrainingInitiator>> rig = std::make_shared<Rig<DrainingInitiator>>();
    DrainingInitiator &transport = rig->transport;
    REQUIRE(transport.getSessions().size() == 1);
    Session *session = Session::lookupSession(*transport.getSessions().begin());
    REQUIRE(session != nullptr);
    std::shared_ptr<std::atomic<int>> phase = std::make_shared<std::atomic<int>>(0);
    transport.probe.duringInitialize = [phase]()
    {
        *phase = 1;
        waitFor([phase]() { return phase->load() == 2; });
        // Time for the stop() below to reach the initiator while this still initializes.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    };

    Starter<DrainingInitiator> poller(rig, Call::poll);
    REQUIRE(waitFor([phase]() { return phase->load() == 1; }));
    std::shared_ptr<std::atomic<bool>> stopReturned = std::make_shared<std::atomic<bool>>(false);
    std::thread stopper(
        [rig, stopReturned]()
        {
            rig->transport.stop();
            *stopReturned = true;
        });
    JoinOnceDone join{stopper, stopReturned};
    // Let go however the case ends, before the stopper is joined.
    struct Release
    {
        DrainingInitiator &transport;
        ~Release() { transport.release(); }
    } release{transport};
    *phase = 2;

    // Held where it decides, once it has logged the session out, and the poll() returned: initialized, its first
    // connect() pass made.
    REQUIRE(waitFor([&transport]() { return transport.held(); }));
    REQUIRE(poller.returned(std::chrono::seconds(5)));
    CHECK(poller.error() == "");
    CHECK(poller.polled() == "returned false");
    bool returnedWhileHeld = false;
    {
        Starter<DrainingInitiator> starter(rig, Call::start);
        REQUIRE(waitFor([&starter]() { return starter.calling(); }));
        // Not at all while the stop() is held, here for a second, by when the start has long reached its lock.
        returnedWhileHeld = starter.returned(std::chrono::seconds(1));
        transport.release();
        CHECK(starter.returned(std::chrono::seconds(5)));
        CHECK(starter.error() == "");
    }
    CHECK_FALSE(returnedWhileHeld);
    REQUIRE(waitFor([stopReturned]() { return stopReturned->load(); }));

    // Stopped and not started again, its drain finished: the session enabled, nothing pending.
    CHECK(transport.isStopped());
    CHECK(transport.probe.initializations == 1);
    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.probe.startsEntered == 0);
    CHECK(session->isEnabled());
    CHECK_FALSE(transport.drainPending());
    settle(*rig);
}

// Calls start(), block() or poll() on a thread of its own -- marked as one the transport owns if asked -- again and
// again while it is refused as already processing, which it is until the stopped run's thread has let go, for up to
// 5 s. Records how the last call ended, and whether the stop() given had returned by then. Shares the rig, as Starter
// does.
template <class Transport> class Retrier
{
public:
    Retrier(const std::shared_ptr<Rig<Transport>> &rig, Call call, bool owned,
            const std::shared_ptr<std::atomic<bool>> &stopReturned)
        : m_state(std::make_shared<State>())
    {
        std::shared_ptr<State> state = m_state;
        m_thread = std::thread(
            [rig, call, owned, stopReturned, state]()
            {
                if (owned)
                {
                    TransportThread own(rig->transport.owner());
                    run(*rig, call, *state);
                }
                else
                {
                    run(*rig, call, *state);
                }
                state->stopReturnedFirst = stopReturned->load();
                state->returned = true;
            });
    }
    Retrier(const Retrier &) = delete;
    Retrier &operator=(const Retrier &) = delete;
    ~Retrier()
    {
        // One that never returns -- a block() let in, which runs until stopped -- is left running, with the transport
        // it keeps, rather than waited on for ever.
        if (returned(std::chrono::seconds(2)))
        {
            m_thread.join();
        }
        else
        {
            m_thread.detach();
        }
    }

    bool returned(std::chrono::milliseconds limit)
    {
        std::shared_ptr<State> state = m_state;
        return waitFor([state]() { return state->returned.load(); }, limit);
    }
    // "returned", or for poll() "returned true" or "returned false", or what the last call threw.
    std::string outcome()
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->outcome;
    }
    bool stopReturnedFirst() const { return m_state->stopReturnedFirst; }

private:
    struct State
    {
        std::atomic<bool> returned{false};
        std::atomic<bool> stopReturnedFirst{false};
        std::mutex mutex;
        std::string outcome;
    };

    static void run(Rig<Transport> &rig, Call call, State &state)
    {
        const Clock::time_point deadline = Clock::now() + std::chrono::seconds(5);
        for (;;)
        {
            std::string what = "returned";
            try
            {
                if (call == Call::start)
                {
                    rig.transport.start();
                }
                else if (call == Call::block)
                {
                    rig.transport.block();
                }
                else
                {
                    what = rig.transport.poll() ? "returned true" : "returned false";
                }
            }
            catch (const std::exception &e)
            {
                what = e.what();
            }
            if (what.find("already processing") != std::string::npos && Clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            std::lock_guard<std::mutex> lock(state.mutex);
            state.outcome = what;
            return;
        }
    }

    std::shared_ptr<State> m_state;
    std::thread m_thread;
};

// A transport start()ed, then stopped on a thread of its own whose onStop() holds on for holdMs after waking
// onStart(): once ready, that stop() is tearing the transport down, and the stopped run's onStart() has returned.
template <class Transport> struct StopInProgress
{
    std::shared_ptr<Rig<Transport>> rig = std::make_shared<Rig<Transport>>();
    std::shared_ptr<std::atomic<bool>> stopReturned = std::make_shared<std::atomic<bool>>(false);
    std::thread thread;
    bool ready = false;

    explicit StopInProgress(int holdMs)
    {
        Transport &transport = rig->transport;
        transport.probe.holdAfterStopMs = holdMs;
        transport.start();
        if (!waitFor([&transport]() { return transport.probe.startsEntered.load() == 1; }))
        {
            return;
        }
        std::shared_ptr<Rig<Transport>> shared = rig;
        std::shared_ptr<std::atomic<bool>> done = stopReturned;
        thread = std::thread(
            [shared, done]()
            {
                shared->transport.stop();
                *done = true;
            });
        ready = waitFor([&transport]()
                        { return transport.probe.inStop.load() && transport.probe.startsReturned.load() == 1; });
    }
    StopInProgress(const StopInProgress &) = delete;
    StopInProgress &operator=(const StopInProgress &) = delete;
    ~StopInProgress()
    {
        if (!thread.joinable())
        {
            return;
        }
        std::shared_ptr<std::atomic<bool>> done = stopReturned;
        if (waitFor([done]() { return done->load(); }, std::chrono::seconds(5)))
        {
            thread.join();
        }
        else
        {
            thread.detach();
        }
    }
    bool stopFinished(std::chrono::milliseconds limit)
    {
        std::shared_ptr<std::atomic<bool>> done = stopReturned;
        return waitFor([done]() { return done->load(); }, limit);
    }
};

// A start(), block() or first poll() made while a stop() tears the transport down -- the stopped run's onStart() has
// returned, so processing is let go, while onStop() holds on for 400 ms -- returns at once without initializing, on
// any thread, and the transport is stopped once both have returned: the start loses, as it does to a stop() that
// overlaps it any other way (#222, #233). poll() says so by returning false. Before, it initialized beside onStop(),
// and the stop() returned with the new run going.
template <class Transport> void checkAStartDuringAStopsTeardownIsCancelled(Call call, bool owned)
{
    INFO(callName(call) << (owned ? " on a thread the transport owns" : ""));
    StopInProgress<Transport> stopping(400);
    REQUIRE(stopping.ready);
    Transport &transport = stopping.rig->transport;
    {
        Retrier<Transport> second(stopping.rig, call, owned, stopping.stopReturned);
        REQUIRE(second.returned(std::chrono::seconds(5)));
        CHECK(second.outcome() == (call == Call::poll ? "returned false" : "returned"));
        CHECK_FALSE(second.stopReturnedFirst());
    }
    REQUIRE(stopping.stopFinished(std::chrono::seconds(10)));
    CHECK(transport.isStopped());
    CHECK_FALSE(transport.probe.initializedDuringStop);
    CHECK(transport.probe.initializations == 1);
    CHECK(transport.probe.startsEntered == 1);
    settle(*stopping.rig);
}

// An acceptor whose start(), block() or first poll() fails in its initialization is left stopped, as the call found it
// (#252): a stop() made after the failure has nothing to tear down, and runs no onStop(), and the call can be made
// again. The failure left it reading as started: that stop() tore down a run that never was, and #252's refusal would
// have turned every later start(), block() and poll() away.
void checkAFailedInitializationLeavesTheAcceptorStopped(Call call)
{
    INFO(callName(call));
    std::shared_ptr<Rig<ProbeAcceptor>> rig = std::make_shared<Rig<ProbeAcceptor>>();
    ProbeAcceptor &transport = rig->transport;
    Probe &probe = transport.probe;
    probe.startReturnsAtOnce = true; // so that block() returns, as a threaded acceptor's does
    // On a thread of its own, joined before this returns: block() runs onStart() on its caller's thread, whose end the
    // stand-in then records in the probe (LingerAtThreadEnd), so that thread has to end while the probe lives.
    const auto make = [&transport, call]() -> std::string
    {
        std::string result;
        std::thread caller(
            [&transport, call, &result]()
            {
                try
                {
                    if (call == Call::start)
                    {
                        transport.start();
                    }
                    else if (call == Call::block)
                    {
                        transport.block();
                    }
                    else
                    {
                        result = transport.poll() ? "returned true" : "returned false";
                        return;
                    }
                    result = "returned";
                }
                catch (const std::exception &e)
                {
                    result = e.what();
                }
            });
        caller.join();
        return result;
    };
    probe.duringInitialize = []() { throw RuntimeError("the port is already bound"); };
    CHECK(make() == "Runtime error: the port is already bound");
    CHECK(transport.isStopped());
    transport.stop();
    CHECK(probe.stops == 0);

    probe.duringInitialize = nullptr;
    CHECK(make() == (call == Call::poll ? "returned false" : "returned"));
    CHECK(probe.initializations == 2);
    CHECK_FALSE(transport.isStopped());
    transport.stop();
    CHECK(probe.stops == 1);
    CHECK(transport.isStopped());
    settle(*rig);
}
// poll() calls made at once on two threads run one at a time: the mark that refuses a call while another is processing
// is claimed in one step. Tested, then set, it let two calls in when they came together (#294), and onPoll() ran on
// both threads at once, where a reactor acceptor's monitor serves one. start() and block() claim it the same way, but
// their tests of a started acceptor, before the claim and after it, narrow the window there; a running acceptor's
// poll() has nothing after the claim, so this tests the claim alone. Whether two calls come together is timing, so a
// claim in two steps fails this only when they do; a claim made in one step never fails it.
void checkPollsMadeAtOnceRunOneAtATime()
{
    std::shared_ptr<Rig<ProbeAcceptor>> rig = std::make_shared<Rig<ProbeAcceptor>>();
    ProbeAcceptor &transport = rig->transport;
    Probe &probe = transport.probe;
    REQUIRE_FALSE(transport.poll());
    std::atomic<int> polls{0};
    std::atomic<int> inside{0};
    std::atomic<int> most{0};
    probe.duringPoll = [&polls, &inside, &most]()
    {
        ++polls;
        const int now = ++inside;
        int seen = most.load();
        while (now > seen && !most.compare_exchange_weak(seen, now))
        {
        }
        // Held a little, so that a second call let in arrives while the first is here.
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(20);
        while (std::chrono::steady_clock::now() < until)
        {
        }
        --inside;
    };
    constexpr int callers = 2;
    constexpr int rounds = 2000;
    std::atomic<int> arrived{0};
    std::vector<std::thread> threads;
    for (int each = 0; each < callers; ++each)
    {
        threads.emplace_back(
            [&transport, &arrived]()
            {
                for (int round = 1; round <= rounds; ++round)
                {
                    // Released together: each caller spins until the last has arrived.
                    ++arrived;
                    while (arrived.load() < round * callers)
                    {
                    }
                    try
                    {
                        transport.poll();
                    }
                    catch (const std::exception &)
                    {
                    }
                }
            });
    }
    for (std::thread &thread : threads)
    {
        thread.join();
    }
    CHECK(most == 1);
    // Each round let a call in, so the rounds tested something.
    CHECK(polls >= rounds);
    probe.duringPoll = nullptr;
    settle(*rig);
}

// A start() or block() refused on an acceptor that poll() runs, between its calls (#222), never refuses one of the
// loop's own poll() calls: it is refused before it claims the mark. Holding the mark for the test, a refused call would
// turn away, as already processing, a poll() that the loop made meanwhile: a draft of #252 that claimed first did so to
// 11,217 to 41,929 calls in 2,000,000, beside a start() refused over and over.
void checkARefusedStartLeavesAPollLoopAlone(Call call)
{
    INFO(callName(call));
    std::shared_ptr<Rig<ProbeAcceptor>> rig = std::make_shared<Rig<ProbeAcceptor>>();
    ProbeAcceptor &transport = rig->transport;
    REQUIRE_FALSE(transport.poll());
    const std::string name = call == Call::start ? "start" : "block";
    const std::string started =
        "Runtime error: Acceptor::" + name + " called on an acceptor poll() has started; stop() it first";
    const std::string processing = "Runtime error: Acceptor::" + name + " called when already processing messages";
    std::atomic<bool> done{false};
    std::atomic<int> calls{0};
    std::string unexpected;
    std::thread caller(
        [&]()
        {
            while (!done)
            {
                try
                {
                    call == Call::start ? transport.start() : transport.block();
                    unexpected = "returned";
                }
                catch (const std::exception &e)
                {
                    if (e.what() != started && e.what() != processing)
                    {
                        unexpected = e.what();
                    }
                }
                ++calls;
            }
        });
    // The loop begins once the caller has made its first call.
    waitFor([&calls]() { return calls.load() > 0; });
    int refused = 0;
    for (int each = 0; each < 200000; ++each)
    {
        try
        {
            transport.poll();
        }
        catch (const std::exception &)
        {
            ++refused;
        }
    }
    done = true;
    caller.join();
    CHECK(refused == 0);
    CHECK(unexpected == "");
    CHECK(calls > 0);
    settle(*rig);
}
} // namespace

TEST_CASE("AcceptorStopDuringStartTests")
{
    SECTION("aStopFromAnotherThreadWaitsForTheInitialization")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopFromAnotherThreadWaitsForTheInitialization<ProbeAcceptor>(call);
        }
    }
    SECTION("aStopFromTheInitializationCancelsTheStart")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopFromTheInitializationCancelsTheStart<ProbeAcceptor>(call);
        }
    }
    SECTION("aStopFromAnotherOwnedThreadDoesNotWait")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopFromAnotherOwnedThreadDoesNotWait<ProbeAcceptor>(call);
        }
    }
    SECTION("aStopWaitingForAFailedInitializationGoesOn")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopWaitingForAFailedInitializationGoesOn<ProbeAcceptor>(call);
        }
    }
    SECTION("aFailedStartOnARunningTransportKeepsItsThread")
    {
        checkAFailedStartOnARunningTransportKeepsItsThread<ProbeAcceptor>(false);
        checkAFailedStartOnARunningTransportKeepsItsThread<ProbeAcceptor>(true);
    }
    SECTION("aStopFromAFailingInitializationStillStops")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopFromAFailingInitializationStillStops<ProbeAcceptor>(call);
        }
    }
    SECTION("aFailedInitializationLeavesTheAcceptorStopped")
    {
        checkAFailedInitializationLeavesTheAcceptorStopped(Call::start);
        checkAFailedInitializationLeavesTheAcceptorStopped(Call::block);
        checkAFailedInitializationLeavesTheAcceptorStopped(Call::poll);
    }
}

TEST_CASE("AcceptorProcessingTests")
{
    SECTION("pollsMadeAtOnceRunOneAtATime") { checkPollsMadeAtOnceRunOneAtATime(); }
    SECTION("aRefusedStartLeavesAPollLoopAlone")
    {
        checkARefusedStartLeavesAPollLoopAlone(Call::start);
        checkARefusedStartLeavesAPollLoopAlone(Call::block);
    }
}

TEST_CASE("InitiatorStopDuringStartTests")
{
    SECTION("aStopFromAnotherThreadWaitsForTheInitialization")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopFromAnotherThreadWaitsForTheInitialization<ProbeInitiator>(call);
        }
    }
    SECTION("aStopFromTheInitializationCancelsTheStart")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopFromTheInitializationCancelsTheStart<ProbeInitiator>(call);
        }
    }
    SECTION("aStopFromAnotherOwnedThreadDoesNotWait")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopFromAnotherOwnedThreadDoesNotWait<ProbeInitiator>(call);
        }
    }
    SECTION("aStopWaitingForAFailedInitializationGoesOn")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStopWaitingForAFailedInitializationGoesOn<ProbeInitiator>(call);
        }
    }
    SECTION("aFailedStartOnARunningTransportKeepsItsThread")
    {
        checkAFailedStartOnARunningTransportKeepsItsThread<ProbeInitiator>(false);
        checkAFailedStartOnARunningTransportKeepsItsThread<ProbeInitiator>(true);
    }
    SECTION("aStopFromAFailingInitializationStillStops")
    {
        checkAStopFromAFailingInitializationStillStops<ProbeInitiator>(Call::poll);
    }
    SECTION("aStopDuringAFirstPollsInitializationLeavesTheDrainItRecorded")
    {
        checkAStopDuringAFirstPollsInitializationLeavesTheDrainItRecorded();
    }
}

TEST_CASE("AcceptorStopOnItsRunningThreadTests")
{
    SECTION("aLaterStopJoinsTheThreadAStopOnItLeft") { checkALaterStopJoinsTheThreadAStopOnItLeft<ProbeAcceptor>(); }
    SECTION("aStopWaitingForAStopOnTheRunningThreadJoinsIt")
    {
        checkAStopWaitingForAStopOnTheRunningThreadJoinsIt<ProbeAcceptor>();
    }
    SECTION("aThreadAStopOnItLeftLetsItselfGo") { checkAThreadAStopOnItLeftLetsItselfGo<ProbeAcceptor>(); }
}

TEST_CASE("InitiatorStopOnItsRunningThreadTests")
{
    SECTION("aLaterStopJoinsTheThreadAStopOnItLeft") { checkALaterStopJoinsTheThreadAStopOnItLeft<ProbeInitiator>(); }
    SECTION("aStopWaitingForAStopOnTheRunningThreadJoinsIt")
    {
        checkAStopWaitingForAStopOnTheRunningThreadJoinsIt<ProbeInitiator>();
    }
    SECTION("aThreadAStopOnItLeftLetsItselfGo") { checkAThreadAStopOnItLeftLetsItselfGo<ProbeInitiator>(); }
}

TEST_CASE("AcceptorStopOnAConnectionThreadTests")
{
    SECTION("aLaterStopRunsOnStopAgainForAConnectionThreadItsStopLeft")
    {
        checkALaterStopRunsOnStopAgainForAConnectionThreadItsStopLeft<ProbeAcceptor>();
    }
    SECTION("aStopWaitingForAStopOnAConnectionThreadRunsOnStopAgain")
    {
        checkAStopWaitingForAStopOnAConnectionThreadRunsOnStopAgain<ProbeAcceptor>();
    }
}

TEST_CASE("InitiatorStopOnAConnectionThreadTests")
{
    SECTION("aLaterStopRunsOnStopAgainForAConnectionThreadItsStopLeft")
    {
        checkALaterStopRunsOnStopAgainForAConnectionThreadItsStopLeft<ProbeInitiator>();
    }
    SECTION("aStopWaitingForAStopOnAConnectionThreadRunsOnStopAgain")
    {
        checkAStopWaitingForAStopOnAConnectionThreadRunsOnStopAgain<ProbeInitiator>();
    }
}

TEST_CASE("AcceptorStartDuringStopTests")
{
    SECTION("aStartDuringAStopsTeardownIsCancelled")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStartDuringAStopsTeardownIsCancelled<ProbeAcceptor>(call, false);
        }
    }
    SECTION("aStartOnAnOwnedThreadDuringAStopsTeardownIsCancelled")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStartDuringAStopsTeardownIsCancelled<ProbeAcceptor>(call, true);
        }
    }
}

TEST_CASE("InitiatorStartDuringStopTests")
{
    SECTION("aStartDuringAStopsTeardownIsCancelled")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStartDuringAStopsTeardownIsCancelled<ProbeInitiator>(call, false);
        }
    }
    SECTION("aStartOnAnOwnedThreadDuringAStopsTeardownIsCancelled")
    {
        for (Call call : {Call::start, Call::block, Call::poll})
        {
            checkAStartDuringAStopsTeardownIsCancelled<ProbeInitiator>(call, true);
        }
    }
    SECTION("aStartTakingOverFromPollWhileAStopIsUnderWayIsCancelled")
    {
        checkAStartTakingOverFromPollWhileAStopIsUnderWay(false, false);
        checkAStartTakingOverFromPollWhileAStopIsUnderWay(true, false);
    }
    SECTION("aStartTakingOverFromPollWhileAnOwnedStopIsUnderWayIsCancelled")
    {
        checkAStartTakingOverFromPollWhileAStopIsUnderWay(false, true);
        checkAStartTakingOverFromPollWhileAStopIsUnderWay(true, true);
    }
    SECTION("aStartMeetingAStopThatLeavesADrainWaitsAndFinishesIt")
    {
        checkAStartMeetingAStopThatLeavesADrain(false, false);
        checkAStartMeetingAStopThatLeavesADrain(true, false);
    }
    SECTION("aStartMeetingAForcedStopWaitsAndFinishesItsDrain")
    {
        checkAStartMeetingAStopThatLeavesADrain(false, true);
        checkAStartMeetingAStopThatLeavesADrain(true, true);
    }
}
