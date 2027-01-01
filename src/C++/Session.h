/* -*- C++ -*- */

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

#ifndef FIX_SESSION_H
#define FIX_SESSION_H

#ifdef _MSC_VER
#pragma warning(disable : 4503 4355 4786 4290)
#endif

#include "Application.h"
#include "DataDictionaryProvider.h"
#include "Fields.h"
#include "Log.h"
#include "Mutex.h"
#include "Responder.h"
#include "SessionID.h"
#include "SessionState.h"
#include "TimeRange.h"
#include <atomic>

#include <functional>
#include <map>
#include <queue>
#include <shared_mutex>
#include <utility>

namespace FIX
{
/// Maintains the state and implements the logic of a %FIX %session.
class Session
{
public:
    Session(std::move_only_function<UtcTimeStamp()> timestamper, Application &, MessageStoreFactory &,
            const SessionID &, const DataDictionaryProvider &, const TimeRange &, int heartBtInt,
            LogFactory *pLogFactory);
    /// The same, for a session that may be non-stop. One that is told so only later, with setIsNonStopSession(), has
    /// already reset a store from an earlier day here, as a daily session does (#292).
    Session(std::move_only_function<UtcTimeStamp()> timestamper, Application &, MessageStoreFactory &,
            const SessionID &, const DataDictionaryProvider &, const TimeRange &, int heartBtInt,
            LogFactory *pLogFactory, bool isNonStopSession);
    virtual ~Session();

    void logon()
    {
        m_state.enabled(true);
        m_state.logoutReason("");
    }
    void logout(const std::string &reason = "")
    {
        m_state.enabled(false);
        m_state.logoutReason(reason);
    }
    bool isEnabled() { return m_state.enabled(); }

    bool sentLogon() { return m_state.sentLogon(); }
    bool sentLogout() { return m_state.sentLogout(); }
    bool receivedLogon() { return m_state.receivedLogon(); }
    bool isLoggedOn() { return receivedLogon() && sentLogon(); }
    void reset() EXCEPT(IOException)
    {
        generateLogout();
        disconnect();
        m_state.reset(m_timestamper());
    }
    void refresh() EXCEPT(IOException) { m_state.refresh(); }
    void setNextSenderMsgSeqNum(SEQNUM num) EXCEPT(IOException) { m_state.setNextSenderMsgSeqNum(num); }
    void setNextTargetMsgSeqNum(SEQNUM num) EXCEPT(IOException)
    {
        // Queued messages and a pending resend range belong to the old numbering.
        m_state.setNextTargetMsgSeqNum(num);
        m_state.clearQueue();
        m_state.resendRange(0, 0);
    }

    const SessionID &getSessionID() const { return m_sessionID; }
    void setDataDictionaryProvider(const DataDictionaryProvider &dataDictionaryProvider)
    {
        m_dataDictionaryProvider = dataDictionaryProvider;
    }
    const DataDictionaryProvider &getDataDictionaryProvider() const { return m_dataDictionaryProvider; }

    static bool sendToTarget(Message &message, const std::string &qualifier = "") EXCEPT(SessionNotFound);
    static bool sendToTarget(Message &message, const SessionID &sessionID) EXCEPT(SessionNotFound);
    static bool sendToTarget(Message &, const SenderCompID &senderCompID, const TargetCompID &targetCompID,
                             const std::string &qualifier = "") EXCEPT(SessionNotFound);
    static bool sendToTarget(Message &message, const std::string &senderCompID, const std::string &targetCompID,
                             const std::string &qualifier = "") EXCEPT(SessionNotFound);

    static std::set<SessionID> getSessions();
    [[nodiscard]] static bool doesSessionExist(const SessionID &);
    [[nodiscard]] static Session *lookupSession(const SessionID &);
    [[nodiscard]] static Session *lookupSession(const std::string &, bool reverse = false);
    [[nodiscard]] static bool isSessionRegistered(const SessionID &);
    static Session *registerSession(const SessionID &);
    static void unregisterSession(const SessionID &);

