#include "config.h"

#include <DatabaseLogOutages.h>
#include <Exceptions.h>
#include <HttpServer.h>
#include <Log.h>
#include <Session.h>
#include <SessionSettings.h>
#if (HAVE_SSL > 0)
#include <UtilitySSL.h>
#endif

#include "TestLocks.h"
#include "TestPorts.h"
#include "catch_amalgamated.hpp"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace FIX;

// A process made with fork has a copy of every lock the library keeps for the whole process, but not the threads that
// held them. A lock that was held stayed locked there for good, and the process hung at its first use of it (#342).
//
// ut does not fork. Each case runs in a process of its own, which is this test case again with the case's name in
// QUICKFIX_FORK_CASE. So one can fork while it has a single thread, and one that hangs ends at its alarm. OpenSSL reads
// no configuration there: that may name the pkcs11 provider, whose fork handler hangs under ThreadSanitizer (#339).

namespace
{
const char *const caseVariable = "QUICKFIX_FORK_CASE";

pid_t forkFor(const std::function<void()> &inTheNewProcess)
{
    const pid_t forked = ::fork();
    if (forked < 0)
    {
        throw std::runtime_error("fork() failed");
    }
    if (forked == 0)
    {
        ::alarm(10); // SIGALRM ends it if it hangs
        try
        {
            inTheNewProcess();
        }
        catch (const std::exception &error)
        {
            std::cerr << error.what() << std::endl;
            ::_exit(1);
        }
        ::_exit(0);
    }
    return forked;
}

std::string endOf(pid_t forked)
{
    int status = -1;
    while (::waitpid(forked, &status, 0) < 0 && errno == EINTR)
    {
    }
    return status == 0 ? "the new process went on" : "the new process did not go on";
}

// Forks while another thread holds a lock that the library takes in call(). That thread lets go once fork() has
// returned, or after the time given: fork() may be waiting for the lock.
std::string forkWhileLocked(const std::function<void()> &call, std::chrono::milliseconds atMost,
                            const std::function<void()> &inTheNewProcess)
{
    std::mutex mutex;
    std::condition_variable changed;
    bool locked = false;
    bool returned = false;
    bool waited = false;
    const std::function<void()> holdTheLock = [&]()
    {
        std::unique_lock<std::mutex> lock(mutex);
        locked = true;
        changed.notify_all();
        waited = !changed.wait_for(lock, atMost, [&]() { return returned; });
    };
    std::thread holder(
        [&]()
        {
            beforeNextUnlock(holdTheLock);
            call();
            // If it ended before fork() has made the copy, ThreadSanitizer would report it in the new process, where
            // nobody can join it.
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait(lock, [&]() { return returned; });
        });
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&]() { return locked; });
    }

    const pid_t forked = forkFor(inTheNewProcess);
    {
        std::lock_guard<std::mutex> lock(mutex);
        returned = true;
    }
    changed.notify_all();
    holder.join();
    return (waited ? "fork() waited, and " : "fork() did not wait, and ") + endOf(forked);
}

// Long enough for any fork() that does not wait for the lock, and for one that does, a wait it can be seen to make.
constexpr std::chrono::milliseconds untilItReturns = std::chrono::seconds(10);
constexpr std::chrono::milliseconds aWhile{100};

void changeTheRegistry() { Session::unregisterSession(SessionID("FIX.4.2", "NOBODY", "NOWHERE")); }
void readTheRegistry() { (void)Session::doesSessionExist(SessionID("FIX.4.2", "NOBODY", "NOWHERE")); }
void useTheScreenLog() { ScreenLog(false, false, true).onEvent("an event"); }
void useTheAdminServer() { HttpServer::startGlobal(SessionSettings()); }
#if (HAVE_SSL > 0)
void useOpenSsl()
{
    ssl_init();
    ssl_term();
}
#endif

// Sends what is written to std::cout, as the screen logs do, or to another stream into a string.
struct Screen
{
    explicit Screen(std::ostream &stream = std::cout) : stream(stream), before(stream.rdbuf(text.rdbuf())) {}
    ~Screen() { stream.rdbuf(before); }
    std::ostringstream text;
    std::ostream &stream;
    std::streambuf *const before;
};

std::string whileTheRegistryIsChanged()
{
    const std::string result = forkWhileLocked(changeTheRegistry, aWhile, changeTheRegistry);
    changeTheRegistry(); // hangs if the fork has left it locked here
    return result;
}

std::string whileTheRegistryIsRead() { return forkWhileLocked(readTheRegistry, untilItReturns, changeTheRegistry); }

std::string whileAScreenLogWrites()
{
    Screen screen;
    return forkWhileLocked(useTheScreenLog, untilItReturns, useTheScreenLog);
}

