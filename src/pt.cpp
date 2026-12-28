/* -*- C++ -*- */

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

#include "FixFields.h"
#include "config.h"

#include "Application.h"
#include "DataDictionary.h"
#include "FieldConvertors.h"
#include "FileStore.h"
#include "Parser.h"
#include "Session.h"
#include "SessionID.h"
#include "SocketAcceptor.h"
#include "SocketInitiator.h"
#include "ThreadedSocketAcceptor.h"
#include "ThreadedSocketInitiator.h"
#include "Utility.h"
#include "Values.h"
#include "fix42/Heartbeat.h"
#include "fix42/NewOrderSingle.h"
#include "fix42/QuoteRequest.h"
#include "fix50sp2/NewOrderSingle.h"
#include "getopt-repl.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <linux/perf_event.h>
#include <memory>
#include <sched.h>
#include <stdexcept>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <x86intrin.h>

long testIntegerToString(int);
long testStringToInteger(int);
long testDoubleToString(int);
long testStringToDouble(int);
long testCreateHeartbeat(int);
long testIdentifyType(int);
long testSerializeHeartbeat(int);
long testDeserializeHeartbeat(int);
long testDeserializeAndValidateHeartbeat(int);
long testCreateNewOrderSingle(int);
long testSerializeNewOrderSingle(int);
long testDeserializeNewOrderSingle(int);
long testDeserializeAndValidateNewOrderSingle(int);
long testCreateQuoteRequest(int);
long testReadFromQuoteRequest(int);
long testSerializeQuoteRequest(int);
long testDeserializeQuoteRequest(int);
long testDeserializeAndValidateQuoteRequest(int);
long testFileStoreNewOrderSingle(int);
long testValidateNewOrderSingle(int);
long testValidateDictNewOrderSingle(int);
long testValidateQuoteRequest(int);
long testValidateDictQuoteRequest(int);
long testNoPoolHeartbeat(int);
long testNoPoolNewOrderSingle(int);
long testNoPoolQuoteRequest(int);
long testCreateNewOrderSingleWithParties50SP2(int);
long testSerializeNewOrderSingleWithParties50SP2(int);
long testDeserializeNewOrderSingleWithParties50SP2(int);
long testDeserializeAndValidateNewOrderSingleWithParties50SP2(int);
long testSendOnSocket(int, short);
long testSendOnThreadedSocket(int, short);
template <typename Acceptor, typename Initiator> long testRoundTrip(int, short, bool busyPoll = false);

#ifndef _MSC_VER
#include <ctime>
// CLOCK_MONOTONIC, not gettimeofday: wall clock can be stepped by NTP mid-run,
// which silently corrupts a measurement rather than failing it.
long GetTickCount()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}
#endif

/*
 * Repetition harness.  A single aggregate mean cannot distinguish a real change
 * from run-to-run noise -- the coefficient of variation on this tree reaches
 * 10% on the sub-microsecond benchmarks -- so every benchmark is warmed up,
 * then run repeatedly, and the distribution is reported rather than one
 * number.
 */

/*
 * Per-iteration latency sampling.
 *
 * rdtscp costs ~26 cycles (9.6 ns at 2.71 GHz) for a back-to-back pair on this
 * host, against ~71 cycles for clock_gettime, so it is the only timer fine
 * enough to bracket a single operation.  It is still not free: an operation
 * near the floor would be mostly measurement.  Sampling is therefore enabled
 * per benchmark, automatically, only when the warm-up pass shows the operation
 * costs at least LATENCY_MIN_NS -- the conversion micro-benchmarks at 8-20 ns
 * stay throughput-only rather than reporting a number that is mostly overhead.
 *
 * Requires an invariant TSC (constant_tsc + nonstop_tsc); checked at startup.
 */
// Keep a benchmark's result observable.  Without this the convertor loops have
// a constant argument and a discarded result, so the compiler folds them away
// entirely -- "Converting integers to strings" measured exactly 0.00000 us.
template <typename T> static inline void sink(const T &v) { asm volatile("" : : "g"(&v) : "memory"); }

static constexpr double LATENCY_MIN_NS = 100.0;

static inline uint64_t tscNow()
{
    unsigned aux;
    return __rdtscp(&aux);
}

static double g_cyclesPerNs = 0.0;
static uint64_t g_tscOverhead = 0;
static bool g_tscUsable = false;
static bool g_sampling = false;
static std::vector<uint64_t> g_samples;

static bool tscIsInvariant()
{
    std::ifstream info("/proc/cpuinfo");
    std::string line;
    while (std::getline(info, line))
    {
        if (line.rfind("flags", 0) == 0)
        {
            return line.find("constant_tsc") != std::string::npos && line.find("nonstop_tsc") != std::string::npos;
        }
    }
    return false;
}

static void calibrateTsc()
{
    if (!tscIsInvariant())
    {
        std::cout << "note: no invariant TSC; latency percentiles disabled" << std::endl;
        return;
    }

    timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    const uint64_t t0 = tscNow();
    timespec nap{0, 200000000};
    nanosleep(&nap, nullptr);
    const uint64_t t1 = tscNow();
    clock_gettime(CLOCK_MONOTONIC, &b);

    const double ns = (b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec);
    g_cyclesPerNs = (t1 - t0) / ns;

    std::vector<uint64_t> pairs;
    pairs.reserve(20000);
    for (int i = 0; i < 20000; ++i)
    {
        const uint64_t s0 = tscNow();
        pairs.push_back(tscNow() - s0);
    }
    std::sort(pairs.begin(), pairs.end());
    g_tscOverhead = pairs[pairs.size() / 2];
    g_tscUsable = true;

    std::cout << std::fixed << std::setprecision(3) << "TSC " << g_cyclesPerNs << " cycles/ns, sampling overhead "
              << g_tscOverhead / g_cyclesPerNs << " ns (subtracted); latency shown for operations above "
              << LATENCY_MIN_NS << " ns" << std::defaultfloat << std::endl
              << std::endl;
}

// Runs the measured loop, optionally bracketing each iteration.  `count` is the
// already-decremented bound the benchmarks use, so this runs count+1 iterations,
// matching the original loops exactly.
template <typename Op> long sampleLoop(int count, Op op)
{
    const long start = GetTickCount();
    if (g_sampling)
    {
        g_samples.clear();
        g_samples.reserve(static_cast<size_t>(count) + 1);
        for (int i = 0; i <= count; ++i)
        {
            const uint64_t t0 = tscNow();
            op();
            g_samples.push_back(tscNow() - t0);
        }
    }
    else
    {
        for (int i = 0; i <= count; ++i)
        {
            op();
        }
    }
    return GetTickCount() - start;
}

