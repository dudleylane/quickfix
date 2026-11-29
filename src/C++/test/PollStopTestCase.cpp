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

#include "config.h"

#include "TestHelper.h"
#include <Acceptor.h>
#include <SocketAcceptor.h>
#include <ThreadedSocketAcceptor.h>
#include <Utility.h>
#include <atomic>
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
// session logs on -- used to call stop() from inside a callback (reentrancy).
class CountingApplication : public NullApplication
{
public:
    std::atomic<int> logons{0};
    std::atomic<int> logouts{0};
    std::function<void()> onFirstLogon;

    void onLogon(const SessionID &) override
    {
        if (logons.fetch_add(1) == 0 && onFirstLogon)
        {
            onFirstLogon();
        }
    }
    void onLogout(const SessionID &) override { logouts.fetch_add(1); }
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
          << "\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\nCheckLatency=N\n"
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
} // namespace

// A peer that answers the Logout gets logged out from poll(), and the stopped
// poll() loop ends at once. stop() does not block for the logout wait.
TEST_CASE("PollStopGracefulLogout")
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

    const auto stopStart = std::chrono::steady_clock::now();
    object.stop();
    const auto stopElapsed = std::chrono::steady_clock::now() - stopStart;
    // Poll mode drops the dead 10 s wait: no reactor thread drives the logout, so
    // stop() hands the drain to poll() and returns at once.
    CHECK(stopElapsed < std::chrono::seconds(2));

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

    CHECK(hasLogout(received));             // the acceptor sent a Logout
    CHECK(polledFalse);                     // the stopped poll() loop ended
    CHECK(application.logouts.load() == 1); // onLogout arrived from poll(), before destruction

    destroySocket(socket);
}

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
          << "\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\nCheckLatency=N\n"
          << "ServerCertificateFile=" << sslCertPath("127_0_0_1_server.crt") << "\n"
          << "ServerCertificateKeyFile=" << sslCertPath("127_0_0_1_server.key") << "\n"
          << "SSLProtocol=all\n"
          << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=SSLACCEPTOR\nTargetCompID=TW\n";
    return SessionSettings(input);
}
} // namespace

// The SSL acceptor shares the drain, but its onStop() is empty, so before #203 a
// poll()-path stop() left its listener open and the session logged on. The drain
// sends the Logout, ends poll(), and closes the server itself (onStart()'s tail
// is the only other place that did). A silent TLS peer here drives the deadline.
TEST_CASE("PollStopSSLSilentPeerDrains")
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

    object.stop();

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

    SSL_free(ssl);
    SSL_CTX_free(ctx);
    destroySocket(client);
}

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
#endif
