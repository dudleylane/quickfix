#!/bin/sh

# Compares this tree's pt with the base commit's and fails on a regression
# (#93). Run from test/ after a Release build, so that ./pt is this tree's:
#
#   ./ptgate.sh <base commit> [count]
#
# The base is built in a temporary worktree, Release, into its own output
# directory. The two are then run alternately -- base, head, base, head --
# pinned to three cores, each run starting once the load has settled or after
# five minutes regardless, and ptcompare.py judges the runs: two pairs of them,
# and more only if it asks for another. Three cores, not two: pt's busy-polled
# round trip spins three threads, and skips itself with fewer CPUs (#175).

BASE=$1
COUNT=${2:-500000}
if [ -z "$BASE" ]; then
    echo "usage: $0 <base commit> [count]"
    exit 2
fi

if ! git rev-parse --verify --quiet "$BASE^{commit}" >/dev/null; then
    echo "FAILED: $BASE is not a commit"
    exit 2
fi

TEST=$(pwd)

# Nothing to compare when pt is built from the same sources on both sides: under
# a busy machine the runs then only measure noise (#115). The sources are what pt
# is built from and reads (#192): the library (src/C++ less src/C++/test, which
# only ut is built from), pt's target and its option parsing, the CMake files and
# the template configure writes config.h from, and the spec files it loads.
if git -C "$TEST" diff --quiet "$BASE" HEAD -- ../src/C++ ':(exclude)../src/C++/test' ../src/pt.cpp \
    ../src/getopt.c ../src/getopt-repl.h ../src/CMakeLists.txt ../CMakeLists.txt ../cmake ../cmake_config.h.in \
    ../spec; then
    echo "pt's sources are the same at $BASE and HEAD; nothing to compare"
    exit 0
fi
# A run the runner kills never reaches its EXIT trap, and left its worktree behind (#189). Under RUNNER_TEMP, which
# the runner empties at the start and end of every job, nothing outlives the job; prune then drops the worktree's
# registration, whose directory is gone.
WORK=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/ptgate.XXXXXX") || {
    echo "FAILED: could not make a working directory"
    exit 1
}
trap 'git -C "$TEST" worktree remove --force "$WORK/base" 2>/dev/null; rm -rf "$WORK"' EXIT

git -C "$TEST" worktree prune
git -C "$TEST" worktree add --detach "$WORK/base" "$BASE" >/dev/null || {
    echo "FAILED: could not add a worktree at $BASE"
    exit 1
}
cmake -S "$WORK/base" -B "$WORK/base/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DHAVE_SSL=ON \
    -DQUICKFIX_TESTS=OFF -DQUICKFIX_LIB_OUTPUT_DIR="$WORK/base/out" >/dev/null || {
    echo "FAILED: could not configure $BASE"
    exit 1
}
# Quiet unless it fails: Ninja reports a failed compile on stdout, not stderr (#178). Through CI's compiler cache
# (ccache.sh), the base's paths count as relative to its own worktree, whose name is another one in each run.
CCACHE_BASEDIR="$WORK/base" cmake --build "$WORK/base/build" --target pt -j"$(nproc)" > "$WORK/base-build.txt" 2>&1 || {
    cat "$WORK/base-build.txt"
    echo "FAILED: could not build pt at $BASE"
    exit 1
}

settle()
{
    waited=0
    while [ "$(awk '{ print ($1 < 2.0) }' /proc/loadavg)" != 1 ] && [ "$waited" -lt 300 ]; do
        sleep 10
        waited=$((waited + 10))
    done
}

# Each pt runs from its own tree's test/, where its ../spec is.
run()
{
    settle
    echo "$1 run $2, load $(cut -d' ' -f1 /proc/loadavg)"
    (cd "$3" && taskset -c 1,2,3 "$4" -p "$5" -c "$COUNT") > "$WORK/$1-$2.txt" 2>&1 || {
        cat "$WORK/$1-$2.txt"
        echo "FAILED: the $1 pt exited non-zero"
        exit 1
    }
}

# ptcompare.py's status 3 asks for another pair: a third where the first two
# disagree about a benchmark, or more where other programs ran beside those of
# whole sessions. Five pairs take about as long as two did before #406.
PAIRS=5
set --
pair=1
status=3
while [ "$status" = 3 ] && [ "$pair" -le "$PAIRS" ]; do
    run base "$pair" "$WORK/base/test" "$WORK/base/out/pt" 54323
    run head "$pair" "$TEST" "$TEST/pt" 54324
    set -- "$@" "$WORK/base-$pair.txt" "$WORK/head-$pair.txt"
    if [ "$pair" -gt 1 ]; then
        python3 "$TEST/ptcompare.py" "$@"
        status=$?
    fi
    pair=$((pair + 1))
done
if [ "$status" = 3 ]; then
    echo "INCONCLUSIVE: other programs ran beside too many of the $PAIRS pairs -- re-run when the machine is quiet"
    status=1
fi
exit "$status"
