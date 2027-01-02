#ifndef FIX_HOSTDETAILSPROVIDER_H
#define FIX_HOSTDETAILSPROVIDER_H

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <time.h>

namespace FIX
{
class Dictionary;
class SessionID;

struct HostDetails
{
    std::string address;
    uint16_t port{0};
    std::string sourceAddress;
    uint16_t sourcePort{0};
};

class HostDetailsProvider
{
public:
    static const std::string HOST_SELECTION_POLICY_PRIORITY;

    // The host for a session's next attempt to connect. An attempt that failed is always followed by one at the next
    // host. PRIORITY started over at the first host whenever the interval had passed since the last attempt, however
    // that had ended, so a session whose attempts took that long to fail never got past a first host that was down
    // (#369). Without lastAttemptFailed, no attempt is taken for failed.
    HostDetails getHost(const SessionID &s, const Dictionary &d, bool lastAttemptFailed);
    HostDetails getHost(const SessionID &s, const Dictionary &d);

    // Throws a ConfigError if getHost() could not use one of the settings that it reads for an initiator's session, or
    // would never reach one of its hosts. The initiators ask as they start: getHost() is asked only for an attempt to
    // connect, with nobody there to tell (#365). A session of an acceptor has no host to check.
    static void check(const SessionID &s, const Dictionary &d);

    std::function<time_t()> getTime = []()
    {
        time_t now;
        ::time(&now);
        return now;
    };

private:
    static bool populateHostDetails(int n, const Dictionary &d, HostDetails &out);

    struct LastConnectionAttempt
    {
        int hostNumber;
        time_t time;
    };
    std::map<SessionID, LastConnectionAttempt> m_sessionToLastConnectionAttempt;
};
} // namespace FIX

#endif
