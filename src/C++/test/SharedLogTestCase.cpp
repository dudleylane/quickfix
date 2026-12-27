#include "config.h"

#include <FileLog.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <ThreadedSocketAcceptor.h>
#include <ThreadedSocketInitiator.h>
#if (HAVE_SSL > 0)
#include <ThreadedSSLSocketAcceptor.h>
#include <ThreadedSSLSocketInitiator.h>
#include <UtilitySSL.h>
#endif

#include "../scope_guard.hpp"
#include "TestHelper.h"
#include "TestPorts.h"
#include "catch_amalgamated.hpp"

#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <latch>
#include <map>
#include <memory>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace FIX;

// The log of a transport, which LogFactory::create() returns without a session, is called on every thread a threaded
// transport has, and transports that share a FileLogFactory share it. It took no lock, so lines were lost or written
// into each other (GHSA-m7qg-3xj5-4q74).

namespace
{
struct TemporaryDirectory
{
    std::string path = (std::filesystem::temp_directory_path() / "quickfix-ut-log-XXXXXX").string();
    TemporaryDirectory() { REQUIRE(::mkdtemp(path.data()) != nullptr); }
    ~TemporaryDirectory() { std::filesystem::remove_all(path); }
};

// How many lines of a log hold exactly this text after their time stamp.
int linesWith(const std::string &fileName, const std::string &text)
{
    const std::size_t stamp = std::string("YYYYMMDD-HH:MM:SS.nnnnnnnnn : ").size();
    std::ifstream file(fileName);
    int count = 0;
    for (std::string line; std::getline(file, line);)
    {
        count += line.size() == stamp + text.size() && line.compare(stamp, std::string::npos, text) == 0;
    }
    return count;
}

std::string certificates()
{
    const std::string path = TestSettings::specPath + "/../bin/cfg/certs/127_0_0_1_server";
    return "ServerCertificateFile=" + path + ".crt\nServerCertificateKeyFile=" + path + ".key\n";
}

int connectTo(int port)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int attempt = 0; attempt < 250; ++attempt)
    {
        const int client = ::socket(AF_INET, SOCK_STREAM, 0);
        if (::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0)
        {
            return client;
        }
        ::close(client);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
}

std::string logonOf(const std::string &sender)
{
    Message message;
    message.getHeader().setField(BeginString("FIX.4.2"));
    message.getHeader().setField(MsgType("A"));
    message.getHeader().setField(SenderCompID(sender));
    message.getHeader().setField(TargetCompID("NOSESSION"));
    message.getHeader().setField(MsgSeqNum(1));
    message.getHeader().setField(SendingTime(UtcTimeStamp::now()));
    message.setField(EncryptMethod(0));
    message.setField(HeartBtInt(30));
    return message.toString();
}

