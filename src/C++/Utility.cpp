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

#include "Utility.h"

#ifdef USING_STREAMS
#include <stropts.h>
#include <sys/conf.h>
#endif
#ifndef _MSC_VER
#include <poll.h>
#endif
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdarg>
#include <fstream>
#include <iostream>
#include <math.h>
#include <sstream>
#include <stdio.h>
#include <string.h>

namespace FIX
{
std::string error_strerror(decltype(errno) error_number)
{
    return "(errno[" + std::to_string(error_number) + "]:" + std::strerror(error_number) + ")";
}

std::string error_strerror() { return error_strerror(errno); }

#ifdef _MSC_VER
std::string error_wsaerror(int wsa_error_number)
{
    auto format = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_IGNORE_INSERTS |
                  FORMAT_MESSAGE_MAX_WIDTH_MASK;
    LPSTR buffer = NULL;

    FormatMessageA(format, 0, wsa_error_number, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), (LPSTR)&buffer, 0, NULL);

    return "(wsaerror[" + std::to_string(wsa_error_number) + "]:" + buffer + ")";
}

std::string error_wsaerror() { return error_wsaerror(WSAGetLastError()); }
#endif

void string_replace(const std::string &oldValue, const std::string &newValue, std::string &value)
{
    for (std::string::size_type pos = value.find(oldValue); pos != std::string::npos; pos = value.find(oldValue, pos))
    {
        value.replace(pos, oldValue.size(), newValue);
        pos += newValue.size();
    }
}

char *string_concat(const char *a, ...)
{
    char *cp, *argp, *res;

    /* Pass one --- find length of required string */

    std::size_t len = 0;
    va_list adummy;

    if (a == 0)
    {
        return 0;
    }

    va_start(adummy, a);

    len = strlen(a);
    while ((cp = va_arg(adummy, char *)) != 0)
    {
        len += strlen(cp);
    }

    va_end(adummy);

    /* Allocate the required string */

    res = new char[len + 1];
    cp = res;
    *cp = '\0';

    /* Pass two --- copy the argument strings into the result space */

    va_start(adummy, a);

    strcpy(cp, a);
    cp += strlen(a);
    while ((argp = va_arg(adummy, char *)) != 0)
    {
        strcpy(cp, argp);
        cp += strlen(argp);
    }

    va_end(adummy);

    /* Return the result string */

    return res;
}

std::string string_toUpper(const std::string &value)
{
    std::string copy = value;
    std::transform(copy.begin(), copy.end(), copy.begin(), toupper);
    return copy;
}

std::string string_toLower(const std::string &value)
{
    std::string copy = value;
    std::transform(copy.begin(), copy.end(), copy.begin(), tolower);
    return copy;
}

std::string string_strip(const std::string &value)
{
    if (!value.size())
    {
        return value;
    }

    size_t startPos = value.find_first_not_of(" \t\r\n");
    size_t endPos = value.find_last_not_of(" \t\r\n");

    if (startPos == std::string::npos)
    {
        return value;
    }

    return std::string(value, startPos, endPos - startPos + 1);
}

std::set<std::string> string_split(const std::string &value, const char delimiter)
{
    // Every non-empty token, trimmed of surrounding spaces and tabs: "a, b" is {"a", "b"}. One-
    // character tokens before a delimiter used to be dropped and whitespace kept, so an
    // AllowedRemoteAddresses list written with spaces silently denied all but its first entry.
    std::set<std::string> subStrings;
    std::size_t start = 0;
    while (start <= value.size())
    {
        std::size_t end = value.find(delimiter, start);
        if (end == std::string::npos)
        {
            end = value.size();
        }
        const std::size_t first = value.find_first_not_of(" \t", start);
        if (first != std::string::npos && first < end)
        {
            const std::size_t last = value.find_last_not_of(" \t", end - 1);
            subStrings.insert(value.substr(first, last - first + 1));
        }
        start = end + 1;
    }
    return subStrings;
}

void socket_init()
{
#ifdef _MSC_VER
    WORD version = MAKEWORD(2, 2);
    WSADATA data;
    WSAStartup(version, &data);
#else
    struct sigaction sa;
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGPIPE, &sa, 0);
#endif
}

