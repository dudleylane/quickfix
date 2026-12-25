#include "TestPorts.h"
#include "catch_amalgamated.hpp"

#include <set>
#include <stdexcept>
#include <vector>

using namespace FIX;

// The helper the tests draw their ports from (#306). The core runs on a scripted probe and a set of its own, so what
// earlier tests drew through freePort() cannot change what these sections see.
TEST_CASE("TestPortsTests")
{
    SECTION("aPortTheProbeRepeatsIsDrawnAgain")
    {
        // As two back-to-back bind(0) probes sometimes answer: the same port twice in a row.
        const std::vector<int> answers = {40001, 40001, 40003};
        size_t asked = 0;
        const auto probe = [&]() { return answers.at(asked++); };
        std::set<int> handedOut;
        CHECK(TestPorts::freePortFrom(probe, handedOut) == 40001);
        CHECK(TestPorts::freePortFrom(probe, handedOut) == 40003);
        CHECK(asked == 3);
    }

    SECTION("aPortHandedOutEarlierIsNotHandedOutAgain")
    {
        const std::vector<int> answers = {40005, 40007, 40005, 40009};
        size_t asked = 0;
        const auto probe = [&]() { return answers.at(asked++); };
        std::set<int> handedOut;
        CHECK(TestPorts::freePortFrom(probe, handedOut) == 40005);
        CHECK(TestPorts::freePortFrom(probe, handedOut) == 40007);
        CHECK(TestPorts::freePortFrom(probe, handedOut) == 40009);
        CHECK(asked == 4);
    }

    SECTION("aProbeThatOnlyRepeatsIsAnError")
    {
        std::set<int> handedOut{40011};
        CHECK_THROWS_AS(TestPorts::freePortFrom([] { return 40011; }, handedOut), std::runtime_error);
    }

    SECTION("freePortsAreAllDifferent")
    {
        // The system chooses among thousands of ports: 1,000 draws that forgot the earlier ones would repeat dozens.
        const std::vector<int> ports = freePorts(1000);
        CHECK(std::set<int>(ports.begin(), ports.end()).size() == ports.size());
    }
}
