# Run by CallbackViewTestCase in a process of its own. A callback's Message is a proxy of the engine's own
# object, and the views taken from it (header, trailer, groups, and views of those) point into it; the engine
# reuses that object on the next parse and frees its parsed groups, so a proxy or view the script keeps past the
# callback read the next message or freed memory (#199). The binding now ends the proxy and its views when the
# callback returns, so each raises ReferenceError instead.
#
#   inbound reactor|threaded: an acceptor keeps, from its first fromApp, the message proxy, a group view, a view
#     of a group under it (a view of a view), and a header view; a second message is then delivered (freeing the
#     first's groups). Each kept thing must raise. A deep copy taken in the callback, and a view of it, and a
#     view of a getGroup copy, all still read -- they are the script's own memory, not ended.
#   acyclic: with gc disabled, weak references to the callback's Message and to a view of it, taken in the
#     callback and not otherwise kept, are both dead right after the callback returns, with no collection -- the
#     proxy is acyclic and dies by refcount, as it did before #199.
#   aliasing: sendToTarget hands toApp a proxy that aliases the script's OWN message. The proxy is a different
#     Python object, a field set through it reaches the own message, and a view of the own message -- taken
#     before the send, and between two sends of it -- must survive. The own message carries no view list.
#   nested: toApp of an outer message sends an inner one, so toApp runs again on the same thread; when the inner
#     callback returns, the outer proxy and its views still work, and only when the outer returns are they ended.
#   raise toApp|fromApp: the callback keeps a proxy and a view, then raises a FIX exception the engine expects
#     (DoNotSend from toApp, IncorrectTagValue from fromApp). The kept proxy and view are ended on that path too.
import gc
import os
import socket
import sys
import threading
import time
import weakref

import quickfix as fix
import quickfix44 as fix44

DICT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'spec', 'FIX44.xml')
DICT = os.path.abspath(DICT)

lock = threading.Lock()
state = {}


def say(key, value):
    print(f'{key}={value}', flush=True)


def order(clordid):
    """A FIX.4.4 NewOrderSingle with a NoPartyIDs group holding a NoPartySubIDs group, so a view of a group and a
    view of a group under it can both be taken."""
    m = fix44.NewOrderSingle()
    m.setField(11, clordid); m.setField(55, 'AAPL'); m.setField(54, '1')
    m.setField(60, '20261128-19:00:00.000'); m.setField(40, '1'); m.setField(38, '100')
    party = fix44.NewOrderSingle.NoPartyIDs()
    party.setField(448, 'PARTY'); party.setField(447, 'D'); party.setField(452, '1')
    sub = fix44.NewOrderSingle.NoPartyIDs.NoPartySubIDs()
    sub.setField(523, 'SUB'); sub.setField(803, '1')
    party.addGroup(sub)
    m.addGroup(party)
    return m


def ended(view):
    """True if reading the view raises ReferenceError (ended), False if it reads, 'other' on any other error."""
    if view is None:
        return 'nil'
    try:
        view.totalFields()
        return False
    except ReferenceError:
        return True
    except Exception:
        return 'other'


def settings(body):
    result = fix.SessionSettings()
    result.setFromString('[DEFAULT]\nStartTime=00:00:00\nEndTime=00:00:00\nReconnectInterval=1\nHeartBtInt=30\n'
                         f'UseDataDictionary=Y\nDataDictionary={DICT}\n'
                         'ValidateFieldsOutOfOrder=N\nValidateFieldsHaveValues=N\nValidateUserDefinedFields=N\n' + body)
    return result


def acc_cfg(port):
    return (f'ConnectionType=acceptor\nSocketAcceptPort={port}\nSocketReuseAddress=Y\n'
            '[SESSION]\nBeginString=FIX.4.4\nSenderCompID=ACC\nTargetCompID=INI\n')


def ini_cfg(port):
    return (f'ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort={port}\n'
            '[SESSION]\nBeginString=FIX.4.4\nSenderCompID=INI\nTargetCompID=ACC\n')


def free_port():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


def logged_on(sid, secs=75):
    deadline = time.time() + secs
    while time.time() < deadline:
        s = fix.Session.lookupSession(sid)
        if s and s.isLoggedOn():
            return True
        time.sleep(0.02)
    return False


