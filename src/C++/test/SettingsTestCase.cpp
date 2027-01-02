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

#include <Settings.h>
#include <cstdlib>
#include <ios>
#include <sstream>
#include <string>
#include <utility>

#include "catch_amalgamated.hpp"

using namespace FIX;

namespace
{
Settings settingsOf(const std::string &text, bool resolveEnvVars = false)
{
    Settings settings(resolveEnvVars);
    std::istringstream stream(text);
    stream >> settings;
    return settings;
}

// The value that a setting written as this text has.
std::string valueOf(const std::string &text, bool resolveEnvVars)
{
    return settingsOf("[ONE]\na=" + text + "\n", resolveEnvVars).get("ONE").at(0).getString("a");
}

// Reads fail where its text ends, as those of a file do when its disk or server is gone.
struct FailingBuffer : std::stringbuf
{
    using std::stringbuf::stringbuf;

    int_type underflow() override
    {
        const int_type next = std::stringbuf::underflow();
        if (next == traits_type::eof())
        {
            throw std::ios_base::failure("input/output error");
        }
        return next;
    }
};
} // namespace

TEST_CASE("SettingsTests")
{
    SECTION("aLineCanHaveAnyLength")
    {
        for (std::size_t length : {1023, 1024, 100000})
        {
            const std::string comment = "#" + std::string(length - 1, 'x');
            const std::string value(length - 2, 'x');
            const Settings settings = settingsOf("[ONE]\n" + comment + "\na=1\nb=" + value + "\nc=3\n[TWO]\n");
            const Dictionary one = settings.get("ONE").at(0);
            CHECK(one.has("a"));
            CHECK((one.has("b") && one.getString("b") == value));
            CHECK(one.has("c"));
            CHECK(settings.get("TWO").size() == 1);
        }
    }

    SECTION("aLineThatBeginsWithABracketIsAHeading")
    {
        for (const std::string line : {"[TWO] # second", "[TWO", "[TWO];", "["})
        {
            CHECK_THROWS_MATCHES(settingsOf("[ONE]\n# one\n\na=1\n" + line + "\na=2\n"), ConfigError,
                                 Catch::Matchers::Message("Configuration failed: Line 5 is not a heading: " + line));
        }
        CHECK(settingsOf("[ONE]\na=1\n  [ TWO ]\t\na=2\n").get("TWO").size() == 1);
        // Within a comment or a value a bracket is a character like any other.
        CHECK(settingsOf("[ONE]\n#[TWO\na=[TWO\n").get("ONE").at(0).getString("a") == "[TWO");
    }

    SECTION("aFailedReadIsNotTheEndOfTheFile")
    {
        FailingBuffer buffer("[ONE]\na=1\nb=");
        std::istream stream(&buffer);
        Settings settings;
        CHECK_THROWS_MATCHES(
            stream >> settings, ConfigError,
            Catch::Matchers::Message("Configuration failed: Settings could not be read beyond line 2"));
    }

    SECTION("aValueCanNameEnvironmentVariables")
    {
        setenv("Q", "one", 1);
        setenv("QF_SETTING", "two", 1);
        unsetenv("QF_UNSET");
        for (const auto &[text, value] :
             {std::pair("$QF_SETTING", "two"), std::pair("$QF_SETTING/x", "two/x"), std::pair("${QF_SETTING}x", "twox"),
              std::pair("$(QF_SETTING)x", "twox"), std::pair("$Q", "one"), std::pair("x$Q", "xone"),
              std::pair("$Q$Q", "oneone"), std::pair("${Q}", "one"), std::pair("x$QF_UNSET", "x"),
              std::pair("x$", "x$"), std::pair("\\$Q", "$Q")})
        {
            CHECK(valueOf(text, true) == value);
        }
        CHECK(valueOf("$Q", false) == "$Q");
        unsetenv("Q");
        unsetenv("QF_SETTING");
    }

    SECTION("readFromIstream")
    {
        Settings object;
        std::string configuration = "[FOO]\nbar=24\nbaz=moo\n\n"
                                    "[OREN]\nNero=TW\n#Nero=IGNOREME\n"
                                    "# this is a comment\n"
                                    "#[OREN]\n#Nero=IGNOREME\n"
                                    "[OREN]\nISLD=Nero\nSTUFF=./\\:\n"
                                    "[NERO]\nWINDIR=D:\\This Is\\A-Directory\\ok\\\n"
                                    "\nWINFILE=D:\\Program Files\\Tomcat 4.1\\webapps\\mek\\WEB-INF\\HTTPtoFIX.cfg\n"
                                    "UNIXDIR=/This Is/A Directory/ok/\n"
                                    "stripspace=last spaces stripped  \n"
                                    "#Nero=IGNOREME";

        std::istringstream input(configuration);

        input >> object;

        Settings::Sections none = object.get("NONE");
        CHECK(0U == none.size());

        Settings::Sections foo = object.get("FOO");
        CHECK(1U == foo.size());
        CHECK(24 == foo[0].getInt("bar"));
        CHECK("moo" == foo[0].getString("baz"));
        CHECK(2lu == foo[0].size());

        Settings::Sections oren = object.get("OREN");
        CHECK(2lu == oren.size());
        CHECK(1lu == oren[0].size());
        CHECK("TW" == oren[0].getString("Nero"));
        CHECK(2lu == oren[1].size());
        CHECK("Nero" == oren[1].getString("ISLD"));
        CHECK("./\\:" == oren[1].getString("STUFF"));

        Settings::Sections nero = object.get("NERO");
        CHECK(1lu == nero.size());
        CHECK(4lu == nero[0].size());
        CHECK("D:\\This Is\\A-Directory\\ok\\" == nero[0].getString("WINDIR"));
        CHECK("/This Is/A Directory/ok/" == nero[0].getString("UNIXDIR"));
        CHECK("D:\\Program Files\\Tomcat 4.1\\webapps\\mek\\WEB-INF\\HTTPtoFIX.cfg" == nero[0].getString("WINFILE"));
        CHECK("last spaces stripped" == nero[0].getString("stripspace"));
    }
}
