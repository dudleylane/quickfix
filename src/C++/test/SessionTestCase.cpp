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

#include "RecordingLogs.h"
#include "TestHelper.h"
#include <Acceptor.h>
#include <DataDictionary.h>
#include <DataDictionaryProvider.h>
#include <FileLog.h>
#include <Message.h>
#include <Responder.h>
#include <Session.h>
#include <SessionID.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <TimeRange.h>
#include <Values.h>
#include <fix40/ExecutionReport.h>
#include <fix40/Logon.h>
#include <fix40/Logout.h>
#include <fix42/BusinessMessageReject.h>
#include <fix42/ExecutionReport.h>
#include <fix42/Heartbeat.h>
#include <fix42/Logon.h>
#include <fix42/Logout.h>
#include <fix42/NewOrderSingle.h>
#include <fix42/Reject.h>
#include <fix42/ResendRequest.h>
#include <fix42/SequenceReset.h>
#include <fix42/TestRequest.h>
#include <fix50/ExecutionReport.h>
#include <fix50/NewOrderSingle.h>
#include <fixt11/Heartbeat.h>
#include <fixt11/Logon.h>
#include <fixt11/Logout.h>
#include <fixt11/ResendRequest.h>
#include <fixt11/SequenceReset.h>

#include "catch_amalgamated.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace FIX;

namespace
{
void fillHeader(FIX::Header &header, const char *sender, const char *target, int seq)
{
    header.setField(SenderCompID(sender));
    header.setField(TargetCompID(target));
    header.setField(SendingTime(UtcTimeStamp::now()));
    header.setField(MsgSeqNum(seq));
}

FIX42::Logon createLogon(const char *sender, const char *target, int seq)
{
    FIX42::Logon logon;
    logon.set(EncryptMethod(0));
    logon.set(HeartBtInt(30));
    fillHeader(logon.getHeader(), sender, target, seq);
    logon.getHeader().setField(BodyLength(logon.bodyLength()));
    logon.getTrailer().setField(CheckSum(logon.checkSum()));
    return logon;
}

FIX40::Logon createFIX40Logon(const char *sender, const char *target, int seq)
{
    FIX40::Logon logon;
    logon.set(EncryptMethod(0));
    logon.set(HeartBtInt(30));
    fillHeader(logon.getHeader(), sender, target, seq);
    logon.getHeader().setField(BodyLength(logon.bodyLength()));
    logon.getTrailer().setField(CheckSum(logon.checkSum()));
    return logon;
}

FIXT11::Logon createT11Logon(const char *sender, const char *target, int seq)
{
    FIXT11::Logon logon;
    logon.set(EncryptMethod(0));
    logon.set(HeartBtInt(30));
    logon.set(DefaultApplVerID("7"));
    fillHeader(logon.getHeader(), sender, target, seq);
    logon.getHeader().setField(BodyLength(logon.bodyLength()));
    logon.getTrailer().setField(CheckSum(logon.checkSum()));
    return logon;
}

FIX42::Logout createLogout(const char *sender, const char *target, int seq)
{
    FIX42::Logout logout;
    fillHeader(logout.getHeader(), sender, target, seq);
    logout.getHeader().setField(BodyLength(logout.bodyLength()));
    logout.getTrailer().setField(CheckSum(logout.checkSum()));
    return logout;
}

FIX42::Logout createT11Logout(const char *sender, const char *target, int seq)
{
    FIXT11::Logout logout;
    fillHeader(logout.getHeader(), sender, target, seq);
    logout.getHeader().setField(BodyLength(logout.bodyLength()));
    logout.getTrailer().setField(CheckSum(logout.checkSum()));
    return logout;
}

FIX42::Heartbeat createHeartbeat(const char *sender, const char *target, int seq)
{
    FIX42::Heartbeat heartbeat;
    fillHeader(heartbeat.getHeader(), sender, target, seq);
    heartbeat.getHeader().setField(BodyLength(heartbeat.bodyLength()));
    heartbeat.getTrailer().setField(CheckSum(heartbeat.checkSum()));
    return heartbeat;
}

FIXT11::Heartbeat createT11Heartbeat(const char *sender, const char *target, int seq)
{
    FIXT11::Heartbeat heartbeat;
    fillHeader(heartbeat.getHeader(), sender, target, seq);
    heartbeat.getHeader().setField(BodyLength(heartbeat.bodyLength()));
    heartbeat.getTrailer().setField(CheckSum(heartbeat.checkSum()));
    return heartbeat;
}

FIX42::TestRequest createTestRequest(const char *sender, const char *target, int seq, const char *id)
{
    FIX42::TestRequest testRequest;
    testRequest.set(TestReqID(id));
    fillHeader(testRequest.getHeader(), sender, target, seq);
    testRequest.getHeader().setField(BodyLength(testRequest.bodyLength()));
    testRequest.getTrailer().setField(CheckSum(testRequest.checkSum()));
    return testRequest;
}

FIX42::SequenceReset createSequenceReset(const char *sender, const char *target, int seq, int newSeq)
{
    FIX42::SequenceReset sequenceReset;
    sequenceReset.set(NewSeqNo(newSeq));
    fillHeader(sequenceReset.getHeader(), sender, target, seq);
    sequenceReset.getHeader().setField(BodyLength(sequenceReset.bodyLength()));
    sequenceReset.getTrailer().setField(CheckSum(sequenceReset.checkSum()));
    return sequenceReset;
}

FIXT11::SequenceReset createT11SequenceReset(const char *sender, const char *target, int seq, int newSeq)
{
    FIXT11::SequenceReset sequenceReset;
    sequenceReset.set(NewSeqNo(newSeq));
    fillHeader(sequenceReset.getHeader(), sender, target, seq);
    sequenceReset.getHeader().setField(BodyLength(sequenceReset.bodyLength()));
    sequenceReset.getTrailer().setField(CheckSum(sequenceReset.checkSum()));
    return sequenceReset;
}

FIX42::ResendRequest createResendRequest(const char *sender, const char *target, int seq, int begin, int end)
{
    FIX42::ResendRequest resendRequest;
    resendRequest.set(BeginSeqNo(begin));
    resendRequest.set(EndSeqNo(end));
    fillHeader(resendRequest.getHeader(), sender, target, seq);
    resendRequest.getHeader().setField(BodyLength(resendRequest.bodyLength()));
    resendRequest.getTrailer().setField(CheckSum(resendRequest.checkSum()));
    return resendRequest;
}

FIXT11::ResendRequest createT11ResendRequest(const char *sender, const char *target, int seq, int begin, int end)
{
    FIXT11::ResendRequest resendRequest;
    resendRequest.set(BeginSeqNo(begin));
    resendRequest.set(EndSeqNo(end));
    fillHeader(resendRequest.getHeader(), sender, target, seq);
    resendRequest.getHeader().setField(BodyLength(resendRequest.bodyLength()));
    resendRequest.getTrailer().setField(CheckSum(resendRequest.checkSum()));
    return resendRequest;
}

FIX42::Reject createReject(const char *sender, const char *target, int seq, int refSeq)
{
    FIX42::Reject reject;
    reject.set(RefSeqNum(refSeq));
    fillHeader(reject.getHeader(), sender, target, seq);
    reject.getHeader().setField(BodyLength(reject.bodyLength()));
    reject.getTrailer().setField(CheckSum(reject.checkSum()));
    return reject;
}

FIX42::NewOrderSingle createNewOrderSingle(const char *sender, const char *target, int seq)
{
    FIX42::NewOrderSingle newOrderSingle(ClOrdID("ID"), HandlInst('1'), Symbol("SYMBOL"), Side(Side_BUY),
                                         TransactTime::now(), OrdType(OrdType_MARKET));
    fillHeader(newOrderSingle.getHeader(), sender, target, seq);
    newOrderSingle.getHeader().setField(BodyLength(newOrderSingle.bodyLength()));
    newOrderSingle.getTrailer().setField(CheckSum(newOrderSingle.checkSum()));
    return newOrderSingle;
}

FIX50::NewOrderSingle createT1150NewOrderSingle(const char *sender, const char *target, int seq)
{
    FIX50::NewOrderSingle newOrderSingle(ClOrdID("ID"), Side(Side_BUY), TransactTime(), OrdType(OrdType_MARKET));
    fillHeader(newOrderSingle.getHeader(), sender, target, seq);
    newOrderSingle.getHeader().setField(BodyLength(newOrderSingle.bodyLength()));
    newOrderSingle.getTrailer().setField(CheckSum(newOrderSingle.checkSum()));
    return newOrderSingle;
}

FIX42::ExecutionReport createExecutionReport(const char *sender, const char *target, int seq)
{
    FIX42::ExecutionReport executionReport(OrderID("ID"), ExecID("ID"), ExecTransType('0'), ExecType('0'),
                                           OrdStatus('0'), Symbol("SYMBOL"), Side(Side_BUY), LeavesQty(100), CumQty(0),
                                           AvgPx(0));
    fillHeader(executionReport.getHeader(), sender, target, seq);
    FIX42::ExecutionReport::NoContraBrokers noContraBrokers;
    noContraBrokers.set(ContraBroker("BROKER"));
    noContraBrokers.set(ContraTrader("TRADER"));
    noContraBrokers.set(ContraTradeQty(100));
    noContraBrokers.set(ContraTradeTime::now());
    executionReport.addGroup(noContraBrokers);
    noContraBrokers.set(ContraBroker("BROKER2"));
    noContraBrokers.set(ContraTrader("TRADER2"));
    noContraBrokers.set(ContraTradeQty(100));
    noContraBrokers.set(ContraTradeTime::now());
    executionReport.addGroup(noContraBrokers);
    executionReport.getHeader().setField(BodyLength(executionReport.bodyLength()));
    executionReport.getTrailer().setField(CheckSum(executionReport.checkSum()));
    return executionReport;
}

FIX40::ExecutionReport createFIX40ExecutionReport(const char *sender, const char *target, int seq)
{
    FIX40::ExecutionReport executionReport(OrderID("ID"), ExecID("123"), ExecTransType('0'), OrdStatus('0'),
                                           Symbol("SYMBOL"), Side(Side_BUY), OrderQty(100), LastShares(0), LastPx(0),
                                           CumQty(0), AvgPx(0));
    fillHeader(executionReport.getHeader(), sender, target, seq);
    executionReport.getHeader().set(BeginString("FIX.4.0"));
    executionReport.getHeader().setField(BodyLength(executionReport.bodyLength()));
    executionReport.getTrailer().setField(CheckSum(executionReport.checkSum()));
    return executionReport;
}

FIX42::ExecutionReport createT1142ExecutionReport(const char *sender, const char *target, int seq)
{
    FIX42::ExecutionReport executionReport(OrderID("ID"), ExecID("ID"), ExecTransType('0'), ExecType('0'),
                                           OrdStatus('0'), Symbol("SYMBOL"), Side(Side_BUY), LeavesQty(100), CumQty(0),
                                           AvgPx(0));
    fillHeader(executionReport.getHeader(), sender, target, seq);
    executionReport.getHeader().set(BeginString("FIXT.1.1"));
    executionReport.getHeader().setField(ApplVerID(FIX::Message::toApplVerID(BeginString("FIX.4.2"))));
    FIX42::ExecutionReport::NoContraBrokers noContraBrokers;
    noContraBrokers.set(ContraBroker("BROKER"));
    noContraBrokers.set(ContraTrader("TRADER"));
    noContraBrokers.set(ContraTradeQty(100));
    noContraBrokers.set(ContraTradeTime::now());
    executionReport.addGroup(noContraBrokers);
    noContraBrokers.set(ContraBroker("BROKER2"));
    noContraBrokers.set(ContraTrader("TRADER2"));
    noContraBrokers.set(ContraTradeQty(100));
    noContraBrokers.set(ContraTradeTime::now());
    executionReport.addGroup(noContraBrokers);
    executionReport.getHeader().setField(BodyLength(executionReport.bodyLength()));
    executionReport.getTrailer().setField(CheckSum(executionReport.checkSum()));
    return executionReport;
}

FIX42::ExecutionReport createT1150ExecutionReport(const char *sender, const char *target, int seq)
{
    FIX50::ExecutionReport executionReport(OrderID("ID"), ExecID("ID"), ExecType('0'), OrdStatus('0'), Side(Side_BUY),
                                           LeavesQty(100), CumQty(0));
    fillHeader(executionReport.getHeader(), sender, target, seq);
    FIX42::ExecutionReport::NoContraBrokers noContraBrokers;
    noContraBrokers.set(ContraBroker("BROKER"));
    noContraBrokers.set(ContraTrader("TRADER"));
    noContraBrokers.set(ContraTradeQty(100));
    noContraBrokers.set(ContraTradeTime::now());
    executionReport.addGroup(noContraBrokers);
    noContraBrokers.set(ContraBroker("BROKER2"));
    noContraBrokers.set(ContraTrader("TRADER2"));
    noContraBrokers.set(ContraTradeQty(100));
    noContraBrokers.set(ContraTradeTime::now());
    executionReport.addGroup(noContraBrokers);
    executionReport.getHeader().setField(BodyLength(executionReport.bodyLength()));
    executionReport.getTrailer().setField(CheckSum(executionReport.checkSum()));
    return executionReport;
}

struct TestCallback : public Responder, public NullApplication
{
protected:
    UtcTimeStamp now;
    UtcTimeStamp startTimeStamp;
    UtcTimeStamp endTimeStamp;
    UtcTimeOnly startTime;
    UtcTimeOnly endTime;
    FIX::Message lastResent;

public:
    // One moment for all of them: a session from startTime to endTime, which are equal, is at the start of its period,
    // and stays within it when a section moves the clock on (#371).
    TestCallback() : now(UtcTimeStamp::now()), startTimeStamp(now), endTimeStamp(now), startTime(now), endTime(now) {}

    bool send(const std::string &message)
    {
        lastSent = message;
        return true;
    }

    virtual void toAdmin(FIX::Message &message, const SessionID &)
    {
        MsgType msgType;
        message.getHeader().getField(msgType);
        switch (msgType.getValue()[0])
        {
        case 'A':
            toLogon++;
            sentLogon = message;
            break;
        case '2':
            toResendRequest++;
            sentResendRequest = message;
            break;
        case '0':
            toHeartbeat++;
            sentHeartbeat = message;
            break;
        case '5':
            toLogout++;
            break;
        case '3':
            toReject++;
            break;
        case '4':
            toSequenceReset++;
            break;
        }
    }

    void fromAdmin(const FIX::Message &message, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon)
    {
        MsgType msgType;
        message.getHeader().getField(msgType);
        switch (msgType.getValue()[0])
        {
        case 'A':
            if (refuseLogons)
            {
                throw RejectLogon("refused by test");
            }
            if (refuseLogonsByTagValue)
            {
                throw IncorrectTagValue(FIELD::Password);
            }
            break;
        case '0':
            fromHeartbeat++;
            break;
        case '1':
            fromTestRequest++;
            break;
        case '5':
            fromLogout++;
            break;
        case '3':
            fromReject++;
            break;
        case '4':
            fromSequenceReset++;
            break;
        }
    }

    void fromApp(const FIX::Message &message, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType)
    {
        ++fromApplication;
        MsgType msgType;
        message.getHeader().getField(msgType);
        if (msgType == "8")
        {
            throw UnsupportedMessageType();
        }
    }

    void toApp(FIX::Message &message, const SessionID &) EXCEPT(DoNotSend)
    {
        if (checkForDoNotSend)
        {
            FIX::Text text;
            if (message.getFieldIfSet(text) && text == "DoNotSend")
            {
                throw DoNotSend();
            }
        }

        PossDupFlag possDupFlag(false);
        if (message.getHeader().isSetField(possDupFlag))
        {
            message.getHeader().getField(possDupFlag);
        }
        if (possDupFlag)
        {
            resent++;
            lastResent = message;
        }

        MsgType msgType;
        message.getHeader().getField(msgType);
        switch (msgType.getValue()[0])
        {
        case 'j':
            toBusinessMessageReject++;
            break;
        }
    }

    void disconnect() { disconnected++; }

    std::string lastSent; // the last message's bytes, as they went to the responder
    FIX::Message sentLogon;
    FIX::Message sentResendRequest;
    FIX::Message sentHeartbeat;
    int toLogon = 0;
    int toResendRequest = 0;
    int toHeartbeat = 0;
    int toLogout = 0;
    int toReject = 0;
    int toSequenceReset = 0;
    int toBusinessMessageReject = 0;
    int fromHeartbeat = 0;
    int fromTestRequest = 0;
    int fromLogout = 0;
    int fromReject = 0;
    int fromSequenceReset = 0;
    int fromApplication = 0;
    int resent = 0;
    int disconnected = 0;

    int checkForDoNotSend = false;
    bool refuseLogons = false;
    bool refuseLogonsByTagValue = false;

    MemoryStoreFactory factory;
};

struct ExceptionDataDictionary : public DataDictionary
{
    enum ExceptionType
    {
        MESSAGE_PARSE_ERROR,
        REQUIRED_TAG_MISSING,
        INCORRECT_TAG_VALUE,
        REJECT_LOGON,
        IO_EXCEPTION
    };

    ExceptionDataDictionary(DataDictionary &dictionary, ExceptionType type)
        : DataDictionary(dictionary), exceptionType(type) {};
    ~ExceptionDataDictionary() {};

    virtual void validate(const FIX::Message &) const EXCEPT(FIX::Exception) { throwException(); }
    virtual void validate(const FIX::Message &, bool) const EXCEPT(FIX::Exception) { throwException(); }

    ExceptionType exceptionType;
    bool shouldThrowException = false;

private:
    void throwException() const
    {
        if (shouldThrowException)
        {
            switch (exceptionType)
            {
            case MESSAGE_PARSE_ERROR:
                throw MessageParseError();
            case REQUIRED_TAG_MISSING:
                throw RequiredTagMissing();
            case INCORRECT_TAG_VALUE:
                throw IncorrectTagValue();
            case REJECT_LOGON:
                throw RejectLogon();
            case IO_EXCEPTION:
                throw IOException();
            }
        }
    }
};

struct sessionFixture : public TestCallback
{
    sessionFixture() { object = 0; }

    sessionFixture(int heartBtInt)
    {
        object = 0;
        createSession(heartBtInt);
    }

    ~sessionFixture()
    {
        if (object)
        {
            delete object;
        }
    }

    virtual void createSession(int heartBtInt, int startDay = -1, int endDay = -1)
    {
        if (object)
        {
            delete object;
        }

        SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
        TimeRange sessionTime(startTime, endTime, startDay, endDay);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX42"));
        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, heartBtInt, 0);
        object->setResponder(this);
    }

    Session *object;
    MemoryStoreFactory factory;
};

struct sessionT11Fixture : public TestCallback
{
    sessionT11Fixture() { object = 0; }

    sessionT11Fixture(int heartBtInt)
    {
        object = 0;
        createSession(heartBtInt);
    }

    ~sessionT11Fixture()
    {
        if (object)
        {
            delete object;
        }
    }

    virtual void createSession(int heartBtInt, int startDay = -1, int endDay = -1)
    {
        if (object)
        {
            delete object;
        }

        SessionID sessionID(BeginString("FIXT.1.1"), SenderCompID("TW"), TargetCompID("ISLD"));
        TimeRange sessionTime(startTime, endTime, startDay, endDay);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIXT11"));
        provider.addApplicationDataDictionary(ApplVerID(ApplVerID_FIX50), FIX::TestSettings::pathForSpec("FIX50"));
        provider.addApplicationDataDictionary(ApplVerID(ApplVerID_FIX42), FIX::TestSettings::pathForSpec("FIX42"));
        provider.addApplicationDataDictionary(ApplVerID(ApplVerID_FIX40), FIX::TestSettings::pathForSpec("FIX40"));

        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, heartBtInt, 0);
        object->setSenderDefaultApplVerID(FIX::Message::toApplVerID(BeginString("FIX.5.0")));
        object->setResponder(this);
    }

    Session *object;
    MemoryStoreFactory factory;
};

struct sessionFIX40Fixture : public TestCallback
{
    sessionFIX40Fixture() { object = 0; }

    sessionFIX40Fixture(int heartBtInt)
    {
        object = 0;
        createSession(heartBtInt);
    }

    ~sessionFIX40Fixture()
    {
        if (object)
        {
            delete object;
        }
    }

    virtual void createSession(int heartBtInt, int startDay = -1, int endDay = -1)
    {
        if (object)
        {
            delete object;
        }

        SessionID sessionID(BeginString("FIX.4.0"), SenderCompID("TW"), TargetCompID("ISLD"));
        TimeRange sessionTime(startTime, endTime, startDay, endDay);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX40"));

        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, heartBtInt, 0);
        object->setResponder(this);
    }

    Session *object;
    MemoryStoreFactory factory;
};

struct initiatorFIX40Fixture : public sessionFIX40Fixture
{
    initiatorFIX40Fixture() : sessionFIX40Fixture(1) {}

    void startLoggedOn()
    {
        now = UtcTimeStamp(8, 8, 8, 13, 5, 2015);
        startTimeStamp = now;
        endTimeStamp = UtcTimeStamp(16, 16, 16, 13, 5, 2200);
        startTime = UtcTimeOnly(startTimeStamp);
        endTime = UtcTimeOnly(endTimeStamp);

        createSession(1, 0, 31);

        FIX::Message sentLogon = createFIX40Logon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createFIX40Logon("ISLD", "TW", 1);
        object->next(receivedLogon, now);
    }
};

struct initiatorFixture : public sessionFixture
{
    initiatorFixture() : sessionFixture(1) {}

    void startLoggedOn()
    {
        now = UtcTimeStamp::now();
        startTimeStamp = now;
        endTimeStamp = UtcTimeStamp(16, 16, 16, 13, 5, 2200);
        startTime = UtcTimeOnly(startTimeStamp);
        endTime = UtcTimeOnly(endTimeStamp);

        createSession(1, 0, 31);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);
    }
};

struct acceptorFixture : public sessionFixture
{
    acceptorFixture() : sessionFixture(0) {}
};

struct initiatorT11Fixture : public sessionT11Fixture
{
    initiatorT11Fixture() : sessionT11Fixture(1) {}

    void startLoggedOn()
    {
        now = UtcTimeStamp(8, 8, 8, 13, 5, 2015);
        endTimeStamp = now;
        startTime = UtcTimeOnly(startTimeStamp);
        endTime = UtcTimeOnly(endTimeStamp);
        createSession(1, 0, 31);

        FIX::Message sentLogon = createT11Logon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createT11Logon("ISLD", "TW", 1);
        object->next(receivedLogon, now);
    }
};

struct acceptorT11Fixture : public sessionT11Fixture
{
    acceptorT11Fixture() : sessionT11Fixture(0) {}
};
} // namespace

