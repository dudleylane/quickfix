import os
import subprocess
import sys
import unittest


# A daemon thread inside a binding call when the program ends (#226). Before Python 3.14, CPython ends a thread that
# takes the GIL once the interpreter has begun finalizing, by an unwind through every frame it is in, and the binding's
# frames turned that into an abort: a catch(...) that stopped it, or a destructor that took the GIL again during it.
# The binding hangs such a thread instead, as 3.14 does itself, and the program exits 0 around it. Each mode runs in a
# process of its own; ExitChild.py describes them.
class ExitTestCase(unittest.TestCase):

    def child(self, mode):
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'ExitChild.py')
        result = subprocess.run([sys.executable, script, mode], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, errors='replace', timeout=120)
        output = result.stdout
        self.assertEqual(0, result.returncode, output)
        for text in ('FATAL', 'terminate called', 'Fatal Python error', 'Sanitizer'):
            self.assertNotIn(text, output)
        self.assertIn('logged_on=True', output)
        self.assertIn('main_ends', output)
        return output

    def test_a_daemon_poll_loop(self):
        self.child('poll')

    def test_a_daemon_block_with_a_callback_due_during_finalization(self):
        output = self.child('block')
        self.assertIn('ready=True', output)
        self.assertIn('112=finalizing', output)  # the engine read it while the interpreter was finalizing
        self.assertIn('del_ends', output)

    def test_a_callback_busy_under_a_daemon_poll_loop(self):
        self.assertIn('busy=onLogon', self.child('busy_poll'))

    def test_a_callback_busy_under_a_daemon_block(self):
        self.assertIn('busy=onLogon', self.child('busy_block'))

    def test_a_callback_busy_under_the_engines_reject_handler(self):
        self.assertIn('busy=toApp', self.child('busy_reject'))


if __name__ == '__main__':
    unittest.main()
