#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786)
#include "stdafx.h"
#else
#include "config.h"
#endif

#include "RecordingLogs.h"
#include "TestPorts.h"
#include "TestWire.h"

#include <HostDetailsProvider.h>
#include <MessageStore.h>
#include <Session.h>
#include <SessionSettings.h>
#include <SocketInitiator.h>
#include <ThreadedSocketInitiator.h>
#if (HAVE_SSL > 0)
#include <SSLSocketInitiator.h>
#include <ThreadedSSLSocketInitiator.h>
#endif

#include "catch_amalgamated.hpp"

#include <chrono>
#include <sstream>
#include <string>
#include <vector>

using namespace FIX;

// With HostSelectionPolicy=PRIORITY a session moves on from a host where it did not log on, however long the attempt
// took, and starts over at its first host only after a logon or a time without attempts (#369). Before, it started over
// whenever the interval had passed since its last attempt, and never got past a first host that was silent.

namespace
{
const std::string FAILOVER = "FIX.4.2:FAILOVER->HOSTS";

// One session that attempts to connect at every pass, a second apart, and starts over at its first host if it may.
SessionSettings failingOver(int firstPort, int secondPort, const std::string &extra)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n"
           << "ReconnectInterval=0\nHostSelectionPolicy=PRIORITY\nHostSelectionPolicyPriorityStartOverInterval=0\n"
           << "SocketConnectHost=127.0.0.1\nSocketConnectPort=" << firstPort
           << "\nSocketConnectHost1=127.0.0.1\nSocketConnectPort1=" << secondPort << "\n"
           << extra << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=FAILOVER\nTargetCompID=HOSTS\n";
    return SessionSettings(config);
}

// An initiator without a network. It notes for each attempt whether the one before it is said to have failed, and the
// test says what becomes of the connection.
class NotingInitiator : public Initiator
{
public:
    using Initiator::connect;
    using Initiator::Initiator;
    using Initiator::setConnected;
    using Initiator::setDisconnected;

    // Ends the attempt under way, or its connection, lets a pass make the next one, and returns what that was told.
    bool nextFollowsAFailure(const SessionID &sessionID)
    {
        const std::size_t before = afterFailure.size();
        setDisconnected(sessionID);
        connect();
        REQUIRE(afterFailure.size() == before + 1);
        return afterFailure.back();
    }

    std::vector<bool> afterFailure;

private:
    void onStart() override {}
    bool onPoll() override { return false; }
    void onStop() override {}
    void doConnect(const SessionID &sessionID, const Dictionary &) override
    {
        afterFailure.push_back(lastAttemptFailed(sessionID));
        setPending(sessionID);
    }
};

class SilentResponder : public Responder
{
    bool send(const std::string &) override { return true; }
    void disconnect() override {}
};

Message logonFromHosts()
{
    Message logon;
    logon.getHeader().setField(BeginString("FIX.4.2"));
    logon.getHeader().setField(MsgType("A"));
    logon.getHeader().setField(MsgSeqNum(1));
    logon.getHeader().setField(SenderCompID("HOSTS"));
    logon.getHeader().setField(TargetCompID("FAILOVER"));
    logon.getHeader().setField(SendingTime(UtcTimeStamp::now()));
    logon.setField(EncryptMethod(0));
    logon.setField(HeartBtInt(30));
    return logon;
}

// Neither host has a listener, so every attempt is refused. The second one must follow at the second host.
template <typename InitiatorType> void checkFailsOver(const std::string &extra)
{
    NullApplication application;
    MemoryStoreFactory storeFactory;
    RecordingLogs logs;
    const std::vector<int> ports = freePorts(2);
    InitiatorType initiator(application, storeFactory, failingOver(ports[0], ports[1], extra), logs);
    initiator.start();
    const bool failedOver = within(std::chrono::seconds(10),
                                   [&]()
                                   {
                                       return logs.holds(FAILOVER + " event Connecting to 127.0.0.1 on port " +
                                                         std::to_string(ports[1]) + " (Source :0) ReconnectInterval=0");
                                   });
    initiator.stop(true);

    CHECK(failedOver);
}

#if (HAVE_SSL > 0)
std::string tlsSettings()
{
    return "CertificationAuthoritiesFile=" + certPath("certs/cacert.pem") +
           "\nClientCertificateFile=" + certPath("127_0_0_1_client.crt") +
           "\nClientCertificateKeyFile=" + certPath("127_0_0_1_client.key") + "\n";
}
#endif
} // namespace

