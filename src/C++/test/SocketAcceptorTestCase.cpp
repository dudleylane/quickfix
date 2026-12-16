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

// A session on each port, bound in the order given.
SessionSettings retrySettings(const std::vector<int> &port)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nNonStopSession=Y\nUseDataDictionary=N\nSocketReuseAddress=N\n";
    for (std::size_t i = 0; i < port.size(); ++i)
    {
        config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RETRY" << i
               << "\nTargetCompID=TW\nSocketAcceptPort=" << port[i] << "\n";
    }
    return SessionSettings(config);
}

// How a test starts an acceptor: start() returns once it has started it; block() runs it on the calling thread, here
// one of the test's own.
enum class StartBy
{
    start,
    block
};

// A start that fails to bind can be retried once the port is free. The acceptor has a session on each of ports ports,
// and another socket holds the last. The failed start releases the ports it bound before that one, so each refuses a
// connection: a threaded acceptor kept them bound, with no thread to accept on them, and the retry failed on the first
// (#247). A block() that failed could not be retried at all: it left the acceptor marked as processing (#231).
template <typename AcceptorType> void checkAFailedBindCanBeRetried(int ports, StartBy by)
{
    const std::vector<int> port = freePorts(ports);
    SessionSettings settings = retrySettings(port);
    NullApplication application;
    MemoryStoreFactory factory;
    AcceptorType acceptor(application, factory, settings);

    const socket_handle occupier = socket_createAcceptor(port.back(), false);
    REQUIRE(occupier != INVALID_SOCKET_HANDLE);
    if (by == StartBy::start)
    {
        CHECK_THROWS_AS(acceptor.start(), RuntimeError);
    }
    else
    {
        CHECK_THROWS_AS(acceptor.block(), RuntimeError);
    }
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
            if (by == StartBy::start)
            {
                acceptor.start();
            }
            else
            {
                acceptor.block();
            }
        }
        catch (std::exception &e)
        {
            error = e.what();
        }
    };
    std::thread blocker;
    if (by == StartBy::start)
    {
        retry();
    }
    else
    {
        blocker = std::thread(retry);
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
    CHECK(error == "");
    CHECK(listening);
}

// A running threaded acceptor does not refuse another start() (#252): that start() initializes it again and fails on
// the first port, which the acceptor's own listener holds. It closes only the listeners it filed itself, none here,
// never those the running acceptor's threads accept on (#247).
template <typename AcceptorType> void checkAFailedStartLeavesTheRunningListeners()
{
    const std::vector<int> port = freePorts(2);
    SessionSettings settings = retrySettings(port);
    NullApplication application;
    MemoryStoreFactory factory;
    AcceptorType acceptor(application, factory, settings);

    acceptor.start();
    const std::size_t descriptors = openDescriptors();
    // Refused as already processing until start()'s thread has made the listeners' threads and let go.
    std::string error;
    for (int attempt = 0; attempt < 200; ++attempt)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        try
        {
            acceptor.start();
            error.clear();
        }
        catch (RuntimeError &e)
        {
            error = e.what();
        }
        if (error.find("already processing") == std::string::npos)
        {
            break;
        }
    }
    INFO(error);
    CHECK(error != "");
    CHECK(error.find("already processing") == std::string::npos);
    CHECK(openDescriptors() == descriptors);
    for (int each : port)
    {
        CHECK(accepts(each));
    }
    acceptor.stop(true);
    for (int each : port)
    {
        CHECK_FALSE(acceptsOnce(each));
    }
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
    SECTION("aFailedStartLeavesARunningThreadedSocketAcceptorsListeners")
    {
        checkAFailedStartLeavesTheRunningListeners<ThreadedSocketAcceptor>();
    }
}
