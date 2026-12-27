#!/bin/bash
# Runs a CI job's suites side by side, each in a lane of its own (#297).
#
#   test/lanes.sh <lane>...
#
# The job's builds come first, in its own steps, one after another: every configure rewrites the tracked
# src/C++/config.h and include/quickfix/config.h, so none may run beside anything else. The suites then mostly wait --
# on timers, heartbeats, reconnect intervals and the acceptance harness -- rather than compute, so side by side they
# take about as long as the longest of them, where one after another they took the sum.
#
# Each lane runs in the background under a time limit of its own, with its output going to a log of its own. As each
# lane ends, its log is printed in a group with its status and time, and a lane that failed or ran out of time is
# named in an error annotation. A lane written a+b+c runs those parts one after another, each even after an earlier
# one failed: the runs that share test/'s files go in one lane, since runat.sh regenerates cfg/at.cfg and the
# acceptance and client runs write test/store and test/log. Exits 1 if any lane failed. The parts:
#
#   ut, ut-nossl, ut-tbb    ut from lib/, build-nossl/out/ or build-tbb/out/
#   database                ut with the database backends (build-db/out/), against the host's servers
#   ruby, python, java      the bindings' suites
#   bindings-asan           the three suites, the ASan runtime preloaded into their interpreters
#   acceptance              the acceptance suite on the reactor transport
#   acceptance-threaded     the acceptance suite on the threaded transport
#   clients                 the client definitions, on both transports
#   bindings-acceptance     a subset of the acceptance suite through the Python and Ruby bindings
#   examples                the example applications
#
# Every part but the database runs through isolate.sh, in network and PID namespaces of its own, so the fixed ports
# and runat.sh's killall are its own. isolate.sh does not separate files: /tmp, RUNNER_TEMP and the checkout are
# shared, which is why each ut runs from a directory of its own. RUNNER_TEMP, CI's or any directory, holds the logs,
# those directories and ut's reports; its lanes/ must not exist yet.
#
#   test/lanes.sh --part <part>     runs one part in the foreground, as each lane does
set -u
self=$(realpath "$0")
root=$(cd "$(dirname "$self")/.." && pwd)
# A little over twice the longest lane so far (18.2 minutes, #302), and short enough that every job's builds, run
# beside QuantLib's CI, plus this stay under the job's limit: a lane that hangs is named here, not cancelled with
# the job.
limit_minutes=40
parts="ut ut-nossl ut-tbb database ruby python java bindings-asan acceptance acceptance-threaded clients
bindings-acceptance examples"

# ut from a directory of its own, with a copy of test/cfg that the lanes' start made. ut writes log/ and store/ where
# it runs, some of it under FIX.4.2-TW-ISLD, which the client definitions use too and remove. Its console report
# goes to a file as well: ut exits 0 when a test skips, and noskips.py fails the part unless the totals there say
# every test passed.
ut_in() { # part binary report [isolated]
    local wrap=()
    if [ "${4:-}" = isolated ]; then
        wrap=("$root/test/isolate.sh")
    fi
    cd "$RUNNER_TEMP/lanes/$1/test"
    "${wrap[@]}" "$2" --quickfix-config-file cfg/ut.cfg --quickfix-spec-path "$root/spec" \
        -r console -r "console::out=$RUNNER_TEMP/$3"
    "$root/test/noskips.py" "$RUNNER_TEMP/$3"
}

