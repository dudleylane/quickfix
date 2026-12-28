#!/usr/bin/env python3
"""Compares pt runs of two builds and fails on a regression (#93).

    ptcompare.py BASE1 HEAD1 BASE2 HEAD2

Each argument is one pt run's output. The two builds are run alternately --
base, head, base, head -- so that drift in the machine's load lands on both
sides. A benchmark regresses when the head's median is slower than the base's
by more than THRESHOLD in both pairs, which keeps one disturbed run from
failing the comparison. Benchmarks faster than MIN_US are reported but never
fail it: at a few nanoseconds per operation the run-to-run variation on this
runner reaches 10%, more than any regression worth gating on.

A benchmark for which all four runs give its cost in cycles is judged by that,
the others by time. The processor's clock drops as other cores are busy, and
one build's runs can so take 15% longer than the other's for the same work, in
as many cycles (#318).

The benchmarks of whole sessions have no such figure, only the number of CPUs
that other programs kept busy meanwhile. A pair of runs counts for one of them
only if that stayed under QUIET in both. Without a pair that counts and shows
it no slower, or two that count, it is not judged, and the comparison is
inconclusive at best.

When the two pairs disagree by more than NOISE on more than NOISY_SHARE of
the benchmarks, the machine was too busy for either verdict, and the run is
reported inconclusive -- still a failure, but one that asks for a re-run on a
quiet machine rather than for a fix (#115).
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
    if len(argv) != 5:
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        return 2
    base1, head1, base2, head2 = (medians(p) for p in argv[1:])
    if not base1 or not head1:
        print('FAILED: a pt run printed no benchmarks', file=sys.stderr)
        return 1

    regressions, unjudged = [], []
    noisy = compared = 0
    print(f"{'benchmark':72} {'base us':>9} {'head us':>9} {'pair 1':>7} {'pair 2':>7}  judged by")
    for name, b1 in base1.items():
        if name not in head1 or name not in base2 or name not in head2:
            print(f'{name[:72]:72} only in one build')
            continue
        h1, b2, h2 = head1[name], base2[name], head2[name]
        by = 'cycles' if all(run['cycles'] for run in (b1, h1, b2, h2)) else 'time'
        # Per pair: how much slower the head was, and whether that counts.
        pairs = [(h[by] / b[by] - 1, by == 'cycles' or max(b['others'], h['others']) < QUIET)
                 for b, h in ((b1, h1), (b2, h2))]
        d1, d2 = pairs[0][0], pairs[1][0]
        compared += 1
        if abs(d1 - d2) > NOISE:
            noisy += 1
        base = min(b1['time'], b2['time'])
        head = min(h1['time'], h2['time'])
        flag = ''
        if base >= MIN_US and all(slower > THRESHOLD or not counts for slower, counts in pairs):
            if all(counts for _, counts in pairs):
                flag = '  REGRESSION'
                regressions.append(name)
            else:
                flag = '  not judged: other programs ran'
                unjudged.append(name)
        print(f'{name[:72]:72} {base:9.4f} {head:9.4f} {d1:+7.1%} {d2:+7.1%}  {by}{flag}')

    if compared and noisy > NOISY_SHARE * compared:
        print(f'INCONCLUSIVE: the two pairs disagree by more than {NOISE:.0%} on {noisy} of {compared} '
              'benchmarks; the machine was too busy to judge -- re-run when it is quiet')
        return 1
    if regressions:
        print(f'FAILED: {len(regressions)} benchmark(s) slower by more than {THRESHOLD:.0%} in both pairs')
        return 1
    if unjudged:
        print(f'INCONCLUSIVE: {len(unjudged)} benchmark(s) of whole sessions shared the machine with other programs, '
              f'which kept {QUIET} CPUs or more busy -- re-run when it is quiet')
        return 1
    print(f'No benchmark of {MIN_US} us or more is slower by more than {THRESHOLD:.0%} in both pairs')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
