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

// #221: on the poll() path, Initiator::stop() waited 10 s with no thread driving the session, then enabled the
// sessions again. That discarded the queued Logout: the session stayed logged on with its socket open, the peer was
// never logged out, and the application got no onLogout. stop() now hands the logout to onPoll()'s drain, as #203 did
// for the reactor acceptors. start() and block() finish a pending drain first, as #222 made the acceptors do. Each case
// here plays the acceptor with a raw socket, TLS for SSLSocketInitiator. On the commit before #221 every case but the
// stress case, which guards only the deferral #221 adds, fails by a bound, never by hanging: stop() takes 10 s there,
// and the peer reads no Logout and sees no close. The last case, InitiatorStopStartsNoSessionTests, holds the other
// paths' stop() to what the poll() path's drain does: it starts no session that was down as it began, and a connection
// being made as it began sends no Logon (#282). InitiatorStopClosesWhatIsLeftTests holds them to the drain's other
// half: what is left when the start()/block() path's stop() ends -- a connection whose Logon went unanswered, or one
// still in its TLS handshake -- is closed, and a restart logs on afresh (#250).
// InitiatorStopFromTheFirstConnectPassTests holds that drain to a stop() made before the run's first pass, from a Log
// event in its connect() pass (#264), a first poll()'s included (#253). The disconnect cases are not stops, but checks
// these peers make easy: a connection another thread disconnects is closed (#236), and a session disconnected while its
// connection is still registered makes no Logon through it (#290).

#include "config.h"

#include "TestHelper.h"
#include <Initiator.h>
#include <Session.h>
#include <SocketInitiator.h>
#include <ThreadedSocketInitiator.h>
#include <Utility.h>
#if (HAVE_SSL > 0)
#include <SSLSocketInitiator.h>
#include <ThreadedSSLSocketInitiator.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif
#include <atomic>
#include <cerrno>
#include <chrono>
#include <dirent.h>
#include <fix42/Heartbeat.h>
#include <fix42/Logon.h>
#include <fix42/Logout.h>
#include <fstream>
#include <functional>
#include <netinet/in.h>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "catch_amalgamated.hpp"

using namespace FIX;

namespace
{
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

const SessionID initiatorSession("FIX.4.2", "TW", "ISLD");

// Counts the session callbacks, and the Logons the session makes: toAdmin() is shown each, sent or not. If
// stopOnLogout is set, onLogout calls stopper -- a stop() from a callback.
class CountingApplication : public NullApplication
{
public:
    std::atomic<int> logons{0};
    std::atomic<int> logouts{0};
    std::atomic<int> logonsMade{0};
    std::atomic<bool> stopOnLogout{false};
    std::function<void()> stopper;

    void toAdmin(Message &message, const SessionID &) override
    {
        if (message.getHeader().getField(FIELD::MsgType) == MsgType_Logon)
        {
            ++logonsMade;
        }
    }
    void onLogon(const SessionID &) override { ++logons; }
    void onLogout(const SessionID &) override
    {
        ++logouts;
        if (stopOnLogout.exchange(false) && stopper)
        {
            stopper();
        }
    }
    void fromApp(const Message &, const SessionID &)
        EXCEPT(FieldNotFound, IncorrectDataFormat, IncorrectTagValue, UnsupportedMessageType)
    {
    }
};

// The acceptor the initiator connects to: a listening socket on a free loopback port, which the test reads and
// answers by hand. A backlog of 0 lets one connection wait in the accept queue and holds the next one's connect in
// flight until that one is accepted. Made not listening, it holds its port and refuses every connection until listen().
class Listener
{
public:
    explicit Listener(int backlog = 16, bool listening = true)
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
        if (listening)
        {
            listen(backlog);
        }
        socket_setnonblock(m_fd);
    }
    ~Listener() { ::close(m_fd); }
    Listener(const Listener &) = delete;
    Listener &operator=(const Listener &) = delete;

    uint16_t port() const { return m_port; }
    void listen(int backlog = 16) const { ::listen(m_fd, backlog); }
    // A connection waiting in the accept queue, or INVALID_SOCKET_HANDLE.
    socket_handle acceptNow() const
    {
        const int s = ::accept(m_fd, nullptr, nullptr);
        return s < 0 ? INVALID_SOCKET_HANDLE : s;
    }
    // Accepts and closes every connection waiting; returns how many there were.
    int discardWaiting() const
    {
        int count = 0;
        for (socket_handle s = acceptNow(); s != INVALID_SOCKET_HANDLE; s = acceptNow())
        {
            ::close(s);
            ++count;
        }
        return count;
    }

private:
    int m_fd;
    uint16_t m_port;
};

// The acceptor's end of one connection, and what the initiator has sent on it.
struct Peer
{
    socket_handle fd = INVALID_SOCKET_HANDLE;
    std::string received;

    Peer() = default;
    Peer(const Peer &) = delete;
    Peer &operator=(const Peer &) = delete;
    ~Peer()
    {
        if (fd != INVALID_SOCKET_HANDLE)
        {
            ::close(fd);
        }
    }

