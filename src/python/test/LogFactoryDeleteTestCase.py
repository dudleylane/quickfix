import os
import subprocess
import sys
import unittest


# Since #205 a script LogFactory's Log is kept and handed back to destroy by identity, but the C++ director behind the
# proxy was never deleted -- it leaked after destroy (#213). The fix gives the proxy back the ownership create took,
# on the release that drops the keep, so collecting it deletes the director. Each case runs in a process of its own.
class LogFactoryDeleteTestCase(unittest.TestCase):

    def child(self, mode, timeout=60):
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'LogFactoryDeleteChild.py')
        result = subprocess.run([sys.executable, script, mode], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=timeout)
        self.assertNotIn('Sanitizer', result.stdout)
        self.assertEqual(0, result.returncode, result.stdout)
        lines = dict(line.split('=', 1) for line in result.stdout.splitlines() if '=' in line)
        self.assertEqual('true', lines.get('survived'), result.stdout)
        return lines, result.stdout

    @staticmethod
    def thisowns(lines):
        raw = lines.get('thisown_values', '')
        return [v == 'True' for v in raw.split(',')] if raw else []

    # A distinct Log per create: every destroy is that Log's last release, so the binding re-owns each proxy and its
    # collection deletes the director. Unfixed: the proxy stays disowned, so every value is False.
    def test_a_distinct_log_is_reowned_at_destroy(self):
        lines, output = self.child('thisown_distinct')
        owns = self.thisowns(lines)
        self.assertGreaterEqual(len(owns), 2, output)
        self.assertTrue(all(owns), output)

    # One Log for every create: only the last destroy drops the keep, so only it re-owns the proxy (the single
    # director is deleted once). Unfixed: every value is False.
    def test_a_shared_log_is_reowned_only_on_the_last_destroy(self):
        lines, output = self.child('thisown_shared')
        owns = self.thisowns(lines)
        self.assertGreaterEqual(len(owns), 2, output)
        self.assertEqual(1, sum(owns), output)       # exactly one re-own
        self.assertTrue(owns[-1], output)            # and it is the last release
        self.assertFalse(any(owns[:-1]), output)

    # A factory forwarding to an inner C++ ScreenLogFactory returns a Log it never owned: the binding must NOT re-own
    # it (swig_release_ownership gives 0), or its collection would double-free the inner factory's Log. No value is
    # ever True, and under ASan the run is clean.
    def test_a_delegated_log_is_not_reowned(self):
        lines, output = self.child('thisown_delegating')
        owns = self.thisowns(lines)
        self.assertGreaterEqual(len(owns), 2, output)
        self.assertFalse(any(owns), output)

    # The C++ director is deleted after destroy, so in-use bytes do not grow across many transports. (mallinfo2 reads
    # the C allocator, which ASan replaces, so this bites only on the plain leg; the plain run leaks ~430 B/transport
    # unfixed, three Logs.) No lower floor -- it would fail under ASan where mallinfo2 sees nothing.
    def test_distinct_logs_do_not_leak(self):
        lines, output = self.child('heap_distinct', timeout=180)
        self.assertLess(int(lines.get('heap_delta', '0')), 50000, output)

    def test_a_shared_log_does_not_leak(self):
        lines, output = self.child('heap_shared', timeout=180)
        self.assertLess(int(lines.get('heap_delta', '0')), 50000, output)


if __name__ == '__main__':
    unittest.main()
