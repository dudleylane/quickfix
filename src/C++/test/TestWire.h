#ifndef FIX_TEST_WIRE_H
#define FIX_TEST_WIRE_H

// A counterparty played by hand, over TCP or TLS, for a test that chooses what an engine reads at once or watches it
// close a connection. Wire is one end of a connection, to an acceptor or from an initiator, and Listener is what an
// initiator connects to. Included after config.h, which says whether there is TLS.

#include "TestHelper.h"

#if (HAVE_SSL > 0)
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <functional>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace FIX
{
#if (HAVE_SSL > 0)
inline std::string certPath(const std::string &leaf) { return TestSettings::specPath + "/../bin/cfg/certs/" + leaf; }
#endif

inline int connectTo(int port)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        int client = ::socket(AF_INET, SOCK_STREAM, 0);
        if (::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0)
        {
            // A read can then never hang the test: one that finds nothing for this long reports no data.
            timeval timeout{2, 0};
            ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            return client;
        }
        ::close(client);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
}

// True once condition() holds, checking for up to wait.
inline bool within(std::chrono::milliseconds wait, const std::function<bool()> &condition)
{
    const auto end = std::chrono::steady_clock::now() + wait;
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= end)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// Whether wire holds a message of this type.
inline bool has(const std::string &wire, const std::string &msgType)
{
    return wire.find("\00135=" + msgType + "\001") != std::string::npos;
}

// The acceptor an initiator connects to: a listening socket on a free loopback port, answered by hand.
class Listener
{
public:
    Listener()
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        ::setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        socklen_t length = sizeof(address);
        ::getsockname(m_fd, reinterpret_cast<sockaddr *>(&address), &length);
        m_port = ntohs(address.sin_port);
        ::listen(m_fd, 16);
    }
    ~Listener() { ::close(m_fd); }
    Listener(const Listener &) = delete;
    Listener &operator=(const Listener &) = delete;

    int port() const { return m_port; }
    // The initiator's connection, waiting for up to wait; -1 if none came.
    int accept(std::chrono::milliseconds wait) const
    {
        pollfd ready{m_fd, POLLIN, 0};
        if (::poll(&ready, 1, static_cast<int>(wait.count())) <= 0)
        {
            return -1;
        }
        const int s = ::accept(m_fd, nullptr, nullptr);
        if (s >= 0)
        {
            timeval timeout{2, 0};
            ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        }
        return s;
    }

private:
    int m_fd;
    int m_port;
};

// One end of a connection, written to and read by hand over TCP or TLS: a counterparty's connection to the acceptor,
// or the acceptor's end of the initiator's connection. A failed TLS call leaves nothing on this thread's error queue.
class Wire
{
public:
    // Connects to the acceptor listening on port.
    Wire(int port, bool tls) : m_fd(connectTo(port)) { begin(tls, false); }
    // Takes the initiator's connection to listener, waiting for up to wait.
    Wire(const Listener &listener, std::chrono::milliseconds wait, bool tls) : m_fd(listener.accept(wait))
    {
        begin(tls, true);
    }
    ~Wire() { close(); }
    Wire(const Wire &) = delete;
    Wire &operator=(const Wire &) = delete;

    bool connected() const { return m_fd >= 0; }
    bool closed() const { return m_closed; }

    // One write, so that the other end reads it all at once.
    bool send(const std::string &data)
    {
#if (HAVE_SSL > 0)
        if (m_ssl)
        {
            const bool sent =
                SSL_write(m_ssl, data.data(), static_cast<int>(data.size())) == static_cast<int>(data.size());
            ERR_clear_error();
            return sent;
        }
#endif
        return ::send(m_fd, data.data(), data.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(data.size());
    }

    // Reads what arrives for up to wait, returning as soon as done() holds of it or the other end closes the
    // connection.
    void read(std::chrono::milliseconds wait, const std::function<bool(const std::string &)> &done)
    {
        const auto end = std::chrono::steady_clock::now() + wait;
        while (connected() && !m_closed && !(done && done(received)))
        {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
            if (left <= 0)
            {
                return;
            }
            bool buffered = false;
#if (HAVE_SSL > 0)
            buffered = m_ssl && SSL_pending(m_ssl) > 0;
#endif
            if (!buffered)
            {
                pollfd ready{m_fd, POLLIN, 0};
                if (::poll(&ready, 1, static_cast<int>(std::min<long long>(left, 50))) <= 0)
                {
                    continue;
                }
            }
            char buffer[4096];
#if (HAVE_SSL > 0)
            if (m_ssl)
            {
                const int count = SSL_read(m_ssl, buffer, sizeof(buffer));
                if (count > 0)
                {
                    received.append(buffer, count);
                }
                else if (SSL_get_error(m_ssl, count) != SSL_ERROR_WANT_READ)
                {
                    m_closed = true;
                }
                ERR_clear_error();
                continue;
            }
#endif
            const ssize_t count = ::recv(m_fd, buffer, sizeof(buffer), 0);
            if (count > 0)
            {
                received.append(buffer, count);
            }
            else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
            {
                m_closed = true;
            }
        }
    }

    std::string received;

private:
    void begin(bool tls, bool server)
    {
#if (HAVE_SSL > 0)
        if (tls && m_fd >= 0)
        {
            m_ctx = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
            if (server)
            {
                SSL_CTX_use_certificate_file(m_ctx, certPath("127_0_0_1_server.crt").c_str(), SSL_FILETYPE_PEM);
                SSL_CTX_use_PrivateKey_file(m_ctx, certPath("127_0_0_1_server.key").c_str(), SSL_FILETYPE_PEM);
            }
            else
            {
                SSL_CTX_set_verify(m_ctx, SSL_VERIFY_NONE, nullptr);
            }
            m_ssl = SSL_new(m_ctx);
            SSL_set_fd(m_ssl, m_fd);
            const bool handshaken = (server ? SSL_accept(m_ssl) : SSL_connect(m_ssl)) == 1;
            ERR_clear_error();
            if (!handshaken)
            {
                close();
            }
        }
#else
        (void)tls;
        (void)server;
#endif
    }

    void close()
    {
#if (HAVE_SSL > 0)
        if (m_ssl)
        {
            SSL_free(m_ssl);
            m_ssl = nullptr;
        }
        if (m_ctx)
        {
            SSL_CTX_free(m_ctx);
            m_ctx = nullptr;
        }
#endif
        if (m_fd >= 0)
        {
            ::close(m_fd);
            m_fd = -1;
        }
    }

    int m_fd;
    bool m_closed = false;
#if (HAVE_SSL > 0)
    SSL_CTX *m_ctx = nullptr;
    SSL *m_ssl = nullptr;
#endif
};
} // namespace FIX

#endif
