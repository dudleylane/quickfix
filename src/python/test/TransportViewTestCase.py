# What a transport hands out of itself -- a Session from lookupSession, registerSession or getSession, and its log --
# points into the transport, so the transport's destructor ends it first, and a constructor that raises ends those of
# the sessions it had made: using one then raises ReferenceError instead of reaching freed memory (#197). What a
# transport was made with is returned as the very object, and getSessionSettings as a copy. None of these transports
# is started, so none listens or connects.
#
# A lookup runs without the GIL, so another thread can close the transport of the session it found before its view is
# kept. A Session it then handed out outlived its transport, and a call through it read freed memory
# (GHSA-pj86-5g8j-376h). So did one that a transport's constructor on one thread handed out of a session that another
# thread's was making, and freed when it raised. Such a lookup returns None, as one of a session that is not there.
import gc
import os
import threading
import unittest

import quickfix as fix

CERTS = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'bin', 'cfg', 'certs')
TRANSPORTS = (fix.SocketAcceptor, fix.SocketInitiator, fix.ThreadedSocketAcceptor, fix.ThreadedSocketInitiator,
              fix.SSLSocketAcceptor, fix.SSLSocketInitiator, fix.ThreadedSSLSocketAcceptor,
              fix.ThreadedSSLSocketInitiator)


def settings(transport, *senders):
    """Settings for transport, a class, with a session from each sender to TV."""
    acceptor = issubclass(transport, fix.Acceptor)
    ssl = 'SSL' in transport.__name__
    text = '[DEFAULT]\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n'
    if acceptor:
        text += 'ConnectionType=acceptor\nSocketAcceptPort=1\n'
        if ssl:
            text += (f'ServerCertificateFile={CERTS}/127_0_0_1_server.crt\n'
                     f'ServerCertificateKeyFile={CERTS}/127_0_0_1_server.key\n')
    else:
        text += 'ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=1\nHeartBtInt=30\n'
        if ssl:
            text += (f'CertificationAuthoritiesFile={CERTS}/certs/cacert.pem\n'
                     f'ClientCertificateFile={CERTS}/127_0_0_1_client.crt\n'
                     f'ClientCertificateKeyFile={CERTS}/127_0_0_1_client.key\n')
    for sender in senders:
        text += f'[SESSION]\nBeginString=FIX.4.2\nSenderCompID={sender}\nTargetCompID=TV\n'
    result = fix.SessionSettings()
    result.setFromString(text)
    return result


def sessionID(sender):
    return fix.SessionID('FIX.4.2', sender, 'TV')


class App(fix.Application):
    """With take, keeps a view of each session it is told of, from onCreate. With onCreated, calls it with each
    session's ID from onCreate, and keeps what it returns in seen."""

    def __init__(self, take=False, onCreated=None):
        super().__init__()
        self.take = take
        self.taken = []
        self.onCreated = onCreated
        self.seen = []

    def onCreate(self, sessionID):
        if self.take:
            self.taken.append(fix.Session.lookupSession(sessionID))
        if self.onCreated:
            self.seen.append(self.onCreated(sessionID))

    def onLogon(self, sessionID): pass
    def onLogout(self, sessionID): pass
    def toAdmin(self, message, sessionID): pass
    def fromAdmin(self, message, sessionID): pass
    def toApp(self, message, sessionID): pass
    def fromApp(self, message, sessionID): pass


class CountingLog(fix.Log):
    def __init__(self):
        super().__init__()
        self.events = []

    def clear(self): pass
    def backup(self): pass
    def onIncoming(self, s): pass
    def onOutgoing(self, s): pass
    def onEvent(self, s): self.events.append(s)


class CountingLogFactory(fix.LogFactory):
    def __init__(self):
        super().__init__()
        self.logs = []

    def create(self, *args):
        log = CountingLog()
        self.logs.append(log)
        return log

    def destroy(self, log): pass


