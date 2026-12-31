# Linux 7.3.11 on star2lte: first test image

**Phone testing pending.** This build uses Linux stable `v7.3.11`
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
an RWX load-segment warning. Physical boot, storage access, display, radio,
charging and audio still need validation on the Exynos S9+.
