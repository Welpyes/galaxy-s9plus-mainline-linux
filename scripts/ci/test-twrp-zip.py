#!/usr/bin/env python3
"""Test ZIP construction and recovery safety using regular files, never real devices."""

import contextlib
import fcntl
import gzip
import hashlib
import importlib.util
import io
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile


PROJECT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(PROJECT / 'scripts/build'))
spec = importlib.util.spec_from_file_location('pack_twrp', PROJECT / 'scripts/build/pack_twrp.py')
pack = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pack)
TEMPLATE = (PROJECT / 'scripts/flash/twrp-update-binary.sh').read_text()

# These shims can only write regular fixtures inside TEST_ROOT. Even a broken
# installer cannot reach host block devices. Real dd emulates block-device
# non-truncation on those fixture files.
SHIMS = r'''#!/usr/bin/env python3
import os, pathlib, subprocess, sys, zipfile
root = pathlib.Path(os.environ['TEST_ROOT'])
name = pathlib.Path(sys.argv[0]).name
args = sys.argv[1:]
if name == 'getprop':
    print(os.environ.get('DEVICE', 'star2lte') if args[0] == 'ro.product.device'
          else os.environ.get('TWRP', '3.3.1-0'))
elif name == 'id':
    print(os.environ.get('TEST_UID', '0'))
elif name == 'blockdev':
    print(pathlib.Path(args[1]).stat().st_size)
elif name == 'sync':
    pass
elif name == 'umount':
    if os.environ.get('BUSY_DATA'): sys.exit(1)
    p = root / 'proc/mounts'
    p.write_text(''.join(l for l in p.read_text().splitlines(True) if l.split()[1] != args[0]))
elif name == 'dd':
    values = dict(a.split('=', 1) for a in args)
    for k in ('if', 'of'):
        p = pathlib.Path(values[k])
        assert p.resolve().is_relative_to(root) and p.is_file() and not p.is_block_device(), p
    target = pathlib.Path(values['of'])
    writing = 'dev/block' in str(target)
    if writing:
        with (root / 'writes').open('a') as f: f.write(target.name + '\n')
        if os.environ.get('WRITE_ERROR'): sys.exit(1)
    subprocess.run([os.environ['REAL_DD'], *args, 'conv=notrunc' if writing else 'conv=fsync'], check=True)
    if not writing and os.environ.get('CORRUPT_READBACK'):
        with target.open('r+b') as f: f.write(b'BROKEN')
elif name == 'unzip':
    member = args[-1]
    if os.environ.get('EXTRACT_ERROR') and 'userdata/' in member: sys.exit(1)
    with zipfile.ZipFile(args[-2]) as z: data = z.read(member)
    sys.stdout.buffer.write(data)
else:
    raise AssertionError(name)
'''


class ZipTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.addCleanup(patch.stopall)
        patch.object(pack, 'PROJECT', self.root).start()
        patch.object(pack, 'CHUNK', pack.MIB).start()
        template = self.root / 'scripts/flash/twrp-update-binary.sh'
        template.parent.mkdir(parents=True)
        template.write_text(TEMPLATE)
        self.boot = self.root / 'dist/uniloader/boot-test.img'
        self.boot.parent.mkdir(parents=True)
        header = bytearray(2048)
        header[:8] = b'ANDROID!'
        ramdisk = gzip.compress(b'', mtime=0)
        struct.pack_into('<I', header, 8, 2048)
        struct.pack_into('<I', header, 16, len(ramdisk))
        struct.pack_into('<I', header, 36, 2048)
        struct.pack_into('<I', header, 40, 4)
        self.boot.write_bytes(header + b'uniLoader samsung,star2lte\0'.ljust(2048, b'\0') +
                              ramdisk.ljust(2048, b'\0') + b'DTBH'.ljust(2048, b'\0') +
                              b'SEANDROIDENFORCE')
        self.checksum()
        self.userdata = self.root / 'rootfs.img'
        data = bytearray(2 * pack.MIB)
        struct.pack_into('<I', data, 1028, 2048)
        data[1080:1082] = b'\x53\xef'
        struct.pack_into('<H', data, 1082, 1)
        data[-4:] = b'TAIL'
        self.userdata.write_bytes(data)
        self.output = self.root / 'out'

    def checksum(self):
        Path(str(self.boot) + '.sha256').write_text(
            f'{hashlib.sha256(self.boot.read_bytes()).hexdigest()}  {self.boot.name}\n')

    def build(self, full=True):
        args = ['pack_twrp.py', str(self.boot), '--output-dir', str(self.output)]
        if full:
            args += ['--userdata', str(self.userdata)]
        with patch.object(sys, 'argv', args), contextlib.redirect_stdout(io.StringIO()):
            pack.main()
        suffix = 'full-ERASES-USERDATA' if full else 'boot-only'
        return self.output / f'boot-test-{suffix}.zip'

    def recovery(self, archive, ui_fd=27, **env):
        fake = self.root / 'phone'
        for d in ['dev/block/platform/11120000.ufs/by-name', 'sys/class/block/sda10',
                  'sys/class/block/sda25', 'proc/self', 'external_sd', 'tmp', 'bin']:
            (fake / d).mkdir(parents=True, exist_ok=True)
        for node, size in [('sda10', pack.MIB), ('sda25', 3 * pack.MIB)]:
            (fake / f'dev/block/{node}').write_bytes(b'X' * size)
        for name, node in [('BOOT', 'sda10'), ('USERDATA', 'sda25')]:
            (fake / f'dev/block/platform/11120000.ufs/by-name/{name}').symlink_to(fake / f'dev/block/{node}')
        (fake / 'sys/class/block/sda10/dev').write_text('8:10\n')
        (fake / 'sys/class/block/sda25/dev').write_text('8:25\n')
        (fake / 'proc/self/mountinfo').write_text(env.pop('MOUNTINFO', ''))
        (fake / 'proc/mounts').write_text(env.pop('MOUNTS', ''))
        if env.pop('DECRYPTED', False):
            (fake / 'sys/class/block/dm-0/slaves/sda25').mkdir(parents=True)
        if env.pop('SMALL_DATA', False):
            (fake / 'dev/block/sda25').write_bytes(b'X')
        if env.pop('BAD_MAPPING', False):
            p = fake / 'dev/block/platform/11120000.ufs/by-name/BOOT'
            p.unlink()
            p.symlink_to(fake / 'dev/block/sda25')
        zip_path = fake / ('data' if env.pop('INTERNAL_ZIP', False) else 'external_sd') / 'install.zip'
        zip_path.parent.mkdir(exist_ok=True)
        shutil.copyfile(archive, zip_path)
        with zipfile.ZipFile(archive) as z:
            script = z.read(pack.UPDATER + 'update-binary').decode()
        # Tests substitute fixture paths and regular-file checks in a copy only.
        for prefix in ['/dev/block/', '/sys/class/block/', '/proc/self/mountinfo',
                       '/proc/mounts', '/tmp/s9p-install.', '/external_sd/', '/usb_otg/']:
            script = script.replace(prefix, str(fake) + prefix)
        script = script.replace('[ -b "$BOOT" ]', '[ -f "$BOOT" ]').replace(
            '[ -b "$USERDATA" ]', '[ -f "$USERDATA" ]')
        # Recovery sees /data mountpoints verbatim; fixtures never mount anything.
        updater = fake / 'updater'
        updater.write_text(script)
        shim = fake / 'bin/shim'
        shim.write_text(SHIMS)
        shim.chmod(0o755)
        for tool in ['getprop', 'id', 'blockdev', 'sync', 'umount', 'dd', 'unzip']:
            (fake / f'bin/{tool}').symlink_to(shim)
        with (fake / 'ui.log').open('wb') as ui:
            # TWRP 3.7.1 supplied descriptor 27 on the physical phone. Android's
            # mksh rejects >&27 even though Bash and BusyBox ash accept it.
            output = fcntl.fcntl(ui.fileno(), fcntl.F_DUPFD_CLOEXEC, ui_fd)
            try:
                result = subprocess.run([*shlex.split(os.environ.get('TWRP_TEST_SHELL', 'bash')),
                                         updater, '3', str(output), zip_path],
                                        env={**os.environ, 'TEST_ROOT': str(fake), 'REAL_DD': shutil.which('dd'),
                                             'PATH': f'{fake / "bin"}:{os.environ["PATH"]}', **env},
                                        pass_fds=(output,), capture_output=True, timeout=30)
            finally:
                os.close(output)
        self.messages = (fake / 'ui.log').read_text()
        self.writes = (fake / 'writes').read_text().splitlines() if (fake / 'writes').exists() else []
        self.fake = fake
        return result

    def test_archive_contents(self):
        full = self.build()
        with zipfile.ZipFile(full) as z:
            self.assertIsNone(z.testzip())
            # No shell-managed temporary files may be needed to write the manifest.
            updater = z.read(pack.UPDATER + 'update-binary').decode()
            self.assertNotRegex(updater, r'(?m)^[^#\n]*<<')
            records = [line.split() for line in z.read('manifest.txt').decode().splitlines()]
            self.assertEqual([r[0] for r in records], ['boot', 'userdata', 'userdata'])
            self.assertEqual([r[1] for r in records], ['0', '0', '1'])
            self.assertEqual(b''.join(z.read(r[4]) for r in records[1:]), self.userdata.read_bytes())
            self.assertEqual(z.getinfo(pack.UPDATER + 'update-binary').external_attr >> 16 & 0o777, 0o755)
            for _, _, length, digest, name in records:
                data = z.read(name)
                self.assertEqual(len(data), int(length))
                self.assertEqual(hashlib.sha256(data).hexdigest(), digest)
        boot_zip = self.output / 'boot-test-boot-only.zip'
        with zipfile.ZipFile(boot_zip) as z:
            self.assertFalse(any(n.startswith('payload/userdata/') for n in z.namelist()))
        expected = Path(str(full) + '.sha256').read_text().split()[0]
        self.assertEqual(hashlib.sha256(full.read_bytes()).hexdigest(), expected)

    def test_ui_pipe_descriptors(self):
        # Run the real argument checks and UI functions without any flash code.
        script = TEMPLATE.split('BOOT_BYTES=', 1)[0] + 'ui_print "descriptor check"\n'
        for minimum in (3, 10, 27, 100):
            with self.subTest(minimum=minimum):
                with contextlib.ExitStack() as cleanup:
                    read_end, write_end = os.pipe()
                    cleanup.callback(os.close, read_end)
                    cleanup.callback(os.close, write_end)
                    output = fcntl.fcntl(write_end, fcntl.F_DUPFD_CLOEXEC, minimum)
                    cleanup.callback(os.close, output)
                    result = subprocess.run(
                        [*shlex.split(os.environ.get('TWRP_TEST_SHELL', 'bash')),
                         '-c', script, 'updater', '3', str(output), '/unused.zip'],
                        pass_fds=(output,), capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())
                    os.set_blocking(read_end, False)
                    self.assertEqual(os.read(read_end, 4096),
                                     b'ui_print descriptor check\nui_print\n')

    def test_no_overwrite(self):
        archive = self.build()
        before = archive.read_bytes()
        with self.assertRaises(SystemExit):
            self.build()
        self.assertEqual(archive.read_bytes(), before)

    def test_reject_boot_checksum(self):
        self.boot.write_bytes(self.boot.read_bytes() + b'changed')
        with self.assertRaisesRegex(ValueError, 'checksum'):
            pack.check_boot(self.boot)

    def test_reject_raw_kernel(self):
        b = bytearray(self.boot.read_bytes())
        b[2048 + 56:2048 + 60] = b'ARM\x64'
        self.boot.write_bytes(b)
        self.checksum()
        with self.assertRaisesRegex(ValueError, 'wrapped'):
            pack.check_boot(self.boot)

    def test_reject_wrong_boot_location(self):
        other = self.root / 'boot.img'
        shutil.copyfile(self.boot, other)
        with self.assertRaisesRegex(ValueError, 'dist/uniloader'):
            pack.check_boot(other)

    def test_reject_invalid_rootfs(self):
        for field, value in [(1080, b'XX'), (1082, b'\0\0'), (1082, b'\3\0'),
                             (1120, b'\4\0\0\0'), (1028, b'\xff' * 4)]:
            with self.subTest(field=field):
                original = self.userdata.read_bytes()
                data = bytearray(original)
                data[field:field + len(value)] = value
                self.userdata.write_bytes(data)
                with self.assertRaises(ValueError):
                    pack.check_userdata(self.userdata)
                self.userdata.write_bytes(original)

    def test_boot_only_preserves_userdata(self):
        result = self.recovery(self.build(False), MOUNTS='/dev/block/sda25 /data ext4 rw 0 0\n')
        self.assertEqual(result.returncode, 0, self.messages + result.stderr.decode())
        self.assertEqual(self.writes, ['sda10'])
        self.assertEqual((self.fake / 'dev/block/sda25').read_bytes(), b'X' * 3 * pack.MIB)
        self.assertTrue((self.fake / 'dev/block/sda10').read_bytes().startswith(self.boot.read_bytes()))
        self.assertIn('INSTALL VERIFIED', self.messages)

    def test_full_install_boot_last(self):
        result = self.recovery(self.build(), MOUNTS='/dev/block/sda25 /data ext4 rw 0 0\n')
        self.assertEqual(result.returncode, 0, self.messages + result.stderr.decode())
        self.assertEqual(self.writes, ['sda25', 'sda25', 'sda10'])
        self.assertTrue((self.fake / 'dev/block/sda25').read_bytes().startswith(self.userdata.read_bytes()))
        self.assertEqual((self.fake / 'proc/mounts').read_text(), '')

    def test_missing_shell_tmpdir(self):
        full = self.build()
        boot = self.output / 'boot-test-boot-only.zip'
        missing = self.root / 'absent-shell-tmp' / 'tmp'
        # Android mksh can also have a nonexistent compiled-in fallback. Run
        # this suite with such a shell through TWRP_TEST_SHELL to cover both.
        for index, (archive, writes) in enumerate(((full, ['sda25', 'sda25', 'sda10']),
                                                  (boot, ['sda10']))):
            with self.subTest(archive=archive.name):
                if (self.root / 'phone').exists():
                    (self.root / 'phone').rename(self.root / f'previous-tmp-phone-{index}')
                result = self.recovery(archive, TMPDIR=str(missing))
                self.assertEqual(result.returncode, 0, self.messages + result.stderr.decode())
                self.assertEqual(self.writes, writes)
                self.assertIn('INSTALL VERIFIED', self.messages)
                self.assertFalse(missing.exists())

    def test_guards_before_writes(self):
        # Each subtest gets a fresh fake phone and output directory.
        cases = [dict(DEVICE='star2qlte'), dict(TWRP=''), dict(TEST_UID='1000'),
                 dict(BAD_MAPPING=True), dict(SMALL_DATA=True), dict(INTERNAL_ZIP=True),
                 dict(DECRYPTED=True), dict(MOUNTINFO='1 0 8:25 / /alias rw - ext4 /dev/block/sda25 rw\n'),
                 dict(MOUNTINFO='1 0 8:10 / /boot rw - ext4 /dev/block/sda10 rw\n'),
                 dict(MOUNTS='/dev/block/sda25 /data ext4 rw 0 0\n', BUSY_DATA='1'),
                 dict(MOUNTS='tmpfs /data/child tmpfs rw 0 0\n'), dict(EXTRACT_ERROR='1')]
        archive = self.build()
        for index, case in enumerate(cases):
            with self.subTest(case=case):
                if (self.root / 'phone').exists():
                    (self.root / 'phone').rename(self.root / f'previous-phone-{index}')
                result = self.recovery(archive, **case)
                self.assertNotEqual(result.returncode, 0, case)
                self.assertEqual(self.writes, [], case)

    def test_corrupt_payload_before_any_writes(self):
        archive = self.build()
        with zipfile.ZipFile(archive) as z:
            files = {n: z.read(n) for n in z.namelist()}
        files['payload/userdata/000001.img'] = b'X' * pack.MIB
        with zipfile.ZipFile(archive, 'w') as z:
            for name, data in files.items():
                z.writestr(name, data)
        result = self.recovery(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.writes, [])
        self.assertIn('Checksum mismatch', self.messages)

    def test_write_and_readback_failure_never_write_boot(self):
        archive = self.build()
        for index, env in enumerate([dict(WRITE_ERROR='1'), dict(CORRUPT_READBACK='1')]):
            if (self.root / 'phone').exists():
                (self.root / 'phone').rename(self.root / f'previous-error-{index}')
            result = self.recovery(archive, **env)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(self.writes, ['sda25'])
            self.assertNotIn('INSTALL VERIFIED', self.messages)


if __name__ == '__main__':
    unittest.main()
