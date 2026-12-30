#include "config.h"

#include "TestHelper.h"
#include "TestPorts.h"
#include "TestWire.h"
#include "catch_amalgamated.hpp"

#include <Application.h>
#include <FixFields.h>
#include <FixValues.h>
#include <MessageStore.h>
#include <Session.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <SocketInitiator.h>
#include <ThreadedSocketAcceptor.h>
#include <ThreadedSocketInitiator.h>
#include <Utility.h>
#include <fix42/Logon.h>
#include <fix42/Logout.h>
#include <fix42/TestRequest.h>
#if (HAVE_SSL > 0)
#include <SSLSocketAcceptor.h>
#include <SSLSocketInitiator.h>
#include <ThreadedSSLSocketAcceptor.h>
#include <ThreadedSSLSocketInitiator.h>
#endif

#include <atomic>
#include <chrono>
#include <sstream>
#include <string>

using namespace FIX;
using namespace std::chrono;

// A connection hands each message it reads to its session. Once the session has disconnected it -- answering its
// counterparty's Logout, say -- what is left of the read is no longer the session's. A Logon read together with that
// Logout used to log the session on again with no connection: the Logon was answered, numbered and stored, but never
// sent, and on a threaded transport nothing logged the session out again (#300).

namespace
{
class CountingApplication : public NullApplication
{
public:
    std::atomic<int> logons{0};
    std::atomic<int> logouts{0};
    std::atomic<int> logonsMade{0};

    void toAdmin(Message &message, const SessionID &) override
    {
        if (message.getHeader().getField(FIELD::MsgType) == MsgType_Logon)
        {
            ++logonsMade;
        }
    }
    void onLogon(const SessionID &) override { ++logons; }
    void onLogout(const SessionID &) override { ++logouts; }
};

// An application that disconnects its own session from the callback for its counterparty's Logon.
class DisconnectingApplication : public CountingApplication
{
public:
    void fromAdmin(const Message &message, const SessionID &id)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
    {
        if (message.getHeader().getField(FIELD::MsgType) == MsgType_Logon)
        {
            if (Session *session = Session::lookupSession(id))
            {
                session->disconnect();
            }
        }
    }
};

// An application that refuses its counterparty's Logon.
class RefusingApplication : public CountingApplication
{
public:
    std::atomic<int> logonsRefused{0};