run_part() {
    case $1 in
    ut)
        ut_in ut "$root/lib/ut" ut.txt isolated
        ;;
    ut-nossl)
        ut_in ut-nossl "$root/build-nossl/out/ut" ut-nossl.txt isolated
        ;;
    ut-tbb)
        ut_in ut-tbb "$root/build-tbb/out/ut" ut-tbb.txt isolated
        ;;
    database)
        # The stores and logs exercised, not just linked (#12, #82): the PostgreSQL cases and, through psqlODBC, the
        # ODBC ones against the runner's server; the MySQL store and log against a MySQL 8.4 container
        # test/mysqlserver.sh starts. Not in isolate.sh, which would cut ut off from both servers. The machine's
        # database and the container have fixed names, and runs can overlap: one run at a time holds them, until this
        # part's process exits. The build is the workflow's, before the lanes.
        local lock="$HOME/.cache/quickfix-ci/database.lock"
        mkdir -p "${lock%/*}"
        exec 9> "$lock"
        flock 9
        # Fail on the missing server itself rather than on six test cases timing out against it.
        psql -h localhost -U quickfix -d quickfix -qtAc 'select 1' > /dev/null \
            || { echo "::error::cannot reach the quickfix database on localhost -- see CONTRIBUTING"; exit 1; }
        # Without the lock's descriptor: podman's conmon and pasta outlive this part, and would hold the lock until
        # the runner killed them at the job's end, so the workflow's stop step would skip a container it owns.
        test/mysqlserver.sh start 9>&- \
            || { echo "::error::could not start the MySQL server -- see CONTRIBUTING"; exit 1; }
        # Without HAVE_MYSQL these cases compile to nothing and ut still passes.
        (cd "$RUNNER_TEMP/lanes/database/test" && "$root/build-db/out/ut" --list-tests "*MySQL*" \
            --quickfix-config-file cfg/ut.cfg --quickfix-spec-path "$root/spec") \
            | grep -q MySQLLogTests \
            || { echo "::error::ut has no MySQL cases in this configuration"; exit 1; }
        ut_in database "$root/build-db/out/ut" ut-db.txt
        ;;
    ruby)
        # The suite runs on the module CMake built (-DHAVE_RUBY=ON, lib/ruby/), which test.sh puts first (#118),
        # through test.sh rather than an inline command: a script nothing runs rots, and this one had pointed at the
        # autotools .libs directory for years before #23. Needs rubygem-test-unit on the runner -- Ruby 3.3 no longer
        # bundles test/unit.
        cd src/ruby
        ../../test/isolate.sh ./test.sh
        ;;
    python)
        # Compiling and linking the wrapper proves it builds, not that it works: a %ignore that removes something
        # callers use, a typemap that marshals a field wrongly, a director that stops dispatching -- none of those is
        # a compile error. In both legs (#242): the Release leg tests the module an install ships, built at -O3
        # -DNDEBUG. Some of the binding's behaviour depends on how the compiler encodes exception handling, which
        # optimization changes -- #226's GIL guard, whose destructor runs while CPython's thread exit unwinds through
        # it -- so a Debug-only run cannot see a module that fails only optimized. test-python3.sh *prepends* lib/ to
        # LD_LIBRARY_PATH rather than assigning it -- the job env already points it at gcc-toolset-15's lib64, which
        # libdudleylane-quickfix.so needs at load time as well -- so each leg tests its own build. CI runs the script
        # rather than inline commands so that the documented way to run these tests cannot rot unnoticed again (#23).
        cd src/python
        ../../test/isolate.sh ./test-python3.sh
        ;;
    java)
        # The Java binding (#148): messages, fields and groups, settings, dictionaries and stores; logon and traffic
        # over all four transports through a Java Application; a Java LogFactory; the FIX exceptions a callback may
        # throw reaching the engine, and anything else ending the process (child JVMs); and inline arguments
        # surviving the GC under a running engine. test-java.sh runs the JVM with -Xcheck:jni and fails on any JNI
        # warning. Debug's lanes: HAVE_JAVA is ON there alone.
        cd src/java
        ../../test/isolate.sh ./test-java.sh
        ;;
    bindings-asan)
        # The bindings' own lifetime and threading code (the Ruby GVL handling, callback adapters and teardown;
        # Python's director mutex and argument keeping) was checked only by tests that happened to crash (#116). The
        # modules are built with the sanitizer flags; the interpreters are not, so the ASan runtime is preloaded into
        # them. Leak detection is off for them -- an interpreter keeps memory at exit by design -- and so is ASan's
        # alternate signal stack, which Ruby replaces with its own on every thread and ASan then fails to unmap at
        # thread exit. Everything else is reported, and their child processes inherit the settings.
        local asan
        asan=$(ldd lib/_quickfix.so | awk '/libasan/ {print $3}')
        export ASAN_OPTIONS=detect_leaks=0:use_sigaltstack=0
        export LD_LIBRARY_PATH="$root/lib:$LD_LIBRARY_PATH"
        # Each suite in its own loopback and process table, with the preload set inside so that isolate.sh's own
        # tools run without it.
        local isolated="$root/test/isolate.sh env LD_PRELOAD=$asan"
        (cd src/python && PYTHONPATH="$root/lib:$PWD" \
            $isolated python3 -m unittest discover -s test -p '*TestCase.py')
        (cd src/ruby && RUBYLIB="$root/lib/ruby:$PWD" $isolated ruby test/TestSuite.rb)
        # The Java binding (#148): HotSpot runs under the same preload and options, and the suite's child JVMs inherit
        # them; test-java.sh adds -Xcheck:jni. Leak detection stays off here too, and not only because the JVM keeps
        # memory: LeakSanitizer does not report even native objects a Java program deliberately never frees (100
        # Messages, tried), so on it would be a check that cannot fail.
        (cd src/java && $isolated ./test-java.sh)
        ;;
    acceptance)
        # The at-driven Ruby runner, about 7.5 minutes for the 478 definitions. Until 2026-11-22 it ran only on pull
        # requests and manual runs, which left most commits on master without it: changes land here as direct pushes.
        # Under the sanitizers, runat.sh fails if at exits non-zero -- a LeakSanitizer or ThreadSanitizer report (#84).
        cd test
        ./isolate.sh ./runat.sh 54321
        ;;
    acceptance-threaded)
        cd test
        ./isolate.sh ./runat.sh 54321 -t
        ;;
    clients)
        # The acceptance suite tests an acceptor. These test an initiator: the harness listens and at -i connects to
        # it, on both transports (#146). Seconds.
        cd test
        ./isolate.sh ./runat_client.sh 54331
        ./isolate.sh ./runat_client.sh 54332 -t
        ;;
    bindings-acceptance)
        # src/at.py and src/at.rb are at.cpp through each binding, and nothing ran them, so they had drifted (#127);
        # run through the bindings, the suite is also the strongest test the bindings get. A subset keeps it to a few
        # minutes: fix40 and fix41 back to back, then fix42 and FIXT 1.1 with FIX 5.0 SP2. Debug's lanes, where both
        # modules are built. at.rb loads make_ruby.sh's module, from src/ruby.
        cd test
        export LD_LIBRARY_PATH="$root/lib:$LD_LIBRARY_PATH"
        export PYTHONPATH="$root/lib:$root/src/python"
        DEFINITIONS="definitions/server/fix40/*.def definitions/server/fix41/*.def"
        export DEFINITIONS="$DEFINITIONS definitions/server/fix42/*.def definitions/server/fix50sp2/*.def"
        AT="python3 ../src/at.py" ./isolate.sh ./runat.sh 54321
        AT="ruby -I ../src/ruby ../src/at.rb" ./isolate.sh ./runat.sh 54321
        ;;
    examples)
        # Nothing ran the examples, and running them by hand before 4.0.0 found #100, #101 and #103 (#114). Each
        # acceptor example -- the executor in C++, over TLS on both transports, through Python and Ruby, and
        # ordermatch -- with tradeclient sending an order per FIX version it serves. Each case runs in a fresh copy of
        # bin/cfg. Debug's lanes, where both bindings are built.
        test/isolate.sh test/runexamples.sh
        ;;
    *)
        echo "no part named '$1'" >&2
        return 2
        ;;
    esac
}

