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

#include "Session.h"
#include "Values.h"
#include "scope_guard.hpp"
#include <algorithm>
#include <iostream>
#include <mutex>
#include <new>
#include <optional>
#include <pthread.h>

namespace FIX
{
Session::Sessions Session::s_sessions;
Session::SessionIDs Session::s_sessionIDs;
Session::Sessions Session::s_registered;

// A process made with fork has a copy of this lock, but not the threads that held it, so there it would stay locked for
// good (#342). A fork therefore holds it, shared, so that no change to the maps is copied half done, and the new
// process puts a new one in place of the copy, which also counts the reads of the other threads. It gives the copy back
// first, or ThreadSanitizer would take the new lock for one still held. This is registered here because a member's
// initialiser may name it.
std::shared_mutex Session::s_mutex = []
{
    pthread_atfork([] { s_mutex.lock_shared(); }, [] { s_mutex.unlock_shared(); },
                   []
                   {
                       s_mutex.unlock_shared();
                       new (&s_mutex) std::shared_mutex;
                   });
    return std::shared_mutex();
}();

#define LOGEX(method)                                                                                                  \
    try                                                                                                                \
    {                                                                                                                  \
        method;                                                                                                        \
    }                                                                                                                  \
    catch (std::exception & e)                                                                                         \
    {                                                                                                                  \
        m_state.onEvent(e.what());                                                                                     \
    }

Session::Session(std::move_only_function<UtcTimeStamp()> timestamper, Application &application,
                 MessageStoreFactory &messageStoreFactory, const SessionID &sessionID,
                 const DataDictionaryProvider &dataDictionaryProvider, const TimeRange &sessionTime, int heartBtInt,
                 LogFactory *pLogFactory)
    : Session(std::move(timestamper), application, messageStoreFactory, sessionID, dataDictionaryProvider, sessionTime,
              heartBtInt, pLogFactory, false)
{
}

Session::Session(std::move_only_function<UtcTimeStamp()> timestamper, Application &application,
                 MessageStoreFactory &messageStoreFactory, const SessionID &sessionID,
                 const DataDictionaryProvider &dataDictionaryProvider, const TimeRange &sessionTime, int heartBtInt,
                 LogFactory *pLogFactory, bool isNonStopSession)
    : m_timestamper(std::move(timestamper)), m_application(application), m_sessionID(sessionID),
      m_sessionTime(sessionTime), m_logonTime(sessionTime), m_senderDefaultApplVerID(ApplVerID_FIX50),
      m_targetDefaultApplVerID(ApplVerID_FIX50), m_sendRedundantResendRequests(false), m_checkCompId(true),
      m_checkLatency(true), m_maxLatency(120), m_resetOnLogon(false), m_resetOnLogout(false),
      m_resetOnDisconnect(false), m_refreshOnLogon(false), m_timestampPrecision(3), m_persistMessages(true),
      m_validateLengthAndChecksum(true), m_sendNextExpectedMsgSeqNum(false), m_isNonStopSession(isNonStopSession),
      m_ownHeartBtInt(heartBtInt), m_state(m_timestamper()), m_dataDictionaryProvider(dataDictionaryProvider),
      m_messageStoreFactory(messageStoreFactory), m_pLogFactory(pLogFactory), m_pResponder(0)
{
    m_state.heartBtInt(heartBtInt);
    m_state.initiate(heartBtInt != 0);
    m_state.store(m_messageStoreFactory.create(m_timestamper(), m_sessionID));

    // If anything below throws, ~Session will not run: release what was acquired here, and
    // leave the registry as it was, rather than keep a pointer to this half-built session.
    bool registered = false;
    try
    {
        if (m_pLogFactory)
        {
            m_state.log(m_pLogFactory->create(m_sessionID));
        }

        const UtcTimeStamp now = m_timestamper();
        if (!checkSessionTime(now))
        {
            logSessionTimeReset(now, false);
            m_state.reset(now);
        }

        // Registered before onCreate, so the application can look the session up from it.
        if (!addSession(*this))
        {
            throw ConfigError("A session with ID " + m_sessionID.toString() + " already exists");
        }
        registered = true;
        m_application.onCreate(m_sessionID);
        m_state.onEvent("Created session");
    }
    catch (...)
    {
        if (registered)
        {
            removeSession(*this);
        }
        m_messageStoreFactory.destroy(m_state.store());
        if (m_pLogFactory && m_state.log())
        {
            m_pLogFactory->destroy(m_state.log());
        }
        throw;
    }
}

Session::~Session()
{
    removeSession(*this);
    m_messageStoreFactory.destroy(m_state.store());
    if (m_pLogFactory && m_state.log())
    {
        m_pLogFactory->destroy(m_state.log());
    }
}

void Session::insertSendingTime(Header &header)
{
    header.setField(SendingTime(m_timestamper(), getSupportedTimestampPrecision()));
}

void Session::insertOrigSendingTime(Header &header, const UtcTimeStamp &now)
{
    header.setField(OrigSendingTime(now, getSupportedTimestampPrecision()));
}

void Session::fill(Header &header)
{
    if (!m_state.sentLogout())
    {
        m_state.lastSentTime(m_timestamper());
    }
    header.setField(m_sessionID.getBeginString());
    header.setField(m_sessionID.getSenderCompID());
    header.setField(m_sessionID.getTargetCompID());
    header.setField(MsgSeqNum(getExpectedSenderNum()));
    insertSendingTime(header);
}

void Session::logSessionTimeReset(const UtcTimeStamp &now, bool droppingMessage)
{
    // The store's creation time says which period it belongs to, which is what a schedule is checked against.
    std::string event = isSessionTime(now) ? "New session period" : "Not in session time";
    event += ": resetting the store created " + UtcTimeStampConvertor::convert(m_state.getCreationTime());
    if (droppingMessage)
    {
        event += "; the message received is dropped";
    }
    m_state.onEvent(event);
}

void Session::next(const UtcTimeStamp &now)
{
    try
    {
        if (!checkSessionTime(now))
        {
            logSessionTimeReset(now, false);
            reset();
            return;
        }

        if (!isEnabled() || !isLogonTime(now))
        {
            if (isLoggedOn())
            {
                if (!m_state.sentLogout())
                {
                    m_state.onEvent("Initiated logout request");
                    generateLogout(m_state.logoutReason());
                }
            }
            else
            {
                return;
            }
        }

        if (!m_state.receivedLogon())
        {
            if (m_state.shouldSendLogon() && isLogonTime(now))
            {
                // Only with a responder to send it on (#290). A session disconnected while a reactor initiator's
                // connection is still registered for it -- by its counterparty's Logout, read on that connection, or
                // from another thread -- is still driven through the connection until its drop is reported: by the
                // once-a-second sweep, and by the report that a connection another thread shut down has connected.
                // The Logon made then was shown to toAdmin(), stored and numbered, and never sent, and the sentLogon
                // it left had the connection's teardown report onLogout() a second time. disconnect() clears the
                // responder in the same hold as the logon flags, so once it has logged a session out, this finds none.
                bool hasResponder;
                {
                    Locker l(m_mutex);
                    hasResponder = m_pResponder != 0;
                }
                if (hasResponder)
                {
                    generateLogon();
                    m_state.onEvent("Initiated logon request");
                }
            }
            else if (m_state.alreadySentLogon() && m_state.logonTimedOut(m_timestamper()))
            {
                m_state.onEvent("Timed out waiting for logon response");
                disconnect();
            }
            return;
        }

        if (m_state.logoutTimedOut(m_timestamper()))
        {
            m_state.onEvent("Timed out waiting for logout response");
            disconnect();
            return; // a heartbeat made now would take a number and never be sent (#352)
        }

        // Without heartbeats none is late. Only the checks below depend on them (#352).
        if (m_state.heartBtInt() == 0)
        {
            return;
        }

        if (m_state.withinHeartBeat(m_timestamper()))
        {
            return;
        }

        if (m_state.timedOut(m_timestamper()))
        {
            m_state.onEvent("Timed out waiting for heartbeat");
            disconnect();
        }
        // The side that sent the Logout sends nothing more unless it is asked to (#352).
        else if (!m_state.sentLogout())
        {
            if (m_state.needTestRequest(m_timestamper()))
            {
                generateTestRequest("TEST");
                m_state.testRequest(m_state.testRequest() + 1);
                m_state.onEvent("Sent test request TEST");
            }
            else if (m_state.needHeartbeat(m_timestamper()))
            {
                generateHeartbeat();
            }
        }
    }
    catch (FIX::IOException &e)
    {
        m_state.onEvent(e.what());
        disconnect();
    }
    catch (const Exception &e) // as in next(const std::string &) (#360)
    {
        m_state.onEvent(std::string("Unexpected error: ") + e.what());
        LOGEX(disconnect());
    }
}

void Session::nextLogon(const Message &logon, const UtcTimeStamp &now)
{
    logon.getHeader().getField<SenderCompID>();
    logon.getHeader().getField<TargetCompID>();

    if (m_refreshOnLogon)
    {
        refresh();
    }

    if (!isEnabled())
    {
        m_state.onEvent("Session is not enabled for logon");
        disconnect();
        return;
    }

    if (!isLogonTime(now))
    {
        m_state.onEvent("Received logon outside of valid logon time");
        disconnect();
        return;
    }

    ResetSeqNumFlag resetSeqNumFlag(false);
    logon.getFieldIfSet(resetSeqNumFlag);
    m_state.receivedReset(resetSeqNumFlag);

    if (m_state.shouldSendLogon() && !m_state.receivedReset())
    {
        m_state.onEvent("Received logon response before sending request");
        disconnect();
        return;
    }

    // A reset is applied only once verify() has accepted the Logon, including the
    // application's fromAdmin: a Logon that is then refused must leave the store
    // and the sequence numbers as they were. The too-low check is not verify()'s
    // either, since a resetting Logon is numbered from 1.
    const bool resetRequested = m_state.receivedReset() && !m_state.sentReset();
    const bool resetOnLogon = !m_state.initiate() && m_resetOnLogon;

    // What this session takes over from a Logon is read here, before the Logon changes anything.
    int heartBtInt = m_state.heartBtInt();
    if (!m_state.initiate() || resetRequested)
    {
        heartBtInt = logon.getField<HeartBtInt>().getValue();
        if (heartBtInt < 0) // by which the counterparty would always be late, on this connection and the next (#361)
        {
            throw IncorrectTagValue(FIELD::HeartBtInt);
        }
    }
    std::optional<SEQNUM> nextExpectedMsgSeqNum;
    if (logon.isSetField(FIELD::NextExpectedMsgSeqNum))
    {
        nextExpectedMsgSeqNum = logon.getField<NextExpectedMsgSeqNum>().getValue();
    }

    if (!verify(logon, false, !(resetRequested || resetOnLogon)))
    {
        return;
    }

    if ((resetRequested || resetOnLogon) && logon.getHeader().getField<MsgSeqNum>().getValue() < 1)
    {
        const std::string refusal = "MsgSeqNum too low, expecting 1 but received 0";
        generateLogout(refusal);
        m_state.onEvent(refusal);
        disconnect();
        return;
    }

    if (m_state.receivedReset())
    {
        m_state.onEvent("Logon contains ResetSeqNumFlag=Y, reseting sequence numbers to 1");
    }
    if (resetRequested || resetOnLogon)
    {
        m_state.reset(m_timestamper());
    }
    m_state.receivedLogon(true);

    bool sendRetransmitsAfterLogon = false;
    if (nextExpectedMsgSeqNum)
    {
        if (*nextExpectedMsgSeqNum < getExpectedSenderNum())
        {
            sendRetransmitsAfterLogon = true;
        }
        else if (*nextExpectedMsgSeqNum > getExpectedSenderNum())
        {
            std::stringstream stream;
            stream << "NextExpectedMsgSeqNum too high, expecting " << getExpectedSenderNum() << " but received "
                   << *nextExpectedMsgSeqNum;
            m_state.onEvent(stream.str());
            generateLogout(stream.str());
            disconnect();
            return;
        }
    }

    if (!m_state.initiate() || (m_state.receivedReset() && !m_state.sentReset()))
    {
        m_state.heartBtInt(HeartBtInt(heartBtInt));
        m_state.onEvent("Received logon request");
        generateLogon(logon);
        m_state.onEvent("Responding to logon request");
    }
    else
    {
        m_state.onEvent("Received logon response");
    }

    m_state.sentReset(false);
    m_state.receivedReset(false);

    auto const &msgSeqNum = logon.getHeader().getField<MsgSeqNum>();
    if (isTargetTooHigh(msgSeqNum.getValue()) && !resetSeqNumFlag)
    {
        if (m_sendNextExpectedMsgSeqNum)
        {
            m_state.onEvent("Expecting retransmits FROM: " + SEQNUM_CONVERTOR::convert(getExpectedTargetNum()) +
                            " TO: " + SEQNUM_CONVERTOR::convert(msgSeqNum - 1));
            m_state.queue(msgSeqNum, logon);
            m_state.resendRange(getExpectedTargetNum(), msgSeqNum - 1);
        }
        else
        {
            doTargetTooHigh(logon);
        }
    }
    else
    {
        m_state.incrNextTargetMsgSeqNum();
        nextQueued(now);
    }

    if (isLoggedOn())
    {
        m_application.onLogon(m_sessionID);
    }

    if (sendRetransmitsAfterLogon)
    {
        auto beginSeqNo = *nextExpectedMsgSeqNum;
        auto endSeqNo = getExpectedSenderNum() - 1;
        m_state.onEvent("Sending retransmits due to received NextExpectedMsgSeqNum is too low. FROM: " +
                        SEQNUM_CONVERTOR::convert(beginSeqNo) + " TO: " + SEQNUM_CONVERTOR::convert(endSeqNo));

        if (!m_persistMessages)
        {
            endSeqNo = EndSeqNo(endSeqNo + 1);
            auto next = m_state.getNextSenderMsgSeqNum();
            if (endSeqNo > next)
            {
                endSeqNo = EndSeqNo(next);
            }
            generateSequenceReset(beginSeqNo, endSeqNo);
        }
        else
        {
            generateRetransmits(beginSeqNo, endSeqNo);
        }
    }
}

void Session::nextHeartbeat(const Message &heartbeat, const UtcTimeStamp &now)
{
    if (!verify(heartbeat))
    {
        return;
    }
    countReceived(heartbeat);
    nextQueued(now);
}

void Session::nextTestRequest(const Message &testRequest, const UtcTimeStamp &now)
{
    if (!verify(testRequest))
    {
        return;
    }
    generateHeartbeat(testRequest);
    countReceived(testRequest);
    nextQueued(now);
}

void Session::nextLogout(const Message &logout, const UtcTimeStamp &now)
{
    if (!verify(logout, false, false))
    {
        return;
    }
    if (!m_state.sentLogout())
    {
        m_state.onEvent("Received logout request");
        generateLogout();
        m_state.onEvent("Sending logout response");
    }
    else
    {
        m_state.onEvent("Received logout response");
    }

    countReceived(logout);
    if (m_resetOnLogout)
    {
        m_state.reset(m_timestamper());
    }
    disconnect();
}

void Session::nextReject(const Message &reject, const UtcTimeStamp &now)
{
    if (!verify(reject, false, true))
    {
        return;
    }
    countReceived(reject);
    nextQueued(now);
}

void Session::nextSequenceReset(const Message &sequenceReset, const UtcTimeStamp &now)
{
    bool isGapFill = false;
    GapFillFlag gapFillFlag;
    if (sequenceReset.getFieldIfSet(gapFillFlag))
    {
        isGapFill = gapFillFlag;
    }

    const SEQNUM expected = getExpectedTargetNum();
    if (!verify(sequenceReset, isGapFill, isGapFill))
    {
        return;
    }
    if (getExpectedTargetNum() < expected)
    {
        return; // the session has been reset meanwhile, and the new number goes with the old ones (#381)
    }

    NewSeqNo newSeqNo;
    if (sequenceReset.getFieldIfSet(newSeqNo))
    {
        m_state.onEvent("Received SequenceReset FROM: " + SEQNUM_CONVERTOR::convert(getExpectedTargetNum()) +
                        " TO: " + SEQNUM_CONVERTOR::convert(newSeqNo));

        if (newSeqNo > getExpectedTargetNum())
        {
            m_state.setNextTargetMsgSeqNum(MsgSeqNum(newSeqNo));

            // Ported from upstream d5a5cfdd (#715). Messages queued ahead of the
            // gap and now below the new expected number were skipped by the
            // peer and must be discarded, not merely left unreached. Upstream
            // does this only for GapFill, but Reset mode moves the expected
            // number through this same branch and skips the same messages, so
            // here it is unconditional (#8). The nextQueued call is redundant --
            // Session::next drains the queue after dispatch -- but harmless.
            m_state.clearQueueUpTo(newSeqNo);
            nextQueued(now);
        }
        else if (newSeqNo < getExpectedTargetNum() && !isGapFill)
        {
            LOGEX(generateReject(sequenceReset, SessionRejectReason_VALUE_IS_INCORRECT));
        }
    }
}

void Session::nextResendRequest(const Message &resendRequest, const UtcTimeStamp &now)
{
    if (!verify(resendRequest, false, false))
    {
        return;
    }

    const SEQNUM beginSeqNo = resendRequest.getField<BeginSeqNo>();
    SEQNUM endSeqNo = resendRequest.getField<EndSeqNo>();

    m_state.onEvent("Received ResendRequest FROM: " + SEQNUM_CONVERTOR::convert(beginSeqNo) +
                    " TO: " + SEQNUM_CONVERTOR::convert(endSeqNo));

    std::string beginString = m_sessionID.getBeginString();
    if ((beginString >= FIX::BeginString_FIX42 && endSeqNo == 0) ||
        (beginString <= FIX::BeginString_FIX42 && endSeqNo == 999999) || (endSeqNo >= getExpectedSenderNum()))
    {
        endSeqNo = getExpectedSenderNum() - 1;
    }

    if (!m_persistMessages)
    {
        endSeqNo = endSeqNo + 1;
        auto next = m_state.getNextSenderMsgSeqNum();
        if (endSeqNo > next)
        {
            endSeqNo = next;
        }
        generateSequenceReset(beginSeqNo, endSeqNo);
    }
    else
    {
        generateRetransmits(beginSeqNo, endSeqNo);
    }

    MsgSeqNum msgSeqNum(0);
    resendRequest.getHeader().getField(msgSeqNum);
    if (!isTargetTooHigh(msgSeqNum.getValue()) && !isTargetTooLow(msgSeqNum.getValue()))
    {
        m_state.incrNextTargetMsgSeqNum();
    }
}

namespace
{
// The order that PreserveMessageFieldsOrder=Y gives the body of a message of this type. A type that the dictionary has
// no order for, such as one of the application's own, is sorted as every type is without that setting. The dictionary
// throws for such a type, and out of a resend that ended the process (GHSA-8c8f-5pv2-84fc).
message_order bodyOrder(const DataDictionary &dictionary, const std::string &msgType)
{
    try
    {
        return dictionary.getMessageOrderedFields(msgType);
    }
    catch (const ConfigError &)
    {
        return message_order(message_order::normal);
    }
}

// The number that a stored message carries, or 0 if it has none that can be read.
SEQNUM numberIn(const std::string &stored)
{
    try
    {
        Message message;
        if (message.setStringHeader(stored))
        {
            return message.getHeader().getField<MsgSeqNum>();
        }
    }
    catch (const Exception &)
    {
    }
    return 0;
}
} // namespace

void Session::generateRetransmits(SEQNUM beginSeqNo, SEQNUM endSeqNo)
{
    // Numbers begin at 1. A gap fill from 0 would have none of its own (#349).
    beginSeqNo = std::max<SEQNUM>(beginSeqNo, 1);

    // The application is consulted about each message -- toApp for a resent one, toAdmin for a gap
    // fill -- without this session's lock (#73). The retransmission then goes out under the lock in
    // one piece, so a message sent meanwhile goes before it instead of into the middle of it.
    std::vector<std::string> messages;
    SEQNUM nextSenderMsgSeqNum = 0;
    {
        Locker l(m_mutex);
        m_state.get(beginSeqNo, endSeqNo, messages);
        nextSenderMsgSeqNum = m_state.getNextSenderMsgSeqNum();
    }

    std::vector<Retransmit> retransmits;
    auto addSequenceReset = [&](SEQNUM gapBegin, SEQNUM gapEnd)
    {
        Message sequenceReset = newSequenceReset(gapBegin, gapEnd);
        if (prepareToSend(sequenceReset, gapBegin, true))
        {
            retransmits.push_back(
                {std::move(sequenceReset), gapBegin, "Sent SequenceReset TO: " + SEQNUM_CONVERTOR::convert(gapEnd)});
        }
    };

    // A store can have lost a message that its index still names: after a power loss the index points at bytes that
    // never reached the disk, and at those of later messages once there are some. It then gives pieces of them, or one
    // of them whole (#317). So each message is taken by the number it carries, once, and what is damaged is left out.
    std::vector<std::pair<SEQNUM, const std::string *>> stored;
    stored.reserve(messages.size());
    for (const std::string &message : messages)
    {
        stored.emplace_back(numberIn(message), &message);
    }
    std::ranges::stable_sort(stored, {}, &std::pair<SEQNUM, const std::string *>::first);

    std::optional<SEQNUM> gapBegin; // of the gap to fill before the next message resent
    SEQNUM current = beginSeqNo;    // the lowest number not yet dealt with
    SEQNUM last = 0;                // the last number that the store gave
    std::string messageString;

    // Fills the numbers from current to before next, which the store did not give.
    const auto leaveOut = [&](SEQNUM next)
    {
        if (current < next)
        {
            const std::string from = SEQNUM_CONVERTOR::convert(current);
            const std::string to = SEQNUM_CONVERTOR::convert(next - 1);
            m_state.onEvent(from == to ? "Message " + from + " is not resent: it is not in the store, or damaged there"
                                       : "Messages " + from + " to " + to +
                                             " are not resent: they are not in the store, or damaged there");
        }
        if (!gapBegin)
        {
            gapBegin = current;
        }
        current = next;
    };

    for (const auto &[msgSeqNum, text] : stored)
    {
        if (msgSeqNum < current || msgSeqNum > endSeqNo)
        {
            continue;
        }
        std::unique_ptr<FIX::Message> pMsg;
        std::string strMsgType;
        const DataDictionary &sessionDD =
            m_dataDictionaryProvider.getSessionDataDictionary(m_sessionID.getBeginString());
        if (sessionDD.isMessageFieldsOrderPreserved())
        {
            std::string::size_type equalSign = text->find("\00135=");
            equalSign += 4;
            std::string::size_type soh = text->find_first_of('\001', equalSign);
            strMsgType = text->substr(equalSign, soh - equalSign);
        }

        try
        {
            if (m_sessionID.isFIXT())
            {
                Message msg;
                msg.setStringHeader(*text);
                ApplVerID applVerID;
                if (!msg.getHeader().getFieldIfSet(applVerID))
                {
                    applVerID = m_senderDefaultApplVerID;
                }

                const DataDictionary &applicationDD = m_dataDictionaryProvider.getApplicationDataDictionary(applVerID);
                if (strMsgType.empty())
                {
                    pMsg.reset(new Message(*text, sessionDD, applicationDD, m_validateLengthAndChecksum));
                }
                else
                {
                    const message_order &headerOrder = sessionDD.getHeaderOrderedFields();
                    const message_order &trailerOrder = sessionDD.getTrailerOrderedFields();
                    // The session's dictionary defines the administrative messages.
                    const message_order messageOrder =
                        bodyOrder(Message::isAdminMsgType(strMsgType) ? sessionDD : applicationDD, strMsgType);
                    pMsg.reset(new Message(headerOrder, trailerOrder, messageOrder, *text, sessionDD, applicationDD,
                                           m_validateLengthAndChecksum));
                }
            }
            else
            {
                if (strMsgType.empty())
                {
                    pMsg.reset(new Message(*text, sessionDD, m_validateLengthAndChecksum));
                }
                else
                {
                    const message_order &headerOrder = sessionDD.getHeaderOrderedFields();
                    const message_order &trailerOrder = sessionDD.getTrailerOrderedFields();
                    const message_order messageOrder = bodyOrder(sessionDD, strMsgType);
                    pMsg.reset(new Message(headerOrder, trailerOrder, messageOrder, *text, sessionDD,
                                           m_validateLengthAndChecksum));
                }
            }
        }
        catch (const InvalidMessage &)
        {
            continue;
        }

        Message &msg = *pMsg;

        MsgType msgType;
        msg.getHeader().getField(msgType);

        if (current < msgSeqNum)
        {
            leaveOut(msgSeqNum);
        }
        if (Message::isAdminMsgType(msgType) || !resend(msg))
        {
            if (!gapBegin)
            {
                gapBegin = msgSeqNum;
            }
        }
        else
        {
            if (gapBegin)
            {
                addSequenceReset(*gapBegin, msgSeqNum);
                gapBegin.reset();
            }
            retransmits.push_back({std::move(msg), 0, "Resending Message: " + SEQNUM_CONVERTOR::convert(msgSeqNum)});
        }
        current = msgSeqNum + 1;
        last = msgSeqNum;
    }

    if (endSeqNo > last)
    {
        leaveOut(std::min(endSeqNo + 1, nextSenderMsgSeqNum));
    }
    if (gapBegin)
    {
        addSequenceReset(*gapBegin, current);
    }

    Locker l(m_mutex);
    for (Retransmit &retransmit : retransmits)
    {
        if (retransmit.gapFillSeqNum)
        {
            sendSequenced(retransmit.message, retransmit.gapFillSeqNum, true);
        }
        else
        {
            send(retransmit.message.toString(messageString));
        }
        m_state.onEvent(retransmit.event);
    }
}

Message Session::newMessage(const MsgType &msgType) const
{
    const DataDictionary &sessionDD = m_dataDictionaryProvider.getSessionDataDictionary(m_sessionID.getBeginString());

    if (!sessionDD.isMessageFieldsOrderPreserved())
    {
        Message message = Message();
        message.getHeader().setField(msgType);
        return message;
    }
    else
    {
        const message_order &headerOrder = sessionDD.getHeaderOrderedFields();
        const message_order &trailerOrder = sessionDD.getTrailerOrderedFields();
        if (!m_sessionID.isFIXT() || Message::isAdminMsgType(msgType.getValue()))
        {
            const message_order messageOrder = bodyOrder(sessionDD, msgType.getValue());
            Message message = Message(headerOrder, trailerOrder, messageOrder);
            message.getHeader().setField(msgType);
            return message;
        }
        else
        {
            const DataDictionary &applicationDD =
                m_dataDictionaryProvider.getApplicationDataDictionary(m_senderDefaultApplVerID);
            const message_order messageOrder = bodyOrder(applicationDD, msgType.getValue());
            Message message = Message(headerOrder, trailerOrder, messageOrder);
            message.getHeader().setField(msgType);
            return message;
        }
    }
}

bool Session::send(Message &message)
{
    message.getHeader().removeField(FIELD::PossDupFlag);
    message.getHeader().removeField(FIELD::OrigSendingTime);
    return sendRaw(message);
}

bool Session::sendRaw(Message &message, SEQNUM num)
{
    MsgType msgType;
    message.getHeader().getFieldIfSet(msgType);
    const bool admin = Message::isAdminMsgType(msgType);

    if (!prepareToSend(message, num, admin))
    {
        return false;
    }

    Locker l(m_mutex);
    return sendSequenced(message, num, admin);
}

bool Session::prepareToSend(Message &message, SEQNUM num, bool admin)
{
    // The application sees the message before it is sequenced, and without this session's lock.
    // Called under the lock, a callback that takes a lock of the application's own would deadlock
    // against a thread that holds that lock while it sends: each would wait for the other (#73).
    // The price is that toApp and toAdmin see no MsgSeqNum, except the explicit one of a gap fill.
    Header &header = message.getHeader();
    header.setField(m_sessionID.getBeginString());
    header.setField(m_sessionID.getSenderCompID());
    header.setField(m_sessionID.getTargetCompID());
    if (num)
    {
        header.setField(MsgSeqNum(num));
    }
    else
    {
        header.removeField(FIELD::MsgSeqNum);
    }
    insertSendingTime(header);

    try
    {
        if (admin)
        {
            m_application.toAdmin(message, m_sessionID);
        }
        else
        {
            // do not send application messages if they will just be cleared
            if (!isLoggedOn() && shouldSendReset())
            {
                return false;
            }

            try
            {
                m_application.toApp(message, m_sessionID);
            }
            catch (DoNotSend &)
            {
                return false;
            }
        }
    }
    catch (IOException &e)
    {
        m_state.onEvent(e.what());
        return false;
    }
    return true;
}

bool Session::sendSequenced(Message &message, SEQNUM num, bool admin)
{
    try
    {
        // prepareToSend set everything else in the header before the callback, as fill() did
        // before #73; what the callback changed stands.
        Header &header = message.getHeader();
        // LogoutTimeout counts from the Logout. A gap that the counterparty has filled meanwhile gives it more time
        // (only a gap fill comes with a num), an answer to its TestRequest does not (#352).
        if (!m_state.sentLogout() || num)
        {
            m_state.lastSentTime(m_timestamper());
        }
        header.setField(MsgSeqNum(num ? num : getExpectedSenderNum()));

        MsgType msgType;
        header.getFieldIfSet(msgType);
        // Serialise into a buffer this thread keeps, so a send does not allocate the message's size each
        // time (#162). Nothing holds the string past send(): the transports copy or write it, and the
        // stores copy or write it. A nested send on this thread, which nothing makes today, gets its own.
        static thread_local std::string threadBuffer;
        static thread_local bool threadBufferInUse = false;
        std::string localBuffer;
        const bool useThreadBuffer = !threadBufferInUse;
        std::string &messageString = useThreadBuffer ? threadBuffer : localBuffer;
        if (useThreadBuffer)
        {
            threadBufferInUse = true;
        }
        auto release = sg::make_scope_guard(
            [useThreadBuffer]()
            {
                if (useThreadBuffer)
                {
                    threadBufferInUse = false;
                }
            });
        messageString.clear();

        if (admin)
        {
            if (msgType == MsgType_Logon && !m_state.receivedReset())
            {
                ResetSeqNumFlag resetSeqNumFlag(false);
                message.getFieldIfSet(resetSeqNumFlag);

                if (resetSeqNumFlag)
                {
                    m_state.reset(m_timestamper());
                    message.getHeader().setField(MsgSeqNum(getExpectedSenderNum()));
                }
                m_state.sentReset(resetSeqNumFlag);
            }

            message.toString(messageString);

            if (!num)
            {
                persist(message, messageString);
            }

            if (msgType == MsgType_Logon || msgType == MsgType_Logout || msgType == MsgType_ResendRequest ||
                msgType == MsgType_SequenceReset || isLoggedOn())
            {
                send(messageString);
            }
        }
        else
        {
            // The state may have changed while toApp ran.
            if (!isLoggedOn() && shouldSendReset())
            {
                return false;
            }

            message.toString(messageString);

            if (!num)
            {
                persist(message, messageString);
            }

            if (isLoggedOn())
            {
                send(messageString);
            }
        }

        return true;
    }
    catch (IOException &e)
    {
        m_state.onEvent(e.what());
        return false;
    }
}

bool Session::setResponder(Responder *pR)
{
    bool ready = true;
    if (pR)
    {
        try
        {
            // reset() calls toAdmin and onLogout, which never run under the lock (#73).
            if (m_refreshOnLogon)
            {
                refresh();
            }
            const UtcTimeStamp now = m_timestamper();
            if (!checkSessionTime(now))
            {
                logSessionTimeReset(now, false);
                reset();
            }
        }
        catch (IOException &e)
        {
            m_state.onEvent(e.what());
            ready = false;
        }
        catch (const Exception &e) // out of toAdmin() for the Logout of that reset, on a transport's thread (#364)
        {
            m_state.onEvent(std::string("Unexpected error: ") + e.what());
            ready = false;
        }
    }

    Locker l(m_mutex);
    m_pResponder = ready ? pR : 0;
    return ready;
}

bool Session::send(const std::string &string)
{
    Locker l(m_mutex);

    if (!m_pResponder) [[unlikely]]
    {
        return false;
    }
    m_state.onOutgoing(string);
    return m_pResponder->send(string);
}

void Session::disconnect()
{
    bool loggedOut = false;
    {
        Locker l(m_mutex);

        if (m_pResponder)
        {
            m_state.onEvent("Disconnecting");

            m_pResponder->disconnect();
            m_pResponder = 0;
        }

        if (m_state.receivedLogon() || m_state.sentLogon())
        {
            m_state.receivedLogon(false);
            m_state.sentLogon(false);
            loggedOut = true;
        }
    }

    // Outside the lock, like every callback (#73); the flags were cleared under it, so of two
    // threads disconnecting at once only one reports the logout.
    if (loggedOut)
    {
        // The transports disconnect a session on threads of their own, where nothing would catch what this lets out.
        // The rest of the disconnect has to be done either way (#364).
        try
        {
            m_application.onLogout(m_sessionID);
        }
        catch (const Exception &e)
        {
            m_state.onEvent(std::string("Unexpected error: ") + e.what());
        }
    }

    Locker l(m_mutex);
    m_state.sentLogout(false);
    m_state.receivedReset(false);
    m_state.sentReset(false);
    m_state.clearQueue();
    m_state.logoutReason();
    if (m_resetOnDisconnect)
    {
        LOGEX(m_state.reset(m_timestamper()));
    }

    m_state.resendRange(0, 0);
}

bool Session::resend(Message &message)
{
    Header &header = message.getHeader();
    auto const &sendingTime = header.getField<SendingTime>();
    header.getField<MsgSeqNum>();
    insertOrigSendingTime(header, sendingTime);
    header.setField(PossDupFlag(true));
    insertSendingTime(header);

    try
    {
        m_application.toApp(message, m_sessionID);
        return true;
    }
    catch (DoNotSend &)
    {
        return false;
    }
}

void Session::persist(const Message &message, const std::string &messageString) EXCEPT(IOException)
{
    auto const &msgSeqNum = message.getHeader().getField<MsgSeqNum>();
    if (m_persistMessages)
    {
        m_state.set(msgSeqNum, messageString);
    }
    m_state.incrNextSenderMsgSeqNum();
}

void Session::generateLogon()
{
    Message logon = newMessage(MsgType(MsgType_Logon));

    logon.setField(EncryptMethod(0));
    // The last connection ran on the counterparty's interval if its Logon reset the sequence numbers unasked (#404).
    m_state.heartBtInt(HeartBtInt(m_ownHeartBtInt));
    logon.setField(m_state.heartBtInt());
    if (m_sessionID.isFIXT())
    {
        logon.setField(DefaultApplVerID(m_senderDefaultApplVerID));
    }
    if (m_refreshOnLogon)
    {
        refresh();
    }
    if (m_resetOnLogon)
    {
        m_state.reset(m_timestamper());
    }
    if (shouldSendReset())
    {
        logon.setField(ResetSeqNumFlag(true));
    }
    if (m_sendNextExpectedMsgSeqNum)
    {
        logon.setField(NextExpectedMsgSeqNum(getExpectedTargetNum()));
    }

    fill(logon.getHeader());
    m_state.lastReceivedTime(m_timestamper());
    m_state.testRequest(0);
    m_state.sentLogon(true);
    sendRaw(logon);
}

void Session::generateLogon(const Message &aLogon)
{
    Message logon = newMessage(MsgType(MsgType_Logon));

    logon.setField(EncryptMethod(0));
    if (m_sessionID.isFIXT())
    {
        logon.setField(DefaultApplVerID(m_senderDefaultApplVerID));
    }
    if (m_state.receivedReset())
    {
        logon.setField(ResetSeqNumFlag(true));
    }
    logon.setField(aLogon.getField<HeartBtInt>().field());
    if (m_sendNextExpectedMsgSeqNum)
    {
        logon.setField(NextExpectedMsgSeqNum(getExpectedTargetNum() +
                                             1)); // +1 because incoming Logon did not increment the target SeqNum yet
    }
    fill(logon.getHeader());
    sendRaw(logon);
    m_state.sentLogon(true);
}

void Session::generateResendRequest(const std::string &beginString, SEQNUM msgSeqNum)
{
    Message resendRequest = newMessage(MsgType(MsgType_ResendRequest));

    BeginSeqNo beginSeqNo(getExpectedTargetNum());
    EndSeqNo endSeqNo(msgSeqNum - 1);
    if (beginString >= FIX::BeginString_FIX42)
    {
        endSeqNo = 0;
    }
    else if (beginString <= FIX::BeginString_FIX41)
    {
        endSeqNo = 999999;
    }
    resendRequest.setField(beginSeqNo);
    resendRequest.setField(endSeqNo);
    fill(resendRequest.getHeader());
    sendRaw(resendRequest);

    m_state.onEvent("Sent ResendRequest FROM: " + SEQNUM_CONVERTOR::convert(beginSeqNo) +
                    " TO: " + SEQNUM_CONVERTOR::convert(endSeqNo));

    m_state.resendRange(beginSeqNo, msgSeqNum - 1);
}

Message Session::newSequenceReset(SEQNUM beginSeqNo, SEQNUM endSeqNo)
{
    Message sequenceReset = newMessage(MsgType(MsgType_SequenceReset));

    sequenceReset.getHeader().setField(PossDupFlag(true));
    sequenceReset.setField(NewSeqNo(endSeqNo));
    fill(sequenceReset.getHeader());

    insertOrigSendingTime(sequenceReset.getHeader(), sequenceReset.getHeader().getField<SendingTime>());
    sequenceReset.getHeader().setField(MsgSeqNum(beginSeqNo));
    sequenceReset.setField(GapFillFlag(true));
    return sequenceReset;
}

void Session::generateSequenceReset(SEQNUM beginSeqNo, SEQNUM endSeqNo)
{
    beginSeqNo = std::max<SEQNUM>(beginSeqNo, 1); // as in generateRetransmits() (#349)
    Message sequenceReset = newSequenceReset(beginSeqNo, endSeqNo);
    sendRaw(sequenceReset, beginSeqNo);
    m_state.onEvent("Sent SequenceReset TO: " + SEQNUM_CONVERTOR::convert(endSeqNo));
}

void Session::generateHeartbeat()
{
    Message heartbeat = newMessage(MsgType(MsgType_Heartbeat));

    fill(heartbeat.getHeader());
    sendRaw(heartbeat);
}

void Session::generateHeartbeat(const Message &testRequest)
{
    Message heartbeat = newMessage(MsgType(MsgType_Heartbeat));

    fill(heartbeat.getHeader());
    try
    {
        heartbeat.setField(testRequest.getField<TestReqID>().field());
    }
    catch (FieldNotFound &)
    {
    }

    sendRaw(heartbeat);
}

void Session::generateTestRequest(const std::string &id)
{
    Message testRequest = newMessage(MsgType(MsgType_TestRequest));

    fill(testRequest.getHeader());
    TestReqID testReqID(id);
    testRequest.setField(testReqID);

    sendRaw(testRequest);
}

void Session::generateReject(const Message &message, int err, int field)
{
    std::string beginString = m_sessionID.getBeginString();

    Message reject = newMessage(MsgType(MsgType_Reject));

    reject.reverseRoute(message.getHeader());
    fill(reject.getHeader());

    MsgSeqNum msgSeqNum;

    const std::string &msgType = message.getHeader().getField<MsgType>();
    if (message.getHeader().getFieldIfSet(msgSeqNum))
    {
        if (msgSeqNum.getString() != "")
        {
            reject.setField(RefSeqNum(msgSeqNum));
        }
    }

    if (beginString >= FIX::BeginString_FIX42)
    {
        if (!msgType.empty())
        {
            reject.setField(RefMsgType(msgType));
        }
        if ((beginString == FIX::BeginString_FIX42 && err <= SessionRejectReason_INVALID_MSGTYPE) ||
            beginString > FIX::BeginString_FIX42)
        {
            reject.setField(SessionRejectReason(err));
        }
    }
    if (msgType != MsgType_Logon && msgType != MsgType_SequenceReset && msgSeqNum == getExpectedTargetNum())
    {
        m_state.incrNextTargetMsgSeqNum();
    }

    const char *reason = 0;
    switch (err)
    {
    case SessionRejectReason_INVALID_TAG_NUMBER:
        reason = SessionRejectReason_INVALID_TAG_NUMBER_TEXT;
        break;
    case SessionRejectReason_REQUIRED_TAG_MISSING:
        reason = SessionRejectReason_REQUIRED_TAG_MISSING_TEXT;
        break;
    case SessionRejectReason_TAG_NOT_DEFINED_FOR_THIS_MESSAGE_TYPE:
        reason = SessionRejectReason_TAG_NOT_DEFINED_FOR_THIS_MESSAGE_TYPE_TEXT;
        break;
    case SessionRejectReason_TAG_SPECIFIED_WITHOUT_A_VALUE:
        reason = SessionRejectReason_TAG_SPECIFIED_WITHOUT_A_VALUE_TEXT;
        break;
    case SessionRejectReason_VALUE_IS_INCORRECT:
        reason = SessionRejectReason_VALUE_IS_INCORRECT_TEXT;
        break;
    case SessionRejectReason_INCORRECT_DATA_FORMAT_FOR_VALUE:
        reason = SessionRejectReason_INCORRECT_DATA_FORMAT_FOR_VALUE_TEXT;
        break;
    case SessionRejectReason_COMPID_PROBLEM:
        reason = SessionRejectReason_COMPID_PROBLEM_TEXT;
        break;
    case SessionRejectReason_SENDINGTIME_ACCURACY_PROBLEM:
        reason = SessionRejectReason_SENDINGTIME_ACCURACY_PROBLEM_TEXT;
        break;
    case SessionRejectReason_INVALID_MSGTYPE:
        reason = SessionRejectReason_INVALID_MSGTYPE_TEXT;
        break;
    case SessionRejectReason_TAG_APPEARS_MORE_THAN_ONCE:
        reason = SessionRejectReason_TAG_APPEARS_MORE_THAN_ONCE_TEXT;
        break;
    case SessionRejectReason_TAG_SPECIFIED_OUT_OF_REQUIRED_ORDER:
        reason = SessionRejectReason_TAG_SPECIFIED_OUT_OF_REQUIRED_ORDER_TEXT;
        break;
    case SessionRejectReason_INCORRECT_NUMINGROUP_COUNT_FOR_REPEATING_GROUP:
        reason = SessionRejectReason_INCORRECT_NUMINGROUP_COUNT_FOR_REPEATING_GROUP_TEXT;
        break;
    };

    if (reason && (field || err == SessionRejectReason_INVALID_TAG_NUMBER))
    {
        populateRejectReason(reject, field, reason);
        m_state.onEvent("Message " + msgSeqNum.getString() + " Rejected: " + reason + ":" +
                        SEQNUM_CONVERTOR::convert(field));
    }
    else if (reason)
    {
        populateRejectReason(reject, reason);
        m_state.onEvent("Message " + msgSeqNum.getString() + " Rejected: " + reason);
    }
    else
    {
        m_state.onEvent("Message " + msgSeqNum.getString() + " Rejected");
    }

    if (!m_state.receivedLogon())
    {
        throw std::runtime_error("Tried to send a reject while not logged on");
    }

    sendRaw(reject);
}

void Session::generateReject(const Message &message, const std::string &text, int field)
{
    std::string beginString = m_sessionID.getBeginString();

    Message reject = newMessage(MsgType(MsgType_Reject));

    reject.reverseRoute(message.getHeader());
    fill(reject.getHeader());

    const std::string &msgType = message.getHeader().getField<MsgType>();
    auto const &msgSeqNum = message.getHeader().getField<MsgSeqNum>();

    if (beginString >= FIX::BeginString_FIX42)
    {
        reject.setField(RefMsgType(msgType));
    }
    reject.setField(RefSeqNum(msgSeqNum));

    if (msgType != MsgType_Logon && msgType != MsgType_SequenceReset && msgSeqNum == getExpectedTargetNum())
    {
        m_state.incrNextTargetMsgSeqNum();
    }

    if (field != 0)
    {
        populateRejectReason(reject, field, text);
    }
    else
    {
        reject.setField(Text(text));
    }

    if (!m_state.receivedLogon())
    {
        throw std::runtime_error("Tried to send a reject while not logged on");
    }

    sendRaw(reject);
    m_state.onEvent("Message " + msgSeqNum.getString() + " Rejected: " + text);
}

namespace
{
// Whether a BusinessMessageReject in this ApplVerID defines RefApplVerID (1130): FIX 5.0 SP1 ("8") and
// later do; FIX 5.0 and the FIX 4.x versions do not. A value that is not a number gets no 1130, which
// keeps the reject valid under any dictionary.
bool rejectDefinesRefApplVerID(const std::string &applVerID)
{
    int version = 0;
    return IntConvertor::convert(applVerID, version) && version >= 8;
}
} // namespace

void Session::generateBusinessReject(const Message &message, int err, int field)
{
    Message reject = newMessage(MsgType(MsgType_BusinessMessageReject));
    auto const &msgSeqNum = message.getHeader().getField<MsgSeqNum>();

    // On FIXT, name the rejected message's version, its ApplVerID or else the counterparty's default, in
    // RefApplVerID (#173). DefaultApplVerID belongs to Logon alone, and a validating counterparty refused the
    // reject that carried it. BusinessMessageReject defines RefApplVerID only from FIX 5.0 SP1, so it is set
    // only when this reject goes out as SP1 or later: the counterparty reads it as our DefaultApplVerID.
    if (m_sessionID.isFIXT() && rejectDefinesRefApplVerID(m_senderDefaultApplVerID))
    {
        ApplVerID applVerID(m_targetDefaultApplVerID);
        message.getHeader().getFieldIfSet(applVerID);
        reject.setField(RefApplVerID(applVerID.getValue()));
    }
    fill(reject.getHeader());
    reject.setField(RefMsgType(message.getHeader().getField<MsgType>()));
    reject.setField(RefSeqNum(msgSeqNum));
    reject.setField(BusinessRejectReason(err));
    countReceived(message);

    const char *reason = 0;
    switch (err)
    {
    case BusinessRejectReason_OTHER:
        reason = BusinessRejectReason_OTHER_TEXT;
        break;
    case BusinessRejectReason_UNKNOWN_ID:
        reason = BusinessRejectReason_UNKNOWN_ID_TEXT;
        break;
    case BusinessRejectReason_UNKNOWN_SECURITY:
        reason = BusinessRejectReason_UNKNOWN_SECURITY_TEXT;
        break;
    case BusinessRejectReason_UNSUPPORTED_MESSAGE_TYPE:
        reason = BusinessRejectReason_UNSUPPORTED_MESSAGE_TYPE_TEXT;
        break;
    case BusinessRejectReason_APPLICATION_NOT_AVAILABLE:
        reason = BusinessRejectReason_APPLICATION_NOT_AVAILABLE_TEXT;
        break;
    case BusinessRejectReason_CONDITIONALLY_REQUIRED_FIELD_MISSING:
        reason = BusinessRejectReason_CONDITIONALLY_REQUIRED_FIELD_MISSING_TEXT;
        break;
    case BusinessRejectReason_NOT_AUTHORIZED:
        reason = BusinessRejectReason_NOT_AUTHORIZED_TEXT;
        break;
    case BusinessRejectReason_DELIVER_TO_FIRM_NOT_AVAILABLE_AT_THIS_TIME:
        reason = BusinessRejectReason_DELIVER_TO_FIRM_NOT_AVAILABLE_AT_THIS_TIME_TEXT;
        break;
    };

    if (reason && field)
    {
        populateRejectReason(reject, field, reason);
        m_state.onEvent("Message " + msgSeqNum.getString() + " Rejected: " + reason + ":" +
                        SEQNUM_CONVERTOR::convert(field));
    }
    else if (reason)
    {
        populateRejectReason(reject, reason);
        m_state.onEvent("Message " + msgSeqNum.getString() + " Rejected: " + reason);
    }
    else
    {
        m_state.onEvent("Message " + msgSeqNum.getString() + " Rejected");
    }

    sendRaw(reject);
}

void Session::generateLogout(const std::string &text)
{
    Message logout = newMessage(MsgType(MsgType_Logout));

    fill(logout.getHeader());
    if (text.length())
    {
        logout.setField(Text(text));
    }
    sendRaw(logout);

    // A disconnect() made while toAdmin() ran has cleared this already. Set after it, it would end the next connection.
    Locker l(m_mutex);
    if (m_pResponder)
    {
        m_state.sentLogout(true);
    }
}

void Session::populateRejectReason(Message &reject, int field, const std::string &text)
{
    const std::string &msgType = reject.getHeader().getField<MsgType>();

    if (msgType == MsgType_Reject && m_sessionID.getBeginString() >= FIX::BeginString_FIX42)
    {
        reject.setField(RefTagID(field));
        reject.setField(Text(text));
    }
    else
    {
        std::stringstream stream;
        stream << text << " (" << field << ")";
        reject.setField(Text(stream.str()));
    }
}

void Session::populateRejectReason(Message &reject, const std::string &text) { reject.setField(Text(text)); }

namespace
{
const std::string EMPTY_MSGTYPE;
}

bool Session::verify(const Message &msg, bool checkTooHigh, bool checkTooLow)
{
    const FieldBase *pMsgType = nullptr;
    SEQNUM msgSeqNum = 0;

    try
    {
        const Header &header = msg.getHeader();

        pMsgType = FIELD_GET_PTR(header, MsgType);
        const std::string &senderCompID = FIELD_GET_REF(header, SenderCompID);
        const std::string &targetCompID = FIELD_GET_REF(header, TargetCompID);
        const FieldBase *pSendingTime = FIELD_GET_PTR(header, SendingTime);

        if (checkTooHigh || checkTooLow)
        {
            msgSeqNum = FIELD_GET_REF(header, MsgSeqNum);
        }

        if (!validLogonState(MsgType::valueOf(*pMsgType)))
        {
            throw std::logic_error("Logon state is not valid for message");
        }

        if (!isGoodTime(*pSendingTime))
        {
            doBadTime(msg);
            return false;
        }
        if (!isCorrectCompID(senderCompID, targetCompID))
        {
            doBadCompID(msg);
            return false;
        }

        if (checkTooHigh && isTargetTooHigh(msgSeqNum))
        {
            doTargetTooHigh(msg);
            return false;
        }
        else if (checkTooLow && isTargetTooLow(msgSeqNum))
        {
            doTargetTooLow(msg);
            return false;
        }

        if ((checkTooHigh || checkTooLow) && m_state.resendRequested())
        {
            SessionState::ResendRange range = m_state.resendRange();

            if (msgSeqNum >= range.second)
            {
                m_state.onEvent("ResendRequest for messages FROM: " + SEQNUM_CONVERTOR::convert(range.first) +
                                " TO: " + SEQNUM_CONVERTOR::convert(range.second) + " has been satisfied.");
                m_state.resendRange(0, 0);
            }
        }
    }
    catch (std::exception &e)
    {
        m_state.onEvent(e.what());
        disconnect();
        return false;
    }

    m_state.lastReceivedTime(m_timestamper());
    m_state.testRequest(0);

    fromCallback(pMsgType ? MsgType::valueOf(*pMsgType) : EMPTY_MSGTYPE, msg, m_sessionID);
    return true;
}

bool Session::shouldSendReset()
{
    std::string beginString = m_sessionID.getBeginString();
    return beginString >= FIX::BeginString_FIX41 && (m_resetOnLogon || m_resetOnLogout || m_resetOnDisconnect) &&
           (getExpectedSenderNum() == 1) && (getExpectedTargetNum() == 1);
}

bool Session::validLogonState(const std::string &msgType)
{
    if (msgType == MsgType_Logon)
    {
        return !m_state.receivedLogon() || m_state.sentReset() || m_state.receivedReset() || m_state.sentLogout();
    }
    // Anything else follows the counterparty's Logon, or refuses ours.
    return m_state.receivedLogon() || (m_state.sentLogon() && (msgType == MsgType_Logout || msgType == MsgType_Reject));
}

void Session::fromCallback(const std::string &msgType, const Message &msg, const SessionID &sessionID)
{
    if (Message::isAdminMsgType(msgType))
    {
        m_application.fromAdmin(msg, m_sessionID);
    }
    else
    {
        m_application.fromApp(msg, m_sessionID);
    }
}

void Session::doBadTime(const Message &msg)
{
    generateReject(msg, SessionRejectReason_SENDINGTIME_ACCURACY_PROBLEM);
    generateLogout();
}

void Session::doBadCompID(const Message &msg)
{
    generateReject(msg, SessionRejectReason_COMPID_PROBLEM);
    generateLogout();
}

bool Session::doPossDup(const Message &msg)
{
    OrigSendingTime origSendingTime = m_timestamper();

    const Header &header = msg.getHeader();
    const std::string &msgType = header.getField<MsgType>();
    auto const &sendingTime = header.getField<SendingTime>();

    if (msgType != MsgType_SequenceReset)
    {
        if (!header.getFieldIfSet(origSendingTime))
        {
            generateReject(msg, SessionRejectReason_REQUIRED_TAG_MISSING, origSendingTime.getTag());
            return false;
        }

        if (origSendingTime > sendingTime)
        {
            generateReject(msg, SessionRejectReason_SENDINGTIME_ACCURACY_PROBLEM);
            generateLogout();
            return false;
        }
    }
    return true;
}

bool Session::doTargetTooLow(const Message &msg)
{
    const Header &header = msg.getHeader();
    PossDupFlag possDupFlag(false);
    header.getFieldIfSet(possDupFlag);
    auto const &msgSeqNum = header.getField<MsgSeqNum>();

    if (!possDupFlag)
    {
        std::stringstream stream;
        stream << "MsgSeqNum too low, expecting " << getExpectedTargetNum() << " but received " << msgSeqNum;
        generateLogout(stream.str());
        throw std::logic_error(stream.str());
    }

    return doPossDup(msg);
}

void Session::doTargetTooHigh(const Message &msg)
{
    const Header &header = msg.getHeader();
    const std::string &beginString = header.getField<BeginString>();
    const SEQNUM msgSeqNum = header.getField<MsgSeqNum>();

    m_state.onEvent("MsgSeqNum too high, expecting " + SEQNUM_CONVERTOR::convert(getExpectedTargetNum()) +
                    " but received " + SEQNUM_CONVERTOR::convert(msgSeqNum));

    m_state.queue(msgSeqNum, msg);

    if (m_state.resendRequested())
    {
        SessionState::ResendRange range = m_state.resendRange();

        if (!m_sendRedundantResendRequests && msgSeqNum >= range.first)
        {
            m_state.onEvent("Already sent ResendRequest FROM: " + SEQNUM_CONVERTOR::convert(range.first) +
                            " TO: " + SEQNUM_CONVERTOR::convert(range.second) + ".  Not sending another.");
            return;
        }
    }

    generateResendRequest(beginString, msgSeqNum);
}

// A message received moves the number expected on only if it is the one that was expected. If its number is another,
// one before it is missing, and would never be asked for if this one took its place (#384); or the session has been
// reset since, by a callback for this very message for one, and expects 1 again (#381).
void Session::countReceived(const Message &msg)
{
    const Header &header = msg.getHeader();
    SEQNUM number = 0;
    if (!header.isSetField(FIELD::MsgSeqNum) || !SEQNUM_CONVERTOR::convert(header.getField(FIELD::MsgSeqNum), number))
    {
        return;
    }

    Locker l(m_mutex);
    if (number == getExpectedTargetNum())
    {
        m_state.incrNextTargetMsgSeqNum();
    }
}

void Session::nextQueued(const UtcTimeStamp &now)
{
    while (nextQueued(getExpectedTargetNum(), now))
    {
    }
}

bool Session::nextQueued(SEQNUM num, const UtcTimeStamp &now)
{
    Message msg;

    if (m_state.retrieve(num, msg))
    {
        m_state.onEvent("Processing QUEUED message: " + SEQNUM_CONVERTOR::convert(num));
        const std::string &msgType = msg.getHeader().getField<MsgType>();
        if (msgType == MsgType_Logon || msgType == MsgType_ResendRequest)
        {
            m_state.incrNextTargetMsgSeqNum();
        }
        else
        {
            next(msg, now, true);
        }
        return true;
    }
    return false;
}

void Session::next(const std::string &msg, const UtcTimeStamp &now, bool queued)
{
    try
    {
        m_state.onIncoming(msg);
        const DataDictionary &sessionDD =
            m_dataDictionaryProvider.getSessionDataDictionary(m_sessionID.getBeginString());
        const DataDictionary &applicationDD =
            m_sessionID.isFIXT() ? m_dataDictionaryProvider.getApplicationDataDictionary(m_senderDefaultApplVerID)
                                 : sessionDD;

        // Parse into a Message this thread keeps: setString() clears it and keeps its field storage, where
        // a new Message per inbound message allocated and freed its field vectors every time (#167). The
        // Message handed on lives only for this call, as the temporary did; the inbound queue copies.
        // A nested call on this thread, which nothing makes today, gets its own.
        static thread_local Message threadMessage;
        static thread_local bool threadMessageInUse = false;
        if (threadMessageInUse)
        {
            next(Message(msg, sessionDD, applicationDD, m_validateLengthAndChecksum), now, queued);
            return;
        }
        threadMessageInUse = true;
        auto release = sg::make_scope_guard([]() { threadMessageInUse = false; });
        threadMessage.setString(msg, m_validateLengthAndChecksum, &sessionDD, &applicationDD);
        next(threadMessage, now, queued);
    }
    catch (InvalidMessage &e)
    {
        m_state.onEvent(e.what());

        try
        {
            if (identifyType(msg) == MsgType_Logon)
            {
                m_state.onEvent("Logon message is not valid");
                disconnect();
            }
        }
        catch (MessageParseError &)
        {
        }
        throw e;
    }
    catch (const Exception &e)
    {
        // Nothing expected this one, from the engine or from a callback. No thread of a transport handles it: it would
        // end the process, and every other session with it. It costs this connection, and the message is not counted
        // (#360).
        m_state.onEvent(std::string("Unexpected error: ") + e.what());
        LOGEX(disconnect());
    }
}

void Session::next(const Message &message, const UtcTimeStamp &now, bool queued)
{
    const Header &header = message.getHeader();
    bool isLogon = false;

    try
    {
        if (!checkSessionTime(now))
        {
            logSessionTimeReset(now, true);
            reset();
            return;
        }

        const std::string &msgType = FIELD_GET_REF(header, MsgType);
        isLogon = msgType == MsgType_Logon;
        // Asked before anything else about the message is; nextLogon() asks it of a Logon.
        if (!isLogon && !validLogonState(msgType))
        {
            m_state.onEvent("Logon state is not valid for message");
            disconnect();
            return;
        }

        // Without its number a message can be neither counted nor rejected, since a Reject has to name it, and the gap
        // it may leave is never filled. FIX asks for a Logout, which nobody is sent before their Logon (#394).
        SEQNUM number = 0;
        const bool hasNumber = header.isSetField(FIELD::MsgSeqNum);
        if (!hasNumber || !SEQNUM_CONVERTOR::convert(header.getField(FIELD::MsgSeqNum), number))
        {
            const std::string reason = hasNumber ? "MsgSeqNum is not a number" : "MsgSeqNum missing";
            m_state.onEvent(reason);
            if (m_state.receivedLogon())
            {
                generateLogout(reason);
            }
            disconnect();
            return;
        }

        const std::string &beginString = FIELD_GET_REF(header, BeginString);
        // make sure these fields are present
        FIELD_THROW_IF_NOT_FOUND(header, SenderCompID);
        FIELD_THROW_IF_NOT_FOUND(header, TargetCompID);

        if (beginString != m_sessionID.getBeginString())
        {
            throw UnsupportedVersion();
        }

        if (isLogon)
        {
            if (m_sessionID.isFIXT())
            {
                const std::string &applVerID = FIELD_GET_REF(message, DefaultApplVerID);
                setTargetDefaultApplVerID(applVerID);
            }
            else
            {
                setTargetDefaultApplVerID(Message::toApplVerID(beginString));
            }
        }

        const DataDictionary &sessionDataDictionary =
            m_dataDictionaryProvider.getSessionDataDictionary(m_sessionID.getBeginString());

        if (m_sessionID.isFIXT() && message.isApp())
        {
            ApplVerID applVerID = m_targetDefaultApplVerID;
            header.getFieldIfSet(applVerID);
            const DataDictionary &applicationDataDictionary =
                m_dataDictionaryProvider.getApplicationDataDictionary(applVerID);
            DataDictionary::validate(message, &sessionDataDictionary, &applicationDataDictionary);
        }
        else
        {
            sessionDataDictionary.validate(message);
        }

        if (isLogon)
        {
            nextLogon(message, now);
        }
        else if (msgType == MsgType_Heartbeat)
        {
            nextHeartbeat(message, now);
        }
        else if (msgType == MsgType_TestRequest)
        {
            nextTestRequest(message, now);
        }
        else if (msgType == MsgType_SequenceReset)
        {
            nextSequenceReset(message, now);
        }
        else if (msgType == MsgType_Logout)
        {
            nextLogout(message, now);
        }
        else if (msgType == MsgType_ResendRequest)
        {
            nextResendRequest(message, now);
        }
        else if (msgType == MsgType_Reject)
        {
            nextReject(message, now);
        }
        else
        {
            if (!verify(message))
            {
                return;
            }
            countReceived(message);
        }
    }
    catch (MessageParseError &e)
    {
        m_state.onEvent(e.what());
    }
    catch (RequiredTagMissing &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_REQUIRED_TAG_MISSING, e.field));
    }
    catch (FieldNotFound &e)
    {
        if (message.isApp() && header.getField(FIELD::BeginString) >= FIX::BeginString_FIX42)
        {
            LOGEX(generateBusinessReject(message, BusinessRejectReason_CONDITIONALLY_REQUIRED_FIELD_MISSING, e.field));
        }
        else
        {
            LOGEX(generateReject(message, SessionRejectReason_REQUIRED_TAG_MISSING, e.field));
            // Not asked of the header again: the MsgType may be the field that is missing (GHSA-xhr2-c7x2-r9r8).
            if (isLogon)
            {
                m_state.onEvent("Required field missing from logon");
                disconnect();
            }
        }
    }
    catch (InvalidTagNumber &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_INVALID_TAG_NUMBER, e.field));
    }
    catch (NoTagValue &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_TAG_SPECIFIED_WITHOUT_A_VALUE, e.field));
    }
    catch (TagNotDefinedForMessage &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_TAG_NOT_DEFINED_FOR_THIS_MESSAGE_TYPE, e.field));
    }
    catch (InvalidMessageType &)
    {
        LOGEX(generateReject(message, SessionRejectReason_INVALID_MSGTYPE));
    }
    catch (UnsupportedMessageType &)
    {
        if (header.getField(FIELD::BeginString) >= FIX::BeginString_FIX42)
        {
            LOGEX(generateBusinessReject(message, BusinessRejectReason_UNSUPPORTED_MESSAGE_TYPE));
        }
        else
        {
            LOGEX(generateReject(message, "Unsupported message type"));
        }
    }
    catch (OutOfOrderGroupMembers &e)
    {
        // Names the misplaced member rather than the count field: the count is
        // usually correct, and pointing at it sends the peer to the wrong place.
        LOGEX(generateReject(message, "Out of order repeating group members", e.field));
    }
    catch (EmbeddedSOH &e)
    {
        // Deliberately a Reject rather than the silent drop a garbled message
        // gets: the header parsed, so MsgSeqNum is known and the peer can be
        // told which field was truncated instead of inferring a gap later.
        LOGEX(generateReject(message, "Embedded SOH", e.field));
    }
    catch (TagOutOfOrder &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_TAG_SPECIFIED_OUT_OF_REQUIRED_ORDER, e.field));
    }
    catch (IncorrectDataFormat &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_INCORRECT_DATA_FORMAT_FOR_VALUE, e.field));
    }
    catch (IncorrectTagValue &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_VALUE_IS_INCORRECT, e.field));
    }
    catch (RepeatedTag &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_TAG_APPEARS_MORE_THAN_ONCE, e.field));
    }
    catch (RepeatingGroupCountMismatch &e)
    {
        LOGEX(generateReject(message, SessionRejectReason_INCORRECT_NUMINGROUP_COUNT_FOR_REPEATING_GROUP, e.field));
    }
    catch (InvalidMessage &e)
    {
        m_state.onEvent(e.what());
    }
    catch (RejectLogon &e)
    {
        m_state.onEvent(e.what());
        generateLogout(e.what());
        disconnect();
    }
    catch (UnsupportedVersion &)
    {
        // In a try of its own, as the clauses beside this one do not apply to it.
        try
        {
            if (header.getField(FIELD::MsgType) == MsgType_Logout)
            {
                nextLogout(message, now);
            }
            else if (!m_state.receivedLogon())
            {
                m_state.onEvent("Incorrect BeginString");
                disconnect();
            }
            else
            {
                generateLogout("Incorrect BeginString");
                countReceived(message);
            }
        }
        catch (Exception &e)
        {
            m_state.onEvent(e.what());
            disconnect();
        }
    }
    catch (IOException &e)
    {
        m_state.onEvent(e.what());
        disconnect();
    }

    // A Logon that did not log its counterparty on leaves the connection nothing to wait for.
    if (isLogon && !m_state.receivedLogon())
    {
        bool hasResponder;
        {
            Locker l(m_mutex);
            hasResponder = m_pResponder != 0;
        }
        if (hasResponder)
        {
            disconnect();
        }
    }

    if (!queued)
    {
        try
        {
            nextQueued(now);
        }
        catch (IOException &e)
        {
            m_state.onEvent(e.what());
            disconnect();
        }
    }

    if (isLoggedOn())
    {
        next(m_timestamper());
    }
}

