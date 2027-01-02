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

#include <Application.h>
#include <MessageStore.h>
#include <Session.h>
#include <SessionFactory.h>

#include "TestHelper.h"

#include "catch_amalgamated.hpp"

#include <cstdlib>
#include <ctime>
#include <string>
#include <utility>
#include <vector>

using namespace FIX;

namespace
{
// Gives each session a store three days old with sequence numbers and a message in it, as a restarted process finds.
struct EarlierDayStoreFactory : public MessageStoreFactory
{
    MessageStore *create(const UtcTimeStamp &now, const SessionID &) override
    {
        UtcTimeStamp created = now;
        created += -3 * 24 * 60 * 60;
        MessageStore *store = new MemoryStore(created);
        store->setNextSenderMsgSeqNum(7);
        store->setNextTargetMsgSeqNum(5);
        store->set(6, "the last message sent");
        return store;
    }
    void destroy(MessageStore *store) override { delete store; }
};
} // namespace

namespace
{
using Settings = std::vector<std::pair<const char *, const char *>>;

// Whether a session that is made with these settings, all day long unless they say otherwise, is within its logon time
// at noon on Sunday, Thursday and Friday.
std::vector<bool> loggedOnAtNoon(const Settings &more)
{
    NullApplication application;
    MemoryStoreFactory messageStoreFactory;
    SessionFactory object(application, messageStoreFactory, 0);
    Dictionary settings;
    settings.setString(CONNECTION_TYPE, "acceptor");
    settings.setString(USE_DATA_DICTIONARY, "N");
    settings.setString(START_TIME, "00:00:00");
    settings.setString(END_TIME, "23:59:59");
    for (const auto &[key, value] : more)
    {
        settings.setString(key, value);
    }
    Session *session = object.create(SessionID("FIX.4.2", "SENDER", "DAYS"), settings);
    const std::vector<bool> loggedOn = {session->isLogonTime(UtcTimeStamp(12, 0, 0, 27, 12, 2026)),
                                        session->isLogonTime(UtcTimeStamp(12, 0, 0, 31, 12, 2026)),
                                        session->isLogonTime(UtcTimeStamp(12, 0, 0, 1, 1, 2027))};
    object.destroy(session);
    return loggedOn;
}
} // namespace

// Each day has a default of its own, whichever of the others are set (#353).
TEST_CASE("SessionFactoryDayTests")
{
    using Noons = std::vector<bool>;
    const Settings week = {{START_DAY, "sunday"}, {END_DAY, "friday"}};
    const auto weekWith = [&week](Settings more)
    {
        more.insert(more.begin(), week.begin(), week.end());
        return more;
    };
    const auto refused = [](const Settings &settings, const std::string &why)
    {
        CHECK_THROWS_MATCHES(loggedOnAtNoon(settings), ConfigError,
                             Catch::Matchers::Message("Configuration failed: " + why));
    };

    SECTION("aWeekLongSessionReadsEachDayOnItsOwn")
    {
        CHECK(loggedOnAtNoon(week) == Noons{true, true, true});
        CHECK(loggedOnAtNoon(weekWith({{LOGOUT_DAY, "thursday"}})) == Noons{true, true, false});
        CHECK(loggedOnAtNoon(weekWith({{LOGON_DAY, "monday"}})) == Noons{false, true, true});
        CHECK(loggedOnAtNoon(weekWith({{LOGON_DAY, "monday"}, {LOGOUT_DAY, "thursday"}})) == Noons{false, true, false});
        CHECK(loggedOnAtNoon(weekWith({{LOGOUT_DAY, "friday"}, {LOGOUT_TIME, "11:00:00"}})) ==
              Noons{true, true, false});
    }

    SECTION("aBlankDayIsNotSet")
    {
        CHECK(loggedOnAtNoon(weekWith({{LOGON_DAY, ""}, {LOGOUT_DAY, "thursday"}})) == Noons{true, true, false});
        // A session's blank days over those of [DEFAULT] make it a daily one.
        CHECK(loggedOnAtNoon({{START_DAY, ""}, {END_DAY, ""}}) == Noons{true, true, true});
    }

    SECTION("whatIsWrongWithADayIsSaid")
    {
        refused({{START_DAY, "sunday"}}, "StartDay used without EndDay");
        refused({{END_DAY, "friday"}}, "EndDay used without StartDay");
        refused({{START_DAY, "xunday"}, {END_DAY, "friday"}}, "Illegal value xunday for StartDay");
        refused(weekWith({{LOGOUT_DAY, "x"}}), "Illegal value x for LogoutDay");
        refused({{LOGON_DAY, "xonday"}}, "Illegal value xonday for LogonDay");
    }

    SECTION("oneWeekdayMakesAWeek")
    {
        const auto thursdayUntil = [](const char *endTime)
        {
            return Settings{
                {START_DAY, "thursday"}, {END_DAY, "thursday"}, {START_TIME, "17:00:00"}, {END_TIME, endTime}};
        };
        CHECK(loggedOnAtNoon(thursdayUntil("17:00:00")) == Noons{true, true, true});
        CHECK(loggedOnAtNoon(thursdayUntil("08:00:00")) == Noons{true, false, true});
        refused(
            thursdayUntil("17:00:01"),
            "EndTime must not be after StartTime if StartDay and EndDay are the same day, since the session then lasts "
            "a week. For a whole week give the same time twice");

        const auto thursdayLogon = [&weekWith](const char *logonTime, const char *logoutTime)
        {
            return weekWith({{LOGON_DAY, "thursday"},
                             {LOGOUT_DAY, "thursday"},
                             {LOGON_TIME, logonTime},
                             {LOGOUT_TIME, logoutTime}});
        };
        CHECK(loggedOnAtNoon(thursdayLogon("13:00:00", "11:00:00")) == Noons{true, false, true});
        refused(
            thursdayLogon("08:00:00", "17:00:00"),
            "LogoutTime must not be after LogonTime if LogonDay and LogoutDay are the same day, since the time to log "
            "on then lasts a week. For a whole week give the same time twice");
    }
}

