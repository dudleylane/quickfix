#ifndef FIX_QUICKFIX_VERSION_H
#define FIX_QUICKFIX_VERSION_H

#define QUICKFIX_FORK "dudleylane-quickfix"
#define QUICKFIX_FORK_URL "https://github.com/dudleylane/quickfix"
#define QUICKFIX_VERSION "0.0.0"

// The version as one number, the one to compare: 50000 is 5.0.0 and 50102 would be 5.1.2. Builds from
// before the releases were numbered from 1 have a higher number in QUICKFIX_VERSION, 23.0.0 for 5.0.0,
// but do not define this, so #if DUDLEYLANE_QUICKFIX_VERSION >= 50100 is false in them (#330).
#define DUDLEYLANE_QUICKFIX_VERSION 0

// Not a number: a comparison with it was written for the old ones and would go wrong with the new, so
// it does not compile.
#define QUICKFIX_VERSION_MAJOR "releases are numbered from 1 now: compare DUDLEYLANE_QUICKFIX_VERSION"

#endif