    static size_t numSessions();

    bool isSessionTime(const UtcTimeStamp &now) { return m_sessionTime.isInRange(now); }
    bool isLogonTime(const UtcTimeStamp &now) { return m_logonTime.isInRange(now); }
    bool isInitiator() { return m_state.initiate(); }
    bool isAcceptor() { return !m_state.initiate(); }

    const TimeRange &getLogonTime() { return m_logonTime; }
    void setLogonTime(const TimeRange &value) { m_logonTime = value; }

    const std::string &getSenderDefaultApplVerID() { return m_senderDefaultApplVerID; }
    void setSenderDefaultApplVerID(const std::string &senderDefaultApplVerID)
    {
        m_senderDefaultApplVerID = senderDefaultApplVerID;
    }

    const std::string &getTargetDefaultApplVerID() { return m_targetDefaultApplVerID; }
    void setTargetDefaultApplVerID(const std::string &targetDefaultApplVerID)
    {
        m_targetDefaultApplVerID = targetDefaultApplVerID;
    }

    bool getSendRedundantResendRequests() { return m_sendRedundantResendRequests; }
    void setSendRedundantResendRequests(bool value) { m_sendRedundantResendRequests = value; }

    bool getCheckCompId() { return m_checkCompId; }
    void setCheckCompId(bool value) { m_checkCompId = value; }

    bool getCheckLatency() { return m_checkLatency; }
    void setCheckLatency(bool value) { m_checkLatency = value; }

    int getMaxLatency() { return m_maxLatency; }
    void setMaxLatency(int value) { m_maxLatency = value; }

    int getLogonTimeout() { return m_state.logonTimeout(); }
    void setLogonTimeout(int value) { m_state.logonTimeout(value); }

    int getLogoutTimeout() { return m_state.logoutTimeout(); }
    void setLogoutTimeout(int value) { m_state.logoutTimeout(value); }

    bool getResetOnLogon() { return m_resetOnLogon; }
    void setResetOnLogon(bool value) { m_resetOnLogon = value; }

    bool getResetOnLogout() { return m_resetOnLogout; }
    void setResetOnLogout(bool value) { m_resetOnLogout = value; }

    bool getResetOnDisconnect() { return m_resetOnDisconnect; }
    void setResetOnDisconnect(bool value) { m_resetOnDisconnect = value; }

    bool getRefreshOnLogon() { return m_refreshOnLogon; }
    void setRefreshOnLogon(bool value) { m_refreshOnLogon = value; }

    bool getMillisecondsInTimeStamp() { return (m_timestampPrecision == 3); }
    void setMillisecondsInTimeStamp(bool value)
    {
        if (value)
        {
            m_timestampPrecision = 3;
        }
        else
        {
            m_timestampPrecision = 0;
        }
    }
    int getTimestampPrecision() { return m_timestampPrecision; }
    void setTimestampPrecision(int precision)
    {
        if (precision < 0 || precision > 9)
        {
            return;
        }

        m_timestampPrecision = precision;
    }
    int getSupportedTimestampPrecision()
    {
        return supportsSubSecondTimestamps(m_sessionID.getBeginString()) ? m_timestampPrecision.load() : 0;
    }
    static bool supportsSubSecondTimestamps(const std::string &beginString)
    {
        if (beginString == BeginString_FIXT11)
        {
            return true;
        }
        else
        {
            return beginString >= BeginString_FIX42;
        }
    }

    bool getPersistMessages() { return m_persistMessages; }
    void setPersistMessages(bool value) { m_persistMessages = value; }

    bool getValidateLengthAndChecksum() { return m_validateLengthAndChecksum; }
    void setValidateLengthAndChecksum(bool value) { m_validateLengthAndChecksum = value; }

    bool getSendNextExpectedMsgSeqNum() { return m_sendNextExpectedMsgSeqNum; }
    void setSendNextExpectedMsgSeqNum(bool value) { m_sendNextExpectedMsgSeqNum = value; }

