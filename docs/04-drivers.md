# The drivers

Every file in `src/` is here because mainline has no Exynos 9810 support for
that block. `scripts/build/apply_drivers.sh` installs them into the kernel
tree before every build, so the tree itself stays a pristine checkout.

| src/... | lands in the tree as |
|---|---|
| `ufs/ufs-exynos9810.c`, `ufs/ufs-cal-9810.[ch]` | `drivers/ufs/host/` |
| `soc/s9p-acpm.c`, `s9p-g3d.c`, `s9p-g3d-pd.c`, `s9p-clkgate.c`, `s9p-max77705-muic.c` | `drivers/soc/samsung/` |
| `soc/s9p-acpm.h` | `include/linux/soc/samsung/` |
| `cpufreq/s9p-cpufreq.c` | `drivers/cpufreq/` |
| `pci/pcie-exynos9810.c` | `drivers/pci/controller/dwc/` |
| `usb/phy-exynos9810-usbdrd.c` | `drivers/phy/samsung/` |
| `gpu/drm/s9p/` | `drivers/gpu/drm/s9p/` |
| generated at build time | `drivers/gpu/drm/sysfb/exynos-bootfb.c` |
| `mainline-dts/exynos9810-star2lte.dts` | `arch/arm64/boot/dts/exynos/` |

## UFS -- src/ufs/

Mainline's `ufs-exynos.c` covers exynos7, exynosauto, fsd and gs101. The 9810
sits between them and its PHY calibration matches none of them. Rather than
guess a variant, this port keeps **Samsung's own `ufs-cal-9810` sequence** --
the code that shipped on this phone, unchanged -- and rewrites only the glue
against the current `ufshcd` variant API:

| hook | does |
|---|---|
| `.hce_enable_notify(PRE)` | host software reset, host init, device reset |
| `.link_startup_notify(PRE/POST)` | `ufs_cal_pre_link` / `ufs_cal_post_link` |
| `.negotiate_pwr_mode` | clamp to what the board asks for: HS gear 3, 2 lanes, series B |
| `.pwr_change_notify(PRE/POST)` | `ufs_cal_pre_pmc` / `ufs_cal_post_pmc` |
| `.hibern8_notify` | `ufs_cal_pre_h8_exit` / `ufs_cal_post_h8_enter` |

The calibration derives every UNIPRO timer from the UNIPRO clock, so that rate
has to be right -- see [01-hardware.md](01-hardware.md).

## Display

Two drivers, in the order the boot uses them.

### exynos-bootfb.c -- the bootloader framebuffer as KMS

Samsung's bootloader leaves DECON scanning out the framebuffer at
`0xcc000000` (it is what shows the boot logo) and keeps refreshing it. That
buffer is a working scanout with no display driver at all -- which is exactly
what `simpledrm` drives.

What `simpledrm` cannot do is get a GPU attached to it. Mesa pairs a
display-only KMS driver with a render node through **kmsro**, and kmsro works
off a list of driver names. `simpledrm` is not on that list; `exynos` is.

So the driver is `simpledrm` **verbatim**, regenerated from the kernel tree
with `sed` on every build so it cannot drift from the kernel it is compiled
against, with `DRIVER_NAME` changed to `exynos`.

### gpu/drm/s9p/s9p-decon.c -- the real scanout driver

`DECON=1` hands the display over from the bootloader framebuffer to a
`drm_simple_display_pipe` that programs DECON's own IDMA address register.
The driver evicts simpledrm itself with
`aperture_remove_conflicting_devices()`, so early boot is identical to the
proven bootfb builds.

Three things in it are load-bearing.

**The flip latch.** A page flip writes the new scanout address and then has to
wait for DECON's shadow registers to take it (`decon_reg_update_req_and_unmask`
then `wait_update_done_and_mask`, the vendor's handshake). Without the wait
the address lands mid-frame: the user sees the *old* contents for one frame
and the new ones appear a moment later -- the "first an artefact, then it
loads" symptom.

    obj = to_drm_gem_dma_obj(fb->obj[0]);
    s9p_decon_program_address(priv, obj->dma_addr, fb->pitches[0]);
    if (s9p_wait_shadow_idle(priv))
            drm_err_ratelimited(&priv->drm, "flip did not latch within 50 ms");

