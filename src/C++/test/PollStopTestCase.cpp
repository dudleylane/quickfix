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

// #203: on the reactor (poll()) path, stop() must send the Logout and the
// stopped poll() loop must terminate. On master a poll()-driven SocketAcceptor
// stop() logs nobody out (the queued Logout is never driven, then wiped by the
// re-enable) and onPoll()'s stopped-drain deadline never fires, so poll()
// returns true for ever while a peer stays connected. Each case here reads a
// view of the broken behaviour before the fix: stop() blocks ~10 s, no 35=5
// reaches the peer, and poll() never returns false -- so these fail on master
// (by a bound, never by hanging) and pass once the drain is in.
//
// #222: the cases from PollStopThenStartRestarts on restart such an acceptor with
// start() or block(), or call them where poll() is running it. Each fails on the
// commit before #222, again by a bound.

#include "config.h"

#include "TestHelper.h"
#include <Acceptor.h>
#include <Session.h>
#include <SocketAcceptor.h>
#include <ThreadedSocketAcceptor.h>
#include <Utility.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <fix42/Logon.h>
#include <fix42/Logout.h>
#include <functional>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "catch_amalgamated.hpp"

using namespace FIX;

namespace
{
// Counts the session callbacks and, if armed, runs an action the first time a
// session logs on or off -- used to call stop() or start() from inside a callback
// (reentrancy).
class CountingApplication : public NullApplication
{
public:
    std::atomic<int> logons{0};
    std::atomic<int> logouts{0};
    std::function<void()> onFirstLogon;
    std::function<void()> onFirstLogout;