TEST_CASE("SessionFactoryTests")
{
    SECTION("validConfiguration")
    {
        NullApplication application;
        MemoryStoreFactory messageStoreFactory;
        SessionFactory object(application, messageStoreFactory, 0);

        SessionID sessionID("FIX.4.2", "SENDER", "TARGET");
        Dictionary settings;
        settings.setString(CONNECTION_TYPE, "initiator");
        settings.setString(USE_DATA_DICTIONARY, "N");
        settings.setString(START_TIME, "12:00:00");
        settings.setString(END_TIME, "12:00:00");
        settings.setString(HEARTBTINT, "30");
        object.destroy(object.create(sessionID, settings));
    }

    SECTION("startDayAndEndDayAreDifferent")
    {
        NullApplication application;
        MemoryStoreFactory messageStoreFactory;
        SessionFactory object(application, messageStoreFactory, 0);

        SessionID sessionID("FIX.4.2", "SENDER", "TARGET");
        Dictionary settings;
        settings.setString(CONNECTION_TYPE, "initiator");
        settings.setString(USE_DATA_DICTIONARY, "N");
        settings.setString(START_TIME, "12:00:00");
        settings.setString(END_TIME, "12:00:00");
        settings.setString(START_DAY, "Sun");
        settings.setString(END_DAY, "Mon");
        settings.setString(HEARTBTINT, "30");
        object.destroy(object.create(sessionID, settings));
    }

    SECTION("nonStopSession")
    {
        NullApplication application;
        MemoryStoreFactory messageStoreFactory;
        SessionFactory object(application, messageStoreFactory, 0);

        SessionID sessionID("FIX.4.2", "SENDER", "TARGET");
        Dictionary settings;
        settings.setString(CONNECTION_TYPE, "initiator");
        settings.setString(USE_DATA_DICTIONARY, "N");
        settings.setString(NON_STOP_SESSION, "Y");
        settings.setString(HEARTBTINT, "30");

        Session *session = nullptr;
        CHECK_NOTHROW(session = object.create(sessionID, settings));
        CHECK(session->getIsNonStopSession());
        object.destroy(session);
    }

    // Made before it was told that it is non-stop, a session reset the store of an earlier day, so every restart after
    // that day began again at MsgSeqNum 1 (#292). A daily session still has to.
    SECTION("storeFromAnEarlierDay")
    {
        for (const bool nonStop : {true, false})
        {
            INFO((nonStop ? "non-stop" : "daily"));
            NullApplication application;
            EarlierDayStoreFactory messageStoreFactory;
            SessionFactory object(application, messageStoreFactory, 0);

            Dictionary settings;
            settings.setString(CONNECTION_TYPE, "initiator");
            settings.setString(USE_DATA_DICTIONARY, "N");
            settings.setString(HEARTBTINT, "30");
            settings.setString(START_TIME, "00:00:00");
            settings.setString(END_TIME, "00:00:00");
            settings.setString(NON_STOP_SESSION, nonStop ? "Y" : "N");

            Session *session = object.create(SessionID("FIX.4.2", "SENDER", "TARGET"), settings);
            CHECK(session->getIsNonStopSession() == nonStop);
            CHECK(session->getExpectedSenderNum() == (nonStop ? 7U : 1U));
            CHECK(session->getExpectedTargetNum() == (nonStop ? 5U : 1U));
            std::vector<std::string> messages;
            session->getStore()->get(6, 6, messages);
            CHECK(messages.size() == (nonStop ? 1U : 0U));
            object.destroy(session);
        }
    }

    SECTION("wrongNonStopAndTime")
    {
        NullApplication application;
        MemoryStoreFactory messageStoreFactory;
        SessionFactory object(application, messageStoreFactory, 0);

        SessionID sessionID("FIX.4.2", "SENDER", "TARGET");
        Dictionary settings;
        settings.setString(CONNECTION_TYPE, "initiator");
        settings.setString(USE_DATA_DICTIONARY, "N");
        settings.setString(NON_STOP_SESSION, "Y");
        settings.setString(START_TIME, "12:00:00");
        settings.setString(END_TIME, "12:00:00");
        settings.setString(HEARTBTINT, "30");

        CHECK_THROWS(object.create(sessionID, settings));
    }
}

