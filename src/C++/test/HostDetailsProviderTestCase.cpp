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

#include "HostDetailsProvider.h"
#include <SessionSettings.h>
#include <chrono>
#include <map>
#include <thread>

#include "catch_amalgamated.hpp"

using namespace FIX;

TEST_CASE("HostDetailsProviderTests")
{
    SECTION("getHost_PrioritizeTopHosts")
    {
        Dictionary settings;

        settings.setString("SocketConnectHost", "127.0.0.0");
        settings.setString("SocketConnectPort", "8000");
        settings.setString("SocketConnectSourceHost", "192.0.0.0");
        settings.setString("SocketConnectSourcePort", "7000");

        settings.setString("SocketConnectHost1", "127.0.0.1");
        settings.setString("SocketConnectPort1", "8001");
        settings.setString("SocketConnectSourceHost1", "192.0.0.1");
        settings.setString("SocketConnectSourcePort1", "7001");

        settings.setString("SocketConnectHost2", "127.0.0.2");
        settings.setString("SocketConnectPort2", "8002");
        settings.setString("SocketConnectSourceHost2", "192.0.0.2");
        settings.setString("SocketConnectSourcePort2", "7002");

        settings.setString("SocketConnectHost3", "127.0.0.3");
        settings.setString("SocketConnectPort3", "8003");
        settings.setString("SocketConnectSourceHost3", "192.0.0.3");
        settings.setString("SocketConnectSourcePort3", "7003");

        settings.setString(HOST_SELECTION_POLICY, HostDetailsProvider::HOST_SELECTION_POLICY_PRIORITY);
        settings.setInt(HOST_SELECTION_POLICY_PRIORITY_START_OVER_INTERVAL, 20);

        HostDetailsProvider detailsProvider;
        HostDetails host;
        detailsProvider.getTime = []() { return 0; };

        // First time ever should return first host
        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.0");
        CHECK(std::to_string(host.port) == "8000");
        CHECK(host.sourceAddress == "192.0.0.0");
        CHECK(std::to_string(host.sourcePort) == "7000");

        // Second time with startOverIntervalInSeconds not reached should return second host
        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.1");
        CHECK(std::to_string(host.port) == "8001");
        CHECK(host.sourceAddress == "192.0.0.1");
        CHECK(std::to_string(host.sourcePort) == "7001");

        // Third time with startOverIntervalInSeconds not reached should return third host
        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.2");
        CHECK(std::to_string(host.port) == "8002");
        CHECK(host.sourceAddress == "192.0.0.2");
        CHECK(std::to_string(host.sourcePort) == "7002");

        // Return top host, startOverIntervalInSeconds has elapsed
        detailsProvider.getTime = []() { return 21; };
        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.0");
        CHECK(std::to_string(host.port) == "8000");
        CHECK(host.sourceAddress == "192.0.0.0");
        CHECK(std::to_string(host.sourcePort) == "7000");
    }

    SECTION("getHost_RotateHosts")
    {
        Dictionary settings;

        settings.setString("SocketConnectHost", "127.0.0.0");
        settings.setString("SocketConnectPort", "8000");
        settings.setString("SocketConnectSourceHost", "192.0.0.0");
        settings.setString("SocketConnectSourcePort", "7000");

        settings.setString("SocketConnectHost1", "127.0.0.1");
        settings.setString("SocketConnectPort1", "8001");
        settings.setString("SocketConnectSourceHost1", "192.0.0.1");
        settings.setString("SocketConnectSourcePort1", "7001");

        settings.setString("SocketConnectHost2", "127.0.0.2");
        settings.setString("SocketConnectPort2", "8002");
        settings.setString("SocketConnectSourceHost2", "192.0.0.2");
        settings.setString("SocketConnectSourcePort2", "7002");

        settings.setString("SocketConnectHost3", "127.0.0.3");
        settings.setString("SocketConnectPort3", "8003");
        settings.setString("SocketConnectSourceHost3", "192.0.0.3");
        settings.setString("SocketConnectSourcePort3", "7003");

        int startOvertIntervalInSeconds = 20;

        HostDetailsProvider detailsProvider;
        detailsProvider.getTime = []() { return 0; };

        HostDetails host;

        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.0");
        CHECK(std::to_string(host.port) == "8000");
        CHECK(host.sourceAddress == "192.0.0.0");
        CHECK(std::to_string(host.sourcePort) == "7000");

        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.1");
        CHECK(std::to_string(host.port) == "8001");
        CHECK(host.sourceAddress == "192.0.0.1");
        CHECK(std::to_string(host.sourcePort) == "7001");

        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.2");
        CHECK(std::to_string(host.port) == "8002");
        CHECK(host.sourceAddress == "192.0.0.2");
        CHECK(std::to_string(host.sourcePort) == "7002");

        // Should return the next host regardless of interval since last connection
        detailsProvider.getTime = []() { return 21; };
        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.3");
        CHECK(std::to_string(host.port) == "8003");
        CHECK(host.sourceAddress == "192.0.0.3");
        CHECK(std::to_string(host.sourcePort) == "7003");

        // Return first host to complete the cycle
        host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.address == "127.0.0.0");
        CHECK(std::to_string(host.port) == "8000");
        CHECK(host.sourceAddress == "192.0.0.0");
        CHECK(std::to_string(host.sourcePort) == "7000");
    }

    SECTION("getHost_PortsAreRangeChecked")
    {
        // Ports used to be truncated to short: 70000 connected to 4464, and 54321 read as -11215 (#99).
        HostDetailsProvider detailsProvider;
        Dictionary settings;
        settings.setString("SocketConnectHost", "127.0.0.1");

        settings.setString("SocketConnectPort", "54321");
        settings.setString("SocketConnectSourcePort", "0");
        HostDetails host = detailsProvider.getHost(SessionID(), settings);
        CHECK(host.port == 54321);
        CHECK(host.sourcePort == 0);

        settings.setString("SocketConnectPort", "70000");
        CHECK_THROWS_AS(detailsProvider.getHost(SessionID(), settings), ConfigError);
        settings.setString("SocketConnectPort", "0");
        CHECK_THROWS_AS(detailsProvider.getHost(SessionID(), settings), ConfigError);
        settings.setString("SocketConnectPort", "8000");
        settings.setString("SocketConnectSourcePort", "-1");
        CHECK_THROWS_AS(detailsProvider.getHost(SessionID(), settings), ConfigError);
    }
}