bool Session::sendToTarget(Message &message, const std::string &qualifier) EXCEPT(SessionNotFound)
{
    try
    {
        SessionID sessionID = message.getSessionID(qualifier);
        return sendToTarget(message, sessionID);
    }
    catch (FieldNotFound &)
    {
        throw SessionNotFound();
    }
}

bool Session::sendToTarget(Message &message, const SessionID &sessionID) EXCEPT(SessionNotFound)
{
    message.setSessionID(sessionID);
    Session *pSession = lookupSession(sessionID);
    if (!pSession)
    {
        throw SessionNotFound();
    }
    return pSession->send(message);
}

bool Session::sendToTarget(Message &message, const SenderCompID &senderCompID, const TargetCompID &targetCompID,
                           const std::string &qualifier) EXCEPT(SessionNotFound)
{
    message.getHeader().setField(senderCompID);
    message.getHeader().setField(targetCompID);
    return sendToTarget(message, qualifier);
}

bool Session::sendToTarget(Message &message, const std::string &sender, const std::string &target,
                           const std::string &qualifier) EXCEPT(SessionNotFound)
{
    return sendToTarget(message, SenderCompID(sender), TargetCompID(target), qualifier);
}

std::set<SessionID> Session::getSessions()
{
    std::shared_lock lock(s_mutex);
    return s_sessionIDs;
}