**The poll period.** `SHADOW_POLL_US` is 250 us, not 10. At 10 us the wait
alone was about 1600 wakeups per frame.

**Panel power.** The Arch TTY build sets `s9p_decon.panel_sleep=0` for normal
blanking. DCS `0x28` (display off) alone left the tested panel green even
when the kernel reported successful recovery. `s9p-green-screen.service`
temporarily enables full panel sleep for five seconds, unblanks before
`tty1` starts and restores the original setting. A timeout during display off
still allows a wake, and the driver retries a timed-out display on once.

With `s9p_decon.panel_sleep=1`, blanking sends a black frame, `0x28` and
then `0x10` (sleep in) after 20 ms. On wake from sleep, the calibrated
driver resets the panel (`gpa3-4`), restores
DSC and the display settings, then checks the ready signal (`gpg2-2`).
DECON queues the first frame before the driver turns the display on.

### STAR2 runtime display modes

The stable build and driver default to `s9p_decon.resolution=720`. The early
framebuffer stays native until DECON takes over. A successful handover exposes
all three 60 Hz modes to atomic KMS clients. The initial mode is also the
preferred connector mode and stays preferred across runtime changes.
`PANEL_RESOLUTION=1080` overrides the preference at build time. An explicit
`PANEL_RESOLUTION=1440` selects the native-only recovery path.

| Mode | Frame | Slice per encoder | Compressed width per encoder | DSIM LP reference | Scaler byte |
|---|---|---|---|---|---|
| 1 | 1440 × 2960 | 720 × 40 | 240 | `0x0ea0` | `0x01` |
| 2 | 1080 × 2220 | 540 × 30 | 180 | `0x14ef` | `0x02` |
| 3 | 720 × 1480 | 360 × 74 | 120 | `0x1b77` | `0x00` |

Samsung's `s6e3ha8_star2_ddi` device tree node, PPS height `0x05c8` and
inclusive PASET end `0x05c7` agree on 1480 rows. The panel header's comment
giving 1048 rows is a typo. At 32 bits per pixel, a packed 720p image takes
one quarter of the native framebuffer bytes. The panel still drives the full
physical array and the host retains its clock settings.

Only identified STAR2 panels `0x911443` and `0x911453` qualify. The driver checks
the active route before reading the two DSC encoders or G0 preprocessor.
Samsung's `dpu_dma_type_to_channel()` maps G0 to CHMAP 5. The DT adds only the
G0 preprocessor page at `0x16021000`. A different channel, missing resource
or unexpected geometry at probe keeps native scanout. The driver never scans DPPs.
It drains pending shadow requests, masks the TE trigger, waits for DECON, IDMA
and DPP to idle, then saves every changed field.
It then clears DECON's per-frame enable, requests a global update and waits
for RUN_STATUS to clear before writing OUTFIFO's unshadowed size registers.
Masking TE alone does not stop the controller. Restart sets both enable bits,
publishes the global/window update, waits for RUN_STATUS and only then unmasks
TE, following Samsung's `decon_reg_start()`. If a per-frame stop times out,
the transaction tries the vendor's instant-stop sequence without resetting or
discarding the inherited route. This also lets rollback attempt to stop a
failed transfer rather than only waiting for it to become idle.
Samsung's panel sequence sends the requested PPS, CASET/PASET and scaler command.
The host transaction updates both DSC encoders, OUTFIFO, blender, DSIM and the
active IDMA and DPP geometry, preserving unrelated register bits and the inherited route.

The panel PPS describes the full picture. Each host encoder describes half
the picture, with one slice across its width. The host keeps
Samsung's pre-VESA-SCR-v4 encoder delay rather than copying the decoder delay.
A permanent black buffer covers a full native frame plus 64 bytes. The first
transfer uses its base address. Two more submissions switch to base + 64 and
back to verify the normal flip path before accepting any new mode.
Global and window shadow requests publish the change together; completion
requires a latched update, fresh DSIM raw frame-done status and the new active
DMA source size, cropped size and matching DPP size. The transaction acknowledges
only DSIM's frame-done flag before
restarting, so a flag left by an earlier transfer cannot certify the new frame.
It does not depend on DECON's pending register: probe disables DECON observation
interrupts before switching, and an enabled IRQ handler can also acknowledge
DECON's pending bit before a polling reader sees it. Unrelated DSIM status bits
remain intact, and the same completion check protects rollback.
The check also requires the active DMA source address to match and DMA, DPP and
DECON to become idle. DSIM status alone cannot certify a still-busy pipeline.
After a switch error the driver attempts to restore the previous panel commands,
host fields, DMA address and pitch. A failed restore masks the trigger. At boot
this prevents DRM registration; at runtime further commits fail with `EIO`.
Failure logs distinguish controller start, shadow latch, DSIM frame completion and
active DMA geometry timeouts. They include the validated route's DECON,
DECON interrupt-enable, DSIM, DMA and DPP status without probing other channels.

