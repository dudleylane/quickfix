#!/usr/bin/env python3
"""Drives the interactive tradeclient example through one limit order per FIX
version and waits for an ExecutionReport for each (#114), after one order whose
quantity is a word. Used by runexamples.sh.

    examples_driver.py TRADECLIENT CFG TARGET VERSIONS [SSL-MODE]

VERSIONS are tradeclient's menu digits: 1 FIX.4.0 ... 5 FIX.4.4, 6 FIXT.1.1.
Every prompt is answered by its name, so the order in which a version asks
for its fields does not matter. Exits 0 only if every order was answered, the
word cost its own order alone, and tradeclient ended when it was told to (#320).

tradeclient's menu and prompts come from one thread, its messages, logons and
log lines from the engine's, and all share one console. A line written in
several pieces can therefore arrive with another thread's text inside it, so
each text looked for here is one that is written in one piece (#319).
"""

import os
import re
import select
import subprocess
import sys
import time

TIMEOUT = 20


def main(argv):
    tradeclient, cfg, target, versions = argv[1:5]
    args = [tradeclient, cfg] + argv[5:6]
    client = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              bufsize=0, cwd=os.path.dirname(os.path.abspath(cfg)) + '/..')
    seen = b''

    def read_until(pattern, timeout=TIMEOUT):
        nonlocal seen
        deadline = time.time() + timeout
        while time.time() < deadline:
            match = pattern.search(seen)
            if match:
                return match
            ready, _, _ = select.select([client.stdout], [], [], 0.2)
            if ready:
                chunk = os.read(client.stdout.fileno(), 65536)
                if not chunk:
                    break
                seen += chunk
        return pattern.search(seen)

    def answer(text):
        client.stdin.write((text + '\n').encode())
        client.stdin.flush()

    def failed(text):
        """Says what failed, and shows all tradeclient has written since the last prompt that was answered."""
        print(f'{text}. tradeclient wrote:')
        print(seen.replace(b'\x01', b'|').decode('ascii', 'backslashreplace'))

    def order(version, clordid, quantity):
        """Answers the prompts of one limit order, up to the last, or to the quantity if that is no number."""
        nonlocal seen
        last = b'Send order' if quantity.isdigit() else b'OrderQty: '
        # The last two are followed by "?: ", a piece of its own.
        replies = {
            b'Action: ': '1', b'BeginString: ': version, b'ClOrdID: ': clordid, b'Symbol: ': 'IBM', b'Side: ': '1',
            b'OrdType: ': '2', b'OrderQty: ': quantity, b'TimeInForce: ': '1', b'Price: ': '10', b'StopPx: ': '10',
            b'SenderCompID: ': 'CLIENT1', b'TargetCompID: ': target, b'Use a TargetSubID': 'N', b'Send order': 'Y',
        }
        prompt = re.compile(b'|'.join(replies))
        while (match := read_until(prompt)) and match.group(0) in replies:
            seen = seen[match.end():]
            answer(replies.pop(match.group(0)))
            if match.group(0) == last:
                return True
        return False  # it stopped asking, or asked again for what it has: the order ended without the last prompt

    def stopped(text):
        failed(text)
        client.kill()
        client.wait()
        return 1

    # Every session of the requested versions logs on before an order goes out. One sent earlier is only stored, and
    # tradeclient never resends it: its toApp() refuses a possible duplicate.
    if not read_until(re.compile(rb'(?:Logon - .*?){%d}' % len(versions), re.DOTALL), 30):
        return stopped(f'FAILED: {seen.count(b"Logon - ")} of {len(versions)} sessions logged on')

    # A word where a number is asked for ends that order, and the menu comes back: once, to wait for the next reply.
    if not order(versions[0], 'WORD', 'ten'):
        return stopped('FAILED, tradeclient did not ask for OrderQty')
    if not read_until(re.compile(rb'Action: ')):
        return stopped('FAILED, no menu after a word typed for OrderQty')
    if read_until(re.compile(rb'Action: .*Action: ', re.DOTALL), 0.5):
        return stopped('FAILED, the menu again and again after a word typed for OrderQty')

    failures = 0
    for version in versions:
        clordid = f'ORDER{version}{int(time.time() * 1000) % 100000}'
        if not order(version, clordid, '100'):
            return stopped(f'{version}: FAILED, tradeclient did not ask for all of the order')
        # The application's copy of the reply, without the "IN: " that is written before it: the log's copy has | for
        # the separator, and reaches the console even if the application never sees the message.
        report = re.compile(rb'\x0135=8\x01[^\n]*\x0111=' + clordid.encode() + rb'\x01')
        if read_until(report):
            print(f'{version}: ExecutionReport for {clordid}')
        else:
            failed(f'{version}: FAILED, no ExecutionReport for {clordid}')
            failures += 1

    # Its two ways out: "5) Quit", which the TLS runs take, and the end of its input.
    read_until(re.compile(rb'Action: '))
    if argv[5:]:
        answer('5')
    client.stdin.close()
    try:
        status = client.wait(20)
    except subprocess.TimeoutExpired:
        return stopped('FAILED, tradeclient ran on after its input ended')
    if status:
        failed(f'FAILED, tradeclient exited with status {status}')
    return 1 if failures or status else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