TEST_CASE_METHOD(sessionFixture, "SessionTestCase")
{
    SECTION("supportsSubMillisecondTimestamps")
    {
        CHECK(!Session::supportsSubSecondTimestamps(FIX::BeginString_FIX40));
        CHECK(!Session::supportsSubSecondTimestamps(FIX::BeginString_FIX41));
        CHECK(Session::supportsSubSecondTimestamps(FIX::BeginString_FIX42));
        CHECK(Session::supportsSubSecondTimestamps(FIX::BeginString_FIX43));
        CHECK(Session::supportsSubSecondTimestamps(FIX::BeginString_FIX44));
        CHECK(Session::supportsSubSecondTimestamps(FIX::BeginString_FIXT11));
    }

    SECTION("doesSessionExist")
    {
        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(BeginString("FIX.4.2"),
                                            std::shared_ptr<DataDictionary>(new DataDictionary()));
        auto const timestamper = [this]() { return now; };

        auto createSession = [&](SenderCompID senderCompID, TargetCompID targetCompID)
        {
            return new Session(timestamper, *this, factory,
                               SessionID(BeginString("FIX.4.2"), senderCompID, targetCompID), provider,
                               TimeRange(UtcTimeOnly(), UtcTimeOnly()), 0, 0);
        };

        Session *pSession1 = createSession(SenderCompID("TW"), TargetCompID("ISLD"));
        Session *pSession2 = createSession(SenderCompID("WT"), TargetCompID("ISLD"));
        Session *pSession3 = createSession(SenderCompID("TW"), TargetCompID("DLSI"));
        Session *pSession4 = createSession(SenderCompID("OREN"), TargetCompID("NERO"));
        // A second session with an ID already in use is refused: left unregistered, as it used to
        // be, it would never be looked up and would go dead when the first was destroyed (#46).
        CHECK_THROWS_AS(createSession(SenderCompID("OREN"), TargetCompID("NERO")), ConfigError);
        CHECK(Session::lookupSession(SessionID(BeginString("FIX.4.2"), SenderCompID("OREN"), TargetCompID("NERO"))) ==
              pSession4);

        pSession1->setResponder(this);
        pSession2->setResponder(this);
        pSession3->setResponder(this);
        pSession4->setResponder(this);

        CHECK(Session::doesSessionExist(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));
        CHECK(Session::doesSessionExist(SessionID(BeginString("FIX.4.2"), SenderCompID("WT"), TargetCompID("ISLD"))));
        CHECK(Session::doesSessionExist(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("DLSI"))));
        CHECK(Session::doesSessionExist(SessionID(BeginString("FIX.4.2"), SenderCompID("OREN"), TargetCompID("NERO"))));

        CHECK(4lu == Session::numSessions());

        delete pSession1;

        CHECK(!Session::doesSessionExist(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));
        CHECK(3lu == Session::numSessions());

        delete pSession2;
        delete pSession3;

        CHECK(1lu == Session::numSessions());
        CHECK(Session::doesSessionExist(SessionID(BeginString("FIX.4.2"), SenderCompID("OREN"), TargetCompID("NERO"))));

        delete pSession4;
        CHECK(0lu == Session::numSessions());
        CHECK(
            !Session::doesSessionExist(SessionID(BeginString("FIX.4.2"), SenderCompID("OREN"), TargetCompID("NERO"))));
    }

    SECTION("lookupSession")
    {
        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(BeginString("FIX.4.2"),
                                            std::shared_ptr<DataDictionary>(new DataDictionary()));
        auto const timestamper = [this]() { return now; };

        auto createSession = [&](SenderCompID senderCompID, TargetCompID targetCompID)
        {
            return Session(timestamper, *this, factory, SessionID(BeginString("FIX.4.2"), senderCompID, targetCompID),
                           provider, TimeRange(UtcTimeOnly(), UtcTimeOnly()), 0, 0);
        };

        Session session1 = createSession(SenderCompID("TW"), TargetCompID("ISLD"));
        Session session2 = createSession(SenderCompID("WT"), TargetCompID("ISLD"));
        Session session3 = createSession(SenderCompID("TW"), TargetCompID("DLSI"));
        Session session4 = createSession(SenderCompID("OREN"), TargetCompID("NERO"));
        CHECK_THROWS_AS(createSession(SenderCompID("OREN"), TargetCompID("NERO")), ConfigError); // #46

        session1.setResponder(this);
        session2.setResponder(this);
        session3.setResponder(this);
        session4.setResponder(this);

        CHECK(&session1 ==
              Session::lookupSession(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));

        CHECK(&session2 ==
              Session::lookupSession(SessionID(BeginString("FIX.4.2"), SenderCompID("WT"), TargetCompID("ISLD"))));

        CHECK(&session3 ==
              Session::lookupSession(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("DLSI"))));

        CHECK(&session4 ==
              Session::lookupSession(SessionID(BeginString("FIX.4.2"), SenderCompID("OREN"), TargetCompID("NERO"))));
    }

    SECTION("registerSession")
    {
        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(BeginString("FIX.4.2"),
                                            std::shared_ptr<DataDictionary>(new DataDictionary()));

        Session *pSession = new Session([this]() { return now; }, *this, factory,
                                        SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD")),
                                        provider, TimeRange(UtcTimeOnly(), UtcTimeOnly()), 0, 0);

        CHECK(nullptr ==
              Session::registerSession(SessionID(BeginString("FIX.4.1"), SenderCompID("TW"), TargetCompID("ISLD"))));
        CHECK(pSession ==
              Session::registerSession(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));
        CHECK(
            Session::isSessionRegistered(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));
        CHECK(nullptr ==
              Session::registerSession(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));
        Session::unregisterSession(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD")));
        CHECK(
            !Session::isSessionRegistered(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));
        CHECK(pSession ==
              Session::registerSession(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));

        delete pSession;
        CHECK(
            !Session::isSessionRegistered(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));
        CHECK(nullptr ==
              Session::registerSession(SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"))));
    }

    SECTION("sessionRefreshKeepsCurrentMessageState")
    {
        createSession(1);
        SEQNUM expectedMessageSeq = object->getStore()->getNextSenderMsgSeqNum();
        object->refresh();
        CHECK(expectedMessageSeq == object->getStore()->getNextSenderMsgSeqNum());
    }

    SECTION("setSenderMsgSeqNum")
    {
        createSession(1);
        SEQNUM expectedMessageSeq = 25;
        object->setNextSenderMsgSeqNum(expectedMessageSeq);
        CHECK(expectedMessageSeq == object->getStore()->getNextSenderMsgSeqNum());
    }

    SECTION("setTargetMsgSeqNum")
    {
        createSession(1);
        SEQNUM expectedMessageSeq = 25;
        object->setNextTargetMsgSeqNum(expectedMessageSeq);
        CHECK(expectedMessageSeq == object->getStore()->getNextTargetMsgSeqNum());
    }

    SECTION("timeIsWithinSessionTime")
    {
        UtcTimeStamp fixedStartTime = UtcTimeStamp(8, 8, 8, 5, 13, 2019);
        UtcTimeStamp fixedEndTime = UtcTimeStamp(16, 16, 16, 5, 13, 2019);

        startTime = UtcTimeOnly(fixedStartTime);
        endTime = UtcTimeOnly(fixedEndTime);
        createSession(1);

        UtcTimeStamp withinSessionTime = UtcTimeStamp(10, 10, 10, 5, 13, 2019);

        CHECK(object->isSessionTime(withinSessionTime));
    }

    SECTION("timeIsOutsideSessionTime")
    {
        UtcTimeStamp fixedStartTime = UtcTimeStamp(8, 8, 8, 5, 13, 2019);
        UtcTimeStamp fixedEndTime = UtcTimeStamp(16, 16, 16, 5, 13, 2019);

        startTime = UtcTimeOnly(fixedStartTime);
        endTime = UtcTimeOnly(fixedEndTime);
        createSession(1);

        UtcTimeStamp outsideSessionTime = UtcTimeStamp(20, 20, 20, 5, 13, 2019);

        CHECK(!object->isSessionTime(outsideSessionTime));
    }

    SECTION("sessionIsAnInitiator")
    {
        createSession(1);
        CHECK(object->isInitiator());
    }

    SECTION("sessionIsAnAcceptor")
    {
        createSession(0);
        CHECK(object->isAcceptor());
    }

    SECTION("sendsRedundantResendRequests")
    {
        createSession(1);
        object->setSendRedundantResendRequests(true);
        CHECK(object->getSendRedundantResendRequests());
    }

    SECTION("doesNotSendRedundantResendRequests")
    {
        createSession(1);
        object->setSendRedundantResendRequests(false);
        CHECK(!object->getSendRedundantResendRequests());
    }

    SECTION("sessionChecksCompId")
    {
        createSession(1);
        object->setCheckCompId(true);
        CHECK(object->getCheckCompId());
    }

    SECTION("sessionDoesNotCheckCompId")
    {
        createSession(1);
        object->setCheckCompId(false);
        CHECK(!object->getCheckCompId());
    }

    SECTION("sessionChecksLatency")
    {
        createSession(1);
        object->setCheckLatency(true);
        CHECK(object->getCheckLatency());
    }

    SECTION("sessionDoesNotCheckLatency")
    {
        createSession(1);
        object->setCheckLatency(false);
        CHECK(!object->getCheckLatency());
    }

    SECTION("sessionHasMaxLatency")
    {
        createSession(1);
        object->setMaxLatency(5);
        CHECK(5 == object->getMaxLatency());
    }

    SECTION("sessionHasLogonTimeout")
    {
        createSession(1);
        object->setLogonTimeout(5);
        CHECK(5 == object->getLogonTimeout());
    }

    SECTION("sessionHasLogoutTimeout")
    {
        createSession(1);
        object->setLogoutTimeout(5);
        CHECK(5 == object->getLogoutTimeout());
    }

    SECTION("sessionResetsOnLogon")
    {
        createSession(1);
        object->setResetOnLogon(true);
        CHECK(object->getResetOnLogon());
    }

    SECTION("sessionDoesNotResetOnLogon")
    {
        createSession(1);
        object->setResetOnLogon(false);
        CHECK(!object->getResetOnLogon());
    }

    SECTION("sessionResetsOnLogout")
    {
        createSession(1);
        object->setResetOnLogout(true);
        CHECK(object->getResetOnLogout());
    }

    SECTION("sessionDoesNotResetOnLogout")
    {
        createSession(1);
        object->setResetOnLogout(false);
        CHECK(!object->getResetOnLogout());
    }

    SECTION("sessionResetsOnDisconnect")
    {
        createSession(1);
        object->setResetOnDisconnect(true);
        CHECK(object->getResetOnDisconnect());
    }

    SECTION("sessionDoesNotResetOnDisconnect")
    {
        createSession(1);
        object->setResetOnDisconnect(false);
        CHECK(!object->getResetOnDisconnect());
    }

    SECTION("sessionRefreshesOnLogon")
    {
        createSession(1);
        object->setRefreshOnLogon(true);
        CHECK(object->getRefreshOnLogon());
    }

    SECTION("sessionDoesNotRefreshOnLogon")
    {
        createSession(1);
        object->setRefreshOnLogon(false);
        CHECK(!object->getRefreshOnLogon());
    }

    SECTION("sessionHasMillisecondsInTimeStamp")
    {
        createSession(1);
        object->setMillisecondsInTimeStamp(true);
        CHECK(object->getMillisecondsInTimeStamp());
    }

    SECTION("sessionDoesNotHaveMillisecondsInTimeStamp")
    {
        createSession(1);
        object->setMillisecondsInTimeStamp(false);
        CHECK(!object->getMillisecondsInTimeStamp());
    }

    SECTION("sessionTimeStampPrecision_GreaterThanTen_InvalidEntrySetAsPreviousValue")
    {
        createSession(1);
        int previousVal = object->getTimestampPrecision();
        object->setTimestampPrecision(20);
        CHECK(previousVal == object->getTimestampPrecision());
    }

    SECTION("sessionTimeStampPrecision_LessThanZero_InvalidEntrySetAsPreviousValue")
    {
        createSession(1);
        int previousVal = object->getTimestampPrecision();
        object->setTimestampPrecision(-5);
        CHECK(previousVal == object->getTimestampPrecision());
    }

    SECTION("sessionTimeStampPrecision_ValidEntry")
    {
        createSession(1);
        object->setTimestampPrecision(5);
        CHECK(5 == object->getTimestampPrecision());
    }

    SECTION("sessionPersistsMessages")
    {
        createSession(1);
        object->setPersistMessages(true);
        CHECK(object->getPersistMessages());
    }

    SECTION("sessionDoesNotPersistMessages")
    {
        createSession(1);
        object->setPersistMessages(false);
        CHECK(!object->getPersistMessages());
    }

    SECTION("sessionValidatesLengthAndChecksum")
    {
        createSession(1);
        object->setValidateLengthAndChecksum(true);
        CHECK(object->getValidateLengthAndChecksum());
    }

    SECTION("sessionDoesNotValidateLengthAndChecksum")
    {
        createSession(1);
        object->setValidateLengthAndChecksum(false);
        CHECK(!object->getValidateLengthAndChecksum());
    }

    SECTION("sessionCapableOfLogging")
    {
        SessionID sessionIDCustom(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
        TimeRange sessionTimeCustom(startTime, endTime);

        DataDictionaryProvider providerCustom;
        providerCustom.addTransportDataDictionary(sessionIDCustom.getBeginString(),
                                                  FIX::TestSettings::pathForSpec("FIX42"));
        Dictionary dict;
        dict.setString("ConnectionType", "initiator");
        dict.setString("FileLogPath", "log");

        SessionSettings settings;
        settings.set(sessionIDCustom, dict);
        FileLogFactory fileLogFactory(settings);

        Session sessionObject = Session([this]() { return now; }, *this, factory, sessionIDCustom, providerCustom,
                                        sessionTimeCustom, 1, &fileLogFactory);

        Log *log = sessionObject.getLog();
        CHECK(log != nullptr);
    }

    SECTION("logOut_NotLoggedOn_LogoutNotSent")
    {
        createSession(0, 0, 31);

        object->setResponder(this);

        object->logout("test_logout");
        object->next(now);
        CHECK(!object->sentLogout());
    }

    SECTION("logOn_TimeoutWaitingForLogOnResponse")
    {
        createSession(1, 0, 31);
        object->setLogonTimeout(0);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->next(now);

        CHECK(!object->sentLogon());
    }

    SECTION("next_IOExceptionHandledAndNotLoggedOn")
    {
        SessionID sessionIDCustom(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
        TimeRange sessionTimeCustom(startTime, endTime, 0, 31);

        DataDictionaryProvider providerCustom;
        providerCustom.addTransportDataDictionary(sessionIDCustom.getBeginString(),
                                                  FIX::TestSettings::pathForSpec("FIX42"));
        Dictionary dict;
        dict.setString("ConnectionType", "initiator");

        SessionSettings settings;
        settings.set(sessionIDCustom, dict);

        ExceptionMessageStoreFactory exceptionFactory(settings);
        Session sessionObject = Session([this]() { return now; }, *this, exceptionFactory, sessionIDCustom,
                                        providerCustom, sessionTimeCustom, 1, 0);

        UtcTimeStamp oldTime(8, 8, 8, 13, 5, 2010);
        sessionObject.next(oldTime);

        CHECK(!sessionObject.isLoggedOn());
    }
}

TEST_CASE_METHOD(initiatorFixture, "InitiatorSessionTestCase")
{
    SECTION("initiatorResetLogonWithResetSeqNumInResponse")
    {
        object->setResponder(this);
        object->next(now);
        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(2 == object->getExpectedSenderNum());
        CHECK(2 == object->getExpectedTargetNum());

        object->next(createLogout("ISLD", "TW", 2), now);
        CHECK(3 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());

        object->setResetOnLogon(true);
        object->setResponder(this); // the re-logon's connection; the Logout's disconnect dropped the last (#290)
        object->next(now);
        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        logon.set(FIX::ResetSeqNumFlag(true));
        object->next(logon, now);
        CHECK(object->isLoggedOn());
    }

    SECTION("initiatorResetLogonWithoutResetSeqNumInResponse")
    {
        object->setResponder(this);
        object->next(now);
        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(2 == object->getExpectedSenderNum());
        CHECK(2 == object->getExpectedTargetNum());

        object->next(createLogout("ISLD", "TW", 2), now);
        CHECK(3 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());

        object->setResetOnLogon(true);
        object->setResponder(this); // the re-logon's connection; the Logout's disconnect dropped the last (#290)
        object->next(now);
        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        object->next(logon, now);
        CHECK(object->isLoggedOn());
    }

    SECTION("logoutInitiator")
    {
        object->setResponder(this);
        object->next(now);
        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(2 == object->getExpectedSenderNum());
        CHECK(2 == object->getExpectedTargetNum());

        object->next(createLogout("ISLD", "TW", 2), now);
        CHECK(3 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());
    }

    SECTION("logOut_TimeoutWaitingForLogOutResponse")
    {
        createSession(1, 0, 31);
        object->setLogoutTimeout(-1);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        object->logout("");
        FIX::Message sendLogout = createLogout("TW", "ISLD", 2);
        object->send(sendLogout);
        object->next(now);

        CHECK(!object->sentLogout());
    }

    SECTION("heartBeatInterval_TimeOutWaitingForHeartBeat")
    {
        createSession(1, 0, 31);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        // Force Heartbeat Timeout
        now += 3;
        object->next(now);
        CHECK(!object->isLoggedOn());
    }

    SECTION("heartBeatInterval_TestRequestNeeded")
    {
        createSession(1, 0, 31);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        // Force Heartbeat Interval Flow
        now += 2;
        object->next(now);
        CHECK(4 == object->getExpectedSenderNum());
        CHECK(object->isLoggedOn());
    }

    SECTION("heartBeatInterval_TestRequestNotNeeded_HeartbeatGenerated")
    {
        createSession(2, 0, 31);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        // Force Heartbeat Interval Flow
        now += 2;
        object->next(now);
        CHECK(4 == object->getExpectedSenderNum());
        CHECK(object->isLoggedOn());
    }

    SECTION("logOnResponse_ReceivedResponseBeforeSendingLogOnRequest")
    {
        createSession(1, 0, 31);

        object->logon();
        object->next(createLogon("ISLD", "TW", 1), now);

        CHECK(!object->sentLogout());
    }

    SECTION("logOn_RefreshOnLogon")
    {
        createSession(1, 0, 31);

        object->setRefreshOnLogon(true);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        CHECK(object->isLoggedOn());
    }

    SECTION("resendRequest_MessagesNotPersistedAndResendEndGreaterThenSeqNums")
    {
        createSession(1, 0, 31);

        object->setPersistMessages(false);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        object->setNextSenderMsgSeqNum(5);

        FIX::Message resendReq = createResendRequest("ISLD", "TW", 2, 1, 10);
        object->next(resendReq, now);

        CHECK(5 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());
    }

    SECTION("disconnect_ResetOnDisconnect")
    {
        startLoggedOn();

        object->setResetOnDisconnect(true);

        object->setNextSenderMsgSeqNum(20);
        object->setNextTargetMsgSeqNum(20);

        object->disconnect();

        CHECK(1 == object->getExpectedSenderNum());
        CHECK(1 == object->getExpectedTargetNum());
    }

    SECTION("resendRequest_SessionTypeFIX_DictionaryPreservesFieldOrder")
    {
        SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));

        TimeRange sessionTime(startTime, endTime, 0, 31);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX42"));
        DataDictionary dictionary = provider.getSessionDataDictionary(sessionID.getBeginString());
        dictionary.preserveMessageFieldsOrder(true);

        std::shared_ptr<DataDictionary> pDataDictionary = std::make_shared<DataDictionary>(dictionary);
        pDataDictionary->addHeaderField(115, false);
        pDataDictionary->addTrailerField(115, false);
        pDataDictionary->addMsgField(FIX::MsgType_Logon, 115);
        pDataDictionary->addMsgField(FIX::MsgType_ResendRequest, 115);

        provider.addTransportDataDictionary(sessionID.getBeginString(), pDataDictionary);

        delete object; // the fixture already created one; replacing it would leak
        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, 1, 0);
        object->setResponder(this);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        FIX::Message resendReq = createResendRequest("ISLD", "TW", 2, 1, 2);
        object->next(resendReq, now);

        CHECK(3 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum()); // answered, though the stored texts cannot be read (#317)
    }

    SECTION("resendRequest_SessionTypeFIXT_DictionaryPreservesFieldOrder")
    {
        SessionID sessionID(BeginString("FIXT.1.1"), SenderCompID("TW"), TargetCompID("ISLD"));

        TimeRange sessionTime(startTime, endTime, 0, 31);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIXT11"));
        DataDictionary dictionary = provider.getSessionDataDictionary(sessionID.getBeginString());
        dictionary.preserveMessageFieldsOrder(true);

        std::shared_ptr<DataDictionary> pDataDictionary = std::make_shared<DataDictionary>(dictionary);
        pDataDictionary->addHeaderField(98, false);
        pDataDictionary->addTrailerField(98, false);
        pDataDictionary->addMsgField(FIX::MsgType_Logon, 98);
        pDataDictionary->addMsgField(FIX::MsgType_ResendRequest, 98);

        provider.addTransportDataDictionary(sessionID.getBeginString(), pDataDictionary);
        provider.addApplicationDataDictionary(ApplVerID("20"), pDataDictionary);

        delete object; // the fixture already created one; replacing it would leak
        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, 1, 0);
        object->setResponder(this);
        object->setSenderDefaultApplVerID(ApplVerID("20"));
        object->setTargetDefaultApplVerID(ApplVerID("20"));

        FIX::Message sentLogon = createT11Logon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createT11Logon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        FIX::Message resendReq = createT11ResendRequest("ISLD", "TW", 2, 1, 2);
        object->next(resendReq, now);

        CHECK(3 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum()); // answered, though the stored texts cannot be read (#317)
    }

    SECTION("resendRequest_AResentMessageReceivesADoNotSendException")
    {
        startLoggedOn();

        FIX::Message neworder1 = createNewOrderSingle("ISLD", "TW", 2);
        object->send(neworder1);

        FIX::Message neworder2 = createNewOrderSingle("ISLD", "TW", 3);
        neworder2.setField(FIX::Text("DoNotSend"));
        object->send(neworder2);

        this->checkForDoNotSend = true;

        FIX::Message resendReq = createResendRequest("ISLD", "TW", 2, 1, 8);
        object->next(resendReq, now);

        CHECK(5 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());
    }

    SECTION("resendRequest_EndSeqNumberLargerThanMessages")
    {
        startLoggedOn();

        object->setNextSenderMsgSeqNum(15);

        FIX::Message resendReq = createResendRequest("ISLD", "TW", 2, 1, 20);
        object->next(resendReq, now);

        CHECK(15 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());
    }

    SECTION("resendRequest_FIXTPreservedFieldOrder_UnsupportedMessageType")
    {
        SessionID sessionID(BeginString("FIXT.1.1"), SenderCompID("TW"), TargetCompID("ISLD"));

        TimeRange sessionTime(startTime, endTime, 0, 31);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIXT11"));
        DataDictionary dictionary = provider.getSessionDataDictionary(sessionID.getBeginString());
        dictionary.preserveMessageFieldsOrder(true);

        std::shared_ptr<DataDictionary> pDataDictionary = std::make_shared<DataDictionary>(dictionary);
        pDataDictionary->addHeaderField(98, false);
        pDataDictionary->addTrailerField(98, false);
        pDataDictionary->addMsgField(FIX::MsgType_Logon, 98);
        pDataDictionary->addMsgField(FIX::MsgType_ResendRequest, 98);
        pDataDictionary->addMsgField(FIX::MsgType_BusinessMessageReject, 98);

        provider.addTransportDataDictionary(sessionID.getBeginString(), pDataDictionary);
        provider.addApplicationDataDictionary(ApplVerID("20"), pDataDictionary);

        delete object; // the fixture already created one; replacing it would leak
        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, 1, 0);
        object->setResponder(this);
        object->setSenderDefaultApplVerID(ApplVerID("20"));
        object->setTargetDefaultApplVerID(ApplVerID("20"));

        FIX::Message sentLogon = createT11Logon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createT11Logon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        FIX::Message executionReport = createT1142ExecutionReport("ISLD", "TW", 2);
        object->next(executionReport, now);

        CHECK(4 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());
    }

    SECTION("sendMessage_NotLoggedInAndResetOnLogonTrue_MessageNotSent")
    {
        createSession(1, 0, 31);

        object->setResetOnLogon(true);

        FIX::Message neworder1 = createNewOrderSingle("ISLD", "TW", 1);
        CHECK(!object->send(neworder1));
    }

    SECTION("sendMessage_DoNotSendNewOrder_MessageNotSent")
    {
        startLoggedOn();

        this->checkForDoNotSend = true;

        FIX::Message neworder1 = createNewOrderSingle("ISLD", "TW", 1);
        neworder1.setField(Text("DoNotSend"));
        CHECK(!object->send(neworder1));
    }

    SECTION("logonSequenceNumberTooHigh_FIX40_ResendSent")
    {
        SessionID sessionID(BeginString("FIX.4.0"), SenderCompID("TW"), TargetCompID("ISLD"));

        TimeRange sessionTime(startTime, endTime, 0, 31);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX40"));
        DataDictionary dictionary = provider.getSessionDataDictionary(sessionID.getBeginString());

        std::shared_ptr<DataDictionary> pDataDictionary = std::make_shared<DataDictionary>(dictionary);

        provider.addTransportDataDictionary(sessionID.getBeginString(), pDataDictionary);
        provider.addApplicationDataDictionary(ApplVerID("20"), pDataDictionary);

        delete object; // the fixture already created one; replacing it would leak
        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, 1, 0);
        object->setResponder(this);
        object->setSenderDefaultApplVerID(ApplVerID("20"));
        object->setTargetDefaultApplVerID(ApplVerID("20"));

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        sentLogon.getHeader().setField(BeginString("FIX.4.0"));
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        receivedLogon.getHeader().setField(BeginString("FIX.4.0"));
        receivedLogon.getHeader().setField(MsgSeqNum(50));
        object->next(receivedLogon, now);

        CHECK(4 == object->getExpectedSenderNum());
        CHECK(1 == object->getExpectedTargetNum());
    }

    SECTION("invalidTagNumber_Rejected")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.setField(100000, "invalidTagNumber");

        object->next(newOrderSingle, now);
        CHECK(1 == toReject);
    }

    SECTION("tagNotDefinedForMessageType_Rejected")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.setField(391, "ClientBidID");

        object->next(newOrderSingle, now);
        CHECK(1 == toReject);
    }

    SECTION("tagSpecifiedWithoutAValue_Rejected")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.setField(FIELD::ClOrdID, "");

        object->next(newOrderSingle, now);
        CHECK(1 == toReject);
    }

    SECTION("incorrectDataFormatForValue_Rejected")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.setField(FIELD::MinQty, "incorrectFormat");

        object->next(newOrderSingle, now);
        CHECK(1 == toReject);
    }

    SECTION("tagAppearsMoreThanOnce_Rejected")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.setField(Symbol("1stAppearance"));
        newOrderSingle.setField(Symbol("2ndAppearance"), false);

        object->next(newOrderSingle, now);
        CHECK(1 == toReject);
    }

    SECTION("messageTagsOutOfOrder_Reject")
    {
        SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));

        TimeRange sessionTime(startTime, endTime, 0, 31);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX42"));
        DataDictionary dictionary = provider.getSessionDataDictionary(sessionID.getBeginString());
        dictionary.preserveMessageFieldsOrder(true);
        dictionary.checkFieldsOutOfOrder(true);

        std::shared_ptr<DataDictionary> pDataDictionary = std::make_shared<DataDictionary>(dictionary);
        pDataDictionary->addHeaderField(115, false);
        pDataDictionary->addTrailerField(115, false);
        pDataDictionary->addMsgField(FIX::MsgType_Logon, 115);
        pDataDictionary->addMsgField(FIX::MsgType_NewOrderSingle, 115);
        pDataDictionary->addMsgField(FIX::MsgType_Reject, 115);
        provider.addTransportDataDictionary(sessionID.getBeginString(), pDataDictionary);

        delete object; // the fixture already created one; replacing it would leak
        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, 1, 0);
        object->setResponder(this);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        FIX42::NewOrderSingle newOrderSingle;
        newOrderSingle.clear();
        std::string newOrderSingleRawFIX;
        std::string delimSOH = "\x01";
        newOrderSingleRawFIX =
            "8=FIX.4.2" + delimSOH + "9=114" + delimSOH + "35=D" + delimSOH + "34=2" + delimSOH + "49=ISLD" + delimSOH +
            "56=TW" + delimSOH + "52=20190517-16:08:43" + delimSOH + "11=ID" + delimSOH + "21=1" + delimSOH + "40=1" +
            delimSOH + "35=D" + delimSOH // header field out of order and included in body as well
            + "54=1" + delimSOH + "55=SYMBOL" + delimSOH + "60=20190517-16:08:43" + delimSOH + "10=166" + delimSOH;
        newOrderSingle.setString(newOrderSingleRawFIX, false, pDataDictionary.get(), pDataDictionary.get());
        object->next(newOrderSingle, now);

        CHECK(1 == toReject);
    }

    SECTION("incorrectNumInGroupCount_Rejected")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        FIX::Group group1(FIELD::NoAllocs, FIELD::AllocAccount);
        group1.setField(AllocAccount("account"));
        newOrderSingle.addGroup(group1);
        newOrderSingle.setField(NoAllocs(2));

        object->next(newOrderSingle, now);
        CHECK(1 == toReject);
    }

    SECTION("conditionallyRequiredFieldMissing_Rejected")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.getHeader().removeField(FIELD::TargetCompID);

        object->next(newOrderSingle, now);
        CHECK(1 == toBusinessMessageReject);
    }

    SECTION("loginTargetCompID_RequiredFieldMissing_NoLogon")
    {
        createSession(1, 0, 31);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        receivedLogon.getHeader().removeField(FIELD::TargetCompID);
        object->next(receivedLogon, now);

        CHECK(!object->isLoggedOn());
    }

    SECTION("sendingTimeOutsideOfMaxLatency_Rejected")
    {
        startLoggedOn();

        object->setMaxLatency(1);
        object->setCheckLatency(true);

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        UtcTimeStamp highLatency(16, 16, 16, 13, 5, 2150);
        newOrderSingle.getHeader().setField(SendingTime(highLatency));
        object->next(newOrderSingle, now);

        CHECK(1 == toReject);
    }

    SECTION("validLogonState_MsgTypeLogoutAndLogonAlreadySent_Valid")
    {
        createSession(1, 0, 31);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX42::Logout logout = createLogout("ISLD", "TW", 2);
        object->next(logout, now);

        CHECK(0 == toReject);
    }

    SECTION("invalidRawFixMessage_LogonMessageHeaderOrderInvalid_InvalidMessageException")
    {
        FIX42::NewOrderSingle newOrderSingle;
        std::string newOrderSingleRawFIX;
        std::string delimSOH = "\x01";
        newOrderSingleRawFIX = "8=FIX.4.2" + delimSOH + "35=A" + delimSOH + "9=114" + delimSOH + "34=2" + delimSOH +
                               "49=ISLD" + delimSOH + "56=TW" + delimSOH + "52=20190517-16:08:43" + delimSOH + "98=0" +
                               delimSOH + "108=1" + delimSOH + "10=166" + delimSOH;

        CHECK_THROWS_AS(object->next(newOrderSingleRawFIX, now), InvalidMessage);
    }

    SECTION("invalidRawFixMessage_LogonMessageParsingError_InvalidMessageException")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle;
        std::string newOrderSingleRawFIX;
        std::string delimSOH = "\x01";
        newOrderSingleRawFIX = "8=FIX.4.2" + delimSOH + "9=114" + delimSOH // missing Message type in header (35=A)
                               + "34=2" + delimSOH + "49=ISLD" + delimSOH + "56=TW" + delimSOH +
                               "52=20190517-16:08:43" + delimSOH + "98=0" + delimSOH + "108=1" + delimSOH + "10=166" +
                               delimSOH;

        CHECK_THROWS_AS(object->next(newOrderSingleRawFIX, now), InvalidMessage);
    }

    SECTION("invalidRawFixTMessage_LogonMessageHeaderOrderInvalid_InvalidMessageException")
    {
        SessionID sessionID(BeginString("FIXT.1.1"), SenderCompID("TW"), TargetCompID("ISLD"));

        TimeRange sessionTime(startTime, endTime, 0, 31);

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIXT11"));
        DataDictionary dictionary = provider.getSessionDataDictionary(sessionID.getBeginString());

        std::shared_ptr<DataDictionary> pDataDictionary = std::make_shared<DataDictionary>(dictionary);

        provider.addTransportDataDictionary(sessionID.getBeginString(), pDataDictionary);
        provider.addApplicationDataDictionary(ApplVerID("20"), pDataDictionary);

        delete object; // the fixture already created one; replacing it would leak
        object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, 1, 0);
        object->setSenderDefaultApplVerID(ApplVerID("20"));
        object->setTargetDefaultApplVerID(ApplVerID("20"));

        FIX42::NewOrderSingle newOrderSingle;
        std::string newOrderSingleRawFIX;
        std::string delimSOH = "\x01";
        newOrderSingleRawFIX = "8=FIXT.4.2" + delimSOH + "35=A" + delimSOH + "9=114" + delimSOH + "34=2" + delimSOH +
                               "49=ISLD" + delimSOH + "56=TW" + delimSOH + "52=20190517-16:08:43" + delimSOH + "98=0" +
                               delimSOH + "108=1" + delimSOH + "10=166" + delimSOH;

        CHECK_THROWS_AS(object->next(newOrderSingleRawFIX, now), InvalidMessage);
    }

    SECTION("sendToTarget_MsgHeaderMissingTarget_SessionNotFoundException")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.getHeader().removeField(FIELD::TargetCompID);

        CHECK_THROWS_AS(object->sendToTarget(newOrderSingle, "qualifier"), FIX::SessionNotFound);
    }

    SECTION("sendToTarget_SessionIDDoesNotExist_SessionNotFoundException")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        SessionID sessionid;
        CHECK_THROWS_AS(object->sendToTarget(newOrderSingle, sessionid), FIX::SessionNotFound);
    }

    SECTION("sendToTarget_SessionIDExists_MessageSent")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        CHECK(object->sendToTarget(newOrderSingle, object->getSessionID()));
    }

    SECTION("sendToTarget_MsgMissingTargetButTargetProvidedSeparatly_MessageSent")
    {
        startLoggedOn();

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.getHeader().removeField(FIELD::TargetCompID);

        CHECK(object->sendToTarget(newOrderSingle, "TW", "ISLD", object->getSessionID().getSessionQualifier()));
    }

    SECTION("queuedLogonMessages")
    {
        createSession(1, 0, 31);

        FIX::Message sentLogon = createLogon("TW", "ISLD", 1);
        object->send(sentLogon);
        object->next(now);
        object->logon();

        FIX::Message receivedLogon = createLogon("ISLD", "TW", 2);
        object->next(receivedLogon, now, true);

        for (int i = 3; i <= 6; ++i)
        {
            object->next(createNewOrderSingle("ISLD", "TW", i), now);
        }
        CHECK(1 == object->getExpectedTargetNum());
        CHECK(1 == toResendRequest);

        object->next(createNewOrderSingle("ISLD", "TW", 1), now);
        CHECK(1 == toResendRequest);
        CHECK(7 == object->getExpectedTargetNum());
    }

    SECTION("SessionIDsExist")
    {
        startLoggedOn();

        CHECK(1ul == object->getSessions().size());
    }

    SECTION("lookUpSession_InvalidSessionHeader_NoSessionReturned")
    {
        startLoggedOn();
        std::string delimSOH = "\x01";
        std::string header = "8=FIX.4.2" + delimSOH + "35=A" + delimSOH // header out of order;
                             + "9=100" + delimSOH;

        Session *actualSession = object->lookupSession(header, false);
        CHECK(nullptr == actualSession);
    }

    SECTION("lookUpSession_FieldNotFoundException_NoSessionReturned")
    {
        startLoggedOn();
        Session *actualSession = object->lookupSession("8=FIX.4.2\x01", false);
        CHECK(nullptr == actualSession);
    }

    SECTION("lookUpSession_SessionFound")
    {
        startLoggedOn();
        std::string delimSOH = "\x01";
        std::string header =
            "8=FIX.4.2" + delimSOH + "9=100" + delimSOH + "35=A" + delimSOH + "49=TW" + delimSOH + "56=ISLD" + delimSOH;

        Session *actualSession = object->lookupSession(header, false);
        CHECK(nullptr != actualSession);
    }
}

