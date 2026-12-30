#!/usr/bin/env python3
"""Collect display diagnostics or run test-kms over the Arch S9+ USB console."""
import argparse
import base64
import fcntl
import gzip
import hashlib
import lzma
import os
from pathlib import Path
import re
import select
import struct
import sys
import termios
import time
import tty


PROJECT = Path(__file__).resolve().parents[2]
PROMPT = b'[root@s9plus ~]# '
GUARD = r'''set -euo pipefail
[[ $EUID == 0 ]]
grep -qx ID=archarm /usr/lib/os-release
grep -zqx samsung,star2lte /proc/device-tree/compatible
export SYSTEMD_COLORS=0 SYSTEMD_PAGER=cat
'''
REPORT = r'''set +e
uname -a
cat /proc/uptime /proc/cmdline
systemctl --failed --no-pager --plain
systemctl show -p ActiveState -p Result -p ExecMainStatus s9p-green-screen.service getty@tty1.service
journalctl -b -u s9p-green-screen.service --no-pager -o short-monotonic -n 20
for f in /sys/module/s9p_decon/parameters/{resolution,panel_sleep} /sys/class/tty/tty0/active \
         /sys/class/backlight/panel/{brightness,actual_brightness,bl_power,fix_green_screen} \
         /sys/class/graphics/fb*/{name,virtual_size,stride,blank} /sys/class/drm/card*-*/{status,modes}; do
    if [[ -r $f ]]; then echo "$f=$(cat "$f")"; fi
done
journalctl -k -b -o short-monotonic --no-pager | grep -Ei 's9p-decon|DSU|DSIM|restor|framebuffer|fbcon:|drm|panel|watchdog|SError|synchronous external abort' | tail -160
echo S9P_REPORT_OK
'''
PREPARE = r'''shopt -s nullglob
ports=(/sys/class/drm/card*-DSI-1)
[[ ${#ports[@]} == 1 ]]
cat "${ports[0]}/modes"
cat /sys/class/graphics/fb0/{name,virtual_size,stride}
[[ $(cat /sys/class/graphics/fb0/virtual_size) == 720,1480 ]]
[[ $(cat /sys/class/graphics/fb0/blank) == 0 ]]
[[ $(cat /sys/module/s9p_decon/parameters/resolution) == 720 ]]
[[ $(systemctl show -p Result --value s9p-green-screen.service) == success ]]
systemctl is-active --quiet getty@tty1.service
for m in 720x1480 1080x2220 1440x2960; do grep -Fxq "$m" "${ports[0]}/modes"; done
umask 077
mktemp -d /run/s9p-kms.XXXXXXXX
'''


def send(fd, data):
    deadline = time.monotonic() + 8
    while data:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([], [fd], [], remaining)[1]:
            raise TimeoutError('USB serial write timed out')
        try:
            data = data[os.write(fd, data):]
        except BlockingIOError:
            continue


def receive(fd):
    data = os.read(fd, 4096)
    if not data:
        raise EOFError('USB serial disconnected')
    return data


def login(fd):
    print('Log in as root on the phone. Ctrl-X cancels before login.', flush=True)
    saved = termios.tcgetattr(0)
    try:
        tty.setraw(0)
        send(fd, b'\r')
        tail = b''
        while True:
            ready = select.select([fd, 0], [], [])[0]
            if fd in ready:
                data = receive(fd)
                send(1, data)
                tail = (tail + data)[-512:]
                if PROMPT in tail:
                    return True
            if 0 in ready:
                data = os.read(0, 1024)
                if not data or b'\x18' in data:
                    return False
                send(fd, data)
    finally:
        termios.tcsetattr(0, termios.TCSANOW, saved)