    bool connected() const { return fd != INVALID_SOCKET_HANDLE; }
    void read()
    {
        char buffer[4096];
        ssize_t size;
        while (connected() && (size = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT)) > 0)
        {
            received.append(buffer, size);
        }
    }
    bool has(const std::string &msgType) const
    {
        return received.find("\00135=" + msgType + "\001") != std::string::npos;
    }
    bool send(const std::string &message) const
    {
        return ::send(fd, message.c_str(), message.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(message.size());
    }
    // True once the initiator has closed this connection (EOF or reset), reading for up to wait, and at least once.
    bool closedWithin(milliseconds wait)
    {
        const auto start = Clock::now();
        char buffer[4096];
        for (;;)
        {
            const ssize_t size = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
            if (size == 0 || (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
            {
                return true;
            }
            if (size > 0)
            {
                received.append(buffer, size);
                continue;
            }
            if (Clock::now() - start >= wait)
            {
                return false;
            }
            std::this_thread::sleep_for(milliseconds(10));
        }
    }
};

SessionSettings initiatorSettings(uint16_t port, int reconnectInterval = 30, const std::string &extra = "")
{
    std::stringstream input;
    input << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
          << "\nReconnectInterval=" << reconnectInterval
          << "\nHeartBtInt=30\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n"
          << extra << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=ISLD\n";
    return SessionSettings(input);
}

// From the acceptor to the initiator.
std::string logonReply(int seq)
{
    FIX42::Logon logon;
    logon.getHeader().set(SenderCompID("ISLD"));
    logon.getHeader().set(TargetCompID("TW"));
    logon.getHeader().set(MsgSeqNum(seq));
    logon.getHeader().set(SendingTime::now());
    logon.set(EncryptMethod(0));
    logon.set(HeartBtInt(30));
    return logon.toString();
}

std::string logoutReply(int seq)
{
    FIX42::Logout logout;
    logout.getHeader().set(SenderCompID("ISLD"));
    logout.getHeader().set(TargetCompID("TW"));
    logout.getHeader().set(MsgSeqNum(seq));
    logout.getHeader().set(SendingTime::now());
    return logout.toString();
}

std::string heartbeatFromPeer(int seq)
{
    FIX42::Heartbeat heartbeat;
    heartbeat.getHeader().set(SenderCompID("ISLD"));
    heartbeat.getHeader().set(TargetCompID("TW"));
    heartbeat.getHeader().set(MsgSeqNum(seq));
    heartbeat.getHeader().set(SendingTime::now());
    return heartbeat.toString();
}

// Waits up to wait for the initiator's next connection to the listener, reading it until its Logon has arrived;
// nothing here polls, for an initiator a start() thread or block() drives.
bool acceptLogon(Listener &listener, Peer &peer, milliseconds wait)
{
    const auto start = Clock::now();
    while (Clock::now() - start < wait)
    {
        if (!peer.connected())
        {
            peer.fd = listener.acceptNow();
        }
        peer.read();
        if (peer.has("A"))
        {
            return true;
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
    return false;
}

// Polls the initiator until its connection reaches the listener and its Logon has arrived.
bool pollToLogon(Initiator &initiator, Listener &listener, Peer &peer)
{
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(10))
    {
        initiator.poll();
        if (!peer.connected())
        {
            peer.fd = listener.acceptNow();
        }
        peer.read();
        if (peer.has("A"))
        {
            return true;
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
    return false;
}

// Logs a poll()-driven initiator on: answers its Logon and polls until onLogon.
bool logOnThroughPoll(Initiator &initiator, Listener &listener, Peer &peer, CountingApplication &app)
{
    if (!pollToLogon(initiator, listener, peer) || !peer.send(logonReply(1)))
    {
        return false;
    }
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(10) && app.logons.load() == 0)
    {
        initiator.poll();
        std::this_thread::sleep_for(milliseconds(5));
    }
    return app.logons.load() == 1;
}

// Polls a stopped initiator until poll() returns false, answering the peer's first Logout when answer is set. The
// time that took, or -1 if 15 s passed. PeerType is Peer or, for SSLSocketInitiator, TlsPeer.
template <typename PeerType> double pollPeerToFalse(Initiator &initiator, PeerType *peer, bool answer, int seq)
{
    const auto start = Clock::now();
    bool answered = false;
    while (Clock::now() - start < seconds(15))
    {
        if (!initiator.poll())
        {
            return std::chrono::duration<double>(Clock::now() - start).count();
        }
        if (peer && peer->connected())
        {
            peer->read();
            if (answer && !answered && peer->has("5"))
            {
                answered = peer->send(logoutReply(seq));
            }
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
    return -1;
}

double pollToFalse(Initiator &initiator, Peer *peer, bool answer, int seq = 2)
{
    return pollPeerToFalse(initiator, peer, answer, seq);
}

// Polls the initiator every 10 ms for period.
void pollFor(Initiator &initiator, milliseconds period)
{
    const auto start = Clock::now();
    while (Clock::now() - start < period)
    {
        initiator.poll();
        std::this_thread::sleep_for(milliseconds(10));
    }
}

// Answers the initiator's Logout on the peer's connection from a thread of its own, for a drain the test cannot poll
// from -- one inside start() or block(), or a stop() waiting for its sessions to log out.
class LogoutAnswerer
{
public:
    LogoutAnswerer(Peer &peer, int seq)
        : m_thread(
              [this, &peer, seq]()
              {
                  const auto start = Clock::now();
                  while (Clock::now() - start < seconds(10))
                  {
                      peer.read();
                      if (peer.has("5"))
                      {
                          answered = peer.send(logoutReply(seq));
                          return;
                      }
                      std::this_thread::sleep_for(milliseconds(5));
                  }
              })
    {
    }
    ~LogoutAnswerer() { join(); }
    void join()
    {
        if (m_thread.joinable())
        {
            m_thread.join();
        }
    }
    std::atomic<bool> answered{false};

private:
    std::thread m_thread;
};

// Runs a call -- block() unless another is given -- on a thread of its own. Its destructor stops the initiator before
// joining, so that a failed check can neither leave the call running for ever nor destroy the thread unjoined.
class Caller
{
public:
    explicit Caller(
        Initiator &initiator, std::function<void(Initiator &)> call = [](Initiator &i) { i.block(); })
        : m_initiator(initiator), m_thread(
                                      [this, call]()
                                      {
                                          try
                                          {
                                              call(m_initiator);
                                          }
                                          catch (std::exception &)
                                          {
                                          }
                                          returned = true;
                                      })
    {
    }
    ~Caller()
    {
        m_initiator.stop();
        m_thread.join();
    }
    bool returnedWithin(milliseconds wait) const
    {
        const auto start = Clock::now();
        while (!returned && Clock::now() - start < wait)
        {
            std::this_thread::sleep_for(milliseconds(5));
        }
        return returned;
    }
    std::atomic<bool> returned{false};

private:
    Initiator &m_initiator;
    std::thread m_thread;
};

// Logs a started initiator on again after a restart: accepts its new connection, answers the Logon. True once the
// application has seen that logon.
bool logsOnAgain(Listener &listener, Peer &peer, CountingApplication &app, int seq)
{
    if (!acceptLogon(listener, peer, milliseconds(5000)) || !peer.send(logonReply(seq)))
    {
        return false;
    }
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(5) && app.logons.load() < 2)
    {
        std::this_thread::sleep_for(milliseconds(5));
    }
    return app.logons.load() == 2;
}

// How many of this process's own descriptors are TCP sockets to remotePort, in any state.
int ownSocketsTo(uint16_t remotePort)
{
    std::set<std::string> inodes;
    if (DIR *dir = ::opendir("/proc/self/fd"))
    {
        while (dirent *entry = ::readdir(dir))
        {
            char target[64];
            const std::string path = std::string("/proc/self/fd/") + entry->d_name;
            const ssize_t size = ::readlink(path.c_str(), target, sizeof(target) - 1);
            if (size > 0)
            {
                const std::string link(target, size);
                if (link.rfind("socket:[", 0) == 0)
                {
                    inodes.insert(link.substr(8, link.size() - 9));
                }
            }
        }
        ::closedir(dir);
    }
    std::ifstream tcp("/proc/net/tcp");
    std::string line;
    std::getline(tcp, line);
    int count = 0;
    while (std::getline(tcp, line))
    {
        std::istringstream fields(line);
        std::string slot, local, remote, st, queues, timer, retransmits, uid, timeout, inode;
        fields >> slot >> local >> remote >> st >> queues >> timer >> retransmits >> uid >> timeout >> inode;
        const std::string::size_type colon = remote.find(':');
        if (colon != std::string::npos && std::stoul(remote.substr(colon + 1), nullptr, 16) == remotePort &&
            inodes.count(inode))
        {
            ++count;
        }
    }
    return count;
}

// CPU time this process has used, all threads.
double cpuSeconds()
{
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec + (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

// True once no socket of this process is connected to the port, checking for up to wait.
bool noOwnSocketsToWithin(uint16_t remotePort, milliseconds wait)
{
    const auto start = Clock::now();
    while (ownSocketsTo(remotePort) != 0)
    {
        if (Clock::now() - start >= wait)
        {
            return false;
        }
        std::this_thread::sleep_for(milliseconds(10));
    }
    return true;
}

// Logs a start()ed initiator on: reads its Logon, answers it, and waits for onLogon.
bool logOnStarted(Listener &listener, Peer &peer, CountingApplication &app)
{
    if (!acceptLogon(listener, peer, milliseconds(10000)) || !peer.send(logonReply(1)))
    {
        return false;
    }
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(10) && app.logons.load() == 0)
    {
        std::this_thread::sleep_for(milliseconds(5));
    }
    return app.logons.load() == 1;
}

#if (HAVE_SSL > 0)
std::string certsPath() { return TestSettings::specPath + "/../bin/cfg/certs/"; }

// The [DEFAULT] lines that give an SSL initiator the test certificates.
std::string tlsInitiatorLines()
{
    const std::string certs = certsPath();
    return "CertificationAuthoritiesFile=" + certs + "certs/cacert.pem\nClientCertificateFile=" + certs +
           "127_0_0_1_client.crt\nClientCertificateKeyFile=" + certs +
           "127_0_0_1_client.key\nCertificateVerifyLevel=0\n";
}

SessionSettings sslInitiatorSettings(uint16_t port, const std::string &extra = "", int reconnectInterval = 30)
{
    std::stringstream input;
    input << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" << port
          << "\nReconnectInterval=" << reconnectInterval
          << "\nHeartBtInt=30\nNonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\n"
          << tlsInitiatorLines() << extra << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=ISLD\n";
    return SessionSettings(input);
}

// Peer's TLS twin: the acceptor's end of one TLS connection, which the test reads and answers by hand. Non-blocking, so
// that the test steps the server's handshake between the polls that step the initiator's. OpenSSL's error queue is per
// thread, and the initiator's poll() runs on this one, so each call here leaves the queue empty.
class TlsPeer
{
public:
    TlsPeer() : m_ctx(SSL_CTX_new(TLS_server_method()))
    {
        const std::string certs = certsPath();
        loaded = SSL_CTX_use_certificate_file(m_ctx, (certs + "127_0_0_1_server.crt").c_str(), SSL_FILETYPE_PEM) == 1 &&
                 SSL_CTX_use_PrivateKey_file(m_ctx, (certs + "127_0_0_1_server.key").c_str(), SSL_FILETYPE_PEM) == 1;
        ERR_clear_error();
    }
    ~TlsPeer()
    {
        if (m_ssl)
        {
            SSL_free(m_ssl);
        }
        if (m_fd != INVALID_SOCKET_HANDLE)
        {
            ::close(m_fd);
        }
        SSL_CTX_free(m_ctx);
    }
    TlsPeer(const TlsPeer &) = delete;
    TlsPeer &operator=(const TlsPeer &) = delete;

    bool loaded = false;
    std::string received;

    // Accepts the initiator's connection once it is waiting, steps the server's handshake, and once that has
    // completed reads what has arrived.
    void step(const Listener &listener)
    {
        if (m_fd == INVALID_SOCKET_HANDLE)
        {
            m_fd = listener.acceptNow();
            if (m_fd == INVALID_SOCKET_HANDLE)
            {
                return;
            }
            socket_setnonblock(m_fd);
            m_ssl = SSL_new(m_ctx);
            SSL_set_fd(m_ssl, m_fd);
        }
        if (!m_handshaken)
        {
            m_handshaken = SSL_accept(m_ssl) == 1;
            ERR_clear_error();
            if (!m_handshaken)
            {
                return;
            }
        }
        read();
    }
    bool connected() const { return m_handshaken && !m_closed; }
    void read()
    {
        char buffer[4096];
        while (connected())
        {
            const int size = SSL_read(m_ssl, buffer, sizeof(buffer));
            if (size > 0)
            {
                received.append(buffer, size);
                continue;
            }
            const int error = SSL_get_error(m_ssl, size);
            ERR_clear_error();
            // A close_notify, or a close without one: either way the initiator has closed the connection.
            m_closed = error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE;
            return;
        }
    }
    bool has(const std::string &msgType) const
    {
        return received.find("\00135=" + msgType + "\001") != std::string::npos;
    }
    bool send(const std::string &message)
    {
        const int size = static_cast<int>(message.size());
        const bool sent = connected() && SSL_write(m_ssl, message.data(), size) == size;
        ERR_clear_error();
        return sent;
    }
    // True once the initiator has closed the connection, reading for up to wait, and at least once.
    bool closedWithin(milliseconds wait)
    {
        const auto start = Clock::now();
        for (;;)
        {
            read();
            if (m_closed)
            {
                return true;
            }
            if (Clock::now() - start >= wait)
            {
                return false;
            }
            std::this_thread::sleep_for(milliseconds(10));
        }
    }

private:
    SSL_CTX *m_ctx;
    SSL *m_ssl = nullptr;
    socket_handle m_fd = INVALID_SOCKET_HANDLE;
    bool m_handshaken = false;
    bool m_closed = false;
};

// pollToLogon over TLS: polls the SSLSocketInitiator through the handshake until its Logon has arrived.
bool tlsPollToLogon(Initiator &initiator, Listener &listener, TlsPeer &peer)
{
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(10))
    {
        initiator.poll();
        peer.step(listener);
        if (peer.has("A"))
        {
            return true;
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
    return false;
}

// logOnThroughPoll over TLS.
bool tlsLogOnThroughPoll(Initiator &initiator, Listener &listener, TlsPeer &peer, CountingApplication &app)
{
    if (!tlsPollToLogon(initiator, listener, peer) || !peer.send(logonReply(1)))
    {
        return false;
    }
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(10) && app.logons.load() == 0)
    {
        initiator.poll();
        std::this_thread::sleep_for(milliseconds(5));
    }
    return app.logons.load() == 1;
}

// logOnStarted over TLS: steps the server's side of the handshake while the initiator's own thread steps its side.
bool tlsLogOnStarted(Listener &listener, TlsPeer &peer, CountingApplication &app)
{
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(10) && !peer.has("A"))
    {
        peer.step(listener);
        std::this_thread::sleep_for(milliseconds(5));
    }
    if (!peer.has("A") || !peer.send(logonReply(1)))
    {
        return false;
    }
    while (Clock::now() - start < seconds(20) && app.logons.load() == 0)
    {
        std::this_thread::sleep_for(milliseconds(5));
    }
    return app.logons.load() == 1;
}

bool logOnStarted(Listener &listener, TlsPeer &peer, CountingApplication &app)
{
    return peer.loaded && tlsLogOnStarted(listener, peer, app);
}
#endif
} // namespace

namespace
{
// The peer that answers the Logout is logged out from poll(), and the stopped poll() loop then ends. stop() itself
// returns at once. A forced stop() hands poll() the same drain (#232): it used to log the session on again at once,
// discarding the Logout, and poll() then returned false at once with the session logged on and its connection open.
void checkInitiatorPollStopLogsOut(bool force)
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port(), 1));
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);

    const auto start = Clock::now();
    object.stop(force);
    CHECK(Clock::now() - start < seconds(1));
    // The logout is left to poll().
    CHECK(session->isLoggedOn());
    CHECK_FALSE(session->isEnabled());

    const double drained = pollToFalse(object, &peer, true);
    CHECK(drained >= 0);
    CHECK(drained < 5);
    CHECK(peer.has("5"));
    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(application.logouts.load() == 1);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->isEnabled());

    // Finished: poll() goes on returning false and connects nothing, though ReconnectInterval passes.
    bool polledTrue = false;
    const auto after = Clock::now();
    while (Clock::now() - after < milliseconds(1500))
    {
        polledTrue = object.poll() || polledTrue;
        std::this_thread::sleep_for(milliseconds(10));
    }
    CHECK_FALSE(polledTrue);
    CHECK(listener.discardWaiting() == 0);
}
} // namespace