TEST_CASE_METHOD(acceptorFixture, "AcceptorSessionTestCase")
{
    // Logs the counterparty on with this interval, and the session out. LogoutTimeout is 5.
    const auto logOut = [this](int heartBtInt)
    {
        toLogout = toHeartbeat = disconnected = 0;
        object->setResponder(this);
        object->logon();
        object->setLogoutTimeout(5);
        FIX42::Logon logon = createLogon("ISLD", "TW", static_cast<int>(object->getExpectedTargetNum()));
        logon.set(HeartBtInt(heartBtInt));
        logon.getHeader().setField(SendingTime(now));
        object->next(logon, now);
        REQUIRE(object->isLoggedOn());
        object->logout("over");
        object->next(now);
    };
    const auto receive = [this](FIX::Message message)
    {
        message.getHeader().setField(MsgSeqNum(object->getExpectedTargetNum()));
        message.getHeader().setField(SendingTime(now));
        object->next(message, now);
    };

    // A counterparty that asks for no heartbeats has no longer than another to answer a Logout (#352).
    SECTION("aLogoutTimesOutWithAndWithoutHeartbeats")
    {
        for (const int heartBtInt : {30, 0})
        {
            INFO("HeartBtInt " << heartBtInt);
            logOut(heartBtInt);
            CHECK(toLogout == 1);
            now += 4;
            object->next(now);
            CHECK(disconnected == 0);
            now += 1;
            object->next(now);
            CHECK(disconnected == 1);
            CHECK(!object->isLoggedOn());
        }
    }

    // Nor has one with a short interval that keeps its heartbeats up, or goes on asking for them. The session sends
    // none of its own accord after its Logout (#352).
    SECTION("heartbeatsGiveNoMoreTimeToAnswerALogout")
    {
        for (const bool asks : {false, true})
        {
            INFO((asks ? "a TestRequest" : "a Heartbeat") << " every second");
            logOut(1);
            for (int second = 1; second < 5; ++second)
            {
                now += 1;
                asks ? receive(createTestRequest("ISLD", "TW", 0, "HELLO")) : receive(createHeartbeat("ISLD", "TW", 0));
                object->next(now);
                CHECK(disconnected == 0);
                CHECK(toHeartbeat == (asks ? second : 0));
            }
            now += 1;
            object->next(now);
            CHECK(disconnected == 1);
        }
    }

    // The Logout can show a counterparty that it has missed messages. Filling the gap gives it more time.
    SECTION("aGapFilledAfterALogoutGivesMoreTimeToAnswerIt")
    {
        logOut(30);
        now += 4;
        receive(createResendRequest("ISLD", "TW", 0, 1, 0));
        CHECK(toSequenceReset == 1);
        now += 4;
        object->next(now);
        CHECK(disconnected == 0);
        now += 1;
        object->next(now);
        CHECK(disconnected == 1);
    }

    // With an interval as long as LogoutTimeout, a heartbeat was due as well when the logout timed out. Made after the
    // disconnect, it took the next session's first number (#352).
    SECTION("nothingIsNumberedOnceALogoutHasTimedOut")
    {
        for (const bool reset : {false, true})
        {
            INFO("ResetOnDisconnect " << reset);
            object->setResetOnDisconnect(reset);
            logOut(5);
            const SEQNUM next = object->getExpectedSenderNum();
            now += 4;
            receive(createHeartbeat("ISLD", "TW", 0));
            now += 1;
            object->next(now);
            CHECK(disconnected == 1);
            CHECK(object->getExpectedSenderNum() == (reset ? 1 : next));
        }
    }

    // The next connection found the Logout of the one before still noted, and timed out for it (#376).
    SECTION("aDisconnectDuringALogoutLeavesNothingToTimeOut")
    {
        struct : public Responder
        {
            bool send(const std::string &)
            {
                session->disconnect();
                return false;
            }
            void disconnect() {}
            Session *session = nullptr;
        } lost;
        lost.session = object;

        object->setLogoutTimeout(5);
        object->next(createLogon("ISLD", "TW", 1), now);
        object->setResponder(&lost);
        object->logout("over");
        object->next(now);
        CHECK(!object->isLoggedOn());
        CHECK(!object->sentLogout());

        object->setResponder(this);
        object->logon();
        receive(createLogon("ISLD", "TW", 0));
        CHECK(object->isLoggedOn());
        now += 6;
        object->next(now);
        CHECK(object->isLoggedOn());
        CHECK(disconnected == 0);
    }

    SECTION("refusedLogonKeepsSequenceState")
    {
        // A Logon the application refuses must leave the store and the sequence
        // numbers as they were, whatever it asks for.
        object->setNextSenderMsgSeqNum(4);
        object->setNextTargetMsgSeqNum(4);
        refuseLogons = true;

        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        logon.set(FIX::ResetSeqNumFlag(true));
        object->next(logon, now);
        CHECK(!object->receivedLogon());
        CHECK(4 == object->getExpectedTargetNum());

        object->setResetOnLogon(true);
        object->next(createLogon("ISLD", "TW", 4), now);
        CHECK(!object->receivedLogon());
        CHECK(4 == object->getExpectedTargetNum());

        // Accepted, the same Logon resets as before.
        refuseLogons = false;
        object->setResetOnLogon(false);
        object->next(logon, now);
        CHECK(object->receivedLogon());
        CHECK(2 == object->getExpectedTargetNum());
    }

    SECTION("resetDiscardsQueuedMessages")
    {
        // Messages queued ahead of a gap are numbered in the sequence a reset
        // ends; none of them may be delivered in the new one.
        object->next(createLogon("ISLD", "TW", 1), now);
        object->next(createTestRequest("ISLD", "TW", 5, "old"), now);
        CHECK(0 == fromTestRequest);

        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        logon.set(FIX::ResetSeqNumFlag(true));
        object->next(logon, now);
        CHECK(2 == object->getExpectedTargetNum());

        object->next(createTestRequest("ISLD", "TW", 2, "A"), now);
        object->next(createTestRequest("ISLD", "TW", 3, "B"), now);
        object->next(createTestRequest("ISLD", "TW", 4, "C"), now);
        CHECK(3 == fromTestRequest);
        CHECK(5 == object->getExpectedTargetNum());

        object->next(createTestRequest("ISLD", "TW", 5, "new"), now);
        CHECK(4 == fromTestRequest);
        CHECK(6 == object->getExpectedTargetNum());
        CHECK(object->isLoggedOn());
    }

    SECTION("settingTargetSequenceDiscardsQueuedMessages")
    {
        object->next(createLogon("ISLD", "TW", 1), now);
        object->next(createTestRequest("ISLD", "TW", 3, "old"), now);
        CHECK(0 == fromTestRequest);

        object->setNextTargetMsgSeqNum(2);
        object->next(createTestRequest("ISLD", "TW", 2, "A"), now);
        CHECK(1 == fromTestRequest);
        CHECK(3 == object->getExpectedTargetNum());
    }

    SECTION("sessionLevelRejectBeforeLogonSendsNothingAndKeepsSequenceNumbers")
    {
        // A first message (before logon) that fails a session-level validation must not change
        // session state: the string generateReject overload used to persist a Reject and advance
        // the sender sequence number with no logon, unlike the int overload, which refuses to send
        // a reject while not logged on. Both overloads now behave the same. Drive the out-of-order
        // repeating-group message from 14j_OutOfRepeatingGroupMembers.def as the very first message.
        object->setValidateLengthAndChecksum(false); // placeholder 9=/10= below
        const std::string soh = "\001";
        const std::string sendingTime = UtcTimeStampConvertor::convert(now);
        const std::string message = "8=FIX.4.2" + soh + "9=0" + soh + "35=D" + soh + "34=1" + soh + "49=ISLD" + soh +
                                    "52=" + sendingTime + soh + "56=TW" + soh + "11=ID" + soh + "21=1" + soh + "40=1" +
                                    soh + "54=1" + soh + "38=200.00" + soh + "55=INTC" + soh + "78=2" + soh + "80=50" +
                                    soh + "79=acct1" + soh + "80=150" + soh + "79=acct2" + soh + "60=" + sendingTime +
                                    soh + "10=000" + soh;

        object->next(message, now);

        CHECK(!object->receivedLogon());
        CHECK(0 == toReject);                       // no Reject was sent
        CHECK(1 == object->getExpectedSenderNum()); // the sender sequence number did not advance
        CHECK(1 == object->getExpectedTargetNum()); // nor did the target one
    }

    SECTION("nextLogon")
    {
        // send with an incorrect SenderCompID
        object->setResponder(this);
        object->next(createLogon("BLAH", "TW", 1), now);
        CHECK(!object->receivedLogon());
        CHECK(0 == toLogon);
        CHECK(1 == disconnected);

        // send with an incorrect TargetCompID
        object->setResponder(this);
        object->next(createLogon("ISLD", "BLAH", 1), now);
        CHECK(!object->receivedLogon());
        CHECK(0 == toLogon);
        CHECK(2 == disconnected);

        // send a correct logon
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(object->receivedLogon());
        CHECK(1 == toLogon);
        CHECK(2 == disconnected);

        // check that we got a valid logon response
        SenderCompID senderCompID;
        TargetCompID targetCompID;
        HeartBtInt heartBtInt;
        EncryptMethod encryptMethod;

        sentLogon.getHeader().getField(senderCompID);
        sentLogon.getHeader().getField(targetCompID);
        sentLogon.getField(heartBtInt);
        sentLogon.getField(encryptMethod);

        CHECK("TW" == senderCompID);
        CHECK("ISLD" == targetCompID);
        CHECK(30 == heartBtInt);
        CHECK(0 == encryptMethod);
    }

    SECTION("nextLogonNoEncryptMethod")
    {
        // send a correct logon
        object->setResponder(this);
        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        object->next(logon, now);
        CHECK(object->receivedLogon());
        CHECK(1 == toLogon);
        CHECK(0 == disconnected);

        // check that we got a valid logon response
        SenderCompID senderCompID;
        TargetCompID targetCompID;
        HeartBtInt heartBtInt;
        EncryptMethod encryptMethod;

        sentLogon.getHeader().getField(senderCompID);
        sentLogon.getHeader().getField(targetCompID);
        sentLogon.getField(heartBtInt);
        sentLogon.getField(encryptMethod);

        CHECK("TW" == senderCompID);
        CHECK("ISLD" == targetCompID);
        CHECK(30 == heartBtInt);
        CHECK(0 == encryptMethod);
    }

    SECTION("nextLogonResetSeqNumFlag")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        object->next(createLogout("ISLD", "TW", 2), now);
        CHECK(!object->receivedLogon());
        CHECK(1 == disconnected);
        CHECK(1 == toLogout);
        CHECK(1 == fromLogout);
        CHECK(3 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());

        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        logon.set(FIX::ResetSeqNumFlag(true));
        object->next(logon, now);
        CHECK(2 == object->getExpectedSenderNum());
        CHECK(2 == object->getExpectedTargetNum());
    }

    SECTION("notifyResendRequest")
    {
        object->next(createLogon("ISLD", "TW", 5), now);
        CHECK(1 == toResendRequest);
    }

    SECTION("resendRequestBeyond32Bits")
    {
        object->next(createLogon("ISLD", "TW", 1), now);
        // The last number an int holds, the next one, and others that an int would change (#344).
        for (const FIX::SEQNUM first :
             {2147483647ULL, 2147483648ULL, 3000000000ULL, 4294967301ULL, 18446744073709551000ULL})
        {
            INFO("the gap begins at " << first);
            toResendRequest = 0;
            object->setNextTargetMsgSeqNum(first);
            for (const int ahead : {5, 6}) // one request for the gap, whatever else arrives beyond it
            {
                FIX42::Heartbeat heartbeat = createHeartbeat("ISLD", "TW", 1);
                heartbeat.getHeader().setField(MsgSeqNum(first + ahead));
                object->next(heartbeat, now);
            }
            CHECK(1 == toResendRequest);
            BeginSeqNo beginSeqNo;
            sentResendRequest.getField(beginSeqNo);
            CHECK(first == beginSeqNo.getValue());
        }
    }

    SECTION("incrMsgSeqNum")
    {
        CHECK(1 == object->getExpectedSenderNum());
        CHECK(1 == object->getExpectedTargetNum());

        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(2 == object->getExpectedSenderNum());
        CHECK(2 == object->getExpectedTargetNum());

        object->next(createHeartbeat("ISLD", "TW", 2), now);
        CHECK(2 == object->getExpectedSenderNum());
        CHECK(3 == object->getExpectedTargetNum());

        object->next(createHeartbeat("ISLD", "TW", 3), now);
        CHECK(2 == object->getExpectedSenderNum());
        CHECK(4 == object->getExpectedTargetNum());
    }

    SECTION("callDisconnect")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(0 == disconnected);

        object->next(createHeartbeat("ISLD", "TW", 2), now);
        CHECK(0 == disconnected);
        CHECK(1 == fromHeartbeat);

        object->next(createHeartbeat("ISLD", "TW", 3), now);
        CHECK(0 == disconnected);
        CHECK(2 == fromHeartbeat);

        // message is dupicate
        FIX42::Heartbeat heartbeat = createHeartbeat("ISLD", "TW", 2);
        heartbeat.getHeader().setField(PossDupFlag(true));

        UtcTimeStamp timeStamp = now;
        timeStamp.setSecond(5);
        OrigSendingTime origSendingTime(timeStamp);
        timeStamp.setSecond(10);
        SendingTime sendingTime(timeStamp);

        // message is a possible dup, remain connected
        heartbeat.getHeader().setField(sendingTime);
        heartbeat.getHeader().setField(origSendingTime);
        object->next(heartbeat, now);
        CHECK(0 == disconnected);
        CHECK(2 == fromHeartbeat);

        // message is not a possible dup, disconnected
        heartbeat.getHeader().setField(PossDupFlag(false));
        object->next(heartbeat, now);
        CHECK(1 == disconnected);
        CHECK(2 == fromHeartbeat);
    }

    SECTION("outOfOrder")
    {
        CHECK(1 == object->getExpectedSenderNum());
        CHECK(1 == object->getExpectedTargetNum());

        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(2 == object->getExpectedSenderNum());
        CHECK(2 == object->getExpectedTargetNum());

        object->next(createHeartbeat("ISLD", "TW", 3), now);
        CHECK(3 == object->getExpectedSenderNum());
        CHECK(2 == object->getExpectedTargetNum());
        CHECK(0 == fromHeartbeat);

        object->next(createHeartbeat("ISLD", "TW", 2), now);
        CHECK(3 == object->getExpectedSenderNum());
        CHECK(4 == object->getExpectedTargetNum());
        CHECK(2 == fromHeartbeat);
    }

    SECTION("nextLogout")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        object->next(createLogout("ISLD", "TW", 2), now);
        CHECK(!object->receivedLogon());
        CHECK(1 == disconnected);
        CHECK(1 == toLogout);
        CHECK(1 == fromLogout);
    }

    SECTION("nextTestRequest")
    {
        object->next(createLogon("ISLD", "TW", 1), now);

        object->next(createTestRequest("ISLD", "TW", 2, "HELLO"), now);
        CHECK(1 == fromTestRequest);
        CHECK(1 == toHeartbeat);

        TestReqID testReqID;
        sentHeartbeat.getField(testReqID);
        CHECK("HELLO" == testReqID);
    }

    SECTION("noOrigSendingTime")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        UtcTimeStamp timeStamp = now;
        timeStamp.setSecond(10);
        SendingTime sendingTime(timeStamp);

        object->next(createNewOrderSingle("ISLD", "TW", 2), now);
        object->next(createNewOrderSingle("ISLD", "TW", 3), now);

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.getHeader().setField(sendingTime);
        newOrderSingle.getHeader().setField(PossDupFlag(true));
        object->next(newOrderSingle, now);
        CHECK(1 == toReject);
        CHECK(0 == toLogout);
        CHECK(0 == disconnected);

        object->next(createLogout("ISLD", "TW", 4), now);
        CHECK(1 == toLogout);
        CHECK(1 == disconnected);
    }

    SECTION("badCompID")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        object->next(createNewOrderSingle("ISLD", "WT", 3), now);
        CHECK(1 == toReject);
        CHECK(1 == toLogout);
        CHECK(0 == disconnected);

        object->next(createLogout("ISLD", "TW", 4), now);
        CHECK(1 == toLogout);
        CHECK(1 == disconnected);
    }

    SECTION("nextReject")
    {
        object->next(createLogon("ISLD", "TW", 1), now);
        object->next(createTestRequest("ISLD", "TW", 2, "HELLO"), now);

        object->next(createReject("ISLD", "TW", 3, 2), now);
        CHECK(1 == fromReject);
        CHECK(0 == toReject);
        CHECK(0 == toLogout);
        CHECK(0 == disconnected);
        CHECK(4 == object->getExpectedTargetNum());

        object->next(createHeartbeat("ISLD", "TW", 4), now);
        CHECK(0 == toResendRequest);
    }

    struct MsgWithBadType : public FIX42::Message
    {
        MsgWithBadType() : FIX42::Message(MsgType("*")) {}
    };

    SECTION("badMsgType")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        MsgWithBadType msgWithBadType;
        fillHeader(msgWithBadType.getHeader(), "ISLD", "TW", 2);

        object->next(msgWithBadType, now);

        CHECK(1 == toReject);
        CHECK(0 == disconnected);
        CHECK(0 == toLogout);

        object->next(createLogout("ISLD", "TW", 3), now);
        CHECK(1 == toLogout);
        CHECK(1 == disconnected);
    }

    SECTION("nextSequenceReset")
    {
        object->next(createLogon("ISLD", "TW", 1), now);

        // NewSeqNo is greater
        object->next(createSequenceReset("ISLD", "TW", 0, 3), now);
        CHECK(1 == fromSequenceReset);
        CHECK(3 == object->getExpectedTargetNum());
        CHECK(0 == toReject);

        // NewSeqNo is equal
        object->next(createSequenceReset("ISLD", "TW", 0, 3), now);
        CHECK(2 == fromSequenceReset);
        CHECK(3 == object->getExpectedTargetNum());
        CHECK(0 == toReject);

        // NewSeqNo is less
        object->next(createSequenceReset("ISLD", "TW", 0, 2), now);
        CHECK(3 == fromSequenceReset);
        CHECK(3 == object->getExpectedTargetNum());
        CHECK(1 == toReject);

        // No MsgSeqNum. Its value is ignored here, but a message that has none ends the session, like any other (#394).
        FIX42::SequenceReset sequenceReset = createSequenceReset("ISLD", "TW", 0, 9);
        sequenceReset.getHeader().removeField(34);
        object->next(sequenceReset, now);
        CHECK(3 == fromSequenceReset);
        CHECK(3 == object->getExpectedTargetNum());
        CHECK(1 == toReject);
        CHECK(1 == toLogout);
    }

    SECTION("nextGapFill")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        // NewSeqNo is equal

        FIX42::SequenceReset sequenceReset = createSequenceReset("ISLD", "TW", 2, 20);
        sequenceReset.set(GapFillFlag(true));
        object->next(sequenceReset, now);
        CHECK(1 == fromSequenceReset);
        CHECK(0 == toResendRequest);
        CHECK(20 == object->getExpectedTargetNum());

        // NewSeqNo is greater
        FIX42::SequenceReset sequenceReset2 = createSequenceReset("ISLD", "TW", 21, 40);
        sequenceReset2.set(GapFillFlag(true));
        object->next(sequenceReset2, now);
        CHECK(1 == fromSequenceReset);
        CHECK(1 == toResendRequest);
        CHECK(20 == object->getExpectedTargetNum());

        // NewSeqNo is less, PossDupFlag = Y
        FIX42::SequenceReset sequenceReset3 = createSequenceReset("ISLD", "TW", 19, 20);
        sequenceReset3.set(GapFillFlag(true));
        sequenceReset3.getHeader().setField(PossDupFlag(true));
        sequenceReset3.getHeader().setField(OrigSendingTime::now());
        object->next(sequenceReset3, now);
        CHECK(1 == fromSequenceReset);
        CHECK(1 == toResendRequest);
        CHECK(20 == object->getExpectedTargetNum());
        CHECK(0 == disconnected);

        // NewSeqNo is less, PossDupFlag = N
        FIX42::SequenceReset sequenceReset4 = createSequenceReset("ISLD", "TW", 19, 20);
        sequenceReset4.set(GapFillFlag(true));
        sequenceReset4.getHeader().setField(PossDupFlag(false));
        object->next(sequenceReset4, now);
        CHECK(1 == fromSequenceReset);
        CHECK(1 == toResendRequest);
        CHECK(20 == object->getExpectedTargetNum());
        CHECK(1 == disconnected);
    }

    SECTION("gapFillNewSeqNoLessThanExpected")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        FIX42::SequenceReset sequenceReset = createSequenceReset("ISLD", "TW", 2, 5);
        sequenceReset.set(GapFillFlag(true));
        object->next(sequenceReset, now);
        CHECK(5 == object->getExpectedTargetNum());

        FIX42::SequenceReset gapFillLower = createSequenceReset("ISLD", "TW", 5, 3);
        gapFillLower.set(GapFillFlag(true));
        object->next(gapFillLower, now);
        CHECK(5 == object->getExpectedTargetNum());
        CHECK(0 == toReject);
        CHECK(0 == disconnected);
    }

    SECTION("gapFillClearsQueuedMessages")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);
        // Expected target is now 2.

        // Messages at 5, 6, 7 arrive before the gap is filled -- they get queued.
        object->next(createTestRequest("ISLD", "TW", 5, "A"), now);
        object->next(createTestRequest("ISLD", "TW", 6, "B"), now);
        object->next(createTestRequest("ISLD", "TW", 7, "C"), now);
        CHECK(0 == fromTestRequest);

        // GapFill skips 2-7 entirely (newSeqNo=8). Queued items 5, 6, 7 should be
        // discarded -- they were part of the gap, not messages the app should see.
        FIX42::SequenceReset gapFill = createSequenceReset("ISLD", "TW", 2, 8);
        gapFill.set(GapFillFlag(true));
        object->next(gapFill, now);
        CHECK(8 == object->getExpectedTargetNum());
        CHECK(0 == fromTestRequest);

        // Next in-sequence message is processed normally with no queue backup.
        object->next(createTestRequest("ISLD", "TW", 8, "D"), now);
        CHECK(1 == fromTestRequest);
        CHECK(9 == object->getExpectedTargetNum());
    }

    SECTION("gapFillDrainsQueuedMessagesAboveNewSeqNo")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);
        // Expected target is now 2.

        // Message at seq 5 arrives and is queued; seq 6 arrives and is also queued.
        object->next(createTestRequest("ISLD", "TW", 5, "A"), now);
        object->next(createTestRequest("ISLD", "TW", 6, "B"), now);
        CHECK(0 == fromTestRequest);

        // GapFill covers only 2-4 (newSeqNo=5). The queued message at 5 should be
        // processed immediately via nextQueued, and the one at 6 should follow.
        FIX42::SequenceReset gapFill = createSequenceReset("ISLD", "TW", 2, 5);
        gapFill.set(GapFillFlag(true));
        object->next(gapFill, now);
        CHECK(2 == fromTestRequest);
        CHECK(7 == object->getExpectedTargetNum());
    }

    SECTION("gapFillDoesNotRetainSkippedMessages")
    {
        // The two sections above pass with or without the fix: the first never
        // observes the queue, and the second's draining already happens through
        // the nextQueued call at the end of Session::next. This one failed
        // without it until setNextTargetMsgSeqNum cleared the queue too. Messages a GapFill skipped over must be
        // discarded, not merely left unreached -- otherwise they are retained for the life of the session, and if the
        // expected number ever comes back into that range they are delivered to the application after all.
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        object->next(createTestRequest("ISLD", "TW", 5, "A"), now);
        object->next(createTestRequest("ISLD", "TW", 6, "B"), now);
        object->next(createTestRequest("ISLD", "TW", 7, "C"), now);
        CHECK(0 == fromTestRequest);

        FIX42::SequenceReset gapFill = createSequenceReset("ISLD", "TW", 2, 8);
        gapFill.set(GapFillFlag(true));
        object->next(gapFill, now);
        CHECK(8 == object->getExpectedTargetNum());

        // A fresh 5 must be the only message delivered: if 6 and 7 had been
        // retained, nextQueued would hand them to the application here. Both
        // setNextTargetMsgSeqNum and a reset now clear the queue themselves, so
        // this no longer isolates the GapFill's own discard, which with no other
        // way back into the skipped range only bounds what the queue retains.
        object->setNextTargetMsgSeqNum(5);
        object->next(createTestRequest("ISLD", "TW", 5, "fresh"), now);
        CHECK(1 == fromTestRequest);
        CHECK(6 == object->getExpectedTargetNum());
    }

    SECTION("sequenceResetDoesNotRetainSkippedMessages")
    {
        // The section above in Reset mode. A SequenceReset without GapFillFlag=Y
        // moves the expected number forward through the same branch, so the
        // messages it skips over must be discarded just the same (#8).
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        object->next(createTestRequest("ISLD", "TW", 5, "A"), now);
        object->next(createTestRequest("ISLD", "TW", 6, "B"), now);
        object->next(createTestRequest("ISLD", "TW", 7, "C"), now);
        CHECK(0 == fromTestRequest);

        FIX42::SequenceReset reset = createSequenceReset("ISLD", "TW", 2, 8);
        reset.set(GapFillFlag(false));
        object->next(reset, now);
        CHECK(8 == object->getExpectedTargetNum());

        object->setNextTargetMsgSeqNum(5);
        object->next(createTestRequest("ISLD", "TW", 5, "fresh"), now);
        CHECK(1 == fromTestRequest);
        CHECK(6 == object->getExpectedTargetNum());
    }

    SECTION("nextResendRequest")
    {
        object->next(createLogon("ISLD", "TW", 1), now);
        object->next(createTestRequest("ISLD", "TW", 2, "HELLO"), now);
        object->next(createTestRequest("ISLD", "TW", 3, "HELLO"), now);
        object->next(createTestRequest("ISLD", "TW", 4, "HELLO"), now);
        object->next(createResendRequest("ISLD", "TW", 5, 1, 4), now);
        CHECK(1 == toSequenceReset);
        CHECK(0 == resent);

        FIX::Message message = createNewOrderSingle("ISLD", "TW", 6);
        CHECK(object->send(message));
        message = createNewOrderSingle("ISLD", "TW", 7);
        CHECK(object->send(message));
        message = createNewOrderSingle("ISLD", "TW", 8);
        CHECK(object->send(message));
        object->next(createResendRequest("ISLD", "TW", 6, 5, 7), now);
        CHECK(1 == toSequenceReset);
        CHECK(3 == resent);

        object->setNextSenderMsgSeqNum(15);
        object->next(createResendRequest("ISLD", "TW", 7, 8, 15), now);
        CHECK(2 == toSequenceReset);
        CHECK(3 == resent);

        object->next(createResendRequest("ISLD", "TW", 8, 1, 15), now);
        CHECK(4 == toSequenceReset);
        CHECK(6 == resent);

        message = createNewOrderSingle("ISLD", "TW", 16);
        CHECK(object->send(message));
        message = createNewOrderSingle("ISLD", "TW", 17);
        CHECK(object->send(message));
        object->next(createResendRequest("ISLD", "TW", 8, 1, 20), now);
        CHECK(6 == toSequenceReset);
        CHECK(11 == resent);
    }

    SECTION("nextResendRequestRepeatingGroup")
    {
        object->next(createLogon("ISLD", "TW", 1), now);
        FIX::Message message = createExecutionReport("ISLD", "TW", 2);
        CHECK(object->send(message));
        object->next(createResendRequest("ISLD", "TW", 3, 2, 2), now);

        PossDupFlag possDupFlag;
        OrigSendingTime origSendingTime = OrigSendingTime::now();
        SendingTime sendingTime = SendingTime::now();
        lastResent.getHeader().getField(possDupFlag);
        lastResent.getHeader().getField(origSendingTime);
        lastResent.getHeader().getField(sendingTime);
        message.getHeader().setField(possDupFlag);
        message.getHeader().setField(origSendingTime);
        message.getHeader().setField(sendingTime);
        CHECK(message.toString() == lastResent.toString());
    }

    SECTION("badOrigSendingTime")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        UtcTimeStamp timeStamp = now;
        timeStamp.setSecond(10);
        SendingTime sendingTime(timeStamp);
        timeStamp.setSecond(20);
        OrigSendingTime origSendingTime(timeStamp);

        object->next(createNewOrderSingle("ISLD", "TW", 2), now);
        object->next(createNewOrderSingle("ISLD", "TW", 3), now);

        FIX42::NewOrderSingle newOrderSingle = createNewOrderSingle("ISLD", "TW", 2);
        newOrderSingle.getHeader().setField(sendingTime);
        newOrderSingle.getHeader().setField(origSendingTime);
        newOrderSingle.getHeader().setField(PossDupFlag(true));
        object->next(newOrderSingle, now);
        CHECK(1 == toReject);
        CHECK(1 == toLogout);
        CHECK(0 == disconnected);

        object->next(createLogout("ISLD", "TW", 4), now);
        CHECK(1 == disconnected);
        CHECK(1 == toLogout);
    }

    SECTION("nextResendRequestNoMessagePersist")
    {
        object->setPersistMessages(false);
        object->next(createLogon("ISLD", "TW", 1), now);
        object->next(createTestRequest("ISLD", "TW", 2, "HELLO"), now);
        object->next(createTestRequest("ISLD", "TW", 3, "HELLO"), now);
        object->next(createTestRequest("ISLD", "TW", 4, "HELLO"), now);
        object->next(createResendRequest("ISLD", "TW", 5, 1, 4), now);
        CHECK(1 == toSequenceReset);
        CHECK(0 == resent);

        FIX::Message message = createNewOrderSingle("ISLD", "TW", 6);
        CHECK(object->send(message));
        message = createNewOrderSingle("ISLD", "TW", 7);
        CHECK(object->send(message));
        message = createNewOrderSingle("ISLD", "TW", 8);
        CHECK(object->send(message));
        object->next(createResendRequest("ISLD", "TW", 6, 5, 7), now);
        CHECK(2 == toSequenceReset);
        CHECK(0 == resent);

        object->setNextSenderMsgSeqNum(15);
        object->next(createResendRequest("ISLD", "TW", 7, 8, 15), now);
        CHECK(3 == toSequenceReset);
        CHECK(0 == resent);

        object->next(createResendRequest("ISLD", "TW", 8, 1, 15), now);
        CHECK(4 == toSequenceReset);
        CHECK(0 == resent);

        message = createNewOrderSingle("ISLD", "TW", 16);
        CHECK(object->send(message));
        message = createNewOrderSingle("ISLD", "TW", 17);
        CHECK(object->send(message));
        object->next(createResendRequest("ISLD", "TW", 8, 1, 20), now);
        CHECK(5 == toSequenceReset);
        CHECK(0 == resent);
    }

    SECTION("badBeginString")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        FIX42::TestRequest testRequest = createTestRequest("ISLD", "TW", 2, "HELLO");
        testRequest.getHeader().setField(BeginString(BeginString_FIX41));
        object->next(testRequest, now);
        CHECK(1 == toLogout);
        CHECK(0 == disconnected);

        FIX42::Logout logout = createLogout("ISLD", "TW", 3);
        logout.getHeader().setField(BeginString(BeginString_FIX41));
        object->next(logout, now);
        CHECK(1 == toLogout);
        CHECK(1 == disconnected);
    }

    SECTION("unsupportedMsgType")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);

        FIX42::ExecutionReport message = createExecutionReport("ISLD", "TW", 2);
        object->next(message, now);
        CHECK(1 == toBusinessMessageReject);
    }

    SECTION("doNotRespondToLogonWhenDisabled")
    {
        object->setResponder(this);
        object->logout();
        object->next(createLogon("ISLD", "TW", 1), now);

        CHECK(0 == toLogon);
        CHECK(0 == toLogout);
    }

    SECTION("processQueuedMessages")
    {
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(0 == disconnected);

        for (int i = 3; i <= 5003; ++i)
        {
            object->next(createNewOrderSingle("ISLD", "TW", i), now);
        }
        CHECK(2 == object->getExpectedTargetNum());
        CHECK(1 == toResendRequest);
        object->next(createNewOrderSingle("ISLD", "TW", 2), now);
        CHECK(5004 == object->getExpectedTargetNum());
        object->next(createNewOrderSingle("ISLD", "TW", 5006), now);
        CHECK(2 == toResendRequest);
    }

    SECTION("logOn_ResetOnLogon")
    {
        createSession(0, 0, 31);

        object->setResetOnLogon(true);

        object->logon();
        FIX::Message receivedLogon = createLogon("ISLD", "TW", 1);
        object->next(receivedLogon, now);

        CHECK(object->isLoggedOn());
    }
}

