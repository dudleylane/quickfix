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

#include <FieldMap.h>
#include <Mutex.h>
#include <Utility.h>

#include "catch_amalgamated.hpp"

#include <cerrno>
#include <chrono>
#include <dirent.h>
#include <future>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>

using namespace FIX;

namespace
{
THREAD_PROC startTestThread(void *p) { return 0; }
} // namespace

TEST_CASE("UtilityTests")
{
    SECTION("error_strerror")
    {
        std::string expected = "(errno[5]:Input/output error)";

        auto error_number = EIO;
        CHECK(expected == FIX::error_strerror(error_number));

        errno = error_number;
        CHECK(expected == FIX::error_strerror());
    }

#ifdef _MSC_VER
    SECTION("error_wsaerror")
    {
        std::string expected = "(wsaerror[10048]:Only one usage of each socket address (protocol/network address/port) "
                               "is normally permitted. )";
        CHECK(expected == FIX::error_wsaerror(WSAEADDRINUSE));
    }
#endif

    SECTION("stringReplace_ReplacesAll")
    {
        std::string actual = "1~2~3~4";
        string_replace("~", "|", actual);
        std::string expected = "1|2|3|4";
        CHECK(expected == actual);
    }

    SECTION("stringConcat_ConcatsStrings")
    {
        char *concatenated = string_concat("ABC", "123", "!@#", 0);
        std::string actual(concatenated);
        delete[] concatenated; // string_concat returns owned storage
        std::string expected = "ABC123!@#";
        CHECK(expected == actual);
    }

    SECTION("stringToLower_UpperCaseCharactersAllLower")
    {
        std::string actual = string_toLower("ABCD");
        std::string expected = "abcd";

        CHECK(expected == actual);
    }

    SECTION("stringStrip_AllTabCharacters_NothingStripped")
    {
        std::string actual = string_strip("\t\t\t");
        std::string expected = "\t\t\t";
        CHECK(expected == actual);
    }

    SECTION("socketBind_HostnameEmpty_SocketSet")
    {
        int socket = 5000;
        std::string hostname = "";
        int port = 1000;
        int actual = socket_bind(socket, hostname.c_str(), port);
        // -1 expected as not a real socket to connect to
        CHECK(-1 == actual);
    }

    SECTION("socketBind_HostnameSet_SocketSet")
    {
        int socket = 5000;
        std::string hostname = "localhost";
        int port = 1000;
        int actual = socket_bind(socket, hostname.c_str(), port);
        // -1 expected as not a real socket to connect to
        CHECK(-1 == actual);
    }

    SECTION("socketDisconnected_SocketDoesNotExist_True")
    {
        int socket = 5000;
        CHECK(socket_disconnected(socket));
    }

    SECTION("socketFionRead_SocketDoesNotExist_False")
    {
        int bytes = 10;
        int socket = 5000;
        CHECK(!socket_fionread(socket, bytes));
    }

    SECTION("socketGetSockOpt_TCPNoDelaySet_SocketSet")
    {
        int socket = 5000;
        int opt = TCP_NODELAY;
        int optval = 1;
        int actual = socket_getsockopt(socket, opt, optval);
        // -1 expected as not a real socket to connect to
        CHECK(-1 == actual);
    }

#ifndef _MSC_VER
    SECTION("socketIsBad_SocketDoesNotExist_True")
    {
        int socket = 5000;
        CHECK(socket_isBad(socket));
    }
#endif

    SECTION("socketFionRead_SocketDoesNotExist_False")
    {
        int bytes = 10;
        int socket = 5000;
        CHECK(!socket_fionread(socket, bytes));
    }

    SECTION("socketGetSockOpt_TCPNoDelaySet_SocketSet")
    {
        int socket = 5000;
        int opt = TCP_NODELAY;
        int optval = 1;
        int actual = socket_getsockopt(socket, opt, optval);
        // -1 expected as not a real socket to connect to
        CHECK(-1 == actual);
    }

#ifndef _MSC_VER
    SECTION("socketIsBad_SocketDoesNotExist_True")
    {
        socket_handle socket = 5000;
        CHECK(socket_isBad(socket));
    }
#endif

    SECTION("socketHostPort_SocketNameUnknown")
    {
        socket_handle socket = 5000;
        CHECK(0 == socket_hostport(socket));
    }

    SECTION("socketHostPort_SocketNameExists")
    {
        socket_handle actualSocket = socket_createConnector();
        socket_setsockopt(actualSocket, TCP_NODELAY);
        std::string address = "127.0.0.1";
        socket_connect(actualSocket, address.c_str(), 1000);
        CHECK(0 != socket_hostport(actualSocket));
    }

    SECTION("socketHostName_SocketNum_SocketNameUnknown")
    {
        socket_handle socket = 5000;
        CHECK(0 == socket_hostname(socket));
    }

    SECTION("socketHostName_SocketNum_SocketNameExists")
    {
        socket_handle actualSocket = socket_createConnector();
        socket_setsockopt(actualSocket, TCP_NODELAY);
        std::string address = "127.0.0.1";
        socket_connect(actualSocket, address.c_str(), 1000);
        CHECK(0 != socket_hostname(actualSocket));
    }

    SECTION("socketHostName_SocketNameLocalHost_SocketNameFound")
    {
        socket_handle actualSocket = socket_createConnector();
        socket_setsockopt(actualSocket, TCP_NODELAY);
        std::string address = "127.0.0.1";
        socket_connect(actualSocket, address.c_str(), 1000);
        std::string local = "localhost";
        CHECK(0 != socket_hostname(local.c_str()));
    }

    SECTION("socketPeername_SocketDoesNotExist_SocketNameUnknown")
    {
        CHECK(std::string("UNKNOWN") == socket_peername(1000));
    }

    // getpeername() has no answer any more then, and an acceptor's log called the client UNKNOWN (#354).
    SECTION("socketPeername_ConnectionReset_SocketNameFound")
    {
        const socket_handle listener = socket_createAcceptor(0, true);
        const socket_handle client = socket_createConnector();
        CHECK(socket_connect(client, "127.0.0.1", socket_hostport(listener)) == 0);
        const socket_handle accepted = socket_accept(listener);
        const linger atOnce{1, 0};
        ::setsockopt(client, SOL_SOCKET, SO_LINGER, &atOnce, sizeof(atOnce));
        ::close(client);
        pollfd reset{accepted, POLLIN, 0};
        CHECK(::poll(&reset, 1, 5000) == 1);
        CHECK(std::string("127.0.0.1") == socket_peername(accepted));
        ::close(accepted);
        ::close(listener);
    }

    SECTION("socketGetLastError_NamesTheError")
    {
        errno = ECONNRESET;
        CHECK("errno 104: Connection reset by peer" == socket_get_last_error());
    }

    SECTION("spawnThread_True")
    {
        std::string test = "test";
        CHECK(thread_spawn(&startTestThread, &test));
    }

    SECTION("threadJoinAndDetach_NoException")
    {
        thread_id joined;
        CHECK_NOTHROW(thread_spawn(&startTestThread, NULL, joined));
        CHECK_NOTHROW(thread_join(joined));

        // Detach a thread that was never joined. pthread_join invalidates the
        // handle, so detaching the same id afterwards is undefined behaviour --
        // ThreadSanitizer aborts its runtime on it rather than reporting, which
        // is why `ut` could not run under TSan at all. This also matches what
        // the engine does: removeThread() detaches and erases, while onStop()
        // joins only ids it has already taken out of the map, so an id is
        // joined or detached but never both.
        thread_id detached;
        CHECK_NOTHROW(thread_spawn(&startTestThread, NULL, detached));
        CHECK_NOTHROW(thread_detach(detached));
    }

    SECTION("fileExists_FileDoesNotExist")
    {
        std::string unknownFile = "unknownfile.txt";
        CHECK(!file_exists(unknownFile.c_str()));
    }

    SECTION("allocatorMatchesBuild")
    {
        // QuickFIXBuildConfig.h, which Utility.h includes, records whether the library was built with the
        // TBB allocator, and FieldMap's storage must use the same allocator as the library, or inline
        // code frees with one what the library allocated with the other.
        constexpr bool usesStdAllocator = std::is_same_v<FieldMap::Fields::allocator_type, std::allocator<FieldBase>>;
        CHECK(QUICKFIX_TBB_ALLOCATOR == QUICKFIX_EXPECTED_TBB_ALLOCATOR);
        CHECK(usesStdAllocator == !QUICKFIX_EXPECTED_TBB_ALLOCATOR);
    }
}

