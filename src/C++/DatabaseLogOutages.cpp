#include "config.h"

#include "DatabaseLogOutages.h"
#include "FieldConvertors.h"

#include <atomic>
#include <iostream>
#include <map>
#include <mutex>
#include <new>
#include <pthread.h>

namespace FIX
{
namespace
{
struct Outage
{
    std::string name;
    std::size_t lost = 0; // since the last line about it
    DatabaseLogOutages::Time said;
};

// Never deleted: a log can outlive any static object declared here.
struct Outages
{
    std::mutex mutex;
    std::map<const Log *, Outage> of;
    std::atomic<std::size_t> count{0};
};

Outages &outages()
{
    static Outages &instance = *new Outages;
    return instance;
}

// A process made with fork begins with no outage and with a new lock: a thread that it does not have may hold the lock
// it has a copy of, and be changing the map (#342). The fork does not wait for that thread. Both are made here first,
// so that the handler cannot meet them half made.
[[maybe_unused]] const bool forkHandled = []
{
    outages();
    pthread_atfork(nullptr, nullptr, [] { new (&outages()) Outages; });
    return true;
}();

const std::chrono::minutes BETWEEN_LINES(1);

std::string line(const std::string &name, const std::string &text)
{
    return UtcTimeStampConvertor::convert(UtcTimeStamp::now()) + " : " + name + ": " + text + "\n";
}

std::string rows(std::size_t count) { return std::to_string(count) + (count == 1 ? " more row" : " more rows"); }

// To be called without the lock. A stderr that nobody reads holds up the log that has something to say, and should not
// hold up those that write their rows.
void say(const std::string &line)
{
    if (!line.empty())
    {
        std::cerr << line;
    }
}
} // namespace

std::string DatabaseLogOutages::firstLine(const std::string &reason)
{
    const std::string line = reason.substr(0, reason.find('\n'));
    return line.empty() ? "no connection to the server" : line;
}

void DatabaseLogOutages::rowLost(const Log *log, const std::string &name, const std::string &reason, Time now)
{
    std::string news;
    {
        Outages &all = outages();
        std::lock_guard<std::mutex> lock(all.mutex);
        const auto [i, first] = all.of.try_emplace(log);
        Outage &outage = i->second;
        if (first)
        {
            outage.name = name;
            outage.said = now;
            all.count = all.of.size();
            news = line(name, "a row could not be written and is lost: " + firstLine(reason));
        }
        else
        {
            ++outage.lost;
            if (now - outage.said >= BETWEEN_LINES)
            {
                news = line(name, rows(outage.lost) + " lost: " + firstLine(reason));
                outage.lost = 0;
                outage.said = now;
            }
        }
    }
    say(news);
}

void DatabaseLogOutages::rowWritten(const Log *log, Time now)
{
    std::string news;
    {
        Outages &all = outages();
        if (all.count.load(std::memory_order_relaxed) == 0)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(all.mutex);
        const auto i = all.of.find(log);
        // A log that fails and works by turns is silent until its minute is over.
        if (i == all.of.end() || now - i->second.said < BETWEEN_LINES)
        {
            return;
        }
        news = line(i->second.name,
                    "rows are written again" + (i->second.lost ? "; " + rows(i->second.lost) + " lost" : ""));
        all.of.erase(i);
        all.count = all.of.size();
    }
    say(news);
}

void DatabaseLogOutages::logDeleted(const Log *log)
{
    std::string news;
    {
        Outages &all = outages();
        std::lock_guard<std::mutex> lock(all.mutex);
        const auto i = all.of.find(log);
        if (i == all.of.end())
        {
            return;
        }
        if (i->second.lost)
        {
            news = line(i->second.name, rows(i->second.lost) + " lost");
        }
        all.of.erase(i);
        all.count = all.of.size();
    }
    say(news);
}
} // namespace FIX