The DRM connector reports exact timings without CVT rounding 1080 down to
1072. Atomic checks validate the requested mode and a full-size, linear
XRGB8888 primary buffer without touching hardware. Offsets, cropping, custom
timings and DMA addresses outside the 32-bit range are rejected. With DSU
active, IDMA source width follows the pitch in pixels, including row padding.
The DMA crop and DPP use the visible width. Only the native-only fallback
retains the inherited packed, address-only flip path.

For a geometry change, the driver prepares the new plane, drains the prior
commit and checks that the active DMA banks match the pinned old framebuffer.
It holds the panel mutex across host and panel changes so a brightness update
cannot interleave DSIM commands. The driver verifies the three transfers on
black before swapping DRM state. A failed transaction can therefore return an
error to the caller while DRM still owns the previous frame. This verification
runs synchronously even for a nonblocking modeset. The nonblocking worker
waits for rendering before submitting the new primary and completing the flip
event. Ordinary page flips use the standard atomic helper.

An active-to-active modeset keeps the panel awake. A real disable parks DSU
on the permanent black buffer so a later wake cannot restore a released client
buffer. Full-sleep restart uses the last selected PPS, scaler and address window
for green-screen recovery. Native runtime selection restores the bootloader's
DSIM LP reference and uses the same DSU submission path as the two lower modes.

The panel bytes and sequence come from `s6e3ha8_star2_a3_s0_panel.h`, and host
fields follow Samsung's `dpu_9810/{dsu,decon_reg,dsim_reg,dpp_reg}.c` at donor commit
`388269c371ebbac9be1dc3f51df9c200622cba74`. Run
`python3 scripts/ci/test-fhd.py` for simulated switching, each panel command
failure, rollback, native retention, framebuffer checks and repeated full-sleep
recovery. The simulation covers masked or consumed DECON completion interrupts,
stale DSIM flag rejection and missing fresh link completion, including rollback.
On a STAR2 panel (`911443`), kernel `#19` booted at 720 × 1480, completed
all six directed transitions in one boot and restored the original console
framebuffer. The [live test](../scripts/ci/test-kms.c) checked flip events,
CRTC readback and a padded 4352-byte pitch at 1080 × 2220. Each switch logged
three verified transfers. Full-sleep recovery also succeeded. Desktop
compositors and power savings still need separate tests.

#### Boot-time test history

The first four images
failed to sustain 1080p on the phone. Test2 latched both
requested DMA geometries but failed its DECON frame-done check during switching
and native restoration. Its DSIM flag was set, but may have been stale. Test3
changes the completion source.
Two saved test3 journals (`#14`) report a verified switch, then a failed first
normal panel frame, vblank timeouts and stuck flips during fbcon registration.
Both reached early userspace, but neither journal records USB serial setup or a
final panic explaining why logging stopped.

In test3 the transaction used global and window updates, but the normal path
used a window update without restarting DECON. That handoff is the first proven
failure boundary, not yet a proven root cause. No status snapshot survives from
the failed normal transfer. The old simulation did not execute the normal
pipe-enable or address-update functions.

Test4 uses `s9p_fhd_queue_frame()` for FHD pipe-enable, page flips and a two-frame
preflight before DRM registration. The helper follows Samsung's normal frame
submission: mask TE, write both source addresses, rearm both DECON enable bits,
publish global and window updates, wait for RUN_STATUS, then unmask TE. FHD
shadow waits include both global and window bits. Native mode retains its
existing window-only address submission and does not call the new helper.

