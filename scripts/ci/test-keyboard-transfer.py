#!/usr/bin/env python3
"""Exercise the serial transfer under Bash job control without installing files."""
import base64
import hashlib
import os
from pathlib import Path
import pty
import runpy
import shlex
import tempfile
import unittest
from unittest.mock import patch


installer = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'install-usb-keyboard.py'))


class TransferTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        # A pair of pipes or a PTY without a controlling terminal misses
        # SIGTTIN when a background process tries to read the login TTY.
        self.pid, self.fd = pty.fork()
        if not self.pid:
            os.chdir(tmp.name)
            os.execve('/bin/bash', ['bash', '--noprofile', '--norc', '-i'],
                      {'PS1': 'test# ', 'TERM': 'dumb', 'PATH': '/usr/bin:/bin'})
        self.addCleanup(os.waitpid, self.pid, 0)
        self.addCleanup(os.close, self.fd)
        installer['wait_for'](self.fd, b'test# ', 5, quiet=True)
        self.assertEqual(os.tcgetpgrp(self.fd), self.pid)

    def run_receiver(self, command, packets):
        script = f'set -eu; stty -echo; {command}'
        line = f"bash -c {shlex.quote(script)} && echo S9P_''INSTALLED || echo S9P_''INSTALL_FAILED\r"
        installer['send'](self.fd, line.encode())
        return installer['send_packets'](self.fd, packets)

    def test_round_trip(self):
        archive = bytes(range(256)) * 323
        data = base64.b64encode(archive)
        packets = [data[i:i + 1024] for i in range(0, len(data), 1024)]
        command = installer['receiver'](len(packets), hashlib.sha256(archive).hexdigest())
        self.assertTrue(self.run_receiver(command, packets))
        self.assertEqual((self.root / 'kit.tar.xz').read_bytes(), archive)

    def test_receiver_exits_after_first_packet(self):
        command = 'echo S9P_SEND:0:; IFS= read -rt 5 packet; echo "$packet" > first; exit 1'
        with patch('os.write', wraps=os.write) as write:
            self.assertFalse(self.run_receiver(command, [b'YQ==', b'Yg==']))
            sent = [call.args[1] for call in write.call_args_list if call.args[0] == self.fd]
        self.assertEqual(sent[1:], [b': YQ==\n'])
        self.assertEqual((self.root / 'first').read_bytes(), b': YQ==\n')

    def test_corrupted_transfer(self):
        command = installer['receiver'](1, hashlib.sha256(b'a').hexdigest())
        self.assertFalse(self.run_receiver(command, [b'Yg==']))


if __name__ == '__main__':
    unittest.main()