TEST_CASE("InitiatorPollStopLogsOut") { checkInitiatorPollStopLogsOut(false); }

TEST_CASE("InitiatorPollStopForcedLogsOut") { checkInitiatorPollStopLogsOut(true); }

// A peer that never answers the Logout is cut off at the drain's 5 s cutoff, here well before its LogoutTimeout. The
// cutoff is a member armed once; the local it replaces was re-armed on every call and never fired.
TEST_CASE("InitiatorPollStopSilentPeerEndsAtTheCutoff")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port(), 30, "LogoutTimeout=10\n"));
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));

    object.stop();
    const double drained = pollToFalse(object, &peer, false);
    CHECK(drained >= 0);
    CHECK(drained < 7.5);
    CHECK(peer.has("5"));
    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(application.logouts.load() == 1);
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->isEnabled());
}

// Destroyed with the drain still pending -- nothing polls after stop() -- the initiator closes its connection and
// unregisters its session. Run under ASan, this checks that nothing touches what the destructor freed.
TEST_CASE("InitiatorPollStopThenDestroy")
{
    Listener listener;
    Peer peer;
    {
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketInitiator object(application, factory, initiatorSettings(listener.port()));
        REQUIRE(logOnThroughPoll(object, listener, peer, application));
        const auto start = Clock::now();
        object.stop();
        CHECK(Clock::now() - start < seconds(1));
    }
    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(Session::lookupSession(initiatorSession) == nullptr);
}

// stop() disables every session for the drain, not only the connected ones. Session ISLD2's connect is still in flight
// at stop() -- its acceptor's queue is full -- and completes while the drain waits for ISLD's Logout to be answered.
// Disabled, ISLD2 sends no Logon; the drain's end closes its connection and enables it again.
TEST_CASE("InitiatorPollStopConnectingSessionSendsNoLogon")
{
    Listener listener;
    Listener queueFull(0);
    socket_handle filler = createSocket(queueFull.port(), "127.0.0.1");
    REQUIRE(filler != INVALID_SOCKET_HANDLE);

    std::stringstream input;
    input << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nReconnectInterval=30\nHeartBtInt=30\n"
          << "NonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\nLogoutTimeout=10\n"
          << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=ISLD\nSocketConnectPort=" << listener.port()
          << "\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=ISLD2\nSocketConnectPort="
          << queueFull.port() << "\n";
    const SessionSettings settings(input);
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, settings);
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));

    object.stop();
    // Let ISLD2's connect through: once the filler leaves the queue, the kernel completes it at its next SYN.
    ::close(queueFull.acceptNow());
    ::close(filler);

    Peer second;
    auto secondConnected = Clock::now();
    bool answered = false;
    bool finished = false;
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(15))
    {
        if (!object.poll())
        {
            finished = true;
            break;
        }
        if (!second.connected())
        {
            second.fd = queueFull.acceptNow();
            secondConnected = Clock::now();
        }
        second.read();
        peer.read();
        // Hold the drain open until ISLD2 has been connected long enough for its timers to run.
        if (!answered && second.connected() && Clock::now() - secondConnected > milliseconds(300) && peer.has("5"))
        {
            answered = peer.send(logoutReply(2));
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
    REQUIRE(finished);
    REQUIRE(second.connected());
    CHECK(second.closedWithin(milliseconds(2000)));
    CHECK_FALSE(second.has("A"));
    CHECK(peer.has("5"));
    CHECK(application.logouts.load() == 1);
    CHECK(Session::lookupSession(initiatorSession)->isEnabled());
    CHECK(Session::lookupSession(SessionID("FIX.4.2", "TW", "ISLD2"))->isEnabled());
}

// start() on another thread than the one that polled finishes the drain there. The drain's first pass makes that
// thread the connector's owner before anything is disconnected, so the connection's socket is dropped and closed. A
// thread that does not own the monitor only shuts a socket down, leaving the drop to the owner's later passes; before
// #236 they never made it, so the socket stayed open, in the poll set, and the restarted reactor spun a core reporting
// it. Here the peer never answers the Logon, so the drain has only the disconnect to do.
TEST_CASE("InitiatorPollStopFinishedOnAnotherThreadClosesTheConnection")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port()));
    Peer peer;
    REQUIRE(pollToLogon(object, listener, peer));

    object.stop();
    Caller starter(object, [](Initiator &initiator) { initiator.start(); });
    REQUIRE(starter.returnedWithin(milliseconds(10000)));
    CHECK_FALSE(object.isStopped());

    CHECK(peer.closedWithin(milliseconds(2000)));
    // No socket of this process is left connected to the peer: ReconnectInterval keeps the restarted reactor from
    // reconnecting, and the old connection's socket is closed, not merely shut down.
    CHECK(ownSocketsTo(listener.port()) == 0);
    // And the restarted reactor is idle: nothing is left for it to report.
    const double before = cpuSeconds();
    std::this_thread::sleep_for(milliseconds(1500));
    CHECK(cpuSeconds() - before < 0.15);

    object.stop();
}

// poll() on another thread than the one that polled finishes the drain there, and once it has returned false nothing
// need poll again. The drain's first pass makes that thread the connector's owner before anything is disconnected, so
// the drain's own pass reports and closes the socket. Otherwise the drain's drops could only shut it down, and it would
// wait for later passes to find it: a restarted reactor makes them, but nothing does here.
TEST_CASE("InitiatorPollStopFinishedByAnotherPollerClosesTheConnection")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port()));
    Peer peer;
    REQUIRE(pollToLogon(object, listener, peer));

    object.stop();
    Caller poller(object,
                  [](Initiator &initiator)
                  {
                      while (initiator.poll())
                      {
                          std::this_thread::sleep_for(milliseconds(5));
                      }
                  });
    REQUIRE(poller.returnedWithin(milliseconds(10000)));

    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(ownSocketsTo(listener.port()) == 0);
}

