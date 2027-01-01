#!/usr/bin/env python3
"""Boot a disposable, enlarged copy of the Arch image over a QEMU serial port."""
from contextlib import chdir
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import tarfile
import tempfile
import time


# Dependency order for the generic ARM64 kernel, only on the VM's second disk.
NET_MODULES = ('failover', 'net_failover', 'virtio_net', 'rfkill', 'libarc4',
               'cfg80211', 'mac80211', 'mac80211_hwsim')


def test_login(vm, password, monitor):
    output = bytearray()

    def expect(*tokens, timeout=240):
        start = len(output)
        end = time.monotonic() + timeout
        while True:
            for token in tokens:
                if output.find(token, start) != -1:
                    return token
            ready = select.select([vm.stdout], [], [], max(0, end - time.monotonic()))[0]
            data = os.read(vm.stdout.fileno(), 8192) if ready else b''
            if not data:
                raise RuntimeError(f'VM stopped or timed out waiting for {tokens!r}')
            output.extend(data)

    def send(line):
        vm.stdin.write(line + b'\r')
        vm.stdin.flush()

    def fail(message):
        send(b"journalctl -b --no-pager -n 30 -u s9p-pacman-keyring -u NetworkManager "
             b"-u wpa_supplicant -u systemd-timesyncd; echo END_''JOURNAL")
        expect(b'END_JOURNAL', timeout=30)
        raise RuntimeError(message)

    try:
        # Fresh package-keyring initialization can take several minutes under
        # CPU emulation. Keep the normal command timeout after the first login.
        expect(b'login: ', timeout=600)
        send(b'root')
        expect(b'Password:')
        send(password)
        expect(b'# ')
        # Split the sentinel so an echoed command cannot satisfy expect().
        send(b"export PAGER=cat SYSTEMD_PAGER=cat; systemctl is-system-running --wait; systemctl --failed; "
             b"df -h /; pacman -Qqe; systemctl get-default; "
             b". /etc/os-release && test \"$ID\" = archarm && test $(uname -m) = aarch64 && "
             b"test $(systemctl get-default) = multi-user.target && "
             b"systemctl is-active --quiet getty@tty1.service && "
             b"systemctl is-enabled s9p-green-screen.service && systemctl is-enabled usb-gadget.service && "
             b"test -x /usr/local/sbin/s9p-green-screen && test -x /usr/local/sbin/usb-gadget && "
             b"test -f /etc/udev/rules.d/80-s9p-serial.rules && "
             b"test $(systemctl show -p LoadState --value s9p-usb-keyboard.service) = masked && "
             b"test $(systemctl is-enabled suspend.target) = masked && "
             b"test $(systemctl is-enabled systemd-networkd.service) = disabled && "
             b"test $(systemctl is-enabled NetworkManager-wait-online) = disabled && "
             b"systemctl is-active --quiet NetworkManager && systemctl is-active --quiet systemd-timesyncd && "
             b"test -e /etc/pacman.d/gnupg/.s9p-initialized && pacman -Dk && "
             b"type -p nmcli nmtui wpa_supplicant iw rfkill lsusb nano less htop tmux && "
             b"test $(systemctl show --value -p RuntimeWatchdogUSec) = 30s && "
             b"test ! -e /usr/bin/sshd && test ! -e /etc/systemd/system/display-manager.service && "
             b"test $(df --output=avail -BM / | tail -1 | tr -dc 0-9) -gt 700 && "
             b"systemctl is-system-running --quiet && echo ARCH_''BOOT_OK || echo ARCH_''BOOT_FAILED")
        if expect(b'ARCH_BOOT_OK', b'ARCH_BOOT_FAILED') != b'ARCH_BOOT_OK':
            fail('Arch console checks failed')
        # Check the phone's module index offline. Never load board drivers on virt.
        send(b"set -- /usr/lib/modules/*-star2lte-tty*; "
             b"test -d \"$1\" && systemctl is-enabled s9p-sd && systemctl is-enabled s9p-audio && "
             b"test $(systemctl is-active s9p-sd) = inactive && test $(systemctl is-active s9p-audio) = inactive && "
             b"test $(systemctl is-enabled alsa-restore) = masked && "
             b"test /etc/udev/rules.d/90-alsa-restore.rules -ef /dev/null && "
             b"test -x /usr/local/lib/s9p-audio/firmware && test -x /usr/local/lib/s9p-audio/load && "
             b"test -s /usr/share/alsa/ucm2/conf.d/s9p-audio/HiFi.conf && "
             b"test ! -e /usr/lib/firmware/calliope_sram.bin && test ! -e /usr/lib/firmware/calliope_dram.bin && "
             b"type -p aplay arecord amixer alsaucm lsblk && aplay -L && "
             b"(for r in /usr/lib/modules/*-star2lte-tty*; do k=${r##*/}; "
             b"for m in exfat s9p-sd-board s9p-audio-board madera-spi snd-soc-cs47l92 s9p-abox-pcm s9p-max98512; do "
             b"modprobe -S \"$k\" --show-depends \"$m\" || exit 1; done; done) && echo MODULES_''OK || echo MODULES_''FAILED")
        if expect(b'MODULES_OK', b'MODULES_FAILED') != b'MODULES_OK':
            fail('Arch audio or microSD image checks failed')
        # Arch excludes root from the user audio sockets. Use a disposable
        # user manager and a virtual sink without unlocking the alarm login.
        send(b"test -s /root/.asoundrc && test ! -e /etc/asound.conf && "
             b"test -s /etc/wireplumber/wireplumber.conf.d/51-star2lte-pipewire.conf && "
             b"pacman -Q pipewire pipewire-audio pipewire-alsa pipewire-pulse wireplumber && "
             b"grep -q '^alarm:!' /etc/shadow && id -nG alarm | grep -qw audio && "
             b"uid=$(id -u alarm) && systemctl start user@$uid.service && "
             b"runuser -u alarm -- env XDG_RUNTIME_DIR=/run/user/$uid HOME=/home/alarm "
             b"bash -ec 'cd; aplay -L | grep -q \"currently PipeWire\"; "
             b"systemctl --user is-active --quiet pipewire.socket; "
             b"systemctl --user is-active --quiet pipewire-pulse.socket; "
             b"pw-cli create-node adapter \"{ factory.name=support.null-audio-sink node.name=s9p-test "
             b"media.class=Audio/Sink audio.position=[ FL FR ] object.linger=true }\"; "
             b"for i in {1..40}; do wpctl inspect @DEFAULT_AUDIO_SINK@ 2>/dev/null | grep -q s9p-test && break; sleep .5; done; "
             b"wpctl inspect @DEFAULT_AUDIO_SINK@ | grep s9p-test; systemctl --user is-active --quiet wireplumber; "
             b"timeout 25 pw-play /usr/share/sounds/alsa/Front_Left.wav; "
             b"timeout 25 speaker-test -D default -c 2 -r 48000 -t wav -l 1 -s 1' && "
             b"systemctl stop user@$uid.service && echo PIPEWIRE_''OK || echo PIPEWIRE_''FAILED")
        if expect(b'PIPEWIRE_OK', b'PIPEWIRE_FAILED') != b'PIPEWIRE_OK':
            fail('Arch PipeWire user playback failed')
        # Restricted SLIRP offers a DHCP lease without an IPv4 gateway or IPv4 DNS.
        # Supply a documentation address to exercise resolver configuration.
        send(b"tar -xf /dev/vdb -C /run && for m in " + ' '.join(NET_MODULES).encode() +
             b"; do insmod /run/$m.ko || break; done; udevadm settle; "
             b"for i in {1..60}; do nic=$(ip -o -4 addr | awk '$4 == \"10.0.2.15/24\" {print $2}'); "
             b"test -n \"$nic\" && nmcli -t -f TYPE,STATE device | grep -qx wifi:disconnected && "
             b"break; sleep .5; done; nmcli device; ip -4 addr; ip route; cat /etc/resolv.conf; "
             b"test -n \"$nic\" && nmcli device modify \"$nic\" ipv4.dns 192.0.2.53 && "
             b"for i in {1..25}; do grep -Fxq 'nameserver 192.0.2.53' /etc/resolv.conf && break; sleep .2; done && "
             b"cat /etc/resolv.conf && grep -Fxq 'nameserver 192.0.2.53' /etc/resolv.conf && "
             b"nmcli -t -f TYPE,STATE device | grep -qx wifi:disconnected && "
             b"systemctl is-active --quiet wpa_supplicant && nmcli device wifi list --rescan yes && "
             b"systemctl is-system-running --quiet && echo NET_''OK || echo NET_''FAILED")
        if expect(b'NET_OK', b'NET_FAILED') != b'NET_OK':
            fail('NetworkManager, simulated Wi-Fi or DHCP checks failed')
        # Use the two hwsim radios as a WPA2 access point and client. Static
        # addresses keep the test independent of a DHCP server on the image.
        send(b"nmcli con add type wifi ifname wlan0 con-name lab-ap ssid LabS9 mode ap wifi.band bg wifi.channel 1 "
             b"wifi-sec.key-mgmt wpa-psk wifi-sec.proto rsn wifi-sec.psk simulated-test-only "
             b"ipv4.method manual ipv4.addresses 192.0.2.1/24 ipv6.method disabled && "
             b"nmcli -w 40 con up lab-ap && nmcli -t -f SSID,SECURITY dev wifi list ifname wlan1 --rescan yes && "
             b"nmcli con add type wifi ifname wlan1 con-name lab-client ssid LabS9 "
             b"wifi-sec.key-mgmt wpa-psk wifi-sec.proto rsn wifi-sec.psk simulated-test-only "
             b"ipv4.method manual ipv4.addresses 192.0.2.2/24 ipv6.method disabled && "
             b"nmcli -w 60 con up lab-client && iw dev wlan1 link && iw dev wlan1 link | grep -q 'SSID: LabS9' && "
             b"systemctl is-system-running --quiet && echo WPA_''OK || echo WPA_''FAILED")
        if expect(b'WPA_OK', b'WPA_FAILED') != b'WPA_OK':
            fail('Simulated WPA2 association failed')
        # The VM has a serial login and a separate VT, like the phone. Plug a
        # keyboard into xHCI after login and check the VT and its lock LED.
        with socket.socket(socket.AF_UNIX) as control:
            control.connect(str(monitor))
            control.sendall(b'device_add usb-kbd,id=kbd,bus=xhci.0\n')
            send(b"udevadm settle; for i in {1..50}; do "
                 b"grep -q 'QEMU USB Keyboard' /proc/bus/input/devices && break; sleep .2; done; "
                 b"grep -q 'QEMU USB Keyboard' /proc/bus/input/devices && echo KBD_''READY || echo KBD_''MISSING")
            if expect(b'KBD_READY', b'KBD_MISSING') != b'KBD_READY':
                raise RuntimeError('USB keyboard did not enumerate')
            for key in ('u', 's', 'b', 'k', 'b', 'd', 'caps_lock'):
                control.sendall(f'sendkey {key} 50\n'.encode())
                time.sleep(0.15)
            send(b"for i in {1..25}; do grep -aq usbkbd /dev/vcs1 && "
                 b"grep -qsx 1 /sys/class/leds/*::capslock/brightness && break; sleep .2; done; "
                 b"grep -aq usbkbd /dev/vcs1 && grep -qsx 1 /sys/class/leds/*::capslock/brightness && "
                 b"echo KBD_''OK || echo KBD_''FAILED")
            if expect(b'KBD_OK', b'KBD_FAILED') != b'KBD_OK':
                raise RuntimeError('tty1 keystroke or Caps Lock check failed')
            control.sendall(b'device_del kbd\n')
        send(b'systemctl poweroff')
        vm.communicate(timeout=90)
        if vm.returncode:
            raise RuntimeError('QEMU did not power off cleanly')
    finally:
        print(output.replace(password, b'***').decode(errors='replace')[-14000:])