    bool getIsNonStopSession() const { return m_isNonStopSession; }
    void setIsNonStopSession(bool value) { m_isNonStopSession = value; }

    const std::set<std::string> &getAllowedRemoteAddresses() const { return m_allowedRemoteAddresses; }
    void setAllowedRemoteAddresses(const std::set<std::string> &value) { m_allowedRemoteAddresses = value; }
    bool inAllowedRemoteAddresses(const std::string &value) const
    {
        return (m_allowedRemoteAddresses.cend() != m_allowedRemoteAddresses.find(value));
    }

    /// Gives the session the connection it sends on, or takes it away with a null one. The store is brought up to date
    /// for a new connection: RefreshOnLogon reads it again, and a change of session time resets it. Returns false if it
    /// cannot be, with the reason in the session's log: the session is then left without a connection, and the caller
    /// must not serve it on this one.
    bool setResponder(Responder *pR);

    bool send(Message &);
    void next(const UtcTimeStamp &now);
    void next(const std::string &, const UtcTimeStamp &now, bool queued = false);
    void next(const Message &, const UtcTimeStamp &now, bool queued = false);
    void disconnect();

    SEQNUM getExpectedSenderNum() { return m_state.getNextSenderMsgSeqNum(); }
    SEQNUM getExpectedTargetNum() { return m_state.getNextTargetMsgSeqNum(); }

    Log *getLog() { return &m_state; }
    const MessageStore *getStore() { return &m_state; }

private:
    typedef std::map<SessionID, Session *> Sessions;
    typedef std::set<SessionID> SessionIDs;

    /// One message of a retransmission: a gap fill still to be sequenced with its explicit
    /// number, or (gapFillSeqNum 0) a resent application message ready to go.
    struct Retransmit
    {
        Message message;
        SEQNUM gapFillSeqNum;
        std::string event;
    };

    static bool addSession(Session &);
    static void removeSession(Session &);

    bool send(const std::string &);
    bool sendRaw(Message &, SEQNUM msgSeqNum = 0);
    bool prepareToSend(Message &, SEQNUM msgSeqNum, bool admin);
    bool sendSequenced(Message &, SEQNUM msgSeqNum, bool admin);
    bool resend(Message &message);
    void persist(const Message &, const std::string &) EXCEPT(IOException);

    void insertSendingTime(Header &);
    void insertOrigSendingTime(Header &, const UtcTimeStamp &now);
    void fill(Header &);

    bool isGoodTime(const FieldBase &sendingTime)
    {
        if (!m_checkLatency)
        {
            return true;
        }
        return labs(m_timestamper() - SendingTime::valueOf(sendingTime)) <= m_maxLatency;
    }
    bool checkSessionTime(const UtcTimeStamp &now)
    {
        if (getIsNonStopSession())
        {
            return true;
        }
        UtcTimeStamp creationTime = m_state.getCreationTime();
        return m_sessionTime.isInSameRange(now, creationTime);
    }
    // Says why the session is about to reset for its session time: reset() logs at most "Disconnecting" (#188).
    void logSessionTimeReset(const UtcTimeStamp &now, bool droppingMessage);
    bool isTargetTooHigh(SEQNUM msgSeqNum) { return msgSeqNum > (m_state.getNextTargetMsgSeqNum()); }
    bool isTargetTooLow(SEQNUM msgSeqNum) { return msgSeqNum < (m_state.getNextTargetMsgSeqNum()); }
    bool isCorrectCompID(const std::string &senderCompID, const std::string &targetCompID)
    {
        if (!m_checkCompId)
        {
            return true;
        }

        return m_sessionID.getSenderCompID().getValue() == targetCompID &&
               m_sessionID.getTargetCompID().getValue() == senderCompID;
    }
    bool shouldSendReset();

