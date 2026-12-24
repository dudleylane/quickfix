#include "config.h"

#include "TestHelper.h"
#include "catch_amalgamated.hpp"

#include <Application.h>
#include <DataDictionaryProvider.h>
#include <FixFields.h>
#include <FixValues.h>
#include <Log.h>
#include <MessageStore.h>
#include <Responder.h>
#include <Session.h>

#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>

using namespace FIX;

// Session::next() lets InvalidMessage out, which every transport catches. Any other exception that leaves it is caught
// by nothing, and ends the process with every session it runs (GHSA-r3vw-v9c7-cv5f).

namespace
{
// A session named ACC/PEER with everything around it: the application, the responder, a store whose calls can be made
// to fail and a log that can act on an event. next() runs on the test's thread, so what leaves it lands in the test.
class Harness : public NullApplication, public Responder, public MessageStoreFactory, public LogFactory
{
public:
    explicit Harness(bool initiator = false)
    {
        const SessionID id("FIX.4.2", "ACC", "PEER");
        DataDictionaryProvider dictionaries;
        dictionaries.addTransportDataDictionary(id.getBeginString(), TestSettings::pathForSpec("FIX42"));
        const UtcTimeOnly midnight(0, 0, 0);
        session = std::make_unique<Session>([]() { return UtcTimeStamp::now(); }, *this, *this, id, dictionaries,
                                            TimeRange(midnight, midnight, -1, -1), initiator ? 30 : 0, this);
        session->setResponder(this);
    }

    // A message from the counterparty.
    static Message from(const std::string &type, SEQNUM seqNum, const std::string &beginString = "FIX.4.2")
    {
        Message message;
        message.getHeader().setField(BeginString(beginString));
        message.getHeader().setField(MsgType(type));
        message.getHeader().setField(SenderCompID("PEER"));
        message.getHeader().setField(TargetCompID("ACC"));
        message.getHeader().setField(MsgSeqNum(seqNum));
        message.getHeader().setField(SendingTime(UtcTimeStamp::now()));
        if (type == MsgType_Logon)
        {
            message.setField(EncryptMethod(0));
            message.setField(HeartBtInt(30));
        }
        return message;
    }

    // As the transports hand it on: its bytes.
    void next(const Message &message) { session->next(message.toString(), UtcTimeStamp::now()); }

    void logOn(SEQNUM seqNum = 1)
    {
        session->setResponder(this);
        next(from(MsgType_Logon, seqNum));
        REQUIRE(session->isLoggedOn());
    }