/*
 * The clock.
 *
 * A core's clock drops as other cores are busy, and the same work then takes longer: 9% here with two others busy and
 * 15% with three, where ptcompare.py allows 10% between two builds (#318).  So the benchmarks that one thread runs also
 * report their cost in cycles of that clock, which their work decides and the clock does not.  The clock is the TSC's
 * rate times the ratio of two counters the kernel keeps for this thread, in user space only, which needs no privilege:
 * core cycles, and reference cycles, which tick at the TSC's rate.
 */
class CoreClock
{
public:
    CoreClock() : m_core(counter(PERF_COUNT_HW_CPU_CYCLES)), m_reference(counter(PERF_COUNT_HW_REF_CPU_CYCLES)) {}

    bool readable() const { return m_core >= 0 && m_reference >= 0; }

    // Cycles per nanosecond since the last call, 0 if the counters cannot be read.
    double perNsSinceLastCall()
    {
        const double core = countedSince(m_core, m_lastCore);
        const double reference = countedSince(m_reference, m_lastReference);
        return core > 0.0 && reference > 0.0 ? core / reference * g_cyclesPerNs : 0.0;
    }

private:
    static int counter(uint64_t event)
    {
        perf_event_attr attributes{};
        attributes.type = PERF_TYPE_HARDWARE;
        attributes.size = sizeof(attributes);
        attributes.config = event;
        attributes.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
        attributes.exclude_kernel = 1;
        attributes.exclude_hv = 1;
        return static_cast<int>(syscall(SYS_perf_event_open, &attributes, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
    }

    // What a counter gained since its last reading, scaled up if it shared the hardware with another's and ran for part
    // of the time.
    static double countedSince(int counter, uint64_t (&last)[3])
    {
        uint64_t now[3];
        if (counter < 0 || read(counter, now, sizeof(now)) != static_cast<ssize_t>(sizeof(now)))
        {
            return 0.0;
        }
        const double count = static_cast<double>(now[0] - last[0]);
        const double enabled = static_cast<double>(now[1] - last[1]);
        const double running = static_cast<double>(now[2] - last[2]);
        std::copy(std::begin(now), std::end(now), std::begin(last));
        return running > 0.0 ? count * enabled / running : 0.0;
    }

    int m_core;
    int m_reference;
    uint64_t m_lastCore[3] = {};
    uint64_t m_lastReference[3] = {};
};

static CoreClock g_coreClock;

/*
 * The other programs.
 *
 * Cycles do not say what a benchmark of several threads costs, since these sleep, wake and share cores with whatever
 * else runs.  Beside other programs that keep three CPUs busy they take 13 to 26% longer here, the same code (#318). So
 * such a benchmark reports how many CPUs other programs kept busy meanwhile, and ptcompare.py leaves out a run that had
 * to share the machine.
 */
struct CpuTime
{
    // In seconds: what all programs have used, what this one has, and the time of day.  Interrupts are left out: they
    // are nobody's.
    double all = -1.0;
    double own = 0.0;
    double now = 0.0;

    static CpuTime read()
    {
        CpuTime time;
        std::ifstream stat("/proc/stat");
        std::string label;
        double user = 0.0;
        double nice = 0.0;
        double system = 0.0;
        if (stat >> label >> user >> nice >> system)
        {
            time.all = (user + nice + system) / static_cast<double>(sysconf(_SC_CLK_TCK));
        }
        time.own = secondsOf(CLOCK_PROCESS_CPUTIME_ID);
        time.now = secondsOf(CLOCK_MONOTONIC);
        return time;
    }

    // The CPUs that other programs kept busy since then, on average; negative if that is not known.
    double othersSince(const CpuTime &then) const
    {
        if (all < 0.0 || then.all < 0.0 || now <= then.now)
        {
            return -1.0;
        }
        return std::max(0.0, ((all - then.all) - (own - then.own)) / (now - then.now));
    }

private:
    static double secondsOf(clockid_t clock)
    {
        timespec time{};
        clock_gettime(clock, &time);
        return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) * 1e-9;
    }
};

static double medianOf(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    const size_t n = values.size();
    return (n % 2) ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2.0;
}

static double pct(const std::vector<uint64_t> &sorted, double q)
{
    if (sorted.empty())
    {
        return 0.0;
    }
    size_t i = static_cast<size_t>(q * (sorted.size() - 1));
    const double cycles = static_cast<double>(sorted[i]);
    const double corrected = cycles > g_tscOverhead ? cycles - g_tscOverhead : 0.0;
    return corrected / g_cyclesPerNs / 1000.0; // microseconds
}

static int s_reps = 5;
static const char *s_running = nullptr; // the benchmark a failure is reported against

// A benchmark whose work one thread does also reports its cost in cycles; the others, what else ran beside them.
enum class Threads
{
    One,
    Several
};

template <typename Fn> void run(const char *name, Fn fn, int count, Threads threads = Threads::One)
{
    s_running = name;
    double warmUsPerOp = 0.0;
    if (count >= 10)
    {
        const int warmCount = count / 10;
        warmUsPerOp = static_cast<double>(fn(warmCount)) / warmCount; // warm-up, discarded but sized
    }

    // Only bracket individual iterations when the operation is comfortably
    // larger than the sampling overhead; otherwise report throughput alone.
    const bool wantLatency = g_tscUsable && warmUsPerOp * 1000.0 >= LATENCY_MIN_NS;
    g_samples.clear();

    std::vector<double> micros;
    std::vector<double> cycles;
    const CpuTime before = CpuTime::read();
    for (int r = 0; r < s_reps; ++r)
    {
        g_coreClock.perNsSinceLastCall();
        micros.push_back(static_cast<double>(fn(count)) / count);
        cycles.push_back(micros.back() * 1000.0 * g_coreClock.perNsSinceLastCall());
    }
    const double others = CpuTime::read().othersSince(before);
    if (wantLatency)
    {
        // A separate run, kept out of the throughput figures: bracketing every iteration with rdtscp and
        // storing the sample slows the run it is taken in.
        g_sampling = true;
        fn(count);
        g_sampling = false;
    }
    std::sort(micros.begin(), micros.end());

    const size_t n = micros.size();
    const double median = medianOf(micros);
    const double lo = micros.front();
    const double hi = micros.back();
    double mean = 0.0;
    for (double v : micros)
    {
        mean += v;
    }
    mean /= n;
    double var = 0.0;
    for (double v : micros)
    {
        var += (v - mean) * (v - mean);
    }
    const double sd = (n > 1) ? std::sqrt(var / (n - 1)) : 0.0;
    // Coefficient of variation, not (max - lo) / median: the range grows with the
    // number of repetitions by construction, so a range taken at -r 9 cannot be
    // compared with one taken at -r 5.  CV is stable across sample sizes.
    const double cv = (median > 0.0) ? sd / median * 100.0 : 0.0;

    std::cout << name << "\n"
              << "    n=" << count << " reps=" << s_reps << std::fixed << std::setprecision(5) << "  median " << median
              << " us  min " << lo << "  max " << hi << "  sd " << sd << std::setprecision(1) << "  cv " << cv << "%";
    if (threads == Threads::One && *std::min_element(cycles.begin(), cycles.end()) > 0.0)
    {
        std::cout << "  cycles " << medianOf(cycles);
    }
    if (threads == Threads::Several && others >= 0.0)
    {
        std::cout << "  others " << others;
    }
    std::cout << std::defaultfloat << std::endl;

    if (wantLatency && !g_samples.empty())
    {
        std::sort(g_samples.begin(), g_samples.end());
        std::cout << std::fixed << std::setprecision(5) << "    latency n=" << g_samples.size() << "  p50 "
                  << pct(g_samples, 0.50) << "  p90 " << pct(g_samples, 0.90) << "  p99 " << pct(g_samples, 0.99)
                  << "  p99.9 " << pct(g_samples, 0.999) << "  max " << pct(g_samples, 1.0) << " us"
                  << std::defaultfloat << std::endl;
    }
}

std::unique_ptr<FIX::DataDictionary> s_dataDictionary;
// FIX 5.0 SP2 is where message_order's table form shows: every small group whose field numbers run
// into the hundreds or above, NoPartyIDs among them, uses it since #86, and FIX 4.2's compact
// numbers never do.
std::unique_ptr<FIX::DataDictionary> s_fixtDictionary;
std::unique_ptr<FIX::DataDictionary> s_fix50sp2Dictionary;
const bool VALIDATE = true;
const bool DONT_VALIDATE = false;

// The busy-polled round trip spins three threads -- the one that sends and waits for the echo, and both
// connection threads -- so it runs only where the process may use three CPUs: with two, one of the three waits
// out another's time slice on every trip, and the row would time the scheduler. Its round trips are capped for
// the same reason: on a machine short of cores a trip takes milliseconds (a 6 ms median at load 27, #175), and
// -c 500000 would then run for hours.
static constexpr int BUSY_POLL_ROUND_TRIPS = 20000;

// How long a session benchmark waits with nothing arriving before it fails. A message the sessions drop would
// otherwise be waited for for ever: when they were daily sessions, a run crossing 00:00 UTC lost one to the
// reset there and held CI's runner for six hours (#186).
static constexpr int STALL_SECONDS = 30;

static int availableCpus()
{
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    if (sched_getaffinity(0, sizeof(cpus), &cpus) != 0)
    {
        return static_cast<int>(std::thread::hardware_concurrency());
    }
    return CPU_COUNT(&cpus);
}

int main(int argc, char **argv)
{
    int count = 0;
    short port = 0;

    int opt;
    while ((opt = getopt(argc, argv, "+p:+c:+r:")) != -1)
    {
        switch (opt)
        {
        case 'p':
            port = (short)atol(optarg);
            break;
        case 'c':
            count = atoi(optarg);
            break;
        case 'r':
            s_reps = atoi(optarg);
            if (s_reps < 1)
            {
                s_reps = 1;
            }
            break;
        default:
            std::cout << "usage: " << argv[0] << " -p port -c count [-r repetitions]" << std::endl;
            return EXIT_FAILURE;
        }
    }

    try
    {
        calibrateTsc();
        if (!g_coreClock.readable())
        {
            std::cout << "note: the kernel gives no cycle counters; benchmarks report time alone" << std::endl;
        }

        s_dataDictionary.reset(new FIX::DataDictionary("../spec/FIX42.xml"));
        s_fixtDictionary.reset(new FIX::DataDictionary("../spec/FIXT11.xml"));
        s_fix50sp2Dictionary.reset(new FIX::DataDictionary("../spec/FIX50SP2.xml"));

        run("Converting integers to strings", [&](int n) { return testIntegerToString(n); }, count);

        run("Converting strings to integers", [&](int n) { return testStringToInteger(n); }, count);

        run("Converting doubles to strings", [&](int n) { return testDoubleToString(n); }, count);

        run("Converting strings to doubles", [&](int n) { return testStringToDouble(n); }, count);

        run("Creating Heartbeat messages", [&](int n) { return testCreateHeartbeat(n); }, count);

        run("Identifying message types", [&](int n) { return testIdentifyType(n); }, count);

        run("Serializing Heartbeat messages", [&](int n) { return testSerializeHeartbeat(n); }, count);

        run("Deserializing Heartbeat messages", [&](int n) { return testDeserializeHeartbeat(n); }, count);

        run(
            "Deserializing and validating Heartbeat messages",
            [&](int n) { return testDeserializeAndValidateHeartbeat(n); }, count);

        run("Creating NewOrderSingle messages", [&](int n) { return testCreateNewOrderSingle(n); }, count);

        run("Serializing NewOrderSingle messages", [&](int n) { return testSerializeNewOrderSingle(n); }, count);

        run("Deserializing NewOrderSingle messages", [&](int n) { return testDeserializeNewOrderSingle(n); }, count);

        run(
            "Deserializing and validating NewOrderSingle messages",
            [&](int n) { return testDeserializeAndValidateNewOrderSingle(n); }, count);

        run("Creating QuoteRequest messages", [&](int n) { return testCreateQuoteRequest(n); }, count);

        run("Serializing QuoteRequest messages", [&](int n) { return testSerializeQuoteRequest(n); }, count);

        run("Deserializing QuoteRequest messages", [&](int n) { return testDeserializeQuoteRequest(n); }, count);

        run(
            "Deserializing and validating QuoteRequest messages",
            [&](int n) { return testDeserializeAndValidateQuoteRequest(n); }, count);

        run("Reading fields from QuoteRequest message", [&](int n) { return testReadFromQuoteRequest(n); }, count);

        run("Storing NewOrderSingle messages", [&](int n) { return testFileStoreNewOrderSingle(n); }, count);

        run(
            "Validating NewOrderSingle messages with no data dictionary",
            [&](int n) { return testValidateNewOrderSingle(n); }, count);

        run(
            "Validating NewOrderSingle messages with data dictionary",
            [&](int n) { return testValidateDictNewOrderSingle(n); }, count);

        run(
            "Validating QuoteRequest messages with no data dictionary",
            [&](int n) { return testValidateQuoteRequest(n); }, count);

        run(
            "Validating QuoteRequest messages with data dictionary",
            [&](int n) { return testValidateDictQuoteRequest(n); }, count);

        run("Unpooled Heartbeat (new Message each time)", [&](int n) { return testNoPoolHeartbeat(n); }, count);

        run(
            "Unpooled NewOrderSingle (new Message each time)", [&](int n) { return testNoPoolNewOrderSingle(n); },
            count);

        run("Unpooled QuoteRequest (new Message each time)", [&](int n) { return testNoPoolQuoteRequest(n); }, count);

        run(
            "Creating FIX 5.0 SP2 NewOrderSingle messages with 3 parties",
            [&](int n) { return testCreateNewOrderSingleWithParties50SP2(n); }, count);

        run(
            "Serializing FIX 5.0 SP2 NewOrderSingle messages with 3 parties",
            [&](int n) { return testSerializeNewOrderSingleWithParties50SP2(n); }, count);

        run(
            "Deserializing FIX 5.0 SP2 NewOrderSingle messages with 3 parties",
            [&](int n) { return testDeserializeNewOrderSingleWithParties50SP2(n); }, count);

        run(
            "Deserializing and validating FIX 5.0 SP2 NewOrderSingle messages with 3 parties",
            [&](int n) { return testDeserializeAndValidateNewOrderSingleWithParties50SP2(n); }, count);

        run(
            "Sending/Receiving NewOrderSingle/ExecutionReports on Socket",
            [&](int n) { return testSendOnSocket(n, port); }, count, Threads::Several);

        run(
            "Sending/Receiving NewOrderSingle/ExecutionReports on ThreadedSocket",
            [&](int n) { return testSendOnThreadedSocket(n, port); }, count, Threads::Several);

        run(
            "Round trip NewOrderSingle, one in flight, on Socket", [&](int n)
            { return testRoundTrip<FIX::SocketAcceptor, FIX::SocketInitiator>(n, port); }, count, Threads::Several);

        run(
            "Round trip NewOrderSingle, one in flight, on ThreadedSocket",
            [&](int n) { return testRoundTrip<FIX::ThreadedSocketAcceptor, FIX::ThreadedSocketInitiator>(n, port); },
            count, Threads::Several);

        const char *busyPolled = "Round trip NewOrderSingle, one in flight, on ThreadedSocket, busy-polled";
        if (availableCpus() >= 3)
        {
            run(
                busyPolled, [&](int n)
                { return testRoundTrip<FIX::ThreadedSocketAcceptor, FIX::ThreadedSocketInitiator>(n, port, true); },
                std::min(count, BUSY_POLL_ROUND_TRIPS), Threads::Several);
        }
        else
        {
            std::cout << busyPolled << "\n    skipped: it spins three threads, and this process may use "
                      << availableCpus() << " CPU(s)" << std::endl;
        }
    }
    catch (std::exception const &e)
    {
        if (s_running)
        {
            std::cerr << s_running << ": ";
        }
        std::cerr << e.what() << std::endl;
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

long testIntegerToString(int count)
{
    count = count - 1;

    return sampleLoop(count, [&] { sink(FIX::IntConvertor::convert(1234)); });
}

long testStringToInteger(int count)
{
    std::string value("1234");
    count = count - 1;

    return sampleLoop(count, [&] { sink(FIX::IntConvertor::convert(value)); });
}

long testDoubleToString(int count)
{
    count = count - 1;

    return sampleLoop(count, [&] { sink(FIX::DoubleConvertor::convert(123.45)); });
}

long testStringToDouble(int count)
{
    std::string value("123.45");
    count = count - 1;

    return sampleLoop(count, [&] { sink(FIX::DoubleConvertor::convert(value)); });
}

long testCreateHeartbeat(int count)
{
    count = count - 1;

    return sampleLoop(count, [&] { sink(FIX42::Heartbeat()); });
}

long testIdentifyType(int count)
{
    FIX42::Heartbeat message;
    std::string messageString = message.toString();

    count = count - 1;

    return sampleLoop(count, [&] { sink(FIX::identifyType(messageString)); });
}

long testSerializeHeartbeat(int count)
{
    FIX42::Heartbeat message;
    count = count - 1;

    return sampleLoop(count, [&] { sink(message.toString()); });
}

long testDeserializeHeartbeat(int count)
{
    FIX42::Heartbeat message;
    std::string string = message.toString();
    count = count - 1;

    return sampleLoop(count, [&] { message.setString(string, DONT_VALIDATE, s_dataDictionary.get()); });
}

long testDeserializeAndValidateHeartbeat(int count)
{
    FIX42::Heartbeat message;
    std::string string = message.toString();
    count = count - 1;

    return sampleLoop(count, [&] { message.setString(string, VALIDATE, s_dataDictionary.get()); });
}

long testCreateNewOrderSingle(int count)
{
    count = count - 1;

    return sampleLoop(count,
                      [&]
                      {
                          FIX::ClOrdID clOrdID("ORDERID");
                          FIX::HandlInst handlInst('1');
                          FIX::Symbol symbol("LNUX");
                          FIX::Side side(FIX::Side_BUY);
                          FIX::TransactTime transactTime = FIX::TransactTime::now();
                          FIX::OrdType ordType(FIX::OrdType_MARKET);
                          sink(FIX42::NewOrderSingle(clOrdID, handlInst, symbol, side, transactTime, ordType));
                      });
}

long testSerializeNewOrderSingle(int count)
{
    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);

    count = count - 1;

    return sampleLoop(count, [&] { sink(message.toString()); });
}

long testDeserializeNewOrderSingle(int count)
{
    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);
    std::string string = message.toString();

    count = count - 1;

    return sampleLoop(count, [&] { message.setString(string, DONT_VALIDATE, s_dataDictionary.get()); });
}

long testDeserializeAndValidateNewOrderSingle(int count)
{
    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);
    std::string string = message.toString();

