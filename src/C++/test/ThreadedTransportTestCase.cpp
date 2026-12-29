#include "config.h"

#include <Application.h>
#include <DataDictionaryProvider.h>
#include <MessageStore.h>
#include <Parser.h>
#include <PortSetting.h>
#include <Session.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <SocketInitiator.h>
#include <ThreadedSocketAcceptor.h>
#include <ThreadedSocketConnection.h>
#include <ThreadedSocketInitiator.h>
#include <TimeRange.h>
#include <fix42/Logon.h>
#include <fix42/TestRequest.h>
#if (HAVE_SSL > 0)
#include <SSLSocketAcceptor.h>
#include <SSLSocketInitiator.h>
#include <ThreadedSSLSocketAcceptor.h>
#include <ThreadedSSLSocketConnection.h>
#include <ThreadedSSLSocketInitiator.h>
#include <UtilitySSL.h>
#endif

#include "../scope_guard.hpp"
#include "RecordingLogs.h"
#include "TestHelper.h"
#include "TestPorts.h"
#include "catch_amalgamated.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sstream>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace FIX;

// Every select() made in this process, the library's included: an executable's
// definition of a symbol the library references takes the library's calls. It
// forwards to libc's. No Linux transport waits with select() -- an fd_set
// overflows at FD_SETSIZE (GHSA-ppch) -- so a test can require none (#130).
namespace
{
std::atomic<int> selectCalls{0};
}

extern "C" int select(int count, fd_set *read, fd_set *write, fd_set *except, timeval *timeout)
{
    ++selectCalls;
    using Select = int (*)(int, fd_set *, fd_set *, fd_set *, timeval *);
    static const Select libcSelect = reinterpret_cast<Select>(::dlsym(RTLD_NEXT, "select"));
    return libcSelect(count, read, write, except, timeout);
}

// accept() for the process, failing with EMFILE while acceptFailures is above
// zero -- the descriptor limit, say -- and forwarding to libc's otherwise (#131).
namespace
{
std::atomic<int> acceptFailures{0};
// Holds each socket accept() accepts this long before returning it.
std::atomic<int> acceptDelayMilliseconds{0};
} // namespace

extern "C" int accept(int socket, sockaddr *address, socklen_t *length)
{
    int failures = acceptFailures.load();
    while (failures > 0)
    {
        if (acceptFailures.compare_exchange_weak(failures, failures - 1))
        {
            errno = EMFILE;
            return -1;
        }
    }
    using Accept = int (*)(int, sockaddr *, socklen_t *);
    static const Accept libcAccept = reinterpret_cast<Accept>(::dlsym(RTLD_NEXT, "accept"));
    const int accepted = libcAccept(socket, address, length);
    if (accepted >= 0 && acceptDelayMilliseconds > 0)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(acceptDelayMilliseconds.load()));
    }
    return accepted;
}

// A threaded connection is read by its own thread, but disconnect() is reached
// from any thread -- Session::disconnect() through the responder, or a
// transport's onStop. It may shut the socket down, which wakes the reader, but
// it must not close it: the number would be free for reuse while the reader
// still polled it, and the reader's own failure path would close it a second
// time (#28). The transport closes the socket, once, when it retires the
// connection's thread. The TLS twin must also leave its SSL object alone while
// the reader is inside SSL_read, since an SSL object is not safe for concurrent
// use (#27).

namespace
{
bool isOpen(int fd) { return ::fcntl(fd, F_GETFD) != -1; }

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

int connectTo(int port)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int attempt = 0; attempt < 50; ++attempt)
    {
        int client = ::socket(AF_INET, SOCK_STREAM, 0);
        if (::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0)
        {
            return client;
        }
        ::close(client);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
}

#if (HAVE_SSL > 0)
std::string certPath(const std::string &leaf) { return TestSettings::specPath + "/../bin/cfg/certs/" + leaf; }

// Holds every read on a BIO for a while and records whether anything writes to
// the same BIO meanwhile -- which is what SSL_shutdown does.
struct ReadWindow
{
    std::atomic<bool> inRead{false};
    std::atomic<bool> overlapped{false};
};

long holdReads(BIO *bio, int oper, const char *, size_t, int, long, int ret, size_t *)
{
    ReadWindow *window = reinterpret_cast<ReadWindow *>(BIO_get_callback_arg(bio));
    if (oper == BIO_CB_READ)
    {
        window->inRead = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    else if (oper == (BIO_CB_READ | BIO_CB_RETURN))
    {
        window->inRead = false;
    }
    else if (oper == BIO_CB_WRITE && window->inRead)
    {
        window->overlapped = true;
    }
    return ret;
}
#endif
} // namespace

TEST_CASE("ThreadedTransportTests")
{
    SECTION("disconnectFromAnotherThreadLeavesTheSocketToItsConnection")
    {
        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        const int fd = pair[0];
        ThreadedSocketConnection *connection =
            new ThreadedSocketConnection(fd, ThreadedSocketConnection::Sessions(), nullptr);

        std::thread reader(
            [connection]
            {
                while (connection->read())
                {
                }
            });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        connection->disconnect();
        reader.join();
        CHECK(isOpen(fd));

        delete connection;
        CHECK(isOpen(fd));
        socket_close(fd); // what removeThread and onStop do when they retire the thread
        CHECK_FALSE(isOpen(fd));
        ::close(pair[1]);
    }

#if (HAVE_SSL > 0)
    SECTION("tlsDisconnectFromAnotherThreadWaitsForTheReader")
    {
        SSL_CTX *serverCtx = SSL_CTX_new(TLS_server_method());
        REQUIRE(SSL_CTX_use_certificate_file(serverCtx, certPath("127_0_0_1_server.crt").c_str(), SSL_FILETYPE_PEM) ==
                1);
        REQUIRE(SSL_CTX_use_PrivateKey_file(serverCtx, certPath("127_0_0_1_server.key").c_str(), SSL_FILETYPE_PEM) ==
                1);
        SSL_CTX *clientCtx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(clientCtx, SSL_VERIFY_NONE, nullptr);

        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);

        // Bound the way the threaded transport binds it: the BIO owns the fd.
        SSL *server = SSL_new(serverCtx);
        BIO *bio = BIO_new_socket(pair[0], BIO_CLOSE);
        SSL_set_bio(server, bio, bio);
        SSL *client = SSL_new(clientCtx);
        SSL_set_fd(client, pair[1]);

        int accepted = 0;
        std::thread handshake([server, &accepted] { accepted = SSL_accept(server); });
        REQUIRE(SSL_connect(client) == 1);
        handshake.join();
        REQUIRE(accepted == 1);

        ThreadedSSLSocketConnection *connection =
            new ThreadedSSLSocketConnection(pair[0], server, ThreadedSSLSocketConnection::Sessions(), nullptr);

        ReadWindow window;
        BIO_set_callback_arg(bio, reinterpret_cast<char *>(&window));
        BIO_set_callback_ex(bio, holdReads);

        REQUIRE(SSL_write(client, "x", 1) == 1);
        std::thread reader([connection] { connection->read(); });
        while (!window.inRead)
        {
            std::this_thread::yield();
        }

        // The reader is inside SSL_read now, and will be for a while.
        connection->disconnect();
        reader.join();
        CHECK_FALSE(window.overlapped);

        BIO_set_callback_ex(bio, nullptr);
        delete connection;
        SSL_free(server);
        SSL_free(client);
        ::close(pair[1]);
        SSL_CTX_free(clientCtx);
        SSL_CTX_free(serverCtx);
    }

    SECTION("readWorksOnADescriptorAtOrAboveFdSetsize")
    {
        // The threaded TLS connection waits on its socket with poll(), like the other
        // transports, so a descriptor of FD_SETSIZE (1024) or more is served normally. Put the
        // connection's socket at a descriptor >= 1024 and drive one read through it.
        //
        // The overrun itself goes unseen: with the fd_set code restored this read still
        // works, AddressSanitizer included (verified 2026-10-04; the overrun lands inside
        // the connection object, which ASan does not instrument). So the section also
        // counts select() calls, through the select() defined at the top of this file,
        // and requires none (#130).
        rlimit limit{};
        REQUIRE(::getrlimit(RLIMIT_NOFILE, &limit) == 0);
        if (limit.rlim_cur <= FD_SETSIZE)
        {
            rlimit raised = limit;
            raised.rlim_cur = std::min<rlim_t>(limit.rlim_max, FD_SETSIZE + 16);
            if (::setrlimit(RLIMIT_NOFILE, &raised) != 0 || raised.rlim_cur <= FD_SETSIZE)
            {
                SKIP("cannot raise RLIMIT_NOFILE above FD_SETSIZE");
            }
        }

        SSL_CTX *serverCtx = SSL_CTX_new(TLS_server_method());
        REQUIRE(SSL_CTX_use_certificate_file(serverCtx, certPath("127_0_0_1_server.crt").c_str(), SSL_FILETYPE_PEM) ==
                1);
        REQUIRE(SSL_CTX_use_PrivateKey_file(serverCtx, certPath("127_0_0_1_server.key").c_str(), SSL_FILETYPE_PEM) ==
                1);
        SSL_CTX *clientCtx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(clientCtx, SSL_VERIFY_NONE, nullptr);

        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);

        // Move the server side to the lowest free descriptor >= FD_SETSIZE.
        const int high = ::fcntl(pair[0], F_DUPFD, FD_SETSIZE);
        REQUIRE(high >= FD_SETSIZE);
        ::close(pair[0]);

        SSL *server = SSL_new(serverCtx);
        BIO *bio = BIO_new_socket(high, BIO_CLOSE);
        SSL_set_bio(server, bio, bio);
        SSL *client = SSL_new(clientCtx);
        SSL_set_fd(client, pair[1]);

        int accepted = 0;
        std::thread handshake([server, &accepted] { accepted = SSL_accept(server); });
        REQUIRE(SSL_connect(client) == 1);
        handshake.join();
        REQUIRE(accepted == 1);

        ThreadedSSLSocketConnection *connection =
            new ThreadedSSLSocketConnection(high, server, ThreadedSSLSocketConnection::Sessions(), nullptr);

        REQUIRE(SSL_write(client, "x", 1) == 1);
        const int selectsBefore = selectCalls;
        std::atomic<bool> done{false};
        std::thread reader(
            [connection, &done]
            {
                connection->read();
                done = true;
            });
        reader.join();
        CHECK(done.load());
        // The read waited without select(), whose fd_set this descriptor would
        // overrun. This is what fails if the fd_set path comes back (#130).
        CHECK(selectCalls == selectsBefore);

        delete connection;
        SSL_free(server);
        SSL_free(client);
        ::close(pair[1]);
        SSL_CTX_free(clientCtx);
        SSL_CTX_free(serverCtx);
        ::setrlimit(RLIMIT_NOFILE, &limit);
    }
#endif
}