TEST_CASE_METHOD(acceptorT11Fixture, "AcceptorT11TestCase")
{
    // A business reject names the rejected message's version in RefApplVerID (1130), never DefaultApplVerID
    // (1137), and carries 1130 only when the BusinessMessageReject it goes out as defines it (#173). Each
    // reject is checked against the dictionaries a validating counterparty would use: FIXT 1.1, and the
    // application dictionary of our DefaultApplVerID.
    auto rejectOf = [&](const char *senderDefault, const char *counterpartyDefault, bool withApplVerID)
    {
        object->setSenderDefaultApplVerID(senderDefault);
        FIXT11::Logon logon = createT11Logon("ISLD", "TW", 1);
        logon.set(DefaultApplVerID(counterpartyDefault));
        logon.getHeader().setField(BodyLength(logon.bodyLength()));
        logon.getTrailer().setField(CheckSum(logon.checkSum()));
        object->next(logon, now);
        REQUIRE(object->isLoggedOn());
        // The application refuses ExecutionReports with UnsupportedMessageType: a business reject.
        FIX::Message report = createT1142ExecutionReport("ISLD", "TW", 2);
        if (!withApplVerID)
        {
            report.getHeader().removeField(FIELD::ApplVerID);
            report.getHeader().setField(BodyLength(report.bodyLength()));
            report.getTrailer().setField(CheckSum(report.checkSum()));
        }
        object->next(report, now);
        REQUIRE(toBusinessMessageReject == 1);
        REQUIRE(lastSent.find("\00135=j\001") != std::string::npos);
        return lastSent;
    };
    auto validate = [](const std::string &reject, const char *spec)
    {
        DataDictionary transport(FIX::TestSettings::pathForSpec("FIXT11"));
        DataDictionary application(FIX::TestSettings::pathForSpec(spec));
        Message message(reject, transport, application, false);
        CHECK_NOTHROW(DataDictionary::validate(message, &transport, &application));
        return message;
    };

    SECTION("businessRejectAsFix50CarriesNoApplVerID")
    {
        // FIX 5.0's BusinessMessageReject defines neither 1137 nor 1130.
        Message reject = validate(rejectOf(ApplVerID_FIX50, ApplVerID_FIX50, true), "FIX50");
        CHECK_FALSE(reject.isSetField(FIELD::DefaultApplVerID));
        CHECK_FALSE(reject.isSetField(FIELD::RefApplVerID));
    }

    SECTION("businessRejectAsFix50Sp1NamesTheRejectedMessagesApplVerID")
    {
        // The rejected message says FIX 4.2 (1128=4) while the counterparty's default is FIX 5.0.
        Message reject = validate(rejectOf(ApplVerID_FIX50_SP1, ApplVerID_FIX50, true), "FIX50SP1");
        CHECK_FALSE(reject.isSetField(FIELD::DefaultApplVerID));
        CHECK(reject.getField(FIELD::RefApplVerID) == ApplVerID_FIX42);
    }

    SECTION("businessRejectAsFix50Sp2FallsBackToTheCounterpartysDefault")
    {
        // No 1128 on the rejected message: its version is the counterparty's DefaultApplVerID, not ours.
        Message reject = validate(rejectOf(ApplVerID_FIX50_SP2, ApplVerID_FIX42, false), "FIX50SP2");
        CHECK_FALSE(reject.isSetField(FIELD::DefaultApplVerID));
        CHECK(reject.getField(FIELD::RefApplVerID) == ApplVerID_FIX42);
    }

    SECTION("nextResendRequestT1142RepeatingGroup")
    {
        object->next(createT11Logon("ISLD", "TW", 1), now);
        FIX::Message message = createT1142ExecutionReport("ISLD", "TW", 2);
        CHECK(object->send(message));
        object->next(createT11ResendRequest("ISLD", "TW", 3, 2, 2), now);

        PossDupFlag possDupFlag;
        OrigSendingTime origSendingTime = OrigSendingTime::now();
        SendingTime sendingTime = SendingTime::now();
        lastResent.getHeader().getField(possDupFlag);
        lastResent.getHeader().getField(origSendingTime);
        lastResent.getHeader().getField(sendingTime);
        message.getHeader().setField(possDupFlag);
        message.getHeader().setField(origSendingTime);
        message.getHeader().setField(sendingTime);
        CHECK(message.toString() == lastResent.toString());
    }

    SECTION("nextResendRequestT1150RepeatingGroup")
    {
        object->next(createT11Logon("ISLD", "TW", 1), now);
        FIX::Message message = createT1150ExecutionReport("ISLD", "TW", 2);
        CHECK(object->send(message));
        object->next(createT11ResendRequest("ISLD", "TW", 3, 2, 2), now);

        PossDupFlag possDupFlag;
        OrigSendingTime origSendingTime = OrigSendingTime::now();
        SendingTime sendingTime = SendingTime::now();
        lastResent.getHeader().getField(possDupFlag);
        lastResent.getHeader().getField(origSendingTime);
        lastResent.getHeader().getField(sendingTime);
        message.getHeader().setField(possDupFlag);
        message.getHeader().setField(origSendingTime);
        message.getHeader().setField(sendingTime);
        CHECK(message.toString() == lastResent.toString());
    }

    SECTION("sendNextExpectedMsgSeqNum")
    {
        object->setSendNextExpectedMsgSeqNum(true);
        object->setResponder(this);

        FIXT11::Logon logon = createT11Logon("ISLD", "TW", 1);
        logon.set(NextExpectedMsgSeqNum(1));
        object->next(logon, now);
        CHECK(2 == sentLogon.getField<NextExpectedMsgSeqNum>());

        object->next(createT11Heartbeat("ISLD", "TW", 2), now);
        FIX::Message heartbeat = createT11Heartbeat("TW", "ISLD", 2);
        object->send(heartbeat);

        object->next(createT1150NewOrderSingle("ISLD", "TW", 3), now);
        FIX::Message executionReport = createT1142ExecutionReport("TW", "ISLD", 3);
        object->send(executionReport);
        object->next(createT11Logout("ISLD", "TW", 4), now);

        logon = createT11Logon("ISLD", "TW", 10); // initiator pretends to have sent SeqNum 5-9 before
        logon.set(NextExpectedMsgSeqNum(1));      // initiator pretends to miss SeqNum 2 and 3
        object->next(logon, now);

        CHECK(6 == sentLogon.getField<NextExpectedMsgSeqNum>());
        CHECK(3 == lastResent.getHeader().getField<MsgSeqNum>().getValue()); // retransmitted ExecutionReport
        CHECK(2 == toSequenceReset);

        CHECK(0 ==
              toResendRequest); // no resend request for SeqNum 5-9, initiator is expected to start message recovery
        object->next(createT11SequenceReset("ISLD", "TW", 5, 11), now);
        CHECK(11 == object->getExpectedTargetNum());

        object->next(createT11Logout("ISLD", "TW", 11), now);
        CHECK(2 == toLogout);
        object->next(now);
        logon = createT11Logon("ISLD", "TW", 12);
        logon.set(NextExpectedMsgSeqNum(20)); // too high
        object->next(logon, now);
        CHECK(3 == toLogout);
        CHECK(1 == disconnected);
    }
}