void socket_term()
{
#ifdef _MSC_VER
    WSACleanup();
#endif
}

std::string socket_error()
{
#ifdef _MSC_VER
    return error_wsaerror();
#else
    return error_strerror();
#endif
}

int socket_bind(socket_handle socket, const char *hostname, int port)
{
    sockaddr_in address;
    socklen_t socklen;

    address.sin_family = PF_INET;
    address.sin_port = htons(port);
    if (!hostname || !*hostname)
    {
        address.sin_addr.s_addr = INADDR_ANY;
    }
    else
    {
        // A host name is resolved, as socket_connect() resolves its destination (#245). inet_addr() alone made a name
        // 255.255.255.255, which Linux binds as "use the device's address": the name had no effect.
        const char *resolved = socket_hostname(hostname);
        if (resolved == 0)
        {
            errno = EADDRNOTAVAIL;
            return -1;
        }
        address.sin_addr.s_addr = inet_addr(resolved);
    }
    socklen = sizeof(address);

    return bind(socket, reinterpret_cast<sockaddr *>(&address), socklen);
}

namespace
{
// An initiator's source as the event log names it. ThreadedSocketConnection carries the port in a short, so a port
// above 32767 reaches the socket functions negative, which htons() takes modulo 2^16, as this does.
std::string sourceText(const std::string &host, int port)
{
    return host + ":" + std::to_string(static_cast<unsigned short>(port));
}
} // namespace

std::string socket_bindSource(socket_handle socket, const std::string &host, int port)
{
    // The name is resolved here rather than by socket_bind(), to tell a name that resolves nowhere from an address
    // that cannot be bound.
    std::string address;
    if (!host.empty())
    {
        const char *resolved = socket_hostname(host.c_str());
        if (resolved == 0)
        {
            return "Could not resolve source host " + host;
        }
        address = resolved;
    }
    // A fixed port's previous connection may still be in TIME_WAIT, for a minute after this side closed it, and the
    // kernel lets a bind share the port with it only when both sockets set SO_REUSEADDR.
    if ((port != 0 && socket_setsockopt(socket, SO_REUSEADDR) != 0) || socket_bind(socket, address.c_str(), port) != 0)
    {
        const std::string error = socket_error();
        return "Could not bind to source " + sourceText(host, port) + " " + error;
    }
    return "";
}

std::string socket_sourceConnectError(const std::string &host, int port)
{
    const std::string error = socket_error();
    return "Could not connect from source " + sourceText(host, port) + " " + error;
}

namespace
{
// Close a socket that failed to become a listener without losing why it failed: callers build
// their SocketException from errno, and socket_close's shutdown() on an unconnected socket would
// replace it with ENOTCONN.
void closeKeepingErrno(socket_handle socket)
{
    const int saved = errno;
    socket_close(socket);
    errno = saved;
}
} // namespace

socket_handle socket_createAcceptor(int port, bool reuse)
{
    socket_handle socket = ::socket(PF_INET, SOCK_STREAM, 0);
    if (socket == INVALID_SOCKET_HANDLE)
    {
        return INVALID_SOCKET_HANDLE;
    }

    sockaddr_in address;
    socklen_t socklen;

    address.sin_family = PF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = INADDR_ANY;
    socklen = sizeof(address);
    if (reuse)
    {
        socket_setsockopt(socket, SO_REUSEADDR);
    }

    int result = bind(socket, reinterpret_cast<sockaddr *>(&address), socklen);

    if (result == BIND_SOCKET_ERROR)
    {
        closeKeepingErrno(socket);
        return INVALID_SOCKET_HANDLE;
    }
    result = listen(socket, SOMAXCONN);
    if (result == LISTEN_SOCKET_ERROR)
    {
        closeKeepingErrno(socket);
        return INVALID_SOCKET_HANDLE;
    }
    return socket;
}