    void fromAdmin(const Message &message, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
    {
        if (message.getHeader().getField(FIELD::MsgType) == MsgType_Logon)
        {
            ++logonsRefused;
            throw RejectLogon("refused");
        }
    }
};

// The MsgSeqNum of the first message of this type in wire, or -1.
int seqOf(const std::string &wire, const std::string &msgType)
{
    const std::size_t type = wire.find("\00135=" + msgType + "\001");
    if (type == std::string::npos)
    {
        return -1;
    }
    const std::size_t seq = wire.find("\00134=", type);
    if (seq == std::string::npos)
    {
        return -1;
    }
    return std::atoi(wire.c_str() + seq + 4);
}

std::string logon(const std::string &sender, const std::string &target, int seq, bool reset = false)
{
    FIX42::Logon message;
    message.getHeader().set(SenderCompID(sender));
    message.getHeader().set(TargetCompID(target));
    message.getHeader().set(MsgSeqNum(seq));
    message.getHeader().set(SendingTime::now());
    message.set(EncryptMethod(0));
    message.set(HeartBtInt(30));
    if (reset)
    {
        message.set(ResetSeqNumFlag(true));
    }
    return message.toString();
}

std::string logout(const std::string &sender, const std::string &target, int seq)
{
    FIX42::Logout message;
    message.getHeader().set(SenderCompID(sender));
    message.getHeader().set(TargetCompID(target));
    message.getHeader().set(MsgSeqNum(seq));
    message.getHeader().set(SendingTime::now());
    return message.toString();
}

std::string testRequest(const std::string &sender, const std::string &target, int seq)
{
    FIX42::TestRequest message;
    message.getHeader().set(SenderCompID(sender));
    message.getHeader().set(TargetCompID(target));
    message.getHeader().set(MsgSeqNum(seq));
    message.getHeader().set(SendingTime::now());
    message.set(TestReqID("BEHIND"));
    return message.toString();
}

// Whether wire holds the Heartbeat that answers testRequest(). One sent for HeartBtInt has no TestReqID.
bool testRequestAnswered(const std::string &wire)
{
    return has(wire, "0") && wire.find("\001112=BEHIND\001") != std::string::npos;
}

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

// A logged-on counterparty sends its Logout and a Logon in one write. The Logout is answered and the session
// disconnected; the Logon, read with it, must not reach the session, whose connection that is no longer. Once the
// connection is gone, the session is logged out once, its sequence numbers are where the Logout left them, and the
// counterparty's next connection logs on with the number that follows.
template <typename AcceptorType> void checkAReadAfterTheLogoutIsDropped(bool tls, bool reset)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, tls));
    acceptor.start();
    const SessionID id("FIX.4.2", "ACC", "PEER");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(logon("PEER", "ACC", 1)));
        client.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
        REQUIRE(seqOf(client.received, "A") == 1);
        REQUIRE(within(seconds(5), [&] { return application.logons == 1; }));

        client.received.clear();
        REQUIRE(client.send(logout("PEER", "ACC", 2) + logon("PEER", "ACC", 3, reset)));
        client.read(seconds(5), {});
        CHECK(client.closed());
        CHECK(seqOf(client.received, "5") == 2);
        CHECK_FALSE(has(client.received, "A"));
    }

    // The connection is gone once the session is no longer registered for it.
    REQUIRE(within(seconds(10), [&] { return !Session::isSessionRegistered(id); }));
    CHECK(application.logons == 1);
    CHECK(application.logouts == 1);
    CHECK(application.logonsMade == 1);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->getExpectedSenderNum() == 3);
    CHECK(session->getExpectedTargetNum() == 3);

    {
        Wire again(port, tls);
        REQUIRE(again.connected());
        REQUIRE(again.send(logon("PEER", "ACC", 3)));
        again.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
        CHECK(seqOf(again.received, "A") == 3);
        // onLogon() comes after the answer is sent.
        CHECK(within(seconds(5), [&] { return application.logons == 2; }));
        CHECK(session->isLoggedOn());
    }

    acceptor.stop(true);
}

SessionSettings initiatorSettings(int port, bool tls)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
           << "\nReconnectInterval=30\nHeartBtInt=30\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n";
#if (HAVE_SSL > 0)
    if (tls)
    {
        config << "CertificationAuthoritiesFile=" << certPath("certs/cacert.pem") << "\n"
               << "ClientCertificateFile=" << certPath("127_0_0_1_client.crt") << "\n"
               << "ClientCertificateKeyFile=" << certPath("127_0_0_1_client.key") << "\n"
               << "CertificateVerifyLevel=0\n";
    }
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI\nTargetCompID=ACC\n";
    return SessionSettings(config);
}

// An initiator that says whether it counts a session disconnected, which Initiator keeps to its subclasses.
template <typename InitiatorType> class ObservedInitiator : public InitiatorType
{
public:
    using InitiatorType::InitiatorType;
    bool disconnected(const SessionID &id) const { return this->isDisconnected(id); }
};

// The initiator's side of the same read. Its acceptor sends a Logout and, with it, a Logon carrying
// ResetSeqNumFlag=Y, which an initiator answers as its counterparty's reset. The initiator answers the Logout and
// disconnects; the Logon must not reach the session.
template <typename InitiatorType> void checkAnInitiatorsReadAfterTheLogoutIsDropped(bool tls)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    Listener listener;
    ObservedInitiator<InitiatorType> initiator(application, factory, initiatorSettings(listener.port(), tls));
    initiator.start();
    const SessionID id("FIX.4.2", "INI", "ACC");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire peer(listener, seconds(10), tls);
        REQUIRE(peer.connected());
        peer.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
        REQUIRE(seqOf(peer.received, "A") == 1);
        REQUIRE(peer.send(logon("ACC", "INI", 1)));
        REQUIRE(within(seconds(5), [&] { return application.logons == 1; }));

        peer.received.clear();
        REQUIRE(peer.send(logout("ACC", "INI", 2) + logon("ACC", "INI", 3, true)));
        peer.read(seconds(5), {});
        CHECK(peer.closed());
        CHECK(seqOf(peer.received, "5") == 2);
        CHECK_FALSE(has(peer.received, "A"));
    }

    // The connection is gone once the initiator counts its session disconnected.
    REQUIRE(within(seconds(10), [&] { return initiator.disconnected(id); }));
    CHECK(application.logons == 1);
    CHECK(application.logouts == 1);
    CHECK(application.logonsMade == 1);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->getExpectedSenderNum() == 3);
    CHECK(session->getExpectedTargetNum() == 3);

    initiator.stop(true);
}