// What getHost() could not use, or would never reach, is refused when an initiator starts (#365). Until then a session
// that needed it never connected, and three of the four initiators did not say why.
TEST_CASE("HostDetailsCheckTests")
{
    using Settings = std::map<std::string, std::string>;
    const std::string session = "FIX.4.2:TW->ISLD: ";
    const auto refusal = [](const std::string &connectionType, const Settings &settings) -> std::string
    {
        Dictionary dictionary;
        dictionary.setString("ConnectionType", connectionType);
        for (const auto &[key, value] : settings)
        {
            dictionary.setString(key, value);
        }
        try
        {
            HostDetailsProvider::check(SessionID("FIX.4.2", "TW", "ISLD"), dictionary);
        }
        catch (const ConfigError &e)
        {
            return e.detail;
        }
        return "";
    };
    const auto withFirstHost = [&refusal](Settings more)
    {
        more.emplace("SocketConnectHost", "127.0.0.1");
        more.emplace("SocketConnectPort", "8000");
        return refusal("initiator", more);
    };

    SECTION("whatCanBeUsed")
    {
        CHECK(withFirstHost({}) == "");
        CHECK(withFirstHost({{"SocketConnectPort", "65535"}, {"SocketConnectSourcePort", "0"}}) == "");
        CHECK(withFirstHost({{"SocketConnectHost1", "a"},
                             {"SocketConnectPort1", "1"},
                             {"SocketConnectSourceHost1", "b"},
                             {"SocketConnectSourcePort1", "2"},
                             {"SocketConnectHost2", "c"},
                             {"SocketConnectPort2", "3"}}) == "");
        CHECK(withFirstHost(
                  {{"HostSelectionPolicy", "PRIORITY"}, {"HostSelectionPolicyPriorityStartOverInterval", "0"}}) == "");
        CHECK(withFirstHost({{"HostSelectionPolicy", "ROUNDROBIN"}}) == "");
        CHECK(withFirstHost({{"HostSelectionPolicy", ""}}) == "");
        CHECK(refusal("acceptor", {}) == "");
    }

    SECTION("aHostOrPortThatCannotBeUsed")
    {
        CHECK(refusal("initiator", {}) == session + "SocketConnectHost and SocketConnectPort must both be set");
        CHECK(refusal("initiator", {{"SocketConnectHost", "127.0.0.1"}}) ==
              session + "SocketConnectHost and SocketConnectPort must both be set");
        CHECK(withFirstHost({{"SocketConnectHost", ""}}) == session + "SocketConnectHost is blank");
        CHECK(withFirstHost({{"SocketConnectPort", ""}}) == "Illegal value  for SocketConnectPort");
        CHECK(withFirstHost({{"SocketConnectPort", "99999"}}) == "SocketConnectPort must be 1 to 65535, not 99999");
        CHECK(withFirstHost({{"SocketConnectSourcePort", "abc"}}) == "Illegal value abc for SocketConnectSourcePort");
        CHECK(withFirstHost({{"SocketConnectHost1", "a"}, {"SocketConnectPort1", "abc"}}) ==
              "Illegal value abc for SocketConnectPort1");
        CHECK(withFirstHost({{"SocketConnectHost1", ""}, {"SocketConnectPort1", "1"}}) ==
              session + "SocketConnectHost1 is blank");
    }

    SECTION("aNumberThatIsNeverReached")
    {
        const std::string first = " is never used: SocketConnectHost1 and SocketConnectPort1 must both be set";
        CHECK(withFirstHost({{"SocketConnectHost1", "a"}}) == session + "SocketConnectHost1" + first);
        CHECK(withFirstHost({{"SocketConnectPort1", "1"}}) == session + "SocketConnectPort1" + first);
        CHECK(withFirstHost({{"SocketConnectSourceHost1", "a"}}) == session + "SocketConnectSourceHost1" + first);
        CHECK(withFirstHost({{"SocketConnectHost2", "a"}, {"SocketConnectPort2", "1"}}) ==
              session + "SocketConnectHost2" + first);
        CHECK(withFirstHost({{"SocketConnectHost1", "a"},
                             {"SocketConnectPort1", "1"},
                             {"SocketConnectHost03", "b"},
                             {"SocketConnectPort03", "2"}}) ==
              session +
                  "SocketConnectHost03 is never used: SocketConnectHost2 and SocketConnectPort2 must both be set");
    }

    SECTION("theSelectionPolicy")
    {
        CHECK(withFirstHost({{"HostSelectionPolicy", "Priority"}}) ==
              session + "HostSelectionPolicy must be PRIORITY or ROUNDROBIN, not Priority");
        CHECK(withFirstHost({{"HostSelectionPolicyPriorityStartOverInterval", "abc"}}) ==
              "Illegal value abc for HostSelectionPolicyPriorityStartOverInterval");
        CHECK(withFirstHost({{"HostSelectionPolicyPriorityStartOverInterval", "-1"}}) ==
              session + "HostSelectionPolicyPriorityStartOverInterval must be 0 or more, not -1");
    }
}
