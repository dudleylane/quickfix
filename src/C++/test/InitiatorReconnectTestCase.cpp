#include "config.h"

#include <Log.h>
#include <MessageStore.h>
#include <SessionSettings.h>
#include <SocketInitiator.h>
#include <ThreadedSocketInitiator.h>
#if (HAVE_SSL > 0)
#include <SSLSocketInitiator.h>
#include <ThreadedSSLSocketInitiator.h>
#endif

#include "TestHelper.h"
#include "catch_amalgamated.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <sstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace FIX;

// Each session waits its own ReconnectInterval between connection attempts. The
// initiators kept one interval for all of their sessions, overwritten by
// whichever session connected last, so the others retried at its pace (#125).

// socket() for the process, forwarding to libc's: while socketFailures is above
// zero, a call for a TCP socket fails instead. An executable's definition of a
// symbol the library references takes the library's calls.
namespace
{
std::atomic<int> socketFailures{0};
std::atomic<int> socketsFailed{0};
// Every session's "Connecting to" events so far, and their number when a call failed.
std::atomic<int> attemptsLogged{0};
std::atomic<int> attemptsAtFailure{-1};
} // namespace

extern "C" int socket(int domain, int type, int protocol) noexcept
{
    if (domain == AF_INET && type == SOCK_STREAM && protocol == IPPROTO_TCP)
    {
        int failures = socketFailures.load();
        while (failures > 0)
        {
            if (socketFailures.compare_exchange_weak(failures, failures - 1))
            {
                attemptsAtFailure = attemptsLogged.load();
                ++socketsFailed;
                errno = EACCES;
                return -1;
            }
        }
    }
    using Socket = int (*)(int, int, int);
    static const Socket libcSocket = reinterpret_cast<Socket>(::dlsym(RTLD_NEXT, "socket"));
    return libcSocket(domain, type, protocol);
}

namespace
{
// Counts each session's "Connecting to" events: one per connection attempt.
class AttemptLog : public NullLog
{
public:
    explicit AttemptLog(std::atomic<int> &attempts) : m_attempts(attempts) {}
    void onEvent(const std::string &event) override
    {
        if (event.rfind("Connecting to", 0) == 0)
        {
            ++m_attempts;
            ++attemptsLogged;
        }
    }

private:
    std::atomic<int> &m_attempts;
};

class AttemptLogFactory : public LogFactory
{
public:
    Log *create() override { return new NullLog; }
    Log *create(const SessionID &sessionID) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return new AttemptLog(m_attempts[sessionID.getTargetCompID().getValue()]);
    }
    void destroy(Log *log) override { delete log; }
    int attempts(const std::string &target)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_attempts[target];
    }

private:
    std::mutex m_mutex;
    std::map<std::string, std::atomic<int>> m_attempts;
};

// A port nothing listens on, so every attempt fails at once and the session is
// disconnected again for the next one.
int closedPort()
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

SessionSettings twoIntervals(int port)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=30\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\nTargetCompID=FAST\nReconnectInterval=1\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\nTargetCompID=SLOW\n";
    return SessionSettings(config);
}

template <typename InitiatorType> void checkIntervals()
{
    NullApplication application;
    MemoryStoreFactory storeFactory;
    AttemptLogFactory logFactory;
    InitiatorType initiator(application, storeFactory, twoIntervals(closedPort()), logFactory);

    initiator.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(3500));
    initiator.stop(true);

    // FAST retries about every second, SLOW not again within its 30 s.
    CHECK(logFactory.attempts("FAST") >= 3);
    CHECK(logFactory.attempts("SLOW") == 1);
}

SessionSettings retrying(const std::string &host, int port, const std::string &extra)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=" << host << "\nSocketConnectPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=1\nLogonTimeout=60\n"
           << extra << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\nTargetCompID=RETRY\n";
    return SessionSettings(config);
}

// True once the session has made three attempts, a second apart; false if 30 s pass first.
bool threeAttempts(AttemptLogFactory &logFactory)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (logFactory.attempts("RETRY") < 3)
    {
        if (std::chrono::steady_clock::now() > deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return true;
}

template <typename InitiatorType> void checkGoesOnRetrying(const std::string &extra)
{
    {
        NullApplication application;
        MemoryStoreFactory storeFactory;
        AttemptLogFactory logFactory;
        InitiatorType initiator(application, storeFactory, retrying("127.0.0.1", closedPort(), extra), logFactory);
        attemptsLogged = 0;
        attemptsAtFailure = -1;
        socketsFailed = 0;
        socketFailures = 1; // after the test's own sockets: the first attempt's
        initiator.start();
        const bool retried = threeAttempts(logFactory);
        initiator.stop(true);
        socketFailures = 0;

        CHECK(socketsFailed == 1);
        CHECK(attemptsAtFailure >= 0);
        CHECK(attemptsAtFailure <= 1);
        CHECK(retried);
    }
    {
        NullApplication application;
        MemoryStoreFactory storeFactory;
        AttemptLogFactory logFactory;
        InitiatorType initiator(application, storeFactory, retrying("224.0.0.1", closedPort(), extra), logFactory);
        initiator.start();
        const bool retried = threeAttempts(logFactory);
        initiator.stop(true);

        CHECK(retried);
    }
}

#if (HAVE_SSL > 0)
std::string tlsSettings()
{
    const std::string certs = TestSettings::specPath + "/../bin/cfg/certs/";
    return "CertificationAuthoritiesFile=" + certs + "certs/cacert.pem\nClientCertificateFile=" + certs +
           "127_0_0_1_client.crt\nClientCertificateKeyFile=" + certs + "127_0_0_1_client.key\n";
}
#endif
} // namespace

TEST_CASE("InitiatorReconnectTests")
{
    SECTION("eachSessionWaitsItsOwnIntervalOnTheReactor") { checkIntervals<SocketInitiator>(); }

    SECTION("eachSessionWaitsItsOwnIntervalOnTheThreadedTransport") { checkIntervals<ThreadedSocketInitiator>(); }

    // Whatever its attempts end in, a session goes on being retried at its ReconnectInterval.
    SECTION("theReactorGoesOnRetrying") { checkGoesOnRetrying<SocketInitiator>(""); }

    SECTION("theThreadedTransportGoesOnRetrying") { checkGoesOnRetrying<ThreadedSocketInitiator>(""); }

#if (HAVE_SSL > 0)
    SECTION("theSSLReactorGoesOnRetrying") { checkGoesOnRetrying<SSLSocketInitiator>(tlsSettings()); }

    SECTION("theThreadedSSLTransportGoesOnRetrying") { checkGoesOnRetrying<ThreadedSSLSocketInitiator>(tlsSettings()); }
#endif

    SECTION("anIntervalThatIsNotANumberFailsAtConstruction")
    {
        NullApplication application;
        MemoryStoreFactory storeFactory;
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=1\n"
               << "StartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\nHeartBtInt=30\n"
               << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\nTargetCompID=BAD\nReconnectInterval=soon\n";
        CHECK_THROWS_AS(SocketInitiator(application, storeFactory, SessionSettings(config)), ConfigError);
    }
}