// Nothing read after a threaded acceptor's connection is disconnected reaches a session, whatever disconnected it. The
// session's counterparty then logs on with its first message.
template <typename AcceptorType> void checkAReadAfterTheDisconnectReachesNoSession(bool tls)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, tls));
    acceptor.start();
    const SessionID id("FIX.4.2", "ACC", "PEER");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(logon("NOBODY", "ACC", 1) + logon("PEER", "ACC", 1)));
        client.read(seconds(5), {});
        CHECK(client.closed());
        CHECK_FALSE(has(client.received, "A"));
    }

    {
        Wire again(port, tls);
        REQUIRE(again.connected());
        REQUIRE(again.send(logon("PEER", "ACC", 1)));
        // A connection waits up to 5 s for an earlier one to give the session up.
        again.read(seconds(10), [](const std::string &received) { return has(received, "A"); });
        CHECK(seqOf(again.received, "A") == 1);
        CHECK(within(seconds(5), [&] { return application.logons == 1; }));
        CHECK(session->isLoggedOn());
        CHECK(application.logonsMade == 1);
    }

    acceptor.stop(true);
}

// The application disconnects its session while the session handles its counterparty's Logon, so the connection is
// disconnected under the Logon. Whatever the Logon then does, the session must not be left logged on once the
// connection has gone, with no logout reported.
template <typename AcceptorType> void checkASessionDisconnectedDuringItsLogonEndsLoggedOut(bool tls)
{
    DisconnectingApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, tls));
    acceptor.start();
    const SessionID id("FIX.4.2", "ACC", "PEER");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(logon("PEER", "ACC", 1)));
        client.read(seconds(5), {});
        // Closed from fromAdmin(), so after the connection bound the session.
        REQUIRE(client.closed());
    }

    // The connection is gone once the session is no longer registered for it.
    REQUIRE(within(seconds(10), [&] { return !Session::isSessionRegistered(id); }));
    CHECK_FALSE(session->isLoggedOn());
    CHECK(application.logons == application.logouts);

    acceptor.stop(true);
}

// A counterparty's Logon and what it sent right behind it arrive in the connection's first read. All of it is handled
// then: the reactor acceptors handed on the Logon alone, and the rest waited until the counterparty next sent (#304).
template <typename AcceptorType> void checkAnAcceptorsFirstReadIsHandedOnWhole(bool tls)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, tls));
    acceptor.start();

    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(logon("PEER", "ACC", 1) + testRequest("PEER", "ACC", 2)));
        client.read(seconds(5), testRequestAnswered);
        CHECK(testRequestAnswered(client.received));
        CHECK(seqOf(client.received, "A") == 1);
        CHECK(seqOf(client.received, "0") == 2);
    }

    acceptor.stop(true);
}

template <typename InitiatorType> void checkAnInitiatorsFirstReadIsHandedOnWhole(bool tls)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    Listener listener;
    InitiatorType initiator(application, factory, initiatorSettings(listener.port(), tls));
    initiator.start();

    {
        Wire peer(listener, seconds(10), tls);
        REQUIRE(peer.connected());
        peer.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
        REQUIRE(seqOf(peer.received, "A") == 1);
        REQUIRE(peer.send(logon("ACC", "INI", 1) + testRequest("ACC", "INI", 2)));
        peer.read(seconds(5), testRequestAnswered);
        CHECK(testRequestAnswered(peer.received));
        CHECK(seqOf(peer.received, "0") == 2);
    }

    initiator.stop(true);
}

