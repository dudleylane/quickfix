#include "config.h"

#include <DatabaseLogOutages.h>
#include <Log.h>

#include "../scope_guard.hpp"
#include "catch_amalgamated.hpp"

#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <sstream>
#include <vector>

using namespace FIX;

// What a database log says on stderr about the rows it loses (#321), with the times given.
TEST_CASE("DatabaseLogOutagesTests")
{
    std::ostringstream captured;
    std::streambuf *stderrBuffer = std::cerr.rdbuf(captured.rdbuf());
    auto restore = sg::make_scope_guard([stderrBuffer]() { std::cerr.rdbuf(stderrBuffer); });
    // The lines said since the last call, without their time stamps.
    const auto said = [&captured]()
    {
        std::vector<std::string> lines;
        std::istringstream text(captured.str());
        for (std::string line; std::getline(text, line);)
        {
            lines.push_back(line.substr(line.find(" : ") + 3));
        }
        captured.str("");
        return lines;
    };
    using Lines = std::vector<std::string>;

    NullLog log;
    NullLog other;
    auto forget = sg::make_scope_guard(
        [&]()
        {
            DatabaseLogOutages::logDeleted(&log);
            DatabaseLogOutages::logDeleted(&other);
        });
    const DatabaseLogOutages::Time start = std::chrono::steady_clock::now();
    const auto at = [start](int seconds) { return start + std::chrono::seconds(seconds); };
    const auto lose = [&](const Log &from, int seconds, const std::string &reason = "refused")
    { DatabaseLogOutages::rowLost(&from, &from == &log ? "A" : "B", reason, at(seconds)); };

    SECTION("aLogThatLosesNothingSaysNothing")
    {
        DatabaseLogOutages::rowWritten(&log, at(0));
        DatabaseLogOutages::logDeleted(&log);
        CHECK(said().empty());
    }

    SECTION("theFirstLostRowIsReportedAtOnceAndTheRestOnceAMinute")
    {
        lose(log, 0);
        CHECK(said() == Lines{"A: a row could not be written and is lost: refused"});
        for (int second = 1; second < 60; ++second)
        {
            lose(log, second);
        }
        CHECK(said().empty());
        lose(log, 60, "still refused");
        CHECK(said() == Lines{"A: 60 more rows lost: still refused"});
        lose(log, 119);
        CHECK(said().empty());
        lose(log, 120);
        CHECK(said() == Lines{"A: 2 more rows lost: refused"});
    }

    SECTION("aLogSaysThatItWritesAgain")
    {
        lose(log, 0);
        lose(log, 10);
        said();
        DatabaseLogOutages::rowWritten(&log, at(60));
        CHECK(said() == Lines{"A: rows are written again; 1 more row lost"});
        DatabaseLogOutages::rowWritten(&log, at(200));
        CHECK(said().empty());

        // The next outage is reported at once again, and one that lost a single row counts no more.
        lose(log, 201);
        CHECK(said() == Lines{"A: a row could not be written and is lost: refused"});
        DatabaseLogOutages::rowWritten(&log, at(261));
        CHECK(said() == Lines{"A: rows are written again"});
    }

    SECTION("aLogThatFailsAndWorksByTurnsDoesNotFillStderr")
    {
        for (int second = 0; second < 600; second += 2)
        {
            lose(log, second);
            DatabaseLogOutages::rowWritten(&log, at(second + 1));
        }
        CHECK(said().size() <= 20);
    }

    SECTION("logsAreApart")
    {
        lose(log, 0);
        lose(other, 1);
        CHECK(said() == Lines{"A: a row could not be written and is lost: refused",
                              "B: a row could not be written and is lost: refused"});
        DatabaseLogOutages::rowWritten(&other, at(61));
        CHECK(said() == Lines{"B: rows are written again"});
        lose(log, 62);
        CHECK(said() == Lines{"A: 1 more row lost: refused"});
    }

    SECTION("aDeletedLogLeavesNothingToTheNextAtItsAddress")
    {
        lose(log, 0);
        lose(log, 1);
        said();
        DatabaseLogOutages::logDeleted(&log);
        CHECK(said() == Lines{"A: 1 more row lost"});
        lose(log, 2);
        CHECK(said() == Lines{"A: a row could not be written and is lost: refused"});
    }

    SECTION("aStderrThatNobodyReadsHoldsUpNoOtherLog")
    {
        // A write to it returns once the other log has written its row, or has not within five seconds.
        struct Unread : std::streambuf
        {
            std::function<void()> otherLog;
            std::future<void> done;
            bool inTime = false;
            std::streamsize xsputn(const char *, std::streamsize count) override
            {
                done = std::async(std::launch::async, otherLog);
                inTime = done.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
                return count;
            }
        } unread;
        unread.otherLog = [&]() { DatabaseLogOutages::rowWritten(&other, at(0)); };
        std::cerr.rdbuf(&unread);
        lose(log, 0);
        std::cerr.rdbuf(captured.rdbuf());
        CHECK(unread.inTime);
    }

    SECTION("onlyTheReasonsFirstLineIsSaid")
    {
        lose(log, 0, "ERROR:  value too long\nDETAIL:  Failing row contains (1, 554=secret).");
        CHECK(said() == Lines{"A: a row could not be written and is lost: ERROR:  value too long"});
        lose(other, 0, "");
        CHECK(said() == Lines{"B: a row could not be written and is lost: no connection to the server"});
    }
}