// block() on a thread, then stop() the instant block() has started (m_stop = false): the stop can land while
// block() is between there and onInitialize binding the listeners, where onStop() runs before they exist. A
// threaded acceptor must not then leave a listener bound with nothing to close it -- isStopped() is true, so no
// later stop() reaches it and the port stays bound until exit (#211); the plain reactor must not close or use a
// half-built or freed server (#212). Looped with a varied gap so the stop lands across those windows, no descriptor
// left open. The SECTION instantiates it for each transport (the SSL reactor's onStop is empty, so it never raced).
template <class Acc> void stopRightAfterBlockClosesEveryListener(const std::string &extraConfig)
{
    NullApplication application;
    MemoryStoreFactory factory;
    const std::size_t before = openDescriptors();
    for (int round = 0; round < 30; ++round)
    {
        const int port = freePort();
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=acceptor\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n"
               << extraConfig
               << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=BLKINIT\nTargetCompID=TW\nSocketAcceptPort=" << port
               << "\n";
        SessionSettings settings(config);
        {
            Acc acceptor(application, factory, settings);
            std::thread blocker(
                [&acceptor]()
                {
                    try
                    {
                        acceptor.block();
                    }
                    catch (...)
                    {
                    }
                });
            while (acceptor.isStopped()) // block() has set m_stop = false but may not have bound yet
            {
                std::this_thread::yield();
            }
            // Vary where stop() lands across rounds -- at once (before the bind), during it, and after -- so the run
            // reaches a stop that races onInitialize's build, not only the harmless pre-build window (#211, #212).
            std::this_thread::sleep_for(std::chrono::microseconds(round * 3));
            acceptor.stop(true);
            blocker.join();
        }
        int probe = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        INFO("round " << round << ", port " << port);
        CHECK(::bind(probe, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
        ::close(probe);
    }
    CHECK(openDescriptors() == before);
}

TEST_CASE("ThreadedTransportStopTests")
{
    SECTION("stopRightAfterBlockClosesEveryListener")
    {
        stopRightAfterBlockClosesEveryListener<SocketAcceptor>("");
        stopRightAfterBlockClosesEveryListener<ThreadedSocketAcceptor>("");
#if (HAVE_SSL > 0)
        const std::string ssl = "ServerCertificateFile=" + certPath("127_0_0_1_server.crt") + "\n" +
                                "ServerCertificateKeyFile=" + certPath("127_0_0_1_server.key") + "\n";
        stopRightAfterBlockClosesEveryListener<SSLSocketAcceptor>(ssl);
        stopRightAfterBlockClosesEveryListener<ThreadedSSLSocketAcceptor>(ssl);
#endif
    }

    SECTION("stopWithALiveConnectionIsPromptAndLeavesNoDescriptorOpen")
    {
        // onStop shuts every socket down to wake its thread, joins the threads,
        // and only then closes the sockets. A socket it forgot would show up here
        // as a descriptor left open; the double close this replaced cannot be
        // seen from inside the process -- strace showed it.
        const int port = freePort();
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
               << "\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n"
               << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=THREADEDSTOP\nTargetCompID=TW\n";
        SessionSettings settings(config);
        NullApplication application;
        MemoryStoreFactory factory;

        const std::size_t before = openDescriptors();
        {
            ThreadedSocketAcceptor acceptor(application, factory, settings);
            acceptor.start();
            const int client = connectTo(port);
            REQUIRE(client >= 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));

            const auto start = std::chrono::steady_clock::now();
            acceptor.stop();
            CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
            ::close(client);
        }
        CHECK(openDescriptors() == before);
    }

    // start() makes the accept threads on a thread of its own, so a stop() right after
    // it can reach onStop before they exist. One made after onStop took the threads to
    // join was never joined -- it outlived the acceptor, a use after free under ASan --
    // and its listener was never closed, so the port stayed bound (#113).
    SECTION("stopRightAfterStartJoinsEveryThreadAndClosesEveryListener")
    {
        NullApplication application;
        MemoryStoreFactory factory;
        auto run = [&](bool ssl)
        {
            const std::size_t before = openDescriptors();
            for (int round = 0; round < 20; ++round)
            {
                std::vector<int> ports;
                std::stringstream config;
                config << "[DEFAULT]\nConnectionType=acceptor\nStartTime=00:00:00\nEndTime=00:00:00\n"
                       << "UseDataDictionary=N\n";
#if (HAVE_SSL > 0)
                config << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
                       << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n";
#endif
                for (int session = 0; session < 4; ++session)
                {
                    ports.push_back(freePort());
                    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RESTOP" << session
                           << "\nTargetCompID=TW\nSocketAcceptPort=" << ports.back() << "\n";
                }
                SessionSettings settings(config);
                {
                    std::unique_ptr<Acceptor> acceptor;
#if (HAVE_SSL > 0)
                    if (ssl)
                    {
                        acceptor = std::make_unique<ThreadedSSLSocketAcceptor>(application, factory, settings);
                    }
#endif
                    if (!acceptor)
                    {
                        acceptor = std::make_unique<ThreadedSocketAcceptor>(application, factory, settings);
                    }
                    acceptor->start();
                    acceptor->stop(true);
                }
                for (int port : ports)
                {
                    int probe = ::socket(AF_INET, SOCK_STREAM, 0);
                    sockaddr_in address{};
                    address.sin_family = AF_INET;
                    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    address.sin_port = htons(port);
                    INFO("round " << round << ", port " << port);
                    CHECK(::bind(probe, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
                    ::close(probe);
                }
            }
            CHECK(openDescriptors() == before);
        };
        run(false);
#if (HAVE_SSL > 0)
        run(true);
#endif
    }

    // onStop left every listener in m_sockets, so a restarted acceptor made an accept
    // thread on each old number too -- whatever had reused it -- and its next stop()
    // closed that descriptor (#113).
    SECTION("restartLeavesDescriptorsOpenedSinceTheLastStopAlone")
    {
        const int port = freePort();
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
               << "\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n"
               << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RESTART\nTargetCompID=TW\n";
        SessionSettings settings(config);
        NullApplication application;
        MemoryStoreFactory factory;
        ThreadedSocketAcceptor acceptor(application, factory, settings);
        auto listening = [port]
        {
            const int client = connectTo(port);
            if (client < 0)
            {
                return false;
            }
            ::close(client);
            return true;
        };

        acceptor.start();
        REQUIRE(listening());
        // The kernel queues a connection before the accept thread exists; give it time to
        // start, so this stop() is not the early one the section above covers.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        acceptor.stop(true);

        // Take the lowest free numbers, the stopped listener's among them.
        std::vector<int> held;
        for (int i = 0; i < 16; ++i)
        {
            held.push_back(::open("/dev/null", O_RDONLY));
        }
        acceptor.start();
        REQUIRE(listening());
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        acceptor.stop(true);

        for (int fd : held)
        {
            INFO("descriptor " << fd);
            CHECK(isOpen(fd));
            ::close(fd);
        }
    }

    // ThreadedSocketInitiator::onStart checked for a stop before taking m_mutex to
    // connect, so a stop() in between let it make a connection thread onStop never
    // joined, which outlived the initiator (#113). That window is too narrow for this
    // loop to hit -- pausing the start thread in it under gdb showed the use after free
    // -- so this only checks start and stop leave nothing behind. Nothing listens here,
    // so no session logs on and no message memory is recycled across threads, which
    // TSan with the TBB allocator would misreport.
    SECTION("initiatorStopRightAfterStartLeavesNoDescriptorOpen")
    {
        const int port = freePort();
        NullApplication application;
        MemoryStoreFactory factory;
        const std::size_t before = openDescriptors();
        for (int round = 0; round < 20; ++round)
        {
            std::stringstream config;
            config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
                   << "\nReconnectInterval=1\nHeartBtInt=30\nNonStopSession=Y\n"
                   << "UseDataDictionary=N\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=ISTOP\n";
            SessionSettings settings(config);
            ThreadedSocketInitiator initiator(application, factory, settings);
            initiator.start();
            initiator.stop(true);
        }
        CHECK(openDescriptors() == before);
    }
}

namespace
{
// Send every byte of a buffer, looping past short writes.
bool sendAll(int fd, const std::string &bytes)
{
    size_t sent = 0;
    while (sent < bytes.size())
    {
        ssize_t n = ::send(fd, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
        if (n <= 0)
        {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}
} // namespace

TEST_CASE("ThreadedTransportParserCapTests")
{
    SECTION("anOversizedStreamDropsOnlyItsConnection")
    {
        // A peer that sends more than Parser::MAX_MESSAGE_SIZE without completing a
        // message makes addToStream throw MessageParseError. The connection's read
        // loop must catch it and drop just this connection; left uncaught it reaches
        // the thread entry and terminates the whole process, every session with it.
        // Unfixed, this section aborts the ut binary (exit 134) rather than failing a
        // CHECK; fixed, the acceptor keeps serving and stop() stays prompt.
        const int port = freePort();
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
               << "\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n"
               << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=THREADEDCAP\nTargetCompID=TW\n";
        SessionSettings settings(config);
        NullApplication application;
        MemoryStoreFactory factory;

        const std::size_t before = openDescriptors();
        {
            ThreadedSocketAcceptor acceptor(application, factory, settings);
            acceptor.start();

            const int flooder = connectTo(port);
            REQUIRE(flooder >= 0);
            // A header declaring a body far larger than the stream will ever hold, so
            // the parser keeps buffering and never frames a message, then filler to
            // carry the buffer past the 8 MB cap.
            std::string flood = "8=FIX.4.2\0019=99999999\001";
            flood.append(9 * 1024 * 1024, 'A');
            sendAll(flooder, flood);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            ::close(flooder);

            // The process is still alive: a second peer can connect and the acceptor
            // stops promptly.
            const int survivor = connectTo(port);
            CHECK(survivor >= 0);
            if (survivor >= 0)
            {
                ::close(survivor);
            }

            const auto start = std::chrono::steady_clock::now();
            acceptor.stop();
            CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
        }
        CHECK(openDescriptors() == before);
    }
}

namespace
{
SessionSettings deadlineSettings(int port, const std::string &sender)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=Y\nDataDictionary=" << TestSettings::pathForSpec("FIX42") << "\n"
#if (HAVE_SSL > 0)
           << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
           << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
#endif
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << sender << "\nTargetCompID=TW\n";
    return SessionSettings(config);
}

// A well-framed Logon that binds the session but fails its dictionary check --
// it carries a field a Logon does not define -- so the session is not logged on.
std::string rejectedFirstMessage(const std::string &target)
{
    Message message;
    message.getHeader().setField(BeginString("FIX.4.2"));
    message.getHeader().setField(MsgType("A"));
    message.setField(EncryptMethod(0));
    message.setField(HeartBtInt(30));
    message.setField(Symbol("IBM"));
    message.getHeader().setField(SenderCompID("TW"));
    message.getHeader().setField(TargetCompID(target));
    message.getHeader().setField(MsgSeqNum(1));
    message.getHeader().setField(SendingTime(UtcTimeStamp::now()));
    return message.toString();
}

// True once the peer has closed the connection. Drains whatever is readable
// first -- rejects, or a TLS peer's records -- so they do not hide the close.
bool closedByPeer(int fd)
{
    while (true)
    {
        struct pollfd pfd = {fd, POLLIN, 0};
        if (::poll(&pfd, 1, 0) <= 0)
        {
            return false;
        }
        char bytes[4096];
        const ssize_t n = ::recv(fd, bytes, sizeof(bytes), MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
        {
            return true;
        }
        if (n < 0)
        {
            return (pfd.revents & (POLLHUP | POLLERR)) != 0;
        }
    }
}

#if (HAVE_SSL > 0)
// A client that completes its TLS handshake and then sends `bytes`; the
// connection is the caller's to close, the SSL object the caller's to free.
SSL *tlsClientSending(int fd, SSL_CTX *ctx, const std::string &bytes)
{
    SSL *ssl = SSL_new(ctx);
    SSL_set_fd(ssl, fd);
    if (SSL_connect(ssl) != 1 || SSL_write(ssl, bytes.data(), static_cast<int>(bytes.size())) <= 0)
    {
        SSL_free(ssl);
        return nullptr;
    }
    return ssl;
}
#endif
} // namespace

TEST_CASE("SetupDeadlineTests")
{
    SECTION("aConnectionThatDoesNotLogOnIsDroppedOnEveryAcceptor")
    {
        // An accepted connection that sends nothing is dropped once its ten seconds to
        // log on have run out. One whose Logon its session cannot use is dropped at
        // once (#71). One wait covers every acceptor, so this costs ~12 s once.
        NullApplication application;
        MemoryStoreFactory factory;

        const int threadedPort = freePort();
        ThreadedSocketAcceptor threaded(application, factory, deadlineSettings(threadedPort, "DEADLINE1"));
        threaded.start();
        const int reactorPort = freePort();
        SocketAcceptor reactor(application, factory, deadlineSettings(reactorPort, "DEADLINE2"));
        reactor.start();

        struct Client
        {
            int fd;
            bool sentLogon;
        };
        std::vector<Client> clients;
        const int threadedBound = connectTo(threadedPort);
        REQUIRE(threadedBound >= 0);
        REQUIRE(sendAll(threadedBound, rejectedFirstMessage("DEADLINE1")));
        clients.push_back({threadedBound, true});
        const int threadedSilent = connectTo(threadedPort);
        REQUIRE(threadedSilent >= 0);
        clients.push_back({threadedSilent, false});
        const int reactorBound = connectTo(reactorPort);
        REQUIRE(reactorBound >= 0);
        REQUIRE(sendAll(reactorBound, rejectedFirstMessage("DEADLINE2")));
        clients.push_back({reactorBound, true});

#if (HAVE_SSL > 0)
        SSL_CTX *clientCtx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(clientCtx, SSL_VERIFY_NONE, nullptr);
        std::vector<SSL *> sessions;

        const int tlsPort = freePort();
        ThreadedSSLSocketAcceptor tls(application, factory, deadlineSettings(tlsPort, "DEADLINE3"));
        tls.start();
        const int tlsSilent = connectTo(tlsPort); // never starts its handshake
        REQUIRE(tlsSilent >= 0);
        clients.push_back({tlsSilent, false});
        // #71 over TLS: the handshake completes, and the session cannot use the Logon.
        const int tlsBound = connectTo(tlsPort);
        REQUIRE(tlsBound >= 0);
        sessions.push_back(tlsClientSending(tlsBound, clientCtx, rejectedFirstMessage("DEADLINE3")));
        REQUIRE(sessions.back() != nullptr);
        clients.push_back({tlsBound, true});

        // The reactor's TLS acceptor, which no deadline test covered (#131).
        const int tlsReactorPort = freePort();
        SSLSocketAcceptor tlsReactor(application, factory, deadlineSettings(tlsReactorPort, "DEADLINE4"));
        tlsReactor.start();
        const int tlsReactorSilent = connectTo(tlsReactorPort);
        REQUIRE(tlsReactorSilent >= 0);
        clients.push_back({tlsReactorSilent, false});
        const int tlsReactorBound = connectTo(tlsReactorPort);
        REQUIRE(tlsReactorBound >= 0);
        sessions.push_back(tlsClientSending(tlsReactorBound, clientCtx, rejectedFirstMessage("DEADLINE4")));
        REQUIRE(sessions.back() != nullptr);
        clients.push_back({tlsReactorBound, true});
#endif

        std::this_thread::sleep_for(std::chrono::seconds(3));
        for (std::size_t i = 0; i < clients.size(); ++i)
        {
            INFO("client " << i);
            CHECK(closedByPeer(clients[i].fd) == clients[i].sentLogon); // well inside the deadline
        }

        const auto start = std::chrono::steady_clock::now();
        std::vector<bool> closed(clients.size(), false);
        while (std::chrono::steady_clock::now() - start < std::chrono::seconds(12) &&
               std::count(closed.begin(), closed.end(), false) > 0)
        {
            for (std::size_t i = 0; i < clients.size(); ++i)
            {
                closed[i] = closed[i] || closedByPeer(clients[i].fd);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        for (std::size_t i = 0; i < clients.size(); ++i)
        {
            INFO("client " << i);
            CHECK(closed[i]);
            ::close(clients[i].fd);
        }

#if (HAVE_SSL > 0)
        for (SSL *session : sessions)
        {
            SSL_free(session);
        }
        SSL_CTX_free(clientCtx);
        tlsReactor.stop();
        tls.stop();
#endif
        reactor.stop();
        threaded.stop();
    }
}

namespace
{
SessionSettings limitSettings(int port, const std::string &sender, const std::string &maxPending)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nMaxPendingConnections=" << maxPending << "\n"
#if (HAVE_SSL > 0)
           << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
           << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
#endif
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << sender << "\nTargetCompID=TW\n";
    return SessionSettings(config);
}

std::string logonTo(const std::string &target)
{
    Message message;
    message.getHeader().setField(BeginString("FIX.4.2"));
    message.getHeader().setField(MsgType("A"));
    message.getHeader().setField(SenderCompID("TW"));
    message.getHeader().setField(TargetCompID(target));
    message.getHeader().setField(MsgSeqNum(1));
    message.getHeader().setField(SendingTime(UtcTimeStamp::now()));
    message.setField(EncryptMethod(0));
    message.setField(HeartBtInt(30));
    message.setField(ResetSeqNumFlag(true));
    return message.toString();
}

// Polls a condition until it holds or the deadline passes. The tests below wait on state another
// thread sets -- a session's logon, a released slot -- rather than assume it is set at once.
template <typename Predicate> bool waitUntil(Predicate predicate, std::chrono::milliseconds limit)
{
    const auto start = std::chrono::steady_clock::now();
    while (!predicate())
    {
        if (std::chrono::steady_clock::now() - start > limit)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

// Stops an acceptor when the scope ends, so a failed REQUIRE cannot leave its threads running
// against a destroyed acceptor. stop() on a stopped acceptor does nothing.
struct StopOnExit
{
    Acceptor &acceptor;
    ~StopOnExit() { acceptor.stop(true); }
};

// True if the peer closes the connection within the given time.
bool closesWithin(int fd, std::chrono::milliseconds limit)
{
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < limit)
    {
        if (closedByPeer(fd))
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

// Exercises one acceptor started with MaxPendingConnections=2. A Logon is sent
// only when the transport can carry one without TLS.
void checkPendingLimit(Acceptor &acceptor, int port, const std::string &sender, bool canLogOn)
{
    INFO("acceptor for " << sender);
    std::vector<int> open;
    if (canLogOn)
    {
        // A logged-on session does not count against the limit.
        const int loggedOn = connectTo(port);
        REQUIRE(loggedOn >= 0);
        REQUIRE(sendAll(loggedOn, logonTo(sender)));
        char reply[512];
        CHECK(::recv(loggedOn, reply, sizeof(reply), 0) > 0); // the Logon reply
        open.push_back(loggedOn);
        // The reply goes out before the session records it sent, and a threaded acceptor gives
        // the connection's slot back on that connection's thread just after: wait for both, or
        // under load the logged-on connection still counts and the second below is refused.
        const SessionID id(BeginString("FIX.4.2"), SenderCompID(sender), TargetCompID("TW"));
        CHECK(waitUntil(
            [&]
            {
                Session *session = acceptor.getSession(id);
                return session && session->isLoggedOn();
            },
            std::chrono::milliseconds(5000)));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    const int first = connectTo(port);
    const int second = connectTo(port);
    REQUIRE(first >= 0);
    REQUIRE(second >= 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    const int third = connectTo(port);
    REQUIRE(third >= 0);
    CHECK(closesWithin(third, std::chrono::milliseconds(2000))); // refused: two already waiting
    ::close(third);
    CHECK_FALSE(closedByPeer(first));
    CHECK_FALSE(closedByPeer(second));
    for (const int fd : open)
    {
        CHECK_FALSE(closedByPeer(fd));
    }

    // One waiting connection leaves, and its place is free again.
    ::close(first);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const int fourth = connectTo(port);
    REQUIRE(fourth >= 0);
    CHECK_FALSE(closesWithin(fourth, std::chrono::milliseconds(1000)));

    ::close(second);
    ::close(fourth);
    for (const int fd : open)
    {
        ::close(fd);
    }
}
} // namespace

TEST_CASE("PendingConnectionLimitTests")
{
    SECTION("eachAcceptorRefusesConnectionsBeyondTheLimitOfThoseWaitingToLogOn")
    {
        NullApplication application;
        MemoryStoreFactory factory;

        const int threadedPort = freePort();
        ThreadedSocketAcceptor threaded(application, factory, limitSettings(threadedPort, "LIMIT1", "2"));
        threaded.start();
        {
            StopOnExit stop{threaded};
            checkPendingLimit(threaded, threadedPort, "LIMIT1", true);
        }

        const int reactorPort = freePort();
        SocketAcceptor reactor(application, factory, limitSettings(reactorPort, "LIMIT2", "2"));
        reactor.start();
        {
            StopOnExit stop{reactor};
            checkPendingLimit(reactor, reactorPort, "LIMIT2", true);
        }

#if (HAVE_SSL > 0)
        // No TLS client here, so these hold connections in their handshake.
        const int tlsThreadedPort = freePort();
        ThreadedSSLSocketAcceptor tlsThreaded(application, factory, limitSettings(tlsThreadedPort, "LIMIT3", "2"));
        tlsThreaded.start();
        {
            StopOnExit stop{tlsThreaded};
            checkPendingLimit(tlsThreaded, tlsThreadedPort, "LIMIT3", false);
        }

        const int tlsReactorPort = freePort();
        SSLSocketAcceptor tlsReactor(application, factory, limitSettings(tlsReactorPort, "LIMIT4", "2"));
        tlsReactor.start();
        {
            StopOnExit stop{tlsReactor};
            checkPendingLimit(tlsReactor, tlsReactorPort, "LIMIT4", false);
        }
#endif
    }

    SECTION("aNegativeLimitIsAConfigurationError")
    {
        NullApplication application;
        MemoryStoreFactory factory;
        CHECK_THROWS_AS(ThreadedSocketAcceptor(application, factory, limitSettings(freePort(), "LIMIT5", "-1")),
                        ConfigError);
    }
}

namespace
{
void ignoreSignal(int) {}
} // namespace

TEST_CASE("ThreadedSendTests")
{
    SECTION("aShortSendResumesWithTheRemainingBytes")
    {
        // send() on a blocking socket returns a short count when a signal interrupts it after part of
        // the message has gone. The rest must follow -- exactly the rest, not the whole length again
        // from the advanced position, which reads past the message and puts those bytes on the wire.
        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        const int small = 4096;
        ::setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
        ::setsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));

        struct sigaction action{};
        struct sigaction previous{};
        action.sa_handler = ignoreSignal; // no SA_RESTART: an interrupted send() returns
        ::sigemptyset(&action.sa_mask);
        REQUIRE(::sigaction(SIGUSR1, &action, &previous) == 0);

        NullApplication application;
        MemoryStoreFactory factory;
        const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("SHORTSEND"), TargetCompID("TW"));
        DataDictionaryProvider provider;
        TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
        {
            Session session([] { return UtcTimeStamp::now(); }, application, factory, sessionID, provider, always, 30,
                            nullptr);
            session.setIsNonStopSession(true); // always on: don't reset at the 00:00-UTC rollover (#218)
            ThreadedSocketConnection connection(sessionID, pair[0], "", 0, nullptr);

            Message logout;
            logout.getHeader().setField(MsgType(MsgType_Logout));
            logout.setField(Text(std::string(1024 * 1024, 'T'))); // far larger than the socket buffers

            std::atomic<bool> sent{false};
            std::thread sender(
                [&]
                {
                    session.send(logout);
                    sent = true;
                });

            // Drain on its own thread, slowly at first so the sender blocks with the buffers full,
            // until the sender has finished and nothing more arrives.
            std::string received;
            std::thread reader(
                [&]
                {
                    char buffer[65536];
                    for (;;)
                    {
                        struct pollfd pfd = {pair[1], POLLIN, 0};
                        if (::poll(&pfd, 1, 200) <= 0)
                        {
                            if (sent)
                            {
                                return;
                            }
                            continue;
                        }
                        const ssize_t n =
                            ::recv(pair[1], buffer, received.size() < 64 * 1024 ? 512 : sizeof(buffer), 0);
                        if (n <= 0)
                        {
                            return;
                        }
                        received.append(buffer, static_cast<size_t>(n));
                        if (received.size() < 64 * 1024)
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                    }
                });

            // Interrupt the blocked sender mid-message, a few times.
            for (int round = 0; round < 5 && !sent; ++round)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                ::pthread_kill(sender.native_handle(), SIGUSR1);
            }
            sender.join();
            reader.join();

            // Exactly one well-framed message, and nothing after it.
            Parser parser;
            parser.addToStream(received);
            std::string message;
            REQUIRE(parser.readFixMessage(message));
            CHECK(message.size() == received.size());
            CHECK_NOTHROW(Message(message, true)); // BodyLength and CheckSum match the bytes
        }
        ::sigaction(SIGUSR1, &previous, nullptr);
        ::close(pair[0]);
        ::close(pair[1]);
    }

    SECTION("aShortQueuedWriteResumesWithTheRemainingBytes")
    {
        // The same with SocketQueuedWrites=Y, where the connection's thread writes without blocking: a
        // write a signal interrupts, or the socket fills, must resume where it stopped.
        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        const int small = 4096;
        ::setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
        ::setsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));

        struct sigaction action{};
        struct sigaction previous{};
        action.sa_handler = ignoreSignal; // no SA_RESTART: an interrupted send() returns
        ::sigemptyset(&action.sa_mask);
        REQUIRE(::sigaction(SIGUSR1, &action, &previous) == 0);

        NullApplication application;
        MemoryStoreFactory factory;
        const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("SHORTSEND"), TargetCompID("TW"));
        DataDictionaryProvider provider;
        TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
        {
            Session session([] { return UtcTimeStamp::now(); }, application, factory, sessionID, provider, always, 30,
                            nullptr);
            session.setIsNonStopSession(true); // always on: don't reset at the 00:00-UTC rollover (#218)
            ThreadedSocketConnection connection(sessionID, pair[0], "", 0, nullptr, "", 0,
                                                true); // SocketQueuedWrites=Y

            Message logout;
            logout.getHeader().setField(MsgType(MsgType_Logout));
            logout.setField(Text(std::string(1024 * 1024, 'T'))); // far larger than the socket buffers

            // With SocketQueuedWrites=Y the connection's own thread writes what send() queues (#166), so run
            // it as the transports do, and interrupt it mid-write; the write must resume with exactly the
            // remaining bytes.
            std::atomic<bool> done{false};
            connection.startQueuedWrites();
            std::thread writer(
                [&]
                {
                    while (!done && connection.read())
                    {
                    }
                });
            session.send(logout);

            // Drain slowly at first so the writer finds the buffers full, until one whole message is in.
            std::string received;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            char buffer[65536];
            int round = 0;
            for (;;)
            {
                Parser probe;
                probe.addToStream(received);
                std::string whole;
                if (probe.readFixMessage(whole) || std::chrono::steady_clock::now() > deadline)
                {
                    break;
                }
                struct pollfd pfd = {pair[1], POLLIN, 0};
                if (::poll(&pfd, 1, 50) <= 0)
                {
                    continue;
                }
                const ssize_t n = ::recv(pair[1], buffer, received.size() < 64 * 1024 ? 512 : sizeof(buffer), 0);
                if (n <= 0)
                {
                    break;
                }
                received.append(buffer, static_cast<size_t>(n));
                if (received.size() < 64 * 1024)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    if (round++ < 5)
                    {
                        ::pthread_kill(writer.native_handle(), SIGUSR1);
                    }
                }
            }
            // Nothing more may follow the one message.
            struct pollfd pfd = {pair[1], POLLIN, 0};
            if (::poll(&pfd, 1, 200) > 0)
            {
                const ssize_t n = ::recv(pair[1], buffer, sizeof(buffer), MSG_DONTWAIT);
                if (n > 0)
                {
                    received.append(buffer, static_cast<size_t>(n));
                }
            }
            done = true;
            writer.join();

            // The Logout arrives whole and well framed, and every byte after it belongs to another whole
            // message (the session's own timer may send a Logon meanwhile): a resumed write that repeated or
            // skipped bytes would leave a malformed tail.
            Parser parser;
            parser.addToStream(received);
            std::string message;
            REQUIRE(parser.readFixMessage(message));
            CHECK(message.find("\00135=5\001") != std::string::npos);
            CHECK(message.size() > 1024 * 1024);
            CHECK_NOTHROW(Message(message, true)); // BodyLength and CheckSum match the bytes
            std::size_t framed = message.size();
            while (parser.readFixMessage(message))
            {
                CHECK_NOTHROW(Message(message, true));
                framed += message.size();
            }
            CHECK(framed == received.size());
        }
        ::sigaction(SIGUSR1, &previous, nullptr);
        ::close(pair[0]);
        ::close(pair[1]);
    }
}

TEST_CASE("ReactorTeardownTests")
{
    SECTION("stopDisconnectsSessionsWhosePeerIgnoresTheLogout")
    {
        // A peer that stays logged on through stop()'s logout wait still has its connection open
        // when the reactor deletes its server and monitor. stop() must disconnect that session
        // through the normal path: left holding the connection as its responder, the session still
        // reports logged on, and a send from another thread reaches the deleted monitor (#49).
        NullApplication application;
        MemoryStoreFactory factory;
        const int port = freePort();
        // LogoutTimeout longer than the reactor's five-second wait after stop(): with the default
        // of two seconds the session gives up on the Logout and disconnects itself in time.
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
               << "\nNonStopSession=Y\nUseDataDictionary=N\nLogoutTimeout=10\n"
               << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TEARDOWN\nTargetCompID=TW\n";
        SessionSettings settings(config);
        SocketAcceptor acceptor(application, factory, settings);
        acceptor.start();

        const int peer = connectTo(port);
        REQUIRE(peer >= 0);
        REQUIRE(sendAll(peer, logonTo("TEARDOWN")));
        char reply[512];
        const ssize_t got = ::recv(peer, reply, sizeof(reply), 0);
        REQUIRE(got > 0); // the Logon reply
        INFO("reply: " << std::string(reply, static_cast<size_t>(got)));
        const SessionID id(BeginString("FIX.4.2"), SenderCompID("TEARDOWN"), TargetCompID("TW"));
        StopOnExit stop{acceptor};
        Session *session = acceptor.getSession(id);
        REQUIRE(session != nullptr);
        // The reply goes out before the session records its Logon as sent.
        REQUIRE(waitUntil([&] { return session->isLoggedOn(); }, std::chrono::milliseconds(5000)));

        acceptor.stop(true); // the peer never answers the Logout

        CHECK_FALSE(session->isLoggedOn());
        // A Logout is sent whatever the session's state, so this reaches the responder if the
        // session still has one: the connection, whose monitor stop() deleted. A plain build only
        // reads the freed monitor; under AddressSanitizer it is a reported use-after-free.
        Message logout;
        logout.getHeader().setField(MsgType(MsgType_Logout));
        session->send(logout);

        ::close(peer);
    }
}

// SocketAcceptPort was truncated to short, so 70000 listened on 4464 without a word (#99); 0 still means any. The SSL
// acceptors share the check but also validate certificates in onConfigure, so a ConfigError from
// them here would not show which check fired.
TEST_CASE("AcceptPortRangeTests")
{
    auto settingsFor = [](const std::string &port)
    {
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
               << "\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n"
               << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=PORTRANGE\nTargetCompID=TW\n";
        return SessionSettings(config);
    };
    NullApplication application;
    MemoryStoreFactory factory;

    for (const std::string port : {"70000", "65536", "-1"})
    {
        INFO("SocketAcceptPort=" << port);
        SessionSettings settings = settingsFor(port);
        {
            SocketAcceptor acceptor(application, factory, settings);
            CHECK_THROWS_AS(acceptor.start(), ConfigError);
        }
        {
            ThreadedSocketAcceptor acceptor(application, factory, settings);
            CHECK_THROWS_AS(acceptor.start(), ConfigError);
        }
    }

    // 0 lets the kernel choose a port, which the tests rely on.
    SessionSettings any = settingsFor("0");
    ThreadedSocketAcceptor acceptor(application, factory, any);
    CHECK_NOTHROW(acceptor.start());
    acceptor.stop();
}

namespace
{
// The next acceptFailures calls to accept() in this process fail with EMFILE,
// through the accept() defined at the top of this file. Starving the process
// of descriptors instead also starves the sanitizers' runtimes of them.
template <typename AcceptorType> void checkAcceptFailureIsSurvived(const std::string &sender, bool tls)
{
    NullApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, deadlineSettings(port, sender));
    StopOnExit stopOnExit{acceptor};
    acceptFailures = 2; // its accept thread's first two calls; it backs off a second after each
    acceptor.start();

    const int client = connectTo(port);
    REQUIRE(client >= 0);

#if (HAVE_SSL > 0)
    SSL_CTX *ctx = nullptr;
    SSL *ssl = nullptr;
    if (tls)
    {
        ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
        ssl = tlsClientSending(client, ctx, logonTo(sender));
        CHECK(ssl != nullptr);
    }
    else
#endif
    {
        (void)tls;
        CHECK(sendAll(client, logonTo(sender)));
    }

    // The acceptor kept listening through both failures, and serves the client.
    CHECK(waitUntil([&]() { return acceptor.isLoggedOn(); }, std::chrono::milliseconds(6000)));
    CHECK(acceptFailures == 0);
    acceptFailures = 0;

    acceptor.stop(true);
#if (HAVE_SSL > 0)
    if (ssl)
    {
        SSL_free(ssl);
    }
    if (ctx)
    {
        SSL_CTX_free(ctx);
    }
#endif
    ::close(client);
}
} // namespace

// A threaded acceptor keeps listening after a failed accept() (063a9e5b, #131);
// it used to end its accept thread at the first one.
TEST_CASE("AcceptFailureTests")
{
    SECTION("ThreadedSocketAcceptor") { checkAcceptFailureIsSurvived<ThreadedSocketAcceptor>("ACCEPTFAIL1", false); }
#if (HAVE_SSL > 0)
    SECTION("ThreadedSSLSocketAcceptor")
    {
        checkAcceptFailureIsSurvived<ThreadedSSLSocketAcceptor>("ACCEPTFAIL2", true);
    }
#endif
}

namespace
{
SessionSettings twoSessionSettings(int port, const std::string &first, const std::string &second)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\n"
#if (HAVE_SSL > 0)
           << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
           << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
#endif
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << first << "\nTargetCompID=TW\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << second << "\nTargetCompID=TW\n";
    return SessionSettings(config);
}

bool loggedOn(const std::string &acceptorCompID)
{
    Session *session = Session::lookupSession(SessionID("FIX.4.2", acceptorCompID, "TW"));
    return session && session->isLoggedOn();
}

// One client sends half its Logon and stops. The reactor must go on serving
// the others meanwhile; it used to read a first message in a loop of its own
// (98e23483, GHSA-4jw9).
template <typename AcceptorType>
void checkSlowFirstMessage(const std::string &slow, const std::string &prompt, bool tls)
{
    NullApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, twoSessionSettings(port, slow, prompt));
    StopOnExit stopOnExit{acceptor};
    acceptor.start();

    const std::string slowLogon = logonTo(slow);
    const std::string firstHalf = slowLogon.substr(0, slowLogon.size() / 2);
    const std::string secondHalf = slowLogon.substr(slowLogon.size() / 2);
    const int slowClient = connectTo(port);
    const int promptClient = connectTo(port);
    REQUIRE(slowClient >= 0);
    REQUIRE(promptClient >= 0);

#if (HAVE_SSL > 0)
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    SSL *slowSsl = nullptr;
    SSL *promptSsl = nullptr;
#endif
    // Timed from before the prompt client's handshake: a stalled reactor would
    // hold up the handshake too, not only the Logon.
    std::chrono::steady_clock::time_point start;
    if (tls)
    {
#if (HAVE_SSL > 0)
        slowSsl = tlsClientSending(slowClient, ctx, firstHalf);
        REQUIRE(slowSsl != nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the reactor has the half
        start = std::chrono::steady_clock::now();
        promptSsl = tlsClientSending(promptClient, ctx, logonTo(prompt));
        REQUIRE(promptSsl != nullptr);
#endif
    }
    else
    {
        REQUIRE(sendAll(slowClient, firstHalf));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        start = std::chrono::steady_clock::now();
        REQUIRE(sendAll(promptClient, logonTo(prompt)));
    }

    waitUntil([&]() { return loggedOn(prompt); }, std::chrono::milliseconds(5000));
    CHECK(loggedOn(prompt));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(2000));
    CHECK_FALSE(loggedOn(slow));

    if (tls)
    {
#if (HAVE_SSL > 0)
        CHECK(SSL_write(slowSsl, secondHalf.data(), static_cast<int>(secondHalf.size())) > 0);
#endif
    }
    else
    {
        CHECK(sendAll(slowClient, secondHalf));
    }
    CHECK(waitUntil([&]() { return loggedOn(slow); }, std::chrono::milliseconds(3000)));

    acceptor.stop(true);
#if (HAVE_SSL > 0)
    if (slowSsl)
    {
        SSL_free(slowSsl);
    }
    if (promptSsl)
    {
        SSL_free(promptSsl);
    }
    SSL_CTX_free(ctx);
#endif
    ::close(slowClient);
    ::close(promptClient);
}
} // namespace

TEST_CASE("SlowFirstMessageTests")
{
    SECTION("SocketAcceptor") { checkSlowFirstMessage<SocketAcceptor>("SLOW1", "PROMPT1", false); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketAcceptor") { checkSlowFirstMessage<SSLSocketAcceptor>("SLOW2", "PROMPT2", true); }
#endif
}

namespace
{
// Stops a threaded acceptor while its accept thread holds a connection it has
// just accepted. The thread spawned the connection after onStop() had taken its
// snapshot of the threads to join, so the connection's thread and socket
// outlived stop() (edacfa1e, #131).
template <typename AcceptorType> void checkConnectionAcceptedWhileStopping(const std::string &sender)
{
    NullApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    const std::size_t before = openDescriptors();
    {
        AcceptorType acceptor(application, factory, deadlineSettings(port, sender));
        StopOnExit stopOnExit{acceptor};
        acceptor.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        acceptDelayMilliseconds = 300;
        const int client = connectTo(port);
        REQUIRE(client >= 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the accept thread holds it
        acceptor.stop(true);
        acceptDelayMilliseconds = 0;
        ::close(client);

        // Nothing the acceptor made is left open: not its listener, not the
        // connection it accepted while stopping.
        CHECK(openDescriptors() == before);
    }
}
} // namespace

TEST_CASE("AcceptedWhileStoppingTests")
{
    SECTION("ThreadedSocketAcceptor") { checkConnectionAcceptedWhileStopping<ThreadedSocketAcceptor>("STOPPING1"); }
#if (HAVE_SSL > 0)
    SECTION("ThreadedSSLSocketAcceptor")
    {
        checkConnectionAcceptedWhileStopping<ThreadedSSLSocketAcceptor>("STOPPING2");
    }
#endif
}

namespace
{
int portOf(int fd, bool peer)
{
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    const int result = peer ? ::getpeername(fd, reinterpret_cast<sockaddr *>(&address), &length)
                            : ::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length);
    return (result == 0 && address.sin_family == AF_INET) ? ntohs(address.sin_port) : -1;
}

// This process's connected socket whose local port is localPort (or any, for -1) and whose peer port
// is peerPort, other than exclude: the engine's end of a connection the test made or accepted.
// The engine creates it on its own thread, so wait for it.
int findConnectedSocket(int localPort, int peerPort, int exclude)
{
    for (int attempt = 0; attempt < 150; ++attempt)
    {
        DIR *dir = ::opendir("/proc/self/fd");
        int found = -1;
        while (dirent *entry = ::readdir(dir))
        {
            const int fd = std::atoi(entry->d_name);
            if (entry->d_name[0] == '.' || fd == exclude || fd == ::dirfd(dir))
            {
                continue;
            }
            if (portOf(fd, true) == peerPort && (localPort < 0 || portOf(fd, false) == localPort))
            {
                found = fd;
            }
        }
        ::closedir(dir);
        if (found >= 0)
        {
            return found;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
}

struct SocketOptions
{
    bool noDelay;
    int sendBuffer;
    int receiveBuffer;
};

SocketOptions optionsOf(int fd)
{
    auto get = [fd](int level, int option)
    {
        int value = 0;
        socklen_t length = sizeof(value);
        ::getsockopt(fd, level, option, &value, &length);
        return value;
    };
    return {get(IPPROTO_TCP, TCP_NODELAY) != 0, get(SOL_SOCKET, SO_SNDBUF), get(SOL_SOCKET, SO_RCVBUF)};
}

std::string acceptorConfig(int port, const std::string &first, const std::string &second, int secondPort = 0)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=NODELAY1\nTargetCompID=TW\n"
           << first << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=NODELAY2\nTargetCompID=TW\n"
           << second;
    if (secondPort)
    {
        config << "SocketAcceptPort=" << secondPort << "\n";
    }
    return config.str();
}

template <typename Acceptor> SocketOptions acceptedSocketOptions(const std::string &sessionSetting)
{
    NullApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    std::stringstream config(acceptorConfig(port, sessionSetting, sessionSetting));
    SessionSettings settings(config);
    Acceptor acceptor(application, factory, settings);
    acceptor.start();
    const int client = connectTo(port);
    REQUIRE(client >= 0);
    const int accepted = findConnectedSocket(port, portOf(client, false), client);
    REQUIRE(accepted >= 0);
    const SocketOptions options = optionsOf(accepted);
    ::close(client);
    acceptor.stop();
    return options;
}

template <typename Initiator>
SocketOptions connectedSocketOptions(const std::string &defaultSetting, const std::string &sessionSetting)
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(listener, 4) == 0);
    const int port = portOf(listener, false);

    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
           << "\nReconnectInterval=1\nHeartBtInt=30\nNonStopSession=Y\n"
           << "UseDataDictionary=N\n"
           << defaultSetting << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=NODELAY\n"
           << sessionSetting;
    SessionSettings settings(config);
    NullApplication application;
    MemoryStoreFactory factory;
    Initiator initiator(application, factory, settings);
    initiator.start();
    const int connected = findConnectedSocket(-1, port, listener);
    REQUIRE(connected >= 0);
    const SocketOptions options = optionsOf(connected);
    initiator.stop(true);
    ::close(listener);
    return options;
}
} // namespace

// SocketNodelay defaulted to N, so Nagle's algorithm could hold a small message for the peer's delayed
// ACK; initiators read it from [DEFAULT] only, and an acceptor's first session on a port decided for
// the rest (#150). The SSL transports share the helpers but are not driven here: their onConfigure
// validates certificates too, so a ConfigError would not show which check fired.
TEST_CASE("SocketNoDelayTests")
{
    SECTION("defaultsToOn")
    {
        Dictionary settings;
        CHECK(getSocketNoDelay(settings));
        settings.setString(SOCKET_NODELAY, "N");
        CHECK_FALSE(getSocketNoDelay(settings));
        settings.setString(SOCKET_NODELAY, "Y");
        CHECK(getSocketNoDelay(settings));
    }

    SECTION("acceptorsRejectDisagreementOnAPort")
    {
        NullApplication application;
        MemoryStoreFactory factory;
        const int port = freePort();
        std::stringstream disagree(acceptorConfig(port, "SocketNodelay=N\n", ""));
        SessionSettings conflicting(disagree);
        {
            SocketAcceptor acceptor(application, factory, conflicting);
            CHECK_THROWS_AS(acceptor.start(), ConfigError);
        }
        {
            ThreadedSocketAcceptor acceptor(application, factory, conflicting);
            CHECK_THROWS_AS(acceptor.start(), ConfigError);
        }

        // The same disagreement on separate ports is fine: each port has its own listener.
        std::stringstream separate(acceptorConfig(port, "SocketNodelay=N\n", "", freePort()));
        SessionSettings apart(separate);
        ThreadedSocketAcceptor acceptor(application, factory, apart);
        CHECK_NOTHROW(acceptor.start());
        acceptor.stop();
    }

    SECTION("acceptedSockets")
    {
        CHECK(acceptedSocketOptions<SocketAcceptor>("").noDelay);
        CHECK(acceptedSocketOptions<ThreadedSocketAcceptor>("").noDelay);
        CHECK_FALSE(acceptedSocketOptions<SocketAcceptor>("SocketNodelay=N\n").noDelay);
        CHECK_FALSE(acceptedSocketOptions<ThreadedSocketAcceptor>("SocketNodelay=N\n").noDelay);
    }

    SECTION("initiatorsReadTheSessionsSetting")
    {
        CHECK(connectedSocketOptions<SocketInitiator>("", "").noDelay);
        CHECK(connectedSocketOptions<ThreadedSocketInitiator>("", "").noDelay);
        // Set in the session only: initiators used to read [DEFAULT] alone and ignore this.
        CHECK_FALSE(connectedSocketOptions<SocketInitiator>("", "SocketNodelay=N\n").noDelay);
        CHECK_FALSE(connectedSocketOptions<ThreadedSocketInitiator>("", "SocketNodelay=N\n").noDelay);
        // And a session overrides [DEFAULT].
        CHECK(connectedSocketOptions<ThreadedSocketInitiator>("SocketNodelay=N\n", "SocketNodelay=Y\n").noDelay);
    }
}

// SocketSendBufferSize and SocketReceiveBufferSize had SocketNodelay's scope defect: initiators read
// them from [DEFAULT] only, and an acceptor's first session on a port decided for the rest (#170).
// Linux reports twice the size set, for its bookkeeping.
TEST_CASE("SocketBufferSizeTests")
{
    SECTION("acceptorsRejectDisagreementOnAPort")
    {
        NullApplication application;
        MemoryStoreFactory factory;
        const int port = freePort();
        for (const std::string &key : {"SocketSendBufferSize", "SocketReceiveBufferSize"})
        {
            INFO(key);
            std::stringstream disagree(acceptorConfig(port, key + "=32768\n", ""));
            SessionSettings conflicting(disagree);
            {
                SocketAcceptor acceptor(application, factory, conflicting);
                CHECK_THROWS_AS(acceptor.start(), ConfigError);
            }
            {
                ThreadedSocketAcceptor acceptor(application, factory, conflicting);
                CHECK_THROWS_AS(acceptor.start(), ConfigError);
            }
        }

        // Agreement on one port is fine.
        std::stringstream agree(acceptorConfig(port, "SocketSendBufferSize=32768\n", "SocketSendBufferSize=32768\n"));
        SessionSettings same(agree);
        ThreadedSocketAcceptor acceptor(application, factory, same);
        CHECK_NOTHROW(acceptor.start());
        acceptor.stop();
    }

    SECTION("initiatorsReadTheSessionsSetting")
    {
        const std::string sizes = "SocketSendBufferSize=32768\nSocketReceiveBufferSize=49152\n";
        for (const SocketOptions &options : {connectedSocketOptions<SocketInitiator>("", sizes),
                                             connectedSocketOptions<ThreadedSocketInitiator>("", sizes)})
        {
            CHECK(options.sendBuffer == 2 * 32768);
            CHECK(options.receiveBuffer == 2 * 49152);
        }
        // A session overrides [DEFAULT].
        const SocketOptions overridden = connectedSocketOptions<ThreadedSocketInitiator>(
            "SocketSendBufferSize=16384\n", "SocketSendBufferSize=32768\n");
        CHECK(overridden.sendBuffer == 2 * 32768);
    }

    SECTION("acceptedSockets")
    {
        CHECK(acceptedSocketOptions<SocketAcceptor>("SocketSendBufferSize=32768\n").sendBuffer == 2 * 32768);
        CHECK(acceptedSocketOptions<ThreadedSocketAcceptor>("SocketSendBufferSize=32768\n").sendBuffer == 2 * 32768);

        // With no size set, an accepted socket is left to the kernel, which autotunes it. The threaded
        // acceptors copied the listener's reported size on, which fixed the buffers at that size; the
        // reactor never did, so the two now match.
        const SocketOptions reactor = acceptedSocketOptions<SocketAcceptor>("");
        const SocketOptions threaded = acceptedSocketOptions<ThreadedSocketAcceptor>("");
        CHECK(threaded.sendBuffer == reactor.sendBuffer);
        CHECK(threaded.receiveBuffer == reactor.receiveBuffer);
    }
}

// SocketInitiator sweeps its sessions' timers once a second rather than after every wakeup (#157). A
// logged-on session still gets its heartbeat on schedule.
TEST_CASE("SocketInitiatorTimerTests")
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(listener, 1) == 0);
    const int port = portOf(listener, false);

    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
           << "\nReconnectInterval=30\nHeartBtInt=1\nNonStopSession=Y\n"
           << "UseDataDictionary=N\nCheckLatency=N\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=ISLD\n";
    SessionSettings settings(config);
    NullApplication application;
    MemoryStoreFactory factory;
    SocketInitiator initiator(application, factory, settings);
    initiator.start();

    const int peer = ::accept(listener, nullptr, nullptr);
    REQUIRE(peer >= 0);
    std::string received;
    char buffer[4096];
    auto readAvailable = [&]
    {
        ssize_t size;
        while ((size = ::recv(peer, buffer, sizeof(buffer), MSG_DONTWAIT)) > 0)
        {
            received.append(buffer, size);
        }
    };
    for (int attempt = 0; attempt < 100 && received.find("\00135=A\001") == std::string::npos; ++attempt)
    {
        readAvailable();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(received.find("\00135=A\001") != std::string::npos);

    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("ISLD"));
    logon.getHeader().set(TargetCompID("TW"));
    logon.getHeader().set(MsgSeqNum(1));
    logon.getHeader().set(SendingTime::now());
    logon.set(EncryptMethod(0));
    logon.set(HeartBtInt(1));
    const std::string reply = logon.toString();
    REQUIRE(::send(peer, reply.c_str(), reply.size(), 0) == static_cast<ssize_t>(reply.size()));
    received.clear();

    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(4) &&
           received.find("\00135=0\001") == std::string::npos)
    {
        ::send(peer, "x", 1, MSG_NOSIGNAL);
        readAvailable();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    INFO(received);
    CHECK(received.find("\00135=0\001") != std::string::npos);

    initiator.stop(true);
    ::close(peer);
    ::close(listener);
}