    void onLogon(const SessionID &) override
    {
        if (logons.fetch_add(1) == 0 && onFirstLogon)
        {
            onFirstLogon();
        }
    }
    void onLogout(const SessionID &) override
    {
        if (logouts.fetch_add(1) == 0 && onFirstLogout)
        {
            onFirstLogout();
        }
    }
    void fromApp(const Message &, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType)
    {
    }
    void onRun() {}
};

uint16_t freePort()
{
    int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(probe, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    socklen_t length = sizeof(address);
    ::getsockname(probe, reinterpret_cast<sockaddr *>(&address), &length);
    ::close(probe);
    return ntohs(address.sin_port);
}

SessionSettings acceptorSettings(uint16_t port)
{
    std::stringstream input;
    input << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
          << "\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n"
          << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ISLD\nTargetCompID=TW\n";
    return SessionSettings(input);
}

std::string logonString()
{
    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("TW"));
    logon.getHeader().set(TargetCompID("ISLD"));
    logon.getHeader().set(MsgSeqNum(1));
    logon.getHeader().set(SendingTime::now());
    logon.set(HeartBtInt(30));
    return logon.toString();
}

std::string logoutString(int seq)
{
    FIX42::Logout logout;
    logout.getHeader().set(SenderCompID("TW"));
    logout.getHeader().set(TargetCompID("ISLD"));
    logout.getHeader().set(MsgSeqNum(seq));
    logout.getHeader().set(SendingTime::now());
    return logout.toString();
}

// Drains whatever the acceptor has sent into `received`, without blocking.
void drain(socket_handle s, std::string &received)
{
    char buffer[4096];
    ssize_t size;
    while ((size = ::recv(s, buffer, sizeof(buffer), MSG_DONTWAIT)) > 0)
    {
        received.append(buffer, size);
    }
}

// Logs a raw client on and polls until the acceptor's Logon reply (35=A) is
// read. Returns true once logged on.
bool logClientOn(SocketAcceptor &object, socket_handle socket, CountingApplication &app)
{
    const std::string logon = logonString();
    CHECK(socket_send(socket, logon.c_str(), (int)logon.size()));
    std::string received;
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(5) && app.logons.load() == 0)
    {
        object.poll();
        drain(socket, received);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return app.logons.load() == 1 && received.find("\00135=A\001") != std::string::npos;
}

bool hasLogout(const std::string &s) { return s.find("\00135=5\001") != std::string::npos; }

// Can a fresh listening socket bind the port? SO_REUSEADDR lets it bind over a
// connection left in TIME_WAIT but NOT over a listener still open, so a false
// return means the acceptor leaked its listener.
bool portIsFree(uint16_t port)
{
    int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
    {
        return false;
    }
    int one = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool bound = ::bind(s, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0;
    ::close(s);
    return bound;
}

// A Logon that resets both sides' sequence numbers, so a peer can log on again to a session that has already run.
std::string resetLogonString()
{
    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("TW"));
    logon.getHeader().set(TargetCompID("ISLD"));
    logon.getHeader().set(MsgSeqNum(1));
    logon.getHeader().set(SendingTime::now());
    logon.set(HeartBtInt(30));
    logon.set(ResetSeqNumFlag(true));
    return logon.toString();
}

bool sessionEnabled()
{
    Session *session = Session::lookupSession(SessionID("FIX.4.2", "ISLD", "TW"));
    return session && session->isEnabled();
}

// Connects to the port, retrying for up to 5 s: a block() on another thread binds its listener only after it has
// marked the acceptor started.
socket_handle connectWithin(uint16_t port)
{
    const auto start = std::chrono::steady_clock::now();
    socket_handle socket = createSocket(port, "127.0.0.1");
    while (socket == INVALID_SOCKET_HANDLE && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        socket = createSocket(port, "127.0.0.1");
    }
    return socket;
}

// Logs a raw peer on to an acceptor a start() thread or block() drives -- nothing here polls -- with a Logon that
// resets the sequence numbers. True once the session has logged on again and the peer has read the reply.
bool logsOnWithoutPolling(socket_handle socket, CountingApplication &app, int logonsBefore)
{
    const std::string logon = resetLogonString();
    if (!socket_send(socket, logon.c_str(), (int)logon.size()))
    {
        return false;
    }
    std::string received;
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(5) &&
           (app.logons.load() == logonsBefore || received.find("\00135=A\001") == std::string::npos))
    {
        drain(socket, received);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return app.logons.load() > logonsBefore && received.find("\00135=A\001") != std::string::npos;
}

// True once the acceptor has closed the peer's connection (EOF), waiting up to 2 s for it.
bool closedByAcceptor(socket_handle socket)
{
    const auto start = std::chrono::steady_clock::now();
    char buffer[4096];
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(2))
    {
        const ssize_t size = ::recv(socket, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (size == 0)
        {
            return true;
        }
        if (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        {
            return true; // reset
        }
        if (size < 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    return false;
}

// A peer that answers the acceptor's Logout from a thread of its own, for an acceptor whose stop is driven by a
// thread the test cannot poll from -- start(), block(), or a stop() waiting for its sessions to log out. It reads for
// up to 10 s and answers the first Logout with one of its own; join() returns what it read.
class LogoutAnswerer
{
public:
    explicit LogoutAnswerer(socket_handle socket, int seq = 2)
        : m_thread(
              [this, socket, seq]()
              {
                  const auto start = std::chrono::steady_clock::now();
                  while (std::chrono::steady_clock::now() - start < std::chrono::seconds(10))
                  {
                      drain(socket, m_received);
                      if (hasLogout(m_received))
                      {
                          const std::string reply = logoutString(seq);
                          socket_send(socket, reply.c_str(), (int)reply.size());
                          return;
                      }
                      std::this_thread::sleep_for(std::chrono::milliseconds(5));
                  }
              })
    {
    }
    ~LogoutAnswerer() { join(); }
    const std::string &join()
    {
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        return m_received;
    }

private:
    std::string m_received;
    std::thread m_thread;
};

// Runs block() on a thread of its own, and returns once it has marked the acceptor started or thrown. Its
// destructor stops the acceptor before joining, so a failed check cannot leave block() running for ever.
class Blocker
{
public:
    explicit Blocker(Acceptor &acceptor)
        : m_acceptor(acceptor), m_thread(
                                    [this]()
                                    {
                                        try
                                        {
                                            m_acceptor.block();
                                        }
                                        catch (std::exception &)
                                        {
                                            threw = true;
                                        }
                                    })
    {
        const auto start = std::chrono::steady_clock::now();
        while (m_acceptor.isStopped() && !threw && std::chrono::steady_clock::now() - start < std::chrono::seconds(10))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    ~Blocker()
    {
        m_acceptor.stop();
        m_thread.join();
    }

    std::atomic<bool> threw{false};

private:
    Acceptor &m_acceptor;
    std::thread m_thread;
};

// Polls a stopped acceptor until poll() returns false, answering its Logout on the peer's socket. True if the stop
// finished within 10 s.
bool pollStopToEnd(SocketAcceptor &object, socket_handle socket)
{
    std::string received;
    bool answered = false;
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(10))
    {
        if (!object.poll())
        {
            return true;
        }
        if (socket != INVALID_SOCKET_HANDLE)
        {
            drain(socket, received);
            if (!answered && hasLogout(received))
            {
                const std::string reply = logoutString(2);
                socket_send(socket, reply.c_str(), (int)reply.size());
                answered = true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

// Whether an exception is start()'s, block()'s or poll()'s refusal of a call made while the acceptor is processing --
// not, say, a bind failure, which a call that went ahead would throw.
bool refusedAsProcessing(const std::exception &e)
{
    return std::string(e.what()).find("already processing") != std::string::npos;
}
} // namespace

namespace
{
// A peer that answers the Logout gets logged out from poll(), and the stopped
// poll() loop ends at once. stop() does not block for the logout wait. A forced
// stop() hands poll() the same drain (#232): it used to log the session on again
// at once, discarding the Logout, and leave the peer connected, its session
// active, until the drain's 5 s cutoff dropped it.
void checkPollStopLogsOut(bool force)
{
    const uint16_t port = freePort();
    SessionSettings settings = acceptorSettings(port);
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketAcceptor object(application, factory, settings);
    object.poll();

    socket_handle socket = createSocket(port, "127.0.0.1");
    REQUIRE(socket != INVALID_SOCKET_HANDLE);
    REQUIRE(logClientOn(object, socket, application));
    Session *session = Session::lookupSession(SessionID("FIX.4.2", "ISLD", "TW"));
    REQUIRE(session);

    const auto stopStart = std::chrono::steady_clock::now();
    object.stop(force);
    const auto stopElapsed = std::chrono::steady_clock::now() - stopStart;
    // Poll mode drops the dead 10 s wait: no reactor thread drives the logout, so
    // stop() hands the drain to poll() and returns at once.
    CHECK(stopElapsed < std::chrono::seconds(2));
    // The logout is left to poll(), the session disabled until it is done.
    CHECK(session->isLoggedOn());
    CHECK_FALSE(session->isEnabled());

    std::string received;
    bool answered = false;
    bool polledFalse = false;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000 && std::chrono::steady_clock::now() - start < std::chrono::seconds(8); ++i)
    {
        const bool more = object.poll();
        drain(socket, received);
        if (!answered && hasLogout(received))
        {
            const std::string reply = logoutString(2);
            socket_send(socket, reply.c_str(), (int)reply.size());
            answered = true;
        }
        if (!more)
        {
            polledFalse = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    CHECK(hasLogout(received)); // the acceptor sent a Logout
    CHECK(answered);            // and the peer answered it
    CHECK(polledFalse);         // the stopped poll() loop ended
    // On the answer: the drain's 5 s cutoff, armed at its first poll and read in whole seconds, cannot fire in 4.
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(4));
    CHECK(application.logouts.load() == 1); // onLogout arrived from poll(), before destruction
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->isEnabled());

    // Finished, the stop is final for poll() (#235): it goes on returning false and binds nothing, so a loop that
    // keeps polling after false never undoes its own stop(). start() or block() runs the acceptor again.
    bool polledTrue = false;
    for (int i = 0; i < 20; ++i)
    {
        polledTrue = object.poll() || polledTrue;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK_FALSE(polledTrue);
    CHECK(object.isStopped());
    CHECK(portIsFree(port));

    destroySocket(socket);
}
} // namespace

TEST_CASE("PollStopGracefulLogout") { checkPollStopLogsOut(false); }

TEST_CASE("PollStopForcedLogsOut") { checkPollStopLogsOut(true); }

// A silent peer still gets its Logout, and after the ~5 s drain poll() ends with
// onLogout delivered -- not left for the destructor (which is #204's crash).
TEST_CASE("PollStopSilentPeerDrains")
{
    const uint16_t port = freePort();
    SessionSettings settings = acceptorSettings(port);
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketAcceptor object(application, factory, settings);
    object.poll();

    socket_handle socket = createSocket(port, "127.0.0.1");
    REQUIRE(socket != INVALID_SOCKET_HANDLE);
    REQUIRE(logClientOn(object, socket, application));

    object.stop();

    std::string received;
    bool polledFalse = false;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 2000 && std::chrono::steady_clock::now() - start < std::chrono::seconds(10); ++i)
    {
        if (!object.poll())
        {
            polledFalse = true;
            break;
        }
        drain(socket, received); // read but never answer
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    CHECK(hasLogout(received));
    CHECK(polledFalse);
    CHECK(application.logouts.load() == 1);

    destroySocket(socket);
}

// stop() called from inside a callback, which runs inside block() inside poll():
// the drain lives in the next poll(), so it never re-enters the reactor. A pump
// in stop() would re-enter block() here.
TEST_CASE("PollStopFromCallbackDuringPoll")
{
    const uint16_t port = freePort();
    SessionSettings settings = acceptorSettings(port);
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketAcceptor object(application, factory, settings);
    application.onFirstLogon = [&]() { object.stop(); };
    object.poll();

    socket_handle socket = createSocket(port, "127.0.0.1");
    REQUIRE(socket != INVALID_SOCKET_HANDLE);

    const std::string logon = logonString();
    CHECK(socket_send(socket, logon.c_str(), (int)logon.size()));

    std::string received;
    bool polledFalse = false;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 2000 && std::chrono::steady_clock::now() - start < std::chrono::seconds(10); ++i)
    {
        if (!object.poll())
        {
            polledFalse = true;
            break;
        }
        drain(socket, received);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    CHECK(application.logons.load() == 1); // the logon callback ran and called stop()
    CHECK(polledFalse);                    // teardown completed without re-entry
    CHECK(application.logouts.load() == 1);

    destroySocket(socket);
}

// stop() from a second thread while the main thread polls: the shared drain
// bookkeeping must be race-free (TSan, default allocator). Asserts clean
// teardown either way.
TEST_CASE("PollStopConcurrentStop")
{
    const uint16_t port = freePort();
    SessionSettings settings = acceptorSettings(port);
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketAcceptor object(application, factory, settings);
    object.poll();

    socket_handle socket = createSocket(port, "127.0.0.1");
    REQUIRE(socket != INVALID_SOCKET_HANDLE);
    REQUIRE(logClientOn(object, socket, application));

    std::atomic<bool> stop{false};
    std::thread stopper(
        [&]()
        {
            while (!stop.load())
            {
                std::this_thread::yield();
            }
            object.stop(); // lands while the main thread is inside poll()
        });

    std::string received;
    bool answered = false;
    bool polledFalse = false;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; std::chrono::steady_clock::now() - start < std::chrono::seconds(12); ++i)
    {
        const bool more = object.poll(); // no sleep between polls, so stop() overlaps a poll()
        if (i == 2)
        {
            stop.store(true);
        }
        drain(socket, received);
        if (!answered && hasLogout(received))
        {
            const std::string reply = logoutString(2);
            socket_send(socket, reply.c_str(), (int)reply.size());
            answered = true;
        }
        if (!more && stop.load())
        {
            polledFalse = true;
            break;
        }
    }
    stopper.join();

    CHECK(polledFalse);
    CHECK(application.logouts.load() == 1);

    destroySocket(socket);
}

// A threaded acceptor shares Acceptor::stop() but its onPoll() does not drain, so
// the poll-path deferral must not catch it: stop() must still run onStop() (which
// joins its threads and closes its listeners). Polled, then stopped, its port
// must free -- a wrong deferral would leave the listener open.
TEST_CASE("PollStopThreadedAcceptorStillTearsDown")
{
    const uint16_t port = freePort();
    CountingApplication application;
    MemoryStoreFactory factory;
    ThreadedSocketAcceptor object(application, factory, acceptorSettings(port));
    object.poll(); // binds the listener (onInitialize); onPoll() returns false, clears m_firstPoll
    object.poll();
    object.stop();

    CHECK(portIsFree(port)); // onStop() closed the listener; a deferral would leave it open
}

// The ordinary shutdown idiom: stop() then destroy, without polling to false. The
// drain never runs, so the listener must be closed by the server's destructor (as
// it no longer is by onStop() inside stop()). The port must free.
TEST_CASE("PollStopThenDestroyFreesPort")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle client = createSocket(port, "127.0.0.1");
        REQUIRE(client != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, client, application));
        object.stop(); // poll mode: defers the drain, closes nothing
        destroySocket(client);
    } // object destroyed without polling to false

    CHECK(portIsFree(port));
}

// #222: a poll()-driven acceptor that stop() has stopped leaves its teardown to the next poll()s (#203). One then
// start()ed without polling the stop to its end found the old listener still bound: start() threw "Address already
// in use" -- after overwriting the old server, which leaked and stayed bound past the acceptor's destruction -- and
// the sessions stop() had disabled stayed disabled. start() now finishes the stop first, as polling to false would:
// the first peer gets its Logout, then the restart binds and logs a peer on.
TEST_CASE("PollStopThenStartRestarts")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle first = createSocket(port, "127.0.0.1");
        REQUIRE(first != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, first, application));
        object.stop(); // the drain is left to poll(), which the application does not call again

        LogoutAnswerer firstPeer(first);
        REQUIRE_NOTHROW(object.start());
        CHECK(hasLogout(firstPeer.join()));     // start() finished the stop: the Logout went out
        CHECK(application.logouts.load() == 1); // and onLogout arrived before the restart
        CHECK(sessionEnabled());

        socket_handle second = connectWithin(port);
        REQUIRE(second != INVALID_SOCKET_HANDLE);
        CHECK(logsOnWithoutPolling(second, application, 1));
        {
            LogoutAnswerer secondPeer(second);
            object.stop();
        }
        CHECK(sessionEnabled());
        destroySocket(second);
        destroySocket(first);
    }
    CHECK(portIsFree(port));
}

