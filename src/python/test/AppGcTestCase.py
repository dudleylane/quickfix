import os
import subprocess
import sys
import unittest


# Runs AppGcChild.py in a process of its own, once for each way a transport with a session LOGGED ON is collected,
# so that a crash -- which is what ~Acceptor's onLogout on a freed application was before the finalizer (#204) --
# is a failure here rather than the end of the suite. On master the drop_appcycle, the two incallback and the
# exit_appcycle cases crash in FIX::Session::disconnect(); the finalizer (Acceptor.__del__) makes them tear down
# cleanly. The incallback cases collect the dropped transport from inside another transport's callback, where a
# finalizer built on public close() would refuse (#207) and leave the crash; the finalizer's internal destroy does
# not refuse, and incallback_threaded runs it on an engine callback thread.
class AppGcTestCase(unittest.TestCase):

    def child(self, mode):
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'AppGcChild.py')
        result = subprocess.run([sys.executable, script, mode], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=120)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertNotIn('Sanitizer', result.stdout)
        lines = dict(line.split('=', 1) for line in result.stdout.splitlines() if '=' in line)
        self.assertEqual('true', lines.get('end'), result.stdout)
        return lines, result.stdout

    # A logged-on acceptor collected: the finalizer logs the session out on a live application, unregisters it, and
    # the application is then collected -- no crash, no leak.
    def collectedLoggedOut(self, mode):
        lines, output = self.child(mode)
        self.assertEqual('1', lines.get('logon'), output)
        self.assertEqual('1', lines.get('logout'), output)
        self.assertEqual('False', lines.get('registered'), output)
        self.assertEqual('False', lines.get('app_alive'), output)
        return lines, output

    # The #204 case: an application that refers to its transport, a session logged on, dropped. The cyclic GC
    # collects the cycle; on master ~Acceptor's onLogout reached the freed application proxy. The finalizer runs
    # before tp_clear, so onLogout reaches a live application.
    def test_an_application_that_refers_to_its_transport_is_collected_cleanly(self):
        self.collectedLoggedOut('drop_appcycle')

    # No app->transport reference: refcounting already tore this down before any cyclic GC, firing onLogout on the
    # live application; the finalizer runs that same destroy instead, once.
    def test_an_application_dropped_while_logged_on_is_collected_cleanly(self):
        self.collectedLoggedOut('drop_nocycle')

    # stop() on the poll() path defers the drain (#203) and nothing polls after, so the session is still logged on
    # when the transport is collected.
    def test_an_application_stopped_without_draining_then_dropped_is_collected_cleanly(self):
        self.collectedLoggedOut('stop_drop_nocycle')

    # A GC firing the finalizer while an unrelated transport's callback is on the stack: public close() would
    # refuse there (#207) and leave the crash; the finalizer's internal destroy does not refuse. logout_before_gc
    # proves the transport was torn down inside that callback, not by the parent's later collect().
    def test_a_logged_on_acceptor_collected_inside_another_callback_is_collected_cleanly(self):
        lines, output = self.collectedLoggedOut('incallback')
        self.assertEqual('1', lines.get('logout_before_gc'), output)

    # The same, with the other transport threaded, so the finalizer runs on an engine callback thread.
    def test_the_same_with_the_finalizer_on_an_engine_callback_thread(self):
        lines, output = self.collectedLoggedOut('incallback_threaded')
        self.assertEqual('1', lines.get('logout_before_gc'), output)

    # An initiator's destructor calls no onLogout, so it is not finalized; its application is still collected.
    def test_a_logged_on_initiator_is_not_finalized_and_is_collected(self):
        lines, output = self.child('drop_initiator')
        self.assertEqual('0', lines.get('logout'), output)
        self.assertEqual('False', lines.get('registered'), output)
        self.assertEqual('False', lines.get('app_alive'), output)

    # An appcycle, logged on, left alive to the interpreter's exit: on master it crashed during shutdown; the
    # finalizer tears it down. The parent asserts the process exits 0 with no sanitizer report.
    def test_an_application_referring_to_its_transport_left_for_the_exit(self):
        lines, output = self.child('exit_appcycle')
        self.assertEqual('1', lines.get('logon'), output)

    # A transport whose construction fails: the finalizer runs on a proxy that never finished and must be a no-op.
    def test_a_half_constructed_transport_finalizes_cleanly(self):
        lines, output = self.child('half_constructed')
        self.assertEqual('ConfigError', lines.get('construction_failed'), output)


if __name__ == '__main__':
    unittest.main()
