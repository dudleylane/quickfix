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

#ifdef HAVE_POSTGRESQL

#include "MessageStoreTestCase.h"
#include "TestHelper.h"
#include <PostgreSQLStore.h>

#include "catch_amalgamated.hpp"

using namespace FIX;

struct postgreSQLStoreFixture
{
    postgreSQLStoreFixture(bool reset) : factory(TestSettings::sessionSettings.get())
    {
        SessionID sessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST"));

        try
        {
            object = factory.create(UtcTimeStamp::now(), sessionID);
        }
        catch (std::exception &e)
        {
            std::cerr << e.what() << std::endl;
            throw;
        }

        if (reset)
        {
            object->reset(UtcTimeStamp::now());
        }

        this->resetAfter = reset;
    }

    ~postgreSQLStoreFixture() { factory.destroy(object); }

    PostgreSQLStoreFactory factory;
    MessageStore *object;
    bool resetAfter;
};

struct noResetPostgreSQLStoreFixture : postgreSQLStoreFixture
{
    noResetPostgreSQLStoreFixture() : postgreSQLStoreFixture(false) {}
};

struct resetPostgreSQLStoreFixture : postgreSQLStoreFixture
{
    resetPostgreSQLStoreFixture() : postgreSQLStoreFixture(true) {}
};

TEST_CASE_METHOD(resetPostgreSQLStoreFixture,
                 "resetPostgreSQLStoreTests"){SECTION("setGet"){CHECK_MESSAGE_STORE_SET_GET}

                                              SECTION("getRangeWhereverItBegins"){CHECK_MESSAGE_STORE_GET_RANGE}

                                              SECTION("setGetUint64"){CHECK_MESSAGE_STORE_SET_GET_UINT64}

                                              SECTION("setGetWithQuote"){CHECK_MESSAGE_STORE_SET_GET_WITH_QUOTE}

                                              SECTION("setTwiceWithQuote"){CHECK_MESSAGE_STORE_SET_TWICE_WITH_QUOTE}

                                              SECTION("other"){CHECK_MESSAGE_STORE_OTHER}

                                              SECTION("otherUint64"){CHECK_MESSAGE_STORE_OTHER_UINT64}

                                              SET_SEQUENCE_NUMBERS}

TEST_CASE_METHOD(noResetPostgreSQLStoreFixture, "noResetPostgreSQLStoreTests")
{
    SECTION("reload"){CHECK_MESSAGE_STORE_RELOAD}

    SECTION("refresh")
    {
        CHECK_MESSAGE_STORE_REFRESH
    }
}