elapsed() { # seconds
    printf '%d:%02d' $(($1 / 60)) $(($1 % 60))
}

# A part, in a process of its own: errexit at the top level, so the part's first failing command ends it, as a step's
# `bash -e` does. Not inside an if, || or &&, where bash ignores errexit throughout.
if [ "${1:-}" = --part ]; then
    set -eo pipefail
    cd "$root"
    run_part "$2"
    exit 0
fi

# A lane: its parts one after another, each even after an earlier one failed; it fails with the first failure.
if [ "${1:-}" = --lane ]; then
    IFS=+ read -ra lane_parts <<< "$2"
    status=0
    for part in "${lane_parts[@]}"; do
        begun=$SECONDS
        echo "=== $(date -u +%T) $part"
        "$self" --part "$part"
        part_status=$?
        echo "=== $(date -u +%T) $part: exit $part_status after $(elapsed $((SECONDS - begun)))"
        if [ "$status" -eq 0 ]; then
            status=$part_status
        fi
    done
    exit "$status"
fi

if [ $# -eq 0 ]; then
    echo "usage: $0 <lane>... (a lane is a part, or parts joined by +): $parts" >&2
    exit 2
fi
seen=" "
for lane in "$@"; do
    if [[ $seen == *" $lane "* ]]; then
        echo "::error::lanes.sh: lane '$lane' named twice"
        exit 2
    fi
    seen+="$lane "
    IFS=+ read -ra lane_parts <<< "$lane"
    for part in "${lane_parts[@]}"; do
        if ! [[ " ${parts//$'\n'/ } " == *" $part "* ]]; then
            echo "::error::lanes.sh: no part named '$part' in lane '$lane'"
            exit 2
        fi
    done
done
: "${RUNNER_TEMP:?names the directory for the logs and the working directories}"
# acceptance and pt run what these links point at: the build of the job's own lib/, never another tree's.
for link in ut at pt; do
    if [ -L "$root/test/$link" ]; then
        target=$(readlink -f "$root/test/$link")
        if [[ $target != "$root/lib/"* ]]; then
            echo "::error::test/$link points at $target, not into lib/"
            exit 1
        fi
    fi
done
mkdir "$RUNNER_TEMP/lanes" || exit 1
# Before any lane starts: the acceptance runs rewrite test/cfg as they go.
for lane in "$@"; do
    IFS=+ read -ra lane_parts <<< "$lane"
    for part in "${lane_parts[@]}"; do
        case $part in
        ut | ut-nossl | ut-tbb | database)
            mkdir -p "$RUNNER_TEMP/lanes/$part/test" && cp -r "$root/test/cfg" "$RUNNER_TEMP/lanes/$part/test/" || exit 1
            ;;
        esac
    done
