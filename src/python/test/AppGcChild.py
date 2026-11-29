# Run by AppGcTestCase in a process of its own: a transport with a session LOGGED ON, then collected. ~Acceptor
# (reactor) runs onLogout for a session still logged on, up into the application; on master, when the cyclic GC
# frees the application proxy in the same pass, that onLogout reaches freed memory and the process crashes (#204).
# The Python binding gives Acceptor a PEP 442 finalizer (Acceptor.__del__, src/python/quickfix.i) that tears the
# transport down before tp_clear, via the internal non-refusing destroy, so onLogout reaches a live application and
# the transport is freed and unregistered with no leak. A crash -- which is what this was -- is a failure in the
# parent. Prints key=value lines. All acceptor modes drive the reactor with poll() and a raw silent peer.
#   drop_appcycle        app refers to its transport (a cycle the cyclic GC collects), logged on, dropped: the
#                        finalizer tears it down before tp_clear, so onLogout reaches a live app and it is collected
#   drop_nocycle         no app->transport ref, logged on, dropped: refcounting already tore this down cleanly on
#                        master; the finalizer now runs the destroy instead, once
#   stop_drop_nocycle    drop_nocycle but stop() first without polling (#203's deferred stop state)
#   drop_initiator       a logged-on SocketInitiator (peer acceptor kept alive) dropped: its destructor calls no
#                        onLogout, so it is not finalized, and its application is collected
#   incallback           an appcycle T_drop dropped and GC'd from inside a poll()-driven T_run's onLogon, where
#                        public close() would refuse (#207): the finalizer's internal destroy does not, so no crash
#   incallback_threaded  incallback, but T_run is a ThreadedSocketAcceptor, so the finalizer runs on an engine
#                        callback thread
#   exit_appcycle        an appcycle, logged on, left alive to the interpreter's exit (no drop, no explicit GC)
#   half_constructed     a transport whose construction fails, so __del__ runs on a proxy that never finished
import gc
import socket
import sys
import threading
import time
import weakref

import quickfix as fix

gc.disable()
events = []


class App(fix.Application):
    def onCreate(self, sessionID): pass
    def onLogon(self, sessionID):
        try: events.append('logon:' + sessionID.toString())
        except Exception: pass  # a callback firing after module globals are gone at interpreter exit
    def onLogout(self, sessionID):
        try: events.append('logout:' + sessionID.toString())
        except Exception: pass
    def toAdmin(self, message, sessionID): pass
    def fromAdmin(self, message, sessionID): pass
    def toApp(self, message, sessionID): pass
    def fromApp(self, message, sessionID): pass


def freePort():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


def acceptorSettings(port, sender='GC0', target='TV'):
    result = fix.SessionSettings()
    result.setFromString('[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n'
                         f'ConnectionType=acceptor\nSocketAcceptPort={port}\n'
                         f'[SESSION]\nBeginString=FIX.4.2\nSenderCompID={sender}\nTargetCompID={target}\n')
    return result


def initiatorSettings(port, sender='CL', target='SV'):
    result = fix.SessionSettings()
    result.setFromString('[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n'
                         f'ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort={port}\n'
                         'ReconnectInterval=1\n'
                         f'[SESSION]\nBeginString=FIX.4.2\nSenderCompID={sender}\nTargetCompID={target}\n')
    return result


def quiet():
    return fix.ScreenLogFactory(False, False, False)


def logonWire(sender, target, seq):
    message = fix.Message()
    header = message.getHeader()
    header.setField(fix.StringField(8, 'FIX.4.2'))
    header.setField(fix.StringField(35, 'A'))
    header.setField(fix.StringField(49, sender))
    header.setField(fix.StringField(56, target))
    header.setField(fix.IntField(34, seq))
    header.setField(fix.StringField(52, time.strftime('%Y%m%d-%H:%M:%S', time.gmtime())))
    message.setField(fix.IntField(98, 0))
    message.setField(fix.IntField(108, 30))
    return message.toString()


def rawLogon(port, poll=None, sender='TV', target='GC0'):
    sock = None
    for _ in range(30):
        try:
            sock = socket.create_connection(('127.0.0.1', port))
            break
        except ConnectionRefusedError:
            if poll:
                poll()
            time.sleep(0.05)
    assert sock, 'no listener'
    sock.sendall(logonWire(sender, target, 1).encode('latin-1'))
    return sock


def waitFor(tag, poll=None, deadline=10.0):
    end = time.time() + deadline
    while not any(event.startswith(tag) for event in events) and time.time() < end:
        if poll:
            poll()
        time.sleep(0.01)


def registered(sender='GC0', target='TV'):
    return fix.Session.lookupSession(fix.SessionID('FIX.4.2', sender, target)) is not None


mode = sys.argv[1]
print('module=%s' % fix.__file__, flush=True)
port = freePort()
weak = [None]
kept = []      # transports/sockets kept alive on purpose, torn down at the end so nothing finalizes at exit
reg_sender, reg_target = 'GC0', 'TV'


def makeAcceptor(cycle):
    app = App()
    acceptor = fix.SocketAcceptor(app, fix.MemoryStoreFactory(), acceptorSettings(port), quiet())
    if cycle:
        app.transport = acceptor
    acceptor.poll()
    sock = rawLogon(port, acceptor.poll)
    waitFor('logon:', acceptor.poll)
    weak[0] = weakref.ref(app)
    return acceptor, sock