TEST_CASE_METHOD(resetPostgreSQLStoreFixture, "PostgreSQLStoreMessageTests")
{
    std::vector<std::string> messages;

    SECTION("aMessageOverSixtyFourKilobytesComesBackWhole")
    {
        const std::string message(70000, 'x');
        CHECK(object->set(1, message));
        object->get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK(message == messages[0]);
    }

    SECTION("aMessageHoldingANulComesBackWhole")
    {
        std::string message = "8=FIX.4.2\x01"
                              "95=3\x01"
                              "96=a";
        message.push_back('\0');
        message += "b\x01"
                   "10=000\x01";
        CHECK(object->set(1, message));
        object->get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK(message == messages[0]);
    }

    SECTION("aMessageHoldingAByteInvalidInUtf8ComesBackWhole")
    {
        const std::string message = "8=FIX.4.2\x01"
                                    "58=caf\xFC\x01"
                                    "10=000\x01";
        CHECK(object->set(1, message));
        object->get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK(message == messages[0]);
    }

    SECTION("aMessageHoldingEveryByteComesBackWhole")
    {
        const auto length = GENERATE(as<size_t>{}, 1, 256, 70000);
        std::string message(length, '\0');
        for (size_t i = 0; i < length; ++i)
        {
            message[i] = static_cast<char>(i);
        }
        CHECK(object->set(1, message));
        object->get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK(message.size() == messages[0].size());
        CHECK(message == messages[0]);
    }

    SECTION("aMessageComesBackWholeWhereABackslashEscapes")
    {
        // On a server that takes a backslash for an escape, as in PostgreSQLLogTests.
        Dictionary escaping = TestSettings::sessionSettings.get();
        escaping.setString(POSTGRESQL_STORE_DATABASE,
                           "dbname=" + escaping.getString(POSTGRESQL_STORE_DATABASE) +
                               " options='-c standard_conforming_strings=off -c escape_string_warning=off'");
        PostgreSQLStoreFactory escapingFactory(escaping);
        MessageStore *store = escapingFactory.create(
            UtcTimeStamp::now(), SessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST")));
        checkQuotesAndBackslashesComeBack(*store);
        escapingFactory.destroy(store);
    }

    SECTION("aMessageTheServerRefusesThrows")
    {
        // libpq takes a whole connection string as the database name. Reporting success turns a resend into a gap fill.
        Dictionary refusing = TestSettings::sessionSettings.get();
        refusing.setString(POSTGRESQL_STORE_DATABASE, "dbname=" + refusing.getString(POSTGRESQL_STORE_DATABASE) +
                                                          " options='-c default_transaction_read_only=on'");
        PostgreSQLStoreFactory refusingFactory(refusing);
        MessageStore *store = refusingFactory.create(
            UtcTimeStamp::now(), SessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST")));
        CHECK_THROWS_AS(store->set(1, "refused"), IOException);
        refusingFactory.destroy(store);

        object->get(1, 1, messages);
        CHECK(messages.empty());
    }

    SECTION("aSettingThatCannotBeAPortIsAConfigError")
    {
        Dictionary refused = TestSettings::sessionSettings.get();
        refused.setString(POSTGRESQL_STORE_PORT, GENERATE("-1", "65536", "not a number"));
        PostgreSQLStoreFactory refusedFactory(refused);
        CHECK_THROWS_AS(
            refusedFactory.create(UtcTimeStamp::now(),
                                  SessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST"))),
            ConfigError);
    }

    SECTION("aSessionTheDatabaseCannotHoldIsAConfigError")
    {
        // A CompID longer than its column, so the session's row cannot be made. A sanitizer build is what sees a
        // connection this leaves behind: no destructor runs after a constructor throws.
        CHECK_THROWS_AS(
            factory.create(UtcTimeStamp::now(),
                           SessionID(BeginString("FIX.4.2"), SenderCompID(std::string(65, 'x')), TargetCompID("TEST"))),
            ConfigError);
    }

    SECTION("aStoreThatFailsToStartLeavesAPooledConnectionToTheStoresUsingIt")
    {
        const Dictionary settings = TestSettings::sessionSettings.get();
        const DatabaseConnectionID id(
            settings.getString(POSTGRESQL_STORE_DATABASE), settings.getString(POSTGRESQL_STORE_USER),
            settings.getString(POSTGRESQL_STORE_PASSWORD), settings.getString(POSTGRESQL_STORE_HOST),
            settings.has(POSTGRESQL_STORE_PORT) ? settings.getInt(POSTGRESQL_STORE_PORT) : 0);
        PostgreSQLConnectionPool pool(true);
        PostgreSQLStore store(UtcTimeStamp::now(),
                              SessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST")), id,
                              &pool);
        CHECK_THROWS_AS(
            PostgreSQLStore(UtcTimeStamp::now(),
                            SessionID(BeginString("FIX.4.2"), SenderCompID(std::string(65, 'x')), TargetCompID("TEST")),
                            id, &pool),
            ConfigError);
        CHECK(store.set(1, "still connected"));
        store.get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK("still connected" == messages[0]);
    }

    SECTION("aFailedRefreshOrResetKeepsTheNumbers")
    {
        // The store's connection waits a tenth of a second for a table that another connection has locked. libpq takes
        // a whole connection string as the database name.
        const Dictionary settings = TestSettings::sessionSettings.get();
        Dictionary impatient = settings;
        impatient.setString(POSTGRESQL_STORE_DATABASE, "dbname=" + settings.getString(POSTGRESQL_STORE_DATABASE) +
                                                           " options='-c lock_timeout=100'");
        PostgreSQLStoreFactory impatientFactory(impatient);
        MessageStore *store = impatientFactory.create(
            UtcTimeStamp::now(), SessionID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST")));
        PostgreSQLConnection other(
            settings.getString(POSTGRESQL_STORE_DATABASE), settings.getString(POSTGRESQL_STORE_USER),
            settings.getString(POSTGRESQL_STORE_PASSWORD), settings.getString(POSTGRESQL_STORE_HOST),
            static_cast<unsigned short>(settings.has(POSTGRESQL_STORE_PORT) ? settings.getInt(POSTGRESQL_STORE_PORT)
                                                                            : 0));
        const auto execute = [&other](const std::string &sql)
        {
            PostgreSQLQuery query(sql);
            CHECK(other.execute(query));
        };
        const auto lock = [&execute] { execute("BEGIN; LOCK TABLE sessions"); };
        const auto unlock = [&execute] { execute("ROLLBACK"); };
        checkAFailedRefreshKeepsTheNumbers(*store, lock, unlock);
        checkAFailedResetKeepsTheNumbers(*store, lock, unlock);
        impatientFactory.destroy(store);
    }

    SECTION("settingAgainReplacesAndAddsNoRow")
    {
        CHECK(object->set(1, "first"));
        CHECK(object->set(1, "second"));
        object->get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK("second" == messages[0]);
    }

    SECTION("aSessionIDCanHoldAnApostrophe")
    {
        const SessionID apostrophe(BeginString("FIX.4.2"), SenderCompID("O'NEIL"), TargetCompID("T'EST"), "Q'UAL");
        MessageStore *store = factory.create(UtcTimeStamp::now(), apostrophe);
        store->reset(UtcTimeStamp::now());
        CHECK(store->set(1, "first"));
        CHECK(store->set(1, "stored"));
        store->setNextSenderMsgSeqNum(5);
        store->setNextTargetMsgSeqNum(7);
        store->get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK("stored" == messages[0]);
        factory.destroy(store);

        store = factory.create(UtcTimeStamp::now(), apostrophe);
        CHECK(5 == store->getNextSenderMsgSeqNum());
        CHECK(7 == store->getNextTargetMsgSeqNum());
        store->reset(UtcTimeStamp::now());
        factory.destroy(store);
    }

    SECTION("aQualifiedSessionKeepsItsOwnMessages")
    {
        SessionID qualifiedID(BeginString("FIX.4.2"), SenderCompID("SETGET"), TargetCompID("TEST"), "QUALIFIED");
        MessageStore *qualified = factory.create(UtcTimeStamp::now(), qualifiedID);
        qualified->reset(UtcTimeStamp::now());
        CHECK(object->set(1, "plain"));
        CHECK(qualified->set(1, "qualified"));
        qualified->setNextSenderMsgSeqNum(5);

        object->get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK("plain" == messages[0]);
        qualified->get(1, 1, messages);
        REQUIRE(1U == messages.size());
        CHECK("qualified" == messages[0]);
        CHECK(1 == object->getNextSenderMsgSeqNum());

        factory.destroy(qualified);
    }

    SET_SEQUENCE_NUMBERS
}

#endif
