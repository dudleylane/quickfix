#include "config.h"

#include <Log.h>
#include <MessageStore.h>
#include <Session.h>
#include <SessionSettings.h>
#include <SocketInitiator.h>
#include <ThreadedSocketInitiator.h>
#if (HAVE_SSL > 0)
#include <SSLSocketInitiator.h>
#include <ThreadedSSLSocketInitiator.h>
#endif

#include "TestHelper.h"
#include "TestPorts.h"
#include "catch_amalgamated.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <dlfcn.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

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
int closedPort() { return freePort(); }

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

// How a check runs the initiator: start(), or poll() -- the first call, and every 10 ms while the check waits.
enum class Drive
{
    start,
    poll
};

// True once the session has made three attempts, a second apart; false if 30 s pass first. pollOnce, if given, is
// called every 10 ms meanwhile.
bool threeAttempts(AttemptLogFactory &logFactory, const std::function<void()> &pollOnce = {})
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (logFactory.attempts("RETRY") < 3)
    {
        if (std::chrono::steady_clock::now() > deadline)
        {
            return false;
        }
        if (pollOnce)
        {
            pollOnce();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(pollOnce ? 10 : 50));
    }
    return true;
}

// Polls a stopped initiator every 10 ms for 2.5 s -- the session's interval passing twice over -- and returns whether
// it made no attempt meanwhile: a poll() never undoes a stop() (#235).
template <typename InitiatorType> bool noAttemptWhilePolled(AttemptLogFactory &logFactory, InitiatorType &initiator)
{
    const int before = logFactory.attempts("RETRY");
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    while (std::chrono::steady_clock::now() < until)
    {
        initiator.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return logFactory.attempts("RETRY") == before;
}

// A session is attempted again after an attempt that failed before it had a connection (GHSA-v8wm-q77x-629v). In the
// first part socket() fails once, as it does when the process has no file descriptor left: the reactors had already
// marked the session as connecting, and never attempted it again. In the second each connect() fails at once, as it
// does without a route, since TCP has none to a multicast address: SocketInitiator took the socket for connected, and
// its reactor spun until LogonTimeout.
template <typename InitiatorType> void checkGoesOnRetrying(const std::string &extra, Drive drive = Drive::start)
{
    auto run = [drive](InitiatorType &initiator) -> std::function<void()>
    {
        if (drive == Drive::start)
        {
            initiator.start();
            return {};
        }
        initiator.poll();
        return [&initiator]() { initiator.poll(); };
    };
    {
        NullApplication application;
        MemoryStoreFactory storeFactory;
        AttemptLogFactory logFactory;
        InitiatorType initiator(application, storeFactory, retrying("127.0.0.1", closedPort(), extra), logFactory);
        attemptsLogged = 0;
        attemptsAtFailure = -1;
        socketsFailed = 0;
        socketFailures = 1; // after the test's own sockets: the first attempt's
        const bool retried = threeAttempts(logFactory, run(initiator));
        initiator.stop(true);
        socketFailures = 0;
        const bool stayedStopped = drive == Drive::start || noAttemptWhilePolled(logFactory, initiator);

        CHECK(socketsFailed == 1);
        CHECK(attemptsAtFailure >= 0);
        CHECK(attemptsAtFailure <= 1);
        CHECK(retried);
        CHECK(stayedStopped);
    }
    {
        NullApplication application;
        MemoryStoreFactory storeFactory;
        AttemptLogFactory logFactory;
        InitiatorType initiator(application, storeFactory, retrying("224.0.0.1", closedPort(), extra), logFactory);
        const bool retried = threeAttempts(logFactory, run(initiator));
        initiator.stop(true);

        CHECK(retried);
    }
}

// A ReconnectInterval of 0 spaces nothing in connect(), and the start() loops make one pass a second whatever the
// interval. Polled every millisecond for 2.5 s, an initiator attempts its session about once a second too, not at every
// poll(): a threaded one since #280, and a reactor one since #283. A reactor's poll() reports every poll that finds
// nothing ready as a timeout, and its sweep made a pass at each: 528 to 683 attempts.
template <typename InitiatorType> void checkAPolledIntervalOfZeroRetriesOnceASecond(const std::string &extra)
{
    NullApplication application;
    MemoryStoreFactory storeFactory;
    AttemptLogFactory logFactory;
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << closedPort()
           << "\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=0\nLogonTimeout=60\n"
           << extra << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\nTargetCompID=EVERY\n";
    InitiatorType initiator(application, storeFactory, SessionSettings(config), logFactory);
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    while (std::chrono::steady_clock::now() < until)
    {
        initiator.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    initiator.stop(true);

    // The first poll()'s own attempt, and a pass in each of the three or four wall-clock seconds the 2.5 s span; the
    // first of them can find the session still connecting.
    const int attempts = logFactory.attempts("EVERY");
    INFO(attempts << " attempts in 2.5 s");
    CHECK(attempts >= 2);
    CHECK(attempts <= 6);
}

// A reactor initiator driven by start() retries a session that is down at its interval while another session's
// connection is sent a byte every 5 ms: DOWN's port refuses, and BUSY's peer keeps sending. The start() loop's
// once-a-second sweep makes the pass (#283 moved the pass's pacing into onTimeout(), which the sweep calls).
void checkABusyReactorRetriesADownSession()
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(listener, 1) == 0);
    socklen_t length = sizeof(address);
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);

    NullApplication application;
    MemoryStoreFactory storeFactory;
    AttemptLogFactory logFactory;
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nNonStopSession=Y\n"
           << "UseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=1\nLogonTimeout=60\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\nTargetCompID=BUSY\nSocketConnectPort="
           << ntohs(address.sin_port) << "\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\nTargetCompID=DOWN\n"
           << "SocketConnectPort=" << closedPort() << "\n";
    SocketInitiator initiator(application, storeFactory, SessionSettings(config), logFactory);
    initiator.start();

    pollfd ready{listener, POLLIN, 0};
    REQUIRE(::poll(&ready, 1, 5000) == 1);
    const int peer = ::accept(listener, nullptr, nullptr);
    REQUIRE(peer >= 0);
    char buffer[4096];
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(4500);
    while (std::chrono::steady_clock::now() < until)
    {
        ::send(peer, "x", 1, MSG_NOSIGNAL);
        while (::recv(peer, buffer, sizeof(buffer), MSG_DONTWAIT) > 0)
        {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const int attempts = logFactory.attempts("DOWN");
    initiator.stop(true);
    ::close(peer);
    ::close(listener);

    // start()'s own attempt, then one at each wall-clock second's pass that finds a steady-clock second begun since the
    // last, connect() counting intervals in whole steady seconds: 4 or more in 4.5 s whatever the two clocks' phase,
    // 3 if a pass's wakeup straddles a steady second. A loop that took the second itself would leave start()'s alone.
    INFO(attempts << " attempts in 4.5 s");
    CHECK(attempts >= 3);
}

// Accepts each connection on a loopback port, reads until the session's Logon has arrived, and closes the connection.
class DroppingListener
{
public:
    DroppingListener()
    {
        m_listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_listener, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        ::listen(m_listener, 4);
        socklen_t length = sizeof(address);
        ::getsockname(m_listener, reinterpret_cast<sockaddr *>(&address), &length);
        m_port = ntohs(address.sin_port);
        m_thread = std::thread([this]() { run(); });
    }
    ~DroppingListener()
    {
        m_done = true;
        m_thread.join();
        ::close(m_listener);
    }
    DroppingListener(const DroppingListener &) = delete;
    DroppingListener &operator=(const DroppingListener &) = delete;

    int port() const { return m_port; }
    // The connections that carried a Logon before they were closed.
    int logons() const { return m_logons; }

private:
    void run()
    {
        while (!m_done)
        {
            pollfd ready{m_listener, POLLIN, 0};
            if (::poll(&ready, 1, 20) != 1)
            {
                continue;
            }
            const int peer = ::accept(m_listener, nullptr, nullptr);
            if (peer < 0)
            {
                continue;
            }
            std::string received;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!m_done && received.find("\00135=A\001") == std::string::npos &&
                   std::chrono::steady_clock::now() < deadline)
            {
                pollfd readable{peer, POLLIN, 0};
                if (::poll(&readable, 1, 20) != 1)
                {
                    continue;
                }
                char bytes[4096];
                const ssize_t size = ::recv(peer, bytes, sizeof(bytes), 0);
                if (size <= 0)
                {
                    break;
                }
                received.append(bytes, size);
            }
            if (received.find("\00135=A\001") != std::string::npos)
            {
                ++m_logons;
            }
            ::close(peer);
        }
    }

    int m_listener = -1;
    int m_port = 0;
    std::atomic<bool> m_done{false};
    std::atomic<int> m_logons{0};
    std::thread m_thread;
};