TEST_CASE("SessionFactoryTimestampPrecisionTests")
{
    NullApplication application;
    MemoryStoreFactory messageStoreFactory;
    SessionFactory object(application, messageStoreFactory, 0);
    Dictionary settings;
    settings.setString(CONNECTION_TYPE, "initiator");
    settings.setString(USE_DATA_DICTIONARY, "N");
    settings.setString(NON_STOP_SESSION, "Y");
    settings.setString(HEARTBTINT, "30");

    // The precision a session made with this setting has, or why there is none.
    const auto made = [&object, &settings](int precision) -> std::string
    {
        settings.setInt(TIMESTAMP_PRECISION, precision);
        try
        {
            Session *session = object.create(SessionID("FIX.4.2", "SENDER", "TARGET"), settings);
            const int taken = session->getTimestampPrecision();
            object.destroy(session);
            return std::to_string(taken);
        }
        catch (const ConfigError &e)
        {
            return e.what();
        }
    };

    SECTION("zeroToNineAreTaken")
    {
        CHECK(made(0) == "0");
        CHECK(made(9) == "9");
    }

    // They were ignored, and the session had milliseconds (#367).
    SECTION("othersAreRefused")
    {
        CHECK(made(-1).ends_with("TimestampPrecision must be 0 to 9, not -1"));
        CHECK(made(10).ends_with("TimestampPrecision must be 0 to 9, not 10"));
    }
}

TEST_CASE("SessionFactoryAllowedRemoteAddressesTests")
{
    SECTION("aListWrittenWithSpacesAllowsEveryAddress")
    {
        // "a, b" used to store " b", which no peer address matches, so the second address was
        // silently denied (#59).
        NullApplication application;
        MemoryStoreFactory messageStoreFactory;
        SessionFactory object(application, messageStoreFactory, 0);

        SessionID sessionID("FIX.4.2", "ALLOWLIST", "TARGET");
        Dictionary settings;
        settings.setString(CONNECTION_TYPE, "acceptor");
        settings.setString(USE_DATA_DICTIONARY, "N");
        settings.setString(START_TIME, "12:00:00");
        settings.setString(END_TIME, "12:00:00");
        settings.setString(ALLOWED_REMOTE_ADDRESSES, "127.0.0.1, 127.0.0.2");
        Session *session = object.create(sessionID, settings);
        CHECK(session->inAllowedRemoteAddresses("127.0.0.1"));
        CHECK(session->inAllowedRemoteAddresses("127.0.0.2"));
        CHECK_FALSE(session->inAllowedRemoteAddresses("127.0.0.3"));
        object.destroy(session);
    }
}