// start() after a poll()-path stop that nothing polled finishes the drain first -- the Logout, the answer, the close --
// and then starts the initiator, which connects and logs on again.
TEST_CASE("InitiatorPollStopThenStartRestarts")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port(), 1));
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));
    object.stop();

    {
        LogoutAnswerer answerer(peer, 2);
        object.start();
        answerer.join();
        CHECK(answerer.answered);
    }
    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(application.logouts.load() == 1);
    CHECK_FALSE(object.isStopped());

    Peer again;
    CHECK(logsOnAgain(listener, again, application, 3));
    {
        LogoutAnswerer answerer(again, 4);
        object.stop();
    }
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->isEnabled());
}

// The same through block() on another thread; stop() then ends block().
TEST_CASE("InitiatorPollStopThenBlockRestarts")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port(), 1));
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));
    object.stop();

    Peer again;
    {
        LogoutAnswerer answerer(peer, 2);
        Caller blocker(object);
        answerer.join();
        CHECK(answerer.answered);
        CHECK(peer.closedWithin(milliseconds(2000)));
        CHECK(logsOnAgain(listener, again, application, 3));
        LogoutAnswerer second(again, 4);
        object.stop();
        CHECK(blocker.returnedWithin(milliseconds(5000)));
    }
    CHECK(application.logouts.load() == 2);
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    CHECK(session->isEnabled());
}

// An initiator poll() started, handed to block() with no stop() between, goes on running: its session stays logged on,
// and a stop() from another thread then logs it out through block()'s reactor.
TEST_CASE("InitiatorPollStartedThenBlockThenStop")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port()));
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);

    {
        Caller blocker(object);
        std::this_thread::sleep_for(milliseconds(300));
        CHECK(session->isLoggedOn());
        LogoutAnswerer answerer(peer, 2);
        object.stop();
        CHECK(blocker.returnedWithin(milliseconds(5000)));
        answerer.join();
        CHECK(answerer.answered);
    }
    CHECK(application.logouts.load() == 1);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->isEnabled());
}

namespace
{
// Logs an initiator on through poll(), stops it, and starts restartCall on a thread of its own -- start() or block()
// -- which runs the drain. Once the peer has the drain's Logout, stop() comes from this thread and must cancel the
// restart. The drain is then let finish, and the initiator stays stopped: it neither runs nor reconnects, though
// ReconnectInterval passes.
void checkStopDuringTheRestartCancels(const std::function<void(Initiator &)> &restartCall)
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port(), 1, "LogoutTimeout=10\n"));
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));
    object.stop();

    Caller restarter(object, restartCall);
    const auto start = Clock::now();
    while (!peer.has("5") && Clock::now() - start < seconds(5))
    {
        peer.read();
        std::this_thread::sleep_for(milliseconds(5));
    }
    REQUIRE(peer.has("5"));
    object.stop();
    peer.send(logoutReply(2));

    CHECK(restarter.returnedWithin(milliseconds(8000)));
    CHECK(object.isStopped());
    std::this_thread::sleep_for(milliseconds(1500));
    CHECK(listener.discardWaiting() == 0);
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    CHECK(session->isEnabled());
    // A restart the stop() failed to cancel is running: the Caller stops it.
}
} // namespace

TEST_CASE("InitiatorPollStopStopDuringTheRestartCancelsStart")
{
    checkStopDuringTheRestartCancels([](Initiator &initiator) { initiator.start(); });
}

TEST_CASE("InitiatorPollStopStopDuringTheRestartCancelsBlock")
{
    checkStopDuringTheRestartCancels([](Initiator &initiator) { initiator.block(); });
}

// A stop() from a callback the restart's drain delivers belongs to the stop being finished: it does nothing, and the
// restart goes ahead, as it does while polling to false.
TEST_CASE("InitiatorPollStopStopFromARestartDrainCallbackDoesNotCancel")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port(), 1));
    application.stopper = [&object]() { object.stop(); };
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));
    object.stop();

    application.stopOnLogout = true;
    {
        LogoutAnswerer answerer(peer, 2);
        object.start();
        answerer.join();
        CHECK(answerer.answered);
    }
    CHECK_FALSE(application.stopOnLogout);
    CHECK_FALSE(object.isStopped());

    Peer again;
    CHECK(logsOnAgain(listener, again, application, 3));
    LogoutAnswerer answerer(again, 4);
    object.stop();
}

// stop() calls made before start(), on an initiator already stopped, cancel nothing: there is no start in progress for
// them to record against.
TEST_CASE("InitiatorPollStopEarlierStopsDoNotCancelALaterStart")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port(), 1));
    Peer peer;
    REQUIRE(logOnThroughPoll(object, listener, peer, application));
    object.stop();
    object.stop();
    object.stop();

    {
        LogoutAnswerer answerer(peer, 2);
        object.start();
    }
    CHECK_FALSE(object.isStopped());

    Peer again;
    CHECK(logsOnAgain(listener, again, application, 3));
    LogoutAnswerer answerer(again, 4);
    object.stop();
}

namespace
{
// block() taking over an initiator poll() started, racing a stop() from another thread. However they interleave, once
// both have returned and the initiator is stopped, no drain is left pending: the session is enabled. A stop() that
// lands while block() takes over has its drain finished by block(), which it cancels; one that lands after is a stop()
// of the running block(). block() rather than start(): a stop() racing start()'s thread spawn is #233. A forced stop()
// leaves the same drain on the poll() path (#232), so it races the take-over the same way.
void checkAStopDuringAHandOverLeavesNoDrain(bool force)
{
    int iterations = 0;
    int leftDisabled = 0;
    // How the iterations went: block() cancelled by the stop(); block() gone ahead after finishing the stop's drain,
    // stopped below; block() taking over first, the stop() a stop of it.
    int cancelled = 0;
    int wentAhead = 0;
    int stoppedRunning = 0;
    // Where stop() lands against block()'s take-over: a spin of offset steps before block() when positive, before
    // stop() when negative. Each iteration moves it toward the boundary between stop() landing first and block()
    // taking over first, where the interleavings this checks lie, and scheduling noise spreads the iterations around
    // that boundary.
    int offset = 0;
    // A count of iterations, not a time: on two CPUs an iteration takes about three times as long as on an idle
    // machine, and a 5 s bound ran a third of the iterations there, with the interleavings checked rarer in each
    // (#298).
    while (iterations < 2000)
    {
        Listener listener;
        // ReconnectInterval=0: a block() that goes ahead after finishing a drain reconnects at once, which gives the
        // loop below a connection to wake its reactor through.
        CountingApplication application;
        MemoryStoreFactory factory;
        SocketInitiator object(application, factory, initiatorSettings(listener.port(), 0));
        Peer peer;
        REQUIRE(pollToLogon(object, listener, peer));

        const int blockSpin = offset > 0 ? offset : 0;
        const int stopSpin = offset < 0 ? -offset : 0;
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<bool> blockReturned{false};
        auto spin = [](int steps)
        {
            std::atomic<int> spun{0};
            while (spun.fetch_add(1, std::memory_order_relaxed) < steps)
            {
            }
        };
        std::thread blocker(
            [&]()
            {
                ++ready;
                while (!go)
                {
                }
                spin(blockSpin);
                try
                {
                    object.block();
                }
                catch (std::exception &)
                {
                }
                blockReturned = true;
            });
        std::thread stopper(
            [&]()
            {
                ++ready;
                while (!go)
                {
                }
                spin(stopSpin);
                object.stop(force);
            });
        while (ready.load() < 2)
        {
        }
        go = true;
        stopper.join();
        // End a block() that went ahead. Its reactor waits up to a second for an event, so wake it with a byte on each
        // connection it may hold: the one poll() made, or one it made itself.
        std::vector<socket_handle> extra;
        bool stoppedHere = false;
        while (!blockReturned)
        {
            if (!object.isStopped())
            {
                object.stop();
                stoppedHere = true;
            }
            for (socket_handle s = listener.acceptNow(); s != INVALID_SOCKET_HANDLE; s = listener.acceptNow())
            {
                extra.push_back(s);
            }
            peer.send("x");
            for (socket_handle s : extra)
            {
                ::send(s, "x", 1, MSG_NOSIGNAL);
            }
            std::this_thread::sleep_for(milliseconds(1));
        }
        blocker.join();
        for (socket_handle s : extra)
        {
            ::close(s);
        }
        // A drain has closed the connection poll() made by the time block() returns; a stop() of a running block()
        // leaves it to the destructor.
        if (stoppedHere)
        {
            ++wentAhead;
            offset -= 4;
        }
        else if (peer.closedWithin(milliseconds(0)))
        {
            ++cancelled;
        }
        else
        {
            ++stoppedRunning;
            offset += 4;
        }

        // A drain left pending keeps the session disabled: only its end enables it again.
        Session *session = Session::lookupSession(initiatorSession);
        REQUIRE(session);
        if (!session->isEnabled())
        {
            ++leftDisabled;
        }
        ++iterations;
    }
    INFO(iterations << " iterations: " << cancelled << " cancelled, " << wentAhead << " went ahead, " << stoppedRunning
                    << " stopped running; offset " << offset);
    CHECK(leftDisabled == 0);
}
} // namespace