// An initiator driven by poll() runs its sessions' timers too.
TEST_CASE("SocketInitiatorPollTests")
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(listener, 1) == 0);
    const int port = portOf(listener, false);

    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
           << "\nReconnectInterval=30\nHeartBtInt=1\nNonStopSession=Y\n"
           << "UseDataDictionary=N\nCheckLatency=N\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=ISLD\n";
    SessionSettings settings(config);
    NullApplication application;
    MemoryStoreFactory factory;
    SocketInitiator initiator(application, factory, settings);
    initiator.poll();

    int peer = -1;
    for (int attempt = 0; attempt < 100 && peer < 0; ++attempt)
    {
        initiator.poll();
        peer = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(peer >= 0);
    std::string received;
    char buffer[4096];
    auto pump = [&]
    {
        initiator.poll();
        ssize_t size;
        while ((size = ::recv(peer, buffer, sizeof(buffer), MSG_DONTWAIT)) > 0)
        {
            received.append(buffer, size);
        }
    };
    for (int attempt = 0; attempt < 200 && received.find("\00135=A\001") == std::string::npos; ++attempt)
    {
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(received.find("\00135=A\001") != std::string::npos);

    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("ISLD"));
    logon.getHeader().set(TargetCompID("TW"));
    logon.getHeader().set(MsgSeqNum(1));
    logon.getHeader().set(SendingTime::now());
    logon.set(EncryptMethod(0));
    logon.set(HeartBtInt(1));
    const std::string reply = logon.toString();
    REQUIRE(::send(peer, reply.c_str(), reply.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(reply.size()));
    received.clear();

    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(4) &&
           received.find("\00135=0\001") == std::string::npos)
    {
        ::send(peer, "x", 1, MSG_NOSIGNAL);
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    INFO(received);
    CHECK(received.find("\00135=0\001") != std::string::npos);

    initiator.stop(true);
    ::close(peer);
    ::close(listener);
}

// SocketThreadAffinity pins a threaded transport's connection thread (#165): an initiator's once it
// connects, an acceptor's once its first message binds a session.
TEST_CASE("SocketThreadAffinityTests")
{
    SECTION("parsesCpuLists")
    {
        Dictionary settings;
        CHECK(getSocketThreadAffinity(settings).empty());
        settings.setString(SOCKET_THREAD_AFFINITY, "2");
        CHECK(getSocketThreadAffinity(settings) == std::vector<int>{2});
        settings.setString(SOCKET_THREAD_AFFINITY, "1,4-6");
        CHECK(getSocketThreadAffinity(settings) == std::vector<int>{1, 4, 5, 6});
        for (const char *bad : {"x", "3-1", "", "1,,2", "-2", "1-", "99999", "2 3"})
        {
            INFO(bad);
            settings.setString(SOCKET_THREAD_AFFINITY, bad);
            CHECK_THROWS_AS(getSocketThreadAffinity(settings), ConfigError);
        }
    }

    SECTION("pinsConnectionThreads")
    {
        cpu_set_t allowed;
        REQUIRE(sched_getaffinity(0, sizeof(allowed), &allowed) == 0);
        std::vector<int> cpus;
        for (int cpu = 0; cpu < CPU_SETSIZE && cpus.size() < 2; ++cpu)
        {
            if (CPU_ISSET(cpu, &allowed))
            {
                cpus.push_back(cpu);
            }
        }
        if (cpus.size() < 2)
        {
            SKIP("needs two CPUs");
        }

        // Records the CPU set of the thread each admin message arrives on.
        struct AffinityApplication : NullApplication
        {
            void fromAdmin(const Message &, const SessionID &sessionID)
                EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
            {
                cpu_set_t set;
                sched_getaffinity(0, sizeof(set), &set);
                std::lock_guard<std::mutex> lock(mutex);
                seen[sessionID.getSenderCompID()] = set;
            }
            std::mutex mutex;
            std::map<std::string, cpu_set_t> seen;
        };

        const int port = freePort();
        auto settingsFor = [&](const std::string &type, const std::string &sender, const std::string &target, int cpu)
        {
            std::stringstream config;
            config << "[DEFAULT]\nConnectionType=" << type << "\nSocketAcceptPort=" << port
                   << "\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
                   << "\nReconnectInterval=1\nHeartBtInt=30\nNonStopSession=Y\n"
                   << "UseDataDictionary=N\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << sender
                   << "\nTargetCompID=" << target << "\nSocketThreadAffinity=" << cpu << "\n";
            return SessionSettings(config);
        };
        AffinityApplication application;
        MemoryStoreFactory factory;
        SessionSettings acceptorSettings = settingsFor("acceptor", "PINA", "PINI", cpus[0]);
        SessionSettings initiatorSettings = settingsFor("initiator", "PINI", "PINA", cpus[1]);
        ThreadedSocketAcceptor acceptor(application, factory, acceptorSettings);
        acceptor.start();
        ThreadedSocketInitiator initiator(application, factory, initiatorSettings);
        initiator.start();

        const SessionID initiatorID("FIX.4.2", "PINI", "PINA");
        Session *session = nullptr;
        for (int i = 0; i < 300 && !(session && session->isLoggedOn()); ++i)
        {
            session = Session::lookupSession(initiatorID);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(session);
        REQUIRE(session->isLoggedOn());
        // The acceptor's thread pins after its first read; this arrives on it once pinned.
        FIX42::TestRequest testRequest(TestReqID("PIN"));
        Session::sendToTarget(testRequest, initiatorID);
        bool both = false;
        for (int i = 0; i < 300 && !both; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::lock_guard<std::mutex> lock(application.mutex);
            both = application.seen.count("PINA") && application.seen.count("PINI") &&
                   CPU_COUNT(&application.seen["PINA"]) == 1;
        }
        initiator.stop(true);
        acceptor.stop(true);

        std::lock_guard<std::mutex> lock(application.mutex);
        REQUIRE(application.seen.count("PINA"));
        REQUIRE(application.seen.count("PINI"));
        CHECK(CPU_COUNT(&application.seen["PINA"]) == 1);
        CHECK(CPU_ISSET(cpus[0], &application.seen["PINA"]));
        CHECK(CPU_COUNT(&application.seen["PINI"]) == 1);
        CHECK(CPU_ISSET(cpus[1], &application.seen["PINI"]));
    }
}

// ThreadedSocketConnection's queued writer, SocketQueuedWrites=Y (#166): send() queues and wakes the
// connection's thread, which writes the queue while it reads. Driven here as the transports drive it, over a socket
// pair.
TEST_CASE("ThreadedQueuedWriteTests")
{
    // The connection's thread sleeps in poll() until a sender wakes it, or with SocketBusyPoll=Y spins and needs no
    // wake (#177). What the queue promises is the same either way.
    const bool busyPoll = GENERATE(false, true);
    int pair[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    NullApplication application;
    MemoryStoreFactory factory;
    const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("QUEUED"), TargetCompID("TW"));
    DataDictionaryProvider provider;
    TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
    Session session([] { return UtcTimeStamp::now(); }, application, factory, sessionID, provider, always, 30, nullptr);
    session.setIsNonStopSession(true); // always on: don't reset at the 00:00-UTC rollover (#218)
    // heartBtInt=30 makes this an initiator (Session's ctor runs m_state.initiate(heartBtInt != 0)), so the
    // connection's own thread, driving next() once a second, sends a Logon no dumb-socket peer will ever answer.
    // Leave its logon timeout beyond any run: the 10 s default would otherwise disconnect the session mid-test
    // under load, silently dropping queued sends (send() still returns true), which left one message short.
    session.setLogonTimeout(24 * 60 * 60);
    std::unique_ptr<ThreadedSocketConnection> connection(
        new ThreadedSocketConnection(sessionID, pair[0], "", 0, nullptr, "", 0, true, busyPoll));
    connection->startQueuedWrites();

    std::atomic<bool> stop{false};
    std::thread writer; // the connection's thread, started by each section when it wants writing
    auto startWriter = [&]
    {
        writer = std::thread(
            [&]
            {
                while (!stop && connection->read())
                {
                }
            });
    };
    // Logouts: a session not logged on still sends them, and each is numbered under the session's lock.
    auto logout = [](std::size_t text)
    {
        Message message;
        message.getHeader().setField(MsgType(MsgType_Logout));
        if (text)
        {
            message.setField(Text(std::string(text, 'L')));
        }
        return message;
    };
    // Everything that reaches the other end, framed into messages.
    std::mutex readMutex;
    std::string received;
    std::atomic<bool> reading{true};
    std::atomic<bool> paused{false}; // a peer that stops reading
    std::thread reader(
        [&]
        {
            char buffer[65536];
            while (reading)
            {
                if (paused)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    continue;
                }
                struct pollfd pfd = {pair[1], POLLIN, 0};
                if (::poll(&pfd, 1, 20) > 0)
                {
                    const ssize_t n = ::recv(pair[1], buffer, sizeof(buffer), 0);
                    if (n <= 0)
                    {
                        return;
                    }
                    std::lock_guard<std::mutex> lock(readMutex);
                    received.append(buffer, static_cast<size_t>(n));
                }
            }
        });
    auto logouts = [&]
    {
        std::lock_guard<std::mutex> lock(readMutex);
        Parser parser;
        parser.addToStream(received);
        std::vector<int> seqNums;
        std::string message;
        while (parser.readFixMessage(message))
        {
            if (message.find("\00135=5\001") != std::string::npos)
            {
                const std::string::size_type start = message.find("\00134=") + 4;
                seqNums.push_back(std::stoi(message.substr(start, message.find('\001', start) - start)));
            }
        }
        return seqNums;
    };
    auto waitFor = [&](std::size_t count)
    {
        for (int i = 0; i < 500 && logouts().size() < count; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return logouts().size();
    };
    auto finish = [&]
    {
        stop = true;
        connection->disconnect();
        if (writer.joinable())
        {
            writer.join();
        }
        reading = false;
        if (reader.joinable())
        {
            reader.join();
        }
    };
    // Join those threads on any exit from this body, a thrown REQUIRE included, so a failure reports as a Catch2
    // failure rather than destroying joinable std::threads, which calls std::terminate -> SIGABRT: that aborts ut
    // and, in CI, skips the binding and acceptance steps that run after it. finish() is idempotent, so the explicit
    // calls below each run it first and this guard is then a no-op.
    auto finishGuard = sg::make_scope_guard([&]() noexcept { finish(); });

    SECTION("wireOrderIsSequenceOrderAcrossThreads")
    {
        startWriter();
        std::vector<std::thread> senders;
        for (int t = 0; t < 4; ++t)
        {
            senders.emplace_back(
                [&]
                {
                    for (int i = 0; i < 500; ++i)
                    {
                        Message message = logout(0);
                        session.send(message);
                    }
                });
        }
        for (std::thread &sender : senders)
        {
            sender.join();
        }
        CHECK(waitFor(2000) == 2000);
        const std::vector<int> seqNums = logouts();
        finish();
        for (std::size_t i = 1; i < seqNums.size(); ++i)
        {
            INFO("message " << i);
            CHECK(seqNums[i] > seqNums[i - 1]);
        }
    }

    SECTION("noMessageIsLeftQueuedWhenTheWriterGoesIdle")
    {
        startWriter();
        for (int round = 1; round <= 200; ++round)
        {
            auto sendOne = [&]
            {
                Message message = logout(0);
                session.send(message);
            };
            std::thread a(sendOne), b(sendOne);
            a.join();
            b.join();
            INFO("round " << round);
            REQUIRE(waitFor(static_cast<std::size_t>(2 * round)) == static_cast<std::size_t>(2 * round));
        }
        finish();
    }

    SECTION("aFullQueueMakesItsSendersWait")
    {
        // Past the bound a sender writes the queue itself, so a peer that stops reading holds it there:
        // the backpressure a blocking write gave.
        paused = true;
        startWriter();
        std::atomic<bool> finished{false};
        std::thread bulk(
            [&]
            {
                for (int i = 0; i < 6; ++i) // 6 MiB against a 4 MiB bound
                {
                    Message message = logout(1024 * 1024);
                    session.send(message);
                }
                finished = true;
            });
        // Long enough for the connection's thread to run the session's timer, which needs the session lock
        // the waiting sender holds: that must not deadlock.
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK_FALSE(finished.load());
        paused = false;
        bulk.join();
        CHECK(finished.load());
        CHECK(waitFor(6) == 6);
        finish();
    }

    SECTION("aDisconnectWritesWhatWasSentBeforeIt")
    {
        // The session sends a Logout's reply and disconnects at once; the reply must still go out, as it
        // did when every send wrote straight away. No connection thread runs here, so only the flush in
        // disconnect() can write it.
        Message message = logout(0);
        session.send(message);
        connection->disconnect();
        CHECK(waitFor(1) == 1);
        finish();
    }

    SECTION("aDisconnectWaitsForAWriterMidWrite")
    {
        // A sender past the bound holds the writer's role, blocked on a peer that has stopped reading, when
        // another thread disconnects. The disconnect must wait for the role and then flush, not give the
        // queue up: dropping it would lose the messages queued behind the one being written, and cut that
        // one short on the wire.
        paused = true;
        std::thread bulk(
            [&]
            {
                for (int i = 0; i < 4; ++i) // the fourth goes past the 4 MiB bound and blocks writing
                {
                    Message message = logout(1024 * 1024);
                    session.send(message);
                }
            });
        // Wait for that state, not for a time: a disconnect that ends before the fourth send reaches the queue
        // refuses that send, and on a loaded box the sends can take that long (#179). No connection thread runs
        // here, so bytes at the peer can only be that sender's, and a message far larger than the socket's buffer
        // keeps it writing, holding the role, until the peer reads.
        int pending = 0;
        for (int i = 0; i < 3000 && pending == 0; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            socket_fionread(pair[1], pending);
        }
        CHECK(pending > 0);
        std::atomic<bool> disconnected{false};
        std::thread disconnecter(
            [&]
            {
                connection->disconnect();
                disconnected = true;
            });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK_FALSE(disconnected.load()); // waiting for the writer
        paused = false;
        bulk.join();
        disconnecter.join();
        CHECK(waitFor(4) == 4);
        {
            std::lock_guard<std::mutex> lock(readMutex);
            Parser parser;
            parser.addToStream(received);
            std::string message;
            std::size_t framed = 0;
            while (parser.readFixMessage(message))
            {
                framed += message.size();
            }
            CHECK(framed == received.size()); // nothing cut short
        }
        finish();
    }

    SECTION("aDisconnectReleasesWaitingSenders")
    {
        paused = true; // the peer never reads again
        startWriter();
        std::atomic<bool> finished{false};
        std::thread bulk(
            [&]
            {
                for (int i = 0; i < 6; ++i)
                {
                    Message message = logout(1024 * 1024);
                    session.send(message);
                }
                finished = true;
            });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK_FALSE(finished.load()); // held at the bound
        connection->disconnect();     // the sender must give up, not hang
        bulk.join();
        CHECK(finished.load());
        finish();
    }
}

// SocketQueuedWrites (#166): opt-in, threaded transports only.
TEST_CASE("SocketQueuedWritesTests")
{
    auto settingsFor = [](const std::string &type, int port, const std::string &first, const std::string &second)
    {
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=" << type << "\nSocketAcceptPort=" << port
               << "\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
               << "\nReconnectInterval=1\nHeartBtInt=30\nNonStopSession=Y\n"
               << "UseDataDictionary=N\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=QWA\nTargetCompID=QWI\n"
               << "SocketQueuedWrites=" << first << "\n[SESSION]\nBeginString=FIX.4.4\nSenderCompID=QWA\n"
               << "TargetCompID=QWI\nSocketQueuedWrites=" << second << "\n";
        return SessionSettings(config);
    };
    NullApplication application;
    MemoryStoreFactory factory;

    SECTION("isOffByDefault")
    {
        Dictionary settings;
        CHECK_FALSE(getSocketQueuedWrites(settings));
        settings.setString(SOCKET_QUEUED_WRITES, "Y");
        CHECK(getSocketQueuedWrites(settings));
        settings.setString(SOCKET_QUEUED_WRITES, "maybe");
        CHECK_THROWS_AS(getSocketQueuedWrites(settings), ConfigError);
    }

    SECTION("isRefusedByTransportsWithoutIt")
    {
        const int port = freePort();
        {
            SocketAcceptor acceptor(application, factory, settingsFor("acceptor", port, "Y", "Y"));
            CHECK_THROWS_AS(acceptor.start(), ConfigError);
        }
        {
            SocketInitiator initiator(application, factory, settingsFor("initiator", port, "Y", "Y"));
            CHECK_THROWS_AS(initiator.start(), ConfigError);
        }
#if HAVE_SSL
        {
            ThreadedSSLSocketAcceptor acceptor(application, factory, settingsFor("acceptor", port, "Y", "Y"));
            CHECK_THROWS_AS(acceptor.start(), ConfigError);
        }
#endif
    }

    SECTION("mustAgreeAcrossAPort")
    {
        ThreadedSocketAcceptor acceptor(application, factory, settingsFor("acceptor", freePort(), "Y", "N"));
        CHECK_THROWS_AS(acceptor.start(), ConfigError);
    }

    SECTION("logsOnAndExchangesMessages")
    {
        const int port = freePort();
        ThreadedSocketAcceptor acceptor(application, factory, settingsFor("acceptor", port, "Y", "Y"));
        acceptor.start();
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
               << "\nReconnectInterval=1\nHeartBtInt=30\nNonStopSession=Y\n"
               << "UseDataDictionary=N\nSocketQueuedWrites=Y\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=QWI\n"
               << "TargetCompID=QWA\n";
        SessionSettings initiatorSettings(config);
        ThreadedSocketInitiator initiator(application, factory, initiatorSettings);
        initiator.start();

        const SessionID initiatorID("FIX.4.2", "QWI", "QWA");
        Session *session = nullptr;
        for (int i = 0; i < 300 && !(session && session->isLoggedOn()); ++i)
        {
            session = Session::lookupSession(initiatorID);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(session);
        REQUIRE(session->isLoggedOn());
        // A TestRequest is answered by a Heartbeat: both directions written by the connections' threads. The Heartbeat
        // is the acceptor's second message; the first, its Logon, may not be counted yet when isLoggedOn() is true.
        const SEQNUM expected = 3;
        FIX42::TestRequest testRequest(TestReqID("QUEUED"));
        Session::sendToTarget(testRequest, initiatorID);
        for (int i = 0; i < 300 && session->getExpectedTargetNum() < expected; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(session->getExpectedTargetNum() >= expected);
        initiator.stop();
        acceptor.stop();
    }
}

namespace
{
SessionSettings stopSettings(const std::string &type, int port, const std::string &sender, const std::string &target,
                             bool ssl = false)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=" << type << "\nSocketAcceptPort=" << port
           << "\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
           << "\nReconnectInterval=1\nHeartBtInt=30\nNonStopSession=Y\nUseDataDictionary=N\n";
#if (HAVE_SSL > 0)
    if (ssl)
    {
        config << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
               << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
               << "CertificationAuthoritiesFile=" << certPath("certs/cacert.pem") << "\n"
               << "ClientCertificateFile=" << certPath("127_0_0_1_client.crt") << "\n"
               << "ClientCertificateKeyFile=" << certPath("127_0_0_1_client.key") << "\nCertificateVerifyLevel=0\n";
    }
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << sender << "\nTargetCompID=" << target << "\n";
    return SessionSettings(config);
}

bool loggedOn(const SessionID &id)
{
    for (int i = 0; i < 500; ++i)
    {
        Session *session = Session::lookupSession(id);
        if (session && session->isLoggedOn())
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// Whether something still listens on port: a bind to it with SO_REUSEADDR fails only then.
bool listening(int port)
{
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    const int on = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    const bool bound = ::bind(s, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0;
    ::close(s);
    return !bound;
}

// #255: a callback stops its own reactor transport, on the thread start() spawned, and goes on for a while; a stop()
// from another thread is then made. That stop() must return only once the thread has ended, so that the transport may
// be destroyed. It returned at once, and the transport was destroyed under the thread: ASan reported a
// heap-use-after-free in Session::next as the callback returned. Forced, so that the callback's stop() does not wait
// for a Logout its own thread would have to read. The peer logs out once the callback has finished, which ends
// onStart()'s tail at once; with the session still logged on, the tail would wait 5 s first.
template <class Transport, class Peer>
void checkAStopAfterACallbackStoppedItsReactorTransport(const std::string &transportID, const std::string &peerID,
                                                        bool ssl)
{
    struct OwnStopApplication : NullApplication
    {
        Transport *transport = nullptr;
        std::atomic<bool> stopReturned{false};
        std::atomic<bool> callbackDone{false};
        void onLogon(const SessionID &) override
        {
            transport->stop(true);
            stopReturned = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            callbackDone = true;
        }
    };
    constexpr bool accepts = std::is_base_of_v<Acceptor, Transport>;
    OwnStopApplication application;
    NullApplication peerApplication;
    MemoryStoreFactory factory;
    const int port = freePort();
    auto transport = std::make_unique<Transport>(
        application, factory, stopSettings(accepts ? "acceptor" : "initiator", port, transportID, peerID, ssl));
    application.transport = transport.get();
    Peer peer(peerApplication, factory,
              stopSettings(accepts ? "initiator" : "acceptor", port, peerID, transportID, ssl));
    if (accepts)
    {
        transport->start();
        peer.start();
    }
    else
    {
        peer.start();
        transport->start();
    }
    for (int i = 0; i < 1000 && !application.stopReturned; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(application.stopReturned);

    std::thread peerStop(
        [&]()
        {
            for (int i = 0; i < 500 && !application.callbackDone; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            peer.stop();
        });
    transport->stop();
    const bool doneAtReturn = application.callbackDone;
    CHECK(doneAtReturn);
    if (!doneAtReturn)
    {
        // Not destroyed under the thread, however the case failed: its tail lasts 5 s at most.
        std::this_thread::sleep_for(std::chrono::seconds(6));
    }
    // Closes what connections the transport still holds -- an initiator's tail ends at once, its sessions marked
    // disconnected, and leaves the peer's Logout unanswered -- which ends the peer's wait for that answer.
    transport.reset();
    peerStop.join();
}

// A connection's socket on this side, found by its addresses -- on an acceptor the accepted socket, bound to port; on
// an initiator the one connected to it -- with the inode it refers to, so that a number closed and reused for another
// socket is told apart from it.
struct OwnSocket
{
    int fd = -1;
    ino_t inode = 0;
};

OwnSocket ownSocket(int port, bool accepted)
{
    OwnSocket own;
    for (int fd = 3; fd < 4096; ++fd)
    {
        sockaddr_in local{};
        sockaddr_in peer{};
        socklen_t localLength = sizeof(local);
        socklen_t peerLength = sizeof(peer);
        struct stat status{};
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&local), &localLength) == 0 && local.sin_family == AF_INET &&
            ::getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &peerLength) == 0 &&
            ntohs(accepted ? local.sin_port : peer.sin_port) == port && ::fstat(fd, &status) == 0)
        {
            own.fd = fd;
            own.inode = status.st_ino;
            break;
        }
    }
    return own;
}

bool stillOpen(const OwnSocket &own)
{
    struct stat status{};
    return own.fd >= 0 && ::fstat(own.fd, &status) == 0 && status.st_ino == own.inode;
}

// #255, the threaded transports: a callback on one of a threaded transport's connection threads stops the transport.
// That stop() cannot join its own thread, which goes on -- in the callback, then in its read loop -- so it must leave
// the thread's socket open and the thread recorded: a later stop() from another thread joins it (laterStop), and
// without one the thread retires itself as it ends, closing its socket. Before, onStop() joined every connection
// thread, its caller's included (EDEADLK), closed each one's socket, the caller's under it, and forgot the thread: a
// later stop() returned at once, and the transport was destroyed under the thread (ASan: heap-use-after-free in
// Session::next), and without one the thread was never joined or detached (TSan: thread leak). The stop is made from
// onLogout, once the peer has logged out: made while this side's session is still logged on, as from onLogon, the
// stop()'s onStop() would first spin for 5 s waiting for a logout only this thread could process.
template <class Transport, class Peer>
void checkACallbackStopOnAConnectionThread(const std::string &transportID, const std::string &peerID, bool ssl,
                                           bool laterStop)
{
    struct OwnStopApplication : NullApplication
    {
        Transport *transport = nullptr;
        int port = 0;
        int goOnMs = 0;
        OwnSocket own;
        std::atomic<bool> loggedOn{false};
        std::atomic<bool> stopping{false};
        std::atomic<bool> socketOpenAfterStop{false};
        std::atomic<bool> stopReturned{false};
        std::atomic<bool> callbackDone{false};
        void onLogon(const SessionID &) override
        {
            own = ownSocket(port, std::is_base_of_v<Acceptor, Transport>);
            loggedOn = true;
        }
        void onLogout(const SessionID &) override
        {
            if (!loggedOn || stopping.exchange(true))
            {
                return;
            }
            transport->stop(true);
            socketOpenAfterStop = stillOpen(own);
            stopReturned = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(goOnMs));
            callbackDone = true;
        }
    };
    constexpr bool accepts = std::is_base_of_v<Acceptor, Transport>;
    OwnStopApplication application;
    NullApplication peerApplication;
    MemoryStoreFactory factory;
    const int port = freePort();
    auto transport = std::make_unique<Transport>(
        application, factory, stopSettings(accepts ? "acceptor" : "initiator", port, transportID, peerID, ssl));
    application.transport = transport.get();
    application.port = port;
    application.goOnMs = laterStop ? 300 : 0;
    Peer peer(peerApplication, factory,
              stopSettings(accepts ? "initiator" : "acceptor", port, peerID, transportID, ssl));
    // Both stopped before they are destroyed, however the case ends.
    auto stopBoth = sg::make_scope_guard(
        [&transport, &peer]()
        {
            if (transport)
            {
                transport->stop();
            }
            peer.stop();
        });
    if (accepts)
    {
        transport->start();
        peer.start();
    }
    else
    {
        peer.start();
        transport->start();
    }
    const bool loggedOnBoth =
        waitUntil([&application]() { return application.loggedOn.load(); }, std::chrono::milliseconds(10000));

    // The peer's Logout reaches the transport's connection thread, whose onLogout stops the transport.
    std::thread peerStop([&peer]() { peer.stop(); });
    const bool stopReturned =
        waitUntil([&application]() { return application.stopReturned.load(); }, std::chrono::milliseconds(10000));
    bool doneAtReturn = true;
    if (stopReturned && laterStop)
    {
        // Made at once, while the callback still runs: it goes on for 300 ms once its own stop() has returned.
        transport->stop();
        doneAtReturn = application.callbackDone;
    }
    peerStop.join();
    REQUIRE(loggedOnBoth);
    REQUIRE(application.own.fd >= 0);
    REQUIRE(stopReturned);
    CHECK(application.socketOpenAfterStop);

    if (laterStop)
    {
        CHECK(doneAtReturn);
        if (!doneAtReturn)
        {
            // Not destroyed under the thread, however the case failed.
            waitUntil([&application]() { return application.callbackDone.load(); }, std::chrono::milliseconds(10000));
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }
    else
    {
        // No stop() comes: the thread retires itself as it ends, and closes its socket.
        CHECK(waitUntil([&application]() { return !stillOpen(application.own); }, std::chrono::milliseconds(10000)));
    }
    transport->stop();
    transport.reset();
}
} // namespace

// Acceptor::stop and Initiator::stop with more than one caller (#174): a second caller waits for the stop
// running, so that when it returns the transport's threads are joined, except on the transport's own threads,
// which that stop joins.
TEST_CASE("ConcurrentStopTests")
{
    NullApplication application;
    MemoryStoreFactory factory;

    SECTION("aSecondStopReturnsOnlyWhenTheFirstHasFinished")
    {
        // The window: the first stop has set m_stop and is joining the reactor's thread, which closes the
        // listener as it ends. A second stop() used to return there, with the listener still open and the
        // thread still running in the acceptor its caller could now destroy.
        for (int round = 0; round < 10; ++round)
        {
            INFO("round " << round);
            const int port = freePort();
            SocketAcceptor acceptor(application, factory, stopSettings("acceptor", port, "STOPA", "STOPI"));
            acceptor.start();
            SocketInitiator initiator(application, factory, stopSettings("initiator", port, "STOPI", "STOPA"));
            initiator.start();
            REQUIRE(loggedOn(SessionID("FIX.4.2", "STOPI", "STOPA")));
            std::thread first([&]() { acceptor.stop(); });
            while (!acceptor.isStopped())
            {
                std::this_thread::yield();
            }
            acceptor.stop();
            CHECK_FALSE(listening(port));
            first.join();
            initiator.stop();
        }
    }

    SECTION("stopsArrivingTogetherStopOnce")
    {
        for (int round = 0; round < 10; ++round)
        {
            INFO("round " << round);
            const int port = freePort();
            SocketAcceptor acceptor(application, factory, stopSettings("acceptor", port, "STOPA", "STOPI"));
            acceptor.start();
            SocketInitiator initiator(application, factory, stopSettings("initiator", port, "STOPI", "STOPA"));
            initiator.start();
            REQUIRE(loggedOn(SessionID("FIX.4.2", "STOPI", "STOPA")));
            std::atomic<bool> go{false};
            auto stopAcceptor = [&]()
            {
                while (!go)
                {
                }
                acceptor.stop();
            };
            auto stopInitiator = [&]()
            {
                while (!go)
                {
                }
                initiator.stop();
            };
            std::thread a1(stopAcceptor), a2(stopAcceptor), i1(stopInitiator), i2(stopInitiator);
            go = true;
            a1.join();
            a2.join();
            i1.join();
            i2.join();
            CHECK(acceptor.isStopped());
            CHECK(initiator.isStopped());
            CHECK_FALSE(listening(port));
        }
    }

    SECTION("aCallbackStoppingItsOwnTransportDoesNotDeadlock")
    {
        // A threaded transport's stop joins its connection threads, so one of them calling stop() while
        // another stop runs must not wait for it: it would wait for the stop that waits for it.
        struct StoppingApplication : NullApplication
        {
            ThreadedSocketAcceptor *acceptor = nullptr;
            std::atomic<bool> stopping{false};
            std::atomic<bool> returned{false};
            void fromApp(const Message &, const SessionID &)
                EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType) override
            {
                stopping = true; // the test's thread starts its stop now
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                acceptor->stop();
                returned = true;
            }
        };
        StoppingApplication stopper;
        const int port = freePort();
        ThreadedSocketAcceptor acceptor(stopper, factory, stopSettings("acceptor", port, "STOPA", "STOPI"));
        stopper.acceptor = &acceptor;
        acceptor.start();
        SocketInitiator initiator(application, factory, stopSettings("initiator", port, "STOPI", "STOPA"));
        initiator.start();
        const SessionID id("FIX.4.2", "STOPI", "STOPA");
        REQUIRE(loggedOn(id));
        Message order;
        order.getHeader().setField(MsgType("D"));
        order.setField(ClOrdID("ORDER"));
        REQUIRE(Session::sendToTarget(order, id));
        for (int i = 0; i < 500 && !stopper.stopping; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(stopper.stopping);
        std::atomic<bool> stopped{false};
        std::thread test(
            [&]()
            {
                acceptor.stop();
                stopped = true;
            });
        // The two waits in stop (logout, then onStop's isLoggedOn) are 10 s and 5 s at most.
        for (int i = 0; i < 400 && !(stopped && stopper.returned); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        CHECK(stopper.returned.load());
        CHECK(stopped.load());
        if (stopped)
        {
            test.join();
        }
        else
        {
            test.detach(); // deadlocked: never joined, so detaching it is safe for TSan (#113)
            FAIL("the stops deadlocked");
        }
        initiator.stop();
    }

    // Every transport, stopped by four threads at once (two on each end), and then by a thread that waits
    // for the stop to have begun and destroys the transport the moment its own stop() returns -- an
    // application's teardown racing a signal handler's. ASan reports it if the transport is destroyed under
    // one of its threads; without ASan it crashes or hangs.
    auto everyTransport = [&](auto makeAcceptor, auto makeInitiator, bool ssl)
    {
        for (int round = 0; round < 2; ++round)
        {
            INFO("round " << round);
            const int port = freePort();
            {
                auto acceptor = makeAcceptor(stopSettings("acceptor", port, "STOPA", "STOPI", ssl));
                acceptor->start();
                auto initiator = makeInitiator(stopSettings("initiator", port, "STOPI", "STOPA", ssl));
                initiator->start();
                REQUIRE(loggedOn(SessionID("FIX.4.2", "STOPI", "STOPA")));
                std::atomic<bool> go{false};
                std::vector<std::thread> stoppers;
                for (int i = 0; i < 2; ++i)
                {
                    stoppers.emplace_back(
                        [&]()
                        {
                            while (!go)
                            {
                            }
                            acceptor->stop();
                        });
                    stoppers.emplace_back(
                        [&]()
                        {
                            while (!go)
                            {
                            }
                            initiator->stop();
                        });
                }
                go = true;
                for (std::thread &stopper : stoppers)
                {
                    stopper.join();
                }
                CHECK(acceptor->isStopped());
                CHECK(initiator->isStopped());
            }
            {
                auto acceptor = makeAcceptor(stopSettings("acceptor", port, "STOPA", "STOPI", ssl));
                acceptor->start();
                auto initiator = makeInitiator(stopSettings("initiator", port, "STOPI", "STOPA", ssl));
                initiator->start();
                REQUIRE(loggedOn(SessionID("FIX.4.2", "STOPI", "STOPA")));
                std::thread first([&]() { initiator->stop(); });
                while (!initiator->isStopped())
                {
                    std::this_thread::yield();
                }
                initiator->stop();
                initiator.reset(); // the moment stop() returns: destroyed under nothing
                first.join();
                std::thread firstAcceptor([&]() { acceptor->stop(); });
                while (!acceptor->isStopped())
                {
                    std::this_thread::yield();
                }
                acceptor->stop();
                acceptor.reset();
                firstAcceptor.join();
            }
        }
    };

    SECTION("everyTransportStopsOnceAndCanBeDestroyedAfterASecondStop")
    {
        auto make = [&](auto *type)
        {
            return [&](SessionSettings settings)
            { return std::make_unique<std::remove_pointer_t<decltype(type)>>(application, factory, settings); };
        };
        everyTransport(make(static_cast<SocketAcceptor *>(nullptr)), make(static_cast<SocketInitiator *>(nullptr)),
                       false);
        everyTransport(make(static_cast<ThreadedSocketAcceptor *>(nullptr)),
                       make(static_cast<ThreadedSocketInitiator *>(nullptr)), false);
#if (HAVE_SSL > 0)
        everyTransport(make(static_cast<SSLSocketAcceptor *>(nullptr)),
                       make(static_cast<SSLSocketInitiator *>(nullptr)), true);
        everyTransport(make(static_cast<ThreadedSSLSocketAcceptor *>(nullptr)),
                       make(static_cast<ThreadedSSLSocketInitiator *>(nullptr)), true);
#endif
    }

    SECTION("aThreadedInitiatorsCallbackStoppingItsOwnTransportDoesNotDeadlock")
    {
        struct StoppingApplication : NullApplication
        {
            ThreadedSocketInitiator *initiator = nullptr;
            std::atomic<bool> stopping{false};
            std::atomic<bool> returned{false};
            void fromApp(const Message &, const SessionID &)
                EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType) override
            {
                stopping = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                initiator->stop();
                returned = true;
            }
        };
        StoppingApplication stopper;
        const int port = freePort();
        SocketAcceptor acceptor(application, factory, stopSettings("acceptor", port, "STOPA", "STOPI"));
        acceptor.start();
        ThreadedSocketInitiator initiator(stopper, factory, stopSettings("initiator", port, "STOPI", "STOPA"));
        stopper.initiator = &initiator;
        initiator.start();
        // The acceptor's session sends the order. It is logged on once it has recorded its answer as sent, which the
        // initiator may have read by then, and an order sent before that is stored but not sent.
        const SessionID sender("FIX.4.2", "STOPA", "STOPI");
        REQUIRE(loggedOn(sender));
        Message order;
        order.getHeader().setField(MsgType("D"));
        order.setField(ClOrdID("ORDER"));
        REQUIRE(Session::sendToTarget(order, sender)); // to the initiator
        for (int i = 0; i < 500 && !stopper.stopping; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(stopper.stopping);
        std::atomic<bool> stopped{false};
        std::thread test(
            [&]()
            {
                initiator.stop();
                stopped = true;
            });
        for (int i = 0; i < 400 && !(stopped && stopper.returned); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        CHECK(stopper.returned.load());
        CHECK(stopped.load());
        if (stopped)
        {
            test.join();
        }
        else
        {
            test.detach(); // deadlocked: never joined, so detaching it is safe for TSan (#113)
            FAIL("the stops deadlocked");
        }
        acceptor.stop();
    }

    SECTION("aStopAfterACallbackStoppedItsReactorTransportWaitsForThatThread")
    {
        checkAStopAfterACallbackStoppedItsReactorTransport<SocketAcceptor, SocketInitiator>("OWNA", "OWNI", false);
        checkAStopAfterACallbackStoppedItsReactorTransport<SocketInitiator, SocketAcceptor>("OWNI2", "OWNA2", false);
#if (HAVE_SSL > 0)
        checkAStopAfterACallbackStoppedItsReactorTransport<SSLSocketAcceptor, SSLSocketInitiator>("OWNA3", "OWNI3",
                                                                                                  true);
        checkAStopAfterACallbackStoppedItsReactorTransport<SSLSocketInitiator, SSLSocketAcceptor>("OWNI4", "OWNA4",
                                                                                                  true);
#endif
    }

    SECTION("aStopAfterACallbackStoppedItsThreadedTransportWaitsForThatThread")
    {
        checkACallbackStopOnAConnectionThread<ThreadedSocketAcceptor, SocketInitiator>("OWNTA", "OWNTI", false, true);
        checkACallbackStopOnAConnectionThread<ThreadedSocketInitiator, SocketAcceptor>("OWNTI2", "OWNTA2", false, true);
#if (HAVE_SSL > 0)
        checkACallbackStopOnAConnectionThread<ThreadedSSLSocketAcceptor, SSLSocketInitiator>("OWNTA3", "OWNTI3", true,
                                                                                             true);
        checkACallbackStopOnAConnectionThread<ThreadedSSLSocketInitiator, SSLSocketAcceptor>("OWNTI4", "OWNTA4", true,
                                                                                             true);
#endif
    }

    SECTION("aConnectionThreadItsOwnStopLeftRetiresItself")
    {
        checkACallbackStopOnAConnectionThread<ThreadedSocketAcceptor, SocketInitiator>("OWNRA", "OWNRI", false, false);
        checkACallbackStopOnAConnectionThread<ThreadedSocketInitiator, SocketAcceptor>("OWNRI2", "OWNRA2", false,
                                                                                       false);
#if (HAVE_SSL > 0)
        checkACallbackStopOnAConnectionThread<ThreadedSSLSocketAcceptor, SSLSocketInitiator>("OWNRA3", "OWNRI3", true,
                                                                                             false);
        checkACallbackStopOnAConnectionThread<ThreadedSSLSocketInitiator, SSLSocketAcceptor>("OWNRI4", "OWNRA4", true,
                                                                                             false);
#endif
    }
}

// SocketBusyPoll (#175): opt-in, threaded transports only; the connection thread spins on reads.
TEST_CASE("SocketBusyPollTests")
{
    auto settingsFor = [](const std::string &type, int port, const std::string &extra)
    {
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=" << type << "\nSocketAcceptPort=" << port
               << "\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
               << "\nReconnectInterval=1\nNonStopSession=Y\nUseDataDictionary=N\n"
               << extra << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << (type == "acceptor" ? "BPA" : "BPI")
               << "\nTargetCompID=" << (type == "acceptor" ? "BPI" : "BPA") << "\nHeartBtInt=30\n";
        return SessionSettings(config);
    };
    NullApplication application;
    MemoryStoreFactory factory;

    SECTION("isOffByDefault")
    {
        Dictionary settings;
        CHECK_FALSE(getSocketBusyPoll(settings));
        settings.setString(SOCKET_BUSY_POLL, "Y");
        CHECK(getSocketBusyPoll(settings));
        settings.setString(SOCKET_BUSY_POLL, "sometimes");
        CHECK_THROWS_AS(getSocketBusyPoll(settings), ConfigError);
    }

    SECTION("isRefusedWhereItIsNotBuilt")
    {
        const int port = freePort();
        {
            SocketAcceptor acceptor(application, factory, settingsFor("acceptor", port, "SocketBusyPoll=Y\n"));
            CHECK_THROWS_AS(acceptor.start(), ConfigError);
        }
        {
            SocketInitiator initiator(application, factory, settingsFor("initiator", port, "SocketBusyPoll=Y\n"));
            CHECK_THROWS_AS(initiator.start(), ConfigError);
        }
    }

    SECTION("logsOnExchangesHeartbeatsAndStops")
    {
        // With queued writes the spinning thread also writes what the senders queue (#177).
        const std::string options = std::string("SocketBusyPoll=Y\n") + GENERATE("", "SocketQueuedWrites=Y\n");
        struct Heartbeats : NullApplication
        {
            std::atomic<int> heartbeats{0};
            std::atomic<int> orders{0};
            void fromAdmin(const Message &message, const SessionID &)
                EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
            {
                if (message.getHeader().getField(FIELD::MsgType) == "0")
                {
                    ++heartbeats;
                }
            }
            void fromApp(const Message &, const SessionID &)
                EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType) override
            {
                ++orders;
            }
        };
        Heartbeats server;
        const int port = freePort();
        ThreadedSocketAcceptor acceptor(server, factory, settingsFor("acceptor", port, options));
        acceptor.start();
        // HeartBtInt=1, from the initiator's Logon: heartbeats come from the session's timer, which a spinning
        // connection thread must still run.
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
               << "\nReconnectInterval=1\nNonStopSession=Y\nUseDataDictionary=N\n"
               << options << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=BPI\nTargetCompID=BPA\nHeartBtInt=1\n";
        SessionSettings initiatorSettings(config);
        ThreadedSocketInitiator initiator(application, factory, initiatorSettings);
        initiator.start();
        const SessionID id("FIX.4.2", "BPI", "BPA");
        REQUIRE(loggedOn(id));
        // From several threads, the case the queue is for. ThreadedQueuedWriteTests holds the order on the wire.
        std::atomic<int> refused{0};
        std::vector<std::thread> senders;
        for (int t = 0; t < 4; ++t)
        {
            senders.emplace_back(
                [&]
                {
                    for (int i = 0; i < 25; ++i)
                    {
                        Message order;
                        order.getHeader().setField(MsgType("D"));
                        order.setField(ClOrdID("ORDER"));
                        if (!Session::sendToTarget(order, id))
                        {
                            ++refused;
                        }
                    }
                });
        }
        for (std::thread &sender : senders)
        {
            sender.join();
        }
        CHECK(refused == 0);
        for (int i = 0; i < 400 && !(server.orders == 100 && server.heartbeats >= 2); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(server.orders == 100);
        CHECK(server.heartbeats >= 2);
        const auto start = std::chrono::steady_clock::now();
        initiator.stop(true);
        acceptor.stop(true);
        // stop(force) skips the logout waits: what is left is the spinning threads ending, at once.
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
    }

    SECTION("aConnectionThatNeverLogsOnIsStillDropped")
    {
        // It spins from accept() on, so the setup deadline is what bounds a silent peer's cost.
        const int port = freePort();
        ThreadedSocketAcceptor acceptor(application, factory, settingsFor("acceptor", port, "SocketBusyPoll=Y\n"));
        acceptor.start();
        const int s = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::connect(s, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
        char buffer[16];
        struct pollfd pfd = {s, POLLIN, 0};
        // Dropped within the 10 s setup deadline and its once-a-second check.
        const bool closed = ::poll(&pfd, 1, 15000) == 1 && ::recv(s, buffer, sizeof(buffer), 0) == 0;
        ::close(s);
        CHECK(closed);
        acceptor.stop(true);
    }
}

namespace
{
// Notes the kernel id of the thread a session's Logon arrives on, which on a threaded transport is the connection's
// own thread.
struct LogonThreadApplication : NullApplication
{
    void onLogon(const SessionID &) override { tid = ::gettid(); }
    std::atomic<pid_t> tid{0};
};

// SIGUSR1 goes to a handler that does nothing, or only counts, installed without SA_RESTART, for the object's life.
// Declared before the transport, so that the transport's threads are gone before the old disposition is back: a SIGUSR1
// still pending for one of them would otherwise meet the default action, which ends the process.
class IgnoredSignal
{
public:
    explicit IgnoredSignal(void (*handler)(int) = ignoreSignal)
    {
        struct sigaction action{};
        action.sa_handler = handler; // no SA_RESTART
        ::sigemptyset(&action.sa_mask);
        m_installed = ::sigaction(SIGUSR1, &action, &m_previous) == 0;
    }
    ~IgnoredSignal()
    {
        if (m_installed)
        {
            ::sigaction(SIGUSR1, &m_previous, nullptr);
        }
    }
    IgnoredSignal(const IgnoredSignal &) = delete;
    IgnoredSignal &operator=(const IgnoredSignal &) = delete;
    bool installed() const { return m_installed; }

private:
    struct sigaction m_previous{};
    bool m_installed = false;
};

// A signal handled on a threaded connection's thread interrupts its wait for input, and poll() is not restarted after
// a handler, SA_RESTART or not (signal(7)). It must neither end the connection, as the first signal did in the default
// read loop and the TLS one, nor keep the session's timer from running (#238). The peer logs on with one-second
// heartbeats and then sends nothing, so only the acceptor's timer sends it anything -- a Heartbeat after a second, a
// TestRequest after 1.2 -- and SIGUSR1 reaches the connection's thread every 100 ms, so no wait lasts its second.
template <typename AcceptorType> void checkSignalsSpareTheConnectionAndItsTimer(bool tls, const std::string &settings)
{
    IgnoredSignal usr1;
    REQUIRE(usr1.installed());
    const int port = freePort();
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n"
           << settings
#if (HAVE_SSL > 0)
           << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
           << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
#endif
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=SIGNALLED\nTargetCompID=TW\n";
    SessionSettings sessionSettings(config);
    LogonThreadApplication application;
    MemoryStoreFactory factory;
    AcceptorType acceptor(application, factory, sessionSettings);
    acceptor.start();

    FIX42::Logon message;
    message.getHeader().set(SenderCompID("TW"));
    message.getHeader().set(TargetCompID("SIGNALLED"));
    message.getHeader().set(MsgSeqNum(1));
    message.getHeader().set(SendingTime::now());
    message.set(EncryptMethod(0));
    message.set(HeartBtInt(1));
    const std::string logon = message.toString();

    const int peer = connectTo(port);
    REQUIRE(peer >= 0);
#if (HAVE_SSL > 0)
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    SSL *ssl = nullptr;
#endif
    if (tls)
    {
#if (HAVE_SSL > 0)
        ssl = tlsClientSending(peer, ctx, logon);
        REQUIRE(ssl != nullptr);
#endif
    }
    else
    {
        REQUIRE(sendAll(peer, logon));
    }
    ::fcntl(peer, F_SETFL, ::fcntl(peer, F_GETFL) | O_NONBLOCK);

    std::string received;
    const auto arrived = [&](const char *type) { return received.find(type) != std::string::npos; };
    // Appends what has arrived, up to the TestRequest; false once the acceptor has closed the connection. It stops at
    // the TestRequest because the acceptor closes the connection about a second later, the peer having stayed silent,
    // and a slow reader could otherwise meet both in one call.
    auto receive = [&]()
    {
        char buffer[4096];
        while (!arrived("\00135=1\001"))
        {
#if (HAVE_SSL > 0)
            if (tls)
            {
                const int n = SSL_read(ssl, buffer, sizeof(buffer));
                if (n <= 0)
                {
                    const int error = SSL_get_error(ssl, n);
                    return error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE;
                }
                received.append(buffer, n);
                continue;
            }
#endif
            const ssize_t n = ::recv(peer, buffer, sizeof(buffer), 0);
            if (n <= 0)
            {
                return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
            }
            received.append(buffer, n);
        }
        return true;
    };

    bool open = true;
    for (int i = 0; i < 500 && open && !(application.tid != 0 && arrived("\00135=A\001")); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        open = receive();
    }
    REQUIRE(application.tid != 0);
    REQUIRE(arrived("\00135=A\001"));

    // Until the TestRequest arrives, or for five seconds.
    int signals = 0;
    const auto start = std::chrono::steady_clock::now();
    while (open && !arrived("\00135=1\001") && std::chrono::steady_clock::now() - start < std::chrono::seconds(5))
    {
        if (::tgkill(::getpid(), application.tid, SIGUSR1) == 0)
        {
            ++signals;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        open = receive();
    }
    INFO("signals sent: " << signals << "; received: " << received);
    CHECK(open);
    CHECK(arrived("\00135=1\001"));

#if (HAVE_SSL > 0)
    if (ssl)
    {
        SSL_free(ssl);
    }
    SSL_CTX_free(ctx);
#endif
    ::close(peer);
    acceptor.stop(true);
}
} // namespace

TEST_CASE("ThreadedSignalTests")
{
    SECTION("aSignalOnTheConnectionThreadNeitherDropsItNorStopsTheTimer")
    {
        checkSignalsSpareTheConnectionAndItsTimer<ThreadedSocketAcceptor>(false, "");
    }
    // Queued writes have a read loop of their own, which already let an interrupted wait pass.
    SECTION("aSignalOnAQueuedConnectionThreadNeitherDropsItNorStopsTheTimer")
    {
        checkSignalsSpareTheConnectionAndItsTimer<ThreadedSocketAcceptor>(false, "SocketQueuedWrites=Y\n");
    }
#if (HAVE_SSL > 0)
    SECTION("aSignalOnATlsConnectionThreadNeitherDropsItNorStopsTheTimer")
    {
        checkSignalsSpareTheConnectionAndItsTimer<ThreadedSSLSocketAcceptor>(true, "");
    }
#endif
}

// #264: a stop() made from a Log callback during Initiator::connect() -- a session's "Connecting to" event, on the
// thread inside connect(), which held the initiator's lock and, on a threaded initiator's start() or block() path, the
// transport's own. Its onStop() joined connection threads that take those locks as they start and as they end, and
// never returned; with none yet to join, it returned, and connect() went on starting sessions whose threads nothing
// joined. A Log whose nth "Connecting to" makes the stop(), on two sessions connecting to a listener that accepts and
// holds every connection -- or, with the second refused, retrying it each second while the first's connection runs.
namespace
{
struct ConnectStop
{
    std::atomic<Initiator *> initiator{nullptr};
    int nth = 1;
    std::atomic<int> connecting{0};
    std::atomic<int> connectingAfterStop{0};
    std::atomic<bool> stopMade{false};
    std::atomic<bool> stopReturned{false};
};

class ConnectStopLog : public Log
{
public:
    explicit ConnectStopLog(ConnectStop &stop) : m_stop(stop) {}
    void clear() override {}
    void backup() override {}
    void onIncoming(const std::string &) override {}
    void onOutgoing(const std::string &) override {}
    void onEvent(const std::string &text) override
    {
        if (text.rfind("Connecting to", 0) != 0)
        {
            return;
        }
        const int n = ++m_stop.connecting;
        if (m_stop.stopReturned)
        {
            ++m_stop.connectingAfterStop;
        }
        if (n == m_stop.nth && !m_stop.stopMade.exchange(true))
        {
            m_stop.initiator.load()->stop(true);
            m_stop.stopReturned = true;
        }
    }

private:
    ConnectStop &m_stop;
};

class ConnectStopLogFactory : public LogFactory
{
public:
    explicit ConnectStopLogFactory(ConnectStop &stop) : m_stop(stop) {}
    Log *create() override { return new ConnectStopLog(m_stop); }
    Log *create(const SessionID &) override { return new ConnectStopLog(m_stop); }
    void destroy(Log *log) override { delete log; }

private:
    ConnectStop &m_stop;
};

// Accepts every connection on a loopback port and holds it, unanswered.
class HoldingListener
{
public:
    HoldingListener()
    {
        m_listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_listener, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        ::listen(m_listener, 16);
        socklen_t length = sizeof(address);
        ::getsockname(m_listener, reinterpret_cast<sockaddr *>(&address), &length);
        m_port = ntohs(address.sin_port);
        m_thread = std::thread(
            [this]()
            {
                while (!m_done)
                {
                    pollfd ready{m_listener, POLLIN, 0};
                    if (::poll(&ready, 1, 20) == 1)
                    {
                        const int peer = ::accept(m_listener, nullptr, nullptr);
                        if (peer >= 0)
                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            m_peers.push_back(peer);
                        }
                    }
                }
            });
    }
    ~HoldingListener()
    {
        m_done = true;
        m_thread.join();
        for (int peer : m_peers)
        {
            ::close(peer);
        }
        ::close(m_listener);
    }
    HoldingListener(const HoldingListener &) = delete;
    HoldingListener &operator=(const HoldingListener &) = delete;

    int port() const { return m_port; }

    // Whether every connection accepted so far reads to end-of-file within the limit: closed by the initiator.
    bool allClosedWithin(std::chrono::milliseconds limit)
    {
        std::vector<int> peers;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            peers = m_peers;
        }
        const auto deadline = std::chrono::steady_clock::now() + limit;
        for (int peer : peers)
        {
            for (;;)
            {
                const auto left =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                if (left.count() <= 0)
                {
                    return false;
                }
                pollfd ready{peer, POLLIN, 0};
                if (::poll(&ready, 1, static_cast<int>(left.count())) != 1)
                {
                    continue;
                }
                char bytes[4096];
                const ssize_t n = ::recv(peer, bytes, sizeof(bytes), MSG_DONTWAIT);
                if (n == 0 || (n < 0 && errno == ECONNRESET))
                {
                    break;
                }
            }
        }
        return true;
    }

private:
    int m_listener = -1;
    int m_port = 0;
    std::atomic<bool> m_done{false};
    std::mutex m_mutex;
    std::vector<int> m_peers;
    std::thread m_thread;
};

// Runs a call on a thread of its own and waits up to the limit for it to return. One that does not is deadlocked: its
// thread is let go, never joined.
bool returnsWithin(const std::function<void()> &call, std::chrono::seconds limit)
{
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread runner(
        [call, done]()
        {
            try
            {
                call();
            }
            catch (...)
            {
            }
            *done = true;
        });
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!*done && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!*done)
    {
        runner.detach();
        return false;
    }
    runner.join();
    return true;
}

enum class ConnectDrive
{
    block,
    start,
    poll
};

// Everything the initiator and its threads use, heap-held: leaked if a call deadlocks or a thread may still run, so
// that nothing is destroyed under them.
template <class Transport> struct ConnectStopRig
{
    NullApplication application;
    MemoryStoreFactory factory;
    ConnectStop stop;
    ConnectStopLogFactory logs{stop};
    HoldingListener listener;
    std::unique_ptr<SessionSettings> settings;
    std::unique_ptr<Transport> initiator;
};

// Every connection reaching the listener is closed once the call has returned: the reactor initiators' tail drains
// what the stop() leaves, the connection of the session whose event made it included (#250).
template <class Transport>
void checkAStopFromConnectsLogEventReturns(const std::string &tag, ConnectDrive drive, int nth, bool refusedSecond,
                                           bool ssl)
{
    auto rig = std::make_unique<ConnectStopRig<Transport>>();
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort="
           << rig->listener.port() << "\nReconnectInterval=" << (refusedSecond ? 1 : 30)
           << "\nHeartBtInt=30\nNonStopSession=Y\nUseDataDictionary=N\n";
#if (HAVE_SSL > 0)
    if (ssl)
    {
        config << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
               << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
               << "CertificationAuthoritiesFile=" << certPath("certs/cacert.pem") << "\n"
               << "ClientCertificateFile=" << certPath("127_0_0_1_client.crt") << "\n"
               << "ClientCertificateKeyFile=" << certPath("127_0_0_1_client.key") << "\nCertificateVerifyLevel=0\n";
    }
#else
    (void)ssl;
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << tag << "1\nTargetCompID=CSTOP\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << tag << "2\nTargetCompID=CSTOP\n";
    if (refusedSecond)
    {
        config << "SocketConnectPort=" << freePort() << "\n";
    }
    rig->settings = std::make_unique<SessionSettings>(config);
    rig->initiator = std::make_unique<Transport>(rig->application, rig->factory, *rig->settings, rig->logs);
    rig->stop.nth = nth;
    rig->stop.initiator = rig->initiator.get();
    Transport &initiator = *rig->initiator;

    bool returned = false;
    switch (drive)
    {
    case ConnectDrive::block:
        returned = returnsWithin([&initiator]() { initiator.block(); }, std::chrono::seconds(20));
        break;
    case ConnectDrive::poll:
        returned = returnsWithin([&initiator]() { initiator.poll(); }, std::chrono::seconds(20));
        break;
    case ConnectDrive::start:
    {
        initiator.start();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!rig->stop.stopMade && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        // A stop() from this thread returns once the run's threads are joined, whichever stop() joined them.
        returned = returnsWithin([&initiator]() { initiator.stop(true); }, std::chrono::seconds(20));
        break;
    }
    }
    const bool stopMade = rig->stop.stopMade;
    INFO(tag << ": stop() at \"Connecting to\" " << nth << ", " << rig->stop.connecting.load() << " made");
    if (!returned)
    {
        (void)rig.release(); // its threads may be deadlocked on it
        if (stopMade)
        {
            FAIL("the call did not return: the stop() made from connect()'s Log event deadlocked (#264)");
        }
        FAIL("the call did not return, and the Log made no stop()");
    }
    if (!stopMade)
    {
        // The event never came, and the initiator runs on: stopped here before it is destroyed.
        if (!returnsWithin([&initiator]() { initiator.stop(true); }, std::chrono::seconds(20)))
        {
            (void)rig.release();
        }
        FAIL("the Log made no stop(): its \"Connecting to\" never came");
    }
    CHECK(initiator.isStopped());
    const int startedAfter = rig->stop.connectingAfterStop;
    const bool closed = rig->listener.allClosedWithin(std::chrono::seconds(2));
    // No session started after the stop(), and every connection made closed: no connection thread runs on.
    CHECK(startedAfter == 0);
    CHECK(closed);
    if (startedAfter != 0 || !closed)
    {
        (void)rig.release(); // a connection thread may still run on it
    }
}
} // namespace

TEST_CASE("InitiatorStopFromConnectTests")
{
    // The first session's event: no connection thread to join yet; before, connect() went on to start the second.
    SECTION("aStopFromTheFirstSessionsEventStartsNothingAfterIt")
    {
        checkAStopFromConnectsLogEventReturns<ThreadedSocketInitiator>("CSA", ConnectDrive::block, 1, false, false);
        checkAStopFromConnectsLogEventReturns<ThreadedSocketInitiator>("CSB", ConnectDrive::start, 1, false, false);
        checkAStopFromConnectsLogEventReturns<ThreadedSocketInitiator>("CSC", ConnectDrive::poll, 1, false, false);
    }
    // The second session's event, the first session's connection thread started: before, the stop() joined it under
    // the lock it waits for, and block(), poll() and a later stop() never returned.
    SECTION("aStopAfterAConnectionThreadStartedReturns")
    {
        checkAStopFromConnectsLogEventReturns<ThreadedSocketInitiator>("CSD", ConnectDrive::block, 2, false, false);
        checkAStopFromConnectsLogEventReturns<ThreadedSocketInitiator>("CSE", ConnectDrive::start, 2, false, false);
        checkAStopFromConnectsLogEventReturns<ThreadedSocketInitiator>("CSF", ConnectDrive::poll, 2, false, false);
    }
    // A refused session's retry while the other session's connection runs: the shape a Log that gives up after
    // repeated failures meets.
    SECTION("aStopAtARetryWhileAnotherConnectionRunsReturns")
    {
        checkAStopFromConnectsLogEventReturns<ThreadedSocketInitiator>("CSG", ConnectDrive::block, 3, true, false);
    }
#if (HAVE_SSL > 0)
    SECTION("aTlsInitiatorsStopFromItsEventsReturnsAndStartsNothingAfterIt")
    {
        checkAStopFromConnectsLogEventReturns<ThreadedSSLSocketInitiator>("CSH", ConnectDrive::block, 1, false, true);
        checkAStopFromConnectsLogEventReturns<ThreadedSSLSocketInitiator>("CSI", ConnectDrive::block, 2, false, true);
    }
#endif
    // The reactor initiator never deadlocked (its onStop() joins nothing), but connect() went on starting sessions
    // after the stop() too, and the connection of the session whose event made the stop() stayed open (#250).
    SECTION("aReactorInitiatorStartsNoSessionAfterAStopFromItsEvent")
    {
        checkAStopFromConnectsLogEventReturns<SocketInitiator>("CSJ", ConnectDrive::block, 1, false, false);
    }
}

// #249: a signal handled without SA_RESTART on a threaded initiator's connection thread, while that thread makes its
// connection attempt, must leave the attempt running. A blocking connect() a handler interrupts fails with EINTR while
// the connection goes on being made (POSIX), and an interrupted read or write under the TLS initiator's SSL_connect()
// gives SSL_ERROR_WANT_READ or SSL_ERROR_WANT_WRITE. The initiators took either for a failed attempt, and the session
// waited out its ReconnectInterval. Nothing runs on the connection thread before connect() to tell the test which
// thread it is, so the tests find it by the system call it is blocked in, which /proc/self/task/<tid>/syscall gives,
// and signal it there, as ThreadedSignalTests signal an acceptor's connection thread.
namespace
{
std::atomic<int> signalsHandled{0};
void countSignal(int) { ++signalsHandled; }

// Every event the transport and its sessions log.
class EventRecord
{
public:
    void add(const std::string &text)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_events.push_back(text);
    }
    bool has(const std::string &prefix) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return std::any_of(m_events.begin(), m_events.end(),
                           [&prefix](const std::string &event) { return event.rfind(prefix, 0) == 0; });
    }
    int count(const std::string &prefix) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(std::count_if(m_events.begin(), m_events.end(), [&prefix](const std::string &event)
                                              { return event.rfind(prefix, 0) == 0; }));
    }
    std::string all() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::string joined;
        for (const std::string &event : m_events)
        {
            joined += event + "; ";
        }
        return joined;
    }

private:
    mutable std::mutex m_mutex;
    std::vector<std::string> m_events;
};

class EventRecordLog : public Log
{
public:
    explicit EventRecordLog(EventRecord &record) : m_record(record) {}
    void clear() override {}
    void backup() override {}
    void onIncoming(const std::string &) override {}
    void onOutgoing(const std::string &) override {}
    void onEvent(const std::string &text) override { m_record.add(text); }

private:
    EventRecord &m_record;
};

class EventRecordLogFactory : public LogFactory
{
public:
    explicit EventRecordLogFactory(EventRecord &record) : m_record(record) {}
    Log *create() override { return new EventRecordLog(m_record); }
    Log *create(const SessionID &) override { return new EventRecordLog(m_record); }
    void destroy(Log *log) override { delete log; }

private:
    EventRecord &m_record;
};

// The system call a thread of this process is blocked in, with its first three arguments: call -1 for none, -2 once the
// thread has ended.
struct BlockedCall
{
    long call = -1;
    unsigned long arguments[3] = {0, 0, 0};
};

BlockedCall blockedIn(pid_t tid)
{
    std::ifstream file("/proc/self/task/" + std::to_string(tid) + "/syscall");
    std::string number;
    BlockedCall blocked;
    if (!(file >> number))
    {
        blocked.call = -2;
        return blocked;
    }
    std::string argument;
    for (unsigned long &value : blocked.arguments)
    {
        if (number == "running" || !(file >> argument))
        {
            return BlockedCall{};
        }
        value = std::strtoul(argument.c_str(), nullptr, 16);
    }
    blocked.call = std::strtol(number.c_str(), nullptr, 10);
    return blocked;
}

// The threads of this process.
std::vector<pid_t> threadIds()
{
    std::vector<pid_t> tids;
    if (DIR *dir = ::opendir("/proc/self/task"))
    {
        while (const dirent *entry = ::readdir(dir))
        {
            if (entry->d_name[0] != '.')
            {
                tids.push_back(static_cast<pid_t>(std::atoi(entry->d_name)));
            }
        }
        ::closedir(dir);
    }
    return tids;
}

// A thread of this process blocked in a system call the filter accepts; 0 if there is none within the limit.
pid_t threadBlockedIn(const std::function<bool(pid_t, const BlockedCall &)> &filter, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    for (;;)
    {
        for (const pid_t tid : threadIds())
        {
            const BlockedCall blocked = blockedIn(tid);
            if (blocked.call >= 0 && filter(tid, blocked))
            {
                return tid;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// poll() or ppoll(), where a thread stepping a handshake on a non-blocking socket waits.
bool isPoll(long call)
{
#ifdef SYS_poll
    if (call == SYS_poll)
    {
        return true;
    }
#endif
    return call == SYS_ppoll;
}

// Sends the thread SIGUSR1 and waits, up to two seconds, for the handler to have run.
bool signalAndWait(pid_t tid)
{
    const int before = signalsHandled;
    return ::tgkill(::getpid(), tid, SIGUSR1) == 0 &&
           waitUntil([before]() { return signalsHandled > before; }, std::chrono::seconds(2));
}

// If the thread goes on after a signal, signals it once more when it is blocked again, wherever the attempt then waits,
// so that a wait following the interrupted call is interrupted too.
void signalAgainOnceBlocked(pid_t tid)
{
    long call = -1;
    waitUntil(
        [tid, &call]()
        {
            call = blockedIn(tid).call;
            return call >= 0 || call == -2;
        },
        std::chrono::seconds(2));
    if (call >= 0)
    {
        CHECK(signalAndWait(tid));
    }
}

// A loopback listener that accepts only when the test asks. Its accept queue can be filled with connections the test
// makes and leaves there: Linux then drops the SYN of the next connection, so a blocking connect() to it waits,
// resending the SYN, first after a second and then at growing intervals, until drain() makes room.
class QueueListener
{
public:
    explicit QueueListener(bool fill)
    {
        m_listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_listener, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        ::listen(m_listener, 1);
        socklen_t length = sizeof(address);
        ::getsockname(m_listener, reinterpret_cast<sockaddr *>(&address), &length);
        m_port = ntohs(address.sin_port);
        // Until a connection is not let in within 300 ms: on loopback, that is a dropped SYN.
        for (int i = 0; fill && !m_full && i < 8; ++i)
        {
            const int filler = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
            ::connect(filler, reinterpret_cast<sockaddr *>(&address), sizeof(address));
            pollfd ready{filler, POLLOUT, 0};
            int error = -1;
            socklen_t size = sizeof(error);
            if (::poll(&ready, 1, 300) == 1 && ::getsockopt(filler, SOL_SOCKET, SO_ERROR, &error, &size) == 0 &&
                error == 0)
            {
                m_fillers.push_back(filler);
            }
            else
            {
                ::close(filler);
                m_full = true;
            }
        }
    }
    ~QueueListener()
    {
        for (int fd : m_fillers)
        {
            ::close(fd);
        }
        for (int fd : m_accepted)
        {
            ::close(fd);
        }
        ::close(m_listener);
    }
    QueueListener(const QueueListener &) = delete;
    QueueListener &operator=(const QueueListener &) = delete;

    int port() const { return m_port; }
    bool full() const { return m_full; }

    // Accepts and closes the connections filling the queue, first in, first out, so the next SYN is let in.
    void drain()
    {
        for (int filler : m_fillers)
        {
            pollfd ready{m_listener, POLLIN, 0};
            if (::poll(&ready, 1, 1000) == 1)
            {
                const int accepted = ::accept(m_listener, nullptr, nullptr);
                if (accepted >= 0)
                {
                    ::close(accepted);
                }
            }
            ::close(filler);
        }
        m_fillers.clear();
    }

    // The next connection, accepted within the limit; -1 if none comes.
    int acceptNext(std::chrono::milliseconds limit)
    {
        pollfd ready{m_listener, POLLIN, 0};
        if (::poll(&ready, 1, static_cast<int>(limit.count())) != 1)
        {
            return -1;
        }
        const int accepted = ::accept(m_listener, nullptr, nullptr);
        if (accepted >= 0)
        {
            m_accepted.push_back(accepted);
        }
        return accepted;
    }

private:
    int m_listener = -1;
    int m_port = 0;
    bool m_full = false;
    std::vector<int> m_fillers;
    std::vector<int> m_accepted;
};

std::unique_ptr<SessionSettings> signalledInitiatorSettings(int port, const std::string &sender, bool tls,
                                                            int reconnectInterval = 30,
                                                            const std::string &host = "127.0.0.1",
                                                            const std::string &extra = "")
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=" << host << "\nSocketConnectPort=" << port
           << "\nReconnectInterval=" << reconnectInterval
           << "\nHeartBtInt=30\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n"
           << extra;
#if (HAVE_SSL > 0)
    if (tls)
    {
        config << "CertificationAuthoritiesFile=" << certPath("certs/cacert.pem") << "\n"
               << "ClientCertificateFile=" << certPath("127_0_0_1_client.crt") << "\n"
               << "ClientCertificateKeyFile=" << certPath("127_0_0_1_client.key") << "\nCertificateVerifyLevel=0\n";
    }
#else
    (void)tls;
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << sender << "\nTargetCompID=SIGNALLER\n";
    return std::make_unique<SessionSettings>(config);
}

// Everything an initiator and its threads use, heap-held: leaked if a stop() does not return, so that nothing is
// destroyed under a thread still running.
template <class Transport> struct SignalledInitiator
{
    NullApplication application;
    MemoryStoreFactory factory;
    EventRecord events;
    EventRecordLogFactory logs{events};
    std::unique_ptr<SessionSettings> settings;
    std::unique_ptr<Transport> initiator;
};

// Stops the initiator within five seconds: an attempt the signal left running must still end when the initiator is
// stopped. False, with the rig let go, if the stop() does not return.
template <class Transport> bool stopsWithin(std::unique_ptr<SignalledInitiator<Transport>> &rig)
{
    Transport &initiator = *rig->initiator;
    if (returnsWithin([&initiator]() { initiator.stop(true); }, std::chrono::seconds(5)))
    {
        return true;
    }
    (void)rig.release(); // its connection thread may still run on it
    return false;
}

// The connection thread's attempt to connect waits on a listener whose queue is full, and is signalled there, then
// again in whatever it waits on next. Then either the listener makes room, and the attempt must connect -- before, it
// failed at once, "Connection failed", and the session waited out its ReconnectInterval of 30 s -- or the initiator is
// stopped, which must end the attempt, failed, as promptly as it ends an uninterrupted connect().
template <class Transport> void checkASignalInConnect(const std::string &sender, bool tls, bool stop)
{
    IgnoredSignal usr1(countSignal);
    REQUIRE(usr1.installed());
    QueueListener listener(true);
    REQUIRE(listener.full());
    auto rig = std::make_unique<SignalledInitiator<Transport>>();
    rig->settings = signalledInitiatorSettings(listener.port(), sender, tls);
    rig->initiator = std::make_unique<Transport>(rig->application, rig->factory, *rig->settings, rig->logs);
    auto stopOnExit = sg::make_scope_guard(
        [&rig]()
        {
            if (rig)
            {
                rig->initiator->stop(true);
            }
        });
    const std::vector<pid_t> before = threadIds();
    rig->initiator->start();

    // The thread waits in connect() itself while socket_connect() connects a blocking socket, and in poll() since it
    // connects without blocking (#288): found in either, as a thread the initiator started.
    const pid_t tid = threadBlockedIn(
        [&before](pid_t tid, const BlockedCall &blocked)
        {
            return std::find(before.begin(), before.end(), tid) == before.end() &&
                   (blocked.call == SYS_connect || (isPoll(blocked.call) && blocked.arguments[1] == 1));
        },
        std::chrono::seconds(5));
    REQUIRE(tid != 0);
    REQUIRE(signalAndWait(tid));
    signalAgainOnceBlocked(tid);

    if (stop)
    {
        const bool stopped = stopsWithin(rig);
        if (!stopped)
        {
            FAIL("stop() did not end the interrupted connect()");
        }
        INFO("events: " << rig->events.all());
        CHECK(rig->events.has("Connection failed"));
        CHECK_FALSE(rig->events.has("Connection succeeded"));
        return;
    }

    listener.drain();
    const int accepted = listener.acceptNext(std::chrono::seconds(10));
    INFO("events: " << rig->events.all());
    REQUIRE(accepted >= 0);
    // What arrives: the Logon, or over TLS the ClientHello's first record.
    std::string received;
    const bool arrived = waitUntil(
        [&]()
        {
            char buffer[4096];
            const ssize_t n = ::recv(accepted, buffer, sizeof(buffer), MSG_DONTWAIT);
            if (n > 0)
            {
                received.append(buffer, static_cast<std::size_t>(n));
            }
            return tls ? !received.empty() : received.find("\00135=A\001") != std::string::npos;
        },
        std::chrono::seconds(10));
    CHECK(arrived);
    if (tls)
    {
        CHECK((!received.empty() && received[0] == '\x16')); // a TLS handshake record
    }
    else
    {
        // The connection's socket blocks again, as it did before its connect().
        const int initiatorEnd = findConnectedSocket(-1, listener.port(), accepted);
        REQUIRE(initiatorEnd >= 0);
        CHECK((::fcntl(initiatorEnd, F_GETFL) & O_NONBLOCK) == 0);
    }
    CHECK_FALSE(rig->events.has("Connection failed"));
}

// socket_connect() itself, on a socket shut down before its connect(), as a threaded initiator's stop() shuts down
// every connection thread's socket, a thread yet to connect included. The call must report a failure, ENOTCONN: not a
// connection, nor, as before #249, an interrupted call (EINTR). A blocking connect() went ahead on such a socket and
// waited for the server, so the call is signalled if it blocks there; since #288 it returns at once.
void checkAConnectOnAShutDownSocket()
{
    IgnoredSignal usr1(countSignal);
    REQUIRE(usr1.installed());
    QueueListener listener(true);
    REQUIRE(listener.full());
    const int port = listener.port();
    const socket_handle connecting = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(connecting >= 0);
    ::shutdown(connecting, SHUT_RDWR); // fails, the socket not being connected, and marks it shut down all the same

    // Shared with the calling thread, which is let go, with the socket, if the call does not return.
    struct Outcome
    {
        std::atomic<bool> returned{false};
        int result = 0;
        int error = 0;
    };
    const auto outcome = std::make_shared<Outcome>();
    std::thread caller(
        [connecting, port, outcome]()
        {
            outcome->result = socket_connect(connecting, "127.0.0.1", port);
            outcome->error = errno;
            outcome->returned = true;
        });
    const auto returned = [&outcome]() { return outcome->returned.load(); };
    pid_t tid = 0;
    waitUntil(
        [&]()
        {
            tid = threadBlockedIn(
                [connecting](pid_t, const BlockedCall &blocked)
                {
                    return blocked.call == SYS_connect &&
                           blocked.arguments[0] == static_cast<unsigned long>(connecting);
                },
                std::chrono::milliseconds(0));
            return tid != 0 || returned();
        },
        std::chrono::seconds(5));
    if (tid != 0)
    {
        CHECK(signalAndWait(tid));
    }
    if (!waitUntil(returned, std::chrono::seconds(5)))
    {
        // Still waiting: a second shutdown() resets an attempt under way, and room in the queue lets one in.
        ::shutdown(connecting, SHUT_RDWR);
        listener.drain();
        waitUntil(returned, std::chrono::seconds(5));
    }
    if (!outcome->returned)
    {
        caller.detach();
        FAIL("socket_connect() did not return");
    }
    caller.join();
    ::close(connecting);
    INFO("socket_connect() returned " << outcome->result << ", errno " << outcome->error);
    CHECK(outcome->result == -1);
    CHECK(outcome->error == ENOTCONN);
}

#if (HAVE_SSL > 0)
// The TLS initiator's connection thread, its ClientHello sent, is signalled where it waits for the server's reply, then
// again in whatever it waits on next. Then either the test answers, and the handshake must complete and carry the Logon
// -- before, the first signal failed it, "SSL_connect failed with SSL error 2" -- or the initiator is stopped, which
// must end the handshake as promptly as it ends an uninterrupted one. The thread waits in a read on its socket while
// the handshake runs on a blocking socket, and in poll() since the handshake is stepped (#248): it is found in either,
// as a thread the initiator started.
void checkASignalInTheHandshake(const std::string &sender, bool stop)
{
    IgnoredSignal usr1(countSignal);
    REQUIRE(usr1.installed());
    QueueListener listener(false);
    const std::vector<pid_t> before = threadIds();
    auto rig = std::make_unique<SignalledInitiator<ThreadedSSLSocketInitiator>>();
    rig->settings = signalledInitiatorSettings(listener.port(), sender, true);
    rig->initiator =
        std::make_unique<ThreadedSSLSocketInitiator>(rig->application, rig->factory, *rig->settings, rig->logs);
    auto stopOnExit = sg::make_scope_guard(
        [&rig]()
        {
            if (rig)
            {
                rig->initiator->stop(true);
            }
        });
    rig->initiator->start();

    const int server = listener.acceptNext(std::chrono::seconds(5));
    REQUIRE(server >= 0);
    const int port = listener.port();
    const pid_t tid = threadBlockedIn(
        [port, &before](pid_t tid, const BlockedCall &blocked)
        {
            if (std::find(before.begin(), before.end(), tid) != before.end())
            {
                return false;
            }
            const bool reading =
                blocked.call == SYS_read || blocked.call == SYS_recvfrom || blocked.call == SYS_recvmsg;
            return (reading && portOf(static_cast<int>(blocked.arguments[0]), true) == port) ||
                   (isPoll(blocked.call) && blocked.arguments[1] == 1);
        },
        std::chrono::seconds(5));
    REQUIRE(tid != 0);
    REQUIRE(signalAndWait(tid));
    signalAgainOnceBlocked(tid);

    if (stop)
    {
        const bool stopped = stopsWithin(rig);
        if (!stopped)
        {
            FAIL("stop() did not end the interrupted handshake");
        }
        INFO("events: " << rig->events.all());
        CHECK(rig->events.has("SSL_connect failed"));
        CHECK_FALSE(rig->events.has("Connection succeeded"));
        return;
    }

    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    REQUIRE(ctx != nullptr);
    auto freeContext = sg::make_scope_guard([ctx]() { SSL_CTX_free(ctx); });
    REQUIRE(SSL_CTX_use_certificate_file(ctx, certPath("127_0_0_1_server.crt").c_str(), SSL_FILETYPE_PEM) == 1);
    REQUIRE(SSL_CTX_use_PrivateKey_file(ctx, certPath("127_0_0_1_server.key").c_str(), SSL_FILETYPE_PEM) == 1);
    // Each read bounded, so that a connection the initiator has dropped fails here rather than hangs.
    const timeval readLimit{10, 0};
    ::setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, &readLimit, sizeof(readLimit));
    SSL *ssl = SSL_new(ctx);
    REQUIRE(ssl != nullptr);
    auto freeSsl = sg::make_scope_guard([ssl]() { SSL_free(ssl); });
    SSL_set_fd(ssl, server);
    const int handshake = SSL_accept(ssl);
    std::string received;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (handshake == 1 && received.find("\00135=A\001") == std::string::npos &&
           std::chrono::steady_clock::now() < deadline)
    {
        char buffer[4096];
        const int n = SSL_read(ssl, buffer, sizeof(buffer));
        if (n > 0)
        {
            received.append(buffer, static_cast<std::size_t>(n));
        }
        else if (SSL_get_error(ssl, n) != SSL_ERROR_WANT_READ)
        {
            break;
        }
    }
    ERR_clear_error();
    INFO("events: " << rig->events.all());
    CHECK(handshake == 1);
    CHECK(received.find("\00135=A\001") != std::string::npos);
    CHECK_FALSE(rig->events.has("SSL_connect failed"));
    // The connection's socket blocks again, as it did before the handshake.
    const int initiatorEnd = findConnectedSocket(-1, port, server);
    REQUIRE(initiatorEnd >= 0);
    CHECK((::fcntl(initiatorEnd, F_GETFL) & O_NONBLOCK) == 0);
}

// A server that accepts the connection and never answers the ClientHello, as a proxy in front of a server that is down
// can: the TLS initiator must give the handshake up after ten seconds, as the reactor initiator and the TLS acceptors
// do, and the session try again after its ReconnectInterval. Before, the connection thread waited in SSL_connect() for
// as long as the initiator ran, and the session never reconnected (#248).
void checkASilentServerEndsTheHandshake()
{
    QueueListener listener(false);
    auto rig = std::make_unique<SignalledInitiator<ThreadedSSLSocketInitiator>>();
    rig->settings = signalledInitiatorSettings(listener.port(), "SILENTSERVER", true, 1);
    rig->initiator =
        std::make_unique<ThreadedSSLSocketInitiator>(rig->application, rig->factory, *rig->settings, rig->logs);
    auto stopOnExit = sg::make_scope_guard(
        [&rig]()
        {
            if (rig)
            {
                rig->initiator->stop(true);
            }
        });
    rig->initiator->start();

    REQUIRE(listener.acceptNext(std::chrono::seconds(5)) >= 0);
    const auto first = std::chrono::steady_clock::now();
    // Ten seconds for the handshake, a ReconnectInterval of one, and room for a loaded machine.
    const int second = listener.acceptNext(std::chrono::seconds(15));
    const auto elapsed = std::chrono::steady_clock::now() - first;
    INFO("events: " << rig->events.all());
    CHECK(second >= 0);
    CHECK(rig->events.has("SSL Handshake took too long to complete"));
    // Not before its deadline.
    CHECK(elapsed >= std::chrono::seconds(9));
}
#endif
} // namespace

TEST_CASE("ThreadedInitiatorSignalTests")
{
    SECTION("aSignalInConnectLeavesAThreadedInitiatorsAttemptRunning")
    {
        checkASignalInConnect<ThreadedSocketInitiator>("SIGCONNECT", false, false);
    }
    SECTION("aStopEndsAThreadedInitiatorsInterruptedConnect")
    {
        checkASignalInConnect<ThreadedSocketInitiator>("SIGCONNECTSTOP", false, true);
    }
    SECTION("aConnectOnASocketShutDownBeforeItReportsNoConnection") { checkAConnectOnAShutDownSocket(); }
#if (HAVE_SSL > 0)
    SECTION("aSignalInConnectLeavesATlsInitiatorsAttemptRunning")
    {
        checkASignalInConnect<ThreadedSSLSocketInitiator>("SIGTLSCONNECT", true, false);
    }
    SECTION("aStopEndsATlsInitiatorsInterruptedConnect")
    {
        checkASignalInConnect<ThreadedSSLSocketInitiator>("SIGTLSCONNECTSTOP", true, true);
    }
    SECTION("aSignalInTheHandshakeLeavesATlsInitiatorsAttemptRunning")
    {
        checkASignalInTheHandshake("SIGHANDSHAKE", false);
    }
    SECTION("aStopEndsATlsInitiatorsInterruptedHandshake") { checkASignalInTheHandshake("SIGHANDSHAKESTOP", true); }
#endif
}

#if (HAVE_SSL > 0)
TEST_CASE("ThreadedTlsInitiatorHandshakeDeadlineTests")
{
    SECTION("aSilentServerEndsATlsInitiatorsHandshakeAndTheSessionTriesAgain") { checkASilentServerEndsTheHandshake(); }
}
#endif

// The test's hold on a connection thread before its connect() (#288), and host names only the tests resolve (#245).
// socket_connect() resolves a SocketConnectHost that is not an address with gethostbyname_r(), as the initiators
// resolve a SocketConnectSourceHost, and this definition, ut's own, takes the library's calls over: it passes each on
// to the next definition, the C library's or a sanitizer's, after a delay only while a test sets one. It resolves
// testSourceName to 127.0.0.2, an address of this host other than the one it connects to 127.0.0.1 from, and
// unresolvableName to nothing, as the C library does a name it cannot find, so neither asks a name server.
namespace
{
std::atomic<int> lookupDelayMs{0};
std::atomic<int> lookupsHeld{0};
const char *const testSourceName = "source.quickfix.invalid";
const char *const unresolvableName = "unresolvable.quickfix.invalid";
} // namespace

extern "C" int gethostbyname_r(const char *name, hostent *ret, char *buf, size_t buflen, hostent **result,
                               int *h_errnop)
{
    using Real = int (*)(const char *, hostent *, char *, size_t, hostent **, int *);
    static const Real real = reinterpret_cast<Real>(::dlsym(RTLD_NEXT, "gethostbyname_r"));
    if (const int delay = lookupDelayMs.load())
    {
        ++lookupsHeld;
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    }
    if (name != nullptr && std::strcmp(name, testSourceName) == 0)
    {
        return real("127.0.0.2", ret, buf, buflen, result, h_errnop);
    }
    if (name != nullptr && std::strcmp(name, unresolvableName) == 0)
    {
        *result = nullptr;
        *h_errnop = HOST_NOT_FOUND;
        return 0;
    }
    return real(name, ret, buf, buflen, result, h_errnop);
}

namespace
{
// A threaded initiator's stop() shuts down every connection thread's socket, a thread yet to connect included: one
// waiting for the transport's lock, or resolving SocketConnectHost. The test holds the thread in that lookup for a
// second and stops the initiator meanwhile; the thread then connects, to a listener whose full queue drops its SYN.
// The stop() must end the attempt as promptly as it ends one under way. Before, the connect() went ahead on the socket
// shut down before it, and stop() waited for it until the kernel gave up on the SYN, about two minutes (#288).
template <class Transport> void checkAStopBeforeConnect(const std::string &sender, bool tls)
{
    QueueListener listener(true);
    REQUIRE(listener.full());
    auto rig = std::make_unique<SignalledInitiator<Transport>>();
    rig->settings = signalledInitiatorSettings(listener.port(), sender, tls, 30, "localhost");
    rig->initiator = std::make_unique<Transport>(rig->application, rig->factory, *rig->settings, rig->logs);
    auto stopOnExit = sg::make_scope_guard(
        [&rig]()
        {
            if (rig)
            {
                rig->initiator->stop(true);
            }
        });
    const int held = lookupsHeld;
    lookupDelayMs = 1000;
    auto noDelay = sg::make_scope_guard([]() { lookupDelayMs = 0; });
    rig->initiator->start();
    REQUIRE(waitUntil([held]() { return lookupsHeld > held; }, std::chrono::seconds(5)));

    const bool stopped = stopsWithin(rig);
    if (!stopped)
    {
        FAIL("stop() waited for an attempt it had shut down before its connect()");
    }
    INFO("events: " << rig->events.all());
    CHECK(rig->events.has("Connection failed"));
    CHECK_FALSE(rig->events.has("Connection succeeded"));
}
} // namespace

namespace
{
// socket_connect() to 127.0.0.1, on a thread of its own, so that a call that does not return in time fails the test
// rather than holding it: after five seconds its attempt is reset by a shutdown(), and if even that does not end the
// call within five more, the thread is let go with the outcome it shares, and the caller must leave the socket open.
struct ConnectCall
{
    std::atomic<bool> returned{false};
    bool inTime = false;
    int result = 0;
    int error = 0;
    double seconds = 0;
};

// With seconds, the call that gives up after them.
std::shared_ptr<ConnectCall> connectOnAThread(socket_handle socket, int port, int seconds = 0)
{
    auto call = std::make_shared<ConnectCall>();
    std::thread caller(
        [socket, port, seconds, call]()
        {
            const auto start = std::chrono::steady_clock::now();
            call->result = seconds ? socket_connect(socket, "127.0.0.1", port, seconds)
                                   : socket_connect(socket, "127.0.0.1", port);
            call->error = errno;
            call->seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            call->returned = true;
        });
    const auto returned = [&call]() { return call->returned.load(); };
    call->inTime = waitUntil(returned, std::chrono::seconds(5));
    if (!call->inTime)
    {
        ::shutdown(socket, SHUT_RDWR);
        waitUntil(returned, std::chrono::seconds(5));
    }
    if (call->returned)
    {
        caller.join();
    }
    else
    {
        caller.detach();
    }
    return call;
}

// A blocking socket's send timeout (SO_SNDTIMEO) bounds its connect(), which then fails with EINPROGRESS (socket(7)).
// Since socket_connect() waits in poll() (#288), which the timeout does not bound, it bounds that wait itself. The
// listener's full queue drops the SYN, so nothing answers within the half second.
void checkASendTimeoutBoundsAConnect()
{
    QueueListener listener(true);
    REQUIRE(listener.full());
    const socket_handle connecting = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(connecting >= 0);
    const timeval timeout = {0, 500000};
    REQUIRE(::setsockopt(connecting, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0);
    const auto call = connectOnAThread(connecting, listener.port());
    if (!call->returned)
    {
        FAIL("socket_connect() did not return");
    }
    ::close(connecting);
    INFO("socket_connect() returned " << call->result << ", errno " << call->error << ", after " << call->seconds
                                      << " s");
    CHECK(call->inTime);
    CHECK(call->result == -1);
    CHECK(call->error == EINPROGRESS);
    CHECK(call->seconds >= 0.45);
}

// A non-blocking socket's connect() returns at once, EINPROGRESS while the connection is made, and the socket stays
// non-blocking: its caller waits for the outcome, as SocketConnector does.
void checkANonBlockingConnectReturnsAtOnce()
{
    QueueListener listener(true);
    REQUIRE(listener.full());
    const socket_handle connecting = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    REQUIRE(connecting >= 0);
    const auto call = connectOnAThread(connecting, listener.port());
    if (!call->returned)
    {
        FAIL("socket_connect() did not return");
    }
    const int flags = ::fcntl(connecting, F_GETFL);
    ::close(connecting);
    INFO("socket_connect() returned " << call->result << ", errno " << call->error << ", after " << call->seconds
                                      << " s");
    CHECK(call->inTime);
    CHECK(call->result == -1);
    CHECK(call->error == EINPROGRESS);
    CHECK(call->seconds < 1);
    CHECK((flags & O_NONBLOCK) != 0);
}

// The call with a limit gives up after it, and puts back the send timeout that it uses for that (#370).
void checkAConnectWithALimitGivesUp()
{
    QueueListener listener(true);
    REQUIRE(listener.full());
    const socket_handle connecting = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(connecting >= 0);
    timeval timeout = {7, 0};
    REQUIRE(::setsockopt(connecting, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0);
    const auto call = connectOnAThread(connecting, listener.port(), 1);
    if (!call->returned)
    {
        FAIL("socket_connect() did not return");
    }
    timeout = {0, 0};
    socklen_t size = sizeof(timeout);
    ::getsockopt(connecting, SOL_SOCKET, SO_SNDTIMEO, &timeout, &size);
    ::close(connecting);
    INFO("socket_connect() returned " << call->result << ", errno " << call->error << ", after " << call->seconds
                                      << " s");
    CHECK(call->inTime);
    CHECK(call->result == -1);
    CHECK(call->error == ETIMEDOUT);
    CHECK(call->seconds >= 0.95);
    CHECK(timeout.tv_sec == 7);
}

// One that fails for another reason does not claim to have timed out.
void checkAnUnresolvedNameIsNoTimeout()
{
    const socket_handle connecting = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(connecting >= 0);
    errno = EINPROGRESS;
    const int result = socket_connect(connecting, unresolvableName, 1, 1);
    const int error = errno;
    ::close(connecting);
    CHECK(result == -1);
    CHECK(error != ETIMEDOUT);
}

// A host that does not answer: an attempt to connect ends after the session's LogonTimeout, with the reason in its log.
// It lasted until the kernel gave up, over two minutes, and no other host was tried before (#370).
template <class Transport> void checkAnAttemptIsGivenUp(const std::string &sender, bool tls)
{
    QueueListener listener(true);
    REQUIRE(listener.full());
    auto rig = std::make_unique<SignalledInitiator<Transport>>();
    rig->settings = signalledInitiatorSettings(listener.port(), sender, tls, 30, "127.0.0.1", "LogonTimeout=1\n");
    rig->initiator = std::make_unique<Transport>(rig->application, rig->factory, *rig->settings, rig->logs);
    auto stopOnExit = sg::make_scope_guard([&rig]() { rig->initiator->stop(true); });
    const auto start = std::chrono::steady_clock::now();
    rig->initiator->start();
    const bool gaveUp = waitUntil([&rig]() { return rig->events.has("Connection failed"); }, std::chrono::seconds(10));
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    INFO("after " << seconds << " s, events: " << rig->events.all());
    CHECK(gaveUp);
    CHECK(seconds >= 0.95);
    CHECK(rig->events.count("Timed out waiting for the connection") == 1);
}
} // namespace

TEST_CASE("InitiatorConnectTimeoutTests")
{
    SECTION("theReactor") { checkAnAttemptIsGivenUp<SocketInitiator>("GIVEUP", false); }
    SECTION("theThreadedTransport") { checkAnAttemptIsGivenUp<ThreadedSocketInitiator>("TGIVEUP", false); }
#if (HAVE_SSL > 0)
    SECTION("theSSLReactor") { checkAnAttemptIsGivenUp<SSLSocketInitiator>("SGIVEUP", true); }
    SECTION("theThreadedSSLTransport") { checkAnAttemptIsGivenUp<ThreadedSSLSocketInitiator>("TSGIVEUP", true); }
#endif
}

TEST_CASE("SocketConnectTests")
{
    SECTION("aConnectWithALimitGivesUp") { checkAConnectWithALimitGivesUp(); }
    SECTION("anUnresolvedNameIsNoTimeout") { checkAnUnresolvedNameIsNoTimeout(); }
    SECTION("aSendTimeoutBoundsABlockingSocketsConnect") { checkASendTimeoutBoundsAConnect(); }
    SECTION("aNonBlockingSocketsConnectReturnsAtOnce") { checkANonBlockingConnectReturnsAtOnce(); }
}

TEST_CASE("ThreadedInitiatorStopBeforeConnectTests")
{
    SECTION("aStopBeforeAThreadedInitiatorsConnectEndsTheAttempt")
    {
        checkAStopBeforeConnect<ThreadedSocketInitiator>("STOPFIRST", false);
    }
#if (HAVE_SSL > 0)
    SECTION("aStopBeforeATlsInitiatorsConnectEndsTheAttempt")
    {
        checkAStopBeforeConnect<ThreadedSSLSocketInitiator>("TLSSTOPFIRST", true);
    }
#endif
}

// #245: an initiator's source, SocketConnectSourceHost and SocketConnectSourcePort. The reactor initiators and
// ThreadedSocketInitiator went on with an attempt whose bind had failed, from a port the system chose; socket_bind()
// made a host name 255.255.255.255, which Linux binds as "use the device's address", so the name had no effect; and
// ThreadedSSLSocketInitiator never bound at all. A source that cannot be resolved, bound, or connected from must fail
// each attempt, with the reason in the session's log, and leave no descriptor behind; one that can must be where the
// connection comes from.
namespace
{
// Where a connected socket's peer is, as "address:port".
std::string peerOf(int fd)
{
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    if (::getpeername(fd, reinterpret_cast<sockaddr *>(&address), &length) != 0)
    {
        return "nowhere";
    }
    char text[INET_ADDRSTRLEN] = {};
    ::inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text));
    return std::string(text) + ":" + std::to_string(ntohs(address.sin_port));
}

// A socket bound to 127.0.0.1 and a port the system picks, with SO_REUSEADDR if reuse; -1 if it cannot be bound.
int boundSocket(bool reuse)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const int on = 1;
    if (reuse)
    {
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&local), sizeof(local)) != 0)
    {
        ::close(fd);
        return -1;
    }
    return fd;
}

// Whether the peer closes the connection within the limit: the end of the stream, its FIN, rather than a reset.
bool readsToEndWithin(int fd, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    char buffer[4096];
    for (;;)
    {
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        pollfd ready{fd, POLLIN, 0};
        if (left <= 0 || ::poll(&ready, 1, static_cast<int>(left)) != 1)
        {
            return false;
        }
        const ssize_t got = ::read(fd, buffer, sizeof(buffer));
        if (got == 0)
        {
            return true;
        }
        if (got < 0 && errno != EINTR)
        {
            return false;
        }
    }
}

std::unique_ptr<SessionSettings> sourceSettings(int port, const std::string &sender, bool tls,
                                                const std::string &sourceHost, int sourcePort, int reconnectInterval,
                                                const std::string &extra = "")
{
    return signalledInitiatorSettings(port, sender, tls, reconnectInterval, "127.0.0.1",
                                      "SocketConnectSourceHost=" + sourceHost +
                                          "\nSocketConnectSourcePort=" + std::to_string(sourcePort) + "\n" + extra);
}

// socket_bind() resolves a host name, as socket_connect() does. Before, a name bound as 255.255.255.255, and one that
// resolves nowhere bound just the same.
void checkSocketBindResolvesAName()
{
    const int named = ::socket(AF_INET, SOCK_STREAM, 0);
    const int unresolved = ::socket(AF_INET, SOCK_STREAM, 0);
    auto closeBoth = sg::make_scope_guard(
        [named, unresolved]()
        {
            ::close(named);
            ::close(unresolved);
        });
    REQUIRE(named >= 0);
    REQUIRE(unresolved >= 0);
    CHECK(socket_bind(named, testSourceName, 0) == 0);
    const char *bound = socket_hostname(named);
    CHECK(std::string(bound ? bound : "nowhere") == "127.0.0.2");
    errno = 0;
    const int result = socket_bind(unresolved, unresolvableName, 0);
    const int error = errno;
    CHECK(result == -1);
    CHECK(error == EADDRNOTAVAIL);
}

enum class SourceFault
{
    portInUse,      // a socket bound without SO_REUSEADDR holds the port: the bind fails
    connectionMade, // a connection from the port to the listener exists: the bind passes, the connect() fails
    nameUnresolved  // the host name resolves nowhere
};

// Three attempts from a source that cannot be used, a second apart: each must fail, with the reason in the log, and
// connect from nowhere else, and they must leave no descriptor open once the initiator is gone.
template <class Transport> void checkASourceThatFails(const std::string &sender, bool tls, SourceFault fault)
{
    QueueListener listener(false);
    std::string sourceHost = "127.0.0.1";
    int sourcePort = 0;
    std::string reason;
    int holder = -1;
    auto closeHolder = sg::make_scope_guard(
        [&holder]()
        {
            if (holder >= 0)
            {
                ::close(holder);
            }
        });
    switch (fault)
    {
    case SourceFault::portInUse:
        holder = boundSocket(false);
        REQUIRE(holder >= 0);
        sourcePort = portOf(holder, false);
        reason = "Could not bind to source 127.0.0.1:" + std::to_string(sourcePort) + " (errno[" +
                 std::to_string(EADDRINUSE) + "]";
        break;
    case SourceFault::connectionMade:
    {
        holder = boundSocket(true);
        REQUIRE(holder >= 0);
        sourcePort = portOf(holder, false);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(listener.port());
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::connect(holder, reinterpret_cast<sockaddr *>(&to), sizeof(to)) == 0);
        REQUIRE(listener.acceptNext(std::chrono::seconds(1)) >= 0);
        reason = "Could not connect from source 127.0.0.1:" + std::to_string(sourcePort) + " (errno[" +
                 std::to_string(EADDRNOTAVAIL) + "]";
        break;
    }
    case SourceFault::nameUnresolved:
        sourceHost = unresolvableName;
        reason = std::string("Could not resolve source host ") + unresolvableName;
        break;
    }

    const std::size_t descriptors = openDescriptors();
    {
        auto rig = std::make_unique<SignalledInitiator<Transport>>();
        rig->settings = sourceSettings(listener.port(), sender, tls, sourceHost, sourcePort, 1);
        rig->initiator = std::make_unique<Transport>(rig->application, rig->factory, *rig->settings, rig->logs);
        auto stopOnExit = sg::make_scope_guard([&rig]() { rig->initiator->stop(true); });
        rig->initiator->start();
        const bool failed =
            waitUntil([&rig]() { return rig->events.count("Connection failed") >= 3; }, std::chrono::seconds(10));
        INFO("events: " << rig->events.all());
        CHECK(failed);
        CHECK(rig->events.count(reason) >= 3);
        CHECK(listener.acceptNext(std::chrono::milliseconds(0)) == -1);
    }
    CHECK(openDescriptors() == descriptors);
}