def main():
    repo = Path(__file__).resolve().parents[2]
    work = Path(os.getenv('WORK', repo / '.build')).resolve()
    image = Path(sys.argv[1]) if len(sys.argv) > 1 else repo / 'dist/image/s9plus-arch-rootfs.img'
    password = (os.getenv('IMAGE_PASSWORD') or 'changeme').encode()
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        disk = Path(tmp) / 'disk.img'
        # A checkout's absolute path can exceed Linux's 108-byte Unix socket
        # limit. Both QEMU and the keyboard test use this name relative to tmp.
        monitor = 'monitor'
        kernel = Path(tmp) / 'boot/Image'
        modules = Path(tmp) / 'modules.tar'
        # The generic ARM64 kernel from the signed build input has virtio PCI,
        # virtio-blk, PL011 and ext4 built in. It never goes into the phone image.
        subprocess.run(['bsdtar', '-xf', work / 'downloads/ArchLinuxARM-aarch64-latest.tar.gz',
                        '-C', tmp, './boot/Image',
                        *(f'./usr/lib/modules/*/kernel/*/{m}.ko' for m in NET_MODULES)], check=True)
        with tarfile.open(modules, 'w') as bundle:
            for name in NET_MODULES:
                module, = Path(tmp).rglob(f'{name}.ko')
                bundle.add(module, arcname=module.name)
        subprocess.run(['cp', '--reflink=auto', '--sparse=always', image, disk], check=True)
        os.truncate(disk, disk.stat().st_size + 512 * 1024**2)
        cmd = ['qemu-system-aarch64', '-M', 'virt', '-cpu', 'max,pauth-impdef=on', '-smp', '2',
               '-m', '1536', '-kernel', kernel, '-append',
               'root=/dev/vda rootwait rw console=ttyAMA0 systemd.mask=s9p-usb-keyboard.service',
               '-drive', f'file={disk},format=raw,if=none,id=root', '-device', 'virtio-blk-pci,drive=root',
               '-drive', f'file={modules},format=raw,if=none,id=mods,readonly=on',
               '-device', 'virtio-blk-pci,drive=mods', '-netdev', 'user,id=lan,restrict=on',
               '-device', 'virtio-net-pci,netdev=lan,romfile=',
               '-device', 'qemu-xhci,id=xhci', '-serial', 'stdio',
               '-monitor', f'unix:{monitor},server=on,wait=off', '-display', 'none', '-no-reboot']
        with chdir(tmp), subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                          stderr=subprocess.STDOUT) as vm:
            try:
                test_login(vm, password, monitor)
            finally:
                if vm.poll() is None:
                    vm.kill()


if __name__ == '__main__':
    main()
