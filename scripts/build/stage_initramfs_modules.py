#!/usr/bin/env python3
"""Stage a verified Arch module kit for a BOOT-only release transition."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import subprocess


def stage(source, destination, release):
    if not re.fullmatch(r'7\.3\.11-star2lte-tty[-A-Za-z0-9._+]*', release):
        raise ValueError('Unexpected kernel release')
    if destination.exists():
        raise ValueError('Refusing to overwrite a staged module kit')
    records = (source / 'SHA256SUMS').read_text().splitlines()
    checked = set()
    for line in records:
        digest, filename = line.split()
        path = Path(filename)
        if path.is_absolute() or '..' in path.parts or path.parts[0] != release:
            raise ValueError('Module manifest does not match this kernel release')
        if hashlib.sha256((source / path).read_bytes()).hexdigest() != digest:
            raise ValueError(f'Module checksum mismatch for {filename}')
        checked.add(path)
    modules = set((source / release).rglob('*.ko'))
    if len(modules) != 22 or any(p.relative_to(source) not in checked for p in modules):
        raise ValueError('Expected all 22 verified audio and microSD modules')
    for path in modules:
        vermagic = subprocess.check_output(['modinfo', '-F', 'vermagic', path], text=True)
        if vermagic.split()[0] != release:
            raise ValueError(f'Module release mismatch for {path.name}')
    for name in ('modules.builtin', 'modules.builtin.modinfo'):
        if Path(release, name) not in checked:
            raise ValueError(f'Missing checked kernel metadata {name}')
    destination.mkdir()
    root = destination / 'root'
    target = root / 'usr/lib/modules' / release
    target.parent.mkdir(parents=True)
    # kmod can use /lib/modules or /usr/lib/modules as its compiled default.
    # Match the merged-/usr layout used by the Arch image for either host.
    (root / 'lib').symlink_to('usr/lib')
    shutil.copytree(source / release, target)
    (target / 'modules.order').write_text('')
    subprocess.run(['depmod', '-b', root, '-a', release], check=True)
    shutil.move(target, destination / release)
    shutil.rmtree(root)
    records = []
    for path in sorted((destination / release).rglob('*')):
        if path.is_symlink():
            raise ValueError('Unexpected symlink in module kit')
        if path.is_file():
            records.append(f'{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.relative_to(destination)}\n')
    (destination / 'SHA256SUMS').write_text(''.join(records))
    (destination / 'release').write_text(release + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    parser.add_argument('release')
    args = parser.parse_args()
    stage(args.source.resolve(), args.destination, args.release)