TEST_CASE_METHOD(initiatorT11Fixture, "InitiatorT11TestCase")
{
    SECTION("initiatorSendNextExpectedMsgSeqNum")
    {
        object->setSendNextExpectedMsgSeqNum(true);
        object->setResponder(this);

        object->next(now);
        CHECK(1 == sentLogon.getField<NextExpectedMsgSeqNum>());

        FIXT11::Logon logon = createT11Logon("ISLD", "TW", 1);
        logon.set(NextExpectedMsgSeqNum(2));
        object->next(logon, now);

        FIX::Message heartbeat = createT11Heartbeat("TW", "ISLD", 2);
        object->send(heartbeat);
        object->next(createT11Heartbeat("ISLD", "TW", 2), now);

        FIX::Message newOrderSingle = createNewOrderSingle("TW", "ISLD", 3);
        object->send(newOrderSingle);
        object->next(createT11Heartbeat("ISLD", "TW", 3), now);
        object->next(createT11Logout("ISLD", "TW", 4), now);

        object->setResponder(this); // the re-logon's connection; the Logout's disconnect dropped the last (#290)
        object->next(now);
        CHECK(5 == sentLogon.getField<NextExpectedMsgSeqNum>());
        logon = createT11Logon("ISLD", "TW", 10); // acceptor pretends to have sent SeqNum 5-9 before
        logon.set(NextExpectedMsgSeqNum(2));      // acceptor pretends to miss SeqNum 2 and 3
        object->next(logon, now);

        CHECK(3 == lastResent.getHeader().getField<MsgSeqNum>().getValue()); // retransmitted NewOrderSingle
        CHECK(2 == toSequenceReset);

        CHECK(0 == toResendRequest); // no resend request for SeqNum 5-9, acceptor is expected to start message recovery
        object->next(createT11SequenceReset("ISLD", "TW", 5, 11), now);
        CHECK(11 == object->getExpectedTargetNum());

        object->next(createT11Logout("ISLD", "TW", 11), now);
        CHECK(2 == toLogout);
        object->setResponder(this);
        object->next(now);
        logon = createT11Logon("ISLD", "TW", 12);
        logon.set(NextExpectedMsgSeqNum(20)); // too high
        object->next(logon, now);
        CHECK(3 == toLogout);
        CHECK(3 == disconnected); // one per connection: both Logouts, then NextExpectedMsgSeqNum too high
    }
}

struct resetOnEndTimeFixture : public acceptorFixture
{
    using acceptorFixture::createSession;

    void createSession()
    {
        now.setCurrent();
        startTimeStamp = now;
        startTimeStamp.setMillisecond(0);

        endTimeStamp = startTimeStamp;

        startTime = UtcTimeOnly(startTimeStamp);
        endTime = UtcTimeOnly(endTimeStamp);
        endTime += 2;

        acceptorFixture::createSession(0);
    }
};

TEST_CASE_METHOD(resetOnEndTimeFixture, "resetOnEndTime")
{
    createSession();
    UtcTimeStamp timeStamp = startTimeStamp;
    object->next(createLogon("ISLD", "TW", 1), timeStamp);
    object->next(createHeartbeat("ISLD", "TW", 2), timeStamp);

    CHECK(1 == toLogon);
    CHECK(0 == disconnected);
    timeStamp += 1;
    object->next(timeStamp);
    CHECK(0 == disconnected);
    timeStamp += 2;
    object->next(timeStamp);
    CHECK(1 == disconnected);
    CHECK(1 == toLogout);
    CHECK(1 == object->getExpectedSenderNum());
    CHECK(1 == object->getExpectedTargetNum());
}

struct disconnectBeforeStartTimeFixture : public acceptorFixture
{
    disconnectBeforeStartTimeFixture()
    {
        now.setCurrent();
        startTime = now;
        startTime += 1;
        endTime = now;
        endTime += 4;

        acceptorFixture::createSession(0);
    }
};

TEST_CASE_METHOD(disconnectBeforeStartTimeFixture, "disconnectedBeforeStartTime")
{
    object->next(createLogon("ISLD", "TW", 1), now);
    CHECK(1 == disconnected);

    now += 2;
    object->next(createLogon("ISLD", "TW", 1), now);
    CHECK(1 == disconnected);
}

struct resetOnNewSessionFixture : public acceptorFixture
{
    resetOnNewSessionFixture()
    {
        now.setCurrent();
        startTime = now;
        startTime += -2;
        endTime = now;
        endTime += 2;

        acceptorFixture::createSession(0);
    }
};

TEST_CASE_METHOD(resetOnNewSessionFixture, "resetOnNewSession")
{
    now += 2;
    object->next(createLogon("ISLD", "TW", 1), now);
    CHECK(0 == disconnected);

    now += 3;
    object->next(now);
    CHECK(1 == disconnected);
}

struct logonAtLogonStartTimeFixture : public acceptorFixture
{
    logonAtLogonStartTimeFixture()
    {
        now.setCurrent();
        startTime = now;
        startTime.setMillisecond(0);

        endTime = now;
        endTime.setMillisecond(0);

        startTime += -10;
        endTime += 10;

        UtcTimeOnly logonStartTime(now);
        UtcTimeOnly logonEndTime(now);
        logonStartTime += 1;
        logonEndTime += 2;
        TimeRange logonTime(logonStartTime, logonEndTime);

        object->setLogonTime(logonTime);
    }
};

TEST_CASE_METHOD(logonAtLogonStartTimeFixture, "logonAtLogonStartTime")
{
    object->next(createLogon("ISLD", "TW", 1), now);
    object->next(createHeartbeat("ISLD", "TW", 2), now);
    object->next(now);

    CHECK(0 == toLogon);
    CHECK(0 == toLogout);

    now += 1;
    object->next(createLogon("ISLD", "TW", 1), now);
    object->next(createHeartbeat("ISLD", "TW", 2), now);
    object->next(now);
    CHECK(1 == toLogon);
    CHECK(0 == toLogout);

    now += 2;
    object->next(now);
    CHECK(1 == toLogon);
    CHECK(1 == toLogout);
}

struct initiatorCreatedBeforeStartTimeFixture : public TestCallback
{
    static const int HEARTBTINT = 30;
    static const int STARTTIMEFROMNOW = 2;
    static const int ENDTIMEFROMNOW = 4;

    int actuallySent;
    bool actuallySentLogon;
    Session *object;
    MemoryStoreFactory messageStoreFactory;

    initiatorCreatedBeforeStartTimeFixture() : actuallySent(0), actuallySentLogon(false)
    {
        now.setCurrent();
        startTime = now;
        startTime.setMillisecond(0);
        startTime += STARTTIMEFROMNOW;
        endTime = now;
        endTime.setMillisecond(0);
        endTime += ENDTIMEFROMNOW;
        TimeRange sessionTime(startTime, endTime);

        SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("MJKG"), TargetCompID("IZZY"));

        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX42"));
        object = new Session([this]() { return now; }, *this, messageStoreFactory, sessionID, provider, sessionTime,
                             HEARTBTINT, 0);
    }

    virtual ~initiatorCreatedBeforeStartTimeFixture()
    {
        if (object)
        {
            delete object;
        }
    }

    bool send(const std::string &s)
    {
        std::string::size_type p = s.find("\00135=A\001", 0);
        if (p != std::string::npos)
        {
            actuallySentLogon = true;
        }

        actuallySent++;
        return true;
    }
};

/**
 * Verifies bug fix: only a Logon should be sent at
 * StartTime, not Logout followed by Logon
 */
TEST_CASE_METHOD(initiatorCreatedBeforeStartTimeFixture, "initiatorLogonAtStartTime")
{
    now += STARTTIMEFROMNOW;

    CHECK(0 == toLogon);
    CHECK(0 == actuallySent);
    CHECK(!actuallySentLogon);

    object->setResponder(this);
    object->next(now);

    CHECK(1 == toLogon);
    CHECK(1 == actuallySent);
    CHECK(actuallySentLogon);
}

// Session with StartTime = EndTime = 00:00:00 disconnects every day at 00:00:00
TEST_CASE_METHOD(sessionFixture, "sessionPeriodicallyDisconnects")
{
    now = UtcTimeStamp(23, 59, 58, 2024, 3, 31);
    startTime = UtcTimeOnly(0, 0, 0);
    endTime = UtcTimeOnly(0, 0, 0);
    createSession(0);
    object->setCheckLatency(false);

    object->next(createLogon("ISLD", "TW", 1), now);
    CHECK(1 == toLogon);
    CHECK(0 == toLogout);

    now = UtcTimeStamp(23, 59, 59, 2024, 3, 31);
    object->next(createHeartbeat("ISLD", "TW", 2), now);
    CHECK(0 == toLogout);

    now = UtcTimeStamp(0, 0, 1, 2024, 4, 1);
    object->next(createHeartbeat("ISLD", "TW", 3), now);
    CHECK(1 == toLogout);
}

TEST_CASE_METHOD(sessionFixture, "sessionNonStop")
{
    now = UtcTimeStamp(23, 59, 58, 2024, 3, 31);
    startTime = UtcTimeOnly(0, 0, 0);
    endTime = UtcTimeOnly(0, 0, 0);
    createSession(0);
    object->setCheckLatency(false);
    object->setIsNonStopSession(true);

    object->next(createLogon("ISLD", "TW", 1), now);
    CHECK(1 == toLogon);
    CHECK(0 == toLogout);

    now = UtcTimeStamp(23, 59, 59, 2024, 3, 31);
    object->next(createHeartbeat("ISLD", "TW", 2), now);
    CHECK(0 == toLogout);

    now = UtcTimeStamp(0, 0, 1, 2024, 4, 1);
    object->next(createHeartbeat("ISLD", "TW", 3), now);
    CHECK(0 == toLogout);
}

TEST_CASE_METHOD(initiatorFIX40Fixture, "customFIX40_UnsupportedMessageType_ERReject")
{
    SessionID sessionID(BeginString("FIX.4.0"), SenderCompID("TW"), TargetCompID("ISLD"));
    TimeRange sessionTime(startTime, endTime, 0, 31);

    DataDictionaryProvider provider;
    provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX40"));
    DataDictionary dictionary = provider.getSessionDataDictionary(sessionID.getBeginString());

    std::shared_ptr<DataDictionary> pDataDictionary = std::make_shared<DataDictionary>(dictionary);
    pDataDictionary->addField(FIELD::RefMsgType);
    pDataDictionary->addFieldName(FIELD::RefMsgType, "RefMsgType");
    pDataDictionary->addMsgField(FIX::MsgType_Reject, FIELD::RefMsgType);

    provider.addTransportDataDictionary(sessionID.getBeginString(), pDataDictionary);

    delete object; // the fixture already created one; replacing it would leak
    object = new Session([this]() { return now; }, *this, factory, sessionID, provider, sessionTime, 1, 0);
    object->setResponder(this);

    FIX::Message sentLogon = createFIX40Logon("TW", "ISLD", 1);
    object->send(sentLogon);
    object->next(now);
    object->logon();

    FIX::Message receivedLogon = createFIX40Logon("ISLD", "TW", 1);
    object->next(receivedLogon, now);

    FIX::Message executionReport = createFIX40ExecutionReport("ISLD", "TW", 2);

    object->next(executionReport, now);
    CHECK(1 == toReject);
}

namespace
{
// Refuses, from onCreate, any session whose SenderCompID is REFUSED.
struct RefusingApplication : public NullApplication
{
    void onCreate(const SessionID &id) override
    {
        if (id.getSenderCompID().getValue() == "REFUSED")
        {
            throw std::runtime_error("refused by the application");
        }
    }
};
} // namespace

TEST_CASE("SessionRegistryTests")
{
    MemoryStoreFactory factory;
    DataDictionaryProvider provider;
    provider.addTransportDataDictionary(BeginString("FIX.4.2"), std::shared_ptr<DataDictionary>(new DataDictionary()));
    const TimeRange always{UtcTimeOnly(), UtcTimeOnly()};

    SECTION("aSessionWhoseOnCreateThrowsIsNotLeftRegistered")
    {
        // The constructor throws, so ~Session never runs: the session must not stay in the
        // registry, where the next lookup would return freed memory.
        RefusingApplication refusing;
        const SessionID id(BeginString("FIX.4.2"), SenderCompID("REFUSED"), TargetCompID("TW"));
        CHECK_THROWS(Session([] { return UtcTimeStamp::now(); }, refusing, factory, id, provider, always, 0, 0));
        CHECK(nullptr == Session::lookupSession(id));
        CHECK_FALSE(Session::doesSessionExist(id));

        NullApplication accepting;
        Session session([] { return UtcTimeStamp::now(); }, accepting, factory, id, provider, always, 0, 0);
        CHECK(&session == Session::lookupSession(id));
    }

    SECTION("anAcceptorThatFailsToBuildLeavesNoSessionsRegistered")
    {
        // The second session's onCreate throws after the first was created and registered. The
        // acceptor's constructor fails, so its destructor never runs: the first session must be
        // destroyed and unregistered here, or it stays registered and blocks the next attempt.
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=54399\nStartTime=00:00:00\n"
                  "EndTime=00:00:00\nUseDataDictionary=N\nBeginString=FIX.4.2\nTargetCompID=TW\n"
                  "[SESSION]\nSenderCompID=ACCEPTED\n[SESSION]\nSenderCompID=REFUSED\n";
        SessionSettings settings(config);
        const SessionID accepted(BeginString("FIX.4.2"), SenderCompID("ACCEPTED"), TargetCompID("TW"));

        RefusingApplication refusing;
        CHECK_THROWS(SocketAcceptor(refusing, factory, settings));
        CHECK(nullptr == Session::lookupSession(accepted));

        NullApplication accepting;
        SocketAcceptor acceptor(accepting, factory, settings);
        CHECK(nullptr != Session::lookupSession(accepted));
    }
}

namespace
{
// Counts what a session gives back, and deletes none of it.
struct CountingLogFactory : public LogFactory
{
    enum Kind
    {
        THROWS,
        RETURNS_NULL,
        MAKES_ONE
    };
    explicit CountingLogFactory(Kind kind) : kind(kind) {}

    Log *create() override { return nullptr; }
    Log *create(const SessionID &) override
    {
        if (kind == THROWS)
        {
            throw ConfigError("no log for this session");
        }
        return kind == RETURNS_NULL ? nullptr : &made;
    }
    void destroy(Log *log) override { ++(log == &made ? givenBack : wrong); }

    Kind kind;
    NullLog made;
    int givenBack = 0;
    int wrong = 0;
};
} // namespace

