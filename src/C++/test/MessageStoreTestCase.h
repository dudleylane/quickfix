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

#include <MessageStore.h>
#include <SessionID.h>
#include <fix42/ExecutionReport.h>
#include <fix42/Heartbeat.h>
#include <fix42/Logon.h>
#include <fix42/NewOrderSingle.h>

#include <functional>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"

namespace FIX
{
// A store's numbers, and its creation time to the second, which is all that some stores keep of it.
inline void checkNumbers(const MessageStore &store, SEQNUM sender, SEQNUM target, const UtcTimeStamp &created)
{
    CHECK(store.getNextSenderMsgSeqNum() == sender);
    CHECK(store.getNextTargetMsgSeqNum() == target);
    CHECK(UtcTimeStampConvertor::convert(store.getCreationTime()) == UtcTimeStampConvertor::convert(created));
}

// What one store of a session writes, its other stores read: one that opens later, and one that was open all along, as
// a standby's is, when it refreshes. The open one's session was just reset.
inline void checkAnotherStoreReadsTheNumbers(MessageStoreFactory &factory, const SessionID &sessionID,
                                             MessageStore &open)
{
    const SEQNUM max = std::numeric_limits<SEQNUM>::max();
    const UtcTimeStamp before = open.getCreationTime();
    UtcTimeStamp later = before;
    later += 3600;

    MessageStore *writer = factory.create(UtcTimeStamp::now(), sessionID);
    writer->reset(later);
    writer->setNextSenderMsgSeqNum(max - 1);
    writer->setNextTargetMsgSeqNum(max);
    factory.destroy(writer);

    SECTION("reload")
    {
        MessageStore *reopened = factory.create(UtcTimeStamp::now(), sessionID);
        checkNumbers(*reopened, max - 1, max, later);
        factory.destroy(reopened);
    }

    SECTION("refresh")
    {
        checkNumbers(open, 1, 1, before);
        open.refresh();
        checkNumbers(open, max - 1, max, later);
    }
}

// Every byte, and quotes and backslashes next to each other and last, come back as they were stored. A statement holds
// them only if they are escaped for the server it goes to, or bound to it.
inline void checkQuotesAndBackslashesComeBack(MessageStore &store)
{
    std::string everyByte;
    for (int byte = 0; byte < 256; ++byte)
    {
        everyByte += static_cast<char>(byte);
    }
    const std::vector<std::string> stored{everyByte, "58=' \" \\ \\' \\\" '' \"\" \\\\ ; --", "58='", "58=\"", "58=\\"};
    for (std::size_t i = 0; i < stored.size(); ++i)
    {
        CHECK(store.set(i + 1, stored[i]));
    }
    std::vector<std::string> messages;
    store.get(1, stored.size(), messages);
    CHECK(messages == stored);
}

// A refresh() that fails throws IOException and changes nothing. fail() makes it fail, until recover().
inline void checkAFailedRefreshKeepsTheNumbers(MessageStore &store, const std::function<void()> &fail,
                                               const std::function<void()> &recover)
{
    store.setNextSenderMsgSeqNum(3);
    store.setNextTargetMsgSeqNum(5);
    const UtcTimeStamp created = store.getCreationTime();

    fail();
    CHECK_THROWS_AS(store.refresh(), IOException);
    checkNumbers(store, 3, 5, created);
    recover();

    store.refresh();
    checkNumbers(store, 3, 5, created);
}

// A reset() that fails throws IOException and keeps the numbers and the creation time, so the reset is still due.
inline void checkAFailedResetChangesNothing(MessageStore &store, const std::function<void()> &fail,
                                            const std::function<void()> &recover)
{
    const std::vector<std::string> kept{"first", "second"};
    const auto messages = [&store]
    {
        std::vector<std::string> result;
        store.get(1, 9, result);
        return result;
    };
    store.set(1, kept[0]);
    store.set(2, kept[1]);
    store.setNextSenderMsgSeqNum(3);
    store.setNextTargetMsgSeqNum(5);
    const UtcTimeStamp created = store.getCreationTime();
    UtcTimeStamp later = created;
    later += 3600;

    fail();
    CHECK_THROWS_AS(store.reset(later), IOException);
    checkNumbers(store, 3, 5, created);
    recover();
    CHECK(messages() == kept);

    store.refresh();
    checkNumbers(store, 3, 5, created);
    store.reset(later);
    checkNumbers(store, 1, 1, later);
    CHECK(messages().empty());
    store.refresh();
    checkNumbers(store, 1, 1, later);
}
} // namespace FIX