TEST_CASE("HostFailoverTests")
{
    SECTION("theHostAfterAnAttempt")
    {
        const SessionID session("FIX.4.2", "FAILOVER", "HOSTS");
        Dictionary settings;
        for (const char *number : {"", "1", "2"})
        {
            settings.setString(std::string("SocketConnectHost") + number, std::string("host") + number);
            settings.setString(std::string("SocketConnectPort") + number, "8000");
        }
        time_t now = 0;
        HostDetailsProvider provider;
        provider.getTime = [&now]() { return now; };

        // Every attempt takes longer than the interval.
        settings.setString(HOST_SELECTION_POLICY, HostDetailsProvider::HOST_SELECTION_POLICY_PRIORITY);
        settings.setInt(HOST_SELECTION_POLICY_PRIORITY_START_OVER_INTERVAL, 20);
        CHECK(provider.getHost(session, settings, false).address == "host");
        now += 135;
        CHECK(provider.getHost(session, settings, true).address == "host1");
        now += 135;
        CHECK(provider.getHost(session, settings, true).address == "host2");
        now += 135;
        CHECK(provider.getHost(session, settings, true).address == "host");
        now += 135;
        CHECK(provider.getHost(session, settings, true).address == "host1");

        // Once logged on the interval decides, counted from the last attempt.
        now += 19;
        CHECK(provider.getHost(session, settings, false).address == "host2");
        now += 135;
        CHECK(provider.getHost(session, settings, true).address == "host");
        now += 135;
        CHECK(provider.getHost(session, settings, true).address == "host1");
        now += 20;
        CHECK(provider.getHost(session, settings, false).address == "host");

        // The default policy takes the next host in any case.
        settings.setString(HOST_SELECTION_POLICY, "ROUNDROBIN");
        now += 135;
        CHECK(provider.getHost(session, settings, false).address == "host1");
        now += 135;
        CHECK(provider.getHost(session, settings, true).address == "host2");
    }

    SECTION("anAttemptHasFailedUntilALogon")
    {
        NullApplication application;
        MemoryStoreFactory storeFactory;
        SilentResponder responder;
        const SessionID sessionID("FIX.4.2", "FAILOVER", "HOSTS");
        NotingInitiator initiator(application, storeFactory, failingOver(1, 2, ""));
        Session *session = Session::lookupSession(sessionID);
        REQUIRE(session);

        // The first attempt follows none. Refused, or given up after some passes, it has failed.
        initiator.poll();
        REQUIRE(initiator.afterFailure == std::vector<bool>{false});
        initiator.connect();
        CHECK(initiator.nextFollowsAFailure(sessionID));

        // So has one that got a connection but no logon.
        initiator.setConnected(sessionID);
        initiator.connect();
        CHECK(initiator.nextFollowsAFailure(sessionID));

        // One with a logon has not, however the session ends. The next one can fail again.
        initiator.setConnected(sessionID);
        session->setResponder(&responder);
        session->next(UtcTimeStamp::now());
        session->next(logonFromHosts(), UtcTimeStamp::now());
        CHECK(session->isLoggedOn());
        initiator.connect();
        session->disconnect();
        CHECK_FALSE(initiator.nextFollowsAFailure(sessionID));
        CHECK(initiator.nextFollowsAFailure(sessionID));

        // Nor does a failure count once the session has not been trying for a while, here because it was disabled.
        initiator.setDisconnected(sessionID);
        session->logout();
        initiator.connect();
        session->logon();
        CHECK_FALSE(initiator.nextFollowsAFailure(sessionID));

        // Or because the initiator was stopped.
        initiator.stop(true);
        initiator.start();
        CHECK_FALSE(initiator.nextFollowsAFailure(sessionID));
        initiator.stop(true);
    }

    SECTION("theReactorFailsOver") { checkFailsOver<SocketInitiator>(""); }
    SECTION("theThreadedTransportFailsOver") { checkFailsOver<ThreadedSocketInitiator>(""); }
#if (HAVE_SSL > 0)
    SECTION("theSSLReactorFailsOver") { checkFailsOver<SSLSocketInitiator>(tlsSettings()); }
    SECTION("theThreadedSSLTransportFailsOver") { checkFailsOver<ThreadedSSLSocketInitiator>(tlsSettings()); }
#endif
}