// The same through block(), which finishes the stop on its own thread before it marks the acceptor started.
TEST_CASE("PollStopThenBlockRestarts")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle first = createSocket(port, "127.0.0.1");
        REQUIRE(first != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, first, application));
        object.stop();

        LogoutAnswerer firstPeer(first);
        {
            Blocker blocker(object);
            REQUIRE_FALSE(blocker.threw.load());
            CHECK(hasLogout(firstPeer.join()));
            CHECK(application.logouts.load() == 1);

            socket_handle second = connectWithin(port);
            REQUIRE(second != INVALID_SOCKET_HANDLE);
            CHECK(logsOnWithoutPolling(second, application, 1));
            {
                LogoutAnswerer secondPeer(second);
                object.stop();
            }
            destroySocket(second);
        } // joins block()
        CHECK(sessionEnabled());
        destroySocket(first);
    }
    CHECK(portIsFree(port));
}

// A stop() that poll() did finish, then block(): the acceptor was still taken as poll()-driven -- block() runs on the
// caller's thread, so no start() thread tells them apart -- and the next stop() handed its teardown to a poll() that
// never came. It returned at once, block() tore down on its own, and the sessions stayed disabled (#222).
TEST_CASE("PollStopDrainedThenBlockStopsThroughBlock")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        object.stop();
        REQUIRE(pollStopToEnd(object, INVALID_SOCKET_HANDLE));
        REQUIRE(sessionEnabled());

        {
            Blocker blocker(object);
            REQUIRE_FALSE(blocker.threw.load());
            socket_handle client = connectWithin(port);
            REQUIRE(client != INVALID_SOCKET_HANDLE);
            CHECK(logsOnWithoutPolling(client, application, 0));
            {
                LogoutAnswerer peer(client);
                object.stop();
                CHECK(hasLogout(peer.join())); // stop() logged the peer out, rather than leaving it to block()
            }
            destroySocket(client);
        }
        CHECK(sessionEnabled()); // stop() logged them on again, as on any start()/block() path
    }
    CHECK(portIsFree(port));
}

