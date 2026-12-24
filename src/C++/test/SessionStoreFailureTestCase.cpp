#include "config.h"

#include "TestHelper.h"
#include "TestPorts.h"
#include "TestWire.h"
#include "catch_amalgamated.hpp"

#include <Application.h>
#include <DataDictionaryProvider.h>
#include <FixFields.h>
#include <FixValues.h>
#include <Log.h>
#include <MessageStore.h>
#include <Responder.h>
#include <Session.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <SocketInitiator.h>
#include <ThreadedSocketAcceptor.h>
#include <ThreadedSocketInitiator.h>
#include <Utility.h>
#if (HAVE_SSL > 0)
#include <SSLSocketAcceptor.h>
#include <SSLSocketInitiator.h>
#include <ThreadedSSLSocketAcceptor.h>
#include <ThreadedSSLSocketInitiator.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using namespace FIX;
using namespace std::chrono;

// A session's store can fail as the session takes a connection. The session is then not served on that connection,
// which is closed; its log names the failure, the engine's other sessions go on, and the session logs on once its store
// works. The store's exception used to end the process on each acceptor, and an initiator leaked a socket at
// every attempt (GHSA-4w83-2jpp-wx36).

namespace
{
std::string message(const std::string &type, const std::string &sender, const std::string &target, int seq)
{
    Message message;
    message.getHeader().setField(BeginString("FIX.4.2"));
    message.getHeader().setField(MsgType(type));
    message.getHeader().setField(SenderCompID(sender));
    message.getHeader().setField(TargetCompID(target));
    message.getHeader().setField(MsgSeqNum(seq));
    message.getHeader().setField(SendingTime::now());
    if (type == MsgType_Logon)
    {
        message.setField(EncryptMethod(0));
        message.setField(HeartBtInt(30));
    }
    else if (type == MsgType_TestRequest)
    {
        message.setField(TestReqID("alive"));
    }
    return message.toString();
}

// A session with everything around it on one thread: its responder, its log, its clock, and a store that counts what
// the session asks of it and fails one of those calls on demand.
class Harness : public NullApplication, public Responder, public MessageStoreFactory, public LogFactory
{
public:
    Harness()
    {
        const UtcTimeOnly midnight(0, 0, 0);
        session = std::make_unique<Session>([this]() { return now; }, *this, *this, SessionID("FIX.4.2", "ACC", "PEER"),
                                            DataDictionaryProvider(), TimeRange(midnight, midnight, -1, -1), 0, this);
        session->setRefreshOnLogon(true);
        calls.clear();
    }

    bool take(Responder *responder) { return session->setResponder(responder); }
    bool logged(const std::string &text) const { return std::find(events.begin(), events.end(), text) != events.end(); }

    // Whether the session has its connection, which this ends.
    bool hadConnection()
    {
        const int before = disconnected;
        session->disconnect();
        return disconnected > before;
    }

    bool send(const std::string &) override { return true; }
    void disconnect() override { ++disconnected; }

    MessageStore *create(const UtcTimeStamp &time, const SessionID &) override { return new Store(time, *this); }
    void destroy(MessageStore *store) override { delete store; }
    Log *create() override { return new Events(*this); }
    Log *create(const SessionID &) override { return new Events(*this); }
    void destroy(Log *log) override { delete log; }

    UtcTimeStamp now{12, 0, 0, 1, 6, 2026};
    std::string failing;            // the store's call that fails
    std::vector<std::string> calls; // the store's calls
    std::vector<std::string> events;
    int disconnected = 0;
    std::unique_ptr<Session> session;

private:
    class Store : public MemoryStore
    {
    public:
        Store(const UtcTimeStamp &time, Harness &harness) : MemoryStore(time), m_harness(harness) {}
        void refresh() EXCEPT(IOException) override { call("refresh"); }
        void reset(const UtcTimeStamp &time) EXCEPT(IOException) override
        {
            call("reset");
            MemoryStore::reset(time);
        }

    private:
        void call(const std::string &name)
        {
            m_harness.calls.push_back(name);
            if (m_harness.failing == name)
            {
                throw IOException(name + " failed");
            }
        }
        Harness &m_harness;
    };

    class Events : public NullLog
    {
    public:
        explicit Events(Harness &harness) : m_harness(harness) {}
        void onEvent(const std::string &text) override { m_harness.events.push_back(text); }

    private:
        Harness &m_harness;
    };
};

// An engine's logons, by counterparty.
class Logons : public NullApplication
{
public:
    void onLogon(const SessionID &id) override { ++(id.getTargetCompID().getValue() == "PEER" ? peer : other); }
    std::atomic<int> peer{0};
    std::atomic<int> other{0};
};

// An engine's stores. PEER's fails while failing is set, as it is read again for a connection.
class Stores : public MessageStoreFactory
{
public:
    explicit Stores(bool fail) : failing(fail) {}
    MessageStore *create(const UtcTimeStamp &now, const SessionID &id) override
    {
        return new Store(now, *this, id.getTargetCompID().getValue() == "PEER");
    }
    void destroy(MessageStore *store) override { delete store; }