    count = count - 1;

    return sampleLoop(count, [&] { message.setString(string, VALIDATE, s_dataDictionary.get()); });
}

long testCreateQuoteRequest(int count)
{
    count = count - 1;

    long start = GetTickCount();
    FIX::Symbol symbol;
    FIX::MaturityMonthYear maturityMonthYear;
    FIX::PutOrCall putOrCall;
    FIX::StrikePrice strikePrice;
    FIX::Side side;
    FIX::OrderQty orderQty;
    FIX::Currency currency;
    FIX::OrdType ordType;

    for (int i = 0; i <= count; ++i)
    {
        FIX42::QuoteRequest massQuote(FIX::QuoteReqID("1"));
        FIX42::QuoteRequest::NoRelatedSym noRelatedSym;

        for (int j = 1; j <= 10; ++j)
        {
            symbol.setValue("IBM");
            maturityMonthYear.setValue("022003");
            putOrCall.setValue(FIX::PutOrCall_PUT);
            strikePrice.setValue(120);
            side.setValue(FIX::Side_BUY);
            orderQty.setValue(100);
            currency.setValue("USD");
            ordType.setValue(FIX::OrdType_MARKET);
            noRelatedSym.set(symbol);
            noRelatedSym.set(maturityMonthYear);
            noRelatedSym.set(putOrCall);
            noRelatedSym.set(strikePrice);
            noRelatedSym.set(side);
            noRelatedSym.set(orderQty);
            noRelatedSym.set(currency);
            noRelatedSym.set(ordType);
            massQuote.addGroup(noRelatedSym);
            noRelatedSym.clear();
        }
    }

    return GetTickCount() - start;
}

