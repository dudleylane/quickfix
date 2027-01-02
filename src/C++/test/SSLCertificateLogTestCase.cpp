#include "config.h"

#if (HAVE_SSL > 0)

#include <Application.h>
#include <MessageStore.h>
#include <SSLSocketAcceptor.h>
#include <SSLSocketInitiator.h>
#include <SessionSettings.h>
#include <ThreadedSSLSocketAcceptor.h>
#include <ThreadedSSLSocketInitiator.h>

#include "RecordingLogs.h"
#include "TestHelper.h"
#include "TestPorts.h"
#include "TestWire.h"
#include "catch_amalgamated.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>

using namespace FIX;

// What an SSL transport finds out about its counterparty's certificate, and why a handshake or a read failed, is in its
// log, and the library prints none of it (#354). callbackVerify() printed it to stdout, and an initiator's log had only
// "SSL_connect failed with SSL error 1".

namespace
{
const std::string CA = "/O=QuickFIX examples/CN=QuickFIX example CA";
const std::string SERVER = "/O=QuickFIX examples/OU=server/CN=127.0.0.1";
const std::string CLIENT = "/O=QuickFIX examples/OU=client/CN=127.0.0.1";

// What this process writes to stdout and stderr from here to end(), which also puts the two back.
class Printed
{
public:
    Printed() : m_file(std::tmpfile()), m_stdout(::dup(STDOUT_FILENO)), m_stderr(::dup(STDERR_FILENO))
    {
        flush();
        ::dup2(::fileno(m_file), STDOUT_FILENO);
        ::dup2(::fileno(m_file), STDERR_FILENO);
    }
    ~Printed() { end(); }
    Printed(const Printed &) = delete;
    Printed &operator=(const Printed &) = delete;

    std::string end()
    {
        if (m_file)
        {
            flush();
            ::dup2(m_stdout, STDOUT_FILENO);
            ::dup2(m_stderr, STDERR_FILENO);
            ::close(m_stdout);
            ::close(m_stderr);
            std::rewind(m_file);
            char buffer[4096];
            for (size_t count; (count = std::fread(buffer, 1, sizeof(buffer), m_file)) > 0;)
            {
                m_text.append(buffer, count);
            }
            std::fclose(m_file);
            m_file = nullptr;
        }
        return m_text;
    }

private:
    static void flush()
    {
        std::cout.flush();
        std::cerr.flush();
        std::fflush(stdout);
        std::fflush(stderr);
    }

    std::FILE *m_file;
    int m_stdout;
    int m_stderr;
    std::string m_text;
};

SessionSettings acceptorSettings(int port, const std::string &name, const std::string &trusted)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nCertificateVerifyLevel=1\n"
           << (trusted.empty() ? "" : "CertificationAuthoritiesFile=" + certPath(trusted) + "\n")
           << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
           << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << name << "\nTargetCompID=CLIENT\n";
    return SessionSettings(config);
}

SessionSettings initiatorSettings(int port, const std::string &name, const std::string &trusted)
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=30\n"
           << (trusted.empty() ? "CertificateVerifyLevel=0\n"
                               : "CertificationAuthoritiesFile=" + certPath(trusted) + "\n")
           << "ClientCertificateFile=" << certPath("127_0_0_1_client.crt") << "\n"
           << "ClientCertificateKeyFile=" << certPath("127_0_0_1_client.key") << "\n"
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=CLIENT\nTargetCompID=" << name << "\n";
    return SessionSettings(config);
}

const std::string THE_CA = "certs/cacert.pem";
const std::string NO_CA = "127_0_0_1_client.crt"; // signs nothing, so whoever trusts it alone refuses everybody
const std::string NONE = "";                      // an initiator then accepts everybody, and nobody here shows a CA's

const std::string PEER = "transport event Peer certificate: ";
const std::string ISSUED = ", issued by " + CA;
const std::string REFUSED = "transport event Peer certificate refused: ";
// A peer that knows its CA sends that certificate along, and it is the one refused.
const std::string REFUSED_CA =
    REFUSED + "self-signed certificate in certificate chain: " + CA + ISSUED + ", in the chain of ";
