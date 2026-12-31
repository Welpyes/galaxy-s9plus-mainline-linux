# Arch Linux ARM on the Exynos Galaxy S9+

For **SM-G965F (`star2lte`)** with an unlocked bootloader and TWRP on
RECOVERY. The Snapdragon S9+ is incompatible. [Build the images and ZIPs](#build)
from source on a Linux PC. This repository does not ship installers.

This branch targets **Linux 7.3.11** in a uniLoader-wrapped BOOT image.
The initramfs mounts USERDATA (`/dev/sda25`) and runs `/sbin/init`. Use the
[full installer](#standalone-twrp-zip-installers) for the first 7.3 test.
It **erases USERDATA, including internal storage**. Keep VENDOR intact.
An older boot log may say “Ubuntu” before it hands control to Arch.

Arch starts a login prompt on `tty1` and a separate USB serial login.
NetworkManager starts automatically with no saved Wi-Fi credentials. There is
no desktop, on-screen keyboard or SSH server. The image
keeps the watchdog and CPU/GPU stability settings. Suspend is disabled because
the phone cannot reliably resume. The kernel includes [USB keyboard](#usb-keyboard)
support. See [the original port](README.ubuntu.md) for its history,
credits and Ubuntu-specific instructions.

## Hardware compatibility

This table covers the default **Arch Linux ARM console image** on `star2lte`.
It reflects phone tests on Linux 7.1, including kernel `#19` for display
switching. Linux 7.3.11 build `#1` also booted on the phone. The new USERDATA
build includes [internal audio and microSD](#audio-and-microsd).
The [WirePlumber timing rule](docs/arch-pipewire.md) for both outputs is built into USERDATA.

✅ Working on the phone · 🟡 Partial or still under test ·
❌ Unavailable in this image · ❓ Untested

| Component | Status | Summary |
|---|:---:|---|
| Display | ✅ | **720 × 1480 by default**. [Switch to 1080 × 2220 or 1440 × 2960](#runtime-kms-boot-only-update) at 60 Hz without rebooting. |
| Panel recovery | ✅ | [Automatic green-screen recovery](#first-boot) puts the panel to sleep for five seconds before `tty1` starts. |
| Desktop | ❌ | Text console only. No desktop, display manager or on-screen keyboard. |
| GPU | ✅ | The Mali-G72 MP18 works with the Panfrost driver. |
| Storage | ✅ | Arch boots from the internal UFS 2.1 drive. The ext4 filesystem expands to fill USERDATA. |
| microSD | ✅ | Card access tested on kernel `#19`. Mount cards manually. The slot supports UHS-I, FAT and exFAT. |
| Touchscreen | ✅ | The S6SY761 touchscreen supports touch input. |
| Wi-Fi | ✅ | BCM4361 with `brcmfmac` and built-in firmware. Connect through [NetworkManager](#networking-from-the-console) using `nmtui` or `nmcli`. |
| Bluetooth | ❌ | Bluetooth support is disabled in the console kernel. |
| USB-C DisplayPort | ❌ | No external display output, including HDMI through a dock. |
| USB host | ✅ | [USB keyboards](#usb-keyboard) work at `tty1` through an OTG adapter. Reconnecting the PC restores USB serial. |
| USB-C dock | 🟡 | The tested dock has a USB 2.0 hub. **Leave the dock’s charging input disconnected.** Simultaneous charging and host mode are unsupported. |
| USB 3.0 | ❓ | [Build #3](docs/arch-linux-7.3.md#build-3-usb-30-test) booted on the phone, which reported USB 2.0 (`high-speed`). SuperSpeed negotiation remains unverified. |
| USB storage and Ethernet | ❓ | Drivers are built in. Physical drives and Ethernet adapters remain untested on Arch. |
| USB device mode | ✅ | USB serial login at 115200 8N1. The image provides no USB network interface or SSH server. |
| HDMI audio | ❌ | The console image has no DisplayPort audio path. |
| Speaker | ✅ | Stereo playback tested with the [S9+ timing rule](docs/arch-pipewire.md). Keep gain low. |
| Headphone jack | ✅ | CS47L93 playback tested on PCM 0. Check the selected output before playback. |
| Microphones | ❓ | Two internal PDM microphones on PCM 0. No headset microphone. |
| Battery telemetry | ✅ | The fuel gauge reports charge, voltage and current. The pack thermistor supplies [temperature readings](#power-build-checks). |
| Charging | 🟡 | Charging worked on the phone with [build #2](docs/04-drivers.md#arch-usb-input-recovery). The 900 mA input ceiling remains. Thermal cutoffs passed simulation only. |
| Vibration | ❌ | The haptic driver is absent. |
| Notification LED | ❌ | No charging or battery status light. |
| Buttons | ✅ | Power, volume and Bixby buttons work. Bixby maps to `KEY_CAMERA`. The console has no lock screen or power menu. |
| CPU scaling | ✅ | Both CPU clusters use `schedutil`. The stability service sets a 1066 MHz minimum on the M3 cluster. |
| Power management | 🟡 | Memory frequency scaling is active. Deep CPU idle is unavailable and suspend is disabled. |
| Hardware watchdog | ✅ | The kernel arms the watchdog at boot. systemd takes over with a 30-second timeout. |
| Cameras | ❌ | No photo or video capture. |
| Mobile network | ❌ | The image omits the modem software. No LTE data, calls or SMS. |
| Fingerprint reader | ❓ | Untested on Arch. |
| Motion sensors | ❓ | Untested on Arch. |

## Flash

Already running the Arch 7.3.11 charging build? Use the [build #3 BOOT-only
USB 3.0 test](docs/arch-linux-7.3.md#build-3-usb-30-test) to keep your files.
The [build #3 full installer](docs/arch-linux-7.3.md#build-3-full-installer)
also includes a fresh Arch USERDATA image and **erases internal storage**.

### First Linux 7.3.11 test

See the [build #1 checks and installer checksum](docs/arch-linux-7.3.md)
for the first test image. Locally rebuilt images will have different checksums.

Back up BOOT and USERDATA off the phone. Keep the working 7.1 installer
available in recovery. Install `boot-s9plus-7.3.11-full-ERASES-USERDATA.zip`
as described [below](#standalone-twrp-zip-installers). This installs matching
audio, microSD and exFAT modules. The 7.1 modules cannot load on 7.3.11.
To roll back after a full install, restore both partitions from the same
backup or reinstall the previous full ZIP. Reinstalling also erases USERDATA.

After boot, check `uname -r` for `7.3.11-star2lte-tty`, then check
`systemctl --failed`, `lsblk`, `nmcli device` and `cat /sys/devices/system/cpu/online`.
Test USB serial before switching to OTG. Check panel recovery, [all six KMS
transitions](#optional-live-tty-test), Wi-Fi, microSD and both audio outputs.

### Upgrade an existing Arch installation

These BOOT-only instructions apply to builds with compatible installed modules.
For the 7.1 to 7.3.11 transition, follow the full-install instructions above.

Back up BOOT and keep the backup accessible in recovery. Use only the
[BOOT-only ZIP](#runtime-kms-boot-only-update) to update the kernel.
**Leave USERDATA alone.** Older installations may also need the current
[`s9p-green-screen`](device/arch/usr/local/sbin/s9p-green-screen) script in
`/usr/local/sbin/` for full-sleep recovery. Keep its executable permission.

Leave the PC cable in until `tty1` starts on this first boot. Check the
[battery sensor](#power-build-checks) over USB serial before trying the OTG
adapter. The kernel masks the earlier
`s9p-usb-keyboard.service` on every boot. No module installation is needed.
Builds of one kernel release can share `uname -r`. Check the BOOT readback hash to distinguish them.
To roll back, flash your saved **wrapped** BOOT image from TWRP the same way.
If the old USB module bundle is installed, its service can run again on rollback.

### Runtime KMS BOOT-only update

`boot-s9plus-7.3.11-boot-only.zip` defaults to **720 × 1480**.
Early boot stays at 1440 × 2960 until DECON takes over. The internal DSI
connector then advertises three 60 Hz modes through DRM/KMS:

| Mode | Packed stride | Selection |
|---|---|---|
| 720 × 1480 | 2880 bytes | Preferred; TTY at boot |
| 1080 × 2220 | 4320 bytes | Available at runtime |
| 1440 × 2960 | 5760 bytes | Native, available at runtime |

In GNOME, open **Displays** in **Settings**, select the built-in display, choose a
resolution and apply it. A compositor can save its own preference. Switching
uses the running kernel and may briefly show black. The BOOT-only update
keeps the existing TTY-only system and installs no desktop or packages.

Kernel `#19` passed all six transitions on a STAR2 phone and restored the
original 720p console. Full-sleep recovery also passed. Build numbers vary
locally. Desktop settings still need testing. A hang or black screen may
require manual rollback. See the
[driver notes](docs/04-drivers.md#star2-runtime-display-modes) for details.

Back up BOOT. Verify the new ZIP on the PC:

```bash
(cd dist/twrp && sha256sum -c boot-s9plus-7.3.11-boot-only.zip.sha256)
```

Select the verified ZIP in TWRP's **Install** screen. After `INSTALL VERIFIED`,
reboot **System** yourself. **Do not write, format or wipe USERDATA.**
Never flash `dist/m73-*/boot.img`.

After boot, collect these checks over USB serial:

```bash
uname -a
cat /sys/module/s9p_decon/parameters/resolution
cat /sys/class/drm/card*-DSI-*/modes
for fb in /sys/class/graphics/fb*; do
    printf '%s\n' "$fb"
    cat "$fb"/name "$fb"/virtual_size "$fb"/stride
done
dmesg | grep -Ei 's9p-decon|DECON scanout|DSU|restor|panel|green-screen|shadow'
systemctl show -p Result -p ExecMainStatus s9p-green-screen.service
```

Expect all three modes and a 720 × 1480 console with a 2880-byte stride.
The read-only `resolution` parameter records the boot request. The modes file
lists available resolutions; the fbdev dimensions describe the console buffer.
Use the active DRM CRTC or compositor settings to check a runtime switch.
Unsupported panels or unexpected boot geometry retain only native 1440p. Confirm normal
colors and complete text across the screen after the five-second recovery
cycle. Once the console is stable, repeat recovery with
`systemctl restart s9p-green-screen.service`, then test an OTG keyboard, the multifunction dock,
return to USB serial, and Wi-Fi. Record any resets or display corruption.
Battery, performance and temperature effects remain unmeasured. To roll back,
restore your BOOT backup in TWRP and leave USERDATA unchanged.

#### Optional live TTY test

Build the small [KMS test](scripts/ci/test-kms.c) on the PC with the ARM64
cross-compiler and Linux UAPI headers. It only links against libc. If the
cross-toolchain lacks `drm/drm.h`, run `sudo make -C /mnt/build/src/mainline
O=out ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- headers` and add
`-I/mnt/build/src/mainline/out/usr/include` to the compiler command.

```bash
mkdir -p dist
aarch64-linux-gnu-gcc -Os -Wall -Wextra -Werror -s scripts/ci/test-kms.c -o dist/test-kms
```

With the 720p TTY awake and no compositor running, connect one S9+ by USB.
Close other serial terminals. Run the following on the PC and log in as
root at the phone's serial prompt:

```bash
python3 scripts/ci/test-kms.py --cycle
```

The runner checks the board and console, transfers `dist/test-kms` into a
temporary directory under `/run`, verifies its checksum and runs the test.
For diagnostics alone, use `--report` instead. Both save a local log under
`build-logs/` after login. Review logs for device identifiers before sharing.

Alternatively, copy the binary to `/run/test-kms` yourself and run these
commands as root on the phone over USB serial:

```bash
port=(/sys/class/drm/card*-DSI-1)
card=${port[0]##*/}
chmod 700 /run/test-kms
/run/test-kms --cycle "/dev/dri/${card%-DSI-1}"
```

The test checks the preferred mode and runs three atomic `TEST_ONLY` commits.
It then displays a blue 1080p grid, a green native grid and the 720p console,
followed by green, blue and the console. Each step lasts two seconds. Check
for intact borders, steady colours and legible text when the console returns.
The test checks flip events and CRTC readback and attempts to restore the
original console buffer on failure. Keep the kernel log from the same boot.

### Fresh installation only

**Writing USERDATA erases the installed system and personal files, including
internal storage.** Back up BOOT and USERDATA off the phone first. Use the
[full TWRP ZIP](#standalone-twrp-zip-installers) or the following raw ADB
procedure. Choose one method.

1. From this checkout, verify both files. Stop on any error.

   ```bash
   (cd dist/image-k73 && sha256sum -c SHA256SUMS)
   (cd dist/uniloader && sha256sum -c boot-s9plus-7.3.11.img.sha256)
   ```

2. Boot TWRP (Volume Up + Bixby + Power). Connect USB, uncheck **Data** in
   **Mount**, and check `adb devices -l`. Use only the intended `star2lte` in
   recovery. Set `S9PLUS_SERIAL` to its serial if needed.

3. Write the raw ext4 image:

   ```bash
   python3 scripts/flash/flash_s9plus_rootfs_adb.py dist/image-k73/s9plus-arch-rootfs.img
   ```

   Wait for `USERDATA_READBACK_VERIFIED` and check the final filesystem report.
   Stay in recovery on errors. The same command resumes interrupted transfers.

4. Flash the matching wrapped BOOT. The script verifies the readback and
   **automatically reboots**. Never flash `dist/m73-*/boot.img`.

   ```bash
   python3 scripts/flash/flash_s9plus_boot_adb.py dist/uniloader/boot-s9plus-7.3.11.img
   ```

   Do not install the TWRP app or format Data after writing the image.

### Standalone TWRP ZIP installers

The [build steps](#build) produce two ZIPs under `dist/twrp/`:

- `boot-s9plus-7.3.11-boot-only.zip`: preserves USERDATA.
- `boot-s9plus-7.3.11-full-ERASES-USERDATA.zip`: **erases Arch, installed packages,
  settings, personal files and internal storage**.

Both have `.sha256` sidecars. Check the selected ZIP before copying it:

```bash
(cd dist/twrp && sha256sum -c boot-s9plus-7.3.11-*.zip.sha256)
```

Back up the phone off-device first. Use **Install** in TWRP on
`star2lte`. For a full install, place the ZIP on microSD (`/external_sd/`) or
USB storage (`/usb_otg/`), or use **Advanced → ADB Sideload**. The full installer
rejects ZIPs on internal storage. Do not decrypt Data; uncheck **Data** under
**Mount** if TWRP cannot unmount it. Do not queue other ZIPs that need internal
storage after a full install.

The installer checks the device, partition mappings, sizes and all payload
checksums before any image writes. It uses at most one 64 MiB image chunk as
scratch space in recovery, verifies every partition readback, and writes BOOT
last. RECOVERY is never written. Keep power stable: an interrupted write is
not automatically rolled back. On error, stay in recovery and correct the
problem before rebooting. After `INSTALL VERIFIED`, reboot **System** yourself.
Do not format Data afterward or install the TWRP app.

The ZIPs are unsigned; the checksum sidecars detect corruption, not an
untrusted publisher. A recovery enforcing ZIP signatures needs an independently
trusted signing setup. Automated tests cover archive creation and simulated
partition writes, including TWRP's shell under emulation. The BOOT-only path
has worked on the phone. The full KMS ZIP has only been tested in simulation.
The installer handles high-numbered UI descriptors and missing shell temporary
directories seen with TWRP 3.7.1.

## First boot

The root filesystem expands to fill USERDATA. `s9p-green-screen.service` waits
up to ten seconds for the framebuffer owned by the panel's DECON device. It
enables STAR recovery and full panel sleep for five seconds, then wakes
the panel before `tty1` starts. It restores the previous `panel_sleep`
setting on exit. A missing panel control fails the service but does not
prevent login. Older installations need the updated `s9p-green-screen`
script for this behavior with the TTY kernel.

Use a USB data cable and a serial terminal at **115200 8N1**. Look for the
Galaxy under `/dev/serial/by-id/` or `/dev/ttyACM*` on Linux. For example,
`picocom -b 115200 /dev/ttyACM0` opens the USB console. Replace the port as needed.

Press Enter to see the prompt. Fresh images use **`root` / `changeme`** unless
`IMAGE_PASSWORD` was set at build time. Change this public password with
`passwd` before connecting to a network. The archive's `alarm` account is locked.
A BOOT-only upgrade keeps your existing password and packages.

```bash
cat /etc/os-release
systemctl status s9p-green-screen.service
journalctl -b -u s9p-green-screen.service
dmesg | grep -i 'green-screen'
```

Confirm normal colors visually. To repeat the cycle from USB serial, use
`systemctl restart s9p-green-screen.service`. Check for `full sleep` in
the service journal. A successful kernel recovery message alone does not
confirm the color change. A crash or watchdog reset can
return to TWRP; the Arch image leaves the kernel's recovery fallback armed.

To roll back, restore your matched BOOT and USERDATA backups from TWRP.
Alternatively, use the saved Ubuntu build's own flash instructions to write
its `dist/image/s9plus-rootfs.img` and wrapped BOOT. That returns you to the
original Ubuntu image and its original login credentials.

## Audio and microSD

On the original Arch console image, [install the driver packages with pacman](docs/arch-driver-packages.md)
to add either feature without reflashing. The full audio + microSD image
already has both drivers. Do not install the packages over those files.

The new modules, firmware helper, services and ALSA tools are part of USERDATA.
Flashing BOOT alone cannot add them to an older installation. The full ZIP
**erases the installed system and all internal storage**. Make off-device backups first.

### Internal audio

The full image includes PipeWire, WirePlumber and the [playback timing fix](docs/arch-pipewire.md).
Arch runs PipeWire for regular users. After changing the root password, run
`passwd alarm` as root to set a private password for the existing locked
account. Log out and log in as `alarm` to use `pw-play` and `speaker-test`.
The account belongs to `audio` for access over USB serial. No desktop is needed.

On first boot, `s9p-audio.service` reads the phone's own **VENDOR** partition
on internal UFS as read-only ext4 with journal replay disabled. It copies only
the [ABOX firmware](docs/09-audio.md#firmware-and-memory) into `/usr/lib/firmware`.
No firmware is downloaded. If the stock partition or the required
`calliope_sram.bin` and `calliope_dram.bin` are missing, audio skips startup.
You can supply the files from your own stock firmware in `/usr/lib/firmware`
and start `s9p-audio.service`. Leave ABOX loaded once it starts.

For a direct ALSA test, log in as root with other audio clients stopped.
Only root uses the direct ALSA defaults in `/root/.asoundrc`.

```bash
journalctl -b -u s9p-audio --no-pager
aplay -l
arecord -l
arecord -f S16_LE -r 48000 -c 2 -d 5 /run/mic.wav
aplay -D plughw:S9,0 /run/mic.wav   # 3.5 mm headphones
aplay /run/mic.wav                  # speakers, the default output
rm /run/mic.wav
```

Speak while recording. Check both channels on playback. For direct ALSA,
choose `plughw:S9,0` explicitly for headphones. The headset mic
is unsupported. Start with headphones off your ears. Use `alsamixer -c S9` for
volume. Keep speaker gain low: Samsung's DSM protection is unavailable. The
driver limits analog gain to +9 dB and starts at +3 dB. Boot sets digital
volume to −12 dB on both speakers and −40 dB on the jack.

### microSD slot

Use a backed-up card. Confirm the partition name with `lsblk` before mounting
it. This example reads an exFAT or FAT card without writing to it:

```bash
journalctl -b -u s9p-sd --no-pager
lsblk -f
mkdir -p /mnt/sd
mount -o ro /dev/mmcblk0p1 /mnt/sd
ls -l /mnt/sd
umount /mnt/sd
```

Always unmount before removal. Reinsert and check `lsblk -f` for hot-plug.
For a card with UHS-I errors, set `uhs=0` in `/etc/modprobe.d/s9p-sd.conf`
and reboot to try 50 MHz. See [the driver notes](docs/14-microsd.md).

## Power build checks

Keep the first charge supervised. After at least a minute at the login prompt,
run these commands on the phone:

```bash
uname -a
cat /sys/bus/platform/devices/14230000.adc/iio:device*/in_voltage4_raw
cat /sys/class/power_supply/max170xx_battery/{temp,status,health,current_avg}
cat /sys/class/power_supply/max77705-charger/{online,status,charge_behaviour,input_current_limit}
cat /sys/class/power_supply/s9p-usb/{input_current_limit,current_max}
cat /sys/module/s9p_mif/parameters/{cur_khz,why,faulted}
dmesg | grep -Ei 'thermistor|conversion timed out|charge protection|s9p-mif|AICL|USB input'
```

Battery `temp` uses tenths of a degree Celsius. ADC codes 2042, 1575 and 1189
correspond to 25, 35 and 45 °C. Compare several samples during normal use.
The CPU die temperatures use whole degrees and can be considerably higher.
If the pack feels unusually hot, the temperature looks implausible or the
driver reports a protection failure, unplug the charger and stop testing.
Do not force charging or deliberately heat the battery.

On the [build #2 BOOT update](docs/arch-linux-7.3.md#build-2-usb-charging-test),
check the USB current allowance and actual input limit again after reconnecting
the PC. A negative `current_avg` means the battery supplies part of the load.

At idle, look for memory at `421000` kHz with `gpu 0` and `faulted` set to
`N`. A short task can raise the clock. `cur_khz` is the last rate the
firmware acknowledged. To compare against the boot clock, write `N` to
`/sys/module/s9p_mif/parameters/enable`, then `Y` to restore scaling.
Compare battery-only runs with the same brightness, Wi-Fi and workload.
Disconnect all cables and docks while sampling. USB input makes the gauge
report only the net current into or out of the battery.

Check `nmtui`, panel colors, keyboard input through the unpowered dock and
USB serial after reconnecting the PC. Leave the dock's charging input empty.
See [driver details](docs/04-drivers.md#arch-battery-temperature-and-memory-clock).

## Networking from the console

Run `nmtui` and choose **Activate a connection**, or use:

```bash
nmcli device status
nmcli device wifi list
nmcli --ask device wifi connect 'Your SSID'
ip route
getent hosts archlinuxarm.org
```

The prompt keeps the passphrase out of shell history. NetworkManager saves
the profile and handles DHCP and DNS. Wi-Fi power saving is disabled. The
kernel embeds the BCM4361 driver, board firmware and regulatory data. USB
Ethernet adapters can use the built-in drivers through OTG. The PC cable
provides a serial login only. If no Wi-Fi device appears, check:

```bash
rfkill list
iw dev
journalctl -b -u NetworkManager -u wpa_supplicant --no-pager
journalctl -kb --no-pager | grep -Ei 'brcm|pcie|firmware|cfg80211'
```

On first boot `s9p-pacman-keyring.service` creates a local key and loads the
Arch Linux ARM keyring. Before the first `pacman -Syu`, check that this step
finished with `systemctl status s9p-pacman-keyring` and check the clock with
`timedatectl`. The keyring service skips subsequent boots.

## USB keyboard

Connect a USB keyboard using a USB-C OTG adapter. Press Caps Lock, then type at
`tty1`. A direct PC cable selects the USB serial console. The MAX77705 driver
polls the Type-C power role and sets the DWC3 role through the device tree's
USB role switch. The PHY applies host or device settings when DWC3 switches.
The kernel includes generic HID and Apple, Cherry, Microsoft and Logitech
support. Leave the old module installer and the Ubuntu DisplayPort extras off.

For a cold boot with an adapter attached, the current image starts the serial
gadget when its controller reappears. On older Arch images, start the phone
with the PC cable or an empty port if you need serial access later. If you
booted with the keyboard attached and serial stays unavailable, reconnect
the PC and run `systemctl restart usb-gadget.service` from `tty1`.

To diagnose a failed keyboard or panel wake, reconnect the PC **without
rebooting**, log in over USB serial, and run:

```bash
uname -r
journalctl -b -u s9p-green-screen -u getty@tty1 --no-pager
journalctl -k -b --no-pager | grep -Ei 'CC_STATUS0|VBUS|USB role|USB PHY|xhci|usb [0-9]|hid|keyboard|panel|green-screen|shadow'
```

Look for `VBUS on`, `requested USB role host`, xHCI, `USB PHY host`, then
USB enumeration and a HID keyboard. If the log shows `OTG source not confirmed`,
remove the adapter, wait a second, and reconnect it with the keyboard attached.
Returning to the PC cable should show
`VBUS off` and `USB PHY device`. Never force host power into a PC port.

## Build

### Prepare a Linux PC

Use a fresh Ubuntu 24.04 x86-64 VM with Git, sudo and a working Internet
connection. The setup scripts install build tools, configure the arm64 APT
architecture and use `/mnt/build` for the external Linux 7.3.11 source tree.
Run these commands in Bash. Stop if a command fails. No phone is needed.

```bash
# Start in the checkout containing the 7.3.11 port.
mkdir -p dist build-logs .build
sudo scripts/build/setup_build.sh
sudo scripts/build/toolchain.sh
sudo scripts/build/fetch_mainline.sh
sudo apt-get install libarchive-tools gpg gpgv openssl qemu-system-arm libc6-dev-arm64-cross
```

See [kernel setup](docs/02-building.md#one-time-setup) for other build
locations. Download the official [star2lte TWRP 3.3.1-0 template](https://dl.twrp.me/star2lte/twrp-3.3.1-0-star2lte.img.html)
to `.build/twrp.img` and verify it before wrapping. This file supplies the
BOOT header layout and device tree table. The build never writes RECOVERY.

### Build and wrap BOOT

```bash
echo '5b5d2290940203316024a94581107ffad17670bb2f596fd27ef483d3d2685994  .build/twrp.img' | sha256sum -c -
sudo scripts/build/build_stable.sh
# On a fresh checkout there is exactly one build. Confirm it matches BUILD71_OK.
out=$(ls -d dist/m73-* | tail -1)
TWRP_IMG="$PWD/.build/twrp.img" scripts/build/pack_uniloader.sh "$out" boot-s9plus-7.3.11.img
(cd dist/uniloader && sha256sum -c boot-s9plus-7.3.11.img.sha256)
```

Omit `PANEL_RESOLUTION` for the 720p preference. `720` and `1080` choose the
initial and preferred mode while retaining all three resolutions. `1440`
explicitly requests the native-only bootloader handover for recovery. Other
values are rejected. The wrapper refuses to overwrite existing named BOOT images.
For a kernel update only, skip to [Pack the ZIPs](#pack-the-zips).

### Build Arch USERDATA

Build the audio and microSD modules against the completed BOOT tree first.
The module builder uses a temporary kernel configuration and verifies imports
against `out/vmlinux.symvers`. It leaves BOOT and the built-in USB drivers
unchanged. Rebuild the modules for each new kernel, even if `uname -r` matches.
On Linux, use Bash, coreutils, util-linux,
systemd, `bsdtar`, curl, GnuPG (`gpg` and `gpgv`), OpenSSL, e2fsprogs and, on
non-ARM64 hosts, `qemu-aarch64-static`. Rootless builds use subordinate UID/GID
mappings and a private `binfmt_misc` mount (Linux 6.7 or newer). Root builds on
a dedicated cross-builder need an enabled ARM64 `binfmt_misc` handler with
the `F` flag so package hooks work inside the chroot.

On the Ubuntu VM, check the handler and build the image. Set `IMAGE_PASSWORD`
to a private root password of at least eight characters. Keep it exported
until the optional VM test finishes. The default is `changeme`.

```bash
sudo scripts/build/build_arch_modules.sh
sudo systemctl restart systemd-binfmt.service
grep '^flags: .*F' /proc/sys/fs/binfmt_misc/qemu-aarch64
export WORK="$PWD/.build/arch-k73" OUT="$PWD/dist/image-k73"
read -rsp 'Image root password: ' IMAGE_PASSWORD; echo
export IMAGE_PASSWORD
sudo --preserve-env=IMAGE_PASSWORD WORK="$WORK" OUT="$OUT" image/build-image.sh
(cd "$OUT" && sha256sum -c SHA256SUMS)
e2fsck -fn "$OUT/s9plus-arch-rootfs.img"
```

For a rootless build with the prerequisites above, run the module and image
scripts as your user in a fresh workspace. Skip the system-wide binfmt setup.
The module builder refuses to overwrite `dist/arch-modules`. To keep multiple
builds, pass the same fresh `ARCH_MODULES` path to both scripts. The Ubuntu
extras installer is unnecessary.

To produce [pacman packages](docs/arch-driver-packages.md) for existing
installs, run `scripts/build/pack_arch_modules.sh` after building the modules
and before changing the kernel tree. This step needs `bsdtar` with zstd
support and `modinfo`. It writes three packages and `SHA256SUMS` under
`dist/arch-packages/<version>/`. Set `PKGDEST` to a fresh output directory
for a repeat build. No USERDATA build is required for this path.

The builder caches the [generic AArch64 archive](https://archlinuxarm.org/platforms/armv8/generic)
in `$WORK/downloads`, checks the detached signature against the published
[Arch Linux ARM build key](https://archlinuxarm.org/about/package-signing),
and uses the target's pacman to remove the generic kernel, firmware bundle
and extra applications. It performs a full upgrade with signed packages cached
in `$WORK/packages`. The image keeps `base`, `archlinuxarm-keyring` and `nano`,
plus `networkmanager` (including `nmcli` and `nmtui`), `wpa_supplicant`, `iw`,
`usbutils`, `bash-completion`, `less`, `htop`, `tmux`, `alsa-utils`,
`alsa-ucm-conf`, `pipewire`, `pipewire-audio`, `pipewire-alsa`, `pipewire-pulse`,
`wireplumber` and dependencies. The builder copies the S9+ rule directly
into `/etc/wireplumber/wireplumber.conf.d/`.
Set `ARCH_ARM_MIRROR` to another HTTPS mirror if needed. To refresh the base
archive, remove both the archive and its `.sig` before rebuilding.

### Pack the ZIPs

Run the packer once with Python 3.11 or newer. Give it the wrapped BOOT
and its matching `.sha256` sidecar in `dist/uniloader/`. **Never flash
`dist/m73-*/boot.img`.** For a BOOT-only ZIP, omit the `--userdata` argument
and its path. With both images, this command produces both installers:

```bash
python3 scripts/build/pack_twrp.py dist/uniloader/boot-s9plus-7.3.11.img \
    --userdata dist/image-k73/s9plus-arch-rootfs.img
(cd dist/twrp && sha256sum -c boot-s9plus-7.3.11-*.zip.sha256)
```

The packer never overwrites existing ZIPs. Use `--output-dir` to choose a
new directory for another run. See [installer precautions](#standalone-twrp-zip-installers)
before flashing. The full ZIP contains your root filesystem and password hash.

### Test the build

Run the host checks from the same shell. `test-power.py` needs the patched
kernel source and the `out` directory selected in the BOOT step.

```bash
python3 scripts/ci/test-fhd.py
BUILD=/mnt/build python3 scripts/ci/test-power.py "$out/exynos9810-star2lte.dtb"
BUILD=/mnt/build python3 scripts/ci/test-usb3.py "$out/exynos9810-star2lte.dtb"
bash scripts/ci/test-green-screen.sh
bash scripts/ci/test-arch-audio.sh
python3 scripts/ci/test-keyboard-transfer.py
python3 scripts/ci/test-twrp-zip.py
bash scripts/ci/test-kernel-boot.sh "$out/Image" "${ARCH_MODULES:-dist/arch-modules}"
```

The display simulation exercises the driver's mode switches and rollback.
See [Optional live TTY test](#optional-live-tty-test) for physical validation.
`test-kernel-boot.sh` boots the actual kernel from the BOOT build on QEMU
`virt` with a temporary `/init` and the virtual machine's device tree. It
checks SMP, the kernel release and loading exFAT and the ALSA core modules.
It skips uniLoader, the phone's UFS handover and all physical hardware.
For the Arch VM test, use the same `WORK` and `IMAGE_PASSWORD` as the build.
The VM needs a writable working directory. After a root build, give your
user ownership of the top-level work directory only:

```bash
sudo chown "$USER" "$WORK"
python3 scripts/ci/arch-boot-test.py "$OUT/s9plus-arch-rootfs.img"
unset IMAGE_PASSWORD
```

The VM test needs Python 3 and `qemu-system-aarch64`. It boots an enlarged,
disposable copy with the generic Arch kernel and checks login, filesystem
growth, systemd, ALSA tools, PipeWire playback to a virtual output, module dependencies, NetworkManager, DHCP,
simulated Wi-Fi and typing on `tty1` with an emulated USB keyboard.
QEMU cannot validate the phone's bootloader, audio hardware, microSD slot,
BCM4361 radio, Type-C controller, USB gadget or panel. See
[third-party components](THIRD-PARTY.md) before redistribution.
