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

#include <Application.h>
#include <HttpConnection.h>
#include <HttpMessage.h>
#include <HttpServer.h>
#include <MessageStore.h>
#include <SessionSettings.h>
#include <SocketAcceptor.h>
#include <SocketInitiator.h>
#include <ThreadedSocketAcceptor.h>
#include <ThreadedSocketInitiator.h>
#include <Utility.h>

#include "../scope_guard.hpp"
#include "TestPorts.h"
#include "catch_amalgamated.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace FIX;

namespace
{
// Whether text holds only what a URL can hold, so that a browser sends all of it, and as it stands.
bool isUrl(const std::string &text)
{
    return text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~%/?&=") ==
           std::string::npos;
}
} // namespace

TEST_CASE("HttpMessageTests")
{
    SECTION("setString")
    {
        HttpMessage object;

        static const char *strGood1 = "GET / HTTP/1.0\r\nContent Type: text/html\r\n\r\n";
        static const char *strGood2 = "GET /another/url HTTP/1.0\r\nContent Type: text/html\r\n\r\n";
        static const char *strGoodWithParameters =
            "GET /some/url?p1=one&p2=two&p3=three HTTP/1.0\r\nContent Type: text/html\r\n\r\n";
        static const char *strGoodWithEmptyParameters =
            "GET /some/url?p1=&p2=&p3= HTTP/1.0\r\nContent Type: text/html\r\n\r\n";
        static const char *strBad1 = "GEB /some/url HTTP/1.0\r\nContent Type: text/html\r\n\r\n";
        static const char *strBad2 = "GET /some/url HTTB/1.0\r\nContent Type: text/html\r\n\r\n";
        static const char *strBad3 = "GEB /some/url HTTB/1.0\r\nContent Type: text/html\r\n\r\n";

        object.setString(strGood1);
        CHECK("/" == object.getRootString());
        CHECK(0U == object.getParameters().size());

        object.setString(strGood2);
        CHECK("/another/url" == object.getRootString());
        CHECK(0U == object.getParameters().size());

        object.setString(strGoodWithParameters);
        CHECK("/some/url" == object.getRootString());
        CHECK(3U == object.getParameters().size());
        CHECK("one" == object.getParameters().find("p1")->second);
        CHECK("two" == object.getParameters().find("p2")->second);
        CHECK("three" == object.getParameters().find("p3")->second);

        object.setString(strGoodWithEmptyParameters);
        CHECK("/some/url" == object.getRootString());
        CHECK(3U == object.getParameters().size());
        CHECK("" == object.getParameters().find("p1")->second);
        CHECK("" == object.getParameters().find("p2")->second);
        CHECK("" == object.getParameters().find("p3")->second);

        CHECK_THROWS_AS(object.setString(strBad1), InvalidMessage);
        CHECK_THROWS_AS(object.setString(strBad2), InvalidMessage);
        CHECK_THROWS_AS(object.setString(strBad3), InvalidMessage);
    }

    SECTION("aResponseStatesItsLength")
    {
        for (const int status : {200, 404})
        {
            const std::string response = HttpMessage::createResponse(status, "text");
            const std::string::size_type body = response.find("\r\n\r\n") + 4;
            CHECK(response.find("\r\nContent-Length: " + std::to_string(response.size() - body) + "\r\n") < body);
            CHECK(response.find("\r\nConnection: close\r\n") < body);
        }
    }

    SECTION("parametersAreEncodedInAUrl")
    {
        std::string bytes;
        for (int byte = 0; byte < 256; ++byte)
        {
            bytes += static_cast<char>(byte);
        }
        HttpMessage link;
        link.addParameter(bytes, bytes);
        link.addParameter("Next Incoming", "2");
        const std::string url = link.getParameterString();
        CHECK("&Next%20Incoming=2" == url.substr(url.size() - 18));
        CHECK(isUrl(url));
        CHECK(link.getParameters() == HttpMessage("GET /" + url + " HTTP/1.1\r\n\r\n").getParameters());

        // What no page writes, but a program may send: a + is no space, and a % stays if no two hex digits follow it.
        const HttpMessage other("GET /?plus=1+1&end=5%&one=%4&not=%4G%G4&lower=%2b HTTP/1.1\r\n\r\n");
        CHECK("1+1" == other.getParameter("plus"));
        CHECK("5%" == other.getParameter("end"));
        CHECK("%4" == other.getParameter("one"));
        CHECK("%4G%G4" == other.getParameter("not"));
        CHECK("+" == other.getParameter("lower"));
    }
}

