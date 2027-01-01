#!/usr/bin/env python3
"""Compares pt runs of two builds and fails on a regression (#93).

    ptcompare.py BASE1 HEAD1 BASE2 HEAD2 [BASE3 HEAD3 ...]

Each argument is one pt run's output. The two builds are run alternately --
base, head, base, head -- so that drift in the machine's load lands on both
sides. Two pairs of runs that agree decide a benchmark: it regressed if the
head's median was slower than the base's by more than THRESHOLD in both, and
did not if it was in neither. So one disturbed run neither fails the comparison
nor hides a regression: where the first two pairs disagree, a third decides
(#406), and the exit status 3 asks for it. Benchmarks faster than MIN_US are
reported but never fail it: at a few nanoseconds per operation the run-to-run
variation on this runner reaches 10%, more than any regression worth gating on.

A benchmark for which all runs give its cost in cycles is judged by that, the
others by time. The processor's clock drops as other cores are busy, and one
build's runs can so take 15% longer than the other's for the same work, in as
many cycles (#318).

The benchmarks of whole sessions have no such figure, only the number of CPUs
that other programs kept busy meanwhile. A pair of runs counts for one of them
only if that stayed under QUIET in both.

When the pairs disagree by more than NOISE on more than NOISY_SHARE of the
benchmarks, the machine was too busy for any verdict, and the run is reported
inconclusive -- still a failure, but one that asks for a re-run on a quiet
machine rather than for a fix (#115).
"""

import re
import sys

THRESHOLD = 0.10
MIN_US = 0.2
NOISE = 0.25
NOISY_SHARE = 0.25
QUIET = 0.5


def medians(path):
    """What each benchmark took: its median time in us, its cycles, and the CPUs others kept busy, if pt gives them."""
    result, name = {}, None
    with open(path) as f:
        for line in f:
            if line.strip() and not line.startswith((' ', 'TSC')):
                name = line.strip()
            match = re.search(r'median ([0-9.]+) us', line)
            if match and name:
                cycles = re.search(r'cycles ([0-9.]+)', line)
                others = re.search(r'others ([0-9.]+)', line)
                result[name] = {'time': float(match.group(1)), 'cycles': cycles and float(cycles.group(1)),
                                'others': float(others.group(1)) if others else 0.0}
    return result


def main(argv):
    if len(argv) < 5 or len(argv) % 2 == 0:
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        return 2
    runs = [medians(path) for path in argv[1:]]
    if not all(runs):
        print('FAILED: a pt run printed no benchmarks', file=sys.stderr)
        return 1
    pairs = list(zip(runs[::2], runs[1::2]))

    regressions, undecided = [], []
    noisy = compared = 0
    titles = ' '.join(f'pair {number}'.rjust(7) for number in range(1, len(pairs) + 1))
    print(f"{'benchmark':72} {'base us':>9} {'head us':>9} {titles}  judged by")
    for name in runs[0]:
        if not all(name in run for run in runs):
            print(f'{name[:72]:72} only in one build')
            continue
        by = 'cycles' if all(run[name]['cycles'] for run in runs) else 'time'
        # Per pair: how much slower the head was, and whether that counts.
        slower = [head[name][by] / base[name][by] - 1 for base, head in pairs]
        counts = [by == 'cycles' or max(base[name]['others'], head[name]['others']) < QUIET for base, head in pairs]
        compared += 1
        if max(slower) - min(slower) > NOISE:
            noisy += 1
        base_us = min(base[name]['time'] for base, _ in pairs)
        head_us = min(head[name]['time'] for _, head in pairs)
        flag = ''
        if base_us >= MIN_US:
            votes = [ratio > THRESHOLD for ratio, count in zip(slower, counts) if count]
            if votes.count(True) >= 2:
                flag = '  REGRESSION'
                regressions.append(name)
            elif votes.count(False) < 2:
                flag = '  undecided' if all(counts) else '  undecided: other programs ran'
                undecided.append(name)
        ratios = ' '.join(f'{ratio:+7.1%}' for ratio in slower)
        print(f'{name[:72]:72} {base_us:9.4f} {head_us:9.4f} {ratios}  {by}{flag}')

    if compared and noisy > NOISY_SHARE * compared:
        print(f'INCONCLUSIVE: the pairs disagree by more than {NOISE:.0%} on {noisy} of {compared} benchmarks; '
              'the machine was too busy to judge -- re-run when it is quiet')
        return 1
    if regressions:
        print(f'FAILED: {len(regressions)} benchmark(s) slower by more than {THRESHOLD:.0%} in two pairs')
        return 1
    if undecided:
        print(f'{len(undecided)} benchmark(s) need another pair of runs')
        return 3
    print(f'No benchmark of {MIN_US} us or more is slower by more than {THRESHOLD:.0%} in two pairs')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
