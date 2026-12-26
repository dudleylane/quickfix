import os
import subprocess
import sys
import unittest


# A process made with fork has copies of the program's transports, which share their connections and their listener. Its
# exit hook stopped and deleted them, which shut those down for the program too (#337). They are left alone, unless the
# new process is the one that runs them. Each case runs ForkChild.py, which describes the modes, in a process of its
# own.
class ForkTestCase(unittest.TestCase):

    def child(self, mode):
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'ForkChild.py')
        result = subprocess.run([sys.executable, script, mode], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, errors='replace', timeout=120)
        output = result.stdout
        self.assertEqual(0, result.returncode, output)
        self.assertNotIn('Sanitizer', output)
        lines = dict(line.split('=', 1) for line in output.splitlines() if '=' in line)
        self.assertEqual('True', lines.get('logged_on'), output)
        self.assertEqual('0', lines.get('forked'), output)
        self.assertEqual('True', lines.get('quickly'), output)
        self.assertEqual('true', lines.get('end'), output)
        return lines, output

    # The program's sessions still carry a message, and its port still takes a connection.
    def checkUntouched(self, mode):
        lines, output = self.child(mode)
        self.assertNotIn('forked_logout', lines, output)
        self.assertEqual('True', lines.get('delivered'), output)
        self.assertEqual('0', lines.get('logouts'), output)
        self.assertEqual('True', lines.get('listening'), output)
        return lines, output

    def test_a_forked_process_ends_while_the_program_runs_reactors(self):
        lines, output = self.checkUntouched('reactor')
        self.assertEqual('2', lines.get('refused'), output)

    def test_a_forked_process_ends_while_the_program_runs_threaded_transports(self):
        self.checkUntouched('threaded')

    def test_a_forked_process_ends_while_the_program_polls(self):
        self.checkUntouched('poll')

    def test_a_forked_process_collects_its_copies(self):
        self.checkUntouched('collect')

    def test_a_forked_process_stops_and_closes_its_copies(self):
        self.checkUntouched('close')

    # A polled transport has no thread, so it runs on in whichever process polls it.
    def test_a_forked_process_goes_on_polling_a_transport(self):
        lines, output = self.child('handover')
        self.assertEqual('True', lines.get('logged_out'), output)
        self.assertEqual('true', lines.get('forked_logout'), output)

    # Made by the program, but run by the forked process, whose exit hook therefore stops it.
    def test_a_transport_the_forked_process_runs_is_its_own(self):
        lines, output = self.child('takeover')
        self.assertEqual('True', lines.get('logged_out'), output)
        self.assertEqual('true', lines.get('forked_logout'), output)


if __name__ == '__main__':
    unittest.main()