class ProbingLogFactory(CountingLogFactory):
    """Calls probe from the first destroy, which a delete makes for its first session's log, while its second session
    is still there; seen is what it returned."""

    def __init__(self):
        super().__init__()
        self.probe = None
        self.seen = None

    def destroy(self, log):
        probe, self.probe = self.probe, None
        if probe:
            self.seen = probe()


def elsewhere(call):
    """What call returns on a thread of its own."""
    result = []
    thread = threading.Thread(target=lambda: result.append(call()))
    thread.start()
    thread.join()
    return result[0]


def header(sender):
    """A message's text from sender to TV, which lookupSession's string overload reads the session from."""
    message = fix.Message()
    message.getHeader().setField(fix.BeginString('FIX.4.2'))
    message.getHeader().setField(fix.SenderCompID(sender))
    message.getHeader().setField(fix.TargetCompID('TV'))
    message.getHeader().setField(fix.MsgType('0'))
    return message.toString()


class TransportViewTestCase(unittest.TestCase):
    def assertEnded(self, view, msg=None):
        with self.assertRaises(ReferenceError, msg=msg):
            view.getSessionID() if isinstance(view, fix.Session) else view.onEvent('ended')

    def test_views_end_with_their_transport(self):
        for transport in TRANSPORTS:
            sender = 'V' + transport.__name__
            id = sessionID(sender)
            made = transport(App(), fix.MemoryStoreFactory(), settings(transport, sender))
            sessions = {'lookupSession': fix.Session.lookupSession(id),
                        'lookupSession(string)': fix.Session.lookupSession(header(sender), False),
                        'registerSession': fix.Session.registerSession(id),
                        'getSession': made.getSession(id)}
            log = made.getLog()
            for name, view in sessions.items():
                self.assertEqual(sender, view.getSessionID().getSenderCompID().getValue(), name)
            log.onEvent('alive')
            del made
            gc.collect()
            for name, view in sessions.items():
                self.assertEnded(view, f'{transport.__name__}: {name}')
            self.assertEnded(log, f'{transport.__name__}: getLog')

    def test_views_are_kept_until_their_transport_ends(self):
        before = fix._transportViewCount()
        made = fix.SocketInitiator(App(), fix.MemoryStoreFactory(), settings(fix.SocketInitiator, 'VKEPT'))
        views = [made.getSession(sessionID('VKEPT')), fix.Session.lookupSession(sessionID('VKEPT')), made.getLog()]
        self.assertEqual(before + len(views), fix._transportViewCount())
        del made
        gc.collect()
        self.assertEqual(before, fix._transportViewCount())

    def test_a_view_dropped_is_no_longer_kept(self):
        before = fix._transportViewCount()
        made = fix.SocketAcceptor(App(), fix.MemoryStoreFactory(), settings(fix.SocketAcceptor, 'VDROP'))
        view = made.getSession(sessionID('VDROP'))
        self.assertEqual(before + 1, fix._transportViewCount())
        del view
        self.assertEqual(before, fix._transportViewCount())
        del made

    def test_a_failed_constructor_ends_the_views_onCreate_took(self):
        for transport in TRANSPORTS:
            # VB exists already, so a transport with VA and VB makes VA, whose onCreate takes a view of it, and then
            # raises at VB, freeing VA.
            first = 'VB' + transport.__name__
            second = 'VA' + transport.__name__
            holder = transport(App(), fix.MemoryStoreFactory(), settings(transport, first))
            live = fix.Session.lookupSession(sessionID(first))
            app = App(take=True)
            with self.assertRaises(fix.ConfigError, msg=transport.__name__):
                transport(app, fix.MemoryStoreFactory(), settings(transport, second, first))
            self.assertEqual(1, len(app.taken), transport.__name__)
            self.assertEnded(app.taken[0], transport.__name__)
            self.assertIsNone(fix.Session.lookupSession(sessionID(second)), transport.__name__)
            # A view of a session that still exists is left alone.
            self.assertEqual(first, live.getSessionID().getSenderCompID().getValue(), transport.__name__)
            del holder
            gc.collect()
            self.assertEnded(live, transport.__name__)

    def test_what_a_transport_has_is_made_until_it_is_deleted(self):
        gc.collect()
        before = fix._madeCount()
        for transport in TRANSPORTS:
            made = transport(App(), fix.MemoryStoreFactory(), settings(transport, 'VM' + transport.__name__))
            # Its session and its log, and nothing else.
            self.assertEqual(before + 2, fix._madeCount(), transport.__name__)
            made.close()
            self.assertEqual(before, fix._madeCount(), transport.__name__)
            self.assertEqual(0, fix._markedCount(), transport.__name__)
        for transport in (fix.SocketAcceptor, fix.SocketInitiator):
            made = transport(App(), fix.MemoryStoreFactory(), settings(transport, 'VMD' + transport.__name__))
            self.assertEqual(before + 2, fix._madeCount(), transport.__name__)
            del made
            gc.collect()
            self.assertEqual(before, fix._madeCount(), transport.__name__)
            self.assertEqual(0, fix._markedCount(), transport.__name__)

    def test_what_a_delete_will_free_is_handed_out_only_on_its_thread(self):
        for transport in TRANSPORTS:
            name = transport.__name__
            second = sessionID('VDB' + name)
            factory = ProbingLogFactory()
            made = transport(App(), fix.MemoryStoreFactory(), settings(transport, 'VDA' + name, 'VDB' + name), factory)
            factory.probe = lambda: (fix._markedCount(), fix.Session.lookupSession(second),
                                     elsewhere(lambda: fix.Session.lookupSession(second)))
            made.close()
            marked, own, other = factory.seen
            self.assertGreater(marked, 0, name)
            self.assertIsInstance(own, fix.Session, f'{name}: the deleting thread')
            self.assertEnded(own, name)
            self.assertIsNone(other, f'{name}: another thread')
            self.assertEqual(0, fix._markedCount(), name)

    def test_what_a_constructor_is_making_is_handed_out_only_on_its_thread(self):
        def each(id):
            return (fix.Session.lookupSession(id), elsewhere(lambda: fix.Session.lookupSession(id)),
                    elsewhere(lambda: fix.Session.registerSession(id)))

        for transport in TRANSPORTS:
            name = transport.__name__
            # VCB exists already, so a transport with VCA and VCB makes VCA and then raises at VCB, freeing VCA.
            existing, making = 'VCB' + name, 'VCA' + name
            holder = transport(App(), fix.MemoryStoreFactory(), settings(transport, existing))
            app = App(onCreated=each)
            with self.assertRaises(fix.ConfigError, msg=name):
                transport(app, fix.MemoryStoreFactory(), settings(transport, making, existing))
            [(own, other, registered)] = app.seen
            self.assertIsInstance(own, fix.Session, f'{name}: the constructor\'s thread')
            self.assertEnded(own, name)
            self.assertIsNone(other, f'{name}: another thread')
            self.assertIsNone(registered, f'{name}: registered on another thread')
            self.assertEqual(0, fix._toldCount(), name)
            # One that returns: from then on, what it made is handed out on any thread, and was not registered meanwhile.
            app = App(onCreated=each)
            made = transport(app, fix.MemoryStoreFactory(), settings(transport, making))
            [(own, other, registered)] = app.seen
            self.assertIsInstance(own, fix.Session, f'{name}: the constructor\'s thread')
            self.assertIsNone(other, f'{name}: another thread')
            self.assertIsNone(registered, f'{name}: registered on another thread')
            self.assertFalse(fix.Session.isSessionRegistered(sessionID(making)), f'{name}: left registered')
            self.assertEqual(0, fix._toldCount(), name)
            view = elsewhere(lambda: fix.Session.lookupSession(sessionID(making)))
            self.assertEqual(making, view.getSessionID().getSenderCompID().getValue(), name)
            made.close()
            self.assertEnded(own, name)
            self.assertEnded(view, name)
            holder.close()

    def test_what_a_constructor_is_making_is_not_handed_out_to_another(self):
        for transport in TRANSPORTS:
            name = transport.__name__
            making, other = 'VXA' + name, 'VXB' + name
            # While transport makes VXA, another thread makes a SocketInitiator with VXB, whose onCreate looks up both.
            looking = App(onCreated=lambda id: (fix.Session.lookupSession(sessionID(making)),
                                                fix.Session.lookupSession(sessionID(other))))

            def makeOther(id):
                try:
                    return elsewhere(lambda: fix.SocketInitiator(looking, fix.MemoryStoreFactory(),
                                                                 settings(fix.SocketInitiator, other)))
                except Exception as e:  # one a callback lets out ends the process
                    return e

            app = App(onCreated=makeOther)
            made = transport(app, fix.MemoryStoreFactory(), settings(transport, making))
            [second] = app.seen
            self.assertIsInstance(second, fix.SocketInitiator, name)
            [(theirs, its)] = looking.seen
            self.assertIsNone(theirs, f'{name}: the other constructor\'s session')
            self.assertEqual(other, its.getSessionID().getSenderCompID().getValue(), f'{name}: its own session')
            self.assertEqual(0, fix._toldCount(), name)
            second.close()
            made.close()
            self.assertEnded(its, name)

    def test_a_constructor_inside_onCreate_leaves_what_onCreate_was_told_of(self):
        for transport in TRANSPORTS:
            name = transport.__name__
            making, inner = 'VNA' + name, 'VNB' + name
            innerApp = App(take=True)
            made = []

            # From transport's onCreate, makes a SocketInitiator with VNB on the same thread, then looks VNA up again.
            def makeInner(id):
                try:
                    made.append(fix.SocketInitiator(innerApp, fix.MemoryStoreFactory(),
                                                    settings(fix.SocketInitiator, inner)))
                    return fix._toldCount(), fix.Session.lookupSession(id)
                except Exception as e:  # one a callback lets out ends the process
                    return e

            app = App(onCreated=makeInner)
            made.append(transport(app, fix.MemoryStoreFactory(), settings(transport, making)))
            [(told, again)] = app.seen
            self.assertEqual(1, told, name)
            self.assertEqual(making, again.getSessionID().getSenderCompID().getValue(), name)
            [taken] = innerApp.taken
            self.assertEqual(inner, taken.getSessionID().getSenderCompID().getValue(), name)
            self.assertEqual(0, fix._toldCount(), name)
            for each in made:
                each.close()
            self.assertEnded(again, name)
            self.assertEnded(taken, name)

    def test_a_view_is_handed_out_only_as_what_is_made_there(self):
        def kinds(view):
            """Whether view may be handed out here as a session's view, and as a transport log's."""
            return fix._mayKeep(view, True), fix._mayKeep(view, False)

        for transport in TRANSPORTS:
            name = transport.__name__
            sender = 'VT' + name
            # On the constructor's thread, the session it is making only as a session.
            app = App(onCreated=lambda id: kinds(fix.Session.lookupSession(id)))
            made = transport(app, fix.MemoryStoreFactory(), settings(transport, sender))
            self.assertEqual([(True, False)], app.seen, f'{name}: from onCreate')
            # Once made: a session only as a session, and the transport's log only as a log.
            self.assertEqual((True, False), kinds(made.getSession(sessionID(sender))), f'{name}: its session')
            self.assertEqual((False, True), kinds(made.getLog()), f'{name}: its log')
            made.close()

    def test_a_lookup_whose_session_is_freed_before_its_view_is_kept_returns_None(self):
        lookups = {'lookupSession': lambda sender: fix.Session.lookupSession(sessionID(sender)),
                   'lookupSession(string)': lambda sender: fix.Session.lookupSession(header(sender), False),
                   'registerSession': lambda sender: fix.Session.registerSession(sessionID(sender))}
        self.addCleanup(fix._beforeNextKeep, None)
        for transport in (fix.SocketAcceptor, fix.SocketInitiator):
            for i, (name, lookup) in enumerate(lookups.items()):
                what = f'{transport.__name__}: {name}'
                sender = f'VO{i}{transport.__name__}'
                # Closed there.
                made = transport(App(), fix.MemoryStoreFactory(), settings(transport, sender))
                fix._beforeNextKeep(made.close)
                self.assertIsNone(lookup(sender), f'{what}, closed')
                self.assertIsNone(fix.Session.lookupSession(sessionID(sender)), f'{what}: closed')
                self.assertFalse(fix.Session.isSessionRegistered(sessionID(sender)), f'{what}: left registered')
                # Its last reference let go there.
                held = [transport(App(), fix.MemoryStoreFactory(), settings(transport, sender))]
                fix._beforeNextKeep(lambda: (held.clear(), gc.collect()))
                self.assertIsNone(lookup(sender), f'{what}, let go')
                self.assertIsNone(fix.Session.lookupSession(sessionID(sender)), f'{what}: let go')
                # Nothing there: a view.
                made = transport(App(), fix.MemoryStoreFactory(), settings(transport, sender))
                fix._beforeNextKeep(lambda: None)
                view = lookup(sender)
                self.assertEqual(sender, view.getSessionID().getSenderCompID().getValue(), what)
                made.close()
                self.assertEnded(view, what)

    def test_a_constructors_lookup_whose_session_is_freed_before_its_view_is_kept_returns_None(self):
        # A thread inside a transport's constructor is let off only for the sessions its own onCreate was told of.
        self.addCleanup(fix._beforeNextKeep, None)
        other = fix.SocketAcceptor(App(), fix.MemoryStoreFactory(), settings(fix.SocketAcceptor, 'VXO'))

        def closingOther(id):
            fix._beforeNextKeep(lambda: elsewhere(other.close))
            return fix.Session.lookupSession(sessionID('VXO')), fix.Session.lookupSession(id)

        app = App(onCreated=closingOther)
        made = fix.SocketAcceptor(app, fix.MemoryStoreFactory(), settings(fix.SocketAcceptor, 'VXN'))
        [(closed, own)] = app.seen
        self.assertIsNone(closed)
        self.assertIsNone(fix.Session.lookupSession(sessionID('VXO')))
        self.assertEqual('VXN', own.getSessionID().getSenderCompID().getValue())
        made.close()
        self.assertEnded(own)

    def test_a_script_log_is_returned_itself(self):
        # A Log a Python LogFactory made is the script's own object, which outlives the transport: not a view.
        factory = CountingLogFactory()
        made = fix.SocketAcceptor(App(), fix.MemoryStoreFactory(), settings(fix.SocketAcceptor, 'VLOG'), factory)
        log = made.getLog()
        self.assertTrue(any(log is created for created in factory.logs))
        del made
        gc.collect()
        self.assertNotEqual(0, int(log.this))
        log.onEvent('after')
        self.assertIn('after', log.events)

    def test_session_settings_are_a_copy(self):
        made = fix.SocketInitiator(App(), fix.MemoryStoreFactory(), settings(fix.SocketInitiator, 'VSET'))
        dictionary = made.getSessionSettings(sessionID('VSET'))
        self.assertTrue(dictionary.thisown)
        self.assertIsNone(made.getSessionSettings(sessionID('VNONE')))
        del made
        gc.collect()
        self.assertEqual('VSET', dictionary.getString('SenderCompID'))

    def test_what_a_transport_was_made_with_is_returned_itself(self):
        for transport in TRANSPORTS:
            sender = 'VW' + transport.__name__
            app, store = App(), fix.MemoryStoreFactory()
            made = transport(app, store, settings(transport, sender))
            self.assertIs(app, made.getApplication(), transport.__name__)
            self.assertIs(store, made.getMessageStoreFactory(), transport.__name__)
            del made

    def test_what_a_session_holds_of_its_transport_is_not_wrapped(self):
        # Each returned an opaque view of the session's state, freed with the transport.
        for name in ('getStore', 'getLog', 'getDataDictionaryProvider', 'getLogonTime', 'getAllowedRemoteAddresses'):
            self.assertFalse(hasattr(fix.Session, name), name)


if __name__ == '__main__':
    unittest.main()