// The rest of the first read is dropped when its first message disconnected the session: here the application refuses
// each Logon it sees, and may see one only.
template <typename AcceptorType> void checkNothingBehindARefusedLogonIsHandedOn(bool tls)
{
    RefusingApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, tls));
    acceptor.start();
    const SessionID id("FIX.4.2", "ACC", "PEER");

    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(logon("PEER", "ACC", 1) + logon("PEER", "ACC", 2)));
        client.read(seconds(5), {});
        CHECK(client.closed());
        CHECK(has(client.received, "5"));
    }

    // The connection is gone once the session is no longer registered for it.
    REQUIRE(within(seconds(10), [&] { return !Session::isSessionRegistered(id); }));
    CHECK(application.logonsRefused == 1);

    acceptor.stop(true);
}

// A garbled message from its counterparty makes an initiator that awaits the Logon give the connection up. A Logon read
// with it must not log the session on: the reactor initiators had shut the socket down and handed it on (#351).
template <typename InitiatorType> void checkNothingBehindAGarbledAnswerIsHandedOn(bool tls)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    Listener listener;
    ObservedInitiator<InitiatorType> initiator(application, factory, initiatorSettings(listener.port(), tls));
    initiator.start();
    const SessionID id("FIX.4.2", "INI", "ACC");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire peer(listener, seconds(10), tls);
        REQUIRE(peer.connected());
        peer.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
        REQUIRE(seqOf(peer.received, "A") == 1);
        std::string garbled = testRequest("ACC", "INI", 1);
        char &lastOfChecksum = garbled[garbled.size() - 2];
        lastOfChecksum = lastOfChecksum == '0' ? '1' : '0';
        REQUIRE(peer.send(garbled + logon("ACC", "INI", 1)));
        peer.read(seconds(5), {});
        CHECK(peer.closed());
    }

    // The connection is gone once the initiator counts its session disconnected.
    REQUIRE(within(seconds(10), [&] { return initiator.disconnected(id); }));
    CHECK(application.logons == 0);
    CHECK(session->getExpectedTargetNum() == 1);

    initiator.stop(true);
}
} // namespace