// A session gives its factory back the log the factory made for it, once, and no other pointer (#331).
TEST_CASE("SessionLogOwnershipTests")
{
    NullApplication application;
    MemoryStoreFactory stores;
    DataDictionaryProvider provider;
    provider.addTransportDataDictionary(BeginString("FIX.4.2"), std::shared_ptr<DataDictionary>(new DataDictionary()));
    const TimeRange always{UtcTimeOnly(), UtcTimeOnly()};
    const SessionID id(BeginString("FIX.4.2"), SenderCompID("LOGS"), TargetCompID("TW"));
    const auto now = [] { return UtcTimeStamp::now(); };

    SECTION("theFactoryThrows")
    {
        CountingLogFactory logs(CountingLogFactory::THROWS);
        CHECK_THROWS_AS(Session(now, application, stores, id, provider, always, 0, &logs), ConfigError);
        CHECK(logs.wrong == 0);
        CHECK(logs.givenBack == 0);
        CHECK(nullptr == Session::lookupSession(id));
    }
    SECTION("theFactoryReturnsNull")
    {
        CountingLogFactory logs(CountingLogFactory::RETURNS_NULL);
        {
            Session session(now, application, stores, id, provider, always, 0, &logs);
            session.getLog()->onEvent("a session without a log takes events");
        }
        CHECK(logs.wrong == 0);
        CHECK(logs.givenBack == 0);
    }
    SECTION("theLogIsGivenBackOnce")
    {
        CountingLogFactory logs(CountingLogFactory::MAKES_ONE);
        {
            Session session(now, application, stores, id, provider, always, 0, &logs);
            CHECK(logs.givenBack == 0);
        }
        CHECK(logs.wrong == 0);
        CHECK(logs.givenBack == 1);
    }
    SECTION("aLogMadeBeforeTheFailureIsGivenBack")
    {
        CountingLogFactory logs(CountingLogFactory::MAKES_ONE);
        RefusingApplication refusing;
        const SessionID refused(BeginString("FIX.4.2"), SenderCompID("REFUSED"), TargetCompID("TW"));
        CHECK_THROWS_AS(Session(now, refusing, stores, refused, provider, always, 0, &logs), std::runtime_error);
        CHECK(logs.wrong == 0);
        CHECK(logs.givenBack == 1);
    }
}

namespace
{
struct RecordingResponder : public Responder
{
    bool send(const std::string &message)
    {
        std::lock_guard<std::mutex> l(mutex);
        sent.push_back(message);
        return true;
    }
    void disconnect() {}

    std::vector<std::string> wire()
    {
        std::lock_guard<std::mutex> l(mutex);
        return sent;
    }

    std::mutex mutex;
    std::vector<std::string> sent;
};

// An application whose callbacks take a recursive lock of its own, as SynchronizedApplication
// does, and count their entries first, so a test can tell when another thread has reached one.
struct LockingApplication : public NullApplication
{
    void enter()
    {
        ++entered;
        std::lock_guard<std::recursive_mutex> l(lock);
    }
    void toAdmin(Message &, const SessionID &) { enter(); }
    void toApp(Message &message, const SessionID &) EXCEPT(DoNotSend)
    {
        toAppSawMsgSeqNum = message.getHeader().isSetField(FIELD::MsgSeqNum);
        enter();
    }
    void onLogout(const SessionID &) { enter(); }

    std::recursive_mutex lock;
    std::atomic<int> entered{0};
    std::atomic<bool> toAppSawMsgSeqNum{false};
};

// Ends the process if the scope it guards is still running after ten seconds: a deadlocked
// thread can be neither joined nor safely abandoned, so a deadlock must fail the run rather than
// hang it. The run stops there, without Catch2's summary and without the test cases after this
// one, so the message says so (#77).
struct DeadlockWatchdog
{
    explicit DeadlockWatchdog(const char *what)
        : thread(
              [this, what]
              {
                  std::unique_lock<std::mutex> l(mutex);
                  if (!finished.wait_for(l, std::chrono::seconds(10), [this] { return done; }))
                  {
                      std::fprintf(stderr,
                                   "deadlock: %s\nut stops here: a deadlocked thread cannot be joined, so the test "
                                   "cases after this one did not run and there is no summary\n",
                                   what);
                      std::fflush(nullptr);
                      std::_Exit(1);
                  }
              })
    {
    }
    ~DeadlockWatchdog()
    {
        {
            std::lock_guard<std::mutex> l(mutex);
            done = true;
        }
        finished.notify_one();
        thread.join();
    }

    std::mutex mutex;
    std::condition_variable finished;
    bool done = false;
    std::thread thread;
};

FIX42::NewOrderSingle newOrder()
{
    return FIX42::NewOrderSingle(ClOrdID("ID"), HandlInst('1'), Symbol("SYMBOL"), Side(Side_BUY), TransactTime::now(),
                                 OrdType(OrdType_MARKET));
}

std::string seqNumOf(const std::string &message)
{
    const std::string::size_type begin = message.find("\00134=") + 4;
    return message.substr(begin, message.find('\001', begin) - begin);
}
} // namespace

TEST_CASE("ApplicationLockOrderTests")
{
    // A thread runs an action that reaches a callback; once it has, this thread -- holding the
    // application's lock, which that callback is waiting for -- sends. Until #73 the Session held
    // its own lock across toApp, toAdmin, onLogout and the resend loop, so each thread waited for
    // the other.
    MemoryStoreFactory factory;
    DataDictionaryProvider provider;
    provider.addTransportDataDictionary(BeginString("FIX.4.2"), FIX::TestSettings::pathForSpec("FIX42"));
    // Midnight to midnight: a range starting at the current time would end with that second.
    const TimeRange always{UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0)};
    const SessionID id(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("LOCKORDER"));
    LockingApplication application;
    RecordingResponder responder;

    Session session([] { return UtcTimeStamp::now(); }, application, factory, id, provider, always, 0, 0);
    session.setIsNonStopSession(true);
    session.setResponder(&responder);
    session.next(createLogon("LOCKORDER", "TW", 1), UtcTimeStamp::now());
    REQUIRE(session.isLoggedOn());

    auto sendWhileACallbackWaits = [&](const char *what, auto action)
    {
        DeadlockWatchdog watchdog(what);
        std::unique_lock<std::recursive_mutex> held(application.lock);
        application.entered = 0;
        std::thread other(action);
        while (application.entered == 0)
        {
            std::this_thread::yield();
        }
        FIX42::NewOrderSingle order = newOrder();
        CHECK(session.send(order));
        held.unlock();
        other.join();
    };

    SECTION("toAppSeesNoSequenceNumberForANewMessage")
    {
        FIX42::NewOrderSingle order = newOrder();
        order.getHeader().setField(MsgSeqNum(99));
        CHECK(session.send(order));
        CHECK_FALSE(application.toAppSawMsgSeqNum);
        CHECK("2" == seqNumOf(responder.wire().back()));
    }

    SECTION("sendWhileToAppWaits")
    {
        sendWhileACallbackWaits("toApp",
                                [&]
                                {
                                    FIX42::NewOrderSingle order = newOrder();
                                    session.send(order);
                                });
        const std::vector<std::string> wire = responder.wire();
        REQUIRE(3 == wire.size());
        CHECK("2" == seqNumOf(wire[1]));
        CHECK("3" == seqNumOf(wire[2]));
    }

    SECTION("sendWhileToAdminWaits")
    {
        sendWhileACallbackWaits("toAdmin",
                                [&]
                                {
                                    FIX42::Heartbeat heartbeat;
                                    session.send(heartbeat);
                                });
        CHECK(3 == responder.wire().size());
    }

    SECTION("sendWhileOnLogoutWaits")
    {
        sendWhileACallbackWaits("onLogout", [&] { session.disconnect(); });
        CHECK_FALSE(session.isLoggedOn());
    }

    SECTION("sendWhileAResentMessageWaits")
    {
        for (int i = 0; i < 2; ++i)
        {
            FIX42::NewOrderSingle order = newOrder();
            CHECK(session.send(order));
        }
        sendWhileACallbackWaits(
            "resend", [&] { session.next(createResendRequest("LOCKORDER", "TW", 2, 2, 3), UtcTimeStamp::now()); });

        // The message sent during the retransmission precedes it rather than splitting it.
        const std::vector<std::string> wire = responder.wire();
        REQUIRE(6 == wire.size());
        CHECK("4" == seqNumOf(wire[3]));
        CHECK("2" == seqNumOf(wire[4]));
        CHECK("3" == seqNumOf(wire[5]));
        CHECK(std::string::npos != wire[4].find("\00143=Y\001"));
    }

    SECTION("sendWhileSetResponderResetsTheSession")
    {
        // A connection attaching once the session window has passed resets the session first,
        // which sends a Logout through toAdmin. Until #73 setResponder did that under the
        // session's lock.
        const UtcTimeStamp created(10, 0, 0, 5, 10, 2026);
        const UtcTimeStamp nextDay(10, 0, 0, 6, 10, 2026);
        std::atomic<bool> windowPassed{false};
        const TimeRange daily{UtcTimeOnly(0, 0, 0), UtcTimeOnly(23, 0, 0)};
        const SessionID windowId(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("WINDOW"));
        Session windowSession([&] { return windowPassed ? nextDay : created; }, application, factory, windowId,
                              provider, daily, 0, 0);
        RecordingResponder windowResponder;
        windowPassed = true;

        DeadlockWatchdog watchdog("setResponder");
        std::unique_lock<std::recursive_mutex> held(application.lock);
        application.entered = 0;
        std::thread other([&] { windowSession.setResponder(&windowResponder); });
        while (application.entered == 0)
        {
            std::this_thread::yield();
        }
        FIX42::NewOrderSingle order = newOrder();
        CHECK(windowSession.send(order));
        held.unlock();
        other.join();
    }

    SECTION("synchronizedApplicationSendsFromItsOwnLock")
    {
        // The deadlock #45 reported, with the class it deprecated. Whether the other thread has
        // reached the lock yet cannot be observed through SynchronizedApplication, so the pause
        // only makes the old deadlock likely; the sections above are the deterministic ones.
        session.disconnect();
        NullApplication inner;
        SynchronizedApplication synchronized(inner);
        const SessionID syncId(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("SYNCHRONIZED"));
        Session syncSession([] { return UtcTimeStamp::now(); }, synchronized, factory, syncId, provider, always, 0, 0);
        syncSession.setIsNonStopSession(true);
        RecordingResponder syncResponder;
        syncSession.setResponder(&syncResponder);
        syncSession.next(createLogon("SYNCHRONIZED", "TW", 1), UtcTimeStamp::now());
        REQUIRE(syncSession.isLoggedOn());

        DeadlockWatchdog watchdog("SynchronizedApplication");
        synchronized.m_mutex.lock();
        std::thread other(
            [&]
            {
                FIX42::NewOrderSingle order = newOrder();
                syncSession.send(order);
            });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        FIX42::NewOrderSingle order = newOrder();
        CHECK(syncSession.send(order));
        synchronized.m_mutex.unlock();
        other.join();
        CHECK(3 == syncResponder.wire().size());
    }
}

// A session takes nothing but a Logon until its counterparty has logged on (GHSA-w37h-r2j4-pv92).
TEST_CASE_METHOD(acceptorFixture, "NothingIsTakenBeforeTheLogonTests")
{
    // What was sent was refused: the connection was closed, nothing reached the application or the counterparty, and
    // no number moved, so that the counterparty can log on.
    const auto refused = [this]()
    {
        CHECK(1 == disconnected);
        CHECK(0 == fromApplication);
        CHECK(0 == fromHeartbeat + fromTestRequest + fromLogout + fromReject + fromSequenceReset);
        CHECK(lastSent.empty());
        CHECK(1 == object->getExpectedSenderNum());
        CHECK(1 == object->getExpectedTargetNum());
        CHECK(!object->receivedLogon());

        refuseLogonsByTagValue = false;
        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 1), now);
        CHECK(object->isLoggedOn());
    };

    SECTION("aHeartbeat")
    {
        object->next(createHeartbeat("ISLD", "TW", 1), now);
        refused();
    }
    SECTION("aTestRequest")
    {
        object->next(createTestRequest("ISLD", "TW", 1, "ID"), now);
        refused();
    }
    SECTION("aResendRequest")
    {
        object->next(createResendRequest("ISLD", "TW", 1, 1, 0), now);
        refused();
    }
    SECTION("aReject")
    {
        object->next(createReject("ISLD", "TW", 1, 1), now);
        refused();
    }
    SECTION("aSequenceReset")
    {
        object->next(createSequenceReset("ISLD", "TW", 1, 1000), now);
        refused();
    }
    SECTION("aSequenceResetBelowTheExpectedNumber")
    {
        // The Reject it drew was refused by an exception that nothing caught, which ended the process.
        CHECK_NOTHROW(object->next(createSequenceReset("ISLD", "TW", 1, 0), now));
        refused();
    }
    SECTION("aGapFill")
    {
        FIX42::SequenceReset gapFill = createSequenceReset("ISLD", "TW", 1, 1000);
        gapFill.set(GapFillFlag(true));
        object->next(gapFill, now);
        refused();
    }
    SECTION("aLogout")
    {
        object->next(createLogout("ISLD", "TW", 1), now);
        refused();
    }
    SECTION("anOrder")
    {
        object->next(createNewOrderSingle("ISLD", "TW", 1), now);
        refused();
    }
    SECTION("anInvalidOrder")
    {
        FIX42::NewOrderSingle order = createNewOrderSingle("ISLD", "TW", 1);
        order.setField(FIELD::Text, "");
        object->next(order, now);
        refused();
    }
    SECTION("aMessageInAnotherBeginString")
    {
        FIX42::Heartbeat heartbeat = createHeartbeat("ISLD", "TW", 1);
        heartbeat.getHeader().setField(BeginString(BeginString_FIX44));
        object->next(heartbeat, now);
        refused();
    }
    SECTION("aLogonInAnotherBeginString")
    {
        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        logon.getHeader().setField(BeginString(BeginString_FIX44));
        object->next(logon, now);
        refused();
    }
    SECTION("aLogonThatFailsValidation")
    {
        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        logon.setField(FIELD::Text, "");
        object->next(logon, now);
        refused();
    }
    SECTION("aLogonWithAResetThatTheApplicationRefusesByTagValue")
    {
        refuseLogonsByTagValue = true;
        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        logon.set(ResetSeqNumFlag(true));
        object->next(logon, now);
        refused();
    }
}

// The same for an initiator, whose own Logon awaits its answer: only a Logout or a Reject may come before the
// counterparty's Logon.
TEST_CASE_METHOD(sessionFixture, "NothingButARefusalIsTakenBeforeTheLogonsAnswerTests")
{
    createSession(1);
    object->next(now);
    REQUIRE(object->sentLogon());
    REQUIRE(1 == toLogon);

    SECTION("aSequenceReset")
    {
        object->next(createSequenceReset("ISLD", "TW", 1, 1000), now);
        CHECK(0 == fromSequenceReset);
        CHECK(1 == disconnected);
        CHECK(1 == object->getExpectedTargetNum());
    }
    SECTION("aSequenceResetBelowTheExpectedNumber")
    {
        CHECK_NOTHROW(object->next(createSequenceReset("ISLD", "TW", 1, 0), now));
        CHECK(0 == fromSequenceReset);
        CHECK(1 == disconnected);
        CHECK(1 == object->getExpectedTargetNum());
    }
    SECTION("anOrder")
    {
        object->next(createNewOrderSingle("ISLD", "TW", 1), now);
        CHECK(0 == fromApplication);
        CHECK(1 == disconnected);
        CHECK(1 == object->getExpectedTargetNum());
    }
    SECTION("aMessageInAnotherBeginStringAndAnOrder")
    {
        FIX42::Heartbeat heartbeat = createHeartbeat("ISLD", "TW", 1);
        heartbeat.getHeader().setField(BeginString(BeginString_FIX44));
        object->next(heartbeat, now);
        CHECK(1 == disconnected);
        CHECK(0 == toLogout);
        object->next(createNewOrderSingle("ISLD", "TW", 2), now);
        CHECK(0 == fromApplication);
        CHECK(1 == object->getExpectedTargetNum());
    }
    SECTION("aRejectOfTheLogon")
    {
        object->next(createReject("ISLD", "TW", 1, 1), now);
        CHECK(1 == fromReject);
        CHECK(0 == disconnected);
        CHECK(2 == object->getExpectedTargetNum());
    }
    SECTION("aLogout")
    {
        object->next(createLogout("ISLD", "TW", 1), now);
        CHECK(1 == fromLogout);
        CHECK(1 == disconnected);
        CHECK(2 == object->getExpectedTargetNum());
    }
}

// What these settings do, not only that they read back (#131).
namespace
{
// An application that does something to its session, once, in the callback for one message of one type.
struct meddlingFixture : public acceptorFixture
{
    void meddle(const std::string &where, const FIX::Message &message)
    {
        const std::string here = where + " " + message.getHeader().getField(FIELD::MsgType);
        if (meddling && here == place)
        {
            std::exchange(meddling, nullptr)(*object);
        }
    }

    void toAdmin(FIX::Message &message, const SessionID &sessionID) override
    {
        TestCallback::toAdmin(message, sessionID);
        meddle("toAdmin", message);
    }
    void toApp(FIX::Message &message, const SessionID &sessionID) EXCEPT(DoNotSend) override
    {
        TestCallback::toApp(message, sessionID);
        meddle("toApp", message);
    }
    void fromAdmin(const FIX::Message &message, const SessionID &sessionID)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
    {
        TestCallback::fromAdmin(message, sessionID);
        meddle("fromAdmin", message);
    }
    void fromApp(const FIX::Message &message, const SessionID &sessionID)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType) override
    {
        meddle("fromApp", message);
        TestCallback::fromApp(message, sessionID); // which refuses an ExecutionReport
    }

    std::string place; // the callback and the message's type
    void (*meddling)(Session &) = nullptr;
};
} // namespace

TEST_CASE_METHOD(meddlingFixture, "ReceivedMessagesAreCountedByTheirNumberTests")
{
    createSession(0);
    object->next(createLogon("ISLD", "TW", 1), now);
    REQUIRE(object->getExpectedTargetNum() == 2);

    // 2 to 4 are missing when 5 comes, or 1 comes a second time. Neither is 2, whatever it is (#384).
    SECTION("aMessageThatIsNotTheOneExpected")
    {
        for (const int number : {1, 5})
        {
            FIX42::NewOrderSingle nobodys = createNewOrderSingle("ISLD", "TW", number);
            nobodys.getHeader().removeField(FIELD::SenderCompID);
            FIX42::NewOrderSingle ofAnotherVersion = createNewOrderSingle("ISLD", "TW", number);
            ofAnotherVersion.getHeader().setField(BeginString("FIX.4.1"));
            for (const FIX::Message &message :
                 {FIX::Message(createLogout("ISLD", "TW", number)), FIX::Message(createReject("ISLD", "TW", number, 1)),
                  FIX::Message(nobodys), FIX::Message(ofAnotherVersion)})
            {
                INFO(message.toString());
                createSession(0);
                object->next(createLogon("ISLD", "TW", 1), now);
                object->next(message, now);
                CHECK(object->getExpectedTargetNum() == 2);
            }
        }
    }

    SECTION("theNextLogonAsksForWhatWasMissingAtTheLogout")
    {
        object->next(createLogout("ISLD", "TW", 5), now);
        CHECK(fromLogout == 1);
        CHECK(disconnected == 1);

        object->setResponder(this);
        object->next(createLogon("ISLD", "TW", 6), now);
        REQUIRE(toResendRequest == 1);
        CHECK(sentResendRequest.getField(FIELD::BeginSeqNo) == "2");
    }

    SECTION("theResendBringsWhatWasMissingAtAReject")
    {
        object->next(createReject("ISLD", "TW", 5, 1), now);
        CHECK(fromReject == 1);
        object->next(createHeartbeat("ISLD", "TW", 6), now);
        REQUIRE(toResendRequest == 1);
        CHECK(sentResendRequest.getField(FIELD::BeginSeqNo) == "2");
        for (const int number : {2, 3, 4})
        {
            FIX42::NewOrderSingle resent = createNewOrderSingle("ISLD", "TW", number);
            resent.getHeader().setField(PossDupFlag(true));
            resent.getHeader().setField(OrigSendingTime(now));
            object->next(resent, now);
        }
        CHECK(fromApplication == 3);
        CHECK(object->getExpectedTargetNum() == 5);
    }

    // The message belongs to the numbers from before the reset. Counted after it, it had the session refuse the
    // counterparty's next Logon, 1 (#381).
    SECTION("aMessageInWhoseCallbackTheSessionIsReset")
    {
        FIX42::NewOrderSingle order = createNewOrderSingle("TW", "ISLD", 0);
        FIX42::SequenceReset gapFill = createSequenceReset("ISLD", "TW", 2, 50);
        gapFill.set(GapFillFlag(true));
        const struct
        {
            const char *place;
            FIX::Message message;
        } cases[] = {{"fromApp D", createNewOrderSingle("ISLD", "TW", 2)},
                     {"fromApp 8", createExecutionReport("ISLD", "TW", 2)},
                     {"fromAdmin 0", createHeartbeat("ISLD", "TW", 2)},
                     {"fromAdmin 1", createTestRequest("ISLD", "TW", 2, "HELLO")},
                     {"toAdmin 0", createTestRequest("ISLD", "TW", 2, "HELLO")},
                     {"fromAdmin 2", createResendRequest("ISLD", "TW", 2, 2, 0)},
                     {"toApp D", createResendRequest("ISLD", "TW", 2, 2, 0)},
                     {"fromAdmin 3", createReject("ISLD", "TW", 2, 1)},
                     {"fromAdmin 4", createSequenceReset("ISLD", "TW", 2, 50)},
                     {"fromAdmin 4", gapFill},
                     {"fromAdmin 5", createLogout("ISLD", "TW", 2)},
                     {"toAdmin 5", createLogout("ISLD", "TW", 2)}};
        for (const auto &one : cases)
        {
            for (const bool byDisconnect : {true, false})
            {
                INFO(one.place << (byDisconnect ? ", disconnect() with ResetOnDisconnect=Y" : ", reset()"));
                createSession(0);
                object->setResetOnDisconnect(byDisconnect);
                object->next(createLogon("ISLD", "TW", 1), now);
                object->send(order); // something to resend
                place = one.place;
                meddling = byDisconnect ? [](Session &session) { session.disconnect(); } : [](Session &session)
                { session.reset(); };
                object->next(one.message, now);
                CHECK(meddling == nullptr);
                CHECK(object->getExpectedTargetNum() == 1);
            }
        }
    }

    SECTION("aNumberThatTheApplicationSetsInACallback")
    {
        place = "fromApp D";
        meddling = [](Session &session) { session.setNextTargetMsgSeqNum(10); };
        object->next(createNewOrderSingle("ISLD", "TW", 2), now);
        CHECK(object->getExpectedTargetNum() == 10);
    }
}

