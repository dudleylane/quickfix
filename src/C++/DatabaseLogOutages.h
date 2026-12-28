/* -*- C++ -*- */

#ifndef FIX_DATABASELOGOUTAGES_H
#define FIX_DATABASELOGOUTAGES_H

#include <chrono>
#include <string>

namespace FIX
{
class Log;

/// Says on stderr that a database log is losing rows, which Log's own functions, returning nothing, cannot say (#321).
/// A log's first lost row is reported at once. After that a log has at most one line a minute, with the number of rows
/// lost since the last, and one when it writes rows again. Any thread may call these.
class DatabaseLogOutages
{
public:
    typedef std::chrono::steady_clock::time_point Time;

    /// Only the reason's first line is printed: a server can go on to quote the row, and a message can hold a password.
    static void rowLost(const Log *log, const std::string &name, const std::string &reason,
                        Time now = std::chrono::steady_clock::now());
    static void rowWritten(const Log *log, Time now = std::chrono::steady_clock::now());
    /// To be called by the log's destructor: the next log may be at the same address.
    static void logDeleted(const Log *log);

    static std::string firstLine(const std::string &reason);
};
} // namespace FIX

#endif // FIX_DATABASELOGOUTAGES_H
