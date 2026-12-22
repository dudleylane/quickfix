#ifndef FIX_TEST_PORTS_H
#define FIX_TEST_PORTS_H

// The ports the tests listen on, or connect to with nothing listening. A port is drawn by binding port 0 on every
// local address, as an acceptor binds its port, reading the port the system chose and closing the probe again, so it
// is free when it is drawn but not held: two draws can return the same port. freePort() therefore remembers every port
// it has handed out in this process and draws again on a repeat, so no two draws in a test process collide, whichever
// tests make them (#306).

#include <arpa/inet.h>
#include <mutex>
#include <netinet/in.h>
#include <set>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace FIX
{
namespace TestPorts
{
// The port the system hands a bind(0) probe on every local address, which is closed again.
inline int probePort()
{
    const int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    if (probe < 0)
    {
        throw std::runtime_error("probePort: socket() failed");
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    socklen_t length = sizeof(address);
    const bool bound = ::bind(probe, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0 &&
                       ::getsockname(probe, reinterpret_cast<sockaddr *>(&address), &length) == 0;
    ::close(probe);
    if (!bound)
    {
        throw std::runtime_error("probePort: bind() or getsockname() failed");
    }
    return ntohs(address.sin_port);
}

// The first port probe() returns that handedOut does not hold yet, which it then holds too.
template <typename Probe> int freePortFrom(Probe &&probe, std::set<int> &handedOut)
{
    for (int attempt = 0; attempt < 1000; ++attempt)
    {
        const int port = probe();
        if (handedOut.insert(port).second)
        {
            return port;
        }
    }
    throw std::runtime_error("freePortFrom: 1000 probes returned only ports already handed out");
}
} // namespace TestPorts

// A port free on every local address that no earlier call in this process has returned.
inline int freePort()
{
    static std::mutex mutex;
    static std::set<int> handedOut;
    std::lock_guard<std::mutex> lock(mutex);
    return TestPorts::freePortFrom(TestPorts::probePort, handedOut);
}

// count free ports, all different.
inline std::vector<int> freePorts(int count)
{
    std::vector<int> ports;
    for (int i = 0; i < count; ++i)
    {
        ports.push_back(freePort());
    }
    return ports;
}
} // namespace FIX

#endif
