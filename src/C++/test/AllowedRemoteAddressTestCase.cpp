#include "config.h"

#include <Application.h>
#include <FixFields.h>
#include <FixValues.h>
#include <Message.h>
#include <MessageStore.h>
#include <Session.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <ThreadedSocketAcceptor.h>
#if (HAVE_SSL > 0)
#include <SSLSocketAcceptor.h>
#include <ThreadedSSLSocketAcceptor.h>
#include <UtilitySSL.h>
#endif

#include "RecordingLogs.h"
#include "TestHelper.h"
#include "TestPorts.h"
#include "catch_amalgamated.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <netinet/in.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

using namespace FIX;

// An acceptor refuses a peer outside AllowedRemoteAddresses before the peer's
// first message reaches the session, so the application never sees it and the
// session's state does not move (GHSA-2ppv, 6347ee9d). Nothing drove that
// through a connection on any of the four acceptors (#128).

namespace
{
std::string certPath(const std::string &leaf) { return TestSettings::specPath + "/../bin/cfg/certs/" + leaf; }

// Connects from 127.0.0.1, or from `source` when one is given, with reads timing out after five seconds.
int connectTo(int port, const char *source = nullptr)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        int client = ::socket(AF_INET, SOCK_STREAM, 0);
        if (source)
        {
            sockaddr_in local{};
            local.sin_family = AF_INET;
            ::inet_pton(AF_INET, source, &local.sin_addr);
            if (::bind(client, reinterpret_cast<sockaddr *>(&local), sizeof(local)) != 0)
            {
                ::close(client);
                return -1;
            }
        }
        if (::connect(client, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0)
        {
            timeval timeout{5, 0};
            ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            return client;
        }
        ::close(client);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
}

class CountingApplication : public NullApplication
{
public:
    void onLogon(const SessionID &) override { ++callbacks; }
    void fromAdmin(const Message &, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, RejectLogon) override
    {
        ++callbacks;
    }
    std::atomic<int> callbacks{0};
};

// Stores that cannot be refreshed, as a database that is down cannot.
class UnrefreshableStores : public MemoryStoreFactory
{
public:
    MessageStore *create(const UtcTimeStamp &now, const SessionID &) override { return new Store(now); }

private:
    class Store : public MemoryStore
    {
    public:
        using MemoryStore::MemoryStore;
        void refresh() EXCEPT(IOException) override { throw IOException("no refresh"); }
    };
};

SessionID sessionID(const std::string &acceptor) { return SessionID("FIX.4.2", acceptor, "CLIENT"); }

SessionSettings settings(int port, const std::string &acceptor, const std::string &allowed,
                         const std::string &more = "")
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nResetOnDisconnect=Y\nAllowedRemoteAddresses=" << allowed << "\n"
           << more
#if (HAVE_SSL > 0)
           << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
           << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
#endif
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << acceptor << "\nTargetCompID=CLIENT\n";
    return SessionSettings(config);
}

std::string logon(const std::string &acceptor, int seqNum = 1, bool reset = false)
{
    Message message;
    message.getHeader().setField(BeginString(BeginString_FIX42));
    message.getHeader().setField(MsgType(MsgType_Logon));
    message.getHeader().setField(SenderCompID("CLIENT"));
    message.getHeader().setField(TargetCompID(acceptor));
    message.getHeader().setField(MsgSeqNum(seqNum));
    message.getHeader().setField(SendingTime(UtcTimeStamp::now()));
    message.setField(EncryptMethod(0));
    message.setField(HeartBtInt(30));
    if (reset)
    {
        message.setField(ResetSeqNumFlag(true));
    }
    return message.toString();
}

std::string heartbeat(const std::string &acceptor)
{
    Message message;
    message.getHeader().setField(BeginString(BeginString_FIX42));
    message.getHeader().setField(MsgType(MsgType_Heartbeat));
    message.getHeader().setField(SenderCompID("CLIENT"));
    message.getHeader().setField(TargetCompID(acceptor));
    message.getHeader().setField(MsgSeqNum(1));
    message.getHeader().setField(SendingTime(UtcTimeStamp::now()));
    return message.toString();
}

// What the acceptor did with what the client sent: answered with a Logon, or closed the connection.
struct Outcome
{
    bool loggedOn = false;
    bool closed = false;
    std::string reply;
};

Outcome plainLogon(int port, const std::string &request, const char *source)
{
    Outcome outcome;
    const int client = connectTo(port, source);
    REQUIRE(client >= 0);
    REQUIRE(::send(client, request.data(), request.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()));
    std::string reply;
    char buffer[512];
    while (true)
    {
        const ssize_t count = ::recv(client, buffer, sizeof(buffer), 0);
        if (count <= 0)
        {
            outcome.closed = count == 0 || errno == ECONNRESET;
            break;
        }
        reply.append(buffer, count);
        if (reply.find("\00135=A\001") != std::string::npos)
        {
            outcome.loggedOn = true;
            break;
        }
    }
    ::close(client);
    outcome.reply = reply;
    return outcome;
}