TEST_CASE_METHOD(acceptorFixture, "SessionSettingBehaviourTests")
{
    object->next(createLogon("ISLD", "TW", 1), now);
    REQUIRE(object->isLoggedOn());

    SECTION("resetOnLogoutResetsBothSequenceNumbers")
    {
        object->setResetOnLogout(true);
        object->next(createHeartbeat("ISLD", "TW", 2), now);
        object->next(createLogout("ISLD", "TW", 3), now);
        CHECK(1 == object->getExpectedSenderNum());
        CHECK(1 == object->getExpectedTargetNum());
    }

    SECTION("withoutResetOnLogoutTheNumbersCarryOn")
    {
        object->setResetOnLogout(false);
        object->next(createHeartbeat("ISLD", "TW", 2), now);
        object->next(createLogout("ISLD", "TW", 3), now);
        CHECK(4 == object->getExpectedTargetNum());
        CHECK(1 < object->getExpectedSenderNum());
    }

    SECTION("aSecondGapSendsNoSecondResendRequestByDefault")
    {
        object->setSendRedundantResendRequests(false);
        object->next(createHeartbeat("ISLD", "TW", 5), now);
        CHECK(1 == toResendRequest);
        object->next(createHeartbeat("ISLD", "TW", 6), now);
        CHECK(1 == toResendRequest);
    }

    SECTION("sendRedundantResendRequestsSendsOnePerGap")
    {
        object->setSendRedundantResendRequests(true);
        object->next(createHeartbeat("ISLD", "TW", 5), now);
        CHECK(1 == toResendRequest);
        object->next(createHeartbeat("ISLD", "TW", 6), now);
        CHECK(2 == toResendRequest);
    }

    SECTION("aMessageFromTheWrongCompIDIsRefused")
    {
        object->setCheckCompId(true);
        object->next(createHeartbeat("NOTISLD", "TW", 2), now);
        CHECK(0 == fromHeartbeat);
        CHECK(1 == toReject);
    }

    SECTION("checkCompIDOffAcceptsTheWrongCompID")
    {
        object->setCheckCompId(false);
        object->next(createHeartbeat("NOTISLD", "TW", 2), now);
        CHECK(1 == fromHeartbeat);
        CHECK(0 == toReject);
        CHECK(3 == object->getExpectedTargetNum());
    }
}

namespace
{
// A Responder that only counts what it is given, from any thread.
struct CountingResponder : public Responder
{
    bool send(const std::string &) override
    {
        ++sent;
        return true;
    }
    void disconnect() override {}
    std::atomic<int> sent{0};
};
} // namespace

// Each pair of operations here runs on two threads, as the HTTP admin server's
// thread and a transport's do, so that CI's TSan job reports a race if the
// lock or atomic that orders them is removed (#131).
TEST_CASE_METHOD(acceptorFixture, "SessionConcurrencyTests")
{
    object->next(createLogon("ISLD", "TW", 1), now);
    REQUIRE(object->isLoggedOn());

    SECTION("sendWhileTheResponderIsReplaced")
    {
        CountingResponder first, second;
        object->setResponder(&first);
        // The replacer swaps until every send is done, so each send overlaps a swap and goes to first
        // or second. A fixed count of swaps could all finish before the first send, leaving both at 0.
        std::atomic<bool> sending{true};
        std::thread replacer(
            [&]
            {
                for (int i = 0; sending.load(); ++i)
                {
                    object->setResponder(i % 2 ? static_cast<Responder *>(&first) : &second);
                }
            });
        for (int i = 0; i < 2000; ++i)
        {
            FIX::Message heartbeat = createHeartbeat("TW", "ISLD", 0);
            object->send(heartbeat);
        }
        sending = false;
        replacer.join();
        object->setResponder(this);
        CHECK(first.sent + second.sent == 2000);
    }

    SECTION("settingsAndStateChangedWhileTheSessionWorks")
    {
        std::atomic<bool> done{false};
        std::thread admin(
            [&]
            {
                for (int i = 0; !done; ++i)
                {
                    object->setCheckLatency(i % 2 == 0);
                    object->setMaxLatency(120 + i % 2);
                    object->setResetOnLogout(false);
                    object->setSendRedundantResendRequests(i % 2 == 0);
                    (void)object->isEnabled();
                    (void)object->isLoggedOn();
                    (void)object->sentLogout();
                }
            });
        for (int i = 0; i < 2000; ++i)
        {
            object->next(now);
            object->next(createHeartbeat("ISLD", "TW", 2 + i), now);
        }
        done = true;
        admin.join();
        CHECK(object->isLoggedOn());
    }
}

// The registry is read -- getSessions, lookupSession -- on transport threads
// while sessions are created and destroyed on others (#131).
TEST_CASE_METHOD(sessionFixture, "SessionRegistryConcurrencyTests")
{
    std::atomic<bool> done{false};
    std::thread reader(
        [&]
        {
            while (!done)
            {
                for (const SessionID &id : Session::getSessions())
                {
                    (void)Session::lookupSession(id);
                }
                (void)Session::numSessions();
            }
        });
    for (int i = 0; i < 300; ++i)
    {
        createSession(0);
    }
    done = true;
    reader.join();
    CHECK(object != nullptr);
}

namespace
{
// Keeps every event a session logs.
class EventLog : public NullLog
{
public:
    explicit EventLog(std::vector<std::string> &events) : m_events(events) {}
    void onEvent(const std::string &event) override { m_events.push_back(event); }

private:
    std::vector<std::string> &m_events;
};

class EventLogFactory : public LogFactory
{
public:
    Log *create() override { return new NullLog; }
    Log *create(const SessionID &) override { return new EventLog(events); }
    void destroy(Log *log) override { delete log; }

    std::vector<std::string>::const_iterator find(const std::string &event,
                                                  std::vector<std::string>::const_iterator from) const
    {
        return std::find(from, events.cend(), event);
    }
    bool logged(const std::string &event) const { return find(event, events.cbegin()) != events.cend(); }

    std::vector<std::string> events;
};

// Gives every store one creation time, as a store kept from an earlier run has.
class DatedStoreFactory : public MessageStoreFactory
{
public:
    explicit DatedStoreFactory(const UtcTimeStamp &created) : m_created(created) {}
    MessageStore *create(const UtcTimeStamp &, const SessionID &) override { return new MemoryStore(m_created); }
    void destroy(MessageStore *store) override { delete store; }

private:
    UtcTimeStamp m_created;
};

struct DiscardingResponder : public Responder
{
    bool send(const std::string &) override { return true; }
    void disconnect() override {}
};
} // namespace

// A session that resets for its session time says why first. reset() logs at most "Disconnecting", so a wrong
// schedule looked like a dropped connection, and a message dropped at the boundary left no trace (#188).
TEST_CASE("SessionTimeResetTestCase")
{
    const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("PERIOD"));
    DataDictionaryProvider provider;
    provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX42"));
    const TimeRange daily(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
    const TimeRange daytime(UtcTimeOnly(8, 0, 0), UtcTimeOnly(17, 0, 0));

    NullApplication application;
    MemoryStoreFactory stores;
    EventLogFactory logs;
    DiscardingResponder responder;
    UtcTimeStamp now(23, 59, 50, 10, 11, 2026);
    auto const timestamper = [&now]() { return now; };

    SECTION("the timer, at a new session period")
    {
        Session session(timestamper, application, stores, sessionID, provider, daily, 0, &logs);
        session.setResponder(&responder);
        now = UtcTimeStamp(0, 0, 1, 11, 11, 2026);
        session.next(now);

        const auto reset =
            logs.find("New session period: resetting the store created 20261110-23:59:50", logs.events.cbegin());
        CHECK(reset != logs.events.cend());
        CHECK(logs.find("Disconnecting", reset) != logs.events.cend());
    }

    SECTION("a message, at a new session period")
    {
        Session session(timestamper, application, stores, sessionID, provider, daily, 0, &logs);
        session.setResponder(&responder);
        now = UtcTimeStamp(0, 0, 1, 11, 11, 2026);
        session.next(createHeartbeat("PERIOD", "TW", 1), now);

        CHECK(logs.logged("New session period: resetting the store created 20261110-23:59:50; the message received "
                          "is dropped"));
    }

    SECTION("a connection, at a new session period")
    {
        Session session(timestamper, application, stores, sessionID, provider, daily, 0, &logs);
        now = UtcTimeStamp(0, 0, 1, 11, 11, 2026);
        session.setResponder(&responder);

        CHECK(logs.logged("New session period: resetting the store created 20261110-23:59:50"));
    }

    SECTION("the timer, after the session time ends")
    {
        now = UtcTimeStamp(12, 0, 0, 10, 11, 2026);
        Session session(timestamper, application, stores, sessionID, provider, daytime, 0, &logs);
        session.setResponder(&responder);
        now = UtcTimeStamp(17, 0, 1, 10, 11, 2026);
        session.next(now);

        CHECK(logs.logged("Not in session time: resetting the store created 20261110-12:00:00"));
    }

    SECTION("creation, with a store from an earlier period")
    {
        DatedStoreFactory earlier(UtcTimeStamp(12, 0, 0, 9, 11, 2026));
        now = UtcTimeStamp(12, 0, 0, 10, 11, 2026);
        Session session(timestamper, application, earlier, sessionID, provider, daily, 0, &logs);

        CHECK(logs.logged("New session period: resetting the store created 20261109-12:00:00"));
    }

    SECTION("nothing, within the period")
    {
        Session session(timestamper, application, stores, sessionID, provider, daily, 0, &logs);
        session.setResponder(&responder);
        now = UtcTimeStamp(23, 59, 59, 10, 11, 2026);
        session.next(now);
        session.next(createHeartbeat("PERIOD", "TW", 1), now);

        for (const std::string &event : logs.events)
        {
            CHECK(event.rfind("New session period", 0) != 0);
            CHECK(event.rfind("Not in session time", 0) != 0);
        }
    }
}

namespace
{
// A session without a data dictionary, as with UseDataDictionary=N: nothing has checked a message's values before the
// session reads them.
struct noDictionaryFixture : public TestCallback
{
    void createSession(int heartBtInt, const DataDictionaryProvider &provider = DataDictionaryProvider())
    {
        const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
        object.reset();
        object.reset(new Session([this]() { return now; }, *this, factory, sessionID, provider,
                                 TimeRange(startTime, endTime, -1, -1), heartBtInt, 0));
        object->setResponder(this);
        toLogon = toHeartbeat = disconnected = consulted = 0;
    }

    void fromAdmin(const FIX::Message &message, const SessionID &sessionID)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon)
    {
        ++consulted;
        TestCallback::fromAdmin(message, sessionID);
    }

    /// The counterparty's Logon with text as the value of field, or without that field if there is no text.
    FIX42::Logon logonWith(int field, const char *text, bool reset)
    {
        FIX42::Logon logon = createLogon("ISLD", "TW", 1);
        if (text)
        {
            logon.setField(field, text);
        }
        else
        {
            logon.removeField(field);
        }
        if (reset)
        {
            logon.setField(ResetSeqNumFlag(true));
        }
        return logon;
    }

    std::unique_ptr<Session> object;
    int consulted = 0; // how often the application was asked about an admin message
};
} // namespace