socket_handle socket_createAcceptor(const std::string &address, int port, bool reuse)
{
    const char *hostname = socket_hostname(address.c_str());
    sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (hostname == 0 || ::inet_pton(AF_INET, hostname, &sa.sin_addr) != 1)
    {
        return INVALID_SOCKET_HANDLE;
    }

    socket_handle socket = ::socket(PF_INET, SOCK_STREAM, 0);
    if (socket == INVALID_SOCKET_HANDLE)
    {
        return INVALID_SOCKET_HANDLE;
    }
    if (reuse)
    {
        socket_setsockopt(socket, SO_REUSEADDR);
    }
    if (::bind(socket, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)) == BIND_SOCKET_ERROR ||
        ::listen(socket, SOMAXCONN) == LISTEN_SOCKET_ERROR)
    {
        closeKeepingErrno(socket);
        return INVALID_SOCKET_HANDLE;
    }
    return socket;
}

socket_handle socket_createConnector() { return ::socket(PF_INET, SOCK_STREAM, IPPROTO_TCP); }

int socket_connect(socket_handle socket, const char *address, int port)
{
    const char *hostname = socket_hostname(address);
    if (hostname == 0)
    {
#ifdef _MSC_VER
        // In a case of Windows + MSVC, select() does not fire a write event for
        // a bare socket (no connection ever attempted). Therefore the later
        // logic, which is based on unconditional continuation with select(),
        // leads to a deadlock (the select never gets back) for the connecting session.
        // So keep going ahead with a bad address to issue a faulty connect.
        hostname = address;
#else
        return -1;
#endif
    }

    sockaddr_in addr;
    addr.sin_family = PF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr(hostname);

#ifdef _MSC_VER
    return connect(socket, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
#else
    // A non-blocking socket's connect() returns at once, EINPROGRESS while the connection is made, and the caller waits
    // for the outcome (SocketConnector).
    const int flags = ::fcntl(socket, F_GETFL, 0);
    if (flags < 0 || (flags & O_NONBLOCK) != 0)
    {
        return connect(socket, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    }

    // A blocking socket is connected without blocking, and the call waits in poll() for the outcome, the socket's
    // pending error; then the socket blocks again. A threaded initiator's stop() ends a connecting thread's attempt by
    // shutting its socket down, which Linux honours for a socket already connecting, resetting it, but not for one yet
    // to connect: there shutdown() fails, ENOTCONN, and a blocking connect() made after it went ahead and waited for
    // the server, up to the kernel's SYN timeout (#288). Shut down before, the socket now makes poll() return at once
    // -- POLLHUP, or POLLIN for a read-side shutdown, as the TLS initiator makes -- with no error pending, and the call
    // fails, ENOTCONN, unless the server has already answered, as a local one can, and the connection is made with its
    // read side shut down. A signal interrupts poll(), SA_RESTART or not, and the wait goes on (#249). A send timeout
    // (SO_SNDTIMEO) bounds the wait as it bounds a blocking connect(): past it, EINPROGRESS, the attempt going on.
    ::fcntl(socket, F_SETFL, flags | O_NONBLOCK);
    int result = connect(socket, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    if (result != 0 && errno == EINPROGRESS)
    {
        timeval sendTimeout = {0, 0};
        socklen_t size = sizeof(sendTimeout);
        const bool bounded = ::getsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, &size) == 0 &&
                             (sendTimeout.tv_sec > 0 || sendTimeout.tv_usec > 0);
        // At most a century, within the steady clock's range.
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(std::min<time_t>(sendTimeout.tv_sec, 100L * 365 * 86400)) +
                              std::chrono::microseconds(sendTimeout.tv_usec);
        pollfd pfd = {socket, POLLOUT | POLLIN, 0};
        int ready = 0;
        do
        {
            int wait = -1;
            if (bounded)
            {
                const auto left =
                    std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
                wait = static_cast<int>(std::clamp<decltype(left)>(left, 0, INT_MAX));
            }
            ready = ::poll(&pfd, 1, wait);
        } while ((ready < 0 && errno == EINTR) || (ready == 0 && std::chrono::steady_clock::now() < deadline));
        int error = 0;
        socklen_t length = sizeof(error);
        if (ready == 0)
        {
            errno = EINPROGRESS;
            result = -1;
        }
        else if (ready < 0 || ::getsockopt(socket, SOL_SOCKET, SO_ERROR, &error, &length) != 0)
        {
            result = -1;
        }
        else if (error != 0)
        {
            errno = error;
            result = -1;
        }
        else
        {
            sockaddr_in peer;
            length = sizeof(peer);
            result = ::getpeername(socket, reinterpret_cast<sockaddr *>(&peer), &length);
        }
    }
    const int failure = errno;
    ::fcntl(socket, F_SETFL, flags);
    errno = failure;
    return result;
#endif
}

int socket_connect(socket_handle socket, const char *address, int port, int seconds)
{
    // The wait above ends at the socket's send timeout, which is put back afterwards for the sends.
    timeval sendTimeout = {0, 0};
    socklen_t size = sizeof(sendTimeout);
    ::getsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, &size);
    const timeval limit = {std::max(seconds, 1), 0};
    ::setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    errno = 0; // a name that cannot be resolved fails without setting it
    const int result = socket_connect(socket, address, port);
    const int failure = errno == EINPROGRESS ? ETIMEDOUT : errno;
    ::setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
    errno = failure;
    return result;
}

socket_handle socket_accept(socket_handle s)
{
    if (!socket_isValid(s))
    {
        return INVALID_SOCKET_HANDLE;
    }
    return accept(s, 0, 0);
}

ssize_t socket_recv(socket_handle s, char *buf, size_t length)
{
#ifdef _MSC_VER
    return recv(s, buf, static_cast<int>(length), 0);
#else
    return recv(s, buf, length, 0);
#endif
}

ssize_t socket_send(socket_handle s, const char *msg, size_t length)
{
#ifdef _MSC_VER
    return send(s, msg, static_cast<int>(length), 0);
#else
    return send(s, msg, length, 0);
#endif
}

void socket_close(socket_handle s)
{
    shutdown(s, 2);
#ifdef _MSC_VER
    closesocket(s);
#else
    close(s);
#endif
}

std::string socket_get_last_error()
{
    std::stringstream errorMessage;
#ifdef _MSC_VER
    int winsockErrorCode = WSAGetLastError();

    char *s = NULL;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL,
                   winsockErrorCode, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), (LPSTR)&s, 0, NULL);
    errorMessage << "Winsock error " << winsockErrorCode << ": " << s;
    LocalFree(s);