TEST_CASE("InitiatorPollStopDuringAHandOverLeavesNoDrain") { checkAStopDuringAHandOverLeavesNoDrain(false); }

TEST_CASE("InitiatorPollStopForcedDuringAHandOverLeavesNoDrain") { checkAStopDuringAHandOverLeavesNoDrain(true); }

// Not a stop, but a check this file's peers make easy. Session::disconnect() from a thread other than the reactor's --
// the application's own, or the HTTP admin server's session reset -- can only shut the socket down, and the reactor
// then reads it at end of file, with the session's responder gone. The reactor drops it there, so it is closed and
// leaves the poll set; before #236 it stayed in it, reported on every poll() -- the reactor spun a core -- and open.
TEST_CASE("InitiatorDisconnectFromAnotherThreadClosesTheConnection")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SocketInitiator object(application, factory, initiatorSettings(listener.port()));
    object.start();
    Peer peer;
    REQUIRE(logOnStarted(listener, peer, application));

    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    session->disconnect();

    CHECK(peer.closedWithin(milliseconds(2000)));
    // Closed, not merely shut down. ReconnectInterval (30 s) keeps the reactor from connecting again meanwhile.
    CHECK(noOwnSocketsToWithin(listener.port(), milliseconds(5000)));
    const double before = cpuSeconds();
    std::this_thread::sleep_for(milliseconds(1500));
    CHECK(cpuSeconds() - before < 0.15);
    CHECK(application.logouts.load() == 1);

    object.stop();
}

namespace
{
// A session disconnected while its connection is still registered with a reactor initiator -- by its counterparty's
// Logout, read on that connection, or by another thread -- is still driven through that connection until the reactor
// reports its drop (#290): by the sweep a block() is followed by once a wall-clock second, and by the report that a
// socket another thread shut down has connected. Session::next() made a Logon there with no connection to send it on:
// toAdmin() was shown it, it was stored and numbered, and the drop's disconnect() then reported onLogout() for it, a
// second time for one logout. Each case makes the sweep or the report come first by not polling meanwhile.

// Logs a poll()-driven initiator on: logOnThroughPoll, or tlsLogOnThroughPoll.
template <typename PeerType>
using LogOn = std::function<bool(Initiator &, Listener &, PeerType &, CountingApplication &)>;

// The counterparty's Logout is answered and the session disconnected, and the drop is reported by the next block().
// Unpolled for over a second, the poll() that reads the Logout is the first in a new second, and sweeps.
template <typename Subject, typename PeerType>
void checkALogoutFromThePeerMakesNoLogon(const SessionSettings &settings, const LogOn<PeerType> &logOn,
                                         Listener &listener)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    Subject object(application, factory, settings);
    PeerType peer;
    REQUIRE(logOn(object, listener, peer, application));
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);

    REQUIRE(peer.send(logoutReply(2)));
    std::this_thread::sleep_for(milliseconds(1100));
    pollFor(object, milliseconds(300));

    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(peer.has("5"));
    CHECK(application.logouts.load() == 1);
    CHECK(application.logonsMade.load() == 1);
    // The Logon and the Logout's answer.
    CHECK(session->getExpectedSenderNum() == 3);

    object.stop();
    CHECK(pollToFalse(object, nullptr, false) >= 0);
}

// Another thread disconnects the logged-on session, which only shuts its socket down, and the end of file is reported
// by a later block(). What the peer sent before the disconnect is read first, by the poll() that is the first in a new
// second, which then sweeps before the end of file has been seen: as when the reactor is late between a block() and its
// sweep, as it was on CI under load, where InitiatorSSLDisconnectFromAnotherThreadClosesTheConnection counted two
// onLogout() calls.
template <typename Subject, typename PeerType>
void checkADisconnectFromAnotherThreadMakesNoLogon(const SessionSettings &settings, const LogOn<PeerType> &logOn,
                                                   Listener &listener)
{
    CountingApplication application;
    MemoryStoreFactory factory;
    Subject object(application, factory, settings);
    PeerType peer;
    REQUIRE(logOn(object, listener, peer, application));
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);

    REQUIRE(peer.send(heartbeatFromPeer(2)));
    std::this_thread::sleep_for(milliseconds(100));
    std::thread([session]() { session->disconnect(); }).join();
    CHECK(application.logouts.load() == 1);
    std::this_thread::sleep_for(milliseconds(1100));
    pollFor(object, milliseconds(300));

    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(application.logouts.load() == 1);
    CHECK(application.logonsMade.load() == 1);
    // The Logon alone.
    CHECK(session->getExpectedSenderNum() == 2);

    object.stop();
    CHECK(pollToFalse(object, nullptr, false) >= 0);
}

// SocketInitiator with Initiator's protected isPending(), for a case that acts while a connection is being made.
class PendingSocketInitiator : public SocketInitiator
{
public:
    using SocketInitiator::SocketInitiator;
    bool pending() const { return isPending(initiatorSession); }
};
} // namespace

TEST_CASE("InitiatorLoggedOutByItsPeerMakesNoLogon")
{
    Listener listener;
    checkALogoutFromThePeerMakesNoLogon<SocketInitiator, Peer>(initiatorSettings(listener.port()), logOnThroughPoll,
                                                               listener);
}

TEST_CASE("InitiatorDisconnectedFromAnotherThreadMakesNoLogon")
{
    Listener listener;
    checkADisconnectFromAnotherThreadMakesNoLogon<SocketInitiator, Peer>(initiatorSettings(listener.port()),
                                                                         logOnThroughPoll, listener);
}

// Another thread disconnects the session while its connection is being made, once the TCP handshake has completed.
// Shut down, an established socket reports POLLOUT|POLLHUP without POLLERR, and the reactor reports it connected.
// The first attempt is refused, so that the poll() that makes the next attempt leaves it in flight; its handshake
// completes into the listener's queue, and the listener is closed once that connection is accepted, so that no later
// attempt connects.
TEST_CASE("InitiatorDisconnectedWhileConnectingMakesNoLogon")
{
    std::optional<Listener> listener(std::in_place, 16, false);
    CountingApplication application;
    MemoryStoreFactory factory;
    PendingSocketInitiator object(application, factory, initiatorSettings(listener->port(), 1));

    const auto start = Clock::now();
    do
    {
        object.poll();
        std::this_thread::sleep_for(milliseconds(5));
    } while (object.pending() && Clock::now() - start < seconds(5));
    REQUIRE_FALSE(object.pending());
    listener->listen();
    while (!object.pending() && Clock::now() - start < seconds(10))
    {
        object.poll();
        std::this_thread::sleep_for(milliseconds(5));
    }
    REQUIRE(object.pending());
    Peer peer;
    while (!peer.connected() && Clock::now() - start < seconds(12))
    {
        peer.fd = listener->acceptNow();
        std::this_thread::sleep_for(milliseconds(5));
    }
    REQUIRE(peer.connected());
    listener.reset();

    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    std::thread([session]() { session->disconnect(); }).join();
    pollFor(object, milliseconds(500));

    CHECK(application.logonsMade.load() == 0);
    CHECK(session->getExpectedSenderNum() == 1);
    CHECK(application.logouts.load() == 0);
    CHECK(peer.closedWithin(milliseconds(2000)));

    object.stop();
    CHECK(pollToFalse(object, nullptr, false) >= 0);
}

#if (HAVE_SSL > 0)
// SSLSocketInitiator's drain covers a connection still in its TLS handshake at stop(): the peer here accepts the TCP
// connection and never answers the ClientHello. The drain closes it and enables the session again. Before #221 it
// stayed open: poll() returned false at once, and nothing closed it.
TEST_CASE("InitiatorPollStopSSLHandshakeInProgress")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SSLSocketInitiator object(application, factory, sslInitiatorSettings(listener.port()));
    Peer peer;
    const auto start = Clock::now();
    while (peer.received.empty() && Clock::now() - start < seconds(10))
    {
        object.poll();
        if (!peer.connected())
        {
            peer.fd = listener.acceptNow();
        }
        peer.read();
        std::this_thread::sleep_for(milliseconds(5));
    }
    REQUIRE_FALSE(peer.received.empty()); // the ClientHello

    object.stop();
    const double drained = pollToFalse(object, nullptr, false);
    CHECK(drained >= 0);
    CHECK(drained < 2);
    CHECK(peer.closedWithin(milliseconds(2000)));
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    CHECK(session->isEnabled());
}