const std::string REFUSED_PEER = REFUSED + "unable to get local issuer certificate: ";
const std::string REASON = "transport event SSL failure reason: certificate verify failed";
const std::string RESET = "transport event SSL failure reason: Connection reset by peer"; // the system's, not OpenSSL's

// One attempt of an initiator to log on, until it has, or until one of the logs says that a certificate was refused.
template <typename AcceptorType, typename InitiatorType> struct Attempt
{
    Attempt(const std::string &name, const std::string &acceptorTrusts, const std::string &initiatorTrusts)
    {
        NullApplication application;
        MemoryStoreFactory factory;
        const int port = freePort();
        Printed output;
        {
            AcceptorType acceptor(application, factory, acceptorSettings(port, name, acceptorTrusts), acceptorLogs);
            acceptor.start();
            InitiatorType initiator(application, factory, initiatorSettings(port, name, initiatorTrusts),
                                    initiatorLogs);
            initiator.start();
            within(
                std::chrono::seconds(5), [&]
                { return initiator.isLoggedOn() || acceptorLogs.contain(REFUSED) || initiatorLogs.contain(REFUSED); });
            loggedOn = initiator.isLoggedOn();
            initiator.stop(true);
            acceptor.stop(true);
        }
        printed = output.end();
    }

    RecordingLogs acceptorLogs;
    RecordingLogs initiatorLogs;
    bool loggedOn = false;
    std::string printed;
};

// Ends a connection by a reset.
void reset(int connection)
{
    const linger atOnce{1, 0};
    ::setsockopt(connection, SOL_SOCKET, SO_LINGER, &atOnce, sizeof(atOnce));
    ::close(connection);
}

// The first message of a TLS handshake, as a client sends it.
std::string clientHello()
{
    SSL_CTX *context = SSL_CTX_new(TLS_client_method());
    SSL *ssl = SSL_new(context);
    SSL_set_bio(ssl, BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem()));
    SSL_connect(ssl); // fails, since there is no answer to read
    ERR_clear_error();
    char hello[8192];
    const int size = BIO_read(SSL_get_wbio(ssl), hello, sizeof(hello));
    SSL_free(ssl);
    SSL_CTX_free(context);
    return std::string(hello, std::max(size, 0));
}

template <typename InitiatorType> void checkInitiator(const std::string &name)
{
    SECTION("aServerItTrusts")
    {
        Attempt<SSLSocketAcceptor, InitiatorType> attempt(name, THE_CA, THE_CA);
        CHECK(attempt.loggedOn);
        CHECK(attempt.initiatorLogs.holds(PEER + SERVER + ISSUED));
        CHECK(attempt.printed == "");
    }
    SECTION("aServerItRefuses")
    {
        Attempt<SSLSocketAcceptor, InitiatorType> attempt(name, THE_CA, NO_CA);
        CHECK_FALSE(attempt.loggedOn);
        CHECK(attempt.initiatorLogs.holds(REFUSED_CA + SERVER));
        CHECK(attempt.initiatorLogs.holds(REASON));
        CHECK(attempt.printed == "");
    }
    SECTION("aServerItRefusesThatHasNoCA")
    {
        Attempt<SSLSocketAcceptor, InitiatorType> attempt(name, NONE, NO_CA);
        CHECK(attempt.initiatorLogs.holds(REFUSED_PEER + SERVER + ISSUED));
    }
    SECTION("aServerThatResetsTheConnection")
    {
        NullApplication application;
        MemoryStoreFactory factory;
        RecordingLogs logs;
        Listener listener;
        InitiatorType initiator(application, factory, initiatorSettings(listener.port(), name, THE_CA), logs);
        initiator.start();
        const int connection = listener.accept(std::chrono::seconds(5));
        char hello;
        CHECK(::recv(connection, &hello, 1, 0) == 1);
        reset(connection);
        CHECK(within(std::chrono::seconds(5), [&] { return logs.holds(RESET); }));
        initiator.stop(true);
        CHECK(logs.holds("transport event SSL_connect failed with SSL error 5"));
    }
}