TEST_CASE_METHOD(noDictionaryFixture, "LogonWithoutDictionaryTests")
{
    struct
    {
        int field;
        const char *text;
    } const unusable[] = {{FIELD::HeartBtInt, "-1"},
                          {FIELD::HeartBtInt, "abc"},
                          {FIELD::HeartBtInt, "2147483648"},
                          {FIELD::HeartBtInt, "1.5"},
                          {FIELD::HeartBtInt, ""},
                          {FIELD::HeartBtInt, nullptr},
                          {FIELD::NextExpectedMsgSeqNum, "abc"},
                          {FIELD::NextExpectedMsgSeqNum, "-1"},
                          {FIELD::NextExpectedMsgSeqNum, ""}};

    SECTION("anAcceptorRefusesALogonItCannotUse")
    {
        for (const auto &[field, text] : unusable)
        {
            for (const bool reset : {false, true})
            {
                INFO("field " << field << (text ? std::string(" = ") + text : " is missing") << ", reset " << reset);
                createSession(0);
                object->setNextSenderMsgSeqNum(5);
                object->setNextTargetMsgSeqNum(reset ? 7 : 1);

                CHECK_NOTHROW(object->next(logonWith(field, text, reset), now));
                CHECK(disconnected == 1);
                CHECK(consulted == 0);
                CHECK(toLogon == 0);
                CHECK(!object->receivedLogon());
                CHECK(object->getExpectedSenderNum() == 5);
                CHECK(object->getExpectedTargetNum() == (reset ? 7u : 1u));
                now += 1;
                CHECK_NOTHROW(object->next(now));

                // The next connection's Logon can be used.
                object->setResponder(this);
                object->next(logonWith(FIELD::HeartBtInt, "30", reset), now);
                CHECK(object->isLoggedOn());
                CHECK(disconnected == 1);
            }
        }
    }

    SECTION("anInitiatorRefusesAnUnaskedResetItCannotUse")
    {
        for (const auto &[field, text] : unusable)
        {
            INFO("field " << field << (text ? std::string(" = ") + text : " is missing"));
            createSession(30);
            object->next(now);
            CHECK(toLogon == 1);

            CHECK_NOTHROW(object->next(logonWith(field, text, true), now));
            CHECK(disconnected == 1);
            CHECK(consulted == 0);
            CHECK(!object->receivedLogon());
            CHECK(object->getExpectedSenderNum() == 2);
            now += 1;
            CHECK_NOTHROW(object->next(now));

            // It kept its own interval: the next connection stays logged on (#361).
            object->setResponder(this);
            object->next(now);
            object->next(logonWith(FIELD::HeartBtInt, "30", false), now);
            CHECK(object->isLoggedOn());
            CHECK(disconnected == 1);
        }
    }

    SECTION("anAcceptorTakesZeroForNoHeartbeats")
    {
        createSession(0);
        object->next(logonWith(FIELD::HeartBtInt, "0", false), now);
        now += 1;
        object->next(now);
        CHECK(object->isLoggedOn());
        CHECK(toHeartbeat == 0);
    }

    SECTION("aLogonThatLacksAFieldEndsALiveSessionsConnectionToo")
    {
        createSession(0);
        object->next(logonWith(FIELD::HeartBtInt, "30", false), now);
        REQUIRE(object->isLoggedOn());
        FIX42::Logon second = logonWith(FIELD::HeartBtInt, nullptr, false);
        second.getHeader().setField(MsgSeqNum(2));
        object->next(second, now);
        CHECK(disconnected == 1);
        CHECK(!object->isLoggedOn());
    }

    SECTION("anInitiatorKeepsItsOwnIntervalWhateverAPlainAnswerSays")
    {
        createSession(30);
        object->next(now);
        object->next(logonWith(FIELD::HeartBtInt, "abc", false), now);
        CHECK(object->isLoggedOn());
        CHECK(disconnected == 0);
        now += 29;
        object->next(now);
        CHECK(toHeartbeat == 0);
        now += 1;
        object->next(now);
        CHECK(toHeartbeat == 1);
    }

    // A Logon that resets the sequence numbers unasked sets the interval of its own connection only. An initiator that
    // kept a 0 had no heartbeats until its program was started again (#404).
    SECTION("anInitiatorStatesItsOwnIntervalOnEachConnection")
    {
        struct
        {
            const char *theirs;
            int seconds; // after them the session has sent this many heartbeats
            int heartbeats;
        } const resets[] = {{"0", 31, 0}, {"10", 11, 1}, {"60", 31, 0}};
        for (const auto &[theirs, seconds, heartbeats] : resets)
        {
            INFO("the counterparty resets with " << theirs);
            now = startTimeStamp;
            createSession(30);
            object->next(now);
            CHECK(sentLogon.getField(FIELD::HeartBtInt) == "30");
            object->next(logonWith(FIELD::HeartBtInt, theirs, true), now);
            CHECK(sentLogon.getField(FIELD::HeartBtInt) == theirs);
            now += seconds;
            object->next(now);
            CHECK(object->isLoggedOn());
            CHECK(toHeartbeat == heartbeats);

            object->disconnect();
            object->setResponder(this);
            toHeartbeat = 0;
            object->next(now);
            CHECK(sentLogon.getField(FIELD::HeartBtInt) == "30");
            FIX42::Logon answer = logonWith(FIELD::HeartBtInt, "30", false);
            answer.getHeader().setField(MsgSeqNum(2));
            object->next(answer, now);
            now += 29;
            object->next(now);
            CHECK(object->isLoggedOn());
            CHECK(toHeartbeat == 0);
            now += 1;
            object->next(now);
            CHECK(toHeartbeat == 1);
        }
    }

    SECTION("anAcceptorTakesTheIntervalAsANumber")
    {
        createSession(0);
        object->next(logonWith(FIELD::HeartBtInt, "0030", false), now);
        CHECK(object->isLoggedOn());
        now += 29;
        object->next(now);
        CHECK(toHeartbeat == 0);
        now += 1;
        object->next(now);
        CHECK(toHeartbeat == 1);
    }

    SECTION("aGroupsCountIsReadAsANumberWhateverADictionaryCallsIt")
    {
        std::ifstream file(FIX::TestSettings::pathForSpec("FIX42"));
        const std::string shipped((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        const std::string count = "name='NoMsgTypes' type='";
        const std::string::size_type type = shipped.find(count) + count.size();
        for (const std::string other : {"INT", "STRING", "NOTYPE"})
        {
            INFO("NoMsgTypes is " << other);
            std::stringstream spec(shipped.substr(0, type) + other + shipped.substr(shipped.find("'", type)));
            DataDictionaryProvider provider;
            provider.addTransportDataDictionary(BeginString("FIX.4.2"), std::make_shared<DataDictionary>(spec));
            createSession(0, provider);

            CHECK_NOTHROW(object->next(logonWith(FIELD::NoMsgTypes, "abc", false), now));
            CHECK(disconnected == 1);
            CHECK(consulted == 0);
            CHECK(!object->receivedLogon());
        }
    }
}

namespace
{
// A FIX.4.2 session with PreserveMessageFieldsOrder=Y, logged on, whose application refuses every order.
struct PreservedOrder : public NullApplication
{
    explicit PreservedOrder(std::istream &dictionary)
    {
        const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
        DataDictionaryProvider provider;
        provider.addTransportDataDictionary(sessionID.getBeginString(),
                                            std::make_shared<DataDictionary>(dictionary, true));
        const TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
        session.reset(
            new Session([this] { return now; }, *this, stores, sessionID, provider, always, 0, nullptr, true));
        session->setResponder(&responder);
        session->next(createLogon("ISLD", "TW", 1), now);
    }

    void fromApp(const Message &, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType)
    {
        throw UnsupportedMessageType();
    }

    /// What the session sends for this message of the counterparty's.
    std::vector<std::string> answer(const Message &message)
    {
        responder.sent.clear();
        CHECK_NOTHROW(session->next(message.toString(), now));
        return responder.wire();
    }

    const UtcTimeStamp now = UtcTimeStamp::now();
    MemoryStoreFactory stores;
    RecordingResponder responder;
    std::unique_ptr<Session> session;
};
} // namespace

TEST_CASE("PreservedFieldsOrderTests")
{
    std::ifstream file(FIX::TestSettings::pathForSpec("FIX42"));
    const std::string shipped((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    SECTION("aMessageIsResentInTheDictionarysOrder")
    {
        std::istringstream dictionary(shipped);
        PreservedOrder test(dictionary);
        Message order;
        order.getHeader().setField(BeginString("FIX.4.2"));
        order.getHeader().setField(MsgType(MsgType_NewOrderSingle));
        order.setField(Account("A"));
        order.setField(ClOrdID("O"));
        CHECK(test.session->send(order));
        CHECK(test.responder.wire().back().find("\0011=A\00111=O\001") != std::string::npos);

        const std::vector<std::string> resent = test.answer(createResendRequest("ISLD", "TW", 2, 2, 2));
        REQUIRE(resent.size() == 1);
        CHECK(resent[0].find("\00111=O\0011=A\001") != std::string::npos);
        CHECK(test.session->getExpectedTargetNum() == 3);
    }

    SECTION("aTypeTheDictionaryDoesNotDefineIsSortedByTag")
    {
        for (const bool defined : {true, false})
        {
            INFO("BusinessMessageReject is defined: " << defined);
            const std::string type = "msgtype='j'";
            std::string text = shipped;
            REQUIRE(text.find(type) != std::string::npos);
            text.replace(text.find(type), type.size(), defined ? type : "msgtype='Uj'");
            std::istringstream dictionary(text);
            PreservedOrder test(dictionary);

            const std::vector<std::string> rejects = test.answer(createNewOrderSingle("ISLD", "TW", 2));
            REQUIRE(rejects.size() == 1);
            const std::string body = defined ? "\00145=2\001372=D\001380=3\00158=Unsupported Message Type\001"
                                             : "\00145=2\00158=Unsupported Message Type\001372=D\001380=3\001";
            CHECK(rejects[0].find("\00135=j\001") != std::string::npos);
            CHECK(rejects[0].find(body) != std::string::npos);
            CHECK(test.session->getExpectedTargetNum() == 3);
        }
    }
}

namespace
{
// Forwards each order to a session that may not exist. sendToTarget() then throws SessionNotFound, which no callback
// may let out.
struct ForwardingApplication : public NullApplication
{
    void forward()
    {
        if (lost)
        {
            Message order = createNewOrderSingle("TW", "NOBODY", 0);
            Session::sendToTarget(order, SessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("NOBODY")));
        }
        ++forwarded;
    }
    void fromApp(const Message &, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType)
    {
        forward();
    }
    void toAdmin(Message &message, const SessionID &)
    {
        const std::string &type = message.getHeader().getField(FIELD::MsgType);
        if (type == MsgType_Heartbeat || (atLogout && type == MsgType_Logout))
        {
            forward();
        }
    }
    void onLogout(const SessionID &)
    {
        if (atLogout)
        {
            forward();
        }
    }

    bool lost = true;
    bool atLogout = false;
    int forwarded = 0;
};
} // namespace

// An exception that nothing in a session expects ends that session's connection, not the process (#360).
TEST_CASE("UnexpectedExceptionTests")
{
    UtcTimeStamp now = UtcTimeStamp::now();
    const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
    const TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
    ForwardingApplication application;
    MemoryStoreFactory stores;
    RecordingLogs logs;
    RecordingResponder responder;
    Session session([&now] { return now; }, application, stores, sessionID, DataDictionaryProvider(), always, 0, &logs,
                    true);
    session.setCheckLatency(false);
    session.setResponder(&responder);
    session.next(createLogon("ISLD", "TW", 1), now);
    REQUIRE(session.isLoggedOn());

    SECTION("aMessage") { CHECK_NOTHROW(session.next(createNewOrderSingle("ISLD", "TW", 2).toString(), now)); }
    SECTION("theTimer")
    {
        now += 30;
        CHECK_NOTHROW(session.next(now));
    }
    SECTION("aLostConnection")
    {
        // As a transport ends it, here with a gap open. The rest of the disconnect forgets that the gap was asked for,
        // up to 4 and so past the number of the next Logon, and the messages behind it (#364).
        session.next(createTestRequest("ISLD", "TW", 5, "GAP").toString(), now);
        session.next(createTestRequest("ISLD", "TW", 4, "GAP").toString(), now);
        application.atLogout = true;
        CHECK_NOTHROW(session.disconnect());
    }

    CHECK(logs.holds("FIX.4.2:TW->ISLD event Unexpected error: Session Not Found"));
    CHECK_FALSE(session.isLoggedOn());
    CHECK(session.getExpectedTargetNum() == 2);
    CHECK(application.forwarded == 0);

    // The next connection logs on, and the message that was not counted is asked for again.
    application.lost = false;
    session.setResponder(&responder);
    session.next(createLogon("ISLD", "TW", 3).toString(), now);
    CHECK(session.isLoggedOn());
    CHECK(responder.wire().back().find("\00135=2\001") != std::string::npos);
    session.next(createNewOrderSingle("ISLD", "TW", 2).toString(), now);
    CHECK(application.forwarded == 1);
    CHECK(session.getExpectedTargetNum() == 4);
}

// The first connection of a new session period finds its session reset, which makes a Logout. What toAdmin() lets out
// then costs that connection (#364).
TEST_CASE("UnexpectedExceptionAtANewSessionPeriodTests")
{
    UtcTimeStamp now(12, 0, 0, 10, 11, 2026);
    const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
    const TimeRange daily(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
    ForwardingApplication application;
    MemoryStoreFactory stores;
    RecordingLogs logs;
    RecordingResponder responder;
    Session session([&now] { return now; }, application, stores, sessionID, DataDictionaryProvider(), daily, 0, &logs);
    now += 24 * 60 * 60;
    application.atLogout = true;

    bool taken = true;
    CHECK_NOTHROW(taken = session.setResponder(&responder));
    CHECK_FALSE(taken);
    CHECK(logs.holds("FIX.4.2:TW->ISLD event Unexpected error: Session Not Found"));
    CHECK(application.forwarded == 0);

    application.lost = false;
    CHECK(session.setResponder(&responder));
}

namespace
{
// Gives what it was given, except for the messages named in instead: another text, or none for a message it has lost.
// From 0 on it gives none, as a FileStore does.
class DamagedStore : public MemoryStore
{
public:
    using Instead = std::map<SEQNUM, std::optional<std::string>>;

    DamagedStore(const UtcTimeStamp &now, const Instead &instead) : MemoryStore(now), m_instead(instead) {}

    void get(SEQNUM begin, SEQNUM end, std::vector<std::string> &messages) const EXCEPT(IOException) override
    {
        std::vector<std::string> result;
        for (SEQNUM number = begin; number != 0 && number <= end; ++number)
        {
            MemoryStore::get(number, number, messages);
            if (const auto i = m_instead.find(number); i != m_instead.end())
            {
                messages.assign(i->second ? 1 : 0, i->second.value_or(""));
            }
            result.insert(result.end(), messages.begin(), messages.end());
        }
        messages = result;
    }

private:
    const Instead &m_instead;
};

class DamagedStoreFactory : public MessageStoreFactory
{
public:
    MessageStore *create(const UtcTimeStamp &now, const SessionID &) override { return new DamagedStore(now, instead); }
    void destroy(MessageStore *store) override { delete store; }

    DamagedStore::Instead instead;
};

// What a counterparty has of the answer to its ResendRequest. It takes a message with the number it expects, and
// ignores any other: in a resend, that is one it has already.
struct Answered
{
    Answered(SEQNUM begin, const std::vector<std::string> &answer) : expected(begin)
    {
        for (const std::string &text : answer)
        {
            const Message message(text);
            const bool numbered = message.getHeader().isSetField(FIELD::MsgSeqNum);
            const SEQNUM number = numbered ? message.getHeader().getField<MsgSeqNum>().getValue() : 0;
            if (number != expected)
            {
                ignored.push_back(number);
            }
            else if (message.getHeader().getField(FIELD::MsgType) == MsgType_SequenceReset)
            {
                expected = message.getField<NewSeqNo>();
            }
            else
            {
                resent.push_back(number);
                ++expected;
            }
        }
    }

    std::vector<SEQNUM> resent;
    std::vector<SEQNUM> ignored;
    SEQNUM expected;
};
} // namespace

// A store that has lost messages, or has damaged ones, costs a ResendRequest those alone: they are filled as a gap, and
// every other message is resent once (#317). A power loss can leave a FileStore without a message, with pieces of later
// ones in its place, or with a later one whole.
TEST_CASE("DamagedStoreTests")
{
    const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("DAMAGED"));
    DataDictionaryProvider provider;
    provider.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX42"));
    NullApplication application;
    DamagedStoreFactory stores;
    EventLogFactory logs;
    RecordingResponder responder;
    const UtcTimeStamp now = UtcTimeStamp::now();
    const TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
    Session session([now] { return now; }, application, stores, sessionID, provider, always, 0, &logs);
    session.setIsNonStopSession(true);
    session.setResponder(&responder);

    // It sends its Logon as 1, orders as 2, 3, 4, 6 and 7, and Heartbeats as 5 and 8.
    const auto order = [&session]
    {
        FIX42::NewOrderSingle message = createNewOrderSingle("TW", "DAMAGED", 0);
        session.send(message);
    };
    session.next(createLogon("DAMAGED", "TW", 1), now);
    order();
    order();
    order();
    session.next(createTestRequest("DAMAGED", "TW", 2, "five"), now);
    order();
    order();
    session.next(createTestRequest("DAMAGED", "TW", 3, "eight"), now);
    const std::vector<std::string> sent = responder.wire();
    REQUIRE(sent.size() == 8);
    const auto text = [&sent](SEQNUM number) { return sent[number - 1]; };

    const auto answer = [&](SEQNUM begin, SEQNUM end)
    {
        responder.sent.clear();
        logs.events.clear();
        session.next(createResendRequest("DAMAGED", "TW", 4, static_cast<int>(begin), static_cast<int>(end)), now);
        CHECK(session.isLoggedOn());
        CHECK(session.getExpectedTargetNum() == 5);
        return Answered(std::max<SEQNUM>(begin, 1), responder.wire());
    };
    using Numbers = std::vector<SEQNUM>;
    const auto resends = [&](const Numbers &resent, SEQNUM begin = 1, SEQNUM end = 0)
    {
        const Answered answered = answer(begin, end);
        CHECK(answered.resent == resent);
        CHECK(answered.ignored == Numbers{});
        CHECK(answered.expected == (end ? end + 1 : 9));
    };
    // The events that name messages as not resent.
    const auto leftOut = [&logs]
    {
        std::vector<std::string> events;
        std::ranges::copy_if(logs.events, std::back_inserter(events),
                             [](const std::string &event) { return event.find("not resent") != std::string::npos; });
        return events;
    };
    using Events = std::vector<std::string>;
    const std::string third = "Message 3 is not resent: it is not in the store, or damaged there";
    const std::string thirdAndFourth = "Messages 3 to 4 are not resent: they are not in the store, or damaged there";

    SECTION("noneIsDamaged")
    {
        resends({2, 3, 4, 6, 7});
        CHECK(leftOut() == Events{});
    }

    SECTION("oneIsGone")
    {
        stores.instead[3] = std::nullopt;
        resends({2, 4, 6, 7});
        CHECK(leftOut() == Events{third});
    }

    SECTION("oneIsEmpty")
    {
        stores.instead[3] = "";
        resends({2, 4, 6, 7});
        CHECK(leftOut() == Events{third});
    }

    SECTION("piecesOfLaterOnesAreInTheirPlace")
    {
        // The first has the beginning of message 6, its number included, and the second the rest.
        const std::size_t piece = text(6).size() - 20;
        stores.instead[3] = text(6).substr(0, piece);
        stores.instead[4] = text(6).substr(piece) + text(7).substr(0, 30);
        resends({2, 6, 7});
        CHECK(leftOut() == Events{thirdAndFourth});
    }

    SECTION("laterOnesAreInTheirPlace")
    {
        stores.instead[3] = text(6);
        stores.instead[4] = text(7);
        resends({2, 6, 7});
        CHECK(leftOut() == Events{thirdAndFourth});
    }

    SECTION("theLastIsInThePlaceOfTheFirst")
    {
        // Taken in the store's order, 7 would come before 3, 4 and 6, and they would be passed over.
        stores.instead[2] = text(7);
        resends({3, 4, 6, 7});
        CHECK(leftOut() == Events{"Message 2 is not resent: it is not in the store, or damaged there"});
    }

    SECTION("oneFromBeyondTheRangeIsInItsPlace")
    {
        stores.instead[3] = text(6);
        resends({2, 4}, 1, 4);
        CHECK(leftOut() == Events{third});
    }

    SECTION("allAfterAHeartbeatAreGone")
    {
        // The gap fill for the Heartbeat takes them in. A second one from the start of the range was ignored.
        stores.instead[6] = stores.instead[7] = stores.instead[8] = std::nullopt;
        resends({2, 3, 4});
        CHECK(leftOut() == Events{"Messages 6 to 8 are not resent: they are not in the store, or damaged there"});
    }

    SECTION("allAfterAnOrderAreGone")
    {
        stores.instead[5] = stores.instead[6] = stores.instead[7] = stores.instead[8] = std::nullopt;
        resends({2, 3, 4});
        CHECK(leftOut() == Events{"Messages 5 to 8 are not resent: they are not in the store, or damaged there"});
    }

    SECTION("allAreGone")
    {
        for (SEQNUM number = 1; number <= 8; ++number)
        {
            stores.instead[number] = std::nullopt;
        }
        resends({});
        CHECK(leftOut() == Events{"Messages 1 to 8 are not resent: they are not in the store, or damaged there"});
    }

    // Numbers begin at 1, so a request from 0 is one from 1 (#349).
    SECTION("aRequestFromZeroIsOneFromTheFirst")
    {
        resends({2, 3, 4, 6, 7}, 0);
        CHECK(leftOut() == Events{});
    }

    SECTION("aRequestFromZeroIsOneFromTheFirstIfNothingIsPersisted")
    {
        session.setPersistMessages(false);
        resends({}, 0);
        CHECK(leftOut() == Events{});
    }
}

// The same for a Logon that expects 0 next (#349).
TEST_CASE_METHOD(acceptorT11Fixture, "LogonExpectingZeroTests")
{
    const bool persisted = GENERATE(true, false);
    INFO("messages are persisted: " << persisted);
    object->setPersistMessages(persisted);
    RecordingResponder responder;
    object->setResponder(&responder);

    // It sends its Logon as 1, a report as 2, its Logout as 3 and the next Logon as 4.
    object->next(createT11Logon("ISLD", "TW", 1), now);
    FIX::Message report = createT1142ExecutionReport("TW", "ISLD", 2);
    CHECK(object->send(report));
    object->next(createT11Logout("ISLD", "TW", 2), now);
    object->setResponder(&responder);
    responder.sent.clear();
    FIXT11::Logon logon = createT11Logon("ISLD", "TW", 3);
    logon.set(NextExpectedMsgSeqNum(0));
    object->next(logon, now);

    // What follows its Logon.
    REQUIRE_FALSE(responder.sent.empty());
    const Answered answered(1, {responder.sent.begin() + 1, responder.sent.end()});
    CHECK(answered.resent == (persisted ? std::vector<SEQNUM>{2} : std::vector<SEQNUM>{}));
    CHECK(answered.ignored == std::vector<SEQNUM>{});
    CHECK(answered.expected == 5);
}

// GHSA-8c8f-5pv2-84fc: with PreserveMessageFieldsOrder=Y a resend looks up the order of every stored message's fields.
// The dictionary asked did not have one for each, and the exception that said so ended the process.
TEST_CASE("PreservedFieldsOrderResendTests")
{
    // Without a dictionary for the application's messages, a FIXT session's own has none of theirs.
    const auto version = GENERATE(as<std::string>{}, "FIX44", "FIX50", "FIXT11 alone");
    INFO(version);
    const bool fixt = version != "FIX44";
    const SessionID sessionID(BeginString(fixt ? "FIXT.1.1" : "FIX.4.4"), SenderCompID("TW"), TargetCompID("ISLD"));
    DataDictionaryProvider provider;
    provider.addTransportDataDictionary(
        sessionID.getBeginString(),
        std::make_shared<DataDictionary>(FIX::TestSettings::pathForSpec(fixt ? "FIXT11" : "FIX44"), true));
    if (version == "FIX50")
    {
        provider.addApplicationDataDictionary(
            ApplVerID(ApplVerID_FIX50),
            std::make_shared<DataDictionary>(FIX::TestSettings::pathForSpec("FIX50"), true));
    }

    NullApplication application;
    MemoryStoreFactory stores;
    RecordingResponder responder;
    const UtcTimeStamp now = UtcTimeStamp::now();
    const TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
    Session session([now] { return now; }, application, stores, sessionID, provider, always, 0, nullptr, true);
    session.setResponder(&responder);

    // The counterparty's messages.
    const auto from = [&](Message message, SEQNUM number)
    {
        message.getHeader().setField(sessionID.getBeginString());
        message.getHeader().setField(SenderCompID("ISLD"));
        message.getHeader().setField(TargetCompID("TW"));
        message.getHeader().setField(MsgSeqNum(number));
        message.getHeader().setField(SendingTime(now));
        CHECK_NOTHROW(session.next(message.toString(), now));
    };
    const auto logon = [&](SEQNUM number, SEQNUM expected)
    {
        Message message;
        message.getHeader().setField(MsgType(MsgType_Logon));
        message.setField(EncryptMethod(0));
        message.setField(HeartBtInt(30));
        if (expected)
        {
            message.setField(NextExpectedMsgSeqNum(expected));
        }
        if (fixt)
        {
            message.setField(DefaultApplVerID(ApplVerID_FIX50));
        }
        from(message, number);
    };
    // What was sent since, each message as its type and number, a gap fill with the number after it.
    const auto sent = [&]
    {
        std::vector<std::string> messages;
        for (const std::string &text : std::exchange(responder.sent, {}))
        {
            const Message message(text, false);
            const Header &header = message.getHeader();
            messages.push_back(header.getField(FIELD::MsgType) + ' ' + header.getField(FIELD::MsgSeqNum) +
                               (message.isSetField(FIELD::NewSeqNo) ? " to " + message.getField(FIELD::NewSeqNo) : ""));
        }
        return messages;
    };
    // An order, a type that no dictionary defines, and the answer to a TestRequest: numbers 2 to 4.
    const auto sendThree = [&](SEQNUM number)
    {
        for (const char *type : {"D", "U1"})
        {
            Message message;
            message.getHeader().setField(sessionID.getBeginString());
            message.getHeader().setField(MsgType(type));
            message.setField(ClOrdID("O"));
            CHECK(session.send(message));
        }
        Message testRequest;
        testRequest.getHeader().setField(MsgType(MsgType_TestRequest));
        testRequest.setField(TestReqID("T"));
        from(testRequest, number);
    };
    using Messages = std::vector<std::string>;

    SECTION("askedForByAResendRequest")
    {
        logon(1, 0);
        sendThree(2);
        CHECK(sent() == Messages{"A 1", "D 2", "U1 3", "0 4"});
        Message resendRequest;
        resendRequest.getHeader().setField(MsgType(MsgType_ResendRequest));
        resendRequest.setField(BeginSeqNo(1));
        resendRequest.setField(EndSeqNo(0));
        from(resendRequest, 3);
        CHECK(sent() == Messages{"4 1 to 2", "D 2", "U1 3", "4 4 to 5"});
        CHECK(session.getExpectedTargetNum() == 4);
        CHECK(session.isLoggedOn());
    }

    SECTION("askedForByALogon")
    {
        logon(1, 1);
        sendThree(2);
        CHECK(sent() == Messages{"A 1", "D 2", "U1 3", "0 4"});
        session.disconnect();
        session.setResponder(&responder);
        logon(3, 1);
        CHECK(sent() == Messages{"A 5", "4 1 to 2", "D 2", "U1 3", "4 4 to 6"});
        CHECK(session.isLoggedOn());
    }
}

// A message whose MsgType (35) is missing is garbled. With ValidateLengthAndChecksum=N, which leaves the order of the
// first three fields unchecked, the session has to find that out by itself (GHSA-xhr2-c7x2-r9r8).
TEST_CASE("MessageWithoutATypeTests")
{
    const UtcTimeStamp now = UtcTimeStamp::now();
    const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
    const TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
    NullApplication application;
    MemoryStoreFactory stores;
    RecordingLogs logs;
    RecordingResponder responder;
    Session session([&now] { return now; }, application, stores, sessionID, DataDictionaryProvider(), always, 0, &logs,
                    true);
    session.setResponder(&responder);
    session.next(createLogon("ISLD", "TW", 1), now);
    REQUIRE(session.isLoggedOn());
    responder.sent.clear();

    Message withoutType = createTestRequest("ISLD", "TW", 2, "ONE");
    withoutType.getHeader().removeField(FIELD::MsgType);
    const std::string text = withoutType.toString();
    REQUIRE(text.find("\00135=") == std::string::npos);

    SECTION("isRefusedByTheCheck")
    {
        CHECK_THROWS_AS(session.next(text, now), InvalidMessage);
        CHECK(logs.holds("FIX.4.2:TW->ISLD event Invalid message: Header fields out of order"));
    }

    SECTION("isIgnoredWithoutTheCheck")
    {
        session.setValidateLengthAndChecksum(false);
        CHECK_NOTHROW(session.next(text, now));
        CHECK(logs.holds("FIX.4.2:TW->ISLD event Field not found: 35"));
    }

    // Neither answered nor counted, and the session goes on.
    CHECK(session.isLoggedOn());
    CHECK(responder.wire().empty());
    CHECK(session.getExpectedTargetNum() == 2);
    session.next(createTestRequest("ISLD", "TW", 2, "TWO").toString(), now);
    REQUIRE(responder.wire().size() == 1);
    CHECK(responder.wire()[0].find("\001112=TWO\001") != std::string::npos);
    CHECK(session.getExpectedTargetNum() == 3);
}

// A message without a MsgSeqNum (34), or with one that is no number, can be neither counted nor rejected. FIX asks for
// a Logout that ends the connection (#394).
TEST_CASE("MessageWithoutANumberTests")
{
    struct : public NullApplication
    {
        void fromAdmin(const Message &message, const SessionID &)
            EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon)
        {
            received += message.getHeader().getField(FIELD::MsgType) + " ";
        }
        void fromApp(const Message &message, const SessionID &)
            EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType)
        {
            received += message.getHeader().getField(FIELD::MsgType) + " ";
        }
        std::string received;
    } application;
    const UtcTimeStamp now = UtcTimeStamp::now();
    const SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("TW"), TargetCompID("ISLD"));
    const TimeRange always(UtcTimeOnly(0, 0, 0), UtcTimeOnly(0, 0, 0));
    DataDictionaryProvider dictionary;
    dictionary.addTransportDataDictionary(sessionID.getBeginString(), FIX::TestSettings::pathForSpec("FIX42"));
    MemoryStoreFactory stores;

    // What a session with this heartbeat interval, 0 for an acceptor's, does with a message: what it sends, whether it
    // names the reason in its log and ends the connection, the number it expects next, and what the application gets.
    auto outcome = [&](Message message, const char *number, const DataDictionaryProvider &provider, int heartBtInt,
                       bool afterALogon) -> std::string
    {
        const std::string reason = number ? "MsgSeqNum is not a number" : "MsgSeqNum missing";
        RecordingLogs logs;
        RecordingResponder responder;
        Session session([&now] { return now; }, application, stores, sessionID, provider, always, heartBtInt, &logs,
                        true);
        session.setResponder(&responder);
        if (heartBtInt)
        {
            session.next(now);
        }
        if (afterALogon)
        {
            session.next(createLogon("ISLD", "TW", 1), now);
        }
        const bool loggedOn = session.isLoggedOn();
        const std::size_t sentBefore = responder.wire().size();
        application.received.clear();

        if (number)
        {
            message.getHeader().setField(FIELD::MsgSeqNum, number);
        }
        else
        {
            message.getHeader().removeField(FIELD::MsgSeqNum);
        }
        session.next(message, now);

        std::string result = loggedOn ? "logged on, " : "not logged on, ";
        const std::vector<std::string> wire = responder.wire();
        for (std::size_t i = sentBefore; i < wire.size(); ++i)
        {
            const Message sent(wire[i], false);
            result += "sends " + sent.getHeader().getField(FIELD::MsgType);
            result += sent.isSetField(FIELD::Text) ? " \"" + sent.getField(FIELD::Text) + "\", " : ", ";
        }
        result += logs.holds("FIX.4.2:TW->ISLD event " + reason) ? "says why, " : "";
        result += logs.holds("FIX.4.2:TW->ISLD event Disconnecting") ? "disconnects, " : "";
        return result + "expects " + std::to_string(session.getExpectedTargetNum()) +
               (application.received.empty() ? "" : ", passes on " + application.received);
    };

    const std::vector<Message> messages = {createHeartbeat("ISLD", "TW", 2),
                                           createTestRequest("ISLD", "TW", 2, "ONE"),
                                           createResendRequest("ISLD", "TW", 2, 1, 0),
                                           createReject("ISLD", "TW", 2, 1),
                                           createSequenceReset("ISLD", "TW", 2, 9),
                                           createLogout("ISLD", "TW", 2),
                                           createLogon("ISLD", "TW", 2),
                                           createNewOrderSingle("ISLD", "TW", 2)};

    SECTION("endsTheConnectionWithALogout")
    {
        for (const Message &message : messages)
        {
            for (const DataDictionaryProvider &provider : {dictionary, DataDictionaryProvider()})
            {
                INFO("type " << message.getHeader().getField(FIELD::MsgType));
                CHECK(outcome(message, nullptr, provider, 0, true) ==
                      "logged on, sends 5 \"MsgSeqNum missing\", says why, disconnects, expects 2");
                CHECK(outcome(message, "abc", provider, 0, true) ==
                      "logged on, sends 5 \"MsgSeqNum is not a number\", says why, disconnects, expects 2");
            }
        }
    }

    SECTION("sendsNothingToWhoHasNotLoggedOn")
    {
        const std::string silently = "not logged on, says why, disconnects, expects 1";
        for (const DataDictionaryProvider &provider : {dictionary, DataDictionaryProvider()})
        {
            // An acceptor's first message, and what an initiator gets for its own Logon: an answer or a refusal.
            CHECK(outcome(createLogon("ISLD", "TW", 1), nullptr, provider, 0, false) == silently);
            CHECK(outcome(createLogon("ISLD", "TW", 1), "abc", provider, 0, false) == silently);
            CHECK(outcome(createLogon("ISLD", "TW", 1), nullptr, provider, 30, false) == silently);
            CHECK(outcome(createLogout("ISLD", "TW", 1), nullptr, provider, 30, false) == silently);
        }
    }
}