// A source given by name: the connection must come from the address the name resolves to, 127.0.0.2 rather than the
// 127.0.0.1 the system would choose, and from the port given.
template <class Transport> void checkANamedSource(const std::string &sender, bool tls)
{
    QueueListener listener(false);
    const int sourcePort = freePort();
    auto rig = std::make_unique<SignalledInitiator<Transport>>();
    rig->settings = sourceSettings(listener.port(), sender, tls, testSourceName, sourcePort, 30);
    rig->initiator = std::make_unique<Transport>(rig->application, rig->factory, *rig->settings, rig->logs);
    auto stopOnExit = sg::make_scope_guard([&rig]() { rig->initiator->stop(true); });
    rig->initiator->start();
    const int accepted = listener.acceptNext(std::chrono::seconds(5));
    INFO("events: " << rig->events.all());
    REQUIRE(accepted >= 0);
    CHECK(peerOf(accepted) == "127.0.0.2:" + std::to_string(sourcePort));
}

// The reconnect after a connection the initiator closed, from the same source port: the initiator's end of that
// connection is in TIME_WAIT, which holds the port for a minute. SO_REUSEADDR lets the bind through, and Linux lets the
// new connection reuse the old one's addresses because the old one used TCP timestamps, as it does by default. Before,
// the bind failed, and the reconnect came from a port the system chose.
void checkAReconnectFromASourcePortInTimeWait()
{
    std::string timestamps = "unknown";
    std::ifstream("/proc/sys/net/ipv4/tcp_timestamps") >> timestamps;
    INFO("net.ipv4.tcp_timestamps = " << timestamps);
    QueueListener listener(false);
    const int sourcePort = freePort();
    const std::string source = "127.0.0.1:" + std::to_string(sourcePort);
    auto rig = std::make_unique<SignalledInitiator<SocketInitiator>>();
    rig->settings = sourceSettings(listener.port(), "TIMEWAIT", false, "127.0.0.1", sourcePort, 1, "LogonTimeout=1\n");
    rig->initiator = std::make_unique<SocketInitiator>(rig->application, rig->factory, *rig->settings, rig->logs);
    auto stopOnExit = sg::make_scope_guard([&rig]() { rig->initiator->stop(true); });
    rig->initiator->start();
    const int first = listener.acceptNext(std::chrono::seconds(5));
    REQUIRE(first >= 0);
    CHECK(peerOf(first) == source);
    // Nothing answers the Logon, so the initiator closes the connection when its logon times out. Its FIN reaches the
    // listener first, and only then the listener's, which leaves the initiator's end in TIME_WAIT.
    REQUIRE(readsToEndWithin(first, std::chrono::seconds(5)));
    ::shutdown(first, SHUT_RDWR);
    const int second = listener.acceptNext(std::chrono::seconds(10));
    INFO("events: " << rig->events.all());
    REQUIRE(second >= 0);
    CHECK(peerOf(second) == source);
}
} // namespace