// Peers connect, to the acceptors in turn, and each sends a Logon that names no session: one alone, then the others
// together. The acceptors' one log has an event and a message for every one of them, each a line of its own.
//
// The first goes alone for ThreadSanitizer: OpenSSL adds the names of its algorithms to a table in a process's first
// handshake, through atomics that the sanitizer cannot see in a library built without it.
template <typename AcceptorType> void checkEveryRefusalIsLogged(const std::string &name, int acceptors, bool tls)
{
    const int peers = 9;
    TemporaryDirectory directory;
    NullApplication application;
    MemoryStoreFactory stores;
    std::vector<std::string> logons;
    for (int i = 0; i < peers; ++i)
    {
        logons.push_back(logonOf("PEER" + std::to_string(i)));
    }

    // One factory for all the acceptors, whose settings name every acceptor's session.
    std::string shared = "[DEFAULT]\nConnectionType=acceptor\nFileLogPath=" + directory.path + "\n";
    for (int i = 0; i < acceptors; ++i)
    {
        shared += "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" + name + std::to_string(i) + "\nTargetCompID=TW\n";
    }
    std::stringstream sharedStream(shared);
    const SessionSettings logSettings(sharedStream);
    FileLogFactory logs(logSettings);
    {
        std::vector<int> ports;
        std::vector<std::unique_ptr<Acceptor>> running;
        auto stopAll = sg::make_scope_guard(
            [&running]()
            {
                for (auto &acceptor : running)
                {
                    acceptor->stop(true);
                }
            });
        for (int i = 0; i < acceptors; ++i)
        {
            ports.push_back(freePort());
            std::stringstream config(
                "[DEFAULT]\nConnectionType=acceptor\nNonStopSession=Y\nUseDataDictionary=N\n" + certificates() +
                "FileLogPath=" + directory.path + "\nSocketAcceptPort=" + std::to_string(ports.back()) +
                "\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" + name + std::to_string(i) + "\nTargetCompID=TW\n");
            running.push_back(std::make_unique<AcceptorType>(application, stores, SessionSettings(config), logs));
            running.back()->start();
        }

        std::latch together(peers - 1);
        std::vector<std::thread> threads;
        std::vector<int> refused(peers, 0);
        const auto beRefused = [&](int i)
        {
            const int fd = connectTo(ports[i % ports.size()]);
#if (HAVE_SSL > 0)
            SSL_CTX *context = tls ? SSL_CTX_new(TLS_client_method()) : nullptr;
            SSL *ssl = tls ? SSL_new(context) : nullptr;
            if (tls)
            {
                SSL_set_fd(ssl, fd);
                SSL_connect(ssl);
            }
#endif
            if (i > 0)
            {
                together.arrive_and_wait();
            }
            const std::string &logon = logons[i];
#if (HAVE_SSL > 0)
            if (tls)
            {
                SSL_write(ssl, logon.data(), static_cast<int>(logon.size()));
            }
            else
#endif
            {
                ::send(fd, logon.data(), logon.size(), MSG_NOSIGNAL);
            }
            pollfd closed{fd, POLLIN, 0};
            char bytes[4096];
            while (::poll(&closed, 1, 10000) == 1)
            {
                if (::recv(fd, bytes, sizeof(bytes), 0) <= 0)
                {
                    refused[i] = 1;
                    break;
                }
            }
#if (HAVE_SSL > 0)
            if (tls)
            {
                SSL_free(ssl);
                SSL_CTX_free(context);
            }
#endif
            ::close(fd);
        };
        beRefused(0);
        for (int i = 1; i < peers; ++i)
        {
            threads.emplace_back(beRefused, i);
        }
        for (std::thread &thread : threads)
        {
            thread.join();
        }
        CHECK(refused == std::vector<int>(peers, 1));
    }

    for (const std::string &logon : logons)
    {
        CHECK(linesWith(directory.path + "/GLOBAL.event.current.log",
                        "Session not found for incoming message: " + logon) == 1);
        CHECK(linesWith(directory.path + "/GLOBAL.messages.current.log", logon) == 1);
    }
}

// How many lines of a log begin with this text after their time stamp, for an event whose end varies.
int linesBeginningWith(const std::string &fileName, const std::string &text)
{
    const std::size_t stamp = std::string("YYYYMMDD-HH:MM:SS.nnnnnnnnn : ").size();
    std::ifstream file(fileName);
    int count = 0;
    for (std::string line; std::getline(file, line);)
    {
        count += line.size() >= stamp + text.size() && line.compare(stamp, text.size(), text) == 0;
    }
    return count;
}

// Sessions connect together, each on its own thread, and each thread writes the initiator's log.
template <typename InitiatorType> void checkEveryConnectionIsLogged(const std::string &event, bool closes)
{
    const int sessions = 6;
    TemporaryDirectory directory;
    NullApplication application;
    MemoryStoreFactory stores;

    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    auto closeListener = sg::make_scope_guard([listener]() { ::close(listener); });
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(listener, sessions) == 0);
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);

    std::string config = "[DEFAULT]\nConnectionType=initiator\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n"
                         "ReconnectInterval=60\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" +
                         std::to_string(ntohs(address.sin_port)) + "\nFileLogPath=" + directory.path + "\n";
    for (int i = 0; i < sessions; ++i)
    {
        config += "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=SHARED" + std::to_string(i) + "\nTargetCompID=TW\n";
    }
    std::stringstream stream(config);
    const SessionSettings settings(stream);
    FileLogFactory logs(settings);
    const std::string events = directory.path + "/GLOBAL.event.current.log";
    {
        InitiatorType initiator(application, stores, settings, logs);
        auto stopInitiator = sg::make_scope_guard([&initiator]() { initiator.stop(true); });
        initiator.start();
        std::vector<int> accepted;
        for (int i = 0; i < sessions; ++i)
        {
            pollfd incoming{listener, POLLIN, 0};
            REQUIRE(::poll(&incoming, 1, 10000) == 1);
            accepted.push_back(::accept(listener, nullptr, nullptr));
        }
        if (closes) // together, once all are connected
        {
            for (const int fd : accepted)
            {
                ::shutdown(fd, SHUT_RDWR);
            }
        }
        for (int i = 0; i < 250 && linesBeginningWith(events, event) < sessions; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        for (const int fd : accepted)
        {
            ::close(fd);
        }
    }
    CHECK(linesBeginningWith(events, event) == sessions);
}
} // namespace

