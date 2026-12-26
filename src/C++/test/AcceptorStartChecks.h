#ifndef FIX_ACCEPTOR_START_CHECKS_H
#define FIX_ACCEPTOR_START_CHECKS_H

// What the tests of the plain and of the TLS acceptors check alike: a start that fails to bind, and one that finds the
// acceptor running. more holds the settings that only one kind needs, such as the certificates.

#include "TestPorts.h"
#include "catch_amalgamated.hpp"

#include <Application.h>
#include <MessageStore.h>
#include <SessionSettings.h>
#include <Utility.h>

#include <chrono>
#include <cstddef>
#include <dirent.h>
#include <exception>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace FIX
{
// A connection to the port, or -1. A loopback port nothing listens on refuses it at once.
inline int openConnection(int port)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int client = ::socket(AF_INET, SOCK_STREAM, 0);
    if (::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
    {
        ::close(client);
        return -1;
    }
    return client;
}

// True if one connection attempt succeeds.
inline bool acceptsOnce(int port)
{
    const int client = openConnection(port);
    return client >= 0 && ::close(client) == 0;
}

// True once a connection to the port succeeds, trying for up to a second.
inline bool accepts(int port)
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

inline std::size_t openDescriptors()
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

// A session on each port, bound in the order given, with SO_REUSEADDR only when asked for.
inline SessionSettings retrySettings(const std::vector<int> &port, bool reuseAddress, const std::string &more)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nNonStopSession=Y\nUseDataDictionary=N\nSocketReuseAddress="
           << (reuseAddress ? "Y" : "N") << "\n"
           << more;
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
template <typename AcceptorType> void checkAFailedBindCanBeRetried(int ports, StartBy by, const std::string &more = "")
{
    const std::vector<int> port = freePorts(ports);
    SessionSettings settings = retrySettings(port, false, more);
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
// The restart binds the ports again, so they are bound with SO_REUSEADDR, as the transport binds by default: when the
// acceptor's end of a connection has closed first, the kernel holds the port in TIME_WAIT for a minute. Here it did so
// only now and then, when loopback packets were delayed, and the restart failed (#299, #343). The connections kept open
// below make sure of it. The bind does not notice a socket that stop(true) leaves open, so the descriptors are counted.
template <typename AcceptorType> void checkARunningAcceptorRefusesAnotherStart(StartBy by, const std::string &more = "")
{
    INFO((by == StartBy::start ? "run by start()" : "run by block()"));
    const std::vector<int> port = freePorts(2);
    SessionSettings settings = retrySettings(port, true, more);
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
    // Both ports go on accepting. The connections stay open until the acceptor has stopped, so that the stop has one to
    // close on each port. Both ends of each are this process's.
    std::vector<int> clients;
    for (int each : port)
    {
        clients.push_back(openConnection(each));
        CHECK(clients.back() >= 0);
    }
    for (int attempt = 0; attempt < 500 && openDescriptors() != descriptors + 4; ++attempt)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(openDescriptors() == descriptors + 4);
    acceptor.stop(true);
    // The acceptor's ends closed first, so both ports are held in TIME_WAIT once these close too, and the restart meets
    // that. A TLS acceptor's last words are read before: unread, they would make close() reset the connection.
    for (int client : clients)
    {
        char alert[16];
        while (::recv(client, alert, sizeof(alert), MSG_DONTWAIT) > 0)
        {
        }
        ::close(client);
    }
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
} // namespace FIX

#endif
