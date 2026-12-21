#include "config.h"

#include "TestHelper.h"
#include "catch_amalgamated.hpp"

#include <Application.h>
#include <FixFields.h>
#include <FixValues.h>
#include <MessageStore.h>
#include <Session.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <SocketInitiator.h>
#include <ThreadedSocketAcceptor.h>
#include <ThreadedSocketInitiator.h>
#include <Utility.h>
#include <fix42/Logon.h>
#include <fix42/Logout.h>
#if (HAVE_SSL > 0)
#include <SSLSocketAcceptor.h>
#include <SSLSocketInitiator.h>
#include <ThreadedSSLSocketAcceptor.h>
#include <ThreadedSSLSocketInitiator.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <functional>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace FIX;
using namespace std::chrono;

// A connection hands each message it reads to its session. Once the session has disconnected it -- answering its
// counterparty's Logout, say -- what is left of the read is no longer the session's. A Logon read together with that
// Logout used to log the session on again with no connection: the Logon was answered, numbered and stored, but never
// sent, and on a threaded transport nothing logged the session out again (#300).

namespace
{
using Clock = steady_clock;

class CountingApplication : public NullApplication
{
public:
    std::atomic<int> logons{0};
    std::atomic<int> logouts{0};
    std::atomic<int> logonsMade{0};

    void toAdmin(Message &message, const SessionID &) override
    {
        if (message.getHeader().getField(FIELD::MsgType) == MsgType_Logon)
        {
            ++logonsMade;
        }
    }
    void onLogon(const SessionID &) override { ++logons; }
    void onLogout(const SessionID &) override { ++logouts; }
};

// An application that disconnects its own session from the callback for its counterparty's Logon.
class DisconnectingApplication : public CountingApplication
{
public:
    void fromAdmin(const Message &message, const SessionID &id)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
    {
        if (message.getHeader().getField(FIELD::MsgType) == MsgType_Logon)
        {
            if (Session *session = Session::lookupSession(id))
            {
                session->disconnect();
            }
        }
    }
};

#if (HAVE_SSL > 0)
std::string certPath(const std::string &leaf) { return TestSettings::specPath + "/../bin/cfg/certs/" + leaf; }
#endif

int freePort()
{
    int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(probe, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    socklen_t length = sizeof(address);
    ::getsockname(probe, reinterpret_cast<sockaddr *>(&address), &length);
    ::close(probe);
    return ntohs(address.sin_port);
}

int connectTo(int port)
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
        std::this_thread::sleep_for(milliseconds(20));
    }
    return -1;
}

// True once condition() holds, checking for up to wait.
bool within(milliseconds wait, const std::function<bool()> &condition)
{
    const auto end = Clock::now() + wait;
    while (!condition())
    {
        if (Clock::now() >= end)
        {
            return false;
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
    return true;
}

bool has(const std::string &wire, const std::string &msgType)
{
    return wire.find("\00135=" + msgType + "\001") != std::string::npos;
}

// The MsgSeqNum of the first message of this type in wire, or -1.
int seqOf(const std::string &wire, const std::string &msgType)
{
    const std::size_t type = wire.find("\00135=" + msgType + "\001");
    if (type == std::string::npos)
    {
        return -1;
    }
    const std::size_t seq = wire.find("\00134=", type);
    if (seq == std::string::npos)
    {
        return -1;
    }
    return std::atoi(wire.c_str() + seq + 4);
}

std::string logon(const std::string &sender, const std::string &target, int seq, bool reset = false)
{
    FIX42::Logon message;
    message.getHeader().set(SenderCompID(sender));
    message.getHeader().set(TargetCompID(target));
    message.getHeader().set(MsgSeqNum(seq));
    message.getHeader().set(SendingTime::now());
    message.set(EncryptMethod(0));
    message.set(HeartBtInt(30));
    if (reset)
    {
        message.set(ResetSeqNumFlag(true));
    }
    return message.toString();
}

std::string logout(const std::string &sender, const std::string &target, int seq)
{
    FIX42::Logout message;
    message.getHeader().set(SenderCompID(sender));
    message.getHeader().set(TargetCompID(target));
    message.getHeader().set(MsgSeqNum(seq));
    message.getHeader().set(SendingTime::now());
    return message.toString();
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
    int accept(milliseconds wait) const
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
    Wire(const Listener &listener, milliseconds wait, bool tls) : m_fd(listener.accept(wait)) { begin(tls, true); }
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
    void read(milliseconds wait, const std::function<bool(const std::string &)> &done)
    {
        const auto end = Clock::now() + wait;
        while (connected() && !m_closed && !(done && done(received)))
        {
            const auto left = duration_cast<milliseconds>(end - Clock::now()).count();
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

SessionSettings acceptorSettings(int port, bool tls)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\n";
#if (HAVE_SSL > 0)
    if (tls)
    {
        config << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
               << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
               << "SSLProtocol=all\n";
    }
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=PEER\n";
    return SessionSettings(config);
}

// A logged-on counterparty sends its Logout and a Logon in one write. The Logout is answered and the session
// disconnected; the Logon, read with it, must not reach the session, whose connection that is no longer. Once the
// connection is gone, the session is logged out once, its sequence numbers are where the Logout left them, and the
// counterparty's next connection logs on with the number that follows.
template <typename AcceptorType> void checkAReadAfterTheLogoutIsDropped(bool tls, bool reset)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, tls));
    acceptor.start();
    const SessionID id("FIX.4.2", "ACC", "PEER");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(logon("PEER", "ACC", 1)));
        client.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
        REQUIRE(seqOf(client.received, "A") == 1);
        REQUIRE(within(seconds(5), [&] { return application.logons == 1; }));

        client.received.clear();
        REQUIRE(client.send(logout("PEER", "ACC", 2) + logon("PEER", "ACC", 3, reset)));
        client.read(seconds(5), {});
        CHECK(client.closed());
        CHECK(seqOf(client.received, "5") == 2);
        CHECK_FALSE(has(client.received, "A"));
    }

    // The connection is gone once the session is no longer registered for it.
    REQUIRE(within(seconds(10), [&] { return !Session::isSessionRegistered(id); }));
    CHECK(application.logons == 1);
    CHECK(application.logouts == 1);
    CHECK(application.logonsMade == 1);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->getExpectedSenderNum() == 3);
    CHECK(session->getExpectedTargetNum() == 3);

    {
        Wire again(port, tls);
        REQUIRE(again.connected());
        REQUIRE(again.send(logon("PEER", "ACC", 3)));
        again.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
        CHECK(seqOf(again.received, "A") == 3);
        // onLogon() comes after the answer is sent.
        CHECK(within(seconds(5), [&] { return application.logons == 2; }));
        CHECK(session->isLoggedOn());
    }

    acceptor.stop(true);
}