    std::atomic<bool> failing;
    std::atomic<int> failures{0};

private:
    class Store : public MemoryStore
    {
    public:
        Store(const UtcTimeStamp &now, Stores &stores, bool peer) : MemoryStore(now), m_stores(stores), m_peer(peer) {}
        void refresh() EXCEPT(IOException) override
        {
            if (m_peer && m_stores.failing)
            {
                ++m_stores.failures;
                throw IOException("the store failed");
            }
        }

    private:
        Stores &m_stores;
        const bool m_peer;
    };
};

// What PEER's session logged.
class PeerEvents : public LogFactory
{
public:
    Log *create() override { return new NullLog(); }
    Log *create(const SessionID &id) override
    {
        return id.getTargetCompID().getValue() == "PEER" ? new Events(*this) : new NullLog();
    }
    void destroy(Log *log) override { delete log; }
    int count(const std::string &text)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(std::count(m_events.begin(), m_events.end(), text));
    }

private:
    class Events : public NullLog
    {
    public:
        explicit Events(PeerEvents &events) : m_events(events) {}
        void onEvent(const std::string &text) override
        {
            const std::lock_guard<std::mutex> lock(m_events.m_mutex);
            m_events.m_events.push_back(text);
        }

    private:
        PeerEvents &m_events;
    };
    std::mutex m_mutex;
    std::vector<std::string> m_events;
};

SessionSettings acceptorSettings(int port, bool tls)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nRefreshOnLogon=Y\n";
#if (HAVE_SSL > 0)
    if (tls)
    {
        config << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
               << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
               << "SSLProtocol=all\n";
    }
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=PEER\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=OTHER\n";
    return SessionSettings(config);
}

SessionSettings initiatorSettings(int peerPort, int otherPort, bool tls)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nReconnectInterval=1\nHeartBtInt=30\n"
           << "NonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\nRefreshOnLogon=Y\n";
#if (HAVE_SSL > 0)
    if (tls)
    {
        config << "CertificationAuthoritiesFile=" << certPath("certs/cacert.pem") << "\n"
               << "ClientCertificateFile=" << certPath("127_0_0_1_client.crt") << "\n"
               << "ClientCertificateKeyFile=" << certPath("127_0_0_1_client.key") << "\n"
               << "CertificateVerifyLevel=0\n";
    }
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI\nTargetCompID=PEER\nSocketConnectPort=" << peerPort
           << "\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI\nTargetCompID=OTHER\nSocketConnectPort=" << otherPort
           << "\n";
    return SessionSettings(config);
}

const auto logonRead = [](const std::string &received) { return has(received, MsgType_Logon); };

// The other session is still served: it answers a test request.
void checkServed(Wire &other, const std::string &engine)
{
    other.received.clear();
    CHECK(other.send(message(MsgType_TestRequest, "OTHER", engine, 2)));
    other.read(seconds(5), [](const std::string &received) { return has(received, MsgType_Heartbeat); });
    CHECK(has(other.received, MsgType_Heartbeat));
}

// How many files the process has open.
std::ptrdiff_t openFiles()
{
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"), std::filesystem::directory_iterator());
}

// Stops an engine at the end of a test, one that failed included.
template <typename EngineType> struct Stop
{
    ~Stop() { engine.stop(true); }
    EngineType &engine;
};

template <typename AcceptorType> void checkAnAcceptor(bool tls)
{
    Logons logons;
    Stores stores(false);
    PeerEvents events;
    const int port = freePort();
    AcceptorType acceptor(logons, stores, acceptorSettings(port, tls), events);
    acceptor.start();
    const Stop<AcceptorType> stop{acceptor};
    Session *session = Session::lookupSession(SessionID("FIX.4.2", "ACC", "PEER"));
    REQUIRE(session != nullptr);

    Wire other(port, tls);
    REQUIRE(other.connected());
    REQUIRE(other.send(message(MsgType_Logon, "OTHER", "ACC", 1)));
    other.read(seconds(5), logonRead);
    REQUIRE(has(other.received, MsgType_Logon));

    stores.failing = true;
    for (int attempt = 1; attempt <= 3; ++attempt)
    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(message(MsgType_Logon, "PEER", "ACC", 1)));
        client.read(seconds(5), {});
        CHECK(client.closed());
        CHECK(client.received.empty());
        CHECK(events.count("IO Error: the store failed") == attempt);
    }
    CHECK(logons.peer == 0);
    CHECK_FALSE(session->isLoggedOn());
    checkServed(other, "ACC");

    stores.failing = false;
    Wire again(port, tls);
    REQUIRE(again.connected());
    REQUIRE(again.send(message(MsgType_Logon, "PEER", "ACC", 1)));
    again.read(seconds(5), logonRead);
    CHECK(has(again.received, MsgType_Logon));
    CHECK(within(seconds(5), [&] { return logons.peer == 1; }));
    CHECK(session->isLoggedOn());
}

