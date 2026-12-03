# Run by RunningTestCase in a process of its own (#241): a transport left running between calls -- started, or a
# threaded initiator polled -- whose program drops it or ends without stopping it. A raw socket is the other end of
# its one FIX.4.2 session; the transport logs on to it. argv: mode, kind, how.
#   kind  acceptor, threaded_acceptor, initiator or threaded_initiator
#   how   start, or poll (threaded_initiator only: its first poll() connects on a thread of its own)
#   mode  drop            the last reference is dropped and collected; the session must still answer a TestRequest
#         exit            the program ends with the transport running
#         stop_then_drop  stopped first, so the drop collects it
#         refused_start   a second start() is refused, which must leave the transport held
#         callback_stop   onLogon stops the transport from its own thread, which must leave it held
#         parked          onLogon never returns; the exit hook gives up on its stop() after 2 s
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
transport = None


class App(fix.Application):
    def onCreate(self, sessionID): pass

    def onLogon(self, sessionID):
        logged_on.set()
        if mode == 'callback_stop':
            transport.stop(True)  # on the transport's own thread: its reactor's, or a connection's
            say('stopped_in_callback=%s' % transport.isStopped())
            callback_done.set()
        elif mode == 'parked':
            parked.set()
            while True:
                time.sleep(0.05)

    def onLogout(self, sessionID): pass
    def toAdmin(self, message, sessionID): pass
    def fromAdmin(self, message, sessionID): pass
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
    listener.listen(1)
    config = (f'[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort={port}\n'
              'NonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=30\n'
              '[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI\nTargetCompID=ACC\n')
settings = fix.SessionSettings()
settings.setFromString(config)
made = {'acceptor': fix.SocketAcceptor, 'threaded_acceptor': fix.ThreadedSocketAcceptor,
        'initiator': fix.SocketInitiator, 'threaded_initiator': fix.ThreadedSocketInitiator}[kind]
transport = made(App(), fix.MemoryStoreFactory(), settings, fix.ScreenLogFactory(False, False, False))
transport_ref = weakref.ref(transport)
if how == 'start':
    transport.start()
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
    sock, _ = listener.accept()
    peer = Peer(sock, 'ACC', 'INI')
    peer.run()
    assert peer.wait_for(b'\x0135=A\x01', 20), 'no Logon from the initiator'
    peer.send('A', (98, '0'), (108, '30'))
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
    time.sleep(0.2)
if mode == 'parked':
    say('parked=%s' % parked.wait(20))

if mode in ('drop', 'stop_then_drop', 'refused_start', 'callback_stop'):
    del transport
    for _ in range(3):
        gc.collect()
    say('alive_after_drop=%s' % (transport_ref() is not None))
    if mode in ('drop', 'refused_start'):
        # The session answers a TestRequest only while its transport runs: a deleted one disconnects it.
        peer.send('1', (112, 'after_drop'))
        say('answered_after_drop=%s' % peer.wait_for(b'\x01112=after_drop\x01', 10))
        time.sleep(1.5)  # the reactor's timer, and the connection threads, run on whatever the drop freed

say('main_ends')