// The cases that follow are InitiatorPollStopLogsOut, forced too (#232), InitiatorPollStopSilentPeerEndsAtTheCutoff
// and InitiatorPollStopFinishedOnAnotherThreadClosesTheConnection again, for SSLSocketInitiator's own drain: the Logout
// goes out over the TLS connection and the answer is read from it, or the session is still logged on at the cutoff and
// the drain disconnects it over the live connection, or the drain is finished on another thread. A TLS peer stands in
// for the raw socket.
namespace
{
void checkInitiatorPollStopSSLLogsOut(bool force)
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SSLSocketInitiator object(application, factory, sslInitiatorSettings(listener.port(), "", 1));
    TlsPeer peer;
    REQUIRE(peer.loaded);
    REQUIRE(tlsLogOnThroughPoll(object, listener, peer, application));
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);

    const auto start = Clock::now();
    object.stop(force);
    CHECK(Clock::now() - start < seconds(1));
    CHECK(session->isLoggedOn());
    CHECK_FALSE(session->isEnabled());

    const double drained = pollPeerToFalse(object, &peer, true, 2);
    CHECK(drained >= 0);
    CHECK(drained < 5);
    CHECK(peer.has("5"));
    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(application.logouts.load() == 1);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->isEnabled());
    CHECK(ownSocketsTo(listener.port()) == 0);

    // Finished: poll() goes on returning false and connects nothing, though ReconnectInterval passes, as
    // SocketInitiator's does (#235).
    bool polledTrue = false;
    const auto after = Clock::now();
    while (Clock::now() - after < milliseconds(1500))
    {
        polledTrue = object.poll() || polledTrue;
        std::this_thread::sleep_for(milliseconds(10));
    }
    CHECK_FALSE(polledTrue);
    CHECK(object.isStopped());
    CHECK(listener.discardWaiting() == 0);
}
} // namespace

TEST_CASE("InitiatorPollStopSSLLogsOut") { checkInitiatorPollStopSSLLogsOut(false); }

TEST_CASE("InitiatorPollStopSSLForcedLogsOut") { checkInitiatorPollStopSSLLogsOut(true); }

TEST_CASE("InitiatorPollStopSSLSilentPeerEndsAtTheCutoff")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SSLSocketInitiator object(application, factory, sslInitiatorSettings(listener.port(), "LogoutTimeout=10\n"));
    TlsPeer peer;
    REQUIRE(peer.loaded);
    REQUIRE(tlsLogOnThroughPoll(object, listener, peer, application));

    object.stop();
    const double drained = pollPeerToFalse(object, &peer, false, 2);
    CHECK(drained >= 0);
    CHECK(drained < 7.5);
    CHECK(peer.has("5"));
    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(application.logouts.load() == 1);
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    CHECK_FALSE(session->isLoggedOn());
    CHECK(session->isEnabled());
    CHECK(ownSocketsTo(listener.port()) == 0);
}

TEST_CASE("InitiatorPollStopSSLFinishedOnAnotherThreadClosesTheConnection")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SSLSocketInitiator object(application, factory, sslInitiatorSettings(listener.port()));
    TlsPeer peer;
    REQUIRE(peer.loaded);
    REQUIRE(tlsPollToLogon(object, listener, peer));

    object.stop();
    Caller starter(object, [](Initiator &initiator) { initiator.start(); });
    REQUIRE(starter.returnedWithin(milliseconds(10000)));
    CHECK_FALSE(object.isStopped());

    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(ownSocketsTo(listener.port()) == 0);
    const double before = cpuSeconds();
    std::this_thread::sleep_for(milliseconds(1500));
    CHECK(cpuSeconds() - before < 0.15);

    object.stop();
}

TEST_CASE("InitiatorPollStopSSLFinishedByAnotherPollerClosesTheConnection")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SSLSocketInitiator object(application, factory, sslInitiatorSettings(listener.port()));
    TlsPeer peer;
    REQUIRE(peer.loaded);
    REQUIRE(tlsPollToLogon(object, listener, peer));

    object.stop();
    Caller poller(object,
                  [](Initiator &initiator)
                  {
                      while (initiator.poll())
                      {
                          std::this_thread::sleep_for(milliseconds(5));
                      }
                  });
    REQUIRE(poller.returnedWithin(milliseconds(10000)));

    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(ownSocketsTo(listener.port()) == 0);
}

// InitiatorDisconnectFromAnotherThreadClosesTheConnection over TLS: the disconnect also sends the close_notify.
TEST_CASE("InitiatorSSLDisconnectFromAnotherThreadClosesTheConnection")
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SSLSocketInitiator object(application, factory, sslInitiatorSettings(listener.port()));
    TlsPeer peer;
    REQUIRE(peer.loaded);
    object.start();
    REQUIRE(tlsLogOnStarted(listener, peer, application));

    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    session->disconnect();

    CHECK(peer.closedWithin(milliseconds(2000)));
    CHECK(noOwnSocketsToWithin(listener.port(), milliseconds(5000)));
    const double before = cpuSeconds();
    std::this_thread::sleep_for(milliseconds(1500));
    CHECK(cpuSeconds() - before < 0.15);
    CHECK(application.logouts.load() == 1);

    object.stop();
}

// #290 over TLS. A disconnect while the connection is being made does not reach the session here: the TLS handshake on
// the shut-down socket fails first.
TEST_CASE("InitiatorSSLLoggedOutByItsPeerMakesNoLogon")
{
    Listener listener;
    checkALogoutFromThePeerMakesNoLogon<SSLSocketInitiator, TlsPeer>(sslInitiatorSettings(listener.port()),
                                                                     tlsLogOnThroughPoll, listener);
}

TEST_CASE("InitiatorSSLDisconnectedFromAnotherThreadMakesNoLogon")
{
    Listener listener;
    checkADisconnectFromAnotherThreadMakesNoLogon<SSLSocketInitiator, TlsPeer>(sslInitiatorSettings(listener.port()),
                                                                               tlsLogOnThroughPoll, listener);
}
#endif