TEST_CASE("InitiatorSourceTests")
{
    SECTION("socketBindResolvesAHostName") { checkSocketBindResolvesAName(); }
    SECTION("aSourcePortInUseFailsEachAttempt")
    {
        SECTION("SocketInitiator") { checkASourceThatFails<SocketInitiator>("INUSE", false, SourceFault::portInUse); }
        SECTION("ThreadedSocketInitiator")
        {
            checkASourceThatFails<ThreadedSocketInitiator>("TINUSE", false, SourceFault::portInUse);
        }
#if (HAVE_SSL > 0)
        SECTION("SSLSocketInitiator")
        {
            checkASourceThatFails<SSLSocketInitiator>("SINUSE", true, SourceFault::portInUse);
        }
        SECTION("ThreadedSSLSocketInitiator")
        {
            checkASourceThatFails<ThreadedSSLSocketInitiator>("TSINUSE", true, SourceFault::portInUse);
        }
#endif
    }
    SECTION("aConnectionFromTheSourceToThePeerFailsEachAttempt")
    {
        SECTION("SocketInitiator")
        {
            checkASourceThatFails<SocketInitiator>("MADE", false, SourceFault::connectionMade);
        }
        SECTION("ThreadedSocketInitiator")
        {
            checkASourceThatFails<ThreadedSocketInitiator>("TMADE", false, SourceFault::connectionMade);
        }
#if (HAVE_SSL > 0)
        SECTION("SSLSocketInitiator")
        {
            checkASourceThatFails<SSLSocketInitiator>("SMADE", true, SourceFault::connectionMade);
        }
        SECTION("ThreadedSSLSocketInitiator")
        {
            checkASourceThatFails<ThreadedSSLSocketInitiator>("TSMADE", true, SourceFault::connectionMade);
        }
#endif
    }
    SECTION("anUnresolvedSourceNameFailsEachAttempt")
    {
        checkASourceThatFails<SocketInitiator>("UNRESOLVED", false, SourceFault::nameUnresolved);
    }
    SECTION("aNamedSourceIsWhereTheConnectionComesFrom")
    {
        SECTION("SocketInitiator") { checkANamedSource<SocketInitiator>("NAMED", false); }
        SECTION("ThreadedSocketInitiator") { checkANamedSource<ThreadedSocketInitiator>("TNAMED", false); }
#if (HAVE_SSL > 0)
        SECTION("SSLSocketInitiator") { checkANamedSource<SSLSocketInitiator>("SNAMED", true); }
        SECTION("ThreadedSSLSocketInitiator") { checkANamedSource<ThreadedSSLSocketInitiator>("TSNAMED", true); }
#endif
    }
    SECTION("aReconnectTakesASourcePortItsLastConnectionLeftInTimeWait") { checkAReconnectFromASourcePortInTimeWait(); }
}