namespace
{
std::size_t openDescriptorCount()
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
} // namespace

TEST_CASE("SocketCreateAcceptorTests")
{
    SECTION("aFailedBindClosesItsSocketAndKeepsTheCause")
    {
        // A port already in use: every attempt fails at bind(). Each must close the socket it
        // created, and leave errno saying why, which the callers' SocketException reports (#70).
        const socket_handle holder = socket_createAcceptor(0, false);
        REQUIRE(holder != INVALID_SOCKET_HANDLE);
        const int port = socket_hostport(holder);

        const std::size_t before = openDescriptorCount();
        for (int i = 0; i < 10; ++i)
        {
            errno = 0;
            CHECK(socket_createAcceptor(port, false) == INVALID_SOCKET_HANDLE);
            CHECK(errno == EADDRINUSE);
            errno = 0;
            CHECK(socket_createAcceptor("127.0.0.1", port, false) == INVALID_SOCKET_HANDLE);
            CHECK(errno == EADDRINUSE);
        }
        CHECK(openDescriptorCount() == before);

        socket_close(holder);
    }
}

TEST_CASE("StringSplitTests")
{
    SECTION("keepsEveryNonEmptyTokenTrimmed")
    {
        // One-character tokens before a delimiter used to be dropped, and surrounding spaces kept,
        // so "127.0.0.1, 127.0.0.2" never matched its second address (#59).
        CHECK(string_split("a,bb,c", ',') == std::set<std::string>{"a", "bb", "c"});
        CHECK(string_split("127.0.0.1, 127.0.0.2", ',') == std::set<std::string>{"127.0.0.1", "127.0.0.2"});
        CHECK(string_split(" 10.0.0.1 ,\t10.0.0.2\t", ',') == std::set<std::string>{"10.0.0.1", "10.0.0.2"});
        CHECK(string_split(",, ,", ',').empty());
        CHECK(string_split("", ',').empty());
    }
}

// FIX::Mutex is recursive: Initiator::connect and the threaded transports take
// m_mutex while already holding it (#131). The locking runs on its own thread so
// that a regression fails here instead of hanging the suite.
TEST_CASE("MutexTests")
{
    struct Shared
    {
        FIX::Mutex mutex;
        std::promise<void> done;
    };
    auto shared = std::make_shared<Shared>();
    std::future<void> done = shared->done.get_future();
    std::thread locker(
        [shared]
        {
            FIX::Locker outer(shared->mutex);
            FIX::Locker inner(shared->mutex);
            shared->done.set_value();
        });
    if (done.wait_for(std::chrono::seconds(2)) == std::future_status::ready)
    {
        locker.join();
        SUCCEED("locked twice by one thread");
    }
    else
    {
        locker.detach(); // deadlocked; it owns what it uses
        FAIL("a Mutex locked twice by one thread deadlocked");
    }
}