#else
    int errorNumber = errno;
    errorMessage << "errno " << errorNumber << ": " << strerror(errorNumber);
#endif
    return errorMessage.str();
}

bool socket_fionread(socket_handle s, int &bytes)
{
    bytes = 0;
#if defined(_MSC_VER)
    return ::ioctlsocket(s, FIONREAD, &((unsigned long &)bytes)) == 0;
#elif defined(USING_STREAMS)
    return ::ioctl(s, I_NREAD, &bytes) >= 0;
#else
    return ::ioctl(s, FIONREAD, &bytes) == 0;
#endif
}

bool socket_disconnected(socket_handle s)
{
    char byte;
    return ::recv(s, &byte, sizeof(byte), MSG_PEEK) <= 0;
}

int socket_setsockopt(socket_handle s, int opt)
{
#ifdef _MSC_VER
    BOOL optval = TRUE;
#else
    int optval = 1;
#endif
    return socket_setsockopt(s, opt, optval);
}

int socket_setsockopt(socket_handle s, int opt, int optval)
{
    int level = SOL_SOCKET;
    if (opt == TCP_NODELAY)
    {
        level = IPPROTO_TCP;
    }

#ifdef _MSC_VER
    return ::setsockopt(s, level, opt, (char *)&optval, sizeof(optval));
#else
    return ::setsockopt(s, level, opt, &optval, sizeof(optval));
#endif
}

int socket_getsockopt(socket_handle s, int opt, int &optval)
{
    int level = SOL_SOCKET;
    if (opt == TCP_NODELAY)
    {
        level = IPPROTO_TCP;
    }

#ifdef _MSC_VER
    int length = sizeof(int);
#else
    socklen_t length = sizeof(socklen_t);
#endif

    return ::getsockopt(s, level, opt, (char *)&optval, &length);
}

#ifndef _MSC_VER
int socket_fcntl(int s, int opt, int arg) { return ::fcntl(s, opt, arg); }