bool Session::doesSessionExist(const SessionID &sessionID)
{
    std::shared_lock lock(s_mutex);
    return s_sessions.end() != s_sessions.find(sessionID);
}

Session *Session::lookupSession(const SessionID &sessionID)
{
    std::shared_lock lock(s_mutex);
    return lookupSession_locked(sessionID);
}

Session *Session::lookupSession_locked(const SessionID &sessionID)
{
    Sessions::iterator find = s_sessions.find(sessionID);
    if (find != s_sessions.end())
    {
        return find->second;
    }
    else
    {
        return nullptr;
    }
}

Session *Session::lookupSession(const std::string &string, bool reverse)
{
    Message message;
    if (!message.setStringHeader(string))
    {
        return nullptr;
    }

    try
    {
        const Header &header = message.getHeader();
        const std::string &beginString = FIELD_GET_REF(header, BeginString);
        const std::string &senderCompID = FIELD_GET_REF(header, SenderCompID);
        const std::string &targetCompID = FIELD_GET_REF(header, TargetCompID);

        if (reverse)
        {
            return lookupSession(SessionID(beginString, targetCompID, senderCompID));
        }

        return lookupSession(SessionID(beginString, senderCompID, targetCompID));
    }
    catch (FieldNotFound &)
    {
        return nullptr;
    }
}

