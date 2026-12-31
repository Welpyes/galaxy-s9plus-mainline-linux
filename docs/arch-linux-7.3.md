# Linux 7.3.11 on star2lte: first test image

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
Bash and mksh verified BOOT and left USERDATA intact. Phone testing is pending.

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
