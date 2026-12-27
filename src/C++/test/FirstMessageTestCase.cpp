#include "config.h"

#include "TestHelper.h"
#include "TestPorts.h"
#include "TestWire.h"
#include "catch_amalgamated.hpp"

#include <Application.h>
#include <FixFields.h>
#include <Log.h>
#include <MessageStore.h>
#include <Session.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <ThreadedSocketAcceptor.h>
#include <fix42/Logon.h>
#if (HAVE_SSL > 0)
#include <SSLSocketAcceptor.h>
#include <ThreadedSSLSocketAcceptor.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using namespace FIX;
using namespace std::chrono;

// An acceptor reads the header of a connection's first message to find the session it names. A field whose tag is no
// number ends that header, so the message names a session or none, and only its connection is closed. Nothing on a
// threaded acceptor's connection thread handled the exception that such a field used to throw there, so the process
// ended (GHSA-95gg-x7vh-5xwv). The other acceptors closed the connection without a word in any log.

namespace
{
/// The events of the transport's log and of the sessions' logs, each with the kind of its log in front.
class Events : public LogFactory
{
public:
    Log *create() override { return new Recorder(*this, "transport: "); }
    Log *create(const SessionID &) override { return new Recorder(*this, "session: "); }
    void destroy(Log *log) override { delete log; }

    /// How many of them begin with start.
    int count(const std::string &start) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(std::count_if(m_events.begin(), m_events.end(),
                                              [&](const std::string &event) { return event.starts_with(start); }));
    }

private:
    class Recorder : public Log
    {
    public:
        Recorder(Events &events, const std::string &kind) : m_events(events), m_kind(kind) {}
        void clear() override {}
        void backup() override {}
        void onIncoming(const std::string &) override {}
        void onOutgoing(const std::string &) override {}
        void onEvent(const std::string &text) override
        {
            std::lock_guard<std::mutex> lock(m_events.m_mutex);
            m_events.m_events.push_back(m_kind + text);
        }

    private:
        Events &m_events;
        const std::string m_kind;
    };

    mutable std::mutex m_mutex;
    std::vector<std::string> m_events;
};

class LogonCounter : public NullApplication
{
public:
    std::atomic<int> logons{0};
    void onLogon(const SessionID &) override { ++logons; }
};

/// The fields after BodyLength, framed as the parser needs them.
std::string framed(const std::string &fields)
{
    const std::string message = "8=FIX.4.2\0019=" + std::to_string(fields.size()) + "\001" + fields;
    unsigned int sum = 0;
    for (const char c : message)
    {
        sum += static_cast<unsigned char>(c);
    }
    char checkSum[16];
    std::snprintf(checkSum, sizeof(checkSum), "10=%03u\001", sum % 256);
    return message + checkSum;
}

struct
{
    const char *fields;
    bool named; // whether both CompIDs come before the field that cannot be read
} const unreadable[] = {
    {"x=1\00135=A\00134=1\00149=PEER\00152=20261227-00:00:00\00156=ACC\00198=0\001108=30\001", false},
    {"35=A\001x=1\00134=1\00149=PEER\00152=20261227-00:00:00\00156=ACC\00198=0\001108=30\001", false},
    {"35=A\00134=1\00149=PEER\001=1\00152=20261227-00:00:00\00156=ACC\00198=0\001108=30\001", false},
    {"35=A\00134=1\00149=PEER\00199999999999=1\00156=ACC\00198=0\001108=30\001", false},
    {"35=A\00134=1\00149=PEER\00152=20261227-00:00:00\00156=ACC\001x=0\001108=30\001", true},
    {"35=A\00134=1\00149=PEER\00152=20261227-00:00:00\00156=ACC\00198=0\001x=30\001", true}};

SessionSettings acceptorSettings(int port, bool tls)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\n";
#if (HAVE_SSL > 0)
    if (tls)
    {
        config << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
               << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
               << "SSLProtocol=all\n";
    }
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=PEER\n";
    return SessionSettings(config);
}

template <typename AcceptorType> void checkAnUnreadableFirstMessageCostsItsConnection(bool tls)
{
    LogonCounter application;
    MemoryStoreFactory stores;
    Events events;
    const int port = freePort();
    AcceptorType acceptor(application, stores, acceptorSettings(port, tls), events);
    acceptor.start();
    const SessionID id("FIX.4.2", "ACC", "PEER");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    int refused = 0;
    int unnamed = 0;
    for (const auto &[fields, named] : unreadable)
    {
        INFO(fields);
        const std::string message = framed(fields);
        CHECK(Session::lookupSession(message, true) == (named ? session : nullptr));

        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(message));
        client.read(seconds(5), {});
        CHECK(client.closed());
        CHECK(client.received.empty());

        // The log of the session it names says why, or else the transport's.
        ++(named ? refused : unnamed);
        CHECK(events.count("session: Logon message is not valid") == refused);
        CHECK(events.count("transport: Session not found for incoming message: ") == unnamed);
        // The connection is gone once the session is no longer registered for it.
        REQUIRE(within(seconds(10), [&] { return !Session::isSessionRegistered(id); }));
    }
    CHECK(session->getExpectedSenderNum() == 1);
    CHECK(session->getExpectedTargetNum() == 1);

    // The acceptor goes on, and the session's counterparty logs on.
    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("PEER"));
    logon.getHeader().set(TargetCompID("ACC"));
    logon.getHeader().set(MsgSeqNum(1));
    logon.getHeader().set(SendingTime::now());
    logon.set(EncryptMethod(0));
    logon.set(HeartBtInt(30));
    Wire client(port, tls);
    REQUIRE(client.connected());
    REQUIRE(client.send(logon.toString()));
    client.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
    CHECK(has(client.received, "A"));
    CHECK(within(seconds(5), [&] { return application.logons == 1; }));

    acceptor.stop(true);
}
} // namespace

TEST_CASE("FirstMessageTests")
{
    SECTION("SocketAcceptor") { checkAnUnreadableFirstMessageCostsItsConnection<SocketAcceptor>(false); }
    SECTION("ThreadedSocketAcceptor")
    {
        checkAnUnreadableFirstMessageCostsItsConnection<ThreadedSocketAcceptor>(false);
    }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketAcceptor") { checkAnUnreadableFirstMessageCostsItsConnection<SSLSocketAcceptor>(true); }
    SECTION("ThreadedSSLSocketAcceptor")
    {
        checkAnUnreadableFirstMessageCostsItsConnection<ThreadedSSLSocketAcceptor>(true);
    }
#endif
}
