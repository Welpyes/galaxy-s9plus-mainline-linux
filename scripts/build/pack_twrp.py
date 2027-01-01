#!/usr/bin/env python3
"""Build standalone star2lte TWRP installers without connecting to a phone."""

import argparse
import gzip
import hashlib
from pathlib import Path
import re
import struct
import tempfile
import zipfile

from boot_parts import parts


PROJECT = Path(__file__).resolve().parents[2]
MIB = 1 << 20
CHUNK = 64 * MIB
BOOT_LIMIT = 57671680
UPDATER = 'META-INF/com/google/android/'


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check_boot(path):
    path = path.resolve(strict=True)
    require(path.is_relative_to((PROJECT / 'dist/uniloader').resolve()),
            'BOOT must come from this checkout\'s dist/uniloader/, not dist/m73-*/boot.img')
    require(re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]*\.img', path.name), 'Invalid BOOT filename')
    require(path.stat().st_size <= BOOT_LIMIT, 'BOOT exceeds the star2lte partition size')
    blob = path.read_bytes()
    digest = hashlib.sha256(blob).hexdigest()
    checksum = Path(str(path) + '.sha256').read_text().split()
    require(len(checksum) == 2 and checksum[0] == digest and
            checksum[1].lstrip('*') == path.name, 'BOOT checksum sidecar does not match')
    image = parts(blob)
    require(blob.endswith(b'SEANDROIDENFORCE') and image['dt'].startswith(b'DTBH'),
            'BOOT lacks the Samsung footer or DTBH table')
    require(image['kernel'][56:60] != b'ARM\x64' and
            b'samsung,star2lte\0' in image['kernel'], 'BOOT is not a wrapped star2lte image')
    require(len(image['ramdisk']) <= 50 and gzip.decompress(image['ramdisk']) == b'',
            'Expected the uniLoader empty outer ramdisk')
    return path, blob


def check_userdata(path):
    path = path.resolve(strict=True)
    size = path.stat().st_size
    require(size > 0 and size % MIB == 0, 'USERDATA must be a raw ext4 image, whole MiB in size')
    with path.open('rb') as stream:
        stream.seek(1024)
        sb = stream.read(1024)
    require(len(sb) == 1024 and sb[56:58] == b'\x53\xef', 'USERDATA is not raw ext4')
    log_block = struct.unpack_from('<I', sb, 24)[0]
    require(log_block <= 6, 'Invalid ext4 block size')
    blocks = struct.unpack_from('<I', sb, 4)[0]
    incompat = struct.unpack_from('<I', sb, 96)[0]
    if incompat & 0x80:
        blocks |= struct.unpack_from('<I', sb, 336)[0] << 32
    require(0 < blocks * (1024 << log_block) <= size, 'Truncated ext4 image')
    require(struct.unpack_from('<H', sb, 58)[0] == 1 and not incompat & 4,
            'USERDATA needs a filesystem check; run e2fsck -fn on the image first')
    return path


def entry(archive, name, data, executable=False):
    info = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0))
    info.create_system = 3
    info.external_attr = (0o100755 if executable else 0o100644) << 16
    info.compress_type = zipfile.ZIP_DEFLATED
    archive.writestr(info, data, compresslevel=6)


def build(destination, boot, userdata):
    records = []
    root_size = userdata.stat().st_size if userdata else 0
    with zipfile.ZipFile(destination, 'w', compression=zipfile.ZIP_DEFLATED,
                         compresslevel=6, allowZip64=False) as archive:
        entry(archive, 'payload/boot.img', boot)
        records.append(f'boot 0 {len(boot)} {hashlib.sha256(boot).hexdigest()} payload/boot.img')
        if userdata:
            with userdata.open('rb') as stream:
                for index, offset in enumerate(range(0, root_size, CHUNK)):
                    data = stream.read(min(CHUNK, root_size - offset))
                    require(len(data) == min(CHUNK, root_size - offset), 'USERDATA changed during packaging')
                    name = f'payload/userdata/{index:06d}.img'
                    entry(archive, name, data)
                    records.append(f'userdata {offset // MIB} {len(data)} {hashlib.sha256(data).hexdigest()} {name}')
                require(not stream.read(1), 'USERDATA grew during packaging')
        manifest = '\n'.join(records) + '\n'
        template = (PROJECT / 'scripts/flash/twrp-update-binary.sh').read_text()
        script = template.replace('@BOOT_BYTES@', str(len(boot))).replace(
            '@USERDATA_BYTES@', str(root_size)).replace('@MANIFEST@', manifest.rstrip())
        entry(archive, UPDATER + 'update-binary', script, executable=True)
        entry(archive, UPDATER + 'updater-script', '# Installation uses the shell update-binary.\n')
        entry(archive, 'manifest.txt', manifest)
        warning = ('WARNING: THIS INSTALLER ERASES ALL USERDATA, INCLUDING INTERNAL STORAGE.\n'
                   if userdata else 'BOOT-only update. USERDATA is not written.\n')
        entry(archive, 'INSTALL.txt', warning +
              'For Exynos Galaxy S9+ star2lte with TWRP recovery only.\n'
              'Back up BOOT and USERDATA off the phone before installation.\n'
              'Full installs: put this ZIP on /external_sd/ or /usb_otg/, or use ADB sideload.\n'
              'Do not decrypt Data. Uncheck Data under Mount if recovery cannot unmount it.\n'
              'Use Install in TWRP. Image signatures are not ZIP signatures.\n'
              'The installer verifies payloads before writing, then verifies each partition readback.\n'
              'Keep power stable. Interrupted writes are not automatically rolled back.\n'
              'It never writes RECOVERY and never reboots automatically.\n'
              'After success, reboot System. Do not format Data or install the TWRP app.\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('boot', type=Path, help='wrapped dist/uniloader/*.img with its .sha256 sidecar')
    parser.add_argument('--userdata', type=Path, help='also build a full-install ZIP that ERASES USERDATA')
    parser.add_argument('--output-dir', type=Path, default=PROJECT / 'dist/twrp')
    args = parser.parse_args()
    try:
        path, boot = check_boot(args.boot)
        userdata = check_userdata(args.userdata) if args.userdata else None
        out = args.output_dir.resolve()
        names = [(f'{path.stem}-boot-only.zip', None)]
        if userdata:
            names.append((f'{path.stem}-full-ERASES-USERDATA.zip', userdata))
        for name, _ in names:
            for target in (out / name, out / (name + '.sha256')):
                require(not target.exists(), f'Output already exists: {target}')
        out.mkdir(parents=True, exist_ok=True)
        # Finish every ZIP before publishing any of them. No input image is changed.
        with tempfile.TemporaryDirectory(prefix='.pack-', dir=out) as tmp:
            staged = []
            for name, image in names:
                target = Path(tmp) / name
                print(f'Building {name}', flush=True)
                build(target, boot, image)
                with target.open('rb') as stream:
                    digest = hashlib.file_digest(stream, 'sha256').hexdigest()
                checksum = Path(tmp) / (name + '.sha256')
                checksum.write_text(f'{digest}  {name}\n')
                staged.extend((target, checksum))
            for source in staged:
                # Hard linking refuses an output another process created meanwhile.
                (out / source.name).hardlink_to(source)
        print(f'Installers saved in {out}. Nothing flashed.')
        if userdata:
            print('WARNING: the full ZIP erases USERDATA. Keep it on microSD/USB or use sideload.')
    except (OSError, ValueError, zipfile.LargeZipFile, EOFError) as error:
        parser.exit(1, f'Cannot build TWRP ZIP: {error}\n')


if __name__ == '__main__':
    main()
