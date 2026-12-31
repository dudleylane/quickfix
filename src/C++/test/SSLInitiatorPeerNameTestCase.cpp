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
#include "catch_amalgamated.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>

using namespace FIX;

// An SSL initiator logs on only to a server whose certificate names the host it
// connected to (GHSA-rh2f, 36c2baaf): its connection calls ssl_set_peer_host with
// the configured host. The verification tests called that function themselves,
// so removing the initiators' calls passed every test (#129). The server's
// certificate here names only the IP address 127.0.0.1.

namespace
{
std::string certPath(const std::string &leaf) { return TestSettings::specPath + "/../bin/cfg/certs/" + leaf; }

bool localhostIsLoopback()
{
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo *result = nullptr;
    if (::getaddrinfo("localhost", nullptr, &hints, &result) != 0)
    {
        return false;
    }
    const bool loopback = reinterpret_cast<sockaddr_in *>(result->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    ::freeaddrinfo(result);
    return loopback;
}

SessionSettings acceptorSettings(int port, const std::string &name, const std::string &more = "")
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\n"
           << "ServerCertificateFile=" << certPath("127_0_0_1_server.crt") << "\n"
           << "ServerCertificateKeyFile=" << certPath("127_0_0_1_server.key") << "\n"
           << more << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" << name << "\nTargetCompID=CLIENT\n";
    return SessionSettings(config);
}

SessionSettings initiatorSettings(int port, const std::string &name, const std::string &host, bool verify,
                                  const std::string &more = "")
{
    std::stringstream config;
    config << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=" << host << "\nSocketConnectPort=" << port
           << "\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=30\n"
           << "CertificationAuthoritiesFile=" << certPath("certs/cacert.pem") << "\n"
           << "ClientCertificateFile=" << certPath("127_0_0_1_client.crt") << "\n"
           << "ClientCertificateKeyFile=" << certPath("127_0_0_1_client.key") << "\n"
           << (verify ? "" : "CertificateVerifyLevel=0\n") << more
           << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=CLIENT\n"
           << "TargetCompID=" << name << "\n";
    return SessionSettings(config);
}

template <typename InitiatorType> bool logsOn(const std::string &name, const std::string &host, bool verify)
{
    NullApplication application;
    MemoryStoreFactory factory;
    const int port = freePort();
    SSLSocketAcceptor acceptor(application, factory, acceptorSettings(port, name));
    acceptor.start();
    InitiatorType initiator(application, factory, initiatorSettings(port, name, host, verify));
    initiator.start();

    // A refused handshake leaves the session disconnected until its next attempt,
    // 30 s away, so four seconds is a fair wait either way.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!initiator.isLoggedOn() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const bool loggedOn = initiator.isLoggedOn();
    initiator.stop(true);
    acceptor.stop(true);
    return loggedOn;
}

template <typename InitiatorType> void check(const std::string &name)
{
    REQUIRE(localhostIsLoopback()); // else "localhost" would test nothing

    SECTION("aCertificateForAnotherNameIsRefused")
    {
        CHECK_FALSE(logsOn<InitiatorType>(name + "1", "localhost", true));
    }

    SECTION("aCertificateForTheHostIsAccepted") { CHECK(logsOn<InitiatorType>(name + "2", "127.0.0.1", true)); }

    SECTION("verifyLevelZeroSkipsTheName") { CHECK(logsOn<InitiatorType>(name + "3", "localhost", false)); }
}
} // namespace

TEST_CASE("SSLInitiatorPeerNameTests")
{
    SECTION("SSLSocketInitiator") { check<SSLSocketInitiator>("PEERREACTOR"); }
    SECTION("ThreadedSSLSocketInitiator") { check<ThreadedSSLSocketInitiator>("PEERTHREADED"); }
}

// A certificate that its CA has revoked is refused by whichever side loads the CA's list, whose settings nothing tested
// before. The initiators ignored them (GHSA-g559-mvc8-295g).
namespace
{
template <auto Free> struct Freed
{
    template <typename T> void operator()(T *p) const { Free(p); }
};
using Bio = std::unique_ptr<BIO, Freed<BIO_free>>;
using Certificate = std::unique_ptr<X509, Freed<X509_free>>;

Certificate certificate(const std::string &leaf)
{
    Bio in(BIO_new_file(certPath(leaf).c_str(), "r"));
    REQUIRE(in);
    return Certificate(PEM_read_bio_X509(in.get(), nullptr, nullptr, nullptr));
}

// A list of the example CA's, good for a day, that revokes one certificate. The folder is named as a
// CertificateRevocationListDirectory has it, by the hash of the CA's name.
class RevocationList
{
public:
    explicit RevocationList(const std::string &revoked) : m_folder(newFolder())
    {
        const Certificate ca = certificate("certs/cacert.pem");
        const Certificate leaf = certificate(revoked);
        REQUIRE((ca && leaf));
        Bio in(BIO_new_file(certPath("private/cakey.pem").c_str(), "r"));
        REQUIRE(in);
        std::unique_ptr<EVP_PKEY, Freed<EVP_PKEY_free>> key(PEM_read_bio_PrivateKey(in.get(), 0, 0, 0));
        std::unique_ptr<X509_CRL, Freed<X509_CRL_free>> crl(X509_CRL_new());
        const std::time_t now = std::time(nullptr);
        using Time = std::unique_ptr<ASN1_TIME, Freed<ASN1_TIME_free>>;
        const Time from(ASN1_TIME_adj(nullptr, now, -1, 0));
        const Time to(ASN1_TIME_adj(nullptr, now, 1, 0));
        X509_CRL_set_version(crl.get(), 1);
        X509_CRL_set_issuer_name(crl.get(), X509_get_subject_name(ca.get()));
        X509_CRL_set1_lastUpdate(crl.get(), from.get());
        X509_CRL_set1_nextUpdate(crl.get(), to.get());
        X509_REVOKED *entry = X509_REVOKED_new();
        X509_REVOKED_set_serialNumber(entry, X509_get_serialNumber(leaf.get()));
        X509_REVOKED_set_revocationDate(entry, from.get());
        X509_CRL_add0_revoked(crl.get(), entry); // owns the entry now
        REQUIRE(X509_CRL_sign(crl.get(), key.get(), EVP_sha256()) > 0);

        char name[16];
        std::snprintf(name, sizeof(name), "%08lx.r0", X509_NAME_hash(X509_get_subject_name(ca.get())));
        m_file = m_folder / name;
        Bio written(BIO_new_file(m_file.c_str(), "w"));
        REQUIRE((written && PEM_write_bio_X509_CRL(written.get(), crl.get()) == 1));
    }
    ~RevocationList()
    {
        std::error_code ignored;
        std::filesystem::remove(m_file, ignored);
        std::filesystem::remove(m_folder, ignored);
    }

