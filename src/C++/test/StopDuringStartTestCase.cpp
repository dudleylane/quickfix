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
// already be under way, past its check on entry, when the initialization begins.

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
    std::atomic<bool> initializing{false};
    std::atomic<bool> stopOverlappedInitialize{false};
    std::atomic<int> startsEntered{0};
    std::atomic<int> startsReturned{0};
    // How long onStart() goes on once the transport is stopped: a start() that returned without joining its thread
    // then finds it still running. Set before the transport starts.
    std::chrono::milliseconds lingerAfterStop{0};
    // onStart() returns at once instead, as a threaded acceptor's does once it has spawned its listeners: the transport
    // goes on running with nothing marking it as processing. The thread that ran it takes lingerOnEndMs more to end,
    // so a stop() that joins it returns only once threadEnded is set. Set before the transport starts.
    bool startReturnsAtOnce = false;
    int lingerOnEndMs = 0;
    std::atomic<bool> threadEnded{false};

    void initialize()
    {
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
        std::this_thread::sleep_for(lingerAfterStop);
        ++startsReturned;
    }

    void stop()
    {
        if (initializing)
        {
            stopOverlappedInitialize = true;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
        }
        m_stopped.notify_all();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_stopped;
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
    bool onPoll() override { return false; }
    void onStop() override { probe.stop(); }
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
    void onStop() override { probe.stop(); }
    // Connected at once. Only poll() connects here, in the take-over case, which logs the session on itself.
    void doConnect(const SessionID &sessionID, const Dictionary &) override { setConnected(sessionID); }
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

// Runs start() or block() on a thread of its own.
template <class Transport> class Starter
{
public:
    Starter(const std::shared_ptr<Rig<Transport>> &rig, bool viaBlock) : m_state(std::make_shared<State>())
    {
        std::shared_ptr<State> state = m_state;
        m_thread = std::thread(
            [rig, state, viaBlock]()
            {
                try
                {
                    viaBlock ? rig->transport.block() : rig->transport.start();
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
    std::string error()
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->error;
    }

private:
    struct State
    {
        std::atomic<bool> returned{false};
        std::mutex mutex;
        std::string error;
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

// A stop() from another thread while start() or block() initializes waits for the initialization, then stops the
// transport as started: onStop() does not run under onInitialize(), and when stop() returns the thread start()
// spawned -- which ran onStart() -- has been joined.
template <class Transport> void checkAStopFromAnotherThreadWaitsForTheInitialization(bool viaBlock)
{
    INFO((viaBlock ? "block()" : "start()"));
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

    Starter<Transport> starter(rig, viaBlock);
    REQUIRE(waitFor([phase]() { return phase->load() == 1; }));
    *phase = 2;
    transport.stop();
    const int returnedAtStop = transport.probe.startsReturned;

    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.isStopped());
    if (!viaBlock)
    {
        CHECK(returnedAtStop == 1);
    }
    REQUIRE(starter.returned(std::chrono::seconds(5)));
    CHECK(starter.error() == "");
    settle(*rig);
    CHECK(transport.probe.startsEntered == 1);
    CHECK(transport.probe.startsReturned == 1);
}

// A stop() from one of the initialization's own callbacks, on the starting thread, would wait on itself: it returns
// at once and cancels the start, which stops the transport -- start() or block() returns with it stopped, and with
// start()'s thread joined.
template <class Transport> void checkAStopFromTheInitializationCancelsTheStart(bool viaBlock)
{
    INFO((viaBlock ? "block()" : "start()"));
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

    {
        Starter<Transport> starter(rig, viaBlock);
        if (!starter.returned(std::chrono::seconds(10)))
        {
            FAIL("start() or block() never returned: the stop() made from its initialization waited on itself");
        }
        CHECK(starter.error() == "");
    }
    const int returnedAtStart = transport.probe.startsReturned;

    CHECK(*stopSeconds >= 0);
    CHECK(*stopSeconds < 1.0);
    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.isStopped());
    CHECK(returnedAtStart == 1);
    settle(*rig);
    CHECK(transport.probe.startsEntered == 1);
}

// A stop() from another thread the transport owns does not wait for the start either: it returns at once, while the
// initialization is still under way, and the start ends with the transport stopped.
template <class Transport> void checkAStopFromAnotherOwnedThreadDoesNotWait(bool viaBlock)
{
    INFO((viaBlock ? "block()" : "start()"));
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

    {
        Starter<Transport> starter(rig, viaBlock);
        REQUIRE(starter.returned(std::chrono::seconds(10)));
        CHECK(starter.error() == "");
    }
    const int returnedAtStart = transport.probe.startsReturned;
    REQUIRE(waitFor([stopSeconds]() { return stopSeconds->load() >= 0; }, std::chrono::seconds(10)));

    CHECK(*stopSeconds < 1.0);
    CHECK_FALSE(transport.probe.stopOverlappedInitialize);
    CHECK(transport.isStopped());
    CHECK(returnedAtStart == 1);
    settle(*rig);
    CHECK(transport.probe.startsEntered == 1);
}

// A stop() waiting for an initialization that then throws -- a bind failure, say -- goes on, and stops the transport.
template <class Transport> void checkAStopWaitingForAFailedInitializationGoesOn(bool viaBlock)
{
    INFO((viaBlock ? "block()" : "start()"));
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

    Starter<Transport> starter(rig, viaBlock);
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
}

// A start() or block() made on a transport still running -- here one whose onStart() returned at once, as a threaded
// acceptor's does, so nothing marks it as processing -- initializes it again and fails there, as a second bind of a
// threaded acceptor's port does. The thread of the run going is still the one stop() joins: stop() returns only once
// that thread has ended. The first version of #233's change recorded "no thread" as the start failed, and stop()
// returned with that thread still running, never to be joined.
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
    std::string error;
    try
    {
        viaBlock ? transport.block() : transport.start();
    }
    catch (const std::exception &e)
    {
        error = e.what();
    }
    CHECK(error.find("the port is already bound") != std::string::npos);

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

// An initiator's start() or block() can take it over from poll() while a stop() is under way (#221) -- here a stop()
// held past its check on entry by a session logged on through the stand-in: nothing answers the Logout, so stop()
// waits up to 10 s, in one-second steps, until the initialization disconnects the session. That stop() then reaches
// the thread while the initialization goes on. From another thread it waits for the initialization there, as on
// entry, and stops the initiator as started. From a thread the initiator owns it cancels the start instead, and
// returns at once: the start, finding the initiator stopped, joins the thread it spawned itself.
void checkAStopUnderWayWhenAStartTakesOverFromPoll(bool viaBlock, bool fromOwnedThread)
{
    INFO((viaBlock ? "block()" : "start()") << (fromOwnedThread ? ", stop() from an owned thread" : ""));
    static NullResponder responder; // outlives every session given it
    std::shared_ptr<Rig<ProbeInitiator>> rig = std::make_shared<Rig<ProbeInitiator>>();
    ProbeInitiator &transport = rig->transport;
    transport.probe.lingerAfterStop = std::chrono::milliseconds(200);
    REQUIRE(transport.getSessions().size() == 1);
    const SessionID sessionID = *transport.getSessions().begin();
    Session *session = Session::lookupSession(sessionID);
    REQUIRE(session != nullptr);

    transport.poll(); // poll() drives the initiator from here, its session connected
    REQUIRE_FALSE(transport.isStopped());
    REQUIRE(transport.connected(sessionID));
    session->setResponder(&responder);
    session->next(UtcTimeStamp::now());
    session->next(peerLogon(sessionID), UtcTimeStamp::now());
    REQUIRE(session->isLoggedOn());

    std::shared_ptr<std::atomic<bool>> stopReturned = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<int>> returnedAtStop = std::make_shared<std::atomic<int>>(-1);
    std::shared_ptr<std::atomic<bool>> initializingAtStop = std::make_shared<std::atomic<bool>>(false);
    std::thread stopper(
        [rig, fromOwnedThread, stopReturned, returnedAtStop, initializingAtStop]()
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
            *returnedAtStop = rig->transport.probe.startsReturned.load();
            *initializingAtStop = rig->transport.probe.initializing.load();
            *stopReturned = true;
        });
    // Joined once that stop() returns, or left with the transport it keeps.
    struct Join
    {
        std::thread &thread;
        std::shared_ptr<std::atomic<bool>> done;
        ~Join()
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
    } join{stopper, stopReturned};

    // Past the check on entry once it has logged the session out, and waiting for the logout.
    REQUIRE(waitFor([session]() { return !session->isEnabled(); }));
    ProbeInitiator *self = &transport;
    transport.probe.duringInitialize = [self, session, sessionID, fromOwnedThread, stopReturned]()
    {
        // The logout the stop() waits for ends: it goes on, marks the session disconnected and reaches the thread.
        session->disconnect();
        if (fromOwnedThread)
        {
            // Held open until that stop() returns, which it does without waiting for the initialization.
            waitFor([stopReturned]() { return stopReturned->load(); });
        }
        else
        {
            waitFor([self, sessionID]() { return self->disconnected(sessionID); });
            // Time for the stop() to reach the thread while this still initializes.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    };

    {
        Starter<ProbeInitiator> starter(rig, viaBlock);
        REQUIRE(starter.returned(std::chrono::seconds(15)));
        CHECK(starter.error() == "");
    }
    const int returnedAtStart = transport.probe.startsReturned;
    REQUIRE(waitFor([stopReturned]() { return stopReturned->load(); }, std::chrono::seconds(15)));

    CHECK(transport.isStopped());
    if (fromOwnedThread)
    {
        CHECK(*initializingAtStop);
        CHECK(returnedAtStart == 1);
    }
    else
    {
        CHECK_FALSE(transport.probe.stopOverlappedInitialize);
        if (!viaBlock)
        {
            CHECK(*returnedAtStop == 1);
        }
    }
    settle(*rig);
    CHECK(transport.probe.startsEntered == 1);
    CHECK(transport.probe.startsReturned == 1);
}
} // namespace

TEST_CASE("AcceptorStopDuringStartTests")
{
    SECTION("aStopFromAnotherThreadWaitsForTheInitialization")
    {
        checkAStopFromAnotherThreadWaitsForTheInitialization<ProbeAcceptor>(false);
        checkAStopFromAnotherThreadWaitsForTheInitialization<ProbeAcceptor>(true);
    }
    SECTION("aStopFromTheInitializationCancelsTheStart")
    {
        checkAStopFromTheInitializationCancelsTheStart<ProbeAcceptor>(false);
        checkAStopFromTheInitializationCancelsTheStart<ProbeAcceptor>(true);
    }
    SECTION("aStopFromAnotherOwnedThreadDoesNotWait")
    {
        checkAStopFromAnotherOwnedThreadDoesNotWait<ProbeAcceptor>(false);
        checkAStopFromAnotherOwnedThreadDoesNotWait<ProbeAcceptor>(true);
    }
    SECTION("aStopWaitingForAFailedInitializationGoesOn")
    {
        checkAStopWaitingForAFailedInitializationGoesOn<ProbeAcceptor>(false);
        checkAStopWaitingForAFailedInitializationGoesOn<ProbeAcceptor>(true);
    }
    SECTION("aFailedStartOnARunningTransportKeepsItsThread")
    {
        checkAFailedStartOnARunningTransportKeepsItsThread<ProbeAcceptor>(false);
        checkAFailedStartOnARunningTransportKeepsItsThread<ProbeAcceptor>(true);
    }
}

TEST_CASE("InitiatorStopDuringStartTests")
{
    SECTION("aStopFromAnotherThreadWaitsForTheInitialization")
    {
        checkAStopFromAnotherThreadWaitsForTheInitialization<ProbeInitiator>(false);
        checkAStopFromAnotherThreadWaitsForTheInitialization<ProbeInitiator>(true);
    }
    SECTION("aStopFromTheInitializationCancelsTheStart")
    {
        checkAStopFromTheInitializationCancelsTheStart<ProbeInitiator>(false);
        checkAStopFromTheInitializationCancelsTheStart<ProbeInitiator>(true);
    }
    SECTION("aStopFromAnotherOwnedThreadDoesNotWait")
    {
        checkAStopFromAnotherOwnedThreadDoesNotWait<ProbeInitiator>(false);
        checkAStopFromAnotherOwnedThreadDoesNotWait<ProbeInitiator>(true);
    }
    SECTION("aStopWaitingForAFailedInitializationGoesOn")
    {
        checkAStopWaitingForAFailedInitializationGoesOn<ProbeInitiator>(false);
        checkAStopWaitingForAFailedInitializationGoesOn<ProbeInitiator>(true);
    }
    SECTION("aFailedStartOnARunningTransportKeepsItsThread")
    {
        checkAFailedStartOnARunningTransportKeepsItsThread<ProbeInitiator>(false);
        checkAFailedStartOnARunningTransportKeepsItsThread<ProbeInitiator>(true);
    }
    SECTION("aStopUnderWayWhenAStartTakesOverFromPollWaitsForIt")
    {
        checkAStopUnderWayWhenAStartTakesOverFromPoll(false, false);
        checkAStopUnderWayWhenAStartTakesOverFromPoll(true, false);
    }
    SECTION("anOwnedStopUnderWayWhenAStartTakesOverFromPollCancelsIt")
    {
        checkAStopUnderWayWhenAStartTakesOverFromPoll(false, true);
        checkAStopUnderWayWhenAStartTakesOverFromPoll(true, true);
    }
}