long testSerializeQuoteRequest(int count)
{
    FIX42::QuoteRequest message(FIX::QuoteReqID("1"));
    FIX42::QuoteRequest::NoRelatedSym noRelatedSym;

    for (int i = 1; i <= 10; ++i)
    {
        noRelatedSym.set(FIX::Symbol("IBM"));
        noRelatedSym.set(FIX::MaturityMonthYear());
        noRelatedSym.set(FIX::PutOrCall(FIX::PutOrCall_PUT));
        noRelatedSym.set(FIX::StrikePrice(120));
        noRelatedSym.set(FIX::Side(FIX::Side_BUY));
        noRelatedSym.set(FIX::OrderQty(100));
        noRelatedSym.set(FIX::Currency("USD"));
        noRelatedSym.set(FIX::OrdType(FIX::OrdType_MARKET));
        message.addGroup(noRelatedSym);
    }

    count = count - 1;

    return sampleLoop(count, [&] { sink(message.toString()); });
}

long testDeserializeQuoteRequest(int count)
{
    FIX42::QuoteRequest message(FIX::QuoteReqID("1"));
    FIX42::QuoteRequest::NoRelatedSym noRelatedSym;

    for (int i = 1; i <= 10; ++i)
    {
        noRelatedSym.set(FIX::Symbol("IBM"));
        noRelatedSym.set(FIX::MaturityMonthYear());
        noRelatedSym.set(FIX::PutOrCall(FIX::PutOrCall_PUT));
        noRelatedSym.set(FIX::StrikePrice(120));
        noRelatedSym.set(FIX::Side(FIX::Side_BUY));
        noRelatedSym.set(FIX::OrderQty(100));
        noRelatedSym.set(FIX::Currency("USD"));
        noRelatedSym.set(FIX::OrdType(FIX::OrdType_MARKET));
        message.addGroup(noRelatedSym);
    }
    std::string string = message.toString();

    count = count - 1;

    return sampleLoop(count, [&] { message.setString(string, DONT_VALIDATE, s_dataDictionary.get()); });
}

