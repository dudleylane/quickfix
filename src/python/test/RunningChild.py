# Run by RunningTestCase in a process of its own (#241, #263): a transport left running between calls -- started,
# blocked, or a threaded initiator polled -- whose program drops it or ends without stopping it. A raw socket is the
# other end of its one FIX.4.2 session (two, in race); the transport logs on to it. argv: mode, kind, how.
#   kind  acceptor, threaded_acceptor, initiator or threaded_initiator
#   how   start; poll (threaded_initiator only: its first poll() connects on a thread of its own); or block, which a
#         threaded acceptor's returns at once, the acceptor running, and any other kind's runs on a thread of the
#         script's until the transport is stopped
#   mode  drop                  the last reference is dropped and collected; the session must still answer a TestRequest
#         exit                  the program ends with the transport running
#         stop_then_drop        stopped first, so the drop collects it
#         refused_start         a second start() is refused, which must leave the transport held
#         callback_stop         onLogon stops the transport from its own thread, which must leave it held -- unless
#                               that thread is the block() caller's, whose call then returns: nothing runs on
#         callback_stop_linger  as callback_stop, but the callback runs on for 2 s after its stop(), while the
#                               script drops the transport
#         race                  threaded_initiator, block: two sessions; session 2's fromAdmin is busy for 4 s, then
#                               session 1's stops the initiator, whose onStop() must join session 2's thread -- so
#                               block() returns long before that stop() does, and the script drops the transport then
#         parked                onLogon never returns; the exit hook gives up on its stop() after 2 s
# The binding's atexit hook stops a transport still running at exit. Python runs atexit hooks last registered first,
# and this script registers its own before importing quickfix, so its own runs after the binding's and reports what
# that one left: whether the transport is stopped, and whether the peer got its Logout.
import atexit
import gc
import socket
import sys
import threading
import time
import weakref

mode, kind, how = sys.argv[1], sys.argv[2], sys.argv[3]
transport_ref = None
peer = None


def say(text):
    print(text, flush=True)


def after_binding_exit_hook():
    transport = transport_ref() if transport_ref is not None else None
    say('stopped_at_exit=%s' % (transport is not None and transport.isStopped()))
    if mode in ('drop', 'exit'):
        say('peer_saw_logout=%s' % (peer is not None and peer.logout.wait(5)))


atexit.register(after_binding_exit_hook)

import quickfix as fix  # noqa: E402 -- after the hook above, so that hook runs after the binding's

if mode == 'parked':
    fix._quickfixExitStopTimeout = 2.0

logged_on = threading.Event()
parked = threading.Event()
callback_done = threading.Event()
stopped_in_callback = threading.Event()
busy_started = threading.Event()
logons = []
times = {}
transport = None
blocker = None


class App(fix.Application):
    def onCreate(self, sessionID): pass

    def onLogon(self, sessionID):
        logons.append(sessionID.toString())
        if mode != 'race' or len(logons) == 2:
            logged_on.set()
        if mode in ('callback_stop', 'callback_stop_linger'):
            transport.stop(True)  # on the transport's own thread: its reactor's, a connection's, or block()'s caller's
            say('stopped_in_callback=%s' % transport.isStopped())
            stopped_in_callback.set()
            if mode == 'callback_stop_linger':
                time.sleep(2)  # still in the callback, on the engine's thread, while the script drops the transport
            callback_done.set()
        elif mode == 'parked':
            parked.set()
            while True:
                time.sleep(0.05)

    def onLogout(self, sessionID): pass
    def toAdmin(self, message, sessionID): pass

    def fromAdmin(self, message, sessionID):
        if mode != 'race' or message.getHeader().getField(35) != '1':
            return
        if sessionID.getSenderCompID().getValue() == 'INI2':
            busy_started.set()
            time.sleep(4)  # session 2's connection thread, busy in a callback: the stop() below must join it
            return
        times['stop_called'] = time.monotonic()
        transport.stop(True)  # on session 1's connection thread, while block() runs on the script's
        times['stop_returned'] = time.monotonic()
        time.sleep(2)  # the callback runs on after its stop()
        callback_done.set()

    def toApp(self, message, sessionID): pass
    def fromApp(self, message, sessionID): pass


def wire(msg_type, seq, sender, target, *fields):
    message = fix.Message()
    header = message.getHeader()
    header.setField(fix.StringField(8, 'FIX.4.2'))
    header.setField(fix.StringField(35, msg_type))
    header.setField(fix.StringField(49, sender))
    header.setField(fix.StringField(56, target))
    header.setField(fix.IntField(34, seq))
    header.setField(fix.StringField(52, time.strftime('%Y%m%d-%H:%M:%S', time.gmtime())))
    for tag, value in fields:
        message.setField(fix.StringField(tag, value))
    return message.toString().encode('latin-1')