// The program has a log that loses rows, and the new process says what that one loses from the first row on, as it does
// not know whether anyone has read what the program said.
std::string whileADatabaseLogWrites()
{
    const auto loseARow = []()
    {
        Screen screen(std::cerr);
        DatabaseLogOutages::rowLost(nullptr, "a log", "a reason");
        return screen.text.str();
    };
    loseARow();
    return forkWhileLocked([]() { DatabaseLogOutages::rowWritten(nullptr); }, untilItReturns,
                           [&loseARow]()
                           {
                               if (loseARow().empty())
                               {
                                   throw std::runtime_error("it does not say that it has lost a row");
                               }
                           });
}

// The new process has no thread that runs the program's server, so a transport there needs one of its own, which cannot
// have the same port.
std::string whileTheAdminServerIsInUse()
{
    std::istringstream lines("[DEFAULT]\nHttpAcceptPort=" + std::to_string(freePort()) + "\n");
    const SessionSettings settings(lines);
    HttpServer::startGlobal(settings);
    const std::string result = forkWhileLocked(useTheAdminServer, untilItReturns,
                                               [&settings]()
                                               {
                                                   try
                                                   {
                                                       HttpServer::startGlobal(settings);
                                                   }
                                                   catch (const RuntimeError &)
                                                   {
                                                       return;
                                                   }
                                                   throw std::runtime_error("it counts on the program's server");
                                               });
    HttpServer::stopGlobal(settings);
    return result;
}

#if (HAVE_SSL > 0)
std::string whileOpenSslsUsersAreCounted()
{
    ssl_init(); // OpenSSL has started, so the first lock the other thread gives back is the library's own
    const std::string result = forkWhileLocked(useOpenSsl, aWhile, useOpenSsl);
    ssl_term();
    return result;
}
#endif

// ThreadSanitizer watches the new process here, as the one it was forked from has no other thread. The fork took two of
// the locks, and one that was not given back before a new one took its place would pass for held.
std::string byTheOnlyThread()
{
    const auto useEveryLock = []()
    {
        changeTheRegistry();
        useTheScreenLog();
        useTheAdminServer();
        DatabaseLogOutages::logDeleted(nullptr);
#if (HAVE_SSL > 0)
        useOpenSsl();
#endif
    };
    Screen screen;
    const pid_t forked = forkFor(
        [&useEveryLock]()
        {
            useEveryLock();
            std::thread(useEveryLock).join();
        });
    useEveryLock();
    return "fork() returned, and " + endOf(forked);
}

const struct ForkCase
{
    std::string name;
    std::string (*run)();
    std::string expected;
} forkCases[] = {
    // It has to wait, or the maps could be copied half changed.
    {"whileTheRegistryIsChanged", whileTheRegistryIsChanged, "fork() waited, and the new process went on"},
    // Every sendToTarget() reads it. The copy of the lock counts that reader, who never leaves there.
    {"whileTheRegistryIsRead", whileTheRegistryIsRead, "fork() did not wait, and the new process went on"},
    // It must not wait: the other thread may be writing to a pipe that nobody reads.
    {"whileAScreenLogWrites", whileAScreenLogWrites, "fork() did not wait, and the new process went on"},
    // Nor here: what the lock guards is not used in the new process.
    {"whileADatabaseLogWrites", whileADatabaseLogWrites, "fork() did not wait, and the new process went on"},
    // Nor here: the other thread may be waiting for the server's thread, and that for the application.
    {"whileTheAdminServerIsInUse", whileTheAdminServerIsInUse, "fork() did not wait, and the new process went on"},
#if (HAVE_SSL > 0)
    // It has to wait, or the count and OpenSSL's start could be copied half done.
    {"whileOpenSslsUsersAreCounted", whileOpenSslsUsersAreCounted, "fork() waited, and the new process went on"},
#endif
    {"byTheOnlyThread", byTheOnlyThread, "fork() returned, and the new process went on"},
};

// What the case prints in a process of its own, and how that ends if it does not end well.
std::string inAProcessOfItsOwn(const std::string &name)
{
    const std::string program = std::filesystem::read_symlink("/proc/self/exe").string();
    const std::string command = std::string(caseVariable) + "=" + name + " OPENSSL_CONF=/dev/null '" + program +
                                "' ForkTests --out /dev/null 2>&1";
    std::FILE *const output = ::popen(command.c_str(), "r");
    if (!output)
    {
        return "popen() failed";
    }
    std::string text;
    for (int c = std::fgetc(output); c != EOF; c = std::fgetc(output))
    {
        text += static_cast<char>(c);
    }
    const int status = ::pclose(output);
    return status == 0 ? text : text + "ended with status " + std::to_string(status);
}
} // namespace

TEST_CASE("ForkTests")
{
    const char *const chosen = std::getenv(caseVariable);
    for (const ForkCase &each : forkCases)
    {
        if (!chosen)
        {
            DYNAMIC_SECTION(each.name) { CHECK(inAProcessOfItsOwn(each.name) == each.expected); }
        }
        else if (each.name == chosen)
        {
            ::alarm(30);
            try
            {
                std::cout << each.run() << std::flush;
            }
            catch (const std::exception &error)
            {
                std::cout << error.what() << std::flush;
            }
            ::_exit(0);
        }
    }
}