// A start() from a callback poll() delivers -- here the onLogout the stop's drain delivers -- runs inside that poll(),
// and is refused as one from a start() thread's or block()'s callback is. Before #222 poll() released its claim
// before the reactor pass, so the start() went ahead: it overwrote the server under that pass and failed to bind, and
// the drain never finished -- the sessions stayed disabled and the old listener stayed bound past destruction. Had it
// finished the stop instead, it would have re-entered the drain from inside it.
TEST_CASE("PollStopStartFromADrainCallbackIsRefused")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle client = createSocket(port, "127.0.0.1");
        REQUIRE(client != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, client, application));

        bool refused = false;
        application.onFirstLogout = [&]()
        {
            try
            {
                object.start();
            }
            catch (RuntimeError &e)
            {
                refused = refusedAsProcessing(e);
            }
        };
        object.stop();
        CHECK(pollStopToEnd(object, client));
        CHECK(application.logouts.load() == 1);
        CHECK(refused);
        CHECK(object.isStopped());
        CHECK(sessionEnabled());
        destroySocket(client);
    }
    CHECK(portIsFree(port));
}

// The same from another thread: a block() started while poll() runs is refused, so it cannot finish the stop beside
// the drain poll() is running. The Ruby binding's start() is a block() on a thread of its own, so a Ruby callback
// that restarts its transport makes exactly this call.
TEST_CASE("PollStopBlockOnAnotherThreadDuringTheDrainIsRefused")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle client = createSocket(port, "127.0.0.1");
        REQUIRE(client != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, client, application));

        std::atomic<bool> refused{false};
        std::atomic<bool> returned{false};
        bool returnedInTime = false;
        application.onFirstLogout = [&]()
        {
            std::thread other(
                [&]()
                {
                    try
                    {
                        object.block();
                    }
                    catch (RuntimeError &e)
                    {
                        refused = refusedAsProcessing(e);
                    }
                    returned = true;
                });
            // A refusal returns at once, so the bound only matters when one is missing; it is generous for a busy
            // runner.
            const auto start = std::chrono::steady_clock::now();
            while (!returned && std::chrono::steady_clock::now() - start < std::chrono::seconds(10))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            returnedInTime = returned.load();
            if (!returnedInTime)
            {
                object.stop(true); // a block() that was not refused is running the acceptor: end it to join it
            }
            other.join();
        };
        object.stop();
        CHECK(pollStopToEnd(object, client));
        CHECK(returnedInTime);
        CHECK(refused);
        CHECK(object.isStopped());
        CHECK(sessionEnabled());
        destroySocket(client);
    }
    CHECK(portIsFree(port));
}