    // Application
    void fromAdmin(const Message &message, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
    {
        const std::string &type = message.getHeader().getField(FIELD::MsgType);
        if (onLogout && type == MsgType_Logout)
        {
            onLogout();
        }
        if (onSequenceReset && type == MsgType_SequenceReset)
        {
            onSequenceReset();
        }
    }

    // Responder
    bool send(const std::string &message) override
    {
        sent = message;
        return true;
    }
    void disconnect() override { ++disconnected; }

    // MessageStoreFactory and LogFactory
    MessageStore *create(const UtcTimeStamp &now, const SessionID &) override { return new Store(now, *this); }
    void destroy(MessageStore *store) override { delete store; }
    Log *create() override { return new Events(*this); }
    Log *create(const SessionID &) override { return new Events(*this); }
    void destroy(Log *log) override { delete log; }

    std::string failing;           // the store call that fails
    std::string event;             // at an event that starts with this,
    std::function<void()> atEvent; // this runs, once
    std::function<void()> onLogout;
    std::function<void()> onSequenceReset;
    std::string sent;
    int disconnected = 0;
    std::unique_ptr<Session> session;

private:
    class Store : public MemoryStore
    {
    public:
        Store(const UtcTimeStamp &now, Harness &harness) : MemoryStore(now), m_harness(harness) {}
        void incrNextTargetMsgSeqNum() EXCEPT(IOException) override
        {
            fail("incrNextTargetMsgSeqNum");
            MemoryStore::incrNextTargetMsgSeqNum();
        }
        void reset(const UtcTimeStamp &now) EXCEPT(IOException) override
        {
            fail("reset");
            MemoryStore::reset(now);
        }

    private:
        void fail(const std::string &call)
        {
            if (m_harness.failing == call)
            {
                throw IOException(call);
            }
        }
        Harness &m_harness;
    };

    class Events : public NullLog
    {
    public:
        explicit Events(Harness &harness) : m_harness(harness) {}
        void onEvent(const std::string &text) override
        {
            if (m_harness.atEvent && text.compare(0, m_harness.event.size(), m_harness.event) == 0)
            {
                std::exchange(m_harness.atEvent, nullptr)();
            }
        }

    private:
        Harness &m_harness;
    };
};
} // namespace

TEST_CASE("SessionNextLetsNoExceptionOutTests")
{
    SECTION("aResettingLogonNumberedZeroIsRefusedAndResetsNothing")
    {
        Harness harness;
        harness.session->setNextSenderMsgSeqNum(5);
        harness.session->setNextTargetMsgSeqNum(5);
        Message logon = Harness::from(MsgType_Logon, 0);

        SECTION("theLogonAsksForTheReset") { logon.setField(ResetSeqNumFlag(true)); }
        SECTION("theSessionResetsOnLogon") { harness.session->setResetOnLogon(true); }
        SECTION("aPossibleDuplicate")
        {
            logon.setField(ResetSeqNumFlag(true));
            logon.getHeader().setField(PossDupFlag(true));
        }

        CHECK_NOTHROW(harness.next(logon));
        CHECK(1 == harness.disconnected);
        CHECK(harness.sent.find("\00135=5\001") != std::string::npos);
        CHECK(harness.sent.find("\00158=MsgSeqNum too low, expecting 1 but received 0\001") != std::string::npos);
        CHECK(6 == harness.session->getExpectedSenderNum()); // the Logout took 5
        CHECK(5 == harness.session->getExpectedTargetNum());

        harness.session->setResetOnLogon(false);
        harness.logOn(5);
    }

    SECTION("aLoggedOnCounterpartysResettingLogonNumberedZeroLogsItOut")
    {
        Harness harness;
        harness.logOn();
        Message logon = Harness::from(MsgType_Logon, 0);
        logon.setField(ResetSeqNumFlag(true));
        CHECK_NOTHROW(harness.next(logon));
        CHECK(1 == harness.disconnected);
        CHECK(!harness.session->isLoggedOn());
        CHECK(2 == harness.session->getExpectedTargetNum());
    }

    SECTION("anInitiatorRefusesAResettingLogonNumberedZeroInAnswerToItsOwn")
    {
        Harness harness(true);
        harness.session->next(UtcTimeStamp::now());
        REQUIRE(harness.session->sentLogon());
        Message logon = Harness::from(MsgType_Logon, 0);
        logon.setField(ResetSeqNumFlag(true));
        CHECK_NOTHROW(harness.next(logon));
        CHECK(1 == harness.disconnected);
        CHECK(!harness.session->isLoggedOn());
        CHECK(1 == harness.session->getExpectedTargetNum());
    }

    SECTION("aLogoutInAnotherBeginStringThatFromAdminThrowsFor")
    {
        Harness harness;
        harness.logOn();
        SECTION("FieldNotFound")
        {
            harness.onLogout = []() { throw FieldNotFound(FIELD::Text); };
        }
        SECTION("IncorrectDataFormat")
        {
            harness.onLogout = []() { throw IncorrectDataFormat(FIELD::Text); };
        }
        SECTION("IncorrectTagValue")
        {
            harness.onLogout = []() { throw IncorrectTagValue(FIELD::Text); };
        }
        SECTION("RejectLogon")
        {
            harness.onLogout = []() { throw RejectLogon("not a Logon"); };
        }
        CHECK_NOTHROW(harness.next(Harness::from(MsgType_Logout, 2, "FIX.4.4")));
        CHECK(1 == harness.disconnected);
        CHECK(!harness.session->isLoggedOn());
    }

    SECTION("aStoreThatCannotMoveTheNumberOfAMessageInAnotherBeginString")
    {
        Harness harness;
        harness.logOn();
        harness.failing = "incrNextTargetMsgSeqNum";
        CHECK_NOTHROW(harness.next(Harness::from(MsgType_Heartbeat, 2, "FIX.4.4")));
        CHECK(1 == harness.disconnected);
    }

    SECTION("aStoreThatCannotMoveTheNumberOfAQueuedLogon")
    {
        Harness harness;
        Message order = Harness::from(MsgType_NewOrderSingle, 1);
        order.setField(ClOrdID("ID"));
        order.setField(HandlInst('1'));
        order.setField(Symbol("XYZ"));
        order.setField(Side('1'));
        order.setField(TransactTime(UtcTimeStamp::now()));
        order.setField(OrdType('1'));
        harness.logOn(2); // queued, behind the order missing before it
        harness.event = "Processing QUEUED message";
        harness.atEvent = [&harness]() { harness.failing = "incrNextTargetMsgSeqNum"; };
        CHECK_NOTHROW(harness.next(order));
        CHECK(!harness.atEvent); // the queue was drained
        CHECK(1 == harness.disconnected);
    }

    SECTION("aStoreThatCannotBeResetOnDisconnect")
    {
        Harness harness;
        harness.session->setResetOnDisconnect(true);
        harness.logOn();
        harness.failing = "reset";
        SECTION("next") { CHECK_NOTHROW(harness.next(Harness::from(MsgType_Logout, 2))); }
        SECTION("disconnect") { CHECK_NOTHROW(harness.session->disconnect()); }
        CHECK(1 == harness.disconnected);
        CHECK(!harness.session->isLoggedOn());
    }

    SECTION("aSessionDisconnectedWhileItRejectsASequenceReset")
    {
        // By another thread, once the application has seen the message and before the reject.
        Harness harness;
        harness.logOn();
        harness.onSequenceReset = [&harness]() { std::thread([&harness]() { harness.session->disconnect(); }).join(); };
        Message sequenceReset = Harness::from(MsgType_SequenceReset, 2);
        sequenceReset.setField(NewSeqNo(1));
        CHECK_NOTHROW(harness.next(sequenceReset));
        CHECK(1 == harness.disconnected);
        CHECK(!harness.session->isLoggedOn());
    }
}