namespace
{
// A client of an acceptor, plain or TLS, or the accepted end of an initiator's connection: it sends bytes and keeps
// what comes back.
class BindingPeer
{
public:
    BindingPeer(int fd, bool tls) : m_fd(fd)
    {
#if (HAVE_SSL > 0)
        if (tls && m_fd >= 0)
        {
            m_ctx = SSL_CTX_new(TLS_client_method());
            SSL_CTX_set_verify(m_ctx, SSL_VERIFY_NONE, nullptr);
            m_ssl = SSL_new(m_ctx);
            SSL_set_fd(m_ssl, m_fd);
            if (SSL_connect(m_ssl) != 1)
            {
                ERR_clear_error();
                m_closed = true;
            }
        }
#else
        (void)tls;
#endif
        if (m_fd < 0)
        {
            m_closed = true;
        }
    }
    BindingPeer(const BindingPeer &) = delete;
    BindingPeer &operator=(const BindingPeer &) = delete;
    ~BindingPeer()
    {
#if (HAVE_SSL > 0)
        if (m_ssl)
        {
            SSL_free(m_ssl);
        }
        if (m_ctx)
        {
            SSL_CTX_free(m_ctx);
        }
#endif
        if (m_fd >= 0)
        {
            ::close(m_fd);
        }
    }