class Peer:
    # The raw end of the session. A daemon thread reads what the transport sends, and answers its Logout with one,
    # so that a graceful stop() completes at once.
    def __init__(self, sock, me, them):
        self.sock, self.me, self.them, self.seq = sock, me, them, 1
        self.received = b''
        self.changed = threading.Condition()
        self.logout = threading.Event()
        self.lock = threading.Lock()

    def send(self, msg_type, *fields):
        with self.lock:
            self.sock.sendall(wire(msg_type, self.seq, self.me, self.them, *fields))
            self.seq += 1

    def run(self):
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while True:
            try:
                chunk = self.sock.recv(4096)
            except OSError:
                chunk = b''
            with self.changed:
                self.received += chunk
                self.changed.notify_all()
            if not chunk:
                return
            if b'\x0135=5\x01' in self.received and not self.logout.is_set():
                try:
                    self.send('5')
                except OSError:
                    pass
                self.logout.set()

    def wait_for(self, marker, timeout):
        deadline = time.time() + timeout
        with self.changed:
            while marker not in self.received and time.time() < deadline:
                self.changed.wait(deadline - time.time())
            return marker in self.received


def free_port():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


port = free_port()
if kind.endswith('acceptor'):
    config = (f'[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort={port}\nNonStopSession=Y\nUseDataDictionary=N\n'
              '[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=INI\n')
else:
    listener = socket.socket()
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(('127.0.0.1', port))
    listener.listen(2)
    config = (f'[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort={port}\n'
              'NonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=30\n'
              '[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI\nTargetCompID=ACC\n')
    if mode == 'race':
        config += '[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI2\nTargetCompID=ACC2\n'
settings = fix.SessionSettings()
settings.setFromString(config)
made = {'acceptor': fix.SocketAcceptor, 'threaded_acceptor': fix.ThreadedSocketAcceptor,
        'initiator': fix.SocketInitiator, 'threaded_initiator': fix.ThreadedSocketInitiator}[kind]
transport = made(App(), fix.MemoryStoreFactory(), settings, fix.ScreenLogFactory(False, False, False))
transport_ref = weakref.ref(transport)
if how == 'start':
    transport.start()
elif how == 'block' and kind == 'threaded_acceptor':
    transport.block()  # returns once its listeners are started
    say('block_returned_running=%s' % (not transport.isStopped()))
elif how == 'block':
    blocker = threading.Thread(target=transport.block, daemon=True)
    blocker.start()
else:
    transport.poll()

if kind.endswith('acceptor'):
    sock = None
    deadline = time.time() + 20
    while sock is None and time.time() < deadline:
        try:
            sock = socket.create_connection(('127.0.0.1', port))
        except OSError:
            time.sleep(0.05)
    assert sock is not None, 'no listener'
    peer = Peer(sock, 'INI', 'ACC')
    peer.run()
    peer.send('A', (98, '0'), (108, '30'))
else:
    listener.settimeout(20)
    peers = {}
    for _ in range(2 if mode == 'race' else 1):
        sock, _ = listener.accept()
        one = Peer(sock, 'ACC', 'INI')
        one.run()
        assert one.wait_for(b'\x0135=A\x01', 20), 'no Logon from the initiator'
        if b'\x0149=INI2\x01' in one.received:
            one.me, one.them = 'ACC2', 'INI2'
        one.send('A', (98, '0'), (108, '30'))
        peers[one.them] = one
    peer = peers['INI']
say('logged_on=%s' % logged_on.wait(20))

if mode == 'refused_start':
    try:
        transport.start()
        say('refused=False')
    except fix.RuntimeError:
        say('refused=True')
if mode == 'stop_then_drop':
    transport.stop()
    say('stopped=%s' % transport.isStopped())
if mode == 'callback_stop':
    # Not until the callback is done: isStopped() turns true inside its stop(), whose frame holds the transport, and
    # the callback still reads the global this script is about to delete.
    say('callback_done=%s' % callback_done.wait(20))
    if blocker is not None:
        blocker.join(20)
        say('block_returned=%s' % (not blocker.is_alive()))
    time.sleep(0.2)
if mode == 'callback_stop_linger':
    say('stopped_in_callback_seen=%s' % stopped_in_callback.wait(20))
    if blocker is not None:
        blocker.join(20)
        say('block_returned=%s' % (not blocker.is_alive()))
if mode == 'race':
    peers['INI2'].send('1', (112, 'busy'))
    say('busy_started=%s' % busy_started.wait(10))
    peer.send('1', (112, 'race'))
    blocker.join(30)
    # Read at once, before anything else can change it: block() has returned, the initiator stopped.
    pinned = fix._quickfixRunning(transport)
    say('block_returned=%s' % (not blocker.is_alive()))
    say('pinned_at_block_return=%s' % pinned)
    say('stop_returned_before_block=%s' % ('stop_returned' in times))
if mode == 'parked':
    say('parked=%s' % parked.wait(20))

if mode in ('drop', 'stop_then_drop', 'refused_start', 'callback_stop', 'callback_stop_linger', 'race'):
    say('pinned_before_drop=%s' % fix._quickfixRunning(transport))
    del transport
    for _ in range(3):
        gc.collect()
    say('alive_after_drop=%s' % (transport_ref() is not None))
    if mode in ('drop', 'refused_start'):
        # The session answers a TestRequest only while its transport runs: a deleted one disconnects it.
        peer.send('1', (112, 'after_drop'))
        say('answered_after_drop=%s' % peer.wait_for(b'\x01112=after_drop\x01', 10))
        time.sleep(1.5)  # the reactor's timer, and the connection threads, run on whatever the drop freed
    if mode in ('callback_stop_linger', 'race'):
        say('callback_done=%s' % callback_done.wait(20))
        time.sleep(1.5)  # the callback has returned into the engine, on whatever the drop freed

say('main_ends')