int socket_getfcntlflag(int s, int arg) { return socket_fcntl(s, F_GETFL, arg); }

int socket_setfcntlflag(int s, int arg) { return socket_fcntl(s, F_SETFL, arg); }
#endif

void socket_setnonblock(socket_handle socket)
{
#ifdef _MSC_VER
    u_long opt = 1;
    ::ioctlsocket(socket, FIONBIO, &opt);
#else
    socket_setfcntlflag(socket, O_NONBLOCK);
#endif
}
bool socket_isValid(socket_handle socket)
{
#ifdef _MSC_VER
    return socket != INVALID_SOCKET_HANDLE;
#else
    return socket >= 0;
#endif
}

#ifndef _MSC_VER
bool socket_isBad(int s)
{
    struct stat buf;
    fstat(s, &buf);
    return errno == EBADF;
}
#endif

void socket_invalidate(socket_handle &socket) { socket = INVALID_SOCKET_HANDLE; }

uint16_t socket_hostport(socket_handle socket)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(socket, (struct sockaddr *)&addr, &len) != 0)
    {
        return 0;
    }

    return ntohs(addr.sin_port);
}

const char *socket_hostname(socket_handle socket)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(socket, (struct sockaddr *)&addr, &len) != 0)
    {
        return 0;
    }

    return inet_ntoa(addr.sin_addr);
}

const char *socket_hostname(const char *name)
{
    struct hostent *host_ptr = 0;
    struct in_addr **paddr;
    struct in_addr saddr;

#if (GETHOSTBYNAME_R_INPUTS_RESULT || GETHOSTBYNAME_R_RETURNS_RESULT)
    hostent host;
    char buf[1024];
    int error;
#endif

    saddr.s_addr = inet_addr(name);
    if (saddr.s_addr != (unsigned)-1)
    {
        return name;
    }

#if GETHOSTBYNAME_R_INPUTS_RESULT
    gethostbyname_r(name, &host, buf, sizeof(buf), &host_ptr, &error);
#elif GETHOSTBYNAME_R_RETURNS_RESULT
    host_ptr = gethostbyname_r(name, &host, buf, sizeof(buf), &error);
#else
    host_ptr = gethostbyname(name);
#endif

    if (host_ptr == 0)
    {
        return 0;
    }

    paddr = (struct in_addr **)host_ptr->h_addr_list;
    return inet_ntoa(**paddr);
}

const char *socket_peername(socket_handle socket)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getpeername(socket, (struct sockaddr *)&addr, &len) < 0)
    {
        // Refused once the peer has reset the connection. The system still knows whose it was (#354).
        len = sizeof(addr);
        if (getsockopt(socket, SOL_SOCKET, SO_PEERNAME, &addr, &len) < 0)
        {
            return "UNKNOWN";
        }
    }
    char *result = inet_ntoa(addr.sin_addr);
    if (result)
    {
        return result;
    }
    else
    {
        return "UNKNOWN";
    }
}

