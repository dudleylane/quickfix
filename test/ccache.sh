#!/bin/bash

# Keeps what one CI run compiled for the runs after it (#389). Every run configures and builds all of its trees from
# nothing, but most of the files in them are as they were in the run before. Through ccache a compile takes the earlier
# result if its preprocessed text, its flags and its compiler are the same.
#
#   test/ccache.sh env >> "$GITHUB_ENV"   # before a job's first configure
#   test/ccache.sh report                 # after its last build: the job's hits, and the cache's size
#
# A machine without ccache compiles everything. To empty the cache: CCACHE_DIR=~/.cache/quickfix-ci/ccache ccache -C

set -eu

case ${1:-} in
env)
    ccache=$(command -v ccache) || {
        echo "no ccache here: every file is compiled" >&2
        exit 0
    }
    # CMake reads the first two when it configures a new tree. make_ruby.sh wants a compiler of one word: a link with
    # the compiler's name, for which ccache looks the compiler up on PATH.
    mkdir -p "$RUNNER_TEMP/launcher"
    ln -sf "$ccache" "$RUNNER_TEMP/launcher/${CXX##*/}"
    echo "CMAKE_C_COMPILER_LAUNCHER=$ccache"
    echo "CMAKE_CXX_COMPILER_LAUNCHER=$ccache"
    echo "LAUNCHED_CXX=$RUNNER_TEMP/launcher/${CXX##*/}"
    echo "CCACHE_DIR=$HOME/.cache/quickfix-ci/ccache"
    echo "CCACHE_MAXSIZE=5G"
    echo "CCACHE_STATSLOG=$RUNNER_TEMP/ccache.log"
    # The four runners share the cache, and the workspace of each is another folder. So a path in the workspace counts
    # as a relative one, and the folder that -g writes into the debug information doesn't count: a sanitizer's report
    # can name another runner's folder.
    echo "CCACHE_BASEDIR=$GITHUB_WORKSPACE"
    echo "CCACHE_NOHASHDIR=1"
    # The preprocessed text decides. ccache's direct mode is faster, but it only compares the headers that were read
    # last time: it misses a new one that is found earlier, and a __has_include with another answer, as Utility.h's.
    echo "CCACHE_NODIRECT=1"
    case ${GITHUB_EVENT_NAME:-} in
    pull_request)
        # A push to master never uses what a pull request from another repository compiled. Whoever has a branch in this
        # one can push, too, and the push after the merge needs just what was compiled for it (#397).
        [ "${PULL_REQUEST_FROM:-}" = "$GITHUB_REPOSITORY" ] || echo "CCACHE_READONLY=1"
        ;;
    workflow_dispatch) echo "CCACHE_RECACHE=1" ;; # a run started by hand compiles everything again
    esac
    ;;
report)
    [ -n "${CCACHE_STATSLOG:-}" ] || exit 0
    ccache --show-log-stats
    ccache --show-stats | grep -i 'cache size'
    ;;
*)
    echo "usage: $0 env|report" >&2
    exit 2
    ;;
esac