class NoOp(fix.Application):
    def onCreate(self, s): pass
    def onLogon(self, s): pass
    def onLogout(self, s): pass
    def toAdmin(self, m, s): pass
    def toApp(self, m, s): pass
    def fromAdmin(self, m, s): pass
    def fromApp(self, m, s): pass


# --- inbound: the acceptor keeps views from its first fromApp. ---
class InboundApp(fix.Application):
    def __init__(self):
        super().__init__()
        self.count = 0

    def onCreate(self, s): pass
    def onLogon(self, s): pass
    def onLogout(self, s): pass
    def toAdmin(self, m, s): pass
    def toApp(self, m, s): pass
    def fromAdmin(self, m, s): pass

    def fromApp(self, message, sessionID):
        with lock:
            self.count += 1
            if self.count == 1:
                group = message.getGroupRef(1, 453)
                state['proxy'] = message
                state['group'] = group
                state['subgroup'] = group.getGroupRef(1, 802)
                state['header'] = message.getHeader()
                # the documented remedy: a deep copy, and a view of it, outlive the callback
                state['copy'] = fix.Message(message)
                state['copy_view'] = state['copy'].getGroupRef(1, 453)
                # a getGroup copy (own memory) and a view of it must also survive
                target = fix44.NewOrderSingle.NoPartyIDs()
                message.getGroup(1, target)
                state['got'] = target
                state['got_view'] = target.getGroupRef(1, 802)
            state['count'] = self.count


def run_inbound(transport):
    port = free_port()
    acc_class = fix.SocketAcceptor if transport == 'reactor' else fix.ThreadedSocketAcceptor
    mem = fix.MemoryStoreFactory()
    app = InboundApp()
    acc = acc_class(app, mem, settings(acc_cfg(port)))
    ini = fix.SocketInitiator(NoOp(), mem, settings(ini_cfg(port)))
    acc.start(); ini.start()
    sid = fix.SessionID('FIX.4.4', 'INI', 'ACC')
    ok = logged_on(sid)
    say('logon', ok)
    if not ok:
        return
    fix.Session.sendToTarget(order('ORDER1'), sid)
    deadline = time.time() + 30
    while time.time() < deadline and state.get('count', 0) < 1:
        time.sleep(0.02)
    if state.get('count', 0) < 1:
        say('delivered1', False); return
    fix.Session.sendToTarget(order('ORDER2'), sid)
    deadline = time.time() + 30
    while time.time() < deadline and state.get('count', 0) < 2:
        time.sleep(0.02)
    if state.get('count', 0) < 2:
        say('delivered2', False); return
    time.sleep(0.2)
    say('group_view_ended', ended(state['group']))
    say('subgroup_view_ended', ended(state['subgroup']))
    say('header_view_ended', ended(state['header']))
    say('proxy_ended', ended(state['proxy']))
    # the remedies and the script's own memory: still readable
    say('copy_data_preserved', state['copy'].getField(11) == 'ORDER1')
    say('copy_view_works', state['copy_view'].getField(448) == 'PARTY')
    say('getgroup_copy_view_works', ended(state['got_view']) is False and state['got_view'].getField(523) == 'SUB')
    acc.stop(); ini.stop()
    say('survived', True)


# --- acyclic: the proxy and its views die by refcount when not kept, even with gc disabled. ---
class AcyclicApp(fix.Application):
    def __init__(self):
        super().__init__()
        self.count = 0

    def onCreate(self, s): pass
    def onLogon(self, s): pass
    def onLogout(self, s): pass
    def toAdmin(self, m, s): pass
    def toApp(self, m, s): pass
    def fromAdmin(self, m, s): pass

    def fromApp(self, message, sessionID):
        with lock:
            self.count += 1
            if self.count == 1:
                view = message.getGroupRef(1, 453)
                state['wm'] = weakref.ref(message)
                state['wv'] = weakref.ref(view)
                # keep no strong reference to message or view beyond this frame
            state['count'] = self.count