// #282: a graceful stop() disabled only the sessions connected as it began, and the transport's connect() passes went
// on through its wait for them to log out: on start()'s thread, and in a threaded initiator's poll() on another thread
// (#280). A session down as the stop began was started once its counterparty came up during the wait, and logged on:
// it got no Logout, and kept the wait going its full 10 s. Here ISLD is logged on and its peer never answers the
// Logout, so the wait lasts through ISLD's LogoutTimeout of 3 s, 3 to 5 s in all. LATE's port refuses connections until
// 300 ms into the stop, and then listens. Attempted again a second or two later, LATE was connected well before the
// wait ended; no connection may reach its port now. stop() enables it again with the rest as it returns.
namespace
{
const SessionID lateSession("FIX.4.2", "TW", "LATE");

// ISLD at port and LATE at latePort, each attempted again a second after its last attempt; a Logout unanswered for
// logoutTimeout seconds ends the session. extra goes in [DEFAULT].
SessionSettings lateSessionSettings(uint16_t port, uint16_t latePort, const std::string &extra, int logoutTimeout = 3)
{
    std::stringstream input;
    input << "[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nReconnectInterval=1\nHeartBtInt=30\n"
          << "NonStopSession=Y\nUseDataDictionary=N\nCheckLatency=N\nLogoutTimeout=" << logoutTimeout << "\n"
          << extra << "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=ISLD\nSocketConnectPort=" << port
          << "\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=TW\nTargetCompID=LATE\nSocketConnectPort=" << latePort
          << "\n";
    return SessionSettings(input);
}

enum class StopDrive
{
    start,
    poll
};

// PeerType is Peer, or TlsPeer for the SSL initiators, whose settings then carry tlsInitiatorLines() in extra.
template <typename Subject, typename PeerType> void checkAStopStartsNoSession(StopDrive drive, const std::string &extra)
{
    Listener listener;
    Listener late(16, false);
    CountingApplication application;
    MemoryStoreFactory factory;
    Subject object(application, factory, lateSessionSettings(listener.port(), late.port(), extra));
    PeerType peer;
    // poll() every 10 ms on a thread of its own, until the initiator is stopped. The first poll() starts it.
    std::optional<Caller> poller;
    if (drive == StopDrive::poll)
    {
        poller.emplace(object,
                       [](Initiator &initiator)
                       {
                           do
                           {
                               initiator.poll();
                               std::this_thread::sleep_for(milliseconds(10));
                           } while (!initiator.isStopped());
                       });
    }
    else
    {
        object.start();
    }
    REQUIRE(logOnStarted(listener, peer, application));

    std::jthread opener(
        [&late]()
        {
            std::this_thread::sleep_for(milliseconds(300));
            late.listen();
        });
    const auto stopBegan = Clock::now();
    object.stop();
    const auto took = Clock::now() - stopBegan;
    opener.join();

    // Stopped, it makes no further pass (#235), so a connection waiting at LATE's port was made during the stop.
    CHECK(late.discardWaiting() == 0);
    CHECK(took < seconds(8));
    peer.read();
    CHECK(peer.has("5"));
    CHECK(application.logons.load() == 1);
    Session *session = Session::lookupSession(lateSession);
    REQUIRE(session);
    CHECK(session->isEnabled());
}

// Accepts the initiator's connection once it is waiting, and reads what has arrived; over TLS, steps the server's
// handshake between (TlsPeer::step).
void acceptAndRead(Peer &peer, const Listener &listener)
{
    if (!peer.connected())
    {
        peer.fd = listener.acceptNow();
    }
    peer.read();
}
#if (HAVE_SSL > 0)
void acceptAndRead(TlsPeer &peer, const Listener &listener) { peer.step(listener); }
#endif

// A connection still being made as the stop began completed during the wait and, its session still enabled, sent a
// Logon (#282). LATE's port has a full accept queue -- a backlog of 0, and a filler waiting in it -- which holds the
// connection LATE's first attempt makes. 300 ms into the stop the filler is taken, and the kernel completes LATE's
// connection at its next SYN. ISLD's peer answers the Logout once LATE's connection has had 1.5 s to send a Logon, or
// after 8 s, and the stop then ends.
template <typename Subject, typename PeerType> void checkAConnectionBeingMadeSendsNoLogon(const std::string &extra)
{
    Listener listener;
    Listener late(0);
    const socket_handle filler = createSocket(late.port(), "127.0.0.1");
    REQUIRE(filler != INVALID_SOCKET_HANDLE);
    CountingApplication application;
    MemoryStoreFactory factory;
    Subject object(application, factory, lateSessionSettings(listener.port(), late.port(), extra, 10));
    PeerType peer;
    object.start();
    REQUIRE(logOnStarted(listener, peer, application));

    PeerType second;
    bool secondConnected = false;
    std::atomic<bool> stopped{false};
    std::jthread helper(
        [&]()
        {
            const auto began = Clock::now();
            auto connectedAt = began;
            bool fillerTaken = false;
            bool answered = false;
            while (!stopped && Clock::now() - began < seconds(12))
            {
                if (!fillerTaken && Clock::now() - began >= milliseconds(300))
                {
                    const socket_handle waiting = late.acceptNow();
                    if (waiting != INVALID_SOCKET_HANDLE)
                    {
                        ::close(waiting);
                        fillerTaken = true;
                    }
                }
                if (fillerTaken)
                {
                    acceptAndRead(second, late);
                    if (!secondConnected && second.connected())
                    {
                        secondConnected = true;
                        connectedAt = Clock::now();
                    }
                }
                peer.read();
                const bool settled = secondConnected && Clock::now() - connectedAt > milliseconds(1500);
                if (!answered && peer.has("5") && (settled || Clock::now() - began > seconds(8)))
                {
                    answered = peer.send(logoutReply(2));
                }
                std::this_thread::sleep_for(milliseconds(5));
            }
        });
    object.stop();
    stopped = true;
    helper.join();
    ::close(filler);

    REQUIRE(secondConnected);
    second.read();
    CHECK_FALSE(second.has("A"));
    // Closed by the stop. The reactor initiators' start()/block() tail left it open, and a restart then logged the
    // session on over it (#250); the threaded transports' stop closes it as it ends the connection's thread.
    CHECK(second.closedWithin(milliseconds(3000)));
    // Closed, not only shut down: no socket of this process is left connected to LATE's port, the filler's closed
    // above.
    CHECK(noOwnSocketsToWithin(late.port(), milliseconds(3000)));
    peer.read();
    CHECK(peer.has("5"));
    CHECK(application.logons.load() == 1);
    Session *session = Session::lookupSession(lateSession);
    REQUIRE(session);
    CHECK(session->isEnabled());
}

// Accepts and reads the initiator's connection, over TLS stepping the server's handshake, until its Logon has arrived.
template <typename PeerType> bool readToLogon(const Listener &listener, PeerType &peer, milliseconds wait)
{
    const auto start = Clock::now();
    while (Clock::now() - start < wait)
    {
        acceptAndRead(peer, listener);
        if (peer.has("A"))
        {
            return true;
        }
        std::this_thread::sleep_for(milliseconds(5));
    }
    return false;
}

// A stop() on the start()/block() path, with the session's Logon sent and never answered (#250). The reactor
// initiators' onStart() tail waited only while a session was logged on, so the connection stayed open until the
// initiator was deleted, and the session kept its sent Logon: a restart's new connection carried no Logon until
// LogonTimeout -- 10 s here, the default -- dropped it and a third connection logged on. The tail now drains what is
// left, as the poll() path's does (#221). byBlock runs block() on a thread of its own, which stop() then ends.
template <typename Subject, typename PeerType>
void checkAStopClosesAnUnansweredLogon(bool byBlock, const std::string &extra)
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    Subject object(application, factory, initiatorSettings(listener.port(), 1, extra));
    PeerType peer;
    {
        std::optional<Caller> blocker;
        if (byBlock)
        {
            blocker.emplace(object);
        }
        else
        {
            object.start();
        }
        REQUIRE(readToLogon(listener, peer, milliseconds(10000)));
        object.stop();
        if (blocker)
        {
            CHECK(blocker->returnedWithin(milliseconds(5000)));
        }
    }
    CHECK(peer.closedWithin(milliseconds(3000)));
    // Closed, not only shut down, which the peer cannot tell apart: the initiator holds no socket to the port.
    CHECK(noOwnSocketsToWithin(listener.port(), milliseconds(3000)));
    CHECK(application.logons.load() == 0);

    // Its logon state reset by the stop, the session sends its Logon on the restart's first connection at once.
    PeerType again;
    object.start();
    CHECK(readToLogon(listener, again, milliseconds(3000)));
    object.stop();
    CHECK(again.closedWithin(milliseconds(3000)));
    CHECK(noOwnSocketsToWithin(listener.port(), milliseconds(3000)));
}

#if (HAVE_SSL > 0)
// A connection SSLSocketInitiator's stop() finds still in its TLS handshake: the peer accepts it and never answers the
// ClientHello. The start() path's tail left it open until the initiator was deleted (#250).
void checkAStopClosesAHandshakeInProgress()
{
    Listener listener;
    CountingApplication application;
    MemoryStoreFactory factory;
    SSLSocketInitiator object(application, factory, sslInitiatorSettings(listener.port(), "", 1));
    Peer peer;
    object.start();
    const auto start = Clock::now();
    while (Clock::now() - start < seconds(10) && peer.received.empty())
    {
        acceptAndRead(peer, listener);
        std::this_thread::sleep_for(milliseconds(5));
    }
    REQUIRE_FALSE(peer.received.empty()); // the ClientHello, never answered
    object.stop();
    CHECK(peer.closedWithin(milliseconds(3000)));
    CHECK(noOwnSocketsToWithin(listener.port(), milliseconds(3000)));
    CHECK(application.logons.load() == 0);
}
#endif

// Stops the initiator from a session's Log event, its "Connecting to", once armed: in connect()'s pass, on the thread
// driving the run, which makes the stop() once the pass ends (#264).
struct ConnectingStop
{
    std::atomic<Initiator *> initiator{nullptr};
    std::atomic<bool> armed{false};
    std::atomic<bool> made{false};
    // While set, the stop() waits: start() has yet to record the thread it spawned, and a stop() made on that thread
    // before then cancels the start instead (#233), the run going on until start() stops the initiator.
    std::atomic<bool> held{false};
};

class ConnectingStopLog : public Log
{
public:
    explicit ConnectingStopLog(ConnectingStop &stop) : m_stop(stop) {}
    void clear() override {}
    void backup() override {}
    void onIncoming(const std::string &) override {}
    void onOutgoing(const std::string &) override {}
    void onEvent(const std::string &text) override
    {
        if (text.rfind("Connecting to", 0) == 0 && m_stop.armed.exchange(false))
        {
            const auto start = Clock::now();
            while (m_stop.held && Clock::now() - start < seconds(10))
            {
                std::this_thread::sleep_for(milliseconds(1));
            }
            m_stop.initiator.load()->stop(true);
            m_stop.made = true;
        }
    }

private:
    ConnectingStop &m_stop;
};

class ConnectingStopLogFactory : public LogFactory
{
public:
    explicit ConnectingStopLogFactory(ConnectingStop &stop) : m_stop(stop) {}
    Log *create() override { return new ConnectingStopLog(m_stop); }
    Log *create(const SessionID &) override { return new ConnectingStopLog(m_stop); }
    void destroy(Log *log) override { delete log; }

private:
    ConnectingStop &m_stop;
};

// Counts the Logons the session makes: toAdmin() sees each one before it is numbered or sent (#73).
class LogonCountingApplication : public CountingApplication
{
public:
    std::atomic<int> logonsMade{0};
    void toAdmin(Message &message, const SessionID &) override
    {
        if (message.getHeader().getField(FIELD::MsgType) == "A")
        {
            ++logonsMade;
        }
    }
};

enum class FirstPassRun
{
    start,
    block,
    startAfterPoll,
    blockAfterPoll,
    poll
};