def dropBuild():
    # An appcycle acceptor on `port`, a raw peer logged on; only the returned socket and `kept` persist, so the
    # app<->transport cycle itself is referenced by nothing once `holder` is released.
    app = App()
    acceptor = fix.SocketAcceptor(app, fix.MemoryStoreFactory(), acceptorSettings(port), quiet())
    app.transport = acceptor
    acceptor.poll()
    sock = rawLogon(port, acceptor.poll)
    waitFor('logon:', acceptor.poll)
    weak[0] = weakref.ref(app)
    return acceptor, sock


def runInCallback(threaded):
    # T_drop: appcycle, logged on, referenced only by holder. T_run: another acceptor whose onLogon drops holder
    # and forces the GC, so T_drop is collected while T_run's callback is on the stack and _inCallback() is true.
    holder = {}
    dacc, dsock = dropBuild()
    holder['drop'] = dacc
    kept.append(dsock)
    del dacc  # holder['drop'] is now the only lasting reference to T_drop's cycle, released inside T_run's onLogon
    port2 = freePort()
    done = threading.Event()

    class RunApp(App):
        def onLogon(self, sessionID):
            try: events.append('runlogon:' + sessionID.toString())
            except Exception: pass
            if not done.is_set():
                holder.clear()               # release the only reference to T_drop's cycle
                for _ in range(3):
                    gc.collect()             # collect T_drop here -> its finalizer runs inside this callback
                done.set()

    runApp = RunApp()
    cls = fix.ThreadedSocketAcceptor if threaded else fix.SocketAcceptor
    racc = cls(runApp, fix.MemoryStoreFactory(), acceptorSettings(port2, 'RUN', 'PEER'), quiet())
    kept.append(racc)
    if threaded:
        racc.start()
        rsock = rawLogon(port2, sender='PEER', target='RUN')
        done.wait(15)
    else:
        racc.poll()
        rsock = rawLogon(port2, racc.poll, sender='PEER', target='RUN')
        waitFor('runlogon:', racc.poll)
    kept.append(rsock)


if mode in ('drop_appcycle', 'exit_appcycle'):
    acceptor, sock = makeAcceptor(cycle=True)
    if mode == 'exit_appcycle':
        kept.append(acceptor)  # left alive (with its peer) to the interpreter's exit; not dropped here
        kept.append(sock)
    else:
        del acceptor, sock
elif mode == 'drop_nocycle':
    acceptor, sock = makeAcceptor(cycle=False)
    del acceptor, sock
elif mode == 'stop_drop_nocycle':
    acceptor, sock = makeAcceptor(cycle=False)
    acceptor.stop()
    del acceptor, sock
elif mode == 'drop_initiator':
    peerApp = App()
    peer = fix.SocketAcceptor(peerApp, fix.MemoryStoreFactory(), acceptorSettings(port, 'SV', 'CL'), quiet())
    kept.append(peer)
    app = App()
    initiator = fix.SocketInitiator(app, fix.MemoryStoreFactory(), initiatorSettings(port), quiet())
    deadline = time.time() + 15
    while not any(e.startswith('logon:FIX.4.2:CL') for e in events) and time.time() < deadline:
        peer.poll()
        initiator.poll()
        time.sleep(0.01)
    weak[0] = weakref.ref(app)
    del app, initiator
    reg_sender, reg_target = 'CL', 'SV'
elif mode == 'incallback':
    runInCallback(threaded=False)
elif mode == 'incallback_threaded':
    runInCallback(threaded=True)
elif mode == 'half_constructed':
    # The acceptor constructor throws (no SocketAcceptPort), so the C++ object is never built and _keepArguments
    # never sets _quickfixClosed. The half-built proxy is then collected and its finalizer runs on it.
    bad = fix.SessionSettings()
    bad.setFromString('[DEFAULT]\nConnectionType=acceptor\nUseDataDictionary=N\n'
                      '[SESSION]\nBeginString=FIX.4.2\nSenderCompID=GC0\nTargetCompID=TV\n')
    try:
        fix.SocketAcceptor(App(), fix.MemoryStoreFactory(), bad, quiet())
    except Exception as error:
        print('construction_failed=%s' % type(error).__name__, flush=True)
else:
    sys.exit('unknown mode ' + mode)

print('logon=%d' % sum(e.startswith('logon:') for e in events), flush=True)
# A logout here came from stop()/the finalizer, not yet from the collector.
print('logout_before_gc=%d' % sum(e.startswith('logout:') for e in events), flush=True)
if mode != 'exit_appcycle':
    for _ in range(3):
        gc.collect()
print('survived=true', flush=True)
print('logout=%d' % sum(e.startswith('logout:') for e in events), flush=True)
print('registered=%s' % registered(reg_sender, reg_target), flush=True)
print('app_alive=%s' % (weak[0]() is not None if weak[0] else False), flush=True)
print('end=true', flush=True)

# Tear down what was kept alive now, at module scope (no callback on the stack), so nothing finalizes during
# interpreter shutdown after globals are gone -- a test-structure concern, not the engine. exit_appcycle is the
# exception: it deliberately leaves its transport for the exit.
if mode != 'exit_appcycle':
    for item in list(kept):
        try:
            item.close()
        except Exception:
            pass
    kept.clear()