template <typename AcceptorType> void checkAcceptor(const std::string &name)
{
    SECTION("aClientItTrusts")
    {
        Attempt<AcceptorType, SSLSocketInitiator> attempt(name, THE_CA, THE_CA);
        CHECK(attempt.loggedOn);
        CHECK(attempt.acceptorLogs.holds(PEER + CLIENT + ISSUED));
        CHECK(attempt.printed == "");
    }
    SECTION("aClientItRefuses")
    {
        Attempt<AcceptorType, SSLSocketInitiator> attempt(name, NO_CA, THE_CA);
        CHECK_FALSE(attempt.loggedOn);
        CHECK(attempt.acceptorLogs.holds(REFUSED_CA + CLIENT));
        CHECK(attempt.acceptorLogs.holds(REASON));
        CHECK(attempt.printed == "");
    }
    SECTION("aClientItRefusesThatHasNoCA")
    {
        Attempt<AcceptorType, SSLSocketInitiator> attempt(name, NO_CA, NONE);
        CHECK(attempt.acceptorLogs.holds(REFUSED_PEER + CLIENT + ISSUED));
    }
    for (const bool answered : {false, true})
    {
        DYNAMIC_SECTION("aClientThatResetsTheConnection" << (answered ? "OnceAnswered" : "AtOnce"))
        {
            NullApplication application;
            MemoryStoreFactory factory;
            RecordingLogs logs;
            const int port = freePort();
            AcceptorType acceptor(application, factory, acceptorSettings(port, name, THE_CA), logs);
            acceptor.start();
            const int connection = connectTo(port);
            if (answered)
            {
                const std::string hello = clientHello();
                char answer;
                CHECK(::send(connection, hello.data(), hello.size(), MSG_NOSIGNAL) ==
                      static_cast<ssize_t>(hello.size()));
                CHECK(::recv(connection, &answer, 1, 0) == 1);
            }
            reset(connection);
            CHECK(within(std::chrono::seconds(5), [&] { return logs.contain("transport event Failed to accept "); }));
            acceptor.stop(true);
            CHECK(logs.holds(RESET));
            CHECK(logs.contain(" from 127.0.0.1 on port " + std::to_string(port)));
            CHECK_FALSE(logs.contain("UNKNOWN"));
        }
    }
    SECTION("aConnectionThatEndsBeforeItsFirstMessage")
    {
        NullApplication application;
        MemoryStoreFactory factory;
        RecordingLogs logs;
        const int port = freePort();
        std::stringstream config;
        config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
               << "\nNonStopSession=Y\nUseDataDictionary=N\n"
               << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
               << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
               << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << name << "\nTargetCompID=CLIENT\n";
        bool connected = false;
        Printed output;
        {
            AcceptorType acceptor(application, factory, SessionSettings(config), logs);
            acceptor.start();
            {
                Wire wire(port, true);
                connected = wire.connected();
            }
            within(std::chrono::seconds(5), [&] { return logs.contain("transport event SSL read error <"); });
            acceptor.stop(true);
        }
        const std::string printed = output.end();
        CHECK(connected);
        CHECK(logs.contain("transport event SSL read error <"));
        CHECK(printed == "");
    }
}
} // namespace

TEST_CASE("SSLCertificateLogTests")
{
    SECTION("SSLSocketInitiator") { checkInitiator<SSLSocketInitiator>("CERTREACTOR"); }
    SECTION("ThreadedSSLSocketInitiator") { checkInitiator<ThreadedSSLSocketInitiator>("CERTTHREADED"); }
    SECTION("SSLSocketAcceptor") { checkAcceptor<SSLSocketAcceptor>("CERTATREACTOR"); }
    SECTION("ThreadedSSLSocketAcceptor") { checkAcceptor<ThreadedSSLSocketAcceptor>("CERTATTHREADED"); }
}

#endif