// The restart idiom, stop() then start(), inside one callback poll() delivers: the stop is handed to the drain, which
// the start() would run from inside the reactor pass delivering the callback. It is refused, and the polls after it
// finish the stop.
TEST_CASE("PollStopThenStartInsideOneCallbackIsRefused")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        bool refused = false;
        application.onFirstLogon = [&]()
        {
            object.stop();
            try
            {
                object.start();
            }
            catch (RuntimeError &e)
            {
                refused = refusedAsProcessing(e);
            }
        };
        object.poll();
        socket_handle client = createSocket(port, "127.0.0.1");
        REQUIRE(client != INVALID_SOCKET_HANDLE);
        const std::string logon = logonString();
        CHECK(socket_send(client, logon.c_str(), (int)logon.size()));

        CHECK(pollStopToEnd(object, client));
        CHECK(application.logons.load() == 1);
        CHECK(refused);
        CHECK(application.logouts.load() == 1);
        CHECK(sessionEnabled());
        destroySocket(client);
    }
    CHECK(portIsFree(port));
}

// start() on an acceptor poll() has started and nothing has stopped is refused before it touches anything. It used to
// initialize the acceptor again: the bind failed on the port its own listener held, the old server leaked and stayed
// bound past destruction, and poll() returned false from then on.
TEST_CASE("PollStartedThenStartIsRefused")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        CHECK_THROWS_AS(object.start(), RuntimeError);
        CHECK_THROWS_AS(object.block(), RuntimeError);

        socket_handle client = createSocket(port, "127.0.0.1");
        REQUIRE(client != INVALID_SOCKET_HANDLE);
        CHECK(logClientOn(object, client, application)); // poll() still runs the acceptor
        object.stop();
        CHECK(pollStopToEnd(object, client));
        destroySocket(client);
    }
    CHECK(portIsFree(port));
}

// A forced stop() on the poll() path leaves the drain any stop() there leaves (#232): the session disabled, its Logout
// to send, the peer still connected. start() finishes it, as polling to false would -- up to 5 s while the peer, which
// never answers here, stays logged on -- rather than overwrite the server with the peer's connection still on it.
TEST_CASE("PollStopForcedThenStartRestarts")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle first = createSocket(port, "127.0.0.1");
        REQUIRE(first != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, first, application));
        object.stop(true);

        const auto start = std::chrono::steady_clock::now();
        REQUIRE_NOTHROW(object.start());
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(7));
        CHECK(closedByAcceptor(first)); // the restart dropped the old connection

        socket_handle second = connectWithin(port);
        REQUIRE(second != INVALID_SOCKET_HANDLE);
        CHECK(logsOnWithoutPolling(second, application, 1));
        {
            LogoutAnswerer secondPeer(second);
            object.stop();
        }
        CHECK(sessionEnabled());
        destroySocket(second);
        destroySocket(first);
    }
    CHECK(portIsFree(port));
}

// poll() initializes the acceptor on its first call -- and, since #222, on its first after a start() or block() run
// has stopped, so an acceptor can go back to being poll()-driven. poll() used to return false for ever there.
TEST_CASE("PollAgainAfterStartAndStop")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        object.stop();
        REQUIRE(pollStopToEnd(object, INVALID_SOCKET_HANDLE));
        object.start();
        object.stop();

        CHECK(object.poll()); // initializes again and listens
        CHECK_FALSE(object.isStopped());
        socket_handle client = createSocket(port, "127.0.0.1");
        REQUIRE(client != INVALID_SOCKET_HANDLE);
        CHECK(logClientOn(object, client, application));
        object.stop();
        CHECK(pollStopToEnd(object, client));
        destroySocket(client);
    }
    CHECK(portIsFree(port));
}

namespace
{
// Reads the peer's socket until the acceptor's Logout arrives -- a drain start() or block() runs has sent it, and waits
// for the answer the test never gives -- up to 10 s.
bool logoutArrives(socket_handle socket)
{
    std::string received;
    const auto start = std::chrono::steady_clock::now();
    while (!hasLogout(received) && std::chrono::steady_clock::now() - start < std::chrono::seconds(10))
    {
        drain(socket, received);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return hasLogout(received);
}
} // namespace

// A stop() made while start() finishes a poll()-path stop found the transport still stopped and did nothing, and
// start() then started it (#222): a binding's close(), which stops the transport and then waits for the start() in
// progress, freed the running transport that call went on to start. A stop() from another thread in that time now
// cancels the start: start() returns once the drain is done, the transport stopped, and a later start() starts it.
TEST_CASE("PollStopStopDuringTheRestartCancelsStart")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle first = createSocket(port, "127.0.0.1");
        REQUIRE(first != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, first, application));
        object.stop();

        std::atomic<bool> threw{false};
        std::thread starter(
            [&]()
            {
                try
                {
                    object.start();
                }
                catch (std::exception &)
                {
                    threw = true;
                }
            });
        // start() is draining, waiting out the logout timeout for an answer. CHECK, not REQUIRE: the thread must be
        // joined whatever happens, or a failure here would end the whole run.
        CHECK(logoutArrives(first));
        object.stop();
        starter.join();
        CHECK_FALSE(threw.load());
        CHECK(object.isStopped()); // cancelled: it did not start
        CHECK(portIsFree(port));   // and nothing listens
        CHECK(sessionEnabled());   // the drain did finish
        CHECK(application.logouts.load() == 1);
        if (!object.isStopped())
        {
            object.stop(); // it started after all: stop it, so the start() below is a restart either way
        }

        REQUIRE_NOTHROW(object.start());
        socket_handle second = connectWithin(port);
        REQUIRE(second != INVALID_SOCKET_HANDLE);
        CHECK(logsOnWithoutPolling(second, application, 1));
        {
            LogoutAnswerer secondPeer(second);
            object.stop();
        }
        destroySocket(second);
        destroySocket(first);
    }
    CHECK(portIsFree(port));
}

