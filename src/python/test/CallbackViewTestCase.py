import os
import subprocess
import sys
import unittest


# A callback's Message is a proxy of the engine's own object, and the views taken from it point into it; the
# engine reuses that object on the next parse and frees its parsed groups, so a proxy or view the script keeps
# past the callback read the next message or freed memory (#199). The binding now ends the proxy and the views
# taken from it when the callback returns, so each raises ReferenceError. The fix is by proxy, not by a group's
# address, so an outbound send that aliases the script's own message leaves the script's own views alone; and the
# proxy stays acyclic, so it dies by refcount when the callback returns rather than leaking until a collection.
# Each mode runs in a process of its own, so a transport left running cannot take the suite down with it, and the
# whole thing runs under the sanitizers in CI's binding job.
class CallbackViewTestCase(unittest.TestCase):

    def child(self, *args):
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'CallbackViewChild.py')
        result = subprocess.run([sys.executable, script, *args], stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, timeout=180)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertNotIn('Sanitizer', result.stdout)
        self.assertNotIn('runtime error', result.stdout)
        lines = dict(line.split('=', 1) for line in result.stdout.splitlines() if '=' in line)
        self.assertEqual('True', lines.get('survived'), result.stdout)
        return lines, result.stdout

    def check_inbound(self, transport):
        # A group view, a view of a group under it, the header, and the message proxy, all kept from the first
        # fromApp, are ended once a second message has reused the engine's object. A deep copy and a getGroup copy
        # taken in the callback are the script's own memory, so they and views of them still read.
        lines, out = self.child('inbound', transport)
        self.assertEqual('True', lines.get('logon'), out)
        for key in ('group_view_ended', 'subgroup_view_ended', 'header_view_ended', 'proxy_ended'):
            self.assertEqual('True', lines.get(key), f'{key}: {out}')
        self.assertEqual('True', lines.get('copy_data_preserved'), out)
        self.assertEqual('True', lines.get('copy_view_works'), out)
        self.assertEqual('True', lines.get('getgroup_copy_view_works'), out)

    def test_inbound_reactor(self):
        self.check_inbound('reactor')

    def test_inbound_threaded(self):
        self.check_inbound('threaded')

    def test_the_proxy_is_acyclic(self):
        # With the cyclic garbage collector disabled, the callback's Message and a view of it, taken in the
        # callback and not otherwise kept, are reclaimed by reference counting alone the moment it returns.
        lines, out = self.child('acyclic')
        self.assertEqual('True', lines.get('logon'), out)
        self.assertEqual('False', lines.get('gc_enabled'), out)
        self.assertEqual('True', lines.get('message_dead_by_refcount'), out)
        self.assertEqual('True', lines.get('view_dead_by_refcount'), out)

    def test_outbound_aliasing_leaves_the_own_message_alone(self):
        lines, out = self.child('aliasing')
        self.assertEqual('True', lines.get('proxy_differs_from_own'), out)   # a different Python object...
        self.assertEqual('True', lines.get('proxy_aliases_own'), out)        # ...of the script's own C++ message
        self.assertEqual('True', lines.get('own_write_through'), out)
        self.assertEqual('True', lines.get('own_view_survived'), out)
        self.assertEqual('True', lines.get('own_has_no_view_list'), out)
        self.assertEqual('True', lines.get('own_view_survived_second_send'), out)

    def test_nested_callbacks(self):
        lines, out = self.child('nested')
        self.assertEqual('True', lines.get('logon'), out)
        self.assertEqual('True', lines.get('inner_ended_after_it_returned'), out)
        self.assertEqual('True', lines.get('outer_alive_after_inner'), out)
        self.assertEqual('True', lines.get('outer_ended_after_outer_returned'), out)

    def test_ended_on_a_raise_from_toApp(self):
        lines, out = self.child('raise', 'toApp')
        self.assertEqual('True', lines.get('group_view_ended'), out)
        self.assertEqual('True', lines.get('proxy_ended'), out)

    def test_ended_on_a_raise_from_fromApp(self):
        lines, out = self.child('raise', 'fromApp')
        self.assertEqual('True', lines.get('logon'), out)
        self.assertEqual('True', lines.get('group_view_ended'), out)
        self.assertEqual('True', lines.get('proxy_ended'), out)


if __name__ == '__main__':
    unittest.main()
