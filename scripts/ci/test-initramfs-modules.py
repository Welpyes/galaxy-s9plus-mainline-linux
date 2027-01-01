#!/usr/bin/env python3
"""Test release-specific module migration without mounting or flashing anything."""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

PROJECT = Path(__file__).resolve().parents[2]
RELEASE = '7.3.11-star2lte-tty'


class InstallTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.work = Path(self.temp.name)
        self.kit = self.work / 'kit'
        self.root = self.work / 'root'
        self.modules = self.root / 'usr/lib/modules'
        self.bin = self.work / 'bin'
        self.bin.mkdir()
        self.directory = self.kit / RELEASE
        self.directory.mkdir(parents=True)
        (self.directory / 'driver.ko').write_bytes(b'verified fixture')
        (self.directory / 'modules.dep').write_text('driver.ko:\n')
        (self.kit / 'release').write_text(RELEASE + '\n')
        self.manifest = ''.join(
            f'{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.relative_to(self.kit)}\n'
            for p in sorted(self.directory.iterdir()))
        (self.kit / 'SHA256SUMS').write_text(self.manifest)
        self.wrapper('uname', f'printf "%s\\n" "{RELEASE}"\n')
        self.old = self.modules / (RELEASE + '-dirty')
        self.old.mkdir(parents=True)
        (self.old / 'keep').write_text('rollback')
        self.env = dict(os.environ, PATH=f'{self.bin}:{os.environ["PATH"]}')

    def wrapper(self, name, body):
        path = self.bin / name
        path.write_text('#!/bin/sh\n' + body)
        path.chmod(0o755)

    def run_install(self):
        return subprocess.run(['/bin/sh', PROJECT / 'device/mainline-install-modules',
                               self.kit, self.root], env=self.env,
                              capture_output=True, text=True, timeout=10)

    def test_installs_and_keeps_rollback(self):
        result = self.run_install()
        self.assertEqual(result.returncode, 0, result.stderr)
        subprocess.run(['sha256sum', '-c', self.kit / 'SHA256SUMS'], cwd=self.modules,
                       check=True, capture_output=True)
        self.assertEqual((self.old / 'keep').read_text(), 'rollback')
        self.assertFalse(list(self.modules.glob('.s9p-modules-*')))

    def test_preserves_later_module_changes(self):
        self.assertEqual(self.run_install().returncode, 0)
        target = self.modules / RELEASE / 'driver.ko'
        target.write_text('owner installed a newer driver')
        self.assertEqual(self.run_install().returncode, 0)
        self.assertEqual(target.read_text(), 'owner installed a newer driver')

    def test_corrupt_kit_does_not_write_userdata(self):
        (self.directory / 'driver.ko').write_bytes(b'corrupt')
        self.assertNotEqual(self.run_install().returncode, 0)
        self.assertFalse((self.modules / RELEASE).exists())
        self.assertEqual((self.old / 'keep').read_text(), 'rollback')

    def test_wrong_kernel_does_not_write_userdata(self):
        self.wrapper('uname', 'echo another-release\n')
        self.assertNotEqual(self.run_install().returncode, 0)
        self.assertFalse((self.modules / RELEASE).exists())

    def test_copy_failure_cleans_partial_directory(self):
        self.wrapper('cp', 'mkdir -p "$3"; touch "$3/partial"; exit 1\n')
        self.assertNotEqual(self.run_install().returncode, 0)
        self.assertFalse((self.modules / RELEASE).exists())
        self.assertFalse(list(self.modules.glob('.s9p-modules-*')))
        self.assertEqual((self.old / 'keep').read_text(), 'rollback')

    def test_rename_failure_cleans_partial_directory(self):
        self.wrapper('mv', 'exit 1\n')
        self.assertNotEqual(self.run_install().returncode, 0)
        self.assertFalse((self.modules / RELEASE).exists())
        self.assertFalse(list(self.modules.glob('.s9p-modules-*')))


if __name__ == '__main__':
    unittest.main()