// connects says whether the engine connects before its session takes the connection, as a reactor does. A threaded
// initiator leaves that to the connection's thread, which an attempt given up never starts.
template <typename InitiatorType> void checkAnInitiator(bool tls, bool connects)
{
    Logons logons;
    Stores stores(true);
    PeerEvents events;
    const Listener peers, others;
    InitiatorType initiator(logons, stores, initiatorSettings(peers.port(), others.port(), tls), events);
    initiator.start();
    const Stop<InitiatorType> stop{initiator};
    Session *session = Session::lookupSession(SessionID("FIX.4.2", "INI", "PEER"));
    REQUIRE(session != nullptr);

    Wire other(others, seconds(10), tls);
    REQUIRE(other.connected());
    REQUIRE(other.send(message(MsgType_Logon, "OTHER", "INI", 1)));
    REQUIRE(within(seconds(5), [&] { return logons.other == 1; }));

    // Each attempt is given up, and its socket closed.
    REQUIRE(within(seconds(10), [&] { return stores.failures >= 2; }));
    const std::ptrdiff_t before = openFiles();
    REQUIRE(within(seconds(10), [&] { return stores.failures >= 5; }));
    CHECK(within(seconds(5), [&] { return openFiles() <= before; }));
    CHECK(events.count("IO Error: the store failed") >= 5);
    CHECK(events.count("Connection failed") >= 4); // the fifth's may be on its way
    for (int attempt = 1; connects && attempt <= 2; ++attempt)
    {
        Wire given(peers, seconds(10), false); // before any handshake
        REQUIRE(given.connected());
        given.read(seconds(5), {});
        CHECK(given.closed());
        CHECK(given.received.empty());
    }
    CHECK_FALSE(session->sentLogon());
    checkServed(other, "INI");

    // The attempts given up meanwhile come first.
    stores.failing = false;
    std::unique_ptr<Wire> peer;
    CHECK(within(seconds(20),
                 [&]
                 {
                     peer = std::make_unique<Wire>(peers, seconds(5), tls);
                     peer->read(seconds(5), logonRead);
                     return has(peer->received, MsgType_Logon);
                 }));
    CHECK(peer->send(message(MsgType_Logon, "PEER", "INI", 1)));
    CHECK(within(seconds(5), [&] { return logons.peer == 1; }));
    CHECK(session->isLoggedOn());
}
} // namespace

TEST_CASE("ASessionTakesAConnectionOnlyIfItsStoreWorks", "[SessionStoreFailureTests]")
{
    Harness harness;

    SECTION("aStoreThatCannotBeReadAgain")
    {
        CHECK(harness.take(&harness));
        harness.failing = "refresh";
        CHECK_FALSE(harness.take(&harness));
        CHECK(harness.logged("IO Error: refresh failed"));
        CHECK_FALSE(harness.hadConnection()); // nor the one before
        harness.failing.clear();
        CHECK(harness.take(&harness));
        CHECK(harness.hadConnection());
    }

    SECTION("aStoreThatCannotBeResetForANewSessionTime")
    {
        harness.now += 24 * 60 * 60;
        harness.failing = "reset";
        CHECK_FALSE(harness.take(&harness));
        CHECK(harness.logged("IO Error: reset failed"));
        CHECK_FALSE(harness.hadConnection());
        harness.failing.clear();
        harness.calls.clear();
        CHECK(harness.take(&harness)); // the reset is still due
        CHECK(harness.calls == std::vector<std::string>{"refresh", "reset"});
        CHECK(harness.hadConnection());
    }

    SECTION("takingTheConnectionAwayAsksNothingOfTheStore")
    {
        CHECK(harness.take(&harness));
        harness.now += 24 * 60 * 60;
        harness.calls.clear();
        harness.events.clear();
        CHECK(harness.take(nullptr));
        CHECK(harness.calls.empty());
        CHECK(harness.events.empty());
        CHECK_FALSE(harness.hadConnection());
    }
}

TEST_CASE("AnAcceptorClosesAConnectionItsSessionsStoreFailsFor", "[SessionStoreFailureTests]")
{
    SECTION("SocketAcceptor") { checkAnAcceptor<SocketAcceptor>(false); }
    SECTION("ThreadedSocketAcceptor") { checkAnAcceptor<ThreadedSocketAcceptor>(false); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketAcceptor") { checkAnAcceptor<SSLSocketAcceptor>(true); }
    SECTION("ThreadedSSLSocketAcceptor") { checkAnAcceptor<ThreadedSSLSocketAcceptor>(true); }
#endif
}

TEST_CASE("AnInitiatorGivesUpAConnectionItsSessionsStoreFailsFor", "[SessionStoreFailureTests]")
{
    SECTION("SocketInitiator") { checkAnInitiator<SocketInitiator>(false, true); }
    SECTION("ThreadedSocketInitiator") { checkAnInitiator<ThreadedSocketInitiator>(false, false); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketInitiator") { checkAnInitiator<SSLSocketInitiator>(true, true); }
    SECTION("ThreadedSSLSocketInitiator") { checkAnInitiator<ThreadedSSLSocketInitiator>(true, false); }
#endif
}
