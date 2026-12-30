#!/usr/bin/env python3
"""Interactive S9+ serial console. Ctrl-] stages the keyboard drivers for next boot."""
import base64
import hashlib
import os
from pathlib import Path
import select
import shlex
import sys
import termios
import time
import tty


def send(fd, data):
    while data:
        data = data[os.write(fd, data):]


def receive(fd):
    data = os.read(fd, 4096)
    if not data:
        raise EOFError('Serial port disconnected')
    return data


def wait_for(fd, marker, timeout, *, quiet=False):
    deadline = time.monotonic() + timeout
    buf = b''
    while select.select([fd], [], [], max(0, deadline - time.monotonic()))[0]:
        data = receive(fd)
        if not quiet:
            send(1, data)
        buf = buf[-4096:] + data
        if b'S9P_INSTALL_FAILED' in buf:
            if quiet:
                send(1, buf)
            return False
        if marker in buf:
            return True
    if quiet:
        send(1, buf)
    raise TimeoutError('No confirmation from the phone. Do not reboot until verified.')


def receiver(count, digest):
    # Bash's read -t stays in the foreground process group of a serial login.
    return (
        f'for ((i=0; i<{count}; i++)); do '
        'echo "S9P_SEND:$i:"; '
        'IFS= read -r -t 20 packet && [[ $packet == ": "* ]] '
        '|| { echo "Transfer interrupted at packet $i"; exit 1; }; '
        'printf %s "${packet:2}" >> kit.b64; done; '
        'base64 -d kit.b64 > kit.tar.xz; '
        f'echo "{digest}  kit.tar.xz" | sha256sum -c -; '
    )


def send_packets(fd, packets):
    for index, packet in enumerate(packets):
        if not wait_for(fd, f'S9P_SEND:{index}:'.encode(), 25, quiet=True):
            return False
        if index == 0:
            send(1, b'\r\nSending keyboard drivers...\r\n')
        # If the receiver exits between its request and this one reply, the
        # login shell sees a ':' no-op. Base64 contains no shell operators.
        send(fd, b': ' + packet + b'\n')
    return wait_for(fd, b'S9P_INSTALLED', 60)


def install(fd, archive):
    # Keep each packet below the Linux canonical line limit.
    payload = base64.b64encode(archive)
    packets = [payload[i:i + 1024] for i in range(0, len(payload), 1024)]
    transfer = receiver(len(packets), hashlib.sha256(archive).hexdigest())
    command = (
        'set -euo pipefail; test "$EUID" = 0 || { echo "Log in as root"; exit 1; }; '
        'grep -qx ID=archarm /usr/lib/os-release && grep -zqx samsung,star2lte /proc/device-tree/compatible '
        '|| { echo "Expected Arch Linux ARM on star2lte"; exit 1; }; '
        'tmp=$(mktemp -d /run/s9p-keyboard.XXXXXXXX); old=$(stty -g); '
        '''trap 'stty "$old"; rm -rf -- "$tmp"' EXIT; cd "$tmp"; stty -echo; '''
        f'{transfer}'
        'tar -xJf kit.tar.xz; bash usr/local/lib/s9p-usb-keyboard/load --check; '
        'tar --no-overwrite-dir -xJf kit.tar.xz -C /; sync'
    )
    # Split the status markers so the shell echo cannot count as a response.
    line = f"bash -c {shlex.quote(command)} && echo S9P_''INSTALLED || echo S9P_''INSTALL_FAILED\r"
    send(fd, line.encode())
    return send_packets(fd, packets)


def main():
    repo = Path(__file__).resolve().parents[1]
    kit = repo / 'dist/usb-keyboard/s9p-usb-keyboard.tar.xz'
    archive = kit.read_bytes()
    if hashlib.sha256(archive).hexdigest() != Path(f'{kit}.sha256').read_text().split()[0]:
        sys.exit('Keyboard archive checksum mismatch')
    ports = list(Path('/dev/serial/by-id').glob('usb-Samsung_Galaxy_S9+__Linux__S9PLUS-*-if00'))
    if len(ports) != 1:
        sys.exit('Connect exactly one S9+ running the Arch USB serial console.')
    if not os.isatty(0):
        sys.exit('Run in an interactive terminal.')
    port = ports[0].resolve()
    try:
        fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
    except PermissionError:
        sys.exit(f'Allow access until unplug: sudo setfacl -m u:{os.getuid()}:rw {port}')
    console, serial = termios.tcgetattr(0), termios.tcgetattr(fd)
    print(f'{port}: Log in as root manually. At the shell prompt press Ctrl-] to install.')
    print('No automatic reboot. Log out before using Ctrl-X to close this terminal.', flush=True)
    try:
        tty.setraw(fd)
        attrs = termios.tcgetattr(fd)
        attrs[4] = attrs[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        tty.setraw(0)
        send(fd, b'\r')
        while True:
            ready = select.select([fd, 0], [], [])[0]
            if fd in ready:
                send(1, receive(fd))
            if 0 in ready:
                data = os.read(0, 1024)
                if not data or data == b'\x18':
                    return
                if data == b'\x1d':
                    if install(fd, archive):
                        send(1, b'\r\nInstalled. Type systemctl reboot when ready.\r\n')
                    else:
                        send(1, b'\r\nInstallation failed. Check the messages above.\r\n')
                else:
                    send(fd, data)
    except (OSError, EOFError, TimeoutError) as error:
        print(f'\r\n{error}', file=sys.stderr)
    finally:
        termios.tcsetattr(0, termios.TCSANOW, console)
        try:
            termios.tcsetattr(fd, termios.TCSANOW, serial)
        except termios.error:
            pass  # The USB serial device disappears on reboot.
        os.close(fd)


if __name__ == '__main__':
    main()
