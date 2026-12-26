# Run by ForkTestCase in a process of its own: a program that has transports forks, and the forked process ends (#337).
# The two share the program's connections and its listening port, so what the binding does to the copies in the forked
# process must not reach them. Prints key=value lines. The modes:
#   reactor    a SocketAcceptor and a SocketInitiator, logged on to each other, run with start(); the forked process
#              tries to start them too, and ends
#   threaded   the same with the threaded transports, which the forked process leaves alone
#   poll       the same reactors, driven by poll()
#   collect    as poll, but the forked process drops its copies, which frees them, and leaves without the exit hooks
#   close      as threaded, but the forked process stops and closes its copies, and leaves without the exit hooks
#   takeover   an acceptor is only made; the forked process starts it, logs a counterparty on and ends, as a program
#              that has made itself a daemon does: the acceptor is that process's then, and its exit hook logs it out
#   handover   the program polls a SocketAcceptor until a counterparty has logged on and forks; the forked process goes
#              on polling it, stops it and ends, and the program does not touch it again
import os
import signal
import socket
import sys
import threading
import time
import warnings

import quickfix as fix

warnings.simplefilter('ignore', DeprecationWarning)  # CPython's own, on forking a process that has threads

mode = sys.argv[1]
program = os.getpid()


def say(line):
    print(line, flush=True)


class App(fix.Application):
    def __init__(self):
        super().__init__()
        self.received = 0
        self.logouts = 0

    def onCreate(self, sessionID): pass
    def onLogon(self, sessionID): pass

    def onLogout(self, sessionID):
        self.logouts += 1
        if os.getpid() != program:
            say('forked_logout=true')

    def toAdmin(self, message, sessionID): pass
    def fromAdmin(self, message, sessionID): pass
    def toApp(self, message, sessionID): pass

    def fromApp(self, message, sessionID):
        self.received += 1


def settings(connection, sender, target):
    result = fix.SessionSettings()
    result.setFromString('[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n' + connection +
                         f'[SESSION]\nBeginString=FIX.4.2\nSenderCompID={sender}\nTargetCompID={target}\n')
    return result


def freePort():
    with socket.socket() as probe:
        probe.bind(('0.0.0.0', 0))
        return probe.getsockname()[1]


def waitUntil(condition, seconds=15.0):
    end = time.monotonic() + seconds
    while not condition() and time.monotonic() < end:
        time.sleep(0.01)
    return condition()


# Forks: the new process runs body and then ends as a program does. Meanwhile this one runs its own part, and then waits
# for the other to end: its exit status, or 'hung' if it had to be killed after 30 s, and whether it took under 8 s,
# less than any wait of the exit hook's.
def fork(body, meanwhile=lambda: None):
    started = time.monotonic()
    pid = os.fork()
    if pid == 0:
        body()
        sys.exit(0)
    meanwhile()
    while True:
        ended, status = os.waitpid(pid, os.WNOHANG)
        took = time.monotonic() - started
        if ended:
            break
        if took > 30:
            os.kill(pid, signal.SIGKILL)
            os.waitpid(pid, 0)
            say('forked=hung')
            return
        time.sleep(0.01)
    say('forked=%d' % os.waitstatus_to_exitcode(status))
    say('quickly=%s' % (took < 8))


port = freePort()
accepts = f'ConnectionType=acceptor\nSocketAcceptPort={port}\n'
quiet = fix.ScreenLogFactory(False, False, False)

if mode in ('takeover', 'handover'):
    acceptor = fix.SocketAcceptor(App(), fix.MemoryStoreFactory(), settings(accepts, 'ACC', 'TV'), quiet)

    def runIt():
        acceptor.start()
        waitUntil(acceptor.isLoggedOn)

    def frame(kind, number, **fields):
        message = fix.Message()
        header = message.getHeader()
        for tag, value in ((8, 'FIX.4.2'), (35, kind), (49, 'TV'), (56, 'ACC'), (34, str(number)),
                           (52, time.strftime('%Y%m%d-%H:%M:%S', time.gmtime()))):
            header.setField(fix.StringField(tag, value))
        for tag, value in fields.items():
            message.setField(fix.StringField(int(tag[1:]), value))
        return message.toString().encode('latin-1')

    def counterparty():
        peer = None
        end = time.monotonic() + 15
        while peer is None and time.monotonic() < end:
            try:
                peer = socket.create_connection(('127.0.0.1', port))
            except ConnectionRefusedError:
                time.sleep(0.02)
        peer.settimeout(15)
        peer.sendall(frame('A', 1, t98='0', t108='30'))
        read = b''
        while b'\x0135=5\x01' not in read:
            data = peer.recv(4096)
            if not data:
                break
            read += data
        say('logged_on=%s' % (b'\x0135=A\x01' in read))
        say('logged_out=%s' % (b'\x0135=5\x01' in read))
        if b'\x0135=5\x01' in read:
            peer.sendall(frame('5', 2))
        peer.close()

    def pollIt():
        acceptor.poll()
        return acceptor.isLoggedOn()

    def finishIt():
        for _ in range(20):
            acceptor.poll()
        acceptor.stop()
        waitUntil(lambda: not acceptor.poll(), 20)

    if mode == 'handover':
        peer = threading.Thread(target=counterparty)
        peer.start()
        waitUntil(pollIt)
        fork(finishIt, peer.join)
        say('end=true')
        os._exit(0)  # its own copy is still logged on, and the exit hook would log the counterparty out
    fork(runIt, counterparty)
    acceptor.close()
    say('end=true')
    sys.exit(0)

threaded = mode in ('threaded', 'close')
polled = mode in ('poll', 'collect')
accepting, connecting = App(), App()
transports = [
    (fix.ThreadedSocketAcceptor if threaded else fix.SocketAcceptor)(
        accepting, fix.MemoryStoreFactory(), settings(accepts, 'ACC', 'INI'), quiet),
    (fix.ThreadedSocketInitiator if threaded else fix.SocketInitiator)(
        connecting, fix.MemoryStoreFactory(),
        settings(f'ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort={port}\n'
                 'ReconnectInterval=1\n', 'INI', 'ACC'), quiet)]


def turn():
    if polled:
        for transport in transports:
            transport.poll()


def loggedOn():
    turn()
    return all(transport.isLoggedOn() for transport in transports)


if not polled:
    for transport in transports:
        transport.start()
say('logged_on=%s' % waitUntil(loggedOn))


def ends():
    if mode == 'reactor':
        refused = 0
        for transport in transports:
            try:
                transport.start()
            except fix.RuntimeError:
                refused += 1
        say('refused=%d' % refused)
    if mode == 'collect':
        transports.clear()
        os._exit(0)
    if mode == 'close':
        for transport in transports:
            transport.stop()
        for transport in transports:
            transport.close()
        os._exit(0)


def arrived():
    turn()
    return accepting.received == 1


def connects():
    try:
        socket.create_connection(('127.0.0.1', port), 5).close()
        return True
    except OSError:
        return False


fork(ends)
order = fix.Message()
order.getHeader().setField(fix.StringField(35, 'D'))
order.setField(fix.StringField(11, 'ORDER'))
fix.Session.sendToTarget(order, fix.SessionID('FIX.4.2', 'INI', 'ACC'))
say('delivered=%s' % waitUntil(arrived, 5))
say('logouts=%d' % (accepting.logouts + connecting.logouts))
say('listening=%s' % connects())
for transport in reversed(transports):
    transport.close()
say('end=true')