done

declare -A lane_of began
# Stopped from outside -- a cancelled run, the step's limit -- or ending early: every lane still running is stopped
# too, and its log so far printed. timeout gives each lane a process group of its own, which this signals.
stop_lanes() {
    local status=$? pid tries
    trap - EXIT INT TERM
    if [ ${#lane_of[@]} -gt 0 ]; then
        echo "::error::the lanes were stopped before ${lane_of[*]} finished"
        for pid in "${!lane_of[@]}"; do
            kill -TERM -- "-$pid" 2> /dev/null
        done
        for tries in 1 2 3 4 5 6 7 8 9 10; do
            pid=
            for pid in "${!lane_of[@]}"; do
                kill -0 -- "-$pid" 2> /dev/null && break
                pid=
            done
            [ -z "$pid" ] && break
            sleep 0.5
        done
        for pid in "${!lane_of[@]}"; do
            kill -KILL -- "-$pid" 2> /dev/null
        done
        wait
        for pid in "${!lane_of[@]}"; do
            echo "::group::${lane_of[$pid]}: stopped after $(elapsed $((SECONDS - began[$pid])))"
            cat "$RUNNER_TEMP/lanes/${lane_of[$pid]}.log"
            echo "::endgroup::"
        done
        [ "$status" -eq 0 ] && status=1
    fi
    exit "$status"
}
# Ends what is left of a lane that ran out of time. timeout has sent its whole process group TERM, but waits only for
# the lane's own shell, which ends at once, so its -k never reaches a program that goes on, such as one whose shutdown
# hangs, or isolate.sh's unshare, which ignores TERM (#341). The group has until 30 seconds after the limit, as -k has
# it: the lanes began together, so those out of time wait together too.
end_group() { # pid of the lane's timeout, which leads the group
    while [ $((SECONDS - began[$1])) -lt $((limit_minutes * 60 + 30)) ]; do
        kill -0 -- "-$1" 2> /dev/null || return 0
        sleep 0.5
    done
    kill -KILL -- "-$1" 2> /dev/null
}
trap stop_lanes EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

echo "$(date -u +%T) $# lanes, at most $limit_minutes minutes each: $*"
for lane in "$@"; do
    timeout -k 30 $((limit_minutes * 60)) "$self" --lane "$lane" > "$RUNNER_TEMP/lanes/$lane.log" 2>&1 < /dev/null &
    lane_of[$!]=$lane
    began[$!]=$SECONDS
done

failed=()
summary=()
while [ ${#lane_of[@]} -gt 0 ]; do
    wait -n -p pid "${!lane_of[@]}"
    status=$?
    lane=${lane_of[$pid]}
    seconds=$((SECONDS - began[$pid]))
    took=$(elapsed "$seconds")
    # Out of time by the clock, not by the status: a part exits 124 or 137 much sooner when a limit of its own ended it
    # or something killed it (#341).
    if [ "$status" -eq 0 ]; then
        verdict=passed
    elif [ "$seconds" -ge $((limit_minutes * 60)) ]; then
        verdict="ran out of its $limit_minutes minutes"
        end_group "$pid"
    else
        verdict="failed, exit $status"
    fi
    unset "lane_of[$pid]"
    echo "::group::$lane: $verdict, $took"
    cat "$RUNNER_TEMP/lanes/$lane.log"
    echo "::endgroup::"
    if [ "$status" -ne 0 ]; then
        echo "::error::lane $lane $verdict"
        failed+=("$lane")
    fi
    summary+=("$(printf '%-50s %-40s %s' "$lane" "$verdict" "$took")")
done
echo "$(date -u +%T) all lanes ended:"
printf '  %s\n' "${summary[@]}"
[ ${#failed[@]} -eq 0 ]