TEST_CASE("NothingBehindAGarbledAnswerIsHandedOn", "[ReadAfterDisconnectTests]")
{
    SECTION("SocketInitiator") { checkNothingBehindAGarbledAnswerIsHandedOn<SocketInitiator>(false); }
    SECTION("ThreadedSocketInitiator") { checkNothingBehindAGarbledAnswerIsHandedOn<ThreadedSocketInitiator>(false); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketInitiator") { checkNothingBehindAGarbledAnswerIsHandedOn<SSLSocketInitiator>(true); }
    SECTION("ThreadedSSLSocketInitiator")
    {
        checkNothingBehindAGarbledAnswerIsHandedOn<ThreadedSSLSocketInitiator>(true);
    }
#endif
}

TEST_CASE("AConnectionsFirstReadIsHandedOnWhole", "[ReadAfterDisconnectTests]")
{
    SECTION("SocketAcceptor") { checkAnAcceptorsFirstReadIsHandedOnWhole<SocketAcceptor>(false); }
    SECTION("ThreadedSocketAcceptor") { checkAnAcceptorsFirstReadIsHandedOnWhole<ThreadedSocketAcceptor>(false); }
    SECTION("SocketInitiator") { checkAnInitiatorsFirstReadIsHandedOnWhole<SocketInitiator>(false); }
    SECTION("ThreadedSocketInitiator") { checkAnInitiatorsFirstReadIsHandedOnWhole<ThreadedSocketInitiator>(false); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketAcceptor") { checkAnAcceptorsFirstReadIsHandedOnWhole<SSLSocketAcceptor>(true); }
    SECTION("ThreadedSSLSocketAcceptor") { checkAnAcceptorsFirstReadIsHandedOnWhole<ThreadedSSLSocketAcceptor>(true); }
    SECTION("SSLSocketInitiator") { checkAnInitiatorsFirstReadIsHandedOnWhole<SSLSocketInitiator>(true); }
    SECTION("ThreadedSSLSocketInitiator")
    {
        checkAnInitiatorsFirstReadIsHandedOnWhole<ThreadedSSLSocketInitiator>(true);
    }
#endif
}

TEST_CASE("NothingBehindARefusedLogonIsHandedOn", "[ReadAfterDisconnectTests]")
{
    SECTION("SocketAcceptor") { checkNothingBehindARefusedLogonIsHandedOn<SocketAcceptor>(false); }
    SECTION("ThreadedSocketAcceptor") { checkNothingBehindARefusedLogonIsHandedOn<ThreadedSocketAcceptor>(false); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketAcceptor") { checkNothingBehindARefusedLogonIsHandedOn<SSLSocketAcceptor>(true); }
    SECTION("ThreadedSSLSocketAcceptor") { checkNothingBehindARefusedLogonIsHandedOn<ThreadedSSLSocketAcceptor>(true); }
#endif
}

TEST_CASE("AReadAfterTheSessionsOwnLogoutIsNotHandedToIt", "[ReadAfterDisconnectTests]")
{
    SECTION("SocketAcceptor") { checkAReadAfterTheLogoutIsDropped<SocketAcceptor>(false, false); }
    SECTION("SocketAcceptor, the Logon resetting") { checkAReadAfterTheLogoutIsDropped<SocketAcceptor>(false, true); }
    SECTION("ThreadedSocketAcceptor") { checkAReadAfterTheLogoutIsDropped<ThreadedSocketAcceptor>(false, false); }
    SECTION("ThreadedSocketAcceptor, the Logon resetting")
    {
        checkAReadAfterTheLogoutIsDropped<ThreadedSocketAcceptor>(false, true);
    }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketAcceptor") { checkAReadAfterTheLogoutIsDropped<SSLSocketAcceptor>(true, false); }
    SECTION("ThreadedSSLSocketAcceptor") { checkAReadAfterTheLogoutIsDropped<ThreadedSSLSocketAcceptor>(true, false); }
#endif
}

TEST_CASE("AnInitiatorsReadAfterItsOwnLogoutIsNotHandedToIt", "[ReadAfterDisconnectTests]")
{
    SECTION("SocketInitiator") { checkAnInitiatorsReadAfterTheLogoutIsDropped<SocketInitiator>(false); }
    SECTION("ThreadedSocketInitiator") { checkAnInitiatorsReadAfterTheLogoutIsDropped<ThreadedSocketInitiator>(false); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketInitiator") { checkAnInitiatorsReadAfterTheLogoutIsDropped<SSLSocketInitiator>(true); }
    SECTION("ThreadedSSLSocketInitiator")
    {
        checkAnInitiatorsReadAfterTheLogoutIsDropped<ThreadedSSLSocketInitiator>(true);
    }
#endif
}

TEST_CASE("AReadAfterAConnectionIsDisconnectedReachesNoSession", "[ReadAfterDisconnectTests]")
{
    SECTION("ThreadedSocketAcceptor") { checkAReadAfterTheDisconnectReachesNoSession<ThreadedSocketAcceptor>(false); }
#if (HAVE_SSL > 0)
    SECTION("ThreadedSSLSocketAcceptor")
    {
        checkAReadAfterTheDisconnectReachesNoSession<ThreadedSSLSocketAcceptor>(true);
    }
#endif
}

TEST_CASE("ASessionDisconnectedDuringItsLogonIsLoggedOutWhenItsConnectionEnds", "[ReadAfterDisconnectTests]")
{
    SECTION("ThreadedSocketAcceptor")
    {
        checkASessionDisconnectedDuringItsLogonEndsLoggedOut<ThreadedSocketAcceptor>(false);
    }
#if (HAVE_SSL > 0)
    SECTION("ThreadedSSLSocketAcceptor")
    {
        checkASessionDisconnectedDuringItsLogonEndsLoggedOut<ThreadedSSLSocketAcceptor>(true);
    }
#endif
}