    bool validLogonState(const std::string &msgType);
    void fromCallback(const std::string &msgType, const Message &msg, const SessionID &sessionID);

    void doBadTime(const Message &msg);
    void doBadCompID(const Message &msg);
    bool doPossDup(const Message &msg);
    bool doTargetTooLow(const Message &msg);
    void doTargetTooHigh(const Message &msg);
    void countReceived(const Message &msg);
    void nextQueued(const UtcTimeStamp &now);
    bool nextQueued(SEQNUM num, const UtcTimeStamp &now);

    void nextLogon(const Message &, const UtcTimeStamp &now);
    void nextHeartbeat(const Message &, const UtcTimeStamp &now);
    void nextTestRequest(const Message &, const UtcTimeStamp &now);
    void nextLogout(const Message &, const UtcTimeStamp &now);
    void nextReject(const Message &, const UtcTimeStamp &now);
    void nextSequenceReset(const Message &, const UtcTimeStamp &now);
    void nextResendRequest(const Message &, const UtcTimeStamp &now);

    void generateLogon();
    void generateLogon(const Message &);
    void generateResendRequest(const std::string &, SEQNUM);
    Message newSequenceReset(SEQNUM, SEQNUM);
    void generateSequenceReset(SEQNUM, SEQNUM);
    void generateRetransmits(SEQNUM beginSeqNo, SEQNUM endSeqNo);
    void generateHeartbeat();
    void generateHeartbeat(const Message &);
    void generateTestRequest(const std::string &);
    void generateReject(const Message &, int err, int field = 0);
    void generateReject(const Message &, const std::string &text, int field = 0);
    void generateBusinessReject(const Message &, int err, int field = 0);
    void generateLogout(const std::string &text = "");

    void populateRejectReason(Message &, int field, const std::string &text);
    void populateRejectReason(Message &, const std::string &text);

    bool verify(const Message &msg, bool checkTooHigh = true, bool checkTooLow = true);

    Message newMessage(const MsgType &msgType) const;

    std::move_only_function<UtcTimeStamp()> m_timestamper;
    Application &m_application;
    SessionID m_sessionID;
    TimeRange m_sessionTime;
    TimeRange m_logonTime;

    std::string m_senderDefaultApplVerID;
    std::string m_targetDefaultApplVerID;
    // Settable at run time from any thread -- an application, or the HTTP admin
    // server -- while the session's own thread reads them, so atomic, like
    // SessionState's equivalents.
    std::atomic<bool> m_sendRedundantResendRequests;
    std::atomic<bool> m_checkCompId;
    std::atomic<bool> m_checkLatency;
    std::atomic<int> m_maxLatency;
    std::atomic<bool> m_resetOnLogon;
    std::atomic<bool> m_resetOnLogout;
    std::atomic<bool> m_resetOnDisconnect;
    std::atomic<bool> m_refreshOnLogon;
    std::atomic<int> m_timestampPrecision;
    std::atomic<bool> m_persistMessages;
    std::atomic<bool> m_validateLengthAndChecksum;
    std::atomic<bool> m_sendNextExpectedMsgSeqNum;
    std::atomic<bool> m_isNonStopSession;
    // The interval that an initiator was given, with which each of its connections begins (#404). It takes four bytes
    // that were unused, so the class layout is as it was.
    const int m_ownHeartBtInt;
    std::set<std::string> m_allowedRemoteAddresses;

    SessionState m_state;
    DataDictionaryProvider m_dataDictionaryProvider;
    MessageStoreFactory &m_messageStoreFactory;
    LogFactory *m_pLogFactory;
    Responder *m_pResponder;
    Mutex m_mutex;

    static Session *lookupSession_locked(const SessionID &);
    static bool isSessionRegistered_locked(const SessionID &);

    static Sessions s_sessions;
    static SessionIDs s_sessionIDs;
    static Sessions s_registered;
    static std::shared_mutex s_mutex;
};
} // namespace FIX

#endif // FIX_SESSION_H
