import os
import subprocess
import sys
import time
import unittest


# A transport left running between calls -- started, blocked, or a threaded initiator polled -- whose program drops it
# or ends without stopping it (#241, #263). Its engine threads use it until a stop() joins them, but the binding held
# it only through the program's references: when the last went, by a drop or at exit, the transport was freed under
# those threads (ASan: heap-use-after-free; SIGSEGV, SIGABRT or "double free" without it). The binding now holds a
# running transport until a stop() releases it, and its atexit hook stops one still running at exit, gracefully,
# waiting a bounded time. Each case runs in a process of its own; RunningChild.py describes them.
class RunningTestCase(unittest.TestCase):

    def child(self, mode, kind, how='start'):
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'RunningChild.py')
        began = time.monotonic()
        result = subprocess.run([sys.executable, script, mode, kind, how], stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, errors='replace', timeout=120)
        output = result.stdout
        self.assertEqual(0, result.returncode, output)
        for text in ('FATAL', 'terminate called', 'pure virtual', 'Fatal Python error', 'Sanitizer', 'Traceback'):
            self.assertNotIn(text, output)
        self.assertIn('logged_on=True', output)
        self.assertIn('main_ends', output)
        return output, time.monotonic() - began

    def dropped(self, kind, how='start'):
        output, _ = self.child('drop', kind, how)
        self.assertIn('alive_after_drop=True', output)     # held: the drop did not free it
        self.assertIn('answered_after_drop=True', output)  # and it still runs the session
        self.assertIn('stopped_at_exit=True', output)      # until the exit hook stops it
        self.assertIn('peer_saw_logout=True', output)      # gracefully
        self.assertNotIn('still stopping at exit', output)

    def exited(self, kind, how='start'):
        output, _ = self.child('exit', kind, how)
        self.assertIn('stopped_at_exit=True', output)
        self.assertIn('peer_saw_logout=True', output)
        self.assertNotIn('still stopping at exit', output)

    def test_a_started_acceptor_dropped(self):
        self.dropped('acceptor')

    def test_a_started_threaded_acceptor_dropped(self):
        self.dropped('threaded_acceptor')

    def test_a_started_initiator_dropped(self):
        self.dropped('initiator')

    def test_a_started_threaded_initiator_dropped(self):
        self.dropped('threaded_initiator')

    def test_a_polled_threaded_initiator_dropped(self):
        self.dropped('threaded_initiator', 'poll')

    def test_a_started_acceptor_at_exit(self):
        self.exited('acceptor')

    def test_a_started_threaded_acceptor_at_exit(self):
        self.exited('threaded_acceptor')

    def test_a_started_initiator_at_exit(self):
        self.exited('initiator')

    def test_a_started_threaded_initiator_at_exit(self):
        self.exited('threaded_initiator')

    def test_a_polled_threaded_initiator_at_exit(self):
        self.exited('threaded_initiator', 'poll')

    def test_a_stopped_transport_is_released(self):
        for kind in ('acceptor', 'threaded_initiator'):
            with self.subTest(kind=kind):
                output, _ = self.child('stop_then_drop', kind)
                self.assertIn('stopped=True', output)
                self.assertIn('alive_after_drop=False', output)

    def test_a_refused_start_leaves_the_transport_held(self):
        output, _ = self.child('refused_start', 'acceptor')
        self.assertIn('refused=True', output)
        self.assertIn('alive_after_drop=True', output)
        self.assertIn('answered_after_drop=True', output)

    def test_a_stop_from_the_transports_own_callback_leaves_it_held(self):
        # That stop() cannot join the thread it runs on, which goes on running the callback; a stop() made elsewhere
        # -- here the exit hook's -- releases it.
        output, _ = self.child('callback_stop', 'acceptor')
        self.assertIn('stopped_in_callback=True', output)
        self.assertIn('callback_done=True', output)
        self.assertIn('alive_after_drop=True', output)
        self.assertIn('stopped_at_exit=True', output)

    # A threaded acceptor's block() returns once its listeners are started, the acceptor running (#263).
    def test_a_blocked_threaded_acceptor_dropped(self):
        self.dropped('threaded_acceptor', 'block')

    def test_a_blocked_threaded_acceptor_at_exit(self):
        self.exited('threaded_acceptor', 'block')

    def test_a_stopped_blocked_threaded_acceptor_is_released(self):
        output, _ = self.child('stop_then_drop', 'threaded_acceptor', 'block')
        self.assertIn('block_returned_running=True', output)
        self.assertIn('stopped=True', output)
        self.assertIn('alive_after_drop=False', output)

    def test_a_stop_from_a_connection_threads_callback_leaves_a_blocked_transport_held(self):
        # That stop() cannot join the connection thread it runs on, which runs on in the callback; a threaded
        # initiator's block() returns meanwhile. It pins the transport until a stop() made elsewhere -- here the exit
        # hook's -- has joined that thread (#263).
        for kind in ('threaded_initiator', 'threaded_acceptor'):
            with self.subTest(kind=kind):
                output, _ = self.child('callback_stop_linger', kind, 'block')
                self.assertIn('stopped_in_callback=True', output)
                self.assertIn('pinned_before_drop=True', output)
                self.assertIn('alive_after_drop=True', output)
                self.assertIn('callback_done=True', output)
                self.assertIn('stopped_at_exit=True', output)

    def test_a_stop_from_a_connection_threads_callback_pins_before_block_returns(self):
        # The stop() joins a second session's thread, busy in a callback for 4 s, so block() -- which returns once it
        # sees the initiator stopped -- returns long before that stop() does. The pin is taken before the engine
        # stops anything, so block() never returns with the transport held by nothing but that call (#263).
        output, _ = self.child('race', 'threaded_initiator', 'block')
        self.assertIn('busy_started=True', output)
        self.assertIn('block_returned=True', output)
        self.assertIn('stop_returned_before_block=False', output)  # the window this is about: block() came first
        self.assertIn('pinned_at_block_return=True', output)
        self.assertIn('alive_after_drop=True', output)
        self.assertIn('callback_done=True', output)
        self.assertIn('stopped_at_exit=True', output)

    def test_a_stop_from_a_callback_on_the_block_callers_thread_does_not_pin(self):
        # A reactor transport's block() delivers its callbacks on the caller's thread. A stop() from one of them ends
        # that call, after which nothing of the transport runs: it is not pinned, and the drop frees it (#263).
        for kind in ('acceptor', 'initiator'):
            with self.subTest(kind=kind):
                output, _ = self.child('callback_stop', kind, 'block')
                self.assertIn('stopped_in_callback=True', output)
                self.assertIn('block_returned=True', output)
                self.assertIn('pinned_before_drop=False', output)
                self.assertIn('alive_after_drop=False', output)

    def test_a_callback_parked_at_exit_delays_the_exit_by_the_bound_only(self):
        for kind in ('acceptor', 'threaded_acceptor'):
            with self.subTest(kind=kind):
                output, elapsed = self.child('parked', kind)
                self.assertIn('parked=True', output)
                self.assertIn('1 running transport(s) still stopping at exit after 2 s', output)
                self.assertLess(elapsed, 30, output)


if __name__ == '__main__':
    unittest.main()