After the initial modeset, preflight switches the black-buffer address by 64
bytes and back. The native-sized allocation covers both FHD images. Both normal
submissions must complete, latch the expected source, and become idle before
the driver registers DRM. Failures enter native rollback while the original
native register snapshot is still available, rather than entering fbcon's long
commit waits. Failure snapshots include active DMA IRQ/base, DECON extra pending,
frame count and TE count. Native restoration can still fail on hardware.

On the phone, test4 (`#15`) stalled before either follow-up submission. DSIM
reported a fresh completion, with `active_size=08ac0438` and `shadow=00000000`.
DECON stayed busy (`global=00000113`), as did IDMA (`dma=00000004`). The driver
used instant stop and successfully restored 1440 × 2960. The green-screen
service succeeded. This established that the first transfer itself stalled.

Test5 addresses an omission in all four previous builds. Samsung's
`dpp_reg_set_size()` updates `IDMA_IMG_SIZE` at `0x16071018` and separately
`DPP_IMG_SIZE` at `0x16021018`, even on G0 without scaling. The earlier code
updated the first register only. Leaving the preprocessor expecting a native
frame could explain why the smaller DMA transfer never drained. Test4 did not
record the DPP registers, so its exact failure state remains unknown.
Test5 includes the DPP size in the snapshot, update and rollback. Its diagnostic
log includes DPP status, IRQ and size, plus the active DMA crop.

Test5 worked on the phone with panel ID `911443`. Kernel `#16` reported
720 × 1480 with stride 2880, and `#17` reported 1080 × 2220 with stride 4320.
Both logs confirmed three verified transfers, successful full-sleep recovery
and zero failed services. Each kernel exposed only its boot-time mode.