// A session whose connection is dropped once it has sent its Logon: polled on, a threaded initiator connects it again,
// and it sends its Logon on the new connection (#280). The plain transport only, its peer a raw socket.
void checkAPolledThreadedTransportReconnectsADroppedSession()
{
    DroppingListener listener;
    NullApplication application;
    MemoryStoreFactory storeFactory;
    AttemptLogFactory logFactory;
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << listener.port()
           << "\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=1\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\nTargetCompID=DROP\n";
    ThreadedSocketInitiator initiator(application, storeFactory, SessionSettings(config), logFactory);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (listener.logons() < 2 && std::chrono::steady_clock::now() < deadline)
    {
        initiator.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const int logons = listener.logons();
    initiator.stop(true);

    INFO(logFactory.attempts("DROP") << " attempts");
    CHECK(logons >= 2);
}

// Counts the Logons a session's application is shown on their way out, and its logouts.
class LogonCountingApplication : public NullApplication
{
public:
    void toAdmin(Message &message, const SessionID &) override
    {
        if (message.getHeader().getField(FIELD::MsgType) == "A")
        {
            ++logons;
        }
    }
    void onLogout(const SessionID &) override { ++logouts; }

    std::atomic<int> logons{0};
    std::atomic<int> logouts{0};
};

// Records every event an initiator's logs are given, its own and its sessions'.
class EventRecordFactory : public LogFactory
{
public:
    Log *create() override { return new Recorder(*this); }
    Log *create(const SessionID &) override { return new Recorder(*this); }
    void destroy(Log *log) override { delete log; }

    // The events so far that begin with prefix.
    int count(const std::string &prefix)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        int found = 0;
        for (const std::string &event : m_events)
        {
            found += event.rfind(prefix, 0) == 0;
        }
        return found;
    }

private:
    class Recorder : public NullLog
    {
    public:
        explicit Recorder(EventRecordFactory &factory) : m_factory(factory) {}
        void onEvent(const std::string &event) override { m_factory.record(event); }

    private:
        EventRecordFactory &m_factory;
    };

    void record(const std::string &event)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_events.push_back(event);
    }

    std::mutex m_mutex;
    std::vector<std::string> m_events;
};

