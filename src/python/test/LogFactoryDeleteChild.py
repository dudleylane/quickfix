# Run by LogFactoryDeleteTestCase in a process of its own. Since #205 the binding keeps each Log a script LogFactory
# creates and hands destroy the create object, but the C++ director behind that proxy was disowned at create and
# nothing deleted it -- the Log leaked after destroy (#213). The fix gives the proxy back the ownership create took,
# on the release that drops the keep, so collecting it deletes the director.
#
# Modes:
#   thisown_distinct  : a factory returning a NEW Log per create records log.thisown inside destroy. Every destroy is
#                       the last release for its Log, so the fix re-owns each -> all True (unfixed: all False).
#   thisown_shared    : one Log for every create; only the LAST destroy drops the keep, so only it re-owns -> the
#                       recorded thisown is False... False, True (unfixed: all False).
#   thisown_delegating: a factory that forwards to an inner C++ ScreenLogFactory returns a borrowed Log it never owned;
#                       the fix must NOT re-own it (swig_release_ownership gives 0) -> all False, and no double free
#                       (this is the mode the ASan leg guards).
#   heap_distinct     : construct/destruct many acceptors with a distinct-Log factory; mallinfo2 in-use bytes must not
#                       grow (unfixed: ~430 B per transport, three Logs). Under ASan mallinfo2 does not see the
#                       allocator -> ~0.
#   heap_shared       : the same with one shared Log (the ownership record is per address and written on every
#                       create, so this is where a wrong fix leaks silently).
import ctypes
import gc
import sys

import quickfix as fix

gc.disable()


class App(fix.Application):
    def onCreate(self, sessionID): pass
    def onLogon(self, sessionID): pass
    def onLogout(self, sessionID): pass
    def toAdmin(self, message, sessionID): pass
    def fromAdmin(self, message, sessionID): pass
    def toApp(self, message, sessionID): pass
    def fromApp(self, message, sessionID): pass


class QuietLog(fix.Log):
    def clear(self): pass
    def backup(self): pass
    def onIncoming(self, text): pass
    def onOutgoing(self, text): pass
    def onEvent(self, text): pass


class DistinctLogFactory(fix.LogFactory):
    # A new Log per create, kept nowhere by the script.
    def __init__(self):
        super().__init__()
        self.thisowns = []

    def create(self, *args):
        return QuietLog()

    def destroy(self, log):
        self.thisowns.append(bool(log.thisown))


class SharedLogFactory(fix.LogFactory):
    # One Log for every create.
    def __init__(self):
        super().__init__()
        self.log = QuietLog()
        self.thisowns = []

    def create(self, *args):
        return self.log

    def destroy(self, log):
        self.thisowns.append(bool(log.thisown))


class DelegatingLogFactory(fix.LogFactory):
    # Forwards to an inner C++ ScreenLogFactory: the Log it returns is owned by that factory, not by this proxy.
    def __init__(self):
        super().__init__()
        self.inner = fix.ScreenLogFactory(False, False, False)
        self.thisowns = []

    def create(self, *args):
        return self.inner.create(*args)

    def destroy(self, log):
        self.thisowns.append(bool(log.thisown))
        self.inner.destroy(log)


class Mallinfo2(ctypes.Structure):
    _fields_ = [(name, ctypes.c_size_t) for name in (
        'arena', 'ordblks', 'smblks', 'hblks', 'hblkhd', 'usmblks', 'fsmblks', 'uordblks', 'fordblks', 'keepcost')]


_libc = ctypes.CDLL(None)
_libc.mallinfo2.restype = Mallinfo2


def in_use():
    return _libc.mallinfo2().uordblks


def settings(sessions):
    result = fix.SessionSettings()
    body = '[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nConnectionType=acceptor\nSocketAcceptPort=65432\n'
    for sender, target in sessions:
        body += f'[SESSION]\nBeginString=FIX.4.2\nSenderCompID={sender}\nTargetCompID={target}\n'
    result.setFromString(body)
    return result


def build(factory, sessions):
    return fix.SocketAcceptor(App(), fix.MemoryStoreFactory(), settings(sessions), factory)


def report_thisown(factory):
    print(f'destroys={len(factory.thisowns)}', flush=True)
    print('thisown_values=' + ','.join('True' if v else 'False' for v in factory.thisowns), flush=True)
    print('survived=true', flush=True)


SESSIONS = [('ACC1', 'CLI1'), ('ACC2', 'CLI2')]        # 2 sessions -> global log + 2 session logs = 3 creates

mode = sys.argv[1]
print(f'module={fix.__file__}', flush=True)

if mode in ('thisown_distinct', 'thisown_shared', 'thisown_delegating'):
    factory = {'thisown_distinct': DistinctLogFactory,
               'thisown_shared': SharedLogFactory,
               'thisown_delegating': DelegatingLogFactory}[mode]()
    acceptor = build(factory, SESSIONS)
    del acceptor
    for _ in range(5):
        gc.collect()
    report_thisown(factory)

elif mode in ('heap_distinct', 'heap_shared'):
    cycles = int(sys.argv[2]) if len(sys.argv) > 2 else 2000
    make = (lambda: DistinctLogFactory()) if mode == 'heap_distinct' else (lambda: SharedLogFactory())
    for _ in range(50):                                 # warm the allocator
        acceptor = build(make(), SESSIONS)
        del acceptor
        gc.collect()
    before = in_use()
    for _ in range(cycles):
        acceptor = build(make(), SESSIONS)
        del acceptor
        gc.collect()
    after = in_use()
    print(f'cycles={cycles}', flush=True)
    print(f'heap_delta={after - before}', flush=True)
    print(f'per_cycle={(after - before) / cycles:.1f}', flush=True)
    print('survived=true', flush=True)

else:
    print(f'error=unknown mode {mode}', flush=True)
    sys.exit(2)