namespace
{
HttpMessage request(const std::string &method, const std::string &target, const std::string &headers)
{
    return HttpMessage(method + " " + target + " HTTP/1.1\r\n" + headers + "\r\n");
}

// What the server at port answers to text. A client that takes little at a time, in small packets and with a small
// buffer, makes the server wait for it: a page of 273 kB was cut at 30 kB (#345).
std::string exchange(int port, const std::string &text, bool littleAtATime = false)
{
    const socket_handle s = socket_createConnector();
    if (littleAtATime)
    {
        const int packet = 536, buffer = 4096;
        CHECK(::setsockopt(s, IPPROTO_TCP, TCP_MAXSEG, &packet, sizeof(packet)) +
                  ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer)) ==
              0);
    }
    if (socket_connect(s, "127.0.0.1", port) < 0)
    {
        socket_close(s);
        return "";
    }
    socket_send(s, text.c_str(), static_cast<int>(text.size()));
    std::string response;
    char buffer[4096];
    ssize_t size;
    if (littleAtATime && ::recv(s, buffer, 1, MSG_PEEK) > 0)
    {
        // The answer has begun, and the server's buffer is full before the client reads any of it.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    while ((size = socket_recv(s, buffer, sizeof(buffer))) > 0)
    {
        response.append(buffer, static_cast<size_t>(size));
    }
    socket_close(s);
    return response;
}

SessionSettings settingsFrom(const std::string &defaults)
{
    std::istringstream stream("[DEFAULT]\n" + defaults);
    return SessionSettings(stream);
}
} // namespace

TEST_CASE("HttpRequestCheckTests")
{
    SECTION("methodAndCheckedHeadersAreParsed")
    {
        const HttpMessage post =
            request("POST", "/resetSessions?confirm=1", "host: 127.0.0.1:9911\r\nOrigin:  http://127.0.0.1:9911\r\n");
        CHECK("POST" == post.getMethod());
        CHECK("/resetSessions" == post.getRootString());
        CHECK("127.0.0.1:9911" == post.getHost());
        CHECK("http://127.0.0.1:9911" == post.getOrigin());
        CHECK_THROWS_AS(HttpMessage("PUT / HTTP/1.1\r\n\r\n"), InvalidMessage);
    }

    SECTION("pagesThatOnlyReadAreServedOverGet")
    {
        CHECK(0 == HttpConnection::checkRequest(request("GET", "/", "Host: 127.0.0.1:9911\r\n")));
        CHECK(0 == HttpConnection::checkRequest(request("GET", "/resetSessions", "Host: localhost:9911\r\n")));
        CHECK(0 == HttpConnection::checkRequest(request(
                       "GET", "/session?BeginString=FIX.4.2&SenderCompID=A&TargetCompID=B", "Host: [::1]:9911\r\n")));
        CHECK(0 == HttpConnection::checkRequest(request("GET", "/resetSessions?confirm=0", "Host: 127.0.0.1\r\n")));
    }

    SECTION("stateChangesNeedAPost")
    {
        const std::string host = "Host: 127.0.0.1:9911\r\n";
        CHECK(405 == HttpConnection::checkRequest(request("GET", "/resetSessions?confirm=1", host)));
        CHECK(405 == HttpConnection::checkRequest(request("GET", "/disableSessions?confirm=1", host)));
        CHECK(405 == HttpConnection::checkRequest(
                         request("GET", "/session?BeginString=FIX.4.2&SenderCompID=A&TargetCompID=B&Enabled=0", host)));
        CHECK(405 == HttpConnection::checkRequest(request(
                         "GET", "/session?BeginString=FIX.4.2&SenderCompID=A&TargetCompID=B&Next%20Incoming=1", host)));
        CHECK(0 == HttpConnection::checkRequest(request("POST", "/resetSessions?confirm=1", host)));
        CHECK(0 == HttpConnection::checkRequest(
                       request("POST", "/resetSessions?confirm=1", host + "Origin: http://127.0.0.1:9911\r\n")));
    }

    SECTION("otherOriginsAndHostNamesAreRefused")
    {
        CHECK(403 == HttpConnection::checkRequest(request("POST", "/resetSessions?confirm=1",
                                                          "Host: 127.0.0.1:9911\r\nOrigin: http://example.com\r\n")));
        CHECK(403 == HttpConnection::checkRequest(request("GET", "/", "Host: example.com:9911\r\n")));
        CHECK(403 == HttpConnection::checkRequest(request("GET", "/", "")));
    }
}

