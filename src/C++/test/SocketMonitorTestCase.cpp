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

#include <SocketMonitor.h>
#include <Utility.h>

#include "catch_amalgamated.hpp"

#include <algorithm>
#include <fcntl.h>
#include <filesystem>
#include <iterator>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace FIX;

namespace
{
// Counts the callbacks one socket receives.
class RecordingStrategy : public SocketMonitor::Strategy
{
public:
    explicit RecordingStrategy(socket_handle watched) : m_watched(watched) {}

    void onConnect(SocketMonitor &, socket_handle) override {}
    void onEvent(SocketMonitor &, socket_handle s) override { events += (s == m_watched); }
    void onWrite(SocketMonitor &, socket_handle) override {}
    void onError(SocketMonitor &, socket_handle s) override { errors += (s == m_watched); }
    void onError(SocketMonitor &) override {}

    int events = 0;
    int errors = 0;

private:
    socket_handle m_watched;
};

// A connected loopback TCP pair: the accepted end first, then the client.
std::pair<int, int> connectedTcpPair()
{
    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(listener, 1) == 0);
    socklen_t length = sizeof(address);
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);

    int client = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    int accepted = ::accept(listener, nullptr, nullptr);
    REQUIRE(accepted >= 0);
    ::close(listener);
    return {accepted, client};
}

std::set<int> openDescriptors()
{
    std::set<int> found;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fd"))
    {
        found.insert(std::stoi(entry.path().filename().string()));
    }
    std::erase_if(found, [](int s) { return ::fcntl(s, F_GETFD) == -1; }); // the one that read the directory
    return found;
}
} // namespace

TEST_CASE("SocketMonitorTests")
{
    // A socket the monitor registers is the monitor's to close, when it is
    // destroyed. These used a made-up fd 101 and closed it themselves as well,
    // so every section closed a number it had never opened, up to twice (#29).
    int pair[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    const int socket = pair[0];
    SocketMonitor monitor;

    SECTION("addWrite_ReadSocketDoesNotExist_False")
    {
        CHECK(!monitor.addWrite(socket));

        ::close(socket); // never registered, so still ours
    }

    SECTION("addWrite_WriteSocketAlreadyExists_False")
    {
        CHECK(monitor.addRead(socket));
        CHECK(monitor.addWrite(socket));
        CHECK(!monitor.addWrite(socket));
    }

    SECTION("Unsignal_SocketExists_WriteSocketErased")
    {
        CHECK(monitor.addRead(socket));
        CHECK(monitor.addWrite(socket));
        CHECK(monitor.addConnect(socket));

        monitor.signal(socket);
        monitor.unsignal(socket);
    }

    SECTION("Unsignal_SocketDoesNotExist_WriteSocketErased")
    {
        CHECK(monitor.addRead(socket));
        CHECK(monitor.addConnect(socket));

        monitor.signal(socket);
        monitor.unsignal(socket);
    }

    ::close(pair[1]);
}

TEST_CASE("SocketMonitorTeardownTests")
{
    SECTION("destructorClosesAConnectSetSocket")
    {
        // A connection accepted in the last poll pass is still in the connect
        // set -- it moves to the read set on its first POLLOUT -- and the
        // destructor closed only the read set, so that socket leaked (#29).
        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        {
            SocketMonitor monitor;
            REQUIRE(monitor.addConnect(pair[0]));
        }
        const bool leaked = ::fcntl(pair[0], F_GETFD) != -1;
        CHECK_FALSE(leaked);
        if (leaked)
        {
            ::close(pair[0]);
        }
        ::close(pair[1]);
    }

    SECTION("destructorDoesNotShutDownThePairThatWakesIt")
    {
        // A process forked from this one shares the pair, as the copies here do. A shutdown acts on the sockets, not on
        // one process's descriptors, so it ended the pair for both, and the other's monitor never slept in poll() again
        // (#339). A test that forked would hang under ThreadSanitizer once a TLS test had run: OpenSSL's pkcs11
        // provider takes a lock before a fork and makes it anew in the forked process, where it then passes for held.
        const std::set<int> before = openDescriptors();
        auto monitor = std::make_unique<SocketMonitor>();
        std::vector<int> pair;
        std::ranges::set_difference(openDescriptors(), before, std::back_inserter(pair));
        REQUIRE(pair.size() == 2);
        pollfd copies[] = {{::dup(pair[0]), POLLIN, 0}, {::dup(pair[1]), POLLIN, 0}};

        monitor.reset();
        CHECK(::fcntl(pair[0], F_GETFD) == -1);
        CHECK(::fcntl(pair[1], F_GETFD) == -1);

        CHECK(::poll(copies, 2, 0) == 0); // there is nothing to read, so a monitor sleeps,
        CHECK(::send(copies[0].fd, "", 1, MSG_NOSIGNAL) == 1);
        CHECK(::poll(copies, 2, 0) == 1); // until the other end wakes it
        ::close(copies[0].fd);
        ::close(copies[1].fd);
    }
}

TEST_CASE("SocketMonitorPeerDisconnectTests")
{
    // Upstream 3a763177 made the monitor report POLLHUP as an error, for peer
    // disconnects it said were being missed. On Linux a socket whose peer has
    // gone is also readable -- tcp_poll and unix_poll set POLLIN whenever the
    // read side is shut down -- so the monitor reports it through onEvent, and
    // the read that follows sees the EOF or the reset. These pin that for each
    // kind of socket the monitor is given: TCP connections, and the AF_UNIX
    // socketpair it wakes itself with (#10).
    SocketMonitor monitor(1);

    SECTION("tcpPeerCloseIsReported")
    {
        auto [accepted, client] = connectedTcpPair();
        REQUIRE(monitor.addRead(accepted));
        ::close(client);

        RecordingStrategy strategy(accepted);
        monitor.block(strategy);
        CHECK(strategy.events + strategy.errors > 0);
    }

    SECTION("tcpPeerResetIsReported")
    {
        auto [accepted, client] = connectedTcpPair();
        REQUIRE(monitor.addRead(accepted));
        linger abortive{1, 0};
        REQUIRE(::setsockopt(client, SOL_SOCKET, SO_LINGER, &abortive, sizeof(abortive)) == 0);
        ::close(client);

        RecordingStrategy strategy(accepted);
        monitor.block(strategy);
        CHECK(strategy.events + strategy.errors > 0);
    }

    SECTION("aSocketInErrorAloneIsRead")
    {
        // poll() reports a reset without POLLIN if it comes at the moment the system processes the reset. The monitor
        // then dropped the connection unread, and no log said why it had ended (#354). A UDP socket whose datagram was
        // refused is reported like that every time.
        const int refused = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in nobody{};
        nobody.sin_family = AF_INET;
        nobody.sin_port = htons(1);
        nobody.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::connect(refused, reinterpret_cast<sockaddr *>(&nobody), sizeof(nobody)) == 0);
        REQUIRE(::send(refused, "", 1, 0) == 1);
        pollfd reported{refused, POLLIN, 0};
        REQUIRE(::poll(&reported, 1, 1000) == 1);
        REQUIRE(reported.revents == POLLERR);
        REQUIRE(monitor.addRead(refused));

        RecordingStrategy strategy(refused);
        monitor.block(strategy);
        CHECK(strategy.events == 1);
        CHECK(strategy.errors == 1);
    }

    SECTION("unixPeerCloseIsReported")
    {
        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        REQUIRE(monitor.addRead(pair[0]));
        ::close(pair[1]);

        RecordingStrategy strategy(pair[0]);
        monitor.block(strategy);
        CHECK(strategy.events + strategy.errors > 0);
    }
}