// A refused attempt is a failed attempt, never a connection (#246). The reactor reported a refused connect connected
// before it reported it failed: SocketInitiator logged on into it -- toAdmin() shown a Logon, a MsgSeqNum used up and
// the Logon stored, then onLogout() for a session never logged on -- and SSLSocketInitiator logged a connected socket
// and a failed handshake. Neither logged "Connection failed", as the threaded transports, whose connect() returns the
// refusal, always have.
template <typename InitiatorType> void checkARefusedAttemptIsNoConnection(const std::string &extra)
{
    LogonCountingApplication application;
    MemoryStoreFactory storeFactory;
    EventRecordFactory logFactory;
    InitiatorType initiator(application, storeFactory, retrying("127.0.0.1", closedPort(), extra), logFactory);
    Session *session = Session::lookupSession(SessionID("FIX.4.2", "RECONNECT", "RETRY"));
    REQUIRE(session);

    // A session is attempted again only once its last attempt has been reported, so by its fourth attempt the first
    // three have logged all they will.
    initiator.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (logFactory.count("Connecting to") < 4 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const int attempts = logFactory.count("Connecting to");
    const SEQNUM nextSenderNum = session->getExpectedSenderNum();
    initiator.stop(true);

    INFO(attempts << " attempts");
    REQUIRE(attempts >= 4);
    CHECK(logFactory.count("Connection failed") >= 3);
    CHECK(logFactory.count("Initiated logon request") == 0);
    CHECK(logFactory.count("Socket connected") == 0);
    CHECK(application.logons == 0);
    CHECK(application.logouts == 0);
    CHECK(nextSenderNum == 1);
}

// The logs of an initiator whose sessions cannot log that they connect.
class NoSessionLogFactory : public EventRecordFactory
{
public:
    using EventRecordFactory::create;
    Log *create(const SessionID &) override { return new NoLog; }

private:
    class NoLog : public NullLog
    {
    public:
        void onEvent(const std::string &event) override
        {
            if (event.rfind("Connecting to", 0) == 0)
            {
                throw std::runtime_error("no log");
            }
        }
    };
};

// A host that an attempt could not use, or would never reach, stops the start; a session of an acceptor in the same
// settings has none. What an attempt throws all the same is in the initiator's log (#365).
template <typename InitiatorType> void checkHostSettings(const std::string &extra)
{
    const auto settings = [&extra](const std::string &more)
    {
        std::stringstream config;
        config << "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=1\n"
               << extra << "[SESSION]\nConnectionType=initiator\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\n"
               << "TargetCompID=RETRY\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << closedPort() << "\n"
               << more << "[SESSION]\nConnectionType=acceptor\nBeginString=FIX.4.2\nSenderCompID=RECONNECT\n"
               << "TargetCompID=ACCEPTOR\n";
        return SessionSettings(config);
    };
    NullApplication application;
    MemoryStoreFactory storeFactory;
    {
        InitiatorType initiator(application, storeFactory, settings("SocketConnectHost1=127.0.0.1\n"));
        const auto run = [&initiator]
        {
            initiator.start();
            initiator.stop(true);
        };
        CHECK_THROWS_AS(run(), ConfigError);
    }

    NoSessionLogFactory logFactory;
    InitiatorType initiator(application, storeFactory, settings(""), logFactory);
    CHECK_NOTHROW(initiator.start());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (logFactory.count("FIX.4.2:RECONNECT->RETRY: no log") == 0 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    initiator.stop(true);
    CHECK(logFactory.count("FIX.4.2:RECONNECT->RETRY: no log") > 0);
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

    // Driven by poll() too, polled on after false (#280); stopped, an initiator retries nothing however long it is
    // polled (#235). Only the first poll() of a threaded initiator connected anything; the reactors retried from their
    // sweep.
    SECTION("thePolledReactorGoesOnRetrying") { checkGoesOnRetrying<SocketInitiator>("", Drive::poll); }

    SECTION("thePolledThreadedTransportGoesOnRetrying")
    {
        checkGoesOnRetrying<ThreadedSocketInitiator>("", Drive::poll);
    }

#if (HAVE_SSL > 0)
    SECTION("thePolledSSLReactorGoesOnRetrying")
    {
        checkGoesOnRetrying<SSLSocketInitiator>(tlsSettings(), Drive::poll);
    }

    SECTION("thePolledThreadedSSLTransportGoesOnRetrying")
    {
        checkGoesOnRetrying<ThreadedSSLSocketInitiator>(tlsSettings(), Drive::poll);
    }
#endif

    SECTION("aPolledReactorRetriesAnIntervalOfZeroOnceASecond")
    {
        checkAPolledIntervalOfZeroRetriesOnceASecond<SocketInitiator>("");
    }

    SECTION("aPolledThreadedTransportRetriesAnIntervalOfZeroOnceASecond")
    {
        checkAPolledIntervalOfZeroRetriesOnceASecond<ThreadedSocketInitiator>("");
    }

#if (HAVE_SSL > 0)
    SECTION("aPolledSSLReactorRetriesAnIntervalOfZeroOnceASecond")
    {
        checkAPolledIntervalOfZeroRetriesOnceASecond<SSLSocketInitiator>(tlsSettings());
    }

    SECTION("aPolledThreadedSSLTransportRetriesAnIntervalOfZeroOnceASecond")
    {
        checkAPolledIntervalOfZeroRetriesOnceASecond<ThreadedSSLSocketInitiator>(tlsSettings());
    }
#endif

    SECTION("aBusyReactorRetriesADownSession") { checkABusyReactorRetriesADownSession(); }

    SECTION("aPolledThreadedTransportReconnectsADroppedSession")
    {
        checkAPolledThreadedTransportReconnectsADroppedSession();
    }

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

TEST_CASE("RefusedAttemptTests")
{
    SECTION("aRefusedReactorAttemptIsNoConnection") { checkARefusedAttemptIsNoConnection<SocketInitiator>(""); }
    SECTION("aRefusedThreadedAttemptIsNoConnection")
    {
        checkARefusedAttemptIsNoConnection<ThreadedSocketInitiator>("");
    }
#if (HAVE_SSL > 0)
    SECTION("aRefusedSSLReactorAttemptIsNoConnection")
    {
        checkARefusedAttemptIsNoConnection<SSLSocketInitiator>(tlsSettings());
    }
    SECTION("aRefusedThreadedSSLAttemptIsNoConnection")
    {
        checkARefusedAttemptIsNoConnection<ThreadedSSLSocketInitiator>(tlsSettings());
    }
#endif
}

TEST_CASE("InitiatorHostSettingTests")
{
    SECTION("theReactor") { checkHostSettings<SocketInitiator>(""); }
    SECTION("theThreadedTransport") { checkHostSettings<ThreadedSocketInitiator>(""); }
#if (HAVE_SSL > 0)
    SECTION("theSSLReactor") { checkHostSettings<SSLSocketInitiator>(tlsSettings()); }
    SECTION("theThreadedSSLTransport") { checkHostSettings<ThreadedSSLSocketInitiator>(tlsSettings()); }
#endif
}