bool Session::isSessionRegistered(const SessionID &sessionID)
{
    std::shared_lock lock(s_mutex);
    return isSessionRegistered_locked(sessionID);
}

bool Session::isSessionRegistered_locked(const SessionID &sessionID)
{
    return s_registered.end() != s_registered.find(sessionID);
}

Session *Session::registerSession(const SessionID &sessionID)
{
    std::unique_lock lock(s_mutex);
    Session *pSession = lookupSession_locked(sessionID);
    if (pSession == nullptr)
    {
        return nullptr;
    }
    if (isSessionRegistered_locked(sessionID))
    {
        return nullptr;
    }
    s_registered[sessionID] = pSession;
    return pSession;
}

void Session::unregisterSession(const SessionID &sessionID)
{
    std::unique_lock lock(s_mutex);
    s_registered.erase(sessionID);
}

size_t Session::numSessions()
{
    std::shared_lock lock(s_mutex);
    return s_sessions.size();
}

bool Session::addSession(Session &s)
{
    std::unique_lock lock(s_mutex);
    Sessions::iterator it = s_sessions.find(s.m_sessionID);
    if (it == s_sessions.end())
    {
        s_sessions[s.m_sessionID] = &s;
        s_sessionIDs.insert(s.m_sessionID);
        return true;
    }
    else
    {
        return false;
    }
}

void Session::removeSession(Session &s)
{
    // Only this session's own entries: another session object with the same ID must keep its.
    std::unique_lock lock(s_mutex);
    Sessions::iterator session = s_sessions.find(s.m_sessionID);
    if (session != s_sessions.end() && session->second == &s)
    {
        s_sessions.erase(session);
        s_sessionIDs.erase(s.m_sessionID);
    }
    Sessions::iterator registered = s_registered.find(s.m_sessionID);
    if (registered != s_registered.end() && registered->second == &s)
    {
        s_registered.erase(registered);
    }
}
} // namespace FIX