long testDeserializeAndValidateQuoteRequest(int count)
{
    FIX42::QuoteRequest message(FIX::QuoteReqID("1"));
    FIX42::QuoteRequest::NoRelatedSym noRelatedSym;

    for (int i = 1; i <= 10; ++i)
    {
        noRelatedSym.set(FIX::Symbol("IBM"));
        noRelatedSym.set(FIX::MaturityMonthYear());
        noRelatedSym.set(FIX::PutOrCall(FIX::PutOrCall_PUT));
        noRelatedSym.set(FIX::StrikePrice(120));
        noRelatedSym.set(FIX::Side(FIX::Side_BUY));
        noRelatedSym.set(FIX::OrderQty(100));
        noRelatedSym.set(FIX::Currency("USD"));
        noRelatedSym.set(FIX::OrdType(FIX::OrdType_MARKET));
        message.addGroup(noRelatedSym);
    }
    std::string string = message.toString();

    count = count - 1;

    return sampleLoop(count, [&] { message.setString(string, VALIDATE, s_dataDictionary.get()); });
}

long testReadFromQuoteRequest(int count)
{
    count = count - 1;

    FIX42::QuoteRequest message(FIX::QuoteReqID("1"));
    FIX42::QuoteRequest::NoRelatedSym group;

    for (int i = 1; i <= 10; ++i)
    {
        group.set(FIX::Symbol("IBM"));
        group.set(FIX::MaturityMonthYear());
        group.set(FIX::PutOrCall(FIX::PutOrCall_PUT));
        group.set(FIX::StrikePrice(120));
        group.set(FIX::Side(FIX::Side_BUY));
        group.set(FIX::OrderQty(100));
        group.set(FIX::Currency("USD"));
        group.set(FIX::OrdType(FIX::OrdType_MARKET));
        message.addGroup(group);
    }
    group.clear();

    return sampleLoop(count,
                      [&]
                      {
                          FIX::QuoteReqID quoteReqID;
                          FIX::Symbol symbol;
                          FIX::MaturityMonthYear maturityMonthYear;
                          FIX::PutOrCall putOrCall;
                          FIX::StrikePrice strikePrice;
                          FIX::Side side;
                          FIX::OrderQty orderQty;
                          FIX::Currency currency;
                          FIX::OrdType ordType;

                          FIX::NoRelatedSym noRelatedSym;
                          message.get(noRelatedSym);
                          int end = noRelatedSym;
                          for (int k = 1; k <= end; ++k)
                          {
                              message.getGroup(k, group);
                              group.get(symbol);
                              group.get(maturityMonthYear);
                              group.get(putOrCall);
                              group.get(strikePrice);
                              group.get(side);
                              group.get(orderQty);
                              group.get(currency);
                              group.get(ordType);
                              maturityMonthYear.getValue();
                              putOrCall.getValue();
                              strikePrice.getValue();
                              side.getValue();
                              orderQty.getValue();
                              currency.getValue();
                              ordType.getValue();
                          }
                      });
}

long testFileStoreNewOrderSingle(int count)
{
    FIX::BeginString beginString(FIX::BeginString_FIX42);
    FIX::SenderCompID senderCompID("SENDER");
    FIX::TargetCompID targetCompID("TARGET");
    FIX::SessionID id(beginString, senderCompID, targetCompID);

    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);
    message.getHeader().set(FIX::MsgSeqNum(1));
    std::string messageString = message.toString();

    FIX::FileStore store(FIX::UtcTimeStamp::now(), "store", id);
    store.reset(FIX::UtcTimeStamp::now());
    count = count - 1;

    long start = GetTickCount();
    for (int i = 0; i <= count; ++i)
    {
        store.set(i + 1, messageString); // once per iteration: ++i here as well halved the stores
    }
    long end = GetTickCount();
    store.reset(FIX::UtcTimeStamp::now());
    return end - start;
}

long testValidateNewOrderSingle(int count)
{
    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);
    message.getHeader().set(FIX::SenderCompID("SENDER"));
    message.getHeader().set(FIX::TargetCompID("TARGET"));
    message.getHeader().set(FIX::MsgSeqNum(1));
    message.getHeader().set(FIX::SendingTime::now());
    message.getHeader().set(FIX::BodyLength(message.calculateLength()));
    message.getTrailer().set(FIX::CheckSum(message.checkSum()));

    FIX::DataDictionary dataDictionary;
    count = count - 1;

    return sampleLoop(count,
                      [&]
                      {
                          dataDictionary.validate(message);
                          sink(message);
                      });
}