#define CHECK_MESSAGE_STORE_SET_GET                                                                                    \
    FIX42::Logon logon;                                                                                                \
    logon.getHeader().setField(MsgSeqNum(1));                                                                          \
    object->set(1, logon.toString());                                                                                  \
                                                                                                                       \
    FIX42::Heartbeat heartbeat;                                                                                        \
    heartbeat.getHeader().setField(MsgSeqNum(2));                                                                      \
    object->set(2, heartbeat.toString());                                                                              \
                                                                                                                       \
    FIX42::NewOrderSingle newOrderSingle;                                                                              \
    newOrderSingle.getHeader().setField(MsgSeqNum(3));                                                                 \
    object->set(3, newOrderSingle.toString());                                                                         \
                                                                                                                       \
    std::vector<std::string> messages;                                                                                 \
    object->get(1, 3, messages);                                                                                       \
    CHECK(3U == messages.size());                                                                                      \
    CHECK(logon.toString() == messages[0]);                                                                            \
    CHECK(heartbeat.toString() == messages[1]);                                                                        \
    CHECK(newOrderSingle.toString() == messages[2]);                                                                   \
                                                                                                                       \
    object->get(4, 6, messages);                                                                                       \
    CHECK(0U == messages.size());                                                                                      \
                                                                                                                       \
    object->get(2, 6, messages);                                                                                       \
    CHECK(2U == messages.size());                                                                                      \
    CHECK(heartbeat.toString() == messages[0]);                                                                        \
    CHECK(newOrderSingle.toString() == messages[1]);

// A range returns every message stored in it, in order, wherever it begins: below the first stored message, at one, or
// in a gap between two (#305).
#define CHECK_MESSAGE_STORE_GET_RANGE                                                                                  \
    std::map<SEQNUM, std::string> stored;                                                                              \
    for (const SEQNUM seq : {5, 6, 7, 9})                                                                              \
    {                                                                                                                  \
        FIX42::Heartbeat heartbeat;                                                                                    \
        heartbeat.getHeader().setField(MsgSeqNum(seq));                                                                \
        stored[seq] = heartbeat.toString();                                                                            \
        object->set(seq, stored[seq]);                                                                                 \
    }                                                                                                                  \
                                                                                                                       \
    struct Range                                                                                                       \
    {                                                                                                                  \
        SEQNUM begin;                                                                                                  \
        SEQNUM end;                                                                                                    \
        std::vector<SEQNUM> expected;                                                                                  \
    };                                                                                                                 \
    const std::vector<Range> ranges = {{1, 10, {5, 6, 7, 9}}, {4, 10, {5, 6, 7, 9}},                                   \
                                       {5, 10, {5, 6, 7, 9}}, {6, 7, {6, 7}},                                          \
                                       {1, 7, {5, 6, 7}},     {1, 5, {5}},                                             \
                                       {8, 10, {9}},          {8, 8, {}},                                              \
                                       {10, 20, {}},          {1, 4, {}}};                                             \
    std::vector<std::string> messages;                                                                                 \
    for (const Range &range : ranges)                                                                                  \
    {                                                                                                                  \
        INFO("get(" << range.begin << ", " << range.end << ")");                                                       \
        std::vector<std::string> expected;                                                                             \
        for (const SEQNUM seq : range.expected)                                                                        \
        {                                                                                                              \
            expected.push_back(stored[seq]);                                                                           \
        }                                                                                                              \
        object->get(range.begin, range.end, messages);                                                                 \
        CHECK(expected == messages);                                                                                   \
    }

#define CHECK_MESSAGE_STORE_SET_GET_UINT64                                                                             \
    uint64_t max = std::numeric_limits<uint64_t>::max();                                                               \
    uint64_t first = max - uint64_t(2);                                                                                \
    uint64_t second = max - uint64_t(1);                                                                               \
    uint64_t third = max;                                                                                              \
                                                                                                                       \
    FIX42::Logon logon;                                                                                                \
    logon.getHeader().setField(MsgSeqNum(first));                                                                      \
    object->set(first, logon.toString());                                                                              \
                                                                                                                       \
    FIX42::Heartbeat heartbeat;                                                                                        \
    heartbeat.getHeader().setField(MsgSeqNum(second));                                                                 \
    object->set(second, heartbeat.toString());                                                                         \
                                                                                                                       \
    FIX42::NewOrderSingle newOrderSingle;                                                                              \
    newOrderSingle.getHeader().setField(MsgSeqNum(third));                                                             \
    object->set(third, newOrderSingle.toString());                                                                     \
                                                                                                                       \
    std::vector<std::string> messages;                                                                                 \
    object->get(first, third, messages);                                                                               \
    CHECK(3U == messages.size());                                                                                      \
    CHECK(logon.toString() == messages[0]);                                                                            \
    CHECK(heartbeat.toString() == messages[1]);                                                                        \
    CHECK(newOrderSingle.toString() == messages[2]);