// The log create() makes without a session is that of the transports, whose threads write it at the same time.
TEST_CASE("SharedFileLogTests")
{
    TemporaryDirectory directory;
    FileLogFactory factory(directory.path, directory.path + "/backup");
    Log *log = factory.create();
    REQUIRE(log != nullptr);
    const int threads = 4;
    const int lines = 2000;

    const auto write = [&](auto &&meanwhile)
    {
        std::latch together(threads + 1);
        std::vector<std::thread> writers;
        for (int t = 0; t < threads; ++t)
        {
            writers.emplace_back(
                [&, t]()
                {
                    together.arrive_and_wait();
                    for (int i = 0; i < lines; ++i)
                    {
                        const std::string line = "thread " + std::to_string(t) + " line " + std::to_string(i);
                        log->onEvent(line);
                        i % 2 ? log->onIncoming(line) : log->onOutgoing(line);
                    }
                });
        }
        together.arrive_and_wait();
        meanwhile();
        for (std::thread &writer : writers)
        {
            writer.join();
        }
        factory.destroy(log);
    };
    // Reads the files in order: each line whole, and each thread's lines in the order it wrote them.
    const auto count = [&](const std::vector<std::string> &fileNames)
    {
        std::map<int, int> next;
        int inOrder = 0;
        int other = 0;
        for (const std::string &fileName : fileNames)
        {
            std::ifstream file(fileName);
            for (std::string line; std::getline(file, line);)
            {
                int thread = -1, number = -1, length = 0;
                const int read = std::sscanf(line.c_str(), "%*8d-%*2d:%*2d:%*2d.%*9d : thread %d line %d%n", &thread,
                                             &number, &length);
                const bool whole = read == 2 && length == static_cast<int>(line.size()) && next[thread] == number;
                ++(whole ? inOrder : other);
                next[thread] += whole;
            }
        }
        CHECK(inOrder == threads * lines);
        CHECK(other == 0);
    };

    SECTION("everyLineIsWhole")
    {
        write([]() {});
        count({directory.path + "/GLOBAL.event.current.log"});
        count({directory.path + "/GLOBAL.messages.current.log"});
    }
    SECTION("aBackupLosesNoLine")
    {
        const int backups = 20;
        write(
            [&]()
            {
                for (int i = 0; i < backups; ++i)
                {
                    log->backup();
                }
            });
        for (const std::string kind : {"event", "messages"})
        {
            std::vector<std::string> fileNames;
            for (int i = 1; i <= backups; ++i)
            {
                fileNames.push_back(directory.path + "/backup/GLOBAL." + kind + ".backup." + std::to_string(i) +
                                    ".log");
            }
            fileNames.push_back(directory.path + "/GLOBAL." + kind + ".current.log");
            count(fileNames);
        }
    }
    SECTION("aClearLeavesWholeLines")
    {
        write(
            [&]()
            {
                for (int i = 0; i < 20; ++i)
                {
                    log->clear();
                }
            });
        std::ifstream file(directory.path + "/GLOBAL.event.current.log");
        int torn = 0;
        for (std::string line; std::getline(file, line);)
        {
            torn += line.find(" : thread ") != std::string("YYYYMMDD-HH:MM:SS.nnnnnnnnn").size();
        }
        CHECK(torn == 0);
    }
}

TEST_CASE("TransportsLogTests")
{
    SECTION("ThreadedSocketAcceptor") { checkEveryRefusalIsLogged<ThreadedSocketAcceptor>("SHAREDPLAIN", 1, false); }
    SECTION("twoSocketAcceptors") { checkEveryRefusalIsLogged<SocketAcceptor>("SHAREDREACT", 2, false); }
    SECTION("ThreadedSocketInitiator")
    {
        checkEveryConnectionIsLogged<ThreadedSocketInitiator>("Connection succeeded", false);
    }
#if (HAVE_SSL > 0)
    SECTION("ThreadedSSLSocketAcceptor") { checkEveryRefusalIsLogged<ThreadedSSLSocketAcceptor>("SHAREDTLS", 1, true); }
    SECTION("ThreadedSSLSocketInitiator")
    {
        checkEveryConnectionIsLogged<ThreadedSSLSocketInitiator>("SSL_connect failed with SSL error ", true);
    }
#endif
}