// A stop() made from a session's Log event in onStart()'s first connect() pass (#264): the pass makes that session's
// connection, the run's own thread makes the stop() once the pass ends, and onStart()'s loop never runs, so the tail's
// drain drops the connection before the run has blocked on the connector's monitor (#250). The monitor drops a socket
// outright only on the thread it records as blocking on it, and from any other only shuts it down. A fresh initiator's
// records none, and the drop was made. After a poll() run it recorded that run's thread -- this one, alive, so never
// the start() thread or block() caller after it -- and the connection, shut down, stayed open and monitored: the
// drain's own pass reported it connected, and on SocketInitiator its session, enabled again by the stop(), made a
// Logon with no connection to send it on, using a sequence number. Each run's thread now claims the monitor first.
// A first poll() makes the same pass, on its caller's thread, and the stop() once it ends: poll() drives the initiator
// by then, so the stop() hands its teardown to the drain the polls after it run, which closes the connection (#221,
// #253). The pass used to run before poll() marked the initiator as poll()-driven, so that stop() took the full
// teardown instead, whose onStop() does nothing on a reactor initiator, and the connection stayed open.
template <typename Subject, typename PeerType>
void checkAStopFromTheFirstConnectPassClosesItsConnection(FirstPassRun run, const std::string &extra)
{
    Listener listener;
    LogonCountingApplication application;
    MemoryStoreFactory factory;
    ConnectingStop stop;
    ConnectingStopLogFactory logs(stop);
    Subject object(application, factory, initiatorSettings(listener.port(), 1, extra), logs);
    stop.initiator = &object;
    if (run == FirstPassRun::startAfterPoll || run == FirstPassRun::blockAfterPoll)
    {
        // poll() drives the initiator first, from this thread, and is stopped and polled to false.
        REQUIRE(object.poll());
        object.stop();
        bool polling = true;
        const auto start = Clock::now();
        while ((polling = object.poll()) && Clock::now() - start < seconds(10))
        {
            std::this_thread::sleep_for(milliseconds(10));
        }
        REQUIRE_FALSE(polling);
        CHECK(noOwnSocketsToWithin(listener.port(), milliseconds(3000)));
        listener.discardWaiting();
        // Past the session's ReconnectInterval, counted from poll()'s attempt, so that the run's first pass connects
        // it.
        std::this_thread::sleep_for(milliseconds(1100));
    }
    Session *session = Session::lookupSession(initiatorSession);
    REQUIRE(session);
    const SEQNUM nextSender = session->getExpectedSenderNum();
    const int logonsMade = application.logonsMade.load();
    stop.armed = true;
    {
        std::optional<Caller> blocker;
        if (run == FirstPassRun::block || run == FirstPassRun::blockAfterPoll)
        {
            blocker.emplace(object);
        }
        else if (run == FirstPassRun::poll)
        {
            // Polled to false: the first poll() initializes the initiator, makes the pass and the stop(), and the polls
            // after it finish that stop's drain.
            bool polling = object.poll();
            const auto start = Clock::now();
            while (polling && Clock::now() - start < seconds(10))
            {
                std::this_thread::sleep_for(milliseconds(10));
                polling = object.poll();
            }
            CHECK_FALSE(polling);
        }
        else
        {
            // The stop() waits for start() to return. Made before start() had recorded its thread, it cancelled the
            // start (#233), and the run's first pass could send the session's Logon before start() stopped it.
            stop.held = true;
            object.start();
            stop.held = false;
        }
        const auto start = Clock::now();
        while (!(stop.made && object.isStopped()) && Clock::now() - start < seconds(10))
        {
            std::this_thread::sleep_for(milliseconds(5));
        }
        REQUIRE(stop.made);
        if (blocker)
        {
            CHECK(blocker->returnedWithin(milliseconds(5000)));
        }
        else if (run != FirstPassRun::poll)
        {
            object.stop(); // joins the start() thread, which the stop() made on it could not
        }
    }
    CHECK(noOwnSocketsToWithin(listener.port(), milliseconds(3000)));
    CHECK(session->getExpectedSenderNum() == nextSender);
    CHECK(application.logonsMade.load() == logonsMade);
    CHECK(application.logons.load() == 0);

    // A restart connects afresh and sends its Logon.
    listener.discardWaiting();
    PeerType again;
    object.start();
    CHECK(readToLogon(listener, again, milliseconds(5000)));
    object.stop();
    CHECK(noOwnSocketsToWithin(listener.port(), milliseconds(3000)));
}
} // namespace

TEST_CASE("InitiatorStopStartsNoSessionTests")
{
    SECTION("theReactorStartsNoSessionDuringItsStop")
    {
        checkAStopStartsNoSession<SocketInitiator, Peer>(StopDrive::start, "");
    }
    SECTION("theThreadedTransportStartsNoSessionDuringItsStop")
    {
        checkAStopStartsNoSession<ThreadedSocketInitiator, Peer>(StopDrive::start, "");
    }
    SECTION("aPolledThreadedTransportStartsNoSessionDuringItsStop")
    {
        checkAStopStartsNoSession<ThreadedSocketInitiator, Peer>(StopDrive::poll, "");
    }
    SECTION("aConnectionTheReactorIsMakingSendsNoLogon")
    {
        checkAConnectionBeingMadeSendsNoLogon<SocketInitiator, Peer>("");
    }
    SECTION("aConnectionTheThreadedTransportIsMakingSendsNoLogon")
    {
        checkAConnectionBeingMadeSendsNoLogon<ThreadedSocketInitiator, Peer>("");
    }
#if (HAVE_SSL > 0)
    SECTION("theSSLReactorStartsNoSessionDuringItsStop")
    {
        checkAStopStartsNoSession<SSLSocketInitiator, TlsPeer>(StopDrive::start, tlsInitiatorLines());
    }
    SECTION("theThreadedSSLTransportStartsNoSessionDuringItsStop")
    {
        checkAStopStartsNoSession<ThreadedSSLSocketInitiator, TlsPeer>(StopDrive::start, tlsInitiatorLines());
    }
    SECTION("aPolledThreadedSSLTransportStartsNoSessionDuringItsStop")
    {
        checkAStopStartsNoSession<ThreadedSSLSocketInitiator, TlsPeer>(StopDrive::poll, tlsInitiatorLines());
    }
    SECTION("aConnectionTheSSLReactorIsMakingSendsNoLogon")
    {
        checkAConnectionBeingMadeSendsNoLogon<SSLSocketInitiator, TlsPeer>(tlsInitiatorLines());
    }
    SECTION("aConnectionTheThreadedSSLTransportIsMakingSendsNoLogon")
    {
        checkAConnectionBeingMadeSendsNoLogon<ThreadedSSLSocketInitiator, TlsPeer>(tlsInitiatorLines());
    }
#endif
}

TEST_CASE("InitiatorStopClosesWhatIsLeftTests")
{
    SECTION("theReactorsStopClosesAnUnansweredLogon")
    {
        checkAStopClosesAnUnansweredLogon<SocketInitiator, Peer>(false, "");
    }
    SECTION("theReactorsStopEndingBlockClosesAnUnansweredLogon")
    {
        checkAStopClosesAnUnansweredLogon<SocketInitiator, Peer>(true, "");
    }
    SECTION("theThreadedTransportsStopClosesAnUnansweredLogon")
    {
        checkAStopClosesAnUnansweredLogon<ThreadedSocketInitiator, Peer>(false, "");
    }
#if (HAVE_SSL > 0)
    SECTION("theSSLReactorsStopClosesAnUnansweredLogon")
    {
        checkAStopClosesAnUnansweredLogon<SSLSocketInitiator, TlsPeer>(false, tlsInitiatorLines());
    }
    SECTION("theSSLReactorsStopEndingBlockClosesAnUnansweredLogon")
    {
        checkAStopClosesAnUnansweredLogon<SSLSocketInitiator, TlsPeer>(true, tlsInitiatorLines());
    }
    SECTION("theSSLReactorsStopClosesAHandshakeInProgress") { checkAStopClosesAHandshakeInProgress(); }
#endif
}

TEST_CASE("InitiatorStopFromTheFirstConnectPassTests")
{
    SECTION("theReactorsStartClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SocketInitiator, Peer>(FirstPassRun::start, "");
    }
    SECTION("theReactorsBlockClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SocketInitiator, Peer>(FirstPassRun::block, "");
    }
    SECTION("theReactorsStartAfterPollClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SocketInitiator, Peer>(FirstPassRun::startAfterPoll, "");
    }
    SECTION("theReactorsBlockAfterPollClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SocketInitiator, Peer>(FirstPassRun::blockAfterPoll, "");
    }
    SECTION("theReactorsFirstPollClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SocketInitiator, Peer>(FirstPassRun::poll, "");
    }
#if (HAVE_SSL > 0)
    SECTION("theSSLReactorsStartClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SSLSocketInitiator, TlsPeer>(FirstPassRun::start,
                                                                                          tlsInitiatorLines());
    }
    SECTION("theSSLReactorsBlockClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SSLSocketInitiator, TlsPeer>(FirstPassRun::block,
                                                                                          tlsInitiatorLines());
    }
    SECTION("theSSLReactorsStartAfterPollClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SSLSocketInitiator, TlsPeer>(FirstPassRun::startAfterPoll,
                                                                                          tlsInitiatorLines());
    }
    SECTION("theSSLReactorsBlockAfterPollClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SSLSocketInitiator, TlsPeer>(FirstPassRun::blockAfterPoll,
                                                                                          tlsInitiatorLines());
    }
    SECTION("theSSLReactorsFirstPollClosesItsConnection")
    {
        checkAStopFromTheFirstConnectPassClosesItsConnection<SSLSocketInitiator, TlsPeer>(FirstPassRun::poll,
                                                                                          tlsInitiatorLines());
    }
#endif
}