TEST_CASE("HttpServerTests")
{
    SECTION("aConnectionLeavesItsSocketToTheServer")
    {
        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        const std::string text = "GET /nothing HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        REQUIRE(::write(pair[1], text.c_str(), text.size()) == static_cast<ssize_t>(text.size()));

        HttpConnection connection(pair[0]);
        int reads = 0;
        while (connection.read())
        {
            ++reads;
        }
        CHECK(reads == 0);                      // one request, answered in the first read
        CHECK(::fcntl(pair[0], F_GETFD) != -1); // still open: the server's monitor closes it
        char buffer[64] = {};
        CHECK(::read(pair[1], buffer, sizeof(buffer) - 1) > 0);
        CHECK(std::string(buffer).find(" 404 ") != std::string::npos);
        ::close(pair[0]);
        ::close(pair[1]);
    }

    SECTION("listensOnLoopbackByDefault")
    {
        const int port = freePort();
        HttpServer::startGlobal(settingsFrom("HttpAcceptPort=" + std::to_string(port) + "\n"));
        const std::string response = exchange(port, "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        CHECK(response.find(" 200 ") != std::string::npos);

        // The listening socket's local address is 127.0.0.1, not the wildcard.
        // /proc/net/tcp lists it as local_address with state 0A (LISTEN).
        std::string listener;
        std::ifstream tcp("/proc/net/tcp");
        std::string line;
        char suffix[8];
        std::snprintf(suffix, sizeof(suffix), ":%04X", port);
        while (std::getline(tcp, line))
        {
            std::istringstream fields(line);
            std::string slot, local, remote, state;
            fields >> slot >> local >> remote >> state;
            if (state == "0A" && local.size() > 5 && local.compare(local.size() - 5, 5, suffix) == 0)
            {
                listener = local;
            }
        }
        CHECK(listener == std::string("0100007F") + suffix);

        CHECK(exchange(port, "GET /resetSessions?confirm=1 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n").find(" 405 ") !=
              std::string::npos);
        HttpServer::stopGlobal(settingsFrom("HttpAcceptPort=" + std::to_string(port) + "\n"));
    }

    SECTION("aPortOutOfRangeIsRefused")
    {
        // The server listened on the number modulo 65536, and for 0 on a port that nothing named (#367).
        for (const std::string &port : std::vector<std::string>{"0", "-1", "65536", std::to_string(65536 + freePort())})
        {
            INFO(port);
            const SessionSettings settings = settingsFrom("HttpAcceptPort=" + port + "\n");
            std::string refusal;
            try
            {
                HttpServer::startGlobal(settings);
                HttpServer::stopGlobal(settings);
            }
            catch (const ConfigError &e)
            {
                refusal = e.what();
            }
            CHECK(refusal.ends_with("HttpAcceptPort must be 1 to 65535, not " + port));
        }
    }

    SECTION("stoppingWithoutAPortLeavesAnotherServerRunning")
    {
        const int port = freePort();
        const SessionSettings withPort = settingsFrom("HttpAcceptPort=" + std::to_string(port) + "\n");
        const SessionSettings withoutPort = settingsFrom("");
        HttpServer::startGlobal(withPort);
        HttpServer::startGlobal(withoutPort);
        HttpServer::stopGlobal(withoutPort);
        CHECK(exchange(port, "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n").find(" 200 ") != std::string::npos);
        HttpServer::stopGlobal(withPort);
        CHECK(exchange(port, "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n").empty());
    }
}

namespace
{
// Where a page's links and buttons lead, by their text, both as a browser reads them; after some text of the page, and
// of two with one text the first.
std::map<std::string, std::string> linksOf(const std::string &page, const std::string &after = "")
{
    const auto plain = [](std::string html)
    {
        string_replace("&lt;", "<", html);
        string_replace("&gt;", ">", html);
        string_replace("&quot;", "\"", html);
        string_replace("&#39;", "'", html);
        string_replace("&amp;", "&", html);
        return html;
    };
    std::map<std::string, std::string> links;
    std::string::size_type at = page.find(after);
    while ((at = page.find("='/", at)) != std::string::npos)
    {
        const std::string::size_type url = at + 2;
        at = page.find('\'', url);
        std::string::size_type text = page.find('>', at) + 1;
        if (page[text] == '<') // a form, whose button follows
        {
            text = page.find('>', text) + 1;
        }
        links.emplace(plain(page.substr(text, page.find('<', text) - text)), plain(page.substr(url, at - url)));
    }
    return links;
}
} // namespace

// The admin pages of sessions whose IDs hold characters that mean something in a URL or in HTML (#329).
TEST_CASE("AdminPageTests")
{
    NullApplication application;
    MemoryStoreFactory stores;
    std::vector<std::unique_ptr<Session>> sessions;
    const auto addSession =
        [&](const std::string &senderCompID, const std::string &targetCompID, const std::string &qualifier)
    {
        const UtcTimeOnly midnight(0, 0, 0);
        sessions.push_back(std::make_unique<Session>([]() { return UtcTimeStamp::now(); }, application, stores,
                                                     SessionID("FIX.4.2", senderCompID, targetCompID, qualifier),
                                                     DataDictionaryProvider(), TimeRange(midnight, midnight, -1, -1), 0,
                                                     nullptr));
        sessions.back()->setNextSenderMsgSeqNum(5);
    };

    const int port = freePort();
    const SessionSettings settings = settingsFrom("HttpAcceptPort=" + std::to_string(port) + "\n");
    HttpServer::startGlobal(settings);
    const auto stop = sg::make_scope_guard([&settings]() { HttpServer::stopGlobal(settings); });
    const auto open = [port](const std::string &method, const std::string &url)
    {
        CHECK(isUrl(url));
        return ::exchange(port, method + " " + url + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    };

    SECTION("everyLinkLeadsToItsOwnSession")
    {
        // Beside the session of A, one for each printable character: a link cut short there leads to A's page, and one
        // whose %41 is read as a character to none.
        std::string printable;
        addSession("S", "A", "");
        for (char c = ' '; c <= '~'; ++c)
        {
            addSession("S", std::string("A") + c + "41", "");
            printable += c;
        }
        addSession(printable, printable, printable);

        std::map<std::string, std::string> links = linksOf(open("GET", "/"));
        for (const std::unique_ptr<Session> &session : sessions)
        {
            const std::string id = session->getSessionID().toString();
            const std::string link = links[id];
            INFO(id << " at " << link);
            const std::string page = open("GET", link);
            CHECK(session->getExpectedSenderNum() == 5); // no other session's button has reset it
            open("POST", linksOf(page, "Next Incoming")[">"]);
            CHECK(session->getExpectedTargetNum() == 2);
            for (const std::string action : {"refresh", "reset"})
            {
                auto question = linksOf(open("GET", linksOf(page)[action == "reset" ? "RESET" : "REFRESH"]));
                CHECK(question[id] == link);
                CHECK(question["NO, do not " + action + " session"] == link);
                CHECK(linksOf(open("POST", question["YES, " + action + " session"]))[id] == link);
            }
            CHECK(session->getExpectedSenderNum() == 1);
            CHECK(session->getExpectedTargetNum() == 1);
        }
    }

    SECTION("aSequenceNumberIsShownAndSetWhole")
    {
        addSession("S", "T", "");
        Session &session = *sessions.back();
        const std::string url = "/session?BeginString=FIX.4.2&SenderCompID=S&TargetCompID=T";
        // Raises the next incoming number by one and lowers the next outgoing one by ten.
        const auto press = [&](SEQNUM number)
        {
            session.setNextTargetMsgSeqNum(number);
            session.setNextSenderMsgSeqNum(number);
            const std::string page = open("GET", url);
            const std::string cell = "<TD>" + std::to_string(number) + "</TD>";
            const std::string::size_type incoming = page.find(cell);
            CHECK(incoming != std::string::npos);
            CHECK(page.find(cell, incoming + 1) != std::string::npos);
            open("POST", linksOf(page, "Next Incoming")[">"]);
            open("POST", linksOf(page, "Next Outgoing")["<<"]);
            CHECK(session.getExpectedTargetNum() == number + 1);
        };
        for (const SEQNUM number : {2147483648ULL, 4294967301ULL}) // an int would change both (#344)
        {
            INFO(number);
            press(number);
            CHECK(session.getExpectedSenderNum() == number - 10);
        }
        press(10);
        CHECK(session.getExpectedSenderNum() == 1); // nothing below the first number is set, zero included
        press(3);
        CHECK(session.getExpectedSenderNum() == 1);
    }

    SECTION("aLongPageArrivesWhole")
    {
        for (int i = 0; i < 1500; ++i)
        {
            addSession("S", "T" + std::to_string(i), "");
        }
        const std::string page = exchange(port, "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", true);
        CHECK(page.ends_with("</HTML>"));
        const std::map<std::string, std::string> links = linksOf(page);
        CHECK(std::ranges::count_if(sessions, [&links](const std::unique_ptr<Session> &session)
                                    { return links.contains(session->getSessionID().toString()); }) == 1500);
    }

    SECTION("aRefusedRequestIsAnsweredOnce")
    {
        const std::string page = ::exchange(port, "GET /" + std::string(2048, 'a')); // longer than any request may be
        CHECK(page.starts_with("HTTP/1.1 400 "));
        CHECK(page.find("HTTP/1.1 ", 1) == std::string::npos);
    }

    SECTION("whatARequestHoldsIsShownAsText")
    {
        addSession("S", "<b>'\"&", "");
        const std::string markup = "%3Cb%3E%27%22%26"; // the same, as a browser sends it
        const std::string ids = "?BeginString=FIX.4.2&SenderCompID=S&TargetCompID=" + markup;
        const std::string other = "Sessions?" + markup + "=" + markup;
        for (const std::string url :
             {"/?" + markup + "=" + markup, "/reset" + other, "/refresh" + other, "/enable" + other, "/disable" + other,
              "/session" + ids, "/session" + ids + "&MaxLatency=" + markup, "/resetSession" + ids,
              "/resetSession" + ids + "&confirm=1", "/refreshSession" + ids, "/refreshSession" + ids + "&confirm=1"})
        {
            INFO(url);
            std::string page = open("POST", url);
            CHECK(page.find(" 200 ") != std::string::npos);
            // Every page but the four that ask about all sessions names this one, or the number it refuses.
            const std::string text = "&lt;b>'\"&amp;";
            CHECK((page.find(text) == std::string::npos) == (url.find("Sessions?") != std::string::npos));
            string_replace(text, "", page);
            CHECK(page.find("<b>") == std::string::npos);
            CHECK(page.find("'\"") == std::string::npos);
        }
    }
}

namespace
{
bool waitUntil(const std::function<bool()> &condition, std::chrono::milliseconds limit = std::chrono::seconds(5))
{
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + limit;
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= end)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// Whether the admin server answers on port.
bool serves(int port)
{
    return exchange(port, "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n").find(" 200 ") != std::string::npos;
}

std::string acceptorSettings(int port, int http, const std::string &sender)
{
    return "[DEFAULT]\nConnectionType=acceptor\nNonStopSession=Y\nUseDataDictionary=N\nSocketReuseAddress=N\n"
           "HttpAcceptPort=" +
           std::to_string(http) + "\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" + sender +
           "\nTargetCompID=TW\nSocketAcceptPort=" + std::to_string(port) + "\n";
}

// Its sessions connect to a port nothing listens on, and try again only after the case has ended.
std::string initiatorSettings(int port, int http, const std::string &sender)
{
    return "[DEFAULT]\nConnectionType=initiator\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n"
           "ReconnectInterval=30\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" +
           std::to_string(port) + "\nHttpAcceptPort=" + std::to_string(http) +
           "\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" + sender + "\nTargetCompID=TW\n";
}

SessionSettings settingsText(const std::string &text)
{
    std::istringstream stream(text);
    return SessionSettings(stream);
}

// toAdmin() for a Logout waits, once armed, until open() is called: a session reset's callback, held where an
// application's would be, on a lock its start() caller holds.
class HeldResetApplication : public NullApplication
{
public:
    std::atomic<bool> armed{false};
    std::atomic<bool> held{false};

    void open()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_open = true;
        m_opened.notify_all();
    }

private:
    void toAdmin(Message &message, const SessionID &) override
    {
        MsgType type;
        message.getHeader().getFieldIfSet(type);
        if (!armed || type.getValue() != MsgType_Logout)
        {
            return;
        }
        held = true;
        std::unique_lock<std::mutex> lock(m_mutex);
        m_opened.wait(lock, [this]() { return m_open; });
    }

    std::mutex m_mutex;
    std::condition_variable m_opened;
    bool m_open = false;
};

// An initiator whose initialization fails, as an SSL initiator's does on a certificate it cannot load.
template <class Base> class FailingInitiator : public Base
{
public:
    using Base::Base;

private:
    void onInitialize(const SessionSettings &) EXCEPT(RuntimeError) override
    {
        throw RuntimeError("the initialization fails");
    }
};

// Each transport type behind one interface, with an application and a store of its own.
struct Transport
{
    virtual ~Transport() = default;
    virtual void start() = 0;
    virtual void block() = 0;
    virtual bool poll() = 0;
    virtual void stop(bool force = false) = 0;
    virtual bool isStopped() const = 0;
};

template <class T> struct Owned : Transport
{
    HeldResetApplication application;
    MemoryStoreFactory factory;
    SessionSettings settings;
    T transport;
    explicit Owned(const std::string &text) : settings(settingsText(text)), transport(application, factory, settings) {}
    void start() override { transport.start(); }
    void block() override { transport.block(); }
    bool poll() override { return transport.poll(); }
    void stop(bool force) override { transport.stop(force); }
    bool isStopped() const override { return transport.isStopped(); }
};

const char *const transportTypes[] = {"SocketAcceptor", "ThreadedSocketAcceptor", "SocketInitiator",
                                      "ThreadedSocketInitiator"};

// A transport of the type named, with a session of its own on port (a free one if 0), the admin port http, and, if
// failing, an initialization that fails (initiators only: an acceptor's fails on its port taken).
std::unique_ptr<Transport> makeTransport(const std::string &type, int http, bool failing = false, int port = 0)
{
    if (port == 0)
    {
        port = freePort();
    }
    if (type == "SocketAcceptor")
    {
        return std::make_unique<Owned<SocketAcceptor>>(acceptorSettings(port, http, "SECOND"));
    }
    if (type == "ThreadedSocketAcceptor")
    {
        return std::make_unique<Owned<ThreadedSocketAcceptor>>(acceptorSettings(port, http, "SECOND"));
    }
    if (type == "SocketInitiator")
    {
        if (failing)
        {
            return std::make_unique<Owned<FailingInitiator<SocketInitiator>>>(initiatorSettings(port, http, "SECOND"));
        }
        return std::make_unique<Owned<SocketInitiator>>(initiatorSettings(port, http, "SECOND"));
    }
    if (failing)
    {
        return std::make_unique<Owned<FailingInitiator<ThreadedSocketInitiator>>>(
            initiatorSettings(port, http, "SECOND"));
    }
    return std::make_unique<Owned<ThreadedSocketInitiator>>(initiatorSettings(port, http, "SECOND"));
}

// The first transport: a SocketAcceptor started with start(), which runs the admin server on http.
std::unique_ptr<Owned<SocketAcceptor>> startFirst(int http)
{
    auto first = std::make_unique<Owned<SocketAcceptor>>(acceptorSettings(freePort(), http, "FIRST"));
    first->start();
    return first;
}

// Polls a stopped transport until its stop has finished (#203, #221).
void drain(Transport &transport)
{
    for (int pass = 0; pass < 1000 && transport.poll(); ++pass)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
} // namespace

// One admin server serves the process, counted in by each start() of a transport with an HttpAcceptPort and out by its
// stop(). Before #287 every stop() that found its transport running counted out: one run only by block() or poll(),
// whose run never counted in, or whose start() failed before it counted in, stopped the admin server another
// transport's start() ran, under that transport.
TEST_CASE("AdminServerCountTests")
{
    const int http = freePort();

    SECTION("aTransportBlockRunsLeavesAnotherTransportsAdminServerRunning")
    {
        for (const char *type : transportTypes)
        {
            INFO(type);
            auto first = startFirst(http);
            REQUIRE(waitUntil([http]() { return serves(http); }));
            std::unique_ptr<Transport> second = makeTransport(type, http);
            std::atomic<bool> blockReturned{false};
            std::thread blocker(
                [&second, &blockReturned]()
                {
                    try
                    {
                        second->block();
                    }
                    catch (const std::exception &)
                    {
                    }
                    blockReturned = true;
                });
            CHECK(waitUntil([&second]() { return !second->isStopped(); }));
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            second->stop(true);
            blocker.join();
            CHECK(blockReturned);
            CHECK(serves(http));
            first->stop(true);
            CHECK_FALSE(serves(http));
        }
    }

    SECTION("aTransportPollRunsLeavesAnotherTransportsAdminServerRunning")
    {
        for (const char *type : transportTypes)
        {
            INFO(type);
            auto first = startFirst(http);
            REQUIRE(waitUntil([http]() { return serves(http); }));
            std::unique_ptr<Transport> second = makeTransport(type, http);
            second->poll();
            second->stop(true);
            drain(*second);
            CHECK(serves(http));
            first->stop(true);
            CHECK_FALSE(serves(http));
        }
    }

    SECTION("aStartWhoseInitializationFailedLeavesAnotherTransportsAdminServerRunning")
    {
        for (const char *type : transportTypes)
        {
            INFO(type);
            const bool acceptor = std::string(type).find("Acceptor") != std::string::npos;
            auto first = startFirst(http);
            REQUIRE(waitUntil([http]() { return serves(http); }));
            // An acceptor's initialization fails on its port taken, an initiator's in onInitialize().
            const int port = freePort();
            const socket_handle occupier = acceptor ? socket_createAcceptor(port, false) : -1;
            if (acceptor)
            {
                REQUIRE(socket_isValid(occupier));
            }
            std::unique_ptr<Transport> second = makeTransport(type, http, !acceptor, port);
            CHECK_THROWS(second->start());
            if (acceptor)
            {
                socket_close(occupier);
            }
            second->stop(true);
            CHECK(serves(http));
            first->stop(true);
            CHECK_FALSE(serves(http));
        }
    }

    SECTION("aStartWhoseAdminServerFailedLeavesTheOneStartedSinceRunning")
    {
        for (const char *type : transportTypes)
        {
            INFO(type);
            std::unique_ptr<Transport> second = makeTransport(type, http);
            {
                // SO_REUSEADDR: the earlier passes' admin connections leave the port in TIME_WAIT. A listening socket
                // still keeps the admin server from binding it.
                const socket_handle occupier = socket_createAcceptor(http, true);
                REQUIRE(socket_isValid(occupier));
                CHECK_THROWS(second->start());
                socket_close(occupier);
            }
            auto first = startFirst(http);
            REQUIRE(waitUntil([http]() { return serves(http); }));
            second->stop(true);
            CHECK(serves(http));
            first->stop(true);
            CHECK_FALSE(serves(http));
        }
    }

    SECTION("startedTransportsShareTheAdminServerUntilTheLastStops")
    {
        for (const char *type : transportTypes)
        {
            INFO(type);
            auto first = startFirst(http);
            REQUIRE(waitUntil([http]() { return serves(http); }));
            std::unique_ptr<Transport> second = makeTransport(type, http);
            second->start();
            first->stop(true);
            CHECK(serves(http));
            second->stop(true);
            CHECK_FALSE(serves(http));
        }
    }

    // #254: a start() that meets a stop() of a reactor transport poll() drives waits for it, and finishes the drain it
    // leaves (#251). Before #287 that stop() counted out an admin server its transport had never counted in: the last
    // count, it joined the admin server's thread, which a confirmed session reset held in the application's toAdmin(),
    // and the start waited through it -- for ever, had its caller held a lock that toAdmin() takes.
    SECTION("aStartMeetingAPollDrivenTransportsStopIsNotHeldUpByAnAdminReset")
    {
        for (const char *type : {"SocketAcceptor", "SocketInitiator"})
        {
            INFO(type);
            auto first = startFirst(http);
            REQUIRE(waitUntil([http]() { return serves(http); }));
            std::unique_ptr<Transport> second = makeTransport(type, http);
            second->poll();

            HeldResetApplication &application = first->application;
            application.armed = true;
            // Named: a temporary std::string would bring std::exchange into the call.
            const std::string reset = "POST /resetSession?BeginString=FIX.4.2&SenderCompID=FIRST&TargetCompID=TW"
                                      "&confirm=1 HTTP/1.1\r\nHost: 127.0.0.1:" +
                                      std::to_string(http) + "\r\nContent-Length: 0\r\n\r\n";
            std::string answer;
            std::thread operatorThread([http, &reset, &answer]() { answer = exchange(http, reset); });
            REQUIRE(waitUntil([&application]() { return application.held.load(); }));

            std::thread stopper([&second]() { second->stop(); });
            // Time for that stop() to be under way, as it stays while it joins the admin server's thread.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            std::atomic<bool> startReturned{false};
            std::thread starter(
                [&second, &startReturned]()
                {
                    try
                    {
                        second->start();
                    }
                    catch (const std::exception &)
                    {
                    }
                    startReturned = true;
                });
            const bool returnedWhileHeld =
                waitUntil([&startReturned]() { return startReturned.load(); }, std::chrono::seconds(2));
            application.open();
            starter.join();
            stopper.join();
            operatorThread.join();

            CHECK(returnedWhileHeld);
            CHECK(answer.find(" 200 ") != std::string::npos);
            second->stop(true);
            CHECK(serves(http));
            first->stop(true);
            CHECK_FALSE(serves(http));
        }
    }
}