    bool send(const std::string &bytes)
    {
        if (m_closed)
        {
            return false;
        }
#if (HAVE_SSL > 0)
        if (m_ssl)
        {
            return SSL_write(m_ssl, bytes.data(), static_cast<int>(bytes.size())) == static_cast<int>(bytes.size());
        }
#endif
        return sendAll(m_fd, bytes);
    }

    // Reads until what came back holds `wanted`, the connection closes, or `limit` passes.
    bool readUntil(const std::string &wanted, std::chrono::milliseconds limit)
    {
        const auto end = std::chrono::steady_clock::now() + limit;
        while (m_received.find(wanted) == std::string::npos && !m_closed)
        {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
            if (left <= 0)
            {
                return false;
            }
            bool pending = false;
#if (HAVE_SSL > 0)
            pending = m_ssl && SSL_pending(m_ssl) > 0;
#endif
            if (!pending)
            {
                pollfd readable{m_fd, POLLIN, 0};
                if (::poll(&readable, 1, static_cast<int>(std::min<long long>(left, 50))) <= 0)
                {
                    continue;
                }
            }
            char bytes[4096];
            int count = 0;
#if (HAVE_SSL > 0)
            if (m_ssl)
            {
                count = SSL_read(m_ssl, bytes, sizeof(bytes));
                if (count <= 0 && SSL_get_error(m_ssl, count) == SSL_ERROR_WANT_READ)
                {
                    continue;
                }
                ERR_clear_error();
            }
            else
#endif
            {
                count = static_cast<int>(::recv(m_fd, bytes, sizeof(bytes), 0));
            }
            if (count > 0)
            {
                m_received.append(bytes, count);
            }
            else
            {
                m_closed = true;
            }
        }
        return m_received.find(wanted) != std::string::npos;
    }