def run_acyclic():
    port = free_port()
    gc.disable()
    mem = fix.MemoryStoreFactory()
    app = AcyclicApp()
    acc = fix.ThreadedSocketAcceptor(app, mem, settings(acc_cfg(port)))
    ini = fix.SocketInitiator(NoOp(), mem, settings(ini_cfg(port)))
    acc.start(); ini.start()
    sid = fix.SessionID('FIX.4.4', 'INI', 'ACC')
    ok = logged_on(sid)
    say('logon', ok)
    if not ok:
        return
    fix.Session.sendToTarget(order('ORDER1'), sid)
    deadline = time.time() + 30
    while time.time() < deadline and state.get('count', 0) < 1:
        time.sleep(0.02)
    if state.get('count', 0) < 1:
        say('delivered1', False); return
    time.sleep(0.3)  # the callback has returned; no gc.collect()
    say('gc_enabled', gc.isenabled())  # must be False -- proving refcount alone reclaimed them
    say('message_dead_by_refcount', state['wm']() is None)
    say('view_dead_by_refcount', state['wv']() is None)
    acc.stop(); ini.stop()
    say('survived', True)


# --- aliasing: sendToTarget on an unstarted initiator still runs toApp on this thread. ---
class AliasApp(fix.Application):
    def onCreate(self, s): pass
    def onLogon(self, s): pass
    def onLogout(self, s): pass
    def toAdmin(self, m, s): pass
    def fromApp(self, m, s): pass
    def fromAdmin(self, m, s): pass

    def toApp(self, message, s):
        # a different Python object from the script's own message (so flagging the proxy never flags the own
        # message), though its `this` compares equal -- SwigPyObject compares by the wrapped C++ pointer, which
        # aliasing makes the same.
        state['proxy_differs'] = message is not state['own']
        state['proxy_aliases'] = message.this == state['own'].this
        state['own_has_no_views'] = not hasattr(state['own'], '_quickfixCallbackViews')
        message.setField(11, 'CHANGED-IN-TOAPP')


def run_aliasing():
    port = 1  # the initiator is never started; sendToTarget runs toApp synchronously on this thread
    mem = fix.MemoryStoreFactory()
    ini = fix.SocketInitiator(AliasApp(), mem, settings(ini_cfg(port)))
    sid = fix.SessionID('FIX.4.4', 'INI', 'ACC')
    own = order('ORDER1')
    state['own'] = own
    own_view = own.getGroupRef(1, 453)  # a view of the OWN message, before any send
    fix.Session.sendToTarget(own, sid)
    say('proxy_differs_from_own', state.get('proxy_differs'))
    say('proxy_aliases_own', state.get('proxy_aliases'))
    say('own_write_through', own.getField(11) == 'CHANGED-IN-TOAPP')
    say('own_view_survived', ended(own_view) is False)
    say('own_has_no_view_list', state.get('own_has_no_views'))
    between = own.getGroupRef(1, 453)  # a view taken between two sends of the same message
    fix.Session.sendToTarget(own, sid)
    say('own_view_survived_second_send', ended(between) is False and ended(own_view) is False)
    ini.close()
    say('survived', True)


# --- nested: toApp(outer) sends inner, so toApp(inner) runs on the same thread. ---
class NestApp(fix.Application):
    def onCreate(self, s): pass
    def onLogon(self, s):
        with lock:
            state['session'] = s

    def onLogout(self, s): pass
    def toAdmin(self, m, s): pass
    def fromAdmin(self, m, s): pass
    def fromApp(self, m, s): pass

    def toApp(self, message, s):
        tag = message.getField(11) if message.isSetField(11) else '?'
        if tag == 'OUTER':
            outer_group = message.getGroupRef(1, 453)
            fix.Session.sendToTarget(order('INNER'), s)  # -> toApp(INNER), nested on this thread
            # the inner callback has returned; the outer proxy and its view must still work
            state['outer_alive_after_inner'] = ended(message) is False and ended(outer_group) is False
            with lock:
                state['outer'] = (message, outer_group)
        elif tag == 'INNER':
            with lock:
                state['inner'] = (message, message.getGroupRef(1, 453))


