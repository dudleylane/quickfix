# Run by ExitTestCase in a process of its own (#226): a daemon thread is inside a binding call when the program ends.
# Each mode logs a raw-socket peer on to a SocketAcceptor driven by a daemon thread, then returns from the script with
# that thread still inside the binding -- no stop, no close -- so the interpreter finalizes around it:
#   poll         the daemon thread calls poll() in a loop, so it is almost always about to take the GIL back
#   block        the daemon thread is in block(), back reading once a first TestRequest has been answered; a second
#                arrives during finalization (sent by a __del__ that finalization's own collection runs), so the
#                engine has a callback due then
#   busy_poll    onLogon runs Python code and never returns, under the daemon poll() loop
#   busy_block   the same under the daemon block()
#   busy_reject  fromApp raises UnsupportedMessageType; the engine sends its reject from the catch handler for it,
#                and toApp for the reject runs Python code and never returns, under that handler
# Prints markers; ExitTestCase checks the exit status and the output.
import gc
import os
import socket
import sys
import threading
import time

import quickfix as fix

mode = sys.argv[1]
if mode == 'block':
    gc.disable()  # so that finalization's own collection, not an automatic one, runs Delayed.__del__

logged_on = threading.Event()
busy_now = threading.Event()


def say(text):
    print(text, flush=True)


def busy(name):
    say('busy=' + name)
    busy_now.set()
    while True:
        pass


class App(fix.Application):
    def onCreate(self, sessionID): pass

    def onLogon(self, sessionID):
        logged_on.set()
        if mode in ('busy_poll', 'busy_block'):
            busy('onLogon')

    def onLogout(self, sessionID): pass
    def toAdmin(self, message, sessionID): pass
    def fromAdmin(self, message, sessionID): pass

    def toApp(self, message, sessionID):
        if mode == 'busy_reject':
            busy('toApp')

    def fromApp(self, message, sessionID):
        raise fix.UnsupportedMessageType()


def wire(msg_type, seq, *fields):
    # A FIX.4.2 message from the peer, on the wire (length and checksum from toString).
    message = fix.Message()
    header = message.getHeader()
    header.setField(fix.StringField(8, 'FIX.4.2'))
    header.setField(fix.StringField(35, msg_type))
    header.setField(fix.StringField(49, 'INI'))
    header.setField(fix.StringField(56, 'ACC'))
    header.setField(fix.IntField(34, seq))
    header.setField(fix.StringField(52, time.strftime('%Y%m%d-%H:%M:%S', time.gmtime())))
    for tag, value in fields:
        message.setField(fix.StringField(tag, value))
    return message.toString().encode('latin-1')


with socket.socket() as probe:
    probe.bind(('127.0.0.1', 0))
    port = probe.getsockname()[1]
settings = fix.SessionSettings()
settings.setFromString(f'[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort={port}\nNonStopSession=Y\n'
                       'UseDataDictionary=N\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=INI\n')
# block logs what the engine reads, from C++: the TestRequest in that log shows it arrived during finalization.
acceptor = fix.SocketAcceptor(App(), fix.MemoryStoreFactory(), settings,
                              fix.ScreenLogFactory(mode == 'block', False, False))

if mode in ('poll', 'busy_poll'):
    def loop():
        while True:
            acceptor.poll()
    threading.Thread(target=loop, daemon=True).start()
else:
    threading.Thread(target=acceptor.block, daemon=True).start()

peer = None
deadline = time.time() + 20
while peer is None and time.time() < deadline:
    try:
        peer = socket.create_connection(('127.0.0.1', port))
    except OSError:
        time.sleep(0.05)
assert peer is not None, 'no listener'
peer.sendall(wire('A', 1, (98, '0'), (108, '30')))
say('logged_on=%s' % logged_on.wait(20))

if mode == 'busy_reject':
    peer.sendall(wire('D', 2, (11, 'ORDER')))
if mode.startswith('busy'):
    say('busy_seen=%s' % busy_now.wait(20))

if mode == 'block':
    # The engine answers a TestRequest only once every callback before it has returned -- onLogon's too, whose
    # argument the director frees through a delete wrapper that releases the GIL -- so the answer shows the daemon
    # thread back in the engine's read loop, with no callback in progress for finalization to meet.
    peer.sendall(wire('1', 2, (112, 'ready')))
    peer.settimeout(1)
    received = b''
    deadline = time.time() + 20
    while b'\x01112=ready\x01' not in received and time.time() < deadline:
        try:
            received += peer.recv(4096)
        except socket.timeout:
            pass
    say('ready=%s' % (b'\x01112=ready\x01' in received))

    class Delayed:
        # In a garbage cycle with automatic collection off, so only finalization's own collection frees it -- after
        # finalization has begun -- and runs __del__ then. It sends a TestRequest and sleeps, releasing the GIL, so
        # the engine reads it and has fromAdmin to call while the interpreter is finalizing.
        def __init__(self, sock, data):
            self.sock, self.data, self.cycle = sock, data, self

        def __del__(self, write=os.write, sleep=time.sleep):
            write(1, b'del_begins\n')
            self.sock.sendall(self.data)
            sleep(2)
            write(1, b'del_ends\n')

    Delayed(peer, wire('1', 3, (112, 'finalizing')))

say('main_ends')