long testValidateDictNewOrderSingle(int count)
{
    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);
    message.getHeader().set(FIX::SenderCompID("SENDER"));
    message.getHeader().set(FIX::TargetCompID("TARGET"));
    message.getHeader().set(FIX::MsgSeqNum(1));
    message.getHeader().set(FIX::SendingTime::now());
    message.getHeader().set(FIX::BodyLength(message.calculateLength()));
    message.getTrailer().set(FIX::CheckSum(message.checkSum()));

    count = count - 1;

    return sampleLoop(count,
                      [&]
                      {
                          s_dataDictionary->validate(message);
                          sink(message);
                      });
}

long testValidateQuoteRequest(int count)
{
    FIX42::QuoteRequest message(FIX::QuoteReqID("1"));
    FIX42::QuoteRequest::NoRelatedSym noRelatedSym;

    for (int i = 1; i <= 10; ++i)
    {
        noRelatedSym.set(FIX::Symbol("IBM"));
        noRelatedSym.set(FIX::MaturityMonthYear());
        noRelatedSym.set(FIX::PutOrCall(FIX::PutOrCall_PUT));
        noRelatedSym.set(FIX::StrikePrice(120));
        noRelatedSym.set(FIX::Side(FIX::Side_BUY));
        noRelatedSym.set(FIX::OrderQty(100));
        noRelatedSym.set(FIX::Currency("USD"));
        noRelatedSym.set(FIX::OrdType(FIX::OrdType_MARKET));
        message.addGroup(noRelatedSym);
    }

    message.getHeader().set(FIX::SenderCompID("SENDER"));
    message.getHeader().set(FIX::TargetCompID("TARGET"));
    message.getHeader().set(FIX::MsgSeqNum(1));
    message.getHeader().set(FIX::SendingTime::now());
    message.getHeader().set(FIX::BodyLength(message.calculateLength()));
    message.getTrailer().set(FIX::CheckSum(message.checkSum()));

    FIX::DataDictionary dataDictionary;
    count = count - 1;

    return sampleLoop(count,
                      [&]
                      {
                          dataDictionary.validate(message);
                          sink(message);
                      });
}

long testValidateDictQuoteRequest(int count)
{
    FIX42::QuoteRequest message(FIX::QuoteReqID("1"));
    FIX42::QuoteRequest::NoRelatedSym noRelatedSym;

    for (int i = 1; i <= 10; ++i)
    {
        noRelatedSym.set(FIX::Symbol("IBM"));
        noRelatedSym.set(FIX::MaturityMonthYear());
        noRelatedSym.set(FIX::PutOrCall(FIX::PutOrCall_PUT));
        noRelatedSym.set(FIX::StrikePrice(120));
        noRelatedSym.set(FIX::Side(FIX::Side_BUY));
        noRelatedSym.set(FIX::OrderQty(100));
        noRelatedSym.set(FIX::Currency("USD"));
        noRelatedSym.set(FIX::OrdType(FIX::OrdType_MARKET));
        message.addGroup(noRelatedSym);
    }

    message.getHeader().set(FIX::SenderCompID("SENDER"));
    message.getHeader().set(FIX::TargetCompID("TARGET"));
    message.getHeader().set(FIX::MsgSeqNum(1));
    message.getHeader().set(FIX::SendingTime::now());
    message.getHeader().set(FIX::BodyLength(message.calculateLength()));
    message.getTrailer().set(FIX::CheckSum(message.checkSum()));

    count = count - 1;

    return sampleLoop(count,
                      [&]
                      {
                          s_dataDictionary->validate(message);
                          sink(message);
                      });
}

// The unpooled rows parse with the same data dictionary as the pooled ones, so the two differ only in
// whether the Message is reused. Without it they built no repeating groups, and the comparison
// credited pooling with the cost of group construction (#52).
long testNoPoolHeartbeat(int count)
{
    FIX42::Heartbeat tmp;
    std::string str = tmp.toString();
    count = count - 1;

    return sampleLoop(count, [&] { FIX::Message message(str, *s_dataDictionary, DONT_VALIDATE); });
}

long testNoPoolNewOrderSingle(int count)
{
    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle tmp(clOrdID, handlInst, symbol, side, transactTime, ordType);
    std::string str = tmp.toString();
    count = count - 1;

    return sampleLoop(count, [&] { FIX::Message message(str, *s_dataDictionary, DONT_VALIDATE); });
}

long testNoPoolQuoteRequest(int count)
{
    FIX42::QuoteRequest tmp(FIX::QuoteReqID("1"));
    FIX42::QuoteRequest::NoRelatedSym noRelatedSym;
    for (int i = 1; i <= 10; ++i)
    {
        noRelatedSym.set(FIX::Symbol("IBM"));
        noRelatedSym.set(FIX::MaturityMonthYear());
        noRelatedSym.set(FIX::PutOrCall(FIX::PutOrCall_PUT));
        noRelatedSym.set(FIX::StrikePrice(120));
        noRelatedSym.set(FIX::Side(FIX::Side_BUY));
        noRelatedSym.set(FIX::OrderQty(100));
        noRelatedSym.set(FIX::Currency("USD"));
        noRelatedSym.set(FIX::OrdType(FIX::OrdType_MARKET));
        tmp.addGroup(noRelatedSym);
    }
    std::string str = tmp.toString();
    count = count - 1;

    return sampleLoop(count, [&] { FIX::Message message(str, *s_dataDictionary, DONT_VALIDATE); });
}

// Waits for a benchmark's client session to log on, and returns it. A fixed second was not always enough: on a busy
// machine or a sanitizer build the first messages then went out before the logon and were dropped, and the
// benchmark's wait for them never ended. A session that has not logged on in 30 s fails the benchmark, with both
// transports stopped first: unwinding would destroy them with their threads running, and pt would abort before
// saying which benchmark failed (#187).
FIX::Session &waitForLogon(const FIX::SessionID &sessionID, FIX::Initiator &initiator, FIX::Acceptor &acceptor)
{
    for (int i = 0; i < 3000; ++i)
    {
        FIX::Session *session = FIX::Session::lookupSession(sessionID);
        if (session && session->isLoggedOn())
        {
            return *session;
        }
        FIX::process_sleep(0.01);
    }
    initiator.stop();
    acceptor.stop();
    throw std::runtime_error("benchmark session " + sessionID.toString() + " did not log on in 30 s");
}

class TestApplication : public FIX::NullApplication
{
public:
    TestApplication() : m_count(0) {}