TEST_CASE("SessionFactoryDataDictionaryTests")
{
    NullApplication application;
    MemoryStoreFactory messageStoreFactory;
    SessionFactory object(application, messageStoreFactory, 0);

    auto settingsFor = [](const std::string &extraKey, const std::string &extraValue)
    {
        Dictionary settings;
        settings.setString(CONNECTION_TYPE, "acceptor");
        settings.setString(START_TIME, "00:00:00");
        settings.setString(END_TIME, "00:00:00");
        settings.setString(DATA_DICTIONARY, FIX::TestSettings::pathForSpec("FIX44"));
        if (!extraKey.empty())
        {
            settings.setString(extraKey, extraValue);
        }
        return settings;
    };
    auto dictionaryOf = [](Session *session)
    { return &session->getDataDictionaryProvider().getSessionDataDictionary(BeginString("FIX.4.4")); };

    SECTION("sessionsWithTheSameFileAndFlagsShareOneDictionary")
    {
        // Each session used to get its own deep copy of the dictionary -- some 55 MB for FIX 5.0
        // SP2 -- just to apply at most four validation flags (#68).
        Session *a = object.create(SessionID("FIX.4.4", "SHARE1", "T"), settingsFor(VALIDATE_USER_DEFINED_FIELDS, "N"));
        Session *b = object.create(SessionID("FIX.4.4", "SHARE2", "T"), settingsFor(VALIDATE_USER_DEFINED_FIELDS, "N"));
        Session *c = object.create(SessionID("FIX.4.4", "SHARE3", "T"), settingsFor(VALIDATE_USER_DEFINED_FIELDS, "Y"));
        Session *d = object.create(SessionID("FIX.4.4", "SHARE4", "T"), settingsFor("", ""));
        CHECK(dictionaryOf(a) == dictionaryOf(b));
        CHECK(dictionaryOf(a) != dictionaryOf(c)); // a different flag gets its own dictionary
        CHECK(dictionaryOf(a) != dictionaryOf(d));
        CHECK(dictionaryOf(c) != dictionaryOf(d));
        for (Session *session : {a, b, c, d})
        {
            object.destroy(session);
        }
    }

    SECTION("eachSessionGetsTheFieldOrderSettingItAskedFor")
    {
        // The parsed dictionary used to be keyed by path alone, so PreserveMessageFieldsOrder counted
        // only for the first session to load a file.
        Session *plain = object.create(SessionID("FIX.4.4", "ORDER1", "T"), settingsFor("", ""));
        Session *ordered =
            object.create(SessionID("FIX.4.4", "ORDER2", "T"), settingsFor(PRESERVE_MESSAGE_FIELDS_ORDER, "Y"));
        CHECK_FALSE(dictionaryOf(plain)->isMessageFieldsOrderPreserved());
        CHECK(dictionaryOf(ordered)->isMessageFieldsOrderPreserved());
        object.destroy(plain);
        object.destroy(ordered);
    }
}

// UseLocalTime decides whether StartTime and EndTime are local times or UTC
// (#131). Under a zone ten hours from UTC, a window around the local time now is
// open only when the times are read as local.
TEST_CASE("SessionFactoryUseLocalTimeTests")
{
    const char *savedTZ = std::getenv("TZ");
    const std::string saved = savedTZ ? savedTZ : "";
    ::setenv("TZ", "UTC-10", 1);
    ::tzset();

    auto localTime = [](std::time_t when)
    {
        std::tm parts{};
        ::localtime_r(&when, &parts);
        char text[16];
        std::strftime(text, sizeof(text), "%H:%M:%S", &parts);
        return std::string(text);
    };
    const std::time_t now = std::time(nullptr);

    auto inSession = [&](const std::string &useLocalTime)
    {
        NullApplication application;
        MemoryStoreFactory messageStoreFactory;
        SessionFactory object(application, messageStoreFactory, 0);
        Dictionary settings;
        settings.setString(CONNECTION_TYPE, "acceptor");
        settings.setString(USE_DATA_DICTIONARY, "N");
        settings.setString(START_TIME, localTime(now - 1800));
        settings.setString(END_TIME, localTime(now + 1800));
        settings.setString(USE_LOCAL_TIME, useLocalTime);
        Session *session = object.create(SessionID("FIX.4.2", "LOCAL" + useLocalTime, "TARGET"), settings);
        const bool open = session->isSessionTime(UtcTimeStamp::now());
        object.destroy(session);
        return open;
    };

    SECTION("localTimesWithUseLocalTime") { CHECK(inSession("Y")); }
    SECTION("utcTimesWithoutIt") { CHECK_FALSE(inSession("N")); }

    if (savedTZ)
    {
        ::setenv("TZ", saved.c_str(), 1);
    }
    else
    {
        ::unsetenv("TZ");
    }
    ::tzset();
}
