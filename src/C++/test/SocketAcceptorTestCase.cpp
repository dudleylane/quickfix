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

#include "TestHelper.h"
#include <SocketAcceptor.h>
#include <ThreadedSocketAcceptor.h>
#include <Utility.h>
#include <algorithm>
#include <chrono>
#include <dirent.h>
#include <fix42/Logon.h>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "catch_amalgamated.hpp"

using namespace FIX;

TEST_CASE("SocketAcceptorTests")
{
    TestApplication application;
    MemoryStoreFactory factory;
    socket_handle socket;

    SessionSettings settings;
    std::string input = "[DEFAULT]\n"
                        "ConnectionType=acceptor\n"
                        "SocketAcceptPort=0\n"
                        "SocketReuseAddress=Y\n"
                        "SendBufferSize=1024\n"
                        "ReceiveBufferSize=1024\n"
                        "NonStopSession=Y\n"
                        "UseDataDictionary=N\n"
                        "CheckLatency=N\n"
                        "[SESSION]\n"
                        "BeginString=FIX.4.2\n"
                        "SenderCompID=ISLD\n"
                        "TargetCompID=TW\n"
                        "[SESSION]\n"
                        "BeginString=FIX.4.1\n"
                        "SenderCompID=ISLD\n"
                        "TargetCompID=WT\n";
    std::stringstream stream(input);
    stream >> settings;

    SocketAcceptor object(application, factory, settings);
    object.poll();
    socket = createSocket(object.sessionToPort().find(SessionID("FIX.4.2", "ISLD", "TW"))->second, "127.0.0.1");
    object.poll();

    SECTION("receivePartialMessage")
    {
        std::string firstPart = "8=FIX.4.29=28235=834=2369=31450"
                                "52=20041209-15:35:32.68749=TW50=G56=ISLD"
                                "60=20041209-15:35:3259=055=GE54=148=BLA000060467"
                                "107=BLF5167=FUT44=9740.0041=040=239=038=10"
                                "37=20041209004077151=10150=020=09717=67960"
                                "17=0068712004120909353214=011=000679606=0432=20041209"
                                "1=1234567810=1458=F";

        std::string secondPart = "IX.4.29=34035=834=3369=31450"
                                 "52=20041209-15:35:32.69249=TW50=G56=ISLD"
                                 "60=20041209-15:35:3259=055=GE54=148=CME000060467"
                                 "107=BLF5167=FUT44=9740.0041=040=239=238=10"
                                 "37=20041209004077337=0C032=1031=9740.00151=0150=2"
                                 "20=09717=6796017=00687220041209093532TN0002843"
                                 "75=2004120914=011=00067960375=BLA030A16=0"
                                 "432=200412091=1234567810=217";

        FIX42::Logon logon;
        logon.getHeader().set(SenderCompID("TW"));
        logon.getHeader().set(TargetCompID("ISLD"));
        logon.getHeader().set(MsgSeqNum(1));
        logon.getHeader().set(SendingTime::now());
        logon.set(HeartBtInt(30));

        CHECK(socket_send(socket, logon.toString().c_str(), (int)strlen(logon.toString().c_str())));
        object.poll();
        CHECK(socket_send(socket, firstPart.c_str(), (int)strlen(firstPart.c_str())));
        object.poll();
        CHECK(socket_send(socket, secondPart.c_str(), (int)strlen(secondPart.c_str())));
        object.poll();
    }

    object.stop(true);
    destroySocket(socket);
}