The runtime regression exercises all six directed transitions using the real
driver functions with simulated DRM helpers, registers and panel transport.
It checks rollback from padded buffers, stalled DPP, command errors, repeated
flips, full sleep and nonblocking completion. For physical validation, follow
the [KMS test instructions](../README.md#runtime-kms-boot-only-update).

### Galaxy S9+ panel recovery and brightness

`s9p-panel.c` reads the S6E3HA8 panel's factory calibration over DSIM0.
`s9p-dimming.c` generates the 74 STAR2_A3_S0 gamma settings for the
0–1023 Linux backlight range. If setup fails, the driver keeps the
bootloader brightness and uses the original short commands for blanking.

Green-screen recovery defaults to on at boot and on each display wake.
It cycles through the panel's low-power mode, waits 16.7 ms and 126 ms
at the two stages, then restores the current brightness. A failed recovery
logs a warning and the driver still attempts to turn the display on.
This is an experimental workaround for affected panels.

On Arch, run these commands over USB serial. The boot service enables the
workaround on every invocation. Check the panel visually after the cycle.

```bash
systemctl restart s9p-green-screen.service
cat /sys/class/backlight/panel/{brightness,max_brightness,fix_green_screen}
journalctl -k -b | grep -Ei 'STAR2? |panel|green-screen'
```

If the internal screen stays dark, save the kernel log over USB serial.
From TWRP, restore the previous wrapped uniLoader boot image to BOOT.
Keep the existing USERDATA partition.

## GPU -- src/soc/s9p-g3d.c

Panfrost drives the Mali-G72, but on this SoC nothing else sets up its clock
or its rail. This driver is both the clock provider and the DVFS actor.

**Three independent rate requests, lowest wins:** `g3d_req_khz` (devfreq),
`g3d_thermal_khz` (the TMU cap), `g3d_max_khz` (a user ceiling).
`s9p_g3d_apply()` takes `min3()` of them.

**It is a platform driver on `samsung,exynos9810-g3d-clock`, and it publishes
the clock only once the rail is up.** That ordering is the whole point:
`s9p_g3d_rail_up()` raises BUCK6 to 950 mV first, and until that succeeds
probe returns `-EPROBE_DEFER`, so panfrost cannot bind and cannot touch the
GPU at sboot's 260 MHz on 644 mV. Two builds that let panfrost probe at 0.9 s,
before the rail was up, hung the boot.

**The mux switch is glitch-free.** Clearing `MUX_SEL` and `PLL_CON0_ENABLE` in
one write leaves a window where the mux has not finished moving and the PLL is
already down -- the G3D block briefly has no clock at all, and a GPU job in
flight across that window comes back as `JOB_BUS_FAULT` or
`DATA_INVALID_FAULT`. Once devfreq started changing the rate on its own, those
faults landed within milliseconds of every single rate change. The driver now
switches to the oscillator as a step of its own, with a `PLL_CON0_MUX_BUSY`
poll, before the PLL is touched -- and again on the way back.

**Clock provider API:** `determine_rate()`, not `round_rate()`; 7.1 removed
the latter. `CLK_GET_RATE_NOCACHE`, because the rate changes underneath the
framework.

`step_volt=1` turns on per-step rail voltages (950 / 900 / 850 mV). It is off
by default -- see [06-known-issues.md](06-known-issues.md).

### s9p-g3d-pd.c

Keeps the G3D power domain on. Without it the domain drops as soon as nothing
holds a runtime-PM reference, and the next register read is a bus hang.

## CPU frequency -- src/cpufreq/s9p-cpufreq.c

sboot leaves both clusters at about 1.05 GHz and there is no upstream cpufreq
driver for this SoC. This one drives both cluster PLLs and both rails through
the ACPM mailbox, and arbitrates through **cpufreq QoS** so the governor and
`policy->cur` stay truthful:

| request | holds |
|---|---|
| thermal | the TMU cap from [01-hardware.md](01-hardware.md) |
| busy-core | the rule that keeps one cluster from starving the other |
| `qos_idle` | the optional idle floor, off by default |

Rail changes follow the safe ordering in both directions: voltage before clock
going up, clock before voltage coming down.

## ACPM -- src/soc/s9p-acpm.c

The S2MPS18 PMIC is only reachable through the APM firmware's mailbox. This
driver implements that protocol in the kernel; `s9p-acpm` in
`extras/debug-tools/` implements the same thing from userspace
through `/dev/mem` for diagnosis.

Only 32-bit accesses work, and the first three SRAM pages fault when mapped.

> One bug here cost a lot of time: the two ring buffers were swapped. The
> symptom is a mailbox that looks like it works and returns nothing.

## Clock gates and PMU bits -- src/soc/s9p-clkgate.c

A small driver that applies literal register writes from the device tree
before anything else probes, for blocks with no upstream clock driver:

    s9p,set-registers   = <addr value>, ... ;   /* write value */
    s9p,clear-registers = <addr bits>,  ... ;   /* mask bits out */

`clear-registers` is what makes the watchdog work: PMU
`MASK_WDT_RESET_REQUEST` (`0x1406040c`, bit 23) is set by the bootloader, so
an expired watchdog raises nothing at all. Clearing it turns the register from
`ffffffff` into `ff7fffff`, and the log line proves it happened:

    s9p-clkgate: 1406040c: ffffffff & ~00800000 -> ff7fffff

The same mechanism arms WDT1 from the very first boot instruction:

    <0x10060004 23805>,     /* WTDAT */
    <0x10060008 23805>,     /* WTCNT */
    <0x10060000 0xff39>,    /* prescaler 255, div 128, enable, reset */

## PCIe and Wi-Fi -- src/pci/pcie-exynos9810.c

A DesignWare root complex with the vendor PHY calibration. Three things that
each cost a boot:

* **RAM base `0x170000`** for the BCM4361 firmware.
* **INTx, not MSI.**
* **`dma-coherent` in the device tree is fatal.** Leaving it out is the fix.

Firmware and the regulatory database are built into the kernel with `WLAN=1`,
so there is no firmware-loading race at boot.

## USB -- src/usb/phy-exynos9810-usbdrd.c

The PHY uses Samsung's CAL sequence for revision `0x300`. DWC3 calls
`s9p_usbphy_set_mode()` on role changes to select the host or device
pull-downs, VBUS inputs and tuning. Arch configures only an ACM console
(`getty` on `ttyGS0`). The legacy Ubuntu image also provides NCM networking.

On Arch 7.3.11 build `#3`, DWC3 also consumes PHY 1. The MAX77705 driver
sends attach, detach and orientation changes through the Type-C switch,
even when the USB role stays peripheral. The PHY samples active-low `gpg0-4`
to select the lane pair. It programs the shared PMA at `0x110a0000` and
PCS at `0x110b0000` before a role change. A GPIO read error or PLL timeout
leaves PIPE3 idle for USB 2.0. Detach and reconnect to retry. DisplayPort
remains disabled on Arch. The charger policy is unchanged.

The calibration and board wiring follow the GPL Exynos9810 Android donor
(`android_kernel_samsung_exynos9810-mainline`, commits `0fa2c8be2855`,
`bb4bfebcc204` and `3fea12fdf595`). The Arch driver retains its existing
clock gates, OTG interlocks and CC polling. Check [negotiated speed on the
phone](arch-linux-7.3.md#build-3-usb-30-test) after hotplug in both orientations.

## MUIC -- src/soc/s9p-max77705-muic.c

The Arch kernel polls the MAX77705 CC state every 50 ms during transitions,
read errors and host operation. After two matching samples with an empty
port or an established, powered sink, it polls every 200 ms. This cuts the
two status reads from a nominal 40 to 10 reads per second in those states.
The longer interval can add up to 150 ms to first detection of a new cable.
It normally waits for the source role before enabling the charger boost.
On `star2lte` with USBC hardware `0x13` and firmware `0x32`, the tested
passive OTG adapter reported the source role only after VBUS rose. Waiting
for that role first left the keyboard unpowered indefinitely.

On this revision, `BC_STATUS=01` with `CC_STATUS0=40`, `80`, `48` or `88`
and clear `CC_STATUS1` must persist for 200 ms. The driver routes D+/D− to the AP and
rechecks the connector, VBUS detector, voltage ADC and charger input before
enabling boost. The MCU has 200 ms to confirm the source role on the same
pin. A failed confirmation cuts power and requires a detach before retrying.
The driver requests DWC3 host mode only after confirmation. Detaching turns
off the boost and restores peripheral mode.

A multifunction USB-C dock (USB 2.0 hub `1a40:0101`, card reader `1908:0226`)
held `CC_STATUS0=48` and `BC_STATUS=01` for about 41 seconds on the phone.
The previous driver never enabled VBUS. Bit 3 of `CC_STATUS0` reports VCONN.
The dock build accepts this bit on either pin and allows it to change during
source confirmation. The debounce and final pre-boost check still compare
the full byte. Simulated register tests cover both orientations; verify on
the phone with `lsusb -t` and `lsusb` with a keyboard connected to the dock.
This change covers USB 2.0 host mode only. Leave the dock's charging input
disconnected; simultaneous charging and USB host mode are unsupported.

On the phone, the first trial saw `40` change to `42` after boost. The
final driver, tested as a temporary module with the plug reversed, logged:

```text
[ 1830.779553] s9p-otg-trial 1-0025: CC_STATUS0 80
[ 1831.028946] s9p-otg-trial 1-0025: VBUS on
[ 1831.047771] s9p-otg-trial 1-0025: requested USB role host
[ 1831.103536] s9p-otg-trial 1-0025: CC_STATUS0 82
[ 1832.132170] hid-generic 0003:1A2C:2124.0003: input,hidraw0: USB HID v1.10 Keyboard [SEM USB Keyboard] on usb-xhci-hcd.2.auto-1/input0
[ 1855.236138] s9p-otg-trial 1-0025: VBUS off
[ 1855.236264] s9p-otg-trial 1-0025: requested USB role device
```

Typing at `tty1` and reconnecting USB serial worked in both trials. The
built-in driver logs as `s9p-max77705-muic`. Leave the old `s9p-usbc` and
`s9p-usbhost` modules unloaded. The following charge-limit service is specific
to Ubuntu.

## Arch battery temperature and memory clock

The dock kernel reported 33.0 °C in all 61 USB-powered samples over five
minutes. The gauge temperature register alone could not verify pack
temperature. `src/power/star2lte-thermistor.patch` adds the Exynos9810 ADC
variant and lets the MAX77705 gauge driver read CMGP channel 4 directly.
The board opens PCLK_S0 at `0x14202018` before ADC probe. Its 23-point
STAR2 curve converts 12-bit codes to tenths of a degree Celsius. A failed
conversion or an out-of-range code returns `ENODATA`. The driver writes
the sample back for gauge compensation only when the firmware has selected
external temperature mode. The CPU guard retains any active thermal cap
on a failed sample. It still starts limiting at 43 and 46 °C.

The MAX77705 charger starts in buck-only mode. The monitor checks the pack
every five seconds and requests a charge stop at or below 0 °C, at or above
45 °C, or on sensor loss. Starting or resuming requires a valid 5–41 °C
sample, external power and no OTG boost. It retries missing measurements
and PMIC errors after one second. The `CHG` gate in `CNFG_00` is separate
from the user's `CHG_EN` setting in `CNFG_09`. `auto` permits charging
when both gates allow it. Starting OTG clears `CHG` in the boost write.
The monitor checks [USB input recovery](#arch-usb-input-recovery) after
applying the temperature gate. A PMIC write failure can prevent a
requested stop; treat a `cannot apply charge protection` log as a fault.

The built-in `s9p-mif` governor waits 30 seconds before requesting the
1794 MHz boot rate over ACPM channel 0. After confirmation and at least
one second of low demand, memory can drop to 421 MHz. The deferrable
timer lets an idle CPU sleep through sampling periods. Active G3D requests
full bandwidth before Panfrost resumes. The PLL's cached resume rate remains
visible in `s9p_g3d/parameters/cur_khz` even when the domain is off.
The console build skips the gated DECON2 registers. An invalid firmware
reply or timeout sets `faulted` to `Y` and restricts further requests to
the boot rate. A reboot notifier also requests this rate before ACPM parks.

The Arch build leaves deep CPU idle, idle voltage reductions and forced
power-off of other domains disabled. The [older desktop measurements](05-performance.md#6-idle-power----measured-at-the-battery)
cover different settings. The Arch build still needs battery-only readings.

## Arch USB input recovery

Arch uses the kernel for this policy. On a standard USB 2.0 PC port, DWC3
reports the gadget's current allowance in `s9p-usb/input_current_limit`.
The MAX77705 USB-C controller checks VBUS, sink role, CC pin, fault flags
and supply type. `s9p-usb/current_max` gives the resulting budget in µA:

- A configured PC port permits up to 500 mA, limited by the USB configuration.
- A BC1.2 charging port or a Type-C source advertising at least 1.5 A permits
  up to 900 mA under this policy. The kernel leaves battery current and
  voltage settings unchanged.
- Missing or invalid detection blocks increases. The lowest programmable
  input limit is 100 mA, including when USB requests less during suspend.

`max77705-charger/input_current_limit` reads the programmed limit. A write
sets an additional ceiling for this boot. Reductions take effect immediately.
The monitor waits at least 10 seconds after a budget change and raises the
limit by at most 50 mA per five-second check. The charger must have valid
input voltage and battery status, both charging gates open and OTG off.
Automatic input current limiting (AICL) still cuts the limit in 25 mA steps.
An active AICL interrupt delays recovery by 20 seconds. Repeated trips double
the wait up to five minutes. A changed target resets that backoff.

## Legacy Ubuntu charger service -- device/base/usr/local/sbin/s9p-charger

The following service belongs to the older Ubuntu image. Leave it disabled
on Arch so it cannot change the battery current or override a user ceiling.

A service of the image reads what the MAX77705's USB-C controller detected
and sets the input limit and the battery's charge current:

| Supply | Detected by | Input | Battery |
|---|---|---|---|
| PC port | BC1.2 type 1 | 0.5 A | 450 mA |
| charging port, wall charger | BC1.2 type 2, 3 | 1.5 A | 900 mA |
| Type-C source, Rp 1.5 A / 3 A | CC | 1.5 / 3 A | 900 / 1500 mA |

The higher of the two detections wins: a wall charger with a USB-A socket
always advertises 0.5 A on CC, which is all `s9p-usbc` looks at. The charger
driver lowers the limit when the supply sags (AICL) and never raises it, so
the service sets a lowered limit again, after 10 s and then at intervals that
double up to 10 minutes.

`s9p-charger status` prints the detection and the limits. For a supply that
is not recognised, put `INPUT_LIMIT_MA=1500` in `/etc/default/s9p-charger`
and restart the service.

It replaces `s9p-touch-power`, which wrote 500 mA whatever was connected; see
[06-known-issues.md](06-known-issues.md).

## Charger (charge stop) -- src/soc/max77705_charger.c

The upstream MAX77705 charger driver this port ships with has no way to stop
charging: its only writable knobs are current limits with a lower clamp, which
is throttling, not an interruption. Since this phone runs as an always-plugged
server, `src/soc/max77705_charger.c` replaces the pristine upstream file during
`apply_drivers.sh` and adds the standard
`POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR` property:

    /sys/class/power_supply/max77705-charger/charge_behaviour
        auto              charging allowed by the user (CHG_EN = 1)
        inhibit-charge    charging stopped in the IC (CHG_EN = 0)

The property maps straight onto the `CHG_EN` regmap field the driver already
uses internally (`max77705_charger_enable/disable`), and the psy descriptor
advertises both behaviours via `charge_behaviours`. A small userspace
charge limiter can then hold the battery in, say, a 75-80 % window by writing
this file.

Guard rails: `apply_drivers.sh` only overwrites the tree's driver after
comparing it against the pinned upstream copy in
`src/reference/max77705_charger.c` (torvalds/linux v7.1, unmodified); if a
mainline rebase changed the upstream file, the build aborts instead of
silently patching stale code. Re-check `src/soc/max77705_charger.c` after any
rebase.

Verified on the device: after flash and reboot `charge_behaviour` reads
`auto [inhibit-charge]`, writing `inhibit-charge` stops the charge current,
writing `auto` resumes it, and the battery gauge reports Discharging/Charging
accordingly.

## Device tree -- src/mainline-dts/exynos9810-star2lte.dts

On top of the upstream board file: UFS, the Mali node, the G3D clock and power
domain, ramoops, reboot-mode, the watchdog, the touch controller and the CMA
region.

The CMA node is the single most important line in the file:

    display_cma: linux,cma {
            compatible = "shared-dma-pool";
            reg = <0x0 0x98000000 0x14000000>;      /* 320 MiB */
            reusable;
            linux,cma-default;
    };

It must be **below 4 GB**, because DECON's scanout address register is 32 bit.
See [05-performance.md](05-performance.md).

The GPU's OPP table lives **inside** the `gpu` node, not as a sibling.
`fw_devlink` treats `operating-points-v2` as a supplier link, and with the
table as a sibling panfrost's probe was delayed to 14.3 s.

## Out-of-tree modules -- src/usbc-dp/, src/sound/, src/leds/, src/bluetooth/, src/haptic/

Not installed into the tree: `scripts/build/build_extras.sh` builds them
against the finished stable kernel, together with ALSA, ASoC, HID and the
Cirrus madera drivers as modules, for the optional `extras/usb-c-display`,
`extras/audio`, `extras/notification-led`, `extras/bluetooth` and `extras/vibration`.

| src/... | does | documented in |
|---|---|---|
| `usbc-dp/s9p-usbc.c` | MAX77705 Type-C/PD: DisplayPort alt mode, VBUS, data role | [08-usb-c-display.md](08-usb-c-display.md) |
| `usbc-dp/s9p-usbhost.c` | DWC3 as dual-role, host on hubs and docks | [08-usb-c-display.md](08-usb-c-display.md) |
| `usbc-dp/s9p-dp-*.c` | DP PHY, controller, link training, DECON2, DRM device | [08-usb-c-display.md](08-usb-c-display.md) |
| `usbc-dp/s9p-dpaudio.c` | HDMI audio: PL330 into the DP audio FIFO | [08-usb-c-display.md](08-usb-c-display.md) |
| `sound/s9p-audio-board.c` | codec SPI and amplifier I2C buses, codec power | [09-audio.md](09-audio.md) |
| `sound/s9p-abox.c` | ABOX DSP: SysMMU, stock firmware boot, IPC | [09-audio.md](09-audio.md) |
| `sound/s9p-abox-pcm.c` | the ASoC card: speaker and headphone PCMs | [09-audio.md](09-audio.md) |
| `sound/s9p-max98512.c` | the MAX98512 amplifiers | [09-audio.md](09-audio.md) |
| `leds/s9p-leds.c`, `leds/leds-max77705.c` | the RGB LED node, upstream LED driver with a current ceiling | [10-notification-led.md](10-notification-led.md) |
| `bluetooth/s9p-bt-board.c`, `bluetooth/btbcm-bcm4361.patch` | the Bluetooth UART and its serdev child; btbcm fixes for the BCM4361B2 | [11-bluetooth.md](11-bluetooth.md) |
| `haptic/s9p-haptic.c`, `haptic/max77693-haptic.c` | the PWM block and haptic node; upstream haptic driver with limits | [12-vibration.md](12-vibration.md) |