// The same through block(), which returns once the drain is done rather than run the acceptor.
TEST_CASE("PollStopStopDuringTheRestartCancelsBlock")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle client = createSocket(port, "127.0.0.1");
        REQUIRE(client != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, client, application));
        object.stop();

        std::atomic<bool> threw{false};
        std::atomic<bool> returned{false};
        std::thread blocker(
            [&]()
            {
                try
                {
                    object.block();
                }
                catch (std::exception &)
                {
                    threw = true;
                }
                returned = true;
            });
        CHECK(logoutArrives(client)); // not REQUIRE: the thread is joined below whatever happens
        object.stop();
        const auto start = std::chrono::steady_clock::now();
        while (!returned && std::chrono::steady_clock::now() - start < std::chrono::seconds(10))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const bool returnedInTime = returned.load();
        if (!returnedInTime)
        {
            object.stop(); // block() is running the acceptor: end it to join it
        }
        blocker.join();
        CHECK(returnedInTime);
        CHECK_FALSE(threw.load());
        CHECK(object.isStopped());
        CHECK(sessionEnabled());
        destroySocket(client);
    }
    CHECK(portIsFree(port));
}

// A stop() from a callback the restart's drain delivers -- on start()'s own thread -- belongs to the stop being
// finished, not to the start: it does nothing, as it does while polling to false, and the restart goes ahead. An
// application that stops its acceptor when a session logs out would otherwise cancel every restart itself.
TEST_CASE("PollStopStopFromARestartDrainCallbackDoesNotCancel")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle first = createSocket(port, "127.0.0.1");
        REQUIRE(first != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, first, application));
        object.stop();

        std::atomic<bool> stoppedFromDrain{false};
        application.onFirstLogout = [&]()
        {
            object.stop();
            stoppedFromDrain = true;
        };
        {
            LogoutAnswerer firstPeer(first);
            REQUIRE_NOTHROW(object.start());
        }
        CHECK(stoppedFromDrain.load());
        CHECK_FALSE(object.isStopped()); // started regardless

        socket_handle second = connectWithin(port);
        REQUIRE(second != INVALID_SOCKET_HANDLE);
        CHECK(logsOnWithoutPolling(second, application, 1));
        {
            LogoutAnswerer secondPeer(second);
            object.stop();
        }
        destroySocket(second);
        destroySocket(first);
    }
    CHECK(portIsFree(port));
}

// Only a start() or block() in progress records a stop(): one on an acceptor already stopped and idle, and one from a
// callback a draining poll() delivers, leave nothing behind to cancel the start() after them.
TEST_CASE("PollStopEarlierStopsDoNotCancelALaterStart")
{
    const uint16_t port = freePort();
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketAcceptor object(application, factory, acceptorSettings(port));
        object.poll();
        socket_handle first = createSocket(port, "127.0.0.1");
        REQUIRE(first != INVALID_SOCKET_HANDLE);
        REQUIRE(logClientOn(object, first, application));
        object.stop();
        object.stop(); // stopped already, and nothing is starting it
        application.onFirstLogout = [&]() { object.stop(); };
        REQUIRE(pollStopToEnd(object, first)); // its drain delivers onLogout, which stops it again

        REQUIRE_NOTHROW(object.start());
        CHECK_FALSE(object.isStopped());
        socket_handle second = connectWithin(port);
        REQUIRE(second != INVALID_SOCKET_HANDLE);
        CHECK(logsOnWithoutPolling(second, application, 1));
        {
            LogoutAnswerer secondPeer(second);
            object.stop();
        }
        destroySocket(second);
        destroySocket(first);
    }
    CHECK(portIsFree(port));
}

#if (HAVE_SSL > 0)
#include <SSLSocketAcceptor.h>
#include <fcntl.h>
#include <openssl/ssl.h>

namespace
{
std::string sslCertPath(const std::string &leaf) { return TestSettings::specPath + "/../bin/cfg/certs/" + leaf; }

SessionSettings sslAcceptorSettings(uint16_t port)
{
    std::stringstream input;
    input << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
          << "\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n"
          << "ServerCertificateFile=" << sslCertPath("127_0_0_1_server.crt") << "\n"
          << "ServerCertificateKeyFile=" << sslCertPath("127_0_0_1_server.key") << "\n"
          << "SSLProtocol=all\n"
          << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=SSLACCEPTOR\nTargetCompID=TW\n";
    return SessionSettings(input);
}

// A TLS peer of a poll()-driven SSL acceptor: connects, completes the handshake and logs on, polling the acceptor
// throughout. After that it can be handed to one other thread, which reads and answers alone.
class TlsPeer
{
public:
    ~TlsPeer()
    {
        if (m_ssl)
        {
            SSL_free(m_ssl);
        }
        if (m_ctx)
        {
            SSL_CTX_free(m_ctx);
        }
        if (m_socket != INVALID_SOCKET_HANDLE)
        {
            destroySocket(m_socket);
        }
    }