#define CHECK_MESSAGE_STORE_SET_TWICE_WITH_QUOTE                                                                       \
    FIX42::ExecutionReport first;                                                                                      \
    first.setField(Text("first ' \" \\ text"));                                                                        \
    object->set(1, first.toString());                                                                                  \
                                                                                                                       \
    FIX42::ExecutionReport second;                                                                                     \
    second.setField(Text("second ' \" \\ text"));                                                                      \
    object->set(1, second.toString());                                                                                 \
                                                                                                                       \
    std::vector<std::string> stored;                                                                                   \
    object->get(1, 1, stored);                                                                                         \
    REQUIRE(1U == stored.size());                                                                                      \
    CHECK(second.toString() == stored[0]);

#define CHECK_MESSAGE_STORE_SET_GET_WITH_QUOTE                                                                         \
    FIX42::ExecutionReport singleQuote;                                                                                \
    singleQuote.setField(Text("Some Text"));                                                                           \
    object->set(1, singleQuote.toString());                                                                            \
                                                                                                                       \
    FIX42::ExecutionReport doubleQuote;                                                                                \
    doubleQuote.setField(Text("\"Some Text\""));                                                                       \
    object->set(2, doubleQuote.toString());                                                                            \
                                                                                                                       \
    FIX42::ExecutionReport bothQuote;                                                                                  \
    bothQuote.setField(Text("'\"Some Text\"'"));                                                                       \
    object->set(3, bothQuote.toString());                                                                              \
                                                                                                                       \
    FIX42::ExecutionReport escape;                                                                                     \
    escape.setField(Text("\\Some Text\\"));                                                                            \
    object->set(4, escape.toString());                                                                                 \
                                                                                                                       \
    std::vector<std::string> messages;                                                                                 \
    object->get(1, 4, messages);                                                                                       \
    CHECK(4U == messages.size());                                                                                      \
    CHECK(singleQuote.toString() == messages[0]);                                                                      \
    CHECK(doubleQuote.toString() == messages[1]);                                                                      \
    CHECK(bothQuote.toString() == messages[2]);                                                                        \
    CHECK(escape.toString() == messages[3]);

#define CHECK_MESSAGE_STORE_OTHER                                                                                      \
    object->setNextSenderMsgSeqNum(10);                                                                                \
    CHECK(10 == object->getNextSenderMsgSeqNum());                                                                     \
    object->setNextTargetMsgSeqNum(20);                                                                                \
    CHECK(20 == object->getNextTargetMsgSeqNum());                                                                     \
    object->incrNextSenderMsgSeqNum();                                                                                 \
    CHECK(11 == object->getNextSenderMsgSeqNum());                                                                     \
    object->incrNextTargetMsgSeqNum();                                                                                 \
    CHECK(21 == object->getNextTargetMsgSeqNum());

#define CHECK_MESSAGE_STORE_OTHER_UINT64                                                                               \
    uint64_t max = std::numeric_limits<uint64_t>::max();                                                               \
    uint64_t first = max - uint64_t(20);                                                                               \
    uint64_t second = max - uint64_t(10);                                                                              \
                                                                                                                       \
    object->setNextSenderMsgSeqNum(first);                                                                             \
    CHECK(first == object->getNextSenderMsgSeqNum());                                                                  \
    object->setNextTargetMsgSeqNum(second);                                                                            \
    CHECK(second == object->getNextTargetMsgSeqNum());                                                                 \
    object->incrNextSenderMsgSeqNum();                                                                                 \
    CHECK(first + uint64_t(1) == object->getNextSenderMsgSeqNum());                                                    \
    object->incrNextTargetMsgSeqNum();                                                                                 \
    CHECK(second + uint64_t(1) == object->getNextTargetMsgSeqNum());