def run(fd, log, script):
    # Split markers so command echo cannot be mistaken for a response.
    code = base64.b64encode(gzip.compress((GUARD + script).encode(), mtime=0)).decode()
    line = f" echo S9P_''BEGIN; echo {code} | base64 -d | gzip -dc | bash; echo S9P_''END:$?\r"
    if len(line) >= 4000:
        raise ValueError('Command exceeds serial line limit')
    send(fd, line.encode())
    deadline = time.monotonic() + 45
    buf = b''
    while select.select([fd], [], [], max(0, deadline - time.monotonic()))[0]:
        buf += receive(fd)
        if len(buf) > 65536:
            raise RuntimeError('Unexpected serial output size')
        _, start, body = buf.partition(b'S9P_BEGIN')
        data, end, rest = body.partition(b'S9P_END:')
        if start and end and PROMPT in rest:
            text = re.sub(rb'[^\n\x20-\x7e]', b'', data).strip().decode()
            if text:
                print(text, flush=True)
                print(text, file=log, flush=True)
            if rest.splitlines()[0] != b'0':
                raise RuntimeError('Phone command failed. Check the board, login and display state.')
            return text
    raise TimeoutError('No confirmation from the phone. Check USB serial.')


def cycle(fd, log, binary):
    payload = base64.b64encode(lzma.compress(binary)).decode()
    digest = hashlib.sha256(binary).hexdigest()
    result = run(fd, log, PREPARE)
    match = re.search(r'^/run/s9p-kms\.[a-zA-Z0-9]{8}$', result, re.M)
    if not match:
        raise RuntimeError('Expected an awake 720p console with all three DSI modes.')
    tmp = match.group()
    try:
        for pos in range(0, len(payload), 2000):
            run(fd, log, f'echo {payload[pos:pos + 2000]} >> {tmp}/data\n')
        result = run(fd, log, f'''cd {tmp}
base64 -d data | xz -dc > test-kms
echo '{digest}  test-kms' | sha256sum -c -
chmod 700 test-kms
port=(/sys/class/drm/card*-DSI-1)
[[ ${{#port[@]}} == 1 ]]
card=${{port[0]##*/}}
./test-kms --cycle "/dev/dri/${{card%-DSI-1}}"
echo KMS_CYCLE_OK
''')
        if 'KMS_CYCLE_OK' not in result:
            raise RuntimeError('The live test did not complete.')
    finally:
        run(fd, log, f'rm -f {tmp}/data {tmp}/test-kms\nrmdir {tmp}\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--report', action='store_true', help='only collect display diagnostics')
    mode.add_argument('--cycle', action='store_true', help='run dist/test-kms on the awake 720p TTY')
    args = parser.parse_args()
    if not os.isatty(0):
        sys.exit('Use an interactive terminal for the serial login.')
    ports = list(Path('/dev/serial/by-id').glob('usb-Samsung_Galaxy_S9+__Linux__S9PLUS-*-if00'))
    if len(ports) != 1:
        sys.exit('Connect exactly one S9+ Linux USB serial console.')
    if args.cycle:
        binary = (PROJECT / 'dist/test-kms').read_bytes()
        print('Live test: blue 1080p grid, green 1440p grid, 720p console, then reverse.')
    os.umask(0o077)
    logs = PROJECT / 'build-logs'
    logs.mkdir(exist_ok=True)
    fd = os.open(ports[0], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        tty.setraw(fd)
        attrs = termios.tcgetattr(fd)
        attrs[2] = (attrs[2] | termios.CLOCAL | termios.CREAD) & ~termios.CRTSCTS
        attrs[4] = attrs[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        fcntl.ioctl(fd, termios.TIOCMBIS, struct.pack('I', termios.TIOCM_DTR | termios.TIOCM_RTS))
        if not login(fd):
            return
        try:
            report = logs / time.strftime('kms-live-%Y%m%dT%H%M%SZ.log', time.gmtime())
            print(f'Saving: {report}')
            with report.open('x') as log:
                try:
                    if args.cycle:
                        cycle(fd, log, binary)
                finally:
                    if 'S9P_REPORT_OK' not in run(fd, log, REPORT):
                        raise RuntimeError('Incomplete display report')
        finally:
            send(fd, b'exit\r')
    finally:
        # Restoring ECHO could feed the idle login prompt back into the phone.
        os.close(fd)


if __name__ == '__main__':
    try:
        main()
    except (OSError, EOFError, RuntimeError, ValueError) as error:
        sys.exit(str(error))