    bool logOn(SSLSocketAcceptor &acceptor, uint16_t port, CountingApplication &application)
    {
        m_socket = createSocket(port, "127.0.0.1");
        if (m_socket == INVALID_SOCKET_HANDLE)
        {
            return false;
        }
        m_ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(m_ctx, SSL_VERIFY_NONE, nullptr);
        m_ssl = SSL_new(m_ctx);
        if (::fcntl(m_socket, F_SETFL, ::fcntl(m_socket, F_GETFL) | O_NONBLOCK) != 0)
        {
            return false;
        }
        SSL_set_fd(m_ssl, (int)m_socket);

        const auto start = std::chrono::steady_clock::now();
        bool connected = false;
        while (!connected && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
        {
            connected = SSL_connect(m_ssl) == 1;
            acceptor.poll();
        }
        if (!connected)
        {
            return false;
        }
        FIX42::Logon logon;
        logon.getHeader().set(SenderCompID("TW"));
        logon.getHeader().set(TargetCompID("SSLACCEPTOR"));
        logon.getHeader().set(MsgSeqNum(1));
        logon.getHeader().set(SendingTime::now());
        logon.set(HeartBtInt(30));
        if (!write(logon.toString(), [&]() { acceptor.poll(); }))
        {
            return false;
        }
        while (application.logons.load() == 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
        {
            acceptor.poll();
            read();
        }
        return application.logons.load() == 1;
    }

    // Reads what has arrived; false once the acceptor has closed the connection.
    bool read()
    {
        char buffer[512];
        for (;;)
        {
            const int count = SSL_read(m_ssl, buffer, sizeof(buffer));
            if (count > 0)
            {
                received.append(buffer, count);
                continue;
            }
            const int error = SSL_get_error(m_ssl, count);
            return error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE;
        }
    }

    bool write(const std::string &data, const std::function<void()> &between = []() {})
    {
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
        {
            if (SSL_write(m_ssl, data.data(), (int)data.size()) == (int)data.size())
            {
                return true;
            }
            between();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    std::string received;

private:
    socket_handle m_socket = INVALID_SOCKET_HANDLE;
    SSL_CTX *m_ctx = nullptr;
    SSL *m_ssl = nullptr;
};

std::string sslLogoutString(int seq)
{
    FIX42::Logout logout;
    logout.getHeader().set(SenderCompID("TW"));
    logout.getHeader().set(TargetCompID("SSLACCEPTOR"));
    logout.getHeader().set(MsgSeqNum(seq));
    logout.getHeader().set(SendingTime::now());
    return logout.toString();
}

bool sslSessionEnabled()
{
    Session *session = Session::lookupSession(SessionID("FIX.4.2", "SSLACCEPTOR", "TW"));
    return session && session->isEnabled();
}
} // namespace

namespace
{
// The SSL acceptor shares the drain, but its onStop() is empty, so before #203 a
// poll()-path stop() left its listener open and the session logged on. The drain
// sends the Logout, ends poll(), and closes the server itself (onStart()'s tail
// is the only other place that did). A silent TLS peer here drives the deadline.
// A forced stop() takes the same drain (#232); it used to log the session on
// again at once, so that no Logout went out and the session stayed active, its
// listener bound, until the cutoff.
void checkSSLSilentPeerDrains(bool force)
{
    const uint16_t port = freePort();
    REQUIRE(port > 32767);
    CountingApplication application;
    MemoryStoreFactory factory;
    SSLSocketAcceptor object(application, factory, sslAcceptorSettings(port));
    REQUIRE(object.poll());

    socket_handle client = createSocket(port, "127.0.0.1");
    REQUIRE(client != INVALID_SOCKET_HANDLE);
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    SSL *ssl = SSL_new(ctx);
    REQUIRE(::fcntl(client, F_SETFL, ::fcntl(client, F_GETFL) | O_NONBLOCK) == 0);
    SSL_set_fd(ssl, (int)client);

    const auto start = std::chrono::steady_clock::now();
    bool connected = false;
    while (!connected && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
    {
        connected = SSL_connect(ssl) == 1;
        object.poll();
    }
    REQUIRE(connected);

    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("TW"));
    logon.getHeader().set(TargetCompID("SSLACCEPTOR"));
    logon.getHeader().set(MsgSeqNum(1));
    logon.getHeader().set(SendingTime::now());
    logon.set(HeartBtInt(30));
    const std::string request = logon.toString();
    bool sent = false;
    while (!sent && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
    {
        sent = SSL_write(ssl, request.data(), (int)request.size()) == (int)request.size();
        object.poll();
    }
    REQUIRE(sent);

    std::string reply;
    char buffer[512];
    while (application.logons.load() == 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
    {
        object.poll();
        const int count = SSL_read(ssl, buffer, sizeof(buffer));
        if (count > 0)
        {
            reply.append(buffer, count);
        }
    }
    REQUIRE(application.logons.load() == 1);
    Session *session = Session::lookupSession(SessionID("FIX.4.2", "SSLACCEPTOR", "TW"));
    REQUIRE(session);

    object.stop(force);
    // The logout is left to poll(), the session disabled until it is done.
    CHECK(session->isLoggedOn());
    CHECK_FALSE(session->isEnabled());

    bool polledFalse = false;
    const auto drainStart = std::chrono::steady_clock::now();
    for (int i = 0; i < 2000 && std::chrono::steady_clock::now() - drainStart < std::chrono::seconds(10); ++i)
    {
        const bool more = object.poll();
        const int count = SSL_read(ssl, buffer, sizeof(buffer)); // read but never answer
        if (count > 0)
        {
            reply.append(buffer, count);
        }
        if (!more)
        {
            polledFalse = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    CHECK(hasLogout(reply));                // the acceptor sent a Logout over TLS
    CHECK(polledFalse);                     // the stopped poll() loop ended
    CHECK(application.logouts.load() == 1); // onLogout arrived from poll()
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->isEnabled());

    // And stays ended (#235), as SocketAcceptor's does.
    bool polledTrue = false;
    for (int i = 0; i < 20; ++i)
    {
        polledTrue = object.poll() || polledTrue;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK_FALSE(polledTrue);
    CHECK(object.isStopped());
    CHECK(portIsFree(port));

    SSL_free(ssl);
    SSL_CTX_free(ctx);
    destroySocket(client);
}
} // namespace

TEST_CASE("PollStopSSLSilentPeerDrains") { checkSSLSilentPeerDrains(false); }

TEST_CASE("PollStopSSLForcedSilentPeerDrains") { checkSSLSilentPeerDrains(true); }

// stop() then destroy without polling to false, on the SSL acceptor: its
// destructor must free the listener too (its onStop() is empty, so before #203
// nothing did on the poll path).
TEST_CASE("PollStopSSLThenDestroyFreesPort")
{
    const uint16_t port = freePort();
    REQUIRE(port > 32767);
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SSLSocketAcceptor object(application, factory, sslAcceptorSettings(port));
        REQUIRE(object.poll());

        socket_handle client = createSocket(port, "127.0.0.1");
        REQUIRE(client != INVALID_SOCKET_HANDLE);
        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
        SSL *ssl = SSL_new(ctx);
        REQUIRE(::fcntl(client, F_SETFL, ::fcntl(client, F_GETFL) | O_NONBLOCK) == 0);
        SSL_set_fd(ssl, (int)client);

        const auto start = std::chrono::steady_clock::now();
        bool connected = false;
        while (!connected && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
        {
            connected = SSL_connect(ssl) == 1;
            object.poll();
        }
        REQUIRE(connected);

        FIX42::Logon logon;
        logon.getHeader().set(SenderCompID("TW"));
        logon.getHeader().set(TargetCompID("SSLACCEPTOR"));
        logon.getHeader().set(MsgSeqNum(1));
        logon.getHeader().set(SendingTime::now());
        logon.set(HeartBtInt(30));
        const std::string request = logon.toString();
        bool sent = false;
        while (!sent && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
        {
            sent = SSL_write(ssl, request.data(), (int)request.size()) == (int)request.size();
            object.poll();
        }
        REQUIRE(sent);

        char buffer[512];
        while (application.logons.load() == 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
        {
            object.poll();
            SSL_read(ssl, buffer, sizeof(buffer));
        }
        REQUIRE(application.logons.load() == 1);

        object.stop(); // poll mode: defers, closes nothing
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        destroySocket(client);
    } // destroyed without polling to false

    CHECK(portIsFree(port));
}

// #222 on the SSL acceptor: a poll()-path stop() then start(), with no poll() between. start() finishes the stop --
// the Logout goes out over TLS and the peer's answer ends it -- and the restart binds.
TEST_CASE("PollStopSSLThenStartRestarts")
{
    uint16_t port = freePort();
    REQUIRE(port > 32767);
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SSLSocketAcceptor object(application, factory, sslAcceptorSettings(port));
        REQUIRE(object.poll());
        TlsPeer peer;
        REQUIRE(peer.logOn(object, port, application));
        object.stop();

        // The peer is this thread's no longer: one answering thread reads and writes it until start() returns.
        std::atomic<bool> answered{false};
        std::thread answerer(
            [&]()
            {
                const auto start = std::chrono::steady_clock::now();
                while (std::chrono::steady_clock::now() - start < std::chrono::seconds(10) && peer.read())
                {
                    if (hasLogout(peer.received))
                    {
                        answered = peer.write(sslLogoutString(2));
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            });
        CHECK_NOTHROW(object.start());
        answerer.join();
        CHECK(hasLogout(peer.received));
        CHECK(answered.load()); // the Logout reached the peer over TLS while start() drained, and was answered
        CHECK(application.logouts.load() == 1);
        CHECK(sslSessionEnabled());
        socket_handle second = connectWithin(port); // the restart is listening
        CHECK(second != INVALID_SOCKET_HANDLE);
        if (second != INVALID_SOCKET_HANDLE)
        {
            destroySocket(second);
        }
        object.stop();
    }
    CHECK(portIsFree(port));
}

// A forced stop() on the SSL acceptor closes nothing on the poll() path -- its onStop() is empty -- so a start() after
// it failed to bind the port its own listener still held, and that listener leaked past destruction. start() now
// finishes the stop, a drain as after any stop() there (#232): up to 5 s while the TLS peer, which never answers the
// Logout, stays connected, then it drops the peer, closes the old server and binds.
TEST_CASE("PollStopSSLForcedThenStartRestarts")
{
    uint16_t port = freePort();
    REQUIRE(port > 32767);
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SSLSocketAcceptor object(application, factory, sslAcceptorSettings(port));
        REQUIRE(object.poll());
        TlsPeer peer;
        REQUIRE(peer.logOn(object, port, application));
        object.stop(true);

        const auto start = std::chrono::steady_clock::now();
        REQUIRE_NOTHROW(object.start());
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(7));
        bool open = true;
        const auto closeStart = std::chrono::steady_clock::now();
        while (open && std::chrono::steady_clock::now() - closeStart < std::chrono::seconds(2))
        {
            open = peer.read();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK_FALSE(open); // the restart dropped the old connection
        CHECK(sslSessionEnabled());
        socket_handle second = connectWithin(port);
        CHECK(second != INVALID_SOCKET_HANDLE);
        if (second != INVALID_SOCKET_HANDLE)
        {
            destroySocket(second);
        }
        object.stop();
    }
    CHECK(portIsFree(port));
}
#endif