SessionSettings initiatorSettings(int port, bool tls)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
           << "\nReconnectInterval=30\nHeartBtInt=30\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n";
#if (HAVE_SSL > 0)
    if (tls)
    {
        config << "CertificationAuthoritiesFile=" << certPath("certs/cacert.pem") << "\n"
               << "ClientCertificateFile=" << certPath("127_0_0_1_client.crt") << "\n"
               << "ClientCertificateKeyFile=" << certPath("127_0_0_1_client.key") << "\n"
               << "CertificateVerifyLevel=0\n";
    }
#endif
    config << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI\nTargetCompID=ACC\n";
    return SessionSettings(config);
}

// An initiator that says whether it counts a session disconnected, which Initiator keeps to its subclasses.
template <typename InitiatorType> class ObservedInitiator : public InitiatorType
{
public:
    using InitiatorType::InitiatorType;
    bool disconnected(const SessionID &id) const { return this->isDisconnected(id); }
};

// The initiator's side of the same read. Its acceptor sends a Logout and, with it, a Logon carrying
// ResetSeqNumFlag=Y, which an initiator answers as its counterparty's reset. The initiator answers the Logout and
// disconnects; the Logon must not reach the session.
template <typename InitiatorType> void checkAnInitiatorsReadAfterTheLogoutIsDropped(bool tls)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    Listener listener;
    ObservedInitiator<InitiatorType> initiator(application, factory, initiatorSettings(listener.port(), tls));
    initiator.start();
    const SessionID id("FIX.4.2", "INI", "ACC");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire peer(listener, seconds(10), tls);
        REQUIRE(peer.connected());
        peer.read(seconds(5), [](const std::string &received) { return has(received, "A"); });
        REQUIRE(seqOf(peer.received, "A") == 1);
        REQUIRE(peer.send(logon("ACC", "INI", 1)));
        REQUIRE(within(seconds(5), [&] { return application.logons == 1; }));

        peer.received.clear();
        REQUIRE(peer.send(logout("ACC", "INI", 2) + logon("ACC", "INI", 3, true)));
        peer.read(seconds(5), {});
        CHECK(peer.closed());
        CHECK(seqOf(peer.received, "5") == 2);
        CHECK_FALSE(has(peer.received, "A"));
    }

    // The connection is gone once the initiator counts its session disconnected.
    REQUIRE(within(seconds(10), [&] { return initiator.disconnected(id); }));
    CHECK(application.logons == 1);
    CHECK(application.logouts == 1);
    CHECK(application.logonsMade == 1);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->getExpectedSenderNum() == 3);
    CHECK(session->getExpectedTargetNum() == 3);

    initiator.stop(true);
}