#if (HAVE_SSL > 0)
Outcome tlsLogon(int port, const std::string &request, const char *source)
{
    Outcome outcome;
    const int client = connectTo(port, source);
    REQUIRE(client >= 0);
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    SSL *ssl = SSL_new(ctx);
    SSL_set_fd(ssl, client);
    REQUIRE(SSL_connect(ssl) == 1);
    REQUIRE(SSL_write(ssl, request.data(), static_cast<int>(request.size())) == static_cast<int>(request.size()));
    std::string reply;
    char buffer[512];
    while (true)
    {
        const int count = SSL_read(ssl, buffer, sizeof(buffer));
        if (count <= 0)
        {
            const int error = SSL_get_error(ssl, count);
            outcome.closed = error == SSL_ERROR_ZERO_RETURN || error == SSL_ERROR_SYSCALL || error == SSL_ERROR_SSL;
            break;
        }
        reply.append(buffer, count);
        if (reply.find("\00135=A\001") != std::string::npos)
        {
            outcome.loggedOn = true;
            break;
        }
    }
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    ::close(client);
    outcome.reply = reply;
    return outcome;
}
#endif

template <typename AcceptorType>
void check(const std::string &name, Outcome (*client)(int, const std::string &, const char *))
{
    MemoryStoreFactory factory;

    SECTION("refused")
    {
        CountingApplication application;
        const int port = freePort();
        AcceptorType acceptor(application, factory, settings(port, name + "DENY", "127.0.0.2"));
        acceptor.start();
        Session *session = Session::lookupSession(sessionID(name + "DENY"));
        REQUIRE(session != nullptr);
        session->setNextSenderMsgSeqNum(5);
        session->setNextTargetMsgSeqNum(5);

        const std::string refusedLogon = logon(name + "DENY", 1, true);
        const Outcome outcome = client(port, refusedLogon + refusedLogon, nullptr);
        CHECK_FALSE(outcome.loggedOn);
        CHECK(outcome.closed);
        // The refused connection's own thread may still be ending on a threaded acceptor.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (Session::isSessionRegistered(sessionID(name + "DENY")) && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK_FALSE(Session::isSessionRegistered(sessionID(name + "DENY")));
        CHECK(application.callbacks == 0);
        CHECK_FALSE(session->isLoggedOn());
        CHECK(session->getExpectedSenderNum() == 5);
        CHECK(session->getExpectedTargetNum() == 5);

        // The address the session allows still logs on, where the session left off.
        const Outcome allowed = client(port, logon(name + "DENY", 5), "127.0.0.2");
        CHECK(allowed.loggedOn);
        CHECK(allowed.reply.find("\00134=5\001") != std::string::npos);
        acceptor.stop(true);
    }

    SECTION("allowed")
    {
        CountingApplication application;
        const int port = freePort();
        AcceptorType acceptor(application, factory, settings(port, name + "ALLOW", "127.0.0.2,127.0.0.1"));
        acceptor.start();
        const Outcome outcome = client(port, logon(name + "ALLOW"), nullptr);
        CHECK(outcome.loggedOn);
        CHECK(application.callbacks > 0);
        acceptor.stop(true);
    }

    // A first message that is not a Logon is refused, and the session's log shows it and says why, on every transport
    // (#307).
    SECTION("a first message that is not a Logon")
    {
        CountingApplication application;
        RecordingLogs logs;
        const int port = freePort();
        AcceptorType acceptor(application, factory, settings(port, name + "FIRST", "127.0.0.1"), logs);
        acceptor.start();

        const std::string session = sessionID(name + "FIRST").toString();
        const std::string first = heartbeat(name + "FIRST");
        const Outcome outcome = client(port, first, nullptr);
        CHECK(outcome.closed);
        CHECK(outcome.reply.empty());
        CHECK(logs.holds(session + " in " + first));
        CHECK(logs.holds(session + " event Logon state is not valid for message"));
        CHECK(application.callbacks == 0);

        // The session is as it was: a Logon numbered 1 still logs on.
        CHECK(client(port, logon(name + "FIRST"), nullptr).loggedOn);
        acceptor.stop(true);
    }

    // A Logon that is refused because the store failed is not called anything else.
    SECTION("a Logon as the store fails")
    {
        CountingApplication application;
        UnrefreshableStores stores;
        RecordingLogs logs;
        const int port = freePort();
        AcceptorType acceptor(application, stores, settings(port, name + "STORE", "127.0.0.1", "RefreshOnLogon=Y\n"),
                              logs);
        acceptor.start();

        const std::string session = sessionID(name + "STORE").toString();
        CHECK(client(port, logon(name + "STORE"), nullptr).closed);
        CHECK(logs.holds(session + " event IO Error: no refresh"));
        CHECK_FALSE(logs.holds(session + " event Logon state is not valid for message"));
        acceptor.stop(true);
    }
}
} // namespace

TEST_CASE("AllowedRemoteAddressTests")
{
    SECTION("SocketAcceptor") { check<SocketAcceptor>("REACTOR", plainLogon); }
    SECTION("ThreadedSocketAcceptor") { check<ThreadedSocketAcceptor>("THREADED", plainLogon); }
#if (HAVE_SSL > 0)
    SECTION("SSLSocketAcceptor") { check<SSLSocketAcceptor>("TLSREACTOR", tlsLogon); }
    SECTION("ThreadedSSLSocketAcceptor") { check<ThreadedSSLSocketAcceptor>("TLSTHREADED", tlsLogon); }
#endif
}