// A logged-on session that is sent nothing still gets its heartbeat on schedule.
TEST_CASE("SocketAcceptorHeartbeatTests")
{
    int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(probe, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    socklen_t length = sizeof(address);
    ::getsockname(probe, reinterpret_cast<sockaddr *>(&address), &length);
    ::close(probe);
    const uint16_t port = ntohs(address.sin_port);

    std::stringstream input;
    input << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
          << "\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n"
          << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ISLD\nTargetCompID=TW\n";
    SessionSettings settings(input);
    TestApplication application;
    MemoryStoreFactory factory;
    SocketAcceptor object(application, factory, settings);
    object.poll();

    socket_handle socket = createSocket(port, "127.0.0.1");
    socket_handle other = createSocket(port, "127.0.0.1");
    REQUIRE(socket != INVALID_SOCKET_HANDLE);
    REQUIRE(other != INVALID_SOCKET_HANDLE);

    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("TW"));
    logon.getHeader().set(TargetCompID("ISLD"));
    logon.getHeader().set(MsgSeqNum(1));
    logon.getHeader().set(SendingTime::now());
    logon.set(HeartBtInt(1));
    const std::string logonString = logon.toString();
    CHECK(socket_send(socket, logonString.c_str(), (int)logonString.size()));

    std::string received;
    char buffer[4096];
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(4) &&
           received.find("\00135=0\001") == std::string::npos)
    {
        socket_send(other, "x", 1);
        object.poll();
        ssize_t size;
        while ((size = ::recv(socket, buffer, sizeof(buffer), MSG_DONTWAIT)) > 0)
        {
            received.append(buffer, size);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    INFO(received);
    CHECK(received.find("\00135=A\001") != std::string::npos);
    CHECK(received.find("\00135=0\001") != std::string::npos);

    object.stop(true);
    destroySocket(other);
    destroySocket(socket);
}

// SocketAcceptPort=0 lets the kernel choose; a Logon to that port must find its session (#171).
TEST_CASE("SocketAcceptorAnyPortTests")
{
    std::stringstream input("[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=0\nNonStopSession=Y\n"
                            "UseDataDictionary=N\nCheckLatency=N\n"
                            "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ISLD\nTargetCompID=TW\n");
    SessionSettings settings(input);
    TestApplication application;
    MemoryStoreFactory factory;
    SocketAcceptor object(application, factory, settings);
    object.poll();
    const uint16_t port = object.sessionToPort().find(SessionID("FIX.4.2", "ISLD", "TW"))->second;
    REQUIRE(port != 0);
    socket_handle socket = createSocket(port, "127.0.0.1");
    REQUIRE(socket != INVALID_SOCKET_HANDLE);
    object.poll();

    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("TW"));
    logon.getHeader().set(TargetCompID("ISLD"));
    logon.getHeader().set(MsgSeqNum(1));
    logon.getHeader().set(SendingTime::now());
    logon.set(HeartBtInt(30));
    const std::string logonString = logon.toString();
    CHECK(socket_send(socket, logonString.c_str(), (int)logonString.size()));

    std::string received;
    char buffer[4096];
    for (int attempt = 0; attempt < 100 && received.find("\00135=A\001") == std::string::npos; ++attempt)
    {
        object.poll();
        ssize_t size;
        while ((size = ::recv(socket, buffer, sizeof(buffer), MSG_DONTWAIT)) > 0)
        {
            received.append(buffer, size);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(received.find("\00135=A\001") != std::string::npos);

    object.stop(true);
    destroySocket(socket);
}

namespace
{
int freePort()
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

// True if one connection attempt succeeds. A loopback port nothing listens on refuses it at once.
bool acceptsOnce(int port)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int client = ::socket(AF_INET, SOCK_STREAM, 0);
    const bool connected = ::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0;
    ::close(client);
    return connected;
}

// True once a connection to the port succeeds, trying for up to a second.
bool accepts(int port)
{
    for (int attempt = 0; attempt < 50; ++attempt)
    {
        if (acceptsOnce(port))
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

std::size_t openDescriptors()
{
    std::size_t count = 0;
    if (DIR *dir = ::opendir("/proc/self/fd"))
    {
        while (::readdir(dir))
        {
            ++count;
        }
        ::closedir(dir);
    }
    return count;
}

std::vector<int> freePorts(int count)
{
    std::vector<int> port;
    while (static_cast<int>(port.size()) < count)
    {
        const int candidate = freePort();
        if (std::find(port.begin(), port.end(), candidate) == port.end())
        {
            port.push_back(candidate);
        }
    }
    return port;
}

// A session on each port, bound in the order given, with SO_REUSEADDR only when asked for.
SessionSettings retrySettings(const std::vector<int> &port, bool reuseAddress = false)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nNonStopSession=Y\nUseDataDictionary=N\nSocketReuseAddress="
           << (reuseAddress ? "Y" : "N") << "\n";
    for (std::size_t i = 0; i < port.size(); ++i)
    {
        config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RETRY" << i
               << "\nTargetCompID=TW\nSocketAcceptPort=" << port[i] << "\n";
    }
    return SessionSettings(config);
}

// How a test starts an acceptor: start() returns once it has started it; block() runs it on the calling thread, here
// one of the test's own; a first poll() initializes it, and runs a pass of a reactor's loop.
enum class StartBy
{
    start,
    block,
    poll
};

// Makes the call given, and throws what it throws.
template <typename AcceptorType> void startBy(AcceptorType &acceptor, StartBy by)
{
    if (by == StartBy::start)
    {
        acceptor.start();
    }
    else if (by == StartBy::block)
    {
        acceptor.block();
    }
    else
    {
        acceptor.poll();
    }
}

// A start that fails to bind can be retried once the port is free. The acceptor has a session on each of ports ports,
// and another socket holds the last. The failed start releases the ports it bound before that one, so each refuses a
// connection: a threaded acceptor kept them bound, with no thread to accept on them, and the retry failed on the first
// (#247). A block() that failed could not be retried at all: it left the acceptor marked as processing (#231). The
// failure leaves the acceptor stopped, as the call found it, where it left it reading as started (#252).
template <typename AcceptorType> void checkAFailedBindCanBeRetried(int ports, StartBy by)
{
    const std::vector<int> port = freePorts(ports);
    SessionSettings settings = retrySettings(port);
    NullApplication application;
    MemoryStoreFactory factory;
    AcceptorType acceptor(application, factory, settings);

    const socket_handle occupier = socket_createAcceptor(port.back(), false);
    REQUIRE(occupier != INVALID_SOCKET_HANDLE);
    CHECK_THROWS_AS(startBy(acceptor, by), RuntimeError);
    CHECK(acceptor.isStopped());
    for (int i = 0; i + 1 < ports; ++i)
    {
        INFO("port " << i << " of " << ports);
        CHECK_FALSE(acceptsOnce(port[i]));
    }
    socket_close(occupier);

    std::string error;
    const auto retry = [&]()
    {
        try
        {
            startBy(acceptor, by);
        }
        catch (std::exception &e)
        {
            error = e.what();
        }
    };
    std::thread blocker;
    if (by == StartBy::block)
    {
        blocker = std::thread(retry);
    }
    else
    {
        retry();
    }
    bool listening = true;
    for (int each : port)
    {
        listening = accepts(each) && listening;
    }
    acceptor.stop(true);
    if (blocker.joinable())
    {
        blocker.join();
    }
    // A reactor acceptor poll() runs leaves its stop's teardown to the polls after it (#203).
    for (int pass = 0; by == StartBy::poll && pass < 1000 && acceptor.poll(); ++pass)
    {
    }
    CHECK(error == "");
    CHECK(listening);
    for (int each : port)
    {
        CHECK_FALSE(acceptsOnce(each));
    }
}

// A threaded acceptor runs on once the call that started it has returned -- its start() thread lets go once the
// listeners' threads run, and its block() returns then -- so nothing marks it as processing. Another start(), block()
// or first poll() is refused as started and not stopped (#252). Each used to initialize it again and fail on the first
// port, which the acceptor's own listener held: a bind failure's error, which a caller retrying a failed bind (#231)
// retried for ever. The refusal touches nothing the acceptor holds: no descriptor is opened or closed, and both ports
// go on accepting (#247). Stopped, the acceptor starts again.
//
// The restart binds the ports again, so they are bound with SO_REUSEADDR, as the transport binds by default. A
// connection the checks below made can still hold its port after stop(true), which shuts each one down: while
// loopback packets are delayed (under load, say) the kernel keeps the acceptor's side until they arrive, and in
// TIME_WAIT for a minute when the client's FIN came after the shutdown. Without SO_REUSEADDR that fails the bind
// (#299). Nor does the bind catch a socket stop(true) leaves open, with SO_REUSEADDR or without, so the descriptors
// are counted instead.
template <typename AcceptorType> void checkARunningAcceptorRefusesAnotherStart(StartBy by)
{
    INFO((by == StartBy::start ? "run by start()" : "run by block()"));
    const std::vector<int> port = freePorts(2);
    SessionSettings settings = retrySettings(port, true);
    NullApplication application;
    MemoryStoreFactory factory;
    AcceptorType acceptor(application, factory, settings);
    const std::size_t unstarted = openDescriptors();

    if (by == StartBy::start)
    {
        acceptor.start();
    }
    else
    {
        // Returns once the listeners run.
        std::string error;
        std::thread blocker(
            [&acceptor, &error]()
            {
                try
                {
                    acceptor.block();
                }
                catch (std::exception &e)
                {
                    error = e.what();
                }
            });
        blocker.join();
        REQUIRE(error == "");
    }
    const std::size_t descriptors = openDescriptors();
    // After start(), refused as already processing until its thread has made the listeners' threads and let go.
    const auto refusal = [&acceptor](StartBy call)
    {
        for (int attempt = 0; attempt < 200; ++attempt)
        {
            std::string error;
            try
            {
                startBy(acceptor, call);
            }
            catch (RuntimeError &e)
            {
                error = e.what();
            }
            if (error.find("already processing") == std::string::npos)
            {
                return error;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::string("still refused as processing");
    };
    CHECK(refusal(StartBy::start) ==
          "Runtime error: Acceptor::start called on an acceptor start() or block() has started; stop() it first");
    CHECK(refusal(StartBy::block) ==
          "Runtime error: Acceptor::block called on an acceptor start() or block() has started; stop() it first");
    CHECK(refusal(StartBy::poll) ==
          "Runtime error: Acceptor::poll called on an acceptor start() or block() has started; stop() it first");
    CHECK_FALSE(acceptor.isStopped());
    CHECK(openDescriptors() == descriptors);
    for (int each : port)
    {
        CHECK(accepts(each));
    }
    acceptor.stop(true);
    CHECK(openDescriptors() == unstarted);
    for (int each : port)
    {
        CHECK_FALSE(acceptsOnce(each));
    }
    acceptor.start();
    for (int each : port)
    {
        CHECK(accepts(each));
    }
    acceptor.stop(true);
    CHECK(openDescriptors() == unstarted);
}
} // namespace

TEST_CASE("AcceptorBlockRetryTests")
{
    SECTION("aSocketAcceptorBlockThatFailsToBindCanBeRetried")
    {
        checkAFailedBindCanBeRetried<SocketAcceptor>(2, StartBy::block);
    }
    SECTION("aThreadedSocketAcceptorBlockThatFailsToBindCanBeRetried")
    {
        checkAFailedBindCanBeRetried<ThreadedSocketAcceptor>(2, StartBy::block);
    }
}

TEST_CASE("AcceptorStartRetryTests")
{
    SECTION("aSocketAcceptorStartThatFailsToBindCanBeRetried")
    {
        checkAFailedBindCanBeRetried<SocketAcceptor>(2, StartBy::start);
    }
    SECTION("aThreadedSocketAcceptorStartThatFailsToBindCanBeRetried")
    {
        checkAFailedBindCanBeRetried<ThreadedSocketAcceptor>(2, StartBy::start);
    }
    SECTION("aRunningThreadedSocketAcceptorRefusesAnotherStart")
    {
        checkARunningAcceptorRefusesAnotherStart<ThreadedSocketAcceptor>(StartBy::start);
    }
    SECTION("aThreadedSocketAcceptorRunByBlockRefusesAnotherStart")
    {
        checkARunningAcceptorRefusesAnotherStart<ThreadedSocketAcceptor>(StartBy::block);
    }
}

TEST_CASE("AcceptorPollRetryTests")
{
    SECTION("aSocketAcceptorFirstPollThatFailsToBindCanBeRetried")
    {
        checkAFailedBindCanBeRetried<SocketAcceptor>(2, StartBy::poll);
    }
    SECTION("aThreadedSocketAcceptorFirstPollThatFailsToBindCanBeRetried")
    {
        checkAFailedBindCanBeRetried<ThreadedSocketAcceptor>(2, StartBy::poll);
    }
}