// Nothing read after a threaded acceptor's connection is disconnected reaches a session, whatever disconnected it. The
// session's counterparty then logs on with its first message.
template <typename AcceptorType> void checkAReadAfterTheDisconnectReachesNoSession(bool tls)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, tls));
    acceptor.start();
    const SessionID id("FIX.4.2", "ACC", "PEER");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(logon("NOBODY", "ACC", 1) + logon("PEER", "ACC", 1)));
        client.read(seconds(5), {});
        CHECK(client.closed());
        CHECK_FALSE(has(client.received, "A"));
    }

    {
        Wire again(port, tls);
        REQUIRE(again.connected());
        REQUIRE(again.send(logon("PEER", "ACC", 1)));
        // A connection waits up to 5 s for an earlier one to give the session up.
        again.read(seconds(10), [](const std::string &received) { return has(received, "A"); });
        CHECK(seqOf(again.received, "A") == 1);
        CHECK(within(seconds(5), [&] { return application.logons == 1; }));
        CHECK(session->isLoggedOn());
        CHECK(application.logonsMade == 1);
    }

    acceptor.stop(true);
}

// The application disconnects its session while the session handles its counterparty's Logon, so the connection is
// disconnected under the Logon. Whatever the Logon then does, the session must not be left logged on once the
// connection has gone, with no logout reported.
template <typename AcceptorType> void checkASessionDisconnectedDuringItsLogonEndsLoggedOut(bool tls)
{
    DisconnectingApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, tls));
    acceptor.start();
    const SessionID id("FIX.4.2", "ACC", "PEER");
    Session *session = Session::lookupSession(id);
    REQUIRE(session != nullptr);

    {
        Wire client(port, tls);
        REQUIRE(client.connected());
        REQUIRE(client.send(logon("PEER", "ACC", 1)));
        client.read(seconds(5), {});
        // Closed from fromAdmin(), so after the connection bound the session.
        REQUIRE(client.closed());
    }

    // The connection is gone once the session is no longer registered for it.
    REQUIRE(within(seconds(10), [&] { return !Session::isSessionRegistered(id); }));
    CHECK_FALSE(session->isLoggedOn());
    CHECK(application.logons == application.logouts);

    acceptor.stop(true);
}
} // namespace

TEST_CASE("AReadAfterTheSessionsOwnLogoutIsNotHandedToIt", "[ReadAfterDisconnectTests]")
{
    SECTION("SocketAcceptor") { checkAReadAfterTheLogoutIsDropped<SocketAcceptor>(false, false); }
    SECTION("SocketAcceptor, the Logon resetting") { checkAReadAfterTheLogoutIsDropped<SocketAcceptor>(false, true); }
    SECTION("ThreadedSocketAcceptor") { checkAReadAfterTheLogoutIsDropped<ThreadedSocketAcceptor>(false, false); }
    SECTION("ThreadedSocketAcceptor, the Logon resetting")
    {
        checkAReadAfterTheLogoutIsDropped<ThreadedSocketAcceptor>(false, true);
    }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketAcceptor") { checkAReadAfterTheLogoutIsDropped<SSLSocketAcceptor>(true, false); }
    SECTION("ThreadedSSLSocketAcceptor") { checkAReadAfterTheLogoutIsDropped<ThreadedSSLSocketAcceptor>(true, false); }
#endif
}

TEST_CASE("AnInitiatorsReadAfterItsOwnLogoutIsNotHandedToIt", "[ReadAfterDisconnectTests]")
{
    SECTION("SocketInitiator") { checkAnInitiatorsReadAfterTheLogoutIsDropped<SocketInitiator>(false); }
    SECTION("ThreadedSocketInitiator") { checkAnInitiatorsReadAfterTheLogoutIsDropped<ThreadedSocketInitiator>(false); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketInitiator") { checkAnInitiatorsReadAfterTheLogoutIsDropped<SSLSocketInitiator>(true); }
    SECTION("ThreadedSSLSocketInitiator")
    {
        checkAnInitiatorsReadAfterTheLogoutIsDropped<ThreadedSSLSocketInitiator>(true);
    }
#endif
}

TEST_CASE("AReadAfterAConnectionIsDisconnectedReachesNoSession", "[ReadAfterDisconnectTests]")
{
    SECTION("ThreadedSocketAcceptor") { checkAReadAfterTheDisconnectReachesNoSession<ThreadedSocketAcceptor>(false); }
#if (HAVE_SSL > 0)
    SECTION("ThreadedSSLSocketAcceptor")
    {
        checkAReadAfterTheDisconnectReachesNoSession<ThreadedSSLSocketAcceptor>(true);
    }
#endif
}

TEST_CASE("ASessionDisconnectedDuringItsLogonIsLoggedOutWhenItsConnectionEnds", "[ReadAfterDisconnectTests]")
{
    SECTION("ThreadedSocketAcceptor")
    {
        checkASessionDisconnectedDuringItsLogonEndsLoggedOut<ThreadedSocketAcceptor>(false);
    }
#if (HAVE_SSL > 0)
    SECTION("ThreadedSSLSocketAcceptor")
    {
        checkASessionDisconnectedDuringItsLogonEndsLoggedOut<ThreadedSSLSocketAcceptor>(true);
    }
#endif
}
