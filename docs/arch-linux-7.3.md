# Linux 7.3.11 test images on star2lte

**Build #1 booted on the phone.** This build uses Linux stable `v7.3.11`
(`5e357b17c0c27529e0b1b9f1cf9abac3050b4d6f`) and the port at `10477b9`.
The expected kernel release is `7.3.11-star2lte-tty-dirty`, build `#1`.
The `-dirty` suffix comes from applying the board patches in the external
Linux checkout. The compiled device tree matches the one in 7.1 build `#19`.

## Full installer

**This ZIP erases USERDATA, including internal storage.** Follow the
[installation and rollback instructions](../README.md#first-linux-7311-test).
Keep the stock VENDOR partition for audio firmware. Verify the local ZIP
before copying it to external storage or using ADB sideload:

```bash
cd dist/twrp
sha256sum -c boot-s9plus-7.3.11-full-ERASES-USERDATA.zip.sha256
```

SHA-256 for this build only:

```text
705061c4773ec80a34dc7ac2b4673af8be4d02f95b1b0046d1fcb637b77a7c36  boot-s9plus-7.3.11-full-ERASES-USERDATA.zip
62920854eb68b847bffb22980a41b41896b2fd84555b33c44b2966d13806cb2c  boot-s9plus-7.3.11.img
7252b12def1a599594b076aed029c20c370ae748c85e4d3581121a903cde5e1f  s9plus-arch-rootfs.img
```

## Checks completed before flashing

- Verified the wrapped BOOT contains the built kernel and device tree.
  Checked the ARM64 header, embedded configuration and USB role-switch wiring.
- Booted the same kernel on QEMU `virt` with two CPUs and a temporary `/init`.
  Loaded exFAT and six ALSA core modules. This skips uniLoader and UFS.
- Checked ext4 integrity and all 22 installed modules against the build.
  Booted a disposable USERDATA copy with the generic Arch ARM64 kernel.
  Login, filesystem growth, module dependencies, virtual PipeWire playback,
  DHCP, simulated WPA2 and USB keyboard input passed.
- Simulated all six display transitions, rollback, panel recovery, charger
  and OTG policy, audio firmware extraction and keyboard transfer.
- Ran 13 recovery tests under both Bash and mksh. Simulated the full ZIP
  install under mksh on disposable files. Both readbacks matched, with BOOT
  written last.

The kernel build warned about missing prototypes in the USB PHY and ACPM
drivers. The existing uniLoader build emitted Kconfig compiler warnings and
an RWX load-segment warning.

## Build 2 USB charging test

After a dock-to-PC switch on build `#1`, the configured USB port allowed
500 mA. The charger stayed at 100 mA throughout 30 seconds of sampling.
The battery averaged −373 mA at 39.6–39.8 °C. The interrupt count showed
prior AICL activity, but the log did not identify the initial voltage drop.

To keep an existing build `#1` installation, use the BOOT-only update below.
Back up BOOT first. Wait for `INSTALL VERIFIED`, then reboot System manually.
To roll back, use `boot-s9plus-7.3.11-boot-only.zip` from build `#1`.

```text
5f4293144f943b7f3827eb0c837a6a80123c4f9c7710cfd5a5684ba54a00be35  boot-s9plus-7.3.11-charge2-boot-only.zip
fff8959a3c2d47543c7fceb002d3c8485e7ca7c5a1e3793ff90b3239f2fc8234  boot-s9plus-7.3.11-charge2.img
```

The build at `8d6e713` passed the simulated charger checks and booted on
QEMU with the previous exFAT and ALSA modules. Simulated TWRP installs under
Bash and mksh verified BOOT and left USERDATA intact. Charging worked well in a phone test. Input power was not measured.

Check `uname -v` for `#2`. Run the [power checks](../README.md#power-build-checks)
after a minute on the PC and again after switching from an unpowered OTG
adapter back to the PC. On a stable, configured 500 mA port, look for
`500000` in both `s9p-usb/current_max` and `max77705-charger/input_current_limit`.
Repeated AICL events can extend recovery. A busy phone can still discharge
on a PC port. Keep the first test supervised.

### Build 2 full installer

**This ZIP erases USERDATA, including internal storage.** It pairs the same
build `#2` BOOT with the clean Arch USERDATA image from build `#1`. Use
microSD, USB storage or ADB sideload. Follow the [full installation
instructions](../README.md#standalone-twrp-zip-installers) and preserve VENDOR.

```text
586c0e928d6e45ba3b7748e3183239a3fcfab324ebf8dc6ba42d76febb4f6bfd  boot-s9plus-7.3.11-charge2-full-ERASES-USERDATA.zip
```

A simulated mksh TWRP install verified both partition readbacks against
the source images and wrote BOOT last.

## Build 3 USB 3.0 test

**BOOT only for the existing Arch 7.3.11 installation.** The wrapped image
at `7073837` enables SuperSpeed for USB serial and OTG. It keeps the charging
limits from build `#2`. All 22 rebuilt external modules matched the installed
7.3.11 set byte for byte. The Type-C switch is built into the kernel.

The phone booted build `#3` and reported `high-speed` from
`/sys/class/udc/10c00000.usb/current_speed`. This confirms a USB 2.0 link
at 480 Mbps. SuperSpeed would report `super-speed` at 5 Gbps. The reported
result does not identify whether the cable, host port or PHY prevented
SuperSpeed negotiation.

Keep the [build #2 BOOT-only ZIP](#build-2-usb-charging-test) available in
recovery. Verify the test ZIP before copying it to the phone.

```bash
(cd dist/twrp && sha256sum -c boot-s9plus-7.3.11-usb3-boot-only.zip.sha256)
```

```text
82ca80e24695984538e83d4ae319dc61329d4e2b8660ca8525653a34473d4e0e  boot-s9plus-7.3.11-usb3-boot-only.zip
5206161e585a59920de28d5edf363f22a2296f2abb06cce503c3c81301103e30  boot-s9plus-7.3.11-usb3.img
```

Install the BOOT-only ZIP in TWRP. Wait for `INSTALL VERIFIED` and reboot
System manually. Leave USERDATA and VENDOR intact. Do not format Data.
If USB or boot regresses, install `boot-s9plus-7.3.11-charge2-boot-only.zip`
in TWRP to restore build `#2`.

### Phone checks

1. Connect directly to a known SuperSpeed PC port with a 5 Gbps data cable.
   Log in over serial. Run the following commands on the phone, then repeat
   with the USB-C plug reversed.

   ```bash
   uname -v
   cat /sys/class/udc/*/current_speed
   journalctl -k -b --no-pager | grep -Ei 'SuperSpeed|orientation|CC_STATUS0|USB role|dwc3|xhci'
   ```

   Expect `#3` and `super-speed`. The PC should show `5000M` for the phone
   in `lsusb -t`. A PLL lock message alone only confirms PHY startup.
   A USB 2.0 data cable should still give `high-speed` and working serial.
2. Check a keyboard at `tty1` through the OTG adapter and multifunction dock.
   **Leave the dock's charging input disconnected.** The previously tested
   `1a40:0101` hub is USB 2.0. For a host speed test use a known SuperSpeed
   adapter and low-power USB 3 drive. On the phone, check the drive's own
   `lsusb -t` line for `5000M`. A root hub alone cannot establish drive speed.
3. Reconnect the PC, confirm serial returns and repeat the [charging
   checks](../README.md#power-build-checks). If only cold boot reaches
   SuperSpeed, record the kernel log after replugging, before rebooting.

### Local verification

QEMU booted the actual kernel with exFAT and six ALSA core modules.
The DTB and simulated register checks covered lane reversal, replug, power
cycling, PLL failure, dock debounce, charging limits and AICL recovery.
Simulated Bash and mksh TWRP installs verified the wrapped BOOT readback
and preserved USERDATA. The kernel and uniLoader warnings listed for build
`#1` remain. The phone reported USB 2.0 speed; SuperSpeed and repeated
hotplug still need phone tests.

### Build 3 full installer

**This ZIP erases USERDATA, including internal storage.** It uses the same
build `#3` BOOT and the clean Arch USERDATA image from build `#1`. The 22
audio and microSD modules already matched build `#3` byte for byte. The
installer keeps VENDOR intact. This package retains the reported USB 2.0
behavior; it adds no further changes to the SuperSpeed driver.

```bash
(cd dist/twrp && sha256sum -c boot-s9plus-7.3.11-usb3-full-ERASES-USERDATA.zip.sha256)
```

```text
e84d8e69b24a0e9747c61041563e744cf01c28c5214665a9bc5511e1b5b6602c  boot-s9plus-7.3.11-usb3-full-ERASES-USERDATA.zip
```

The archive is 278,474,242 bytes (265.6 MiB). The source USERDATA image
passed its checksum and a read-only filesystem check. The packaged payloads
matched the source images. Recovery simulation under Bash and mksh verified
both partition readbacks and wrote BOOT last. Previous installers remain
available for rollback.

Back up your files off the phone first. Put the ZIP on microSD or USB
storage, or use ADB sideload. Follow the [full installation
instructions](../README.md#standalone-twrp-zip-installers). Wait for
`INSTALL VERIFIED`, then reboot System manually. Do not format Data or
install the TWRP app.

## Build 4 page-flip completion and stable kernel release

**Ready for a phone test. Actual 60 FPS operation remains unverified.**
Build `#4` uses Linux `v7.3.11` and port source commit `2d74e87`. Its
release is `7.3.11-star2lte-tty` and its version is
`#4 SMP PREEMPT Fri Jan  1 23:37:43 AWST 2027`. The user confirmed the
charging fix works well. This build keeps that fix and the USB 3 candidate.
USB SuperSpeed and 15 W charging remain unconfirmed.

### Display correction

Address-changing flips complete from FRAME_START after the active IDMA
shadow address matches the target and the relevant shadow requests clear.
The IRQ snapshots event generation before vblank accounting and delivers
completion once. Each worker keeps its original CRTC state so an immediate
next-state swap cannot lose its event. Commit cleanup waits for `flip_done`.

A latch failure retains both possible DMA allocations and rejects further
active commits. Disable releases those references only after observing the
permanent black buffer active. Failed recovery can require reboot.
Same-address commits retain their existing event path. Existing enable-path
latch warnings remain. All three modes and VT recovery need phone testing.
See [the investigation](../DISPLAY_PAGE_FLIP_30FPS.md) for baseline evidence.

### Module compatibility and USERDATA

Disabling `CONFIG_LOCALVERSION_AUTO` and explicitly setting `LOCALVERSION`
removes `-dirty`. The external kernel checkout still carries the intended
port changes. Build output records the upstream base, port commit, applied
patch and source snapshot.

All 22 audio and microSD modules were rebuilt for the new release path.
The kernel embeds a verified module kit and dependency indexes. The BOOT-only
installer writes BOOT in recovery. On first normal boot, initramfs adds
`/usr/lib/modules/7.3.11-star2lte-tty` when absent. Existing accounts, files,
old module releases and later owner driver updates stay intact. Invalid kit
checksums or a failed copy leave a rescue shell before handover. Module
installation uses a temporary directory and same-filesystem rename.

The full image is a separate clone of the verified clean build `#1` USERDATA
image with the new module kit added. It keeps the previous module release for
rollback. Original images and previous installers remain unchanged. Console,
Wi-Fi, USB serial, watchdog, green-screen recovery, audio and microSD settings
are retained. No desktop or SSH server was added.

### Local packages

Both ZIPs and their `.sha256` sidecars are in `~/Documents`. The combined
`SHA256SUMS-s9plus-7.3.11-display4` file verifies both ZIPs there.

| Package | Bytes | Effect |
| --- | --- | --- |
| `boot-s9plus-7.3.11-display4-boot-only.zip` | 13,060,403 | Preserves USERDATA, adds matching modules on first normal boot |
| `boot-s9plus-7.3.11-display4-full-ERASES-USERDATA.zip` | 279,800,294 | Fresh BOOT and USERDATA installation |

**The full ZIP erases USERDATA, including internal storage.** Back up off the
phone. Put the full ZIP on microSD or USB storage, or use ADB sideload.
VENDOR and RECOVERY stay intact. Wait for `INSTALL VERIFIED`, then reboot
System manually. Do not format Data or install the TWRP app.
Fresh full-install login is `root` / `changeme`. Change it immediately with
`passwd`, then set `passwd alarm`. BOOT-only preserves existing passwords.

```text
25786c419be6354f30c82d252771c0e5cf2fef7457d4723a377e1505b95d775c  boot-s9plus-7.3.11-display4-boot-only.zip
055c616656dda29fce54db114ce4ef547812251278c60b96f8d3d0d465b3420d  boot-s9plus-7.3.11-display4-full-ERASES-USERDATA.zip
8ee6a8f86d5e8d1f1e5bde93fd81b98a96be85e90fd00920bb8ffba13f32eef9  boot-s9plus-7.3.11-display4.img
d768cdbcaa7f7b293ab4d5e100f81ab3d5fbf95657b7c4c6e5e2637356868eb2  s9plus-arch-rootfs.img
```

Final build output is `dist/m73-20270101T153635Z/`, with matching modules in
`dist/arch-modules-k73-display4/` and USERDATA in `dist/image-k73-display4/`.
The initial compile at `dist/m73-20270101T153215Z/` is an intermediate build.
The two-pass build uses `KBUILD_BUILD_VERSION=4`. Build the kernel first,
then run `build_arch_modules.sh` with an unused `ARCH_MODULES` destination.
Repeat `build_stable.sh` with that same `ARCH_MODULES` value to embed the kit.
Only package the final wrapped BOOT image from `dist/uniloader/`.

### Local verification

- The extracted-driver UBSan harness passes all six resolution transitions,
  alternating flips at every mode, IRQ timing and duplicate IRQs, event state
  changes, vblank acquisition failure, retained framebuffer references and safe disable.
  Reintroducing the next-state event read fails the regression test.
- Six module migration tests pass. Real-kit staging rejects mismatched release,
  corrupt checksums and missing checked metadata.
- QEMU boots the actual final Image and loads exFAT plus six ALSA core modules.
  BusyBox installs the embedded kit, preserves rollback and owner changes, and
  rejects an intentionally corrupt kit. The log records `MODULE_MIGRATION_OK`
  and `KERNEL_BOOT_OK`. Its checksum warning belongs to that negative test.
- All module vermagic values, kernel headers, embedded configuration, ext4
  integrity, module hashes and indexes pass. Console services, empty caches,
  absent SSH server and the target WirePlumber rule also pass verification.
- Charging/AICL, USB 3 candidate, keyboard, audio firmware and green-screen
  simulations pass. The board DTB is byte-identical to build `#3`.
- Thirteen recovery tests pass under Bash and mksh. The actual BOOT ZIP passes
  both shells with exact readback and unchanged USERDATA fixtures.
- The actual full ZIP passes both shells with complete BOOT and USERDATA
  readback verification. BOOT is written last. All 120 recorded prior artifact
  checksums remain unchanged. Both Documents copies pass their checksums.
- A disposable USERDATA copy boots with the generic Arch ARM64 kernel.
  Login, filesystem growth, both module dependency trees, PipeWire playback,
  DHCP, simulated WPA2 and USB keyboard/Caps Lock checks pass. First-boot
  package-keyring setup exceeded the original four-minute login deadline.
  A rerun with a ten-minute initial-login wait completed successfully.

The inherited USB PHY/ACPM missing-prototype and uniLoader Kconfig/RWX
warnings remain. No extra host packages were installed. The phone was not
flashed or rebooted. Build `#4` has not been pushed or published on GitHub.

### Phone cadence test

The standalone `scripts/ci/kms-cadence.c` probe now accepts a width argument.
Copy it to the phone and run from its active local TTY with other graphics
sessions stopped. Verify the DRM device name after reboot.

```bash
cc -Wall -Wextra -Werror -O2 $(pkg-config --cflags libdrm libseat) kms-cadence.c -o kms-cadence $(pkg-config --libs libdrm libseat)
for width in 720 1080 1440; do
    LIBSEAT_BACKEND=logind timeout --signal=TERM --kill-after=5s 15s ./kms-cadence /dev/dri/card2 180 "$width"
done
```

Each run must report the requested mode and `KMS_RESTORED`. Alternating flip
intervals should approach 16.7 ms and sequence steps should usually be one.
Check visible tearing, same-address commits, client exit, VT return, mode
switching, green-screen recovery, USB input and kernel warnings.
QEMU cannot validate the Exynos display, charging/USB hardware, UFS, radio,
audio or microSD behavior.