    bool closed() const { return m_closed; }
    const std::string &received() const { return m_received; }

private:
    int m_fd;
#if (HAVE_SSL > 0)
    SSL_CTX *m_ctx = nullptr;
    SSL *m_ssl = nullptr;
#endif
    bool m_closed = false;
    std::string m_received;
};

std::string bindingMessage(const std::string &type, const std::string &sender, const std::string &target, int seqNum,
                           bool reset = false, const std::string &testReqID = "")
{
    Message message;
    message.getHeader().setField(BeginString("FIX.4.2"));
    message.getHeader().setField(MsgType(type));
    message.getHeader().setField(SenderCompID(sender));
    message.getHeader().setField(TargetCompID(target));
    message.getHeader().setField(MsgSeqNum(seqNum));
    message.getHeader().setField(SendingTime(UtcTimeStamp::now()));
    if (type == "A")
    {
        message.setField(EncryptMethod(0));
        message.setField(HeartBtInt(30));
        if (reset)
        {
            message.setField(ResetSeqNumFlag(true));
        }
    }
    if (!testReqID.empty())
    {
        message.setField(TestReqID(testReqID));
    }
    return message.toString();
}

// Keeps, per session, the callbacks that ran for it.
class BindingApplication : public NullApplication
{
public:
    void onLogon(const SessionID &id) override { record(id, "onLogon"); }
    void onLogout(const SessionID &id) override { record(id, "onLogout"); }
    void fromAdmin(const Message &message, const SessionID &id)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
    {
        record(id, "fromAdmin " + message.getHeader().getField(FIELD::MsgType));
    }
    void fromApp(const Message &message, const SessionID &id)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType) override
    {
        record(id, "fromApp " + message.getHeader().getField(FIELD::MsgType));
    }
    std::string of(const SessionID &id)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_calls[id.toString()];
    }

private:
    void record(const SessionID &id, const std::string &what)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_calls[id.toString()] += what + "; ";
    }
    std::mutex m_mutex;
    std::map<std::string, std::string> m_calls;
};

std::string bindingCertificates()
{
#if (HAVE_SSL > 0)
    return "ServerCertificateFile=" + certPath("127_0_0_1_server.crt") +
           "\nServerCertificateKeyFile=" + certPath("127_0_0_1_server.key") + "\n";
#else
    return "";
#endif
}

// Two sessions on two ports. A connection to the first port that names the second port's session leaves that session
// as it was, and the second port's own connection then logs it on where it left off.
template <typename AcceptorType> void checkOtherPortsSessionsAreLeftAlone(const std::string &name, bool tls)
{
    BindingApplication application;
    MemoryStoreFactory factory;
    const int first = freePort();
    const int second = freePort();
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nNonStopSession=Y\nUseDataDictionary=N\n"
           << bindingCertificates() << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << name
           << "\nTargetCompID=ONE\nSocketAcceptPort=" << first
           << "\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << name
           << "\nTargetCompID=TWO\nSocketAcceptPort=" << second << "\n";
    SessionSettings settings(config);
    RecordingLogs logs;
    AcceptorType acceptor(application, factory, settings, logs);
    StopOnExit stopOnExit{acceptor};
    acceptor.start();
    const SessionID two("FIX.4.2", name, "TWO");
    Session *session = Session::lookupSession(two);
    REQUIRE(session != nullptr);
    session->setNextSenderMsgSeqNum(5);
    session->setNextTargetMsgSeqNum(5);

    {
        BindingPeer peer(connectTo(first), tls);
        const std::string logon = bindingMessage("A", "TWO", name, 1, true);
        REQUIRE(peer.send(logon + logon));
        CHECK_FALSE(peer.readUntil("\00135=", std::chrono::seconds(5)));
        CHECK(peer.closed());
        // As for a name no session has (#325).
        CHECK(logs.holds("transport event Session not found for incoming message: " + logon));
        CHECK(logs.holds("transport in " + logon));
    }
    // The first port's connection may still be ending on its own thread.
    CHECK(waitUntil([&] { return !Session::isSessionRegistered(two); }, std::chrono::seconds(10)));
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->getExpectedSenderNum() == 5);
    CHECK(session->getExpectedTargetNum() == 5);
    CHECK(application.of(two).empty());

    BindingPeer own(connectTo(second), tls);
    REQUIRE(own.send(bindingMessage("A", "TWO", name, 5)));
    CHECK(own.readUntil("\00135=A\001", std::chrono::seconds(5)));
    CHECK(own.received().find("\00134=5\001") != std::string::npos);
    CHECK(waitUntil([&] { return session->isLoggedOn(); }, std::chrono::seconds(5)));
}

// A live session of an initiator in the same process. A connection to an acceptor's port that names it leaves it as it
// was: it sees none of that connection's messages, and it still answers its own counterparty.
template <typename AcceptorType, typename InitiatorType>
void checkOtherSessionsInTheProcessAreLeftAlone(const std::string &name, bool tls)
{
    BindingApplication application;
    MemoryStoreFactory factory;

    // The initiator's counterparty, run by hand.
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    auto closeListener = sg::make_scope_guard([listener]() { ::close(listener); });
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(listener, 4) == 0);
    socklen_t length = sizeof(address);
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);

    const std::string initiatorName = name + "I";
    const std::string counterparty = name + "C";
    std::stringstream initiatorConfig;
    initiatorConfig << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort="
                    << ntohs(address.sin_port)
                    << "\nReconnectInterval=30\nHeartBtInt=30\nNonStopSession=Y\nUseDataDictionary=N\n"
                    << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << initiatorName
                    << "\nTargetCompID=" << counterparty << "\n";
    SessionSettings initiatorSettings(initiatorConfig);

    const int port = freePort();
    std::stringstream acceptorConfig;
    acceptorConfig << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
                   << "\nNonStopSession=Y\nUseDataDictionary=N\n"
                   << bindingCertificates() << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << name
                   << "\nTargetCompID=PEER\n";
    SessionSettings acceptorSettings(acceptorConfig);

    RecordingLogs logs;
    AcceptorType acceptor(application, factory, acceptorSettings, logs);
    StopOnExit stopOnExit{acceptor};
    acceptor.start();
    InitiatorType initiator(application, factory, initiatorSettings);
    auto stopInitiator = sg::make_scope_guard([&initiator]() { initiator.stop(true); });
    initiator.start();

    pollfd incoming{listener, POLLIN, 0};
    REQUIRE(::poll(&incoming, 1, 10000) == 1);
    BindingPeer own(::accept(listener, nullptr, nullptr), false);
    REQUIRE(own.readUntil("\00135=A\001", std::chrono::seconds(10)));
    REQUIRE(own.send(bindingMessage("A", counterparty, initiatorName, 1)));
    const SessionID live("FIX.4.2", initiatorName, counterparty);
    Session *session = Session::lookupSession(live);
    REQUIRE(session != nullptr);
    // The last of its logon's callbacks, which comes a moment after isLoggedOn() has turned true.
    const std::string before = "fromAdmin A; onLogon; ";
    REQUIRE(waitUntil([&] { return application.of(live) == before; }, std::chrono::seconds(10)));

    {
        BindingPeer peer(connectTo(port), tls);
        const std::string heartbeat = bindingMessage("0", counterparty, initiatorName, 2);
        REQUIRE(peer.send(heartbeat + bindingMessage("5", counterparty, initiatorName, 2)));
        CHECK_FALSE(peer.readUntil("\00135=", std::chrono::seconds(5)));
        CHECK(peer.closed());
        CHECK(logs.holds("transport event Session not found for incoming message: " + heartbeat));
    }
    // The acceptor's connection may still be ending on its own thread.
    CHECK(waitUntil([&] { return !Session::isSessionRegistered(live); }, std::chrono::seconds(10)));
    CHECK(application.of(live) == before);

    REQUIRE(own.send(bindingMessage("1", counterparty, initiatorName, 2, false, "BINDING")));
    CHECK(own.readUntil("\001112=BINDING\001", std::chrono::seconds(5)));
    CHECK(own.received().find("\00135=5\001") == std::string::npos);
    CHECK_FALSE(own.closed());
    CHECK(session->isLoggedOn());
}
} // namespace

TEST_CASE("ThreadedAcceptorBindingTests")
{
    SECTION("ThreadedSocketAcceptor")
    {
        checkOtherPortsSessionsAreLeftAlone<ThreadedSocketAcceptor>("TBPLAIN", false);
        checkOtherSessionsInTheProcessAreLeftAlone<ThreadedSocketAcceptor, ThreadedSocketInitiator>("TBPLAINS", false);
    }
    SECTION("ThreadedSocketAcceptorBesideASocketInitiator")
    {
        checkOtherSessionsInTheProcessAreLeftAlone<ThreadedSocketAcceptor, SocketInitiator>("TBREACT", false);
    }
#if (HAVE_SSL > 0)
    SECTION("ThreadedSSLSocketAcceptor")
    {
        checkOtherPortsSessionsAreLeftAlone<ThreadedSSLSocketAcceptor>("TBTLS", true);
        checkOtherSessionsInTheProcessAreLeftAlone<ThreadedSSLSocketAcceptor, ThreadedSocketInitiator>("TBTLSS", true);
    }
#endif
}