def run_nested():
    port = free_port()
    mem = fix.MemoryStoreFactory()
    acc = fix.ThreadedSocketAcceptor(NestApp(), mem, settings(acc_cfg(port)))
    ini = fix.SocketInitiator(NoOp(), mem, settings(ini_cfg(port)))
    acc.start(); ini.start()
    deadline = time.time() + 75
    while time.time() < deadline and 'session' not in state:
        time.sleep(0.02)
    sess = state.get('session')
    say('logon', sess is not None)
    if sess is None:
        return
    fix.Session.sendToTarget(order('OUTER'), sess)
    deadline = time.time() + 30
    while time.time() < deadline and not ('outer' in state and 'inner' in state):
        time.sleep(0.02)
    if not ('outer' in state and 'inner' in state):
        say('nested_played', False); return
    time.sleep(0.2)
    inner_proxy, inner_group = state['inner']
    outer_proxy, outer_group = state['outer']
    say('inner_ended_after_it_returned', ended(inner_proxy) is True and ended(inner_group) is True)
    say('outer_alive_after_inner', state.get('outer_alive_after_inner'))
    say('outer_ended_after_outer_returned', ended(outer_proxy) is True and ended(outer_group) is True)
    acc.stop(); ini.stop()
    say('survived', True)


# --- raise: a callback keeps a proxy and a view, then raises a FIX exception the engine expects. ---
class RaiseToAppApp(fix.Application):
    def onCreate(self, s): pass
    def onLogon(self, s): pass
    def onLogout(self, s): pass
    def toAdmin(self, m, s): pass
    def fromApp(self, m, s): pass
    def fromAdmin(self, m, s): pass

    def toApp(self, message, s):
        with lock:
            state['kept'] = (message, message.getGroupRef(1, 453))
        raise fix.DoNotSend()


class RaiseFromAppApp(fix.Application):
    def __init__(self):
        super().__init__()
        self.count = 0

    def onCreate(self, s): pass
    def onLogon(self, s): pass
    def onLogout(self, s): pass
    def toAdmin(self, m, s): pass
    def toApp(self, m, s): pass
    def fromAdmin(self, m, s): pass

    def fromApp(self, message, sessionID):
        with lock:
            self.count += 1
            if self.count == 1:
                state['kept'] = (message, message.getGroupRef(1, 453))
            state['count'] = self.count
        if self.count == 1:
            raise fix.IncorrectTagValue(452)


def run_raise(where):
    if where == 'toApp':
        port = 1  # the initiator is never started; sendToTarget runs toApp synchronously on this thread
        mem = fix.MemoryStoreFactory()
        ini = fix.SocketInitiator(RaiseToAppApp(), mem, settings(ini_cfg(port)))
        sid = fix.SessionID('FIX.4.4', 'INI', 'ACC')
        fix.Session.sendToTarget(order('ORDER1'), sid)  # toApp raises DoNotSend; the message is dropped
        deadline = time.time() + 10
        while time.time() < deadline and 'kept' not in state:
            time.sleep(0.02)
        time.sleep(0.1)
        proxy, group = state['kept']
        say('group_view_ended', ended(group))
        say('proxy_ended', ended(proxy))
        ini.close()
        say('survived', True)
    else:  # fromApp
        port = free_port()
        mem = fix.MemoryStoreFactory()
        app = RaiseFromAppApp()
        acc = fix.ThreadedSocketAcceptor(app, mem, settings(acc_cfg(port)))
        ini = fix.SocketInitiator(NoOp(), mem, settings(ini_cfg(port)))
        acc.start(); ini.start()
        sid = fix.SessionID('FIX.4.4', 'INI', 'ACC')
        ok = logged_on(sid)
        say('logon', ok)
        if not ok:
            return
        fix.Session.sendToTarget(order('ORDER1'), sid)  # fromApp raises IncorrectTagValue
        deadline = time.time() + 30
        while time.time() < deadline and 'kept' not in state:
            time.sleep(0.02)
        time.sleep(0.2)
        proxy, group = state['kept']
        say('group_view_ended', ended(group))
        say('proxy_ended', ended(proxy))
        acc.stop(); ini.stop()
        say('survived', True)


def main():
    mode = sys.argv[1]
    rest = sys.argv[2:]
    if mode == 'inbound':
        run_inbound(rest[0])
    elif mode == 'acyclic':
        run_acyclic()
    elif mode == 'aliasing':
        run_aliasing()
    elif mode == 'nested':
        run_nested()
    elif mode == 'raise':
        run_raise(rest[0])
    else:
        sys.stderr.write(f'unknown mode {mode!r}\n')
        os._exit(2)
    sys.stdout.flush()


if __name__ == '__main__':
    main()
    os._exit(0)