    std::string asFile() const { return "CertificateRevocationListFile=" + m_file.string() + "\n"; }
    std::string asDirectory() const { return "CertificateRevocationListDirectory=" + m_folder.string() + "\n"; }

private:
    // Not named after the process ID: under test/isolate.sh every ut has the same one, and two of them at a time took
    // each other's list (#308 was the same mistake).
    static std::string newFolder()
    {
        std::string name = (std::filesystem::temp_directory_path() / "quickfix-ut-crl-XXXXXX").string();
        if (!::mkdtemp(name.data()))
        {
            throw std::runtime_error("cannot make " + name);
        }
        return name;
    }

    std::filesystem::path m_folder;
    std::filesystem::path m_file;
};

// What comes of one attempt to connect, by the initiator's session or by the log of the side that refuses.
template <typename AcceptorType, typename InitiatorType>
std::string outcome(const std::string &name, const std::string &toAcceptor, const std::string &toInitiator)
{
    NullApplication application;
    MemoryStoreFactory factory;
    RecordingLogs acceptorLogs, initiatorLogs;
    const int port = freePort();
    AcceptorType acceptor(application, factory, acceptorSettings(port, name, toAcceptor), acceptorLogs);
    acceptor.start();
    InitiatorType initiator(application, factory, initiatorSettings(port, name, "127.0.0.1", true, toInitiator),
                            initiatorLogs);
    initiator.start();
    std::string result = "neither";
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
         result == "neither" && std::chrono::steady_clock::now() < end;)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (initiator.isLoggedOn())
        {
            result = "logged on";
        }
        else if (initiatorLogs.holds("transport event SSL_connect failed with SSL error 1"))
        {
            result = "refused by the initiator";
        }
        else if (acceptorLogs.holds("transport event SSL failure reason: certificate verify failed"))
        {
            result = "refused by the acceptor";
        }
    }
    initiator.stop(true);
    acceptor.stop(true);
    return result;
}

template <typename InitiatorType> void checkInitiator(const std::string &name)
{
    const auto with = [&name](const std::string &number, const std::string &list)
    { return outcome<SSLSocketAcceptor, InitiatorType>(name + number, "", list); };
    {
        const RevocationList server("127_0_0_1_server.crt");
        CHECK(with("1", server.asFile()) == "refused by the initiator");
        CHECK(with("2", server.asDirectory()) == "refused by the initiator");
    }
    CHECK(with("3", RevocationList("127_0_0_1_client.crt").asFile()) == "logged on");
}

template <typename AcceptorType> void checkAcceptor(const std::string &name)
{
    const auto with = [&name](const std::string &number, const std::string &list)
    {
        const std::string verify = "CertificateVerifyLevel=1\nCertificationAuthoritiesFile=";
        return outcome<AcceptorType, SSLSocketInitiator>(name + number,
                                                         verify + certPath("certs/cacert.pem") + "\n" + list, "");
    };
    {
        const RevocationList client("127_0_0_1_client.crt");
        CHECK(with("1", client.asFile()) == "refused by the acceptor");
        CHECK(with("2", client.asDirectory()) == "refused by the acceptor");
    }
    CHECK(with("3", RevocationList("127_0_0_1_server.crt").asFile()) == "logged on");
}
} // namespace

TEST_CASE("SSLRevocationListTests")
{
    SECTION("SSLSocketInitiator") { checkInitiator<SSLSocketInitiator>("REVOKEDBYREACTOR"); }
    SECTION("ThreadedSSLSocketInitiator") { checkInitiator<ThreadedSSLSocketInitiator>("REVOKEDBYTHREADED"); }
    SECTION("SSLSocketAcceptor") { checkAcceptor<SSLSocketAcceptor>("REVOKEDATREACTOR"); }
    SECTION("ThreadedSSLSocketAcceptor") { checkAcceptor<ThreadedSSLSocketAcceptor>("REVOKEDATTHREADED"); }
}

#endif