std::pair<socket_handle, socket_handle> socket_createpair()
{
#ifdef _MSC_VER
    socket_handle acceptor = socket_createAcceptor(0, true);
    const char *host = socket_hostname(acceptor);
    uint16_t port = socket_hostport(acceptor);
    socket_handle client = socket_createConnector();
    socket_connect(client, "localhost", port);
    socket_handle server = socket_accept(acceptor);
    socket_close(acceptor);
    return std::make_pair(client, server);
#else
    socket_handle pair[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    return std::make_pair(pair[0], pair[1]);
#endif
}

tm time_gmtime(const time_t *t)
{
#ifdef _MSC_VER
#if (_MSC_VER >= 1400)
    tm result;
    gmtime_s(&result, t);
    return result;
#else
    return *gmtime(t);
#endif
#else
    tm result;
    return *gmtime_r(t, &result);
#endif
}

tm time_localtime(const time_t *t)
{
#ifdef _MSC_VER
#if (_MSC_VER >= 1400)
    tm result;
    localtime_s(&result, t);
    return result;
#else
    return *localtime(t);
#endif
#else
    tm result;
    return *localtime_r(t, &result);
#endif
}

bool thread_spawn(THREAD_START_ROUTINE func, void *var, thread_id &thread)
{
#ifdef _MSC_VER
    thread_id result = 0;
    unsigned int id = 0;
    result = reinterpret_cast<thread_id>(_beginthreadex(NULL, 0, func, var, 0, &id));
    if (result == 0)
    {
        return false;
    }
#else
    thread_id result = 0;
    if (pthread_create(&result, 0, func, var) != 0)
    {
        return false;
    }
#endif
    thread = result;
    return true;
}

bool thread_spawn(THREAD_START_ROUTINE func, void *var)
{
    // The caller gets no id back, so it can never join or detach this thread.
    // Leaving it joinable means its stack and descriptor are held until the
    // process exits -- a leak by construction, and one ThreadSanitizer reports.
    // Fire-and-forget is the only meaning this overload can have, so detach.
    thread_id thread = 0;
    if (!thread_spawn(func, var, thread))
    {
        return false;
    }
    thread_detach(thread);
    return true;
}

void thread_join(thread_id thread)
{
#ifdef _MSC_VER
    WaitForSingleObject((void *)thread, INFINITE);
    CloseHandle(thread);
#else
    pthread_join((pthread_t)thread, 0);
#endif
}

void thread_detach(thread_id thread)
{
#ifdef _MSC_VER
    CloseHandle(thread);
#else
    pthread_t t = thread;
    pthread_detach(t);
#endif
}

thread_id thread_self()
{
#ifdef _MSC_VER
    return GetCurrentThread();
#else
    return pthread_self();
#endif
}

bool thread_is_self(thread_id thread)
{
#ifdef _MSC_VER
    return GetThreadId(thread) == GetCurrentThreadId();
#else
    return thread != 0 && pthread_equal(thread, pthread_self()) != 0;
#endif
}

namespace
{
thread_local const void *t_transport = nullptr;
}

TransportThread::TransportThread(const void *transport) : m_previous(t_transport) { t_transport = transport; }

TransportThread::~TransportThread() { t_transport = m_previous; }

bool TransportThread::isOwnedBy(const void *transport) { return transport != nullptr && t_transport == transport; }

void process_sleep(double s)
{
#ifdef _MSC_VER
    Sleep((long)(s * 1000));
#else
    timespec time, remainder;
    double intpart;
    time.tv_nsec = (long)(modf(s, &intpart) * 1e9);
    time.tv_sec = (int)intpart;
    while (nanosleep(&time, &remainder) == -1)
    {
        time = remainder;
    }
#endif
}

std::string file_separator()
{
#ifdef _MSC_VER
    return "\\";
#else
    return "/";
#endif
}

void file_mkdir(const char *path)
{
    int length = (int)strlen(path);
    std::string createPath = "";

    for (const char *pos = path; (pos - path) <= length; ++pos)
    {
        createPath += *pos;
        if (*pos == '/' || *pos == '\\' || (pos - path) == length)
        {
#ifdef _MSC_VER
            _mkdir(createPath.c_str());
#else
            // use umask to override rwx for all
            mkdir(createPath.c_str(), 0777);
#endif
        }
    }
}

FILE *file_fopen(const char *path, const char *mode)
{
#ifdef _MSC_VER
    return _fsopen(path, mode, _SH_DENYWR);
#else
    return fopen(path, mode);
#endif
}

void file_fclose(FILE *file) { fclose(file); }

bool file_exists(const char *path)
{
    std::ifstream stream;
    stream.open(path, std::ios_base::in);
    if (stream.is_open())
    {
        stream.close();
        return true;
    }
    return false;
}

void file_unlink(const char *path)
{
#ifdef _MSC_VER
    _unlink(path);
#else
    unlink(path);
#endif
}

int file_rename(const char *oldpath, const char *newpath) { return rename(oldpath, newpath); }

std::string file_appendpath(const std::string &path, const std::string &file)
{
    const char last = path[path.size() - 1];
    if (last == '/' || last == '\\')
    {
        return std::string(path) + file;
    }
    else
    {
        return std::string(path) + file_separator() + file;
    }
}
} // namespace FIX