    void fromApp(const FIX::Message &m, const FIX::SessionID &)
        EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::UnsupportedMessageType)
    {
        if (++m_count == m_target.load())
        {
            m_doneAt.store(GetTickCount());
        }
    }

    int getCount() { return m_count; }

    /// Records the tick at which the target-th message arrives, so a benchmark's clock stops then, not when
    /// its waiting loop next looks. It looked every 100 ms, which added up to that much to each run.
    void expect(int target) { m_target.store(target); }
    long doneAt() const { return m_doneAt.load(); }

private:
    // Incremented on a transport thread, read on the main one.
    std::atomic<int> m_count;
    std::atomic<int> m_target{-1};
    std::atomic<long> m_doneAt{0};
};

// For the round-trip benchmarks: the server echoes each application message back, and the client counts
// the echoes.
class EchoApplication : public FIX::NullApplication
{
public:
    void fromApp(const FIX::Message &message, const FIX::SessionID &sessionID)
        EXCEPT(FIX::FieldNotFound, FIX::IncorrectDataFormat, FIX::IncorrectTagValue, FIX::UnsupportedMessageType)
    {
        if (sessionID.getSenderCompID() == "SERVER")
        {
            FIX::Message echo(message);
            FIX::Session::sendToTarget(echo, sessionID);
        }
        else
        {
            m_echoes.fetch_add(1, std::memory_order_release);
        }
    }

    long echoes() const { return m_echoes.load(std::memory_order_acquire); }

private:
    std::atomic<long> m_echoes{0};
};

std::string stalled(long arrived, long expected)
{
    return "nothing arrived for " + std::to_string(STALL_SECONDS) + " s, with " + std::to_string(arrived) + " of " +
           std::to_string(expected) + " messages in";
}

// Waits for the target-th message, and returns false once none has arrived for STALL_SECONDS.
bool waitForMessages(TestApplication &application, int target)
{
    int seen = -1;
    auto lastArrival = std::chrono::steady_clock::now();
    for (int arrived = application.getCount(); arrived < target; arrived = application.getCount())
    {
        const auto now = std::chrono::steady_clock::now();
        if (arrived != seen)
        {
            seen = arrived;
            lastArrival = now;
        }
        else if (now - lastArrival >= std::chrono::seconds(STALL_SECONDS))
        {
            return false;
        }
        FIX::process_sleep(0.01);
    }
    return true;
}

// Spins until the expected-th echo arrives, and returns false once it has not for STALL_SECONDS. The clock is
// read only after 2^16 turns, far more than a round trip takes, so the trips measured never read it.
bool waitForEcho(const EchoApplication &application, long expected)
{
    std::chrono::steady_clock::time_point deadline;
    for (unsigned long turns = 1; application.echoes() < expected; ++turns)
    {
        std::this_thread::yield();
        if (turns % (1ul << 16) == 0)
        {
            const auto now = std::chrono::steady_clock::now();
            if (turns == 1ul << 16)
            {
                deadline = now + std::chrono::seconds(STALL_SECONDS);
            }
            else if (now >= deadline)
            {
                return false;
            }
        }
    }
    return true;
}

// A FIX 5.0 SP2 NewOrderSingle with three parties, complete enough to validate.
FIX50SP2::NewOrderSingle newOrderSingleWithParties50SP2()
{
    FIX50SP2::NewOrderSingle message(FIX::ClOrdID("ORDERID"), FIX::Side(FIX::Side_BUY), FIX::TransactTime::now(),
                                     FIX::OrdType(FIX::OrdType_MARKET));
    message.set(FIX::Symbol("LNUX"));
    message.set(FIX::OrderQty(100));

    FIX50SP2::NewOrderSingle::NoPartyIDs party;
    const char *ids[] = {"BROKER", "CLIENT", "DESK"};
    const int roles[] = {FIX::PartyRole_EXECUTING_FIRM, FIX::PartyRole_CLIENT_ID, FIX::PartyRole_DESK_ID};
    for (int i = 0; i < 3; ++i)
    {
        party.set(FIX::PartyID(ids[i]));
        party.set(FIX::PartyIDSource(FIX::PartyIDSource_PROPRIETARY));
        party.set(FIX::PartyRole(roles[i]));
        message.addGroup(party);
    }

    message.getHeader().set(FIX::SenderCompID("SENDER"));
    message.getHeader().set(FIX::TargetCompID("TARGET"));
    message.getHeader().set(FIX::MsgSeqNum(1));
    message.getHeader().set(FIX::SendingTime::now());
    return message;
}

long testCreateNewOrderSingleWithParties50SP2(int count)
{
    count = count - 1;

    // Building the group objects is part of the cost: each constructs its message_order.
    return sampleLoop(count, [&] { newOrderSingleWithParties50SP2(); });
}

long testSerializeNewOrderSingleWithParties50SP2(int count)
{
    FIX50SP2::NewOrderSingle message = newOrderSingleWithParties50SP2();

    count = count - 1;

    return sampleLoop(count, [&] { sink(message.toString()); });
}

long testDeserializeNewOrderSingleWithParties50SP2(int count)
{
    FIX50SP2::NewOrderSingle message = newOrderSingleWithParties50SP2();
    std::string string = message.toString();

    count = count - 1;

    return sampleLoop(
        count, [&] { message.setString(string, DONT_VALIDATE, s_fixtDictionary.get(), s_fix50sp2Dictionary.get()); });
}

long testDeserializeAndValidateNewOrderSingleWithParties50SP2(int count)
{
    FIX50SP2::NewOrderSingle message = newOrderSingleWithParties50SP2();
    std::string string = message.toString();

    count = count - 1;

    return sampleLoop(count,
                      [&] { message.setString(string, VALIDATE, s_fixtDictionary.get(), s_fix50sp2Dictionary.get()); });
}

