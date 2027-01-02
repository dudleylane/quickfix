#include "HostDetailsProvider.h"
#include "PortSetting.h"
#include "SessionSettings.h"
#include "Utility.h"

const std::string FIX::HostDetailsProvider::HOST_SELECTION_POLICY_PRIORITY = "PRIORITY";

void FIX::HostDetailsProvider::check(const SessionID &s, const Dictionary &d)
{
    if (d.getString(CONNECTION_TYPE) != "initiator")
    {
        return;
    }
    const auto refuse = [&s](const std::string &why) { throw ConfigError(s.toString() + ": " + why); };

    // As getHost() goes through them: from the one without a number to the first number that has no host or no port.
    int hosts = 0;
    for (HostDetails details; populateHostDetails(hosts, d, details); ++hosts)
    {
        if (details.address.empty())
        {
            refuse(SOCKET_CONNECT_HOST + (hosts ? std::to_string(hosts) : std::string()) + " is blank");
        }
    }
    if (hosts == 0)
    {
        refuse(std::string(SOCKET_CONNECT_HOST) + " and " + SOCKET_CONNECT_PORT + " must both be set");
    }

    for (const std::string name :
         {SOCKET_CONNECT_HOST, SOCKET_CONNECT_PORT, SOCKET_CONNECT_SOURCE_HOST, SOCKET_CONNECT_SOURCE_PORT})
    {
        const std::string upperName = string_toUpper(name);
        for (const auto &[key, value] : d)
        {
            const std::string number = key.rfind(upperName, 0) == 0 ? key.substr(upperName.size()) : "";
            if (number.empty() || number.find_first_not_of("0123456789") != std::string::npos)
            {
                continue;
            }
            bool reached = false;
            for (int n = 1; n < hosts; ++n)
            {
                reached = reached || number == std::to_string(n);
            }
            if (!reached)
            {
                const std::string next = std::to_string(hosts);
                refuse(name + number + " is never used: " + SOCKET_CONNECT_HOST + next + " and " + SOCKET_CONNECT_PORT +
                       next + " must both be set");
            }
        }
    }

    const std::string policy = d.has(HOST_SELECTION_POLICY) ? d.getString(HOST_SELECTION_POLICY) : "";
    if (!policy.empty() && policy != HOST_SELECTION_POLICY_PRIORITY && policy != "ROUNDROBIN")
    {
        refuse(std::string(HOST_SELECTION_POLICY) + " must be PRIORITY or ROUNDROBIN, not " + policy);
    }
    if (d.has(HOST_SELECTION_POLICY_PRIORITY_START_OVER_INTERVAL))
    {
        const int interval = d.getInt(HOST_SELECTION_POLICY_PRIORITY_START_OVER_INTERVAL);
        if (interval < 0)
        {
            refuse(std::string(HOST_SELECTION_POLICY_PRIORITY_START_OVER_INTERVAL) + " must be 0 or more, not " +
                   std::to_string(interval));
        }
    }
}

FIX::HostDetails FIX::HostDetailsProvider::getHost(const SessionID &s, const Dictionary &d)
{
    return getHost(s, d, false);
}

FIX::HostDetails FIX::HostDetailsProvider::getHost(const SessionID &s, const Dictionary &d, bool lastAttemptFailed)
{
    std::string hostSelectionPolicy;
    if (d.has(HOST_SELECTION_POLICY))
    {
        hostSelectionPolicy = d.getString(HOST_SELECTION_POLICY);
    }

    auto sessionIt = m_sessionToLastConnectionAttempt.find(s);

    time_t now = getTime();

    if (sessionIt == m_sessionToLastConnectionAttempt.end())
    {
        auto result = m_sessionToLastConnectionAttempt.emplace(s, LastConnectionAttempt{0, now});
        sessionIt = result.first;
    }
    else
    {
        if (hostSelectionPolicy == HOST_SELECTION_POLICY_PRIORITY)
        {
            int startOverInterval = 120;
            if (d.has(HOST_SELECTION_POLICY_PRIORITY_START_OVER_INTERVAL))
            {
                startOverInterval = d.getInt(HOST_SELECTION_POLICY_PRIORITY_START_OVER_INTERVAL);
            }

            if (!lastAttemptFailed && now - sessionIt->second.time >= startOverInterval)
            {
                sessionIt->second.hostNumber = 0;
                sessionIt->second.time = now;
            }
            else
            {
                ++sessionIt->second.hostNumber;
                sessionIt->second.time = now;
            }
        }
        else
        {
            ++sessionIt->second.hostNumber;
            sessionIt->second.time = now;
        }
    }

    HostDetails details;
    bool isDefinedInSettings = populateHostDetails(sessionIt->second.hostNumber, d, details);

    if (!isDefinedInSettings)
    {
        populateHostDetails(0, d, details);
        sessionIt->second.hostNumber = 0;
    }

    return details;
}

bool FIX::HostDetailsProvider::populateHostDetails(int n, const Dictionary &d, HostDetails &out)
{
    std::string host = SOCKET_CONNECT_HOST;
    std::string port = SOCKET_CONNECT_PORT;
    std::string sourceHost = SOCKET_CONNECT_SOURCE_HOST;
    std::string sourcePort = SOCKET_CONNECT_SOURCE_PORT;

    if (n > 0)
    {
        std::string suffix = std::to_string(n);
        host += suffix;
        port += suffix;
        sourceHost += suffix;
        sourcePort += suffix;
    }

    if (d.has(host) && d.has(port))
    {
        out.address = d.getString(host);
        out.port = getPortSetting(d, port);

        if (d.has(sourceHost))
        {
            out.sourceAddress = d.getString(sourceHost);
        }

        if (d.has(sourcePort))
        {
            out.sourcePort = getPortSetting(d, sourcePort, true);
        }

        return true;
    }
    return false;
}