long testSendOnSocket(int count, short port)
{
    std::stringstream stream;
    stream << "[DEFAULT]" << std::endl
           << "SocketConnectHost=localhost" << std::endl
           << "SocketConnectPort=" << (unsigned short)port << std::endl
           << "SocketAcceptPort=" << (unsigned short)port << std::endl
           << "SocketReuseAddress=Y"
           << std::endl
           // Non-stop: a daily session resets at 00:00 UTC, dropping the message in hand (see STALL_SECONDS).
           << "NonStopSession=Y" << std::endl
           << "UseDataDictionary=N" << std::endl
           << "BeginString=FIX.4.2" << std::endl
           << "PersistMessages=N"
           << std::endl
           // These send every message before waiting for any: a streaming throughput benchmark, which
           // Nagle's algorithm helps by packing a burst into few segments. Pinned to N so the figure
           // stays comparable across releases; SocketNodelay defaults to Y since #150, and the
           // one-at-a-time round trip below measures what that is for.
           << "SocketNodelay=N" << std::endl
           << "[SESSION]" << std::endl
           << "ConnectionType=acceptor" << std::endl
           << "SenderCompID=SERVER" << std::endl
           << "TargetCompID=CLIENT" << std::endl
           << "[SESSION]" << std::endl
           << "ConnectionType=initiator" << std::endl
           << "SenderCompID=CLIENT" << std::endl
           << "TargetCompID=SERVER" << std::endl
           << "HeartBtInt=30" << std::endl;

    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);

    FIX::SessionID sessionID("FIX.4.2", "CLIENT", "SERVER");

    TestApplication application;
    FIX::MemoryStoreFactory factory;
    FIX::SessionSettings settings(stream);
    FIX::ScreenLogFactory logFactory(settings);

    FIX::SocketAcceptor acceptor(application, factory, settings);
    acceptor.start();

    FIX::SocketInitiator initiator(application, factory, settings);
    initiator.start();

    waitForLogon(sessionID, initiator, acceptor);

    application.expect(count);
    long start = GetTickCount();

    for (int i = 0; i <= count; ++i)
    {
        FIX::Session::sendToTarget(message, sessionID);
    }

    const bool arrived = waitForMessages(application, count);
    long ticks = application.doneAt() - start;

    initiator.stop();
    acceptor.stop();

    if (!arrived)
    {
        throw std::runtime_error(stalled(application.getCount(), count));
    }
    return ticks;
}

long testSendOnThreadedSocket(int count, short port)
{
    std::stringstream stream;
    stream << "[DEFAULT]" << std::endl
           << "SocketConnectHost=localhost" << std::endl
           << "SocketConnectPort=" << (unsigned short)port << std::endl
           << "SocketAcceptPort=" << (unsigned short)port << std::endl
           << "SocketReuseAddress=Y"
           << std::endl
           // Non-stop: a daily session resets at 00:00 UTC, dropping the message in hand (see STALL_SECONDS).
           << "NonStopSession=Y" << std::endl
           << "UseDataDictionary=N" << std::endl
           << "BeginString=FIX.4.2" << std::endl
           << "PersistMessages=N"
           << std::endl
           // These send every message before waiting for any: a streaming throughput benchmark, which
           // Nagle's algorithm helps by packing a burst into few segments. Pinned to N so the figure
           // stays comparable across releases; SocketNodelay defaults to Y since #150, and the
           // one-at-a-time round trip below measures what that is for.
           << "SocketNodelay=N" << std::endl
           << "[SESSION]" << std::endl
           << "ConnectionType=acceptor" << std::endl
           << "SenderCompID=SERVER" << std::endl
           << "TargetCompID=CLIENT" << std::endl
           << "[SESSION]" << std::endl
           << "ConnectionType=initiator" << std::endl
           << "SenderCompID=CLIENT" << std::endl
           << "TargetCompID=SERVER" << std::endl
           << "HeartBtInt=30" << std::endl;

    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);

    FIX::SessionID sessionID("FIX.4.2", "CLIENT", "SERVER");

    TestApplication application;
    FIX::MemoryStoreFactory factory;
    FIX::SessionSettings settings(stream);

    FIX::ThreadedSocketAcceptor acceptor(application, factory, settings);
    acceptor.start();

    FIX::ThreadedSocketInitiator initiator(application, factory, settings);
    initiator.start();

    waitForLogon(sessionID, initiator, acceptor);

    application.expect(count);
    long start = GetTickCount();

    for (int i = 0; i <= count; ++i)
    {
        FIX::Session::sendToTarget(message, sessionID);
    }

    const bool arrived = waitForMessages(application, count);
    long ticks = application.doneAt() - start;

    initiator.stop();
    acceptor.stop();

    if (!arrived)
    {
        throw std::runtime_error(stalled(application.getCount(), count));
    }
    return ticks;
}

// One NewOrderSingle in flight at a time: send it, wait for the server's echo, send the next. This is the
// latency a single order sees end to end, with SocketNodelay at its default, Y. The client sends through
// a cached Session*, as README's low-latency notes advise.
template <typename Acceptor, typename Initiator> long testRoundTrip(int count, short port, bool busyPoll)
{
    std::stringstream stream;
    stream << "[DEFAULT]" << std::endl
           << "SocketConnectHost=localhost" << std::endl
           << "SocketConnectPort=" << (unsigned short)port << std::endl
           << "SocketAcceptPort=" << (unsigned short)port << std::endl
           << "SocketReuseAddress=Y" << std::endl
           << "SocketBusyPoll=" << (busyPoll ? "Y" : "N")
           << std::endl
           // Non-stop: a daily session resets at 00:00 UTC, dropping the message in hand (see STALL_SECONDS).
           << "NonStopSession=Y" << std::endl
           << "UseDataDictionary=N" << std::endl
           << "BeginString=FIX.4.2" << std::endl
           << "PersistMessages=N" << std::endl
           << "[SESSION]" << std::endl
           << "ConnectionType=acceptor" << std::endl
           << "SenderCompID=SERVER" << std::endl
           << "TargetCompID=CLIENT" << std::endl
           << "[SESSION]" << std::endl
           << "ConnectionType=initiator" << std::endl
           << "SenderCompID=CLIENT" << std::endl
           << "TargetCompID=SERVER" << std::endl
           << "HeartBtInt=30" << std::endl;

    FIX::ClOrdID clOrdID("ORDERID");
    FIX::HandlInst handlInst('1');
    FIX::Symbol symbol("LNUX");
    FIX::Side side(FIX::Side_BUY);
    FIX::TransactTime transactTime = FIX::TransactTime::now();
    FIX::OrdType ordType(FIX::OrdType_MARKET);
    FIX42::NewOrderSingle message(clOrdID, handlInst, symbol, side, transactTime, ordType);

    EchoApplication application;
    FIX::MemoryStoreFactory factory;
    FIX::SessionSettings settings(stream);

    Acceptor acceptor(application, factory, settings);
    acceptor.start();
    Initiator initiator(application, factory, settings);
    initiator.start();

    FIX::Session &client = waitForLogon(FIX::SessionID("FIX.4.2", "CLIENT", "SERVER"), initiator, acceptor);

    long expected = application.echoes();
    bool lost = false;
    const long ticks = sampleLoop(count,
                                  [&]
                                  {
                                      if (lost)
                                      {
                                          return;
                                      }
                                      client.send(message);
                                      ++expected;
                                      lost = !waitForEcho(application, expected);
                                  });

    initiator.stop();
    acceptor.stop();
    if (lost)
    {
        throw std::runtime_error(stalled(application.echoes(), count + 1));
    }
    return ticks;
}
