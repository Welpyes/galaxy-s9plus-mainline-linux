# Third-party components

| Component | Where | Origin | Licence |
|---|---|---|---|
| uniLoader | `bootloader/uniLoader/` | https://github.com/ivoszbg/uniLoader, plus this port's `configs/star2lte_defconfig` | see `bootloader/uniLoader/LICENSE` |
| Samsung UFS PHY calibration | `src/ufs/ufs-cal-9810.[ch]` | Samsung Exynos9810 vendor kernel, unchanged | GPL-2.0 |
| STAR2 resolution profiles and panel PPS reference data | `src/gpu/drm/s9p/s9p-dsu.*`, `s9p-panel.c`, `scripts/ci/test-fhd.py` | Samsung Exynos9810 vendor kernel at `388269c371eb`, `drivers/video/fbdev/exynos/`, including `panel/s6e3ha8/s6e3ha8_star2_a3_s0_panel.h` | GPL-2.0 |
| S6E3HA8 panel commands, green-screen recovery and STAR2 calibration | `src/gpu/drm/s9p/s9p-panel.*`, `s9p-dimming.*`, `exynos9810-*.h` | Adapted from `android_kernel_samsung_exynos9810-mainline` at `9a32b46a3ab9`, `drivers/gpu/drm/exynos9810-*`, including Samsung's AID dimming and mDNIe data | GPL-2.0-only |
| Exynos9810 ADC and MAX77705 battery thermistor | `src/power/star2lte-thermistor.patch`, `src/mainline-dts/exynos9810-star2lte.dts` | Adapted from `android_kernel_samsung_exynos9810-mainline` (`e4f2e1655694`, `bafc7a338d8a`, STAR2 table at `9a32b46a3ab9`) | GPL-2.0-or-later (drivers); GPL-2.0 OR BSD-3-Clause (donor board data) |
| MAX77705 charger driver | `src/soc/max77705_charger.c` | mainline Linux v7.1 (Dzmitry Sankouski), with this port's `charge_behaviour` addition and temperature limits from `android_kernel_samsung_exynos9810-mainline` `bafc7a338d8a` | GPL-2.0 |
| Pinned upstream copy of that driver | `src/reference/max77705_charger.c` | torvalds/linux v7.1, unmodified | GPL-2.0 |
| `exynos-bootfb.c` | generated at build time | `drivers/gpu/drm/sysfb/simpledrm.c` from the kernel tree being built, with `DRIVER_NAME` renamed | GPL-2.0 |
| BCM4361 firmware, NVRAM, CLM blob, Bluetooth patchram | `firmware/`, `device/base/lib/firmware/brcm/` | Samsung SM-G965F stock firmware | Broadcom, redistributed as shipped on the device; not GPL |
| `regulatory.db`, `regulatory.db.p7s` | `firmware/` | `wireless-regdb` | ISC |
| Samsung ABOX firmware and audio parameters | Copied locally from the phone's VENDOR partition at first boot | Samsung SM-G965F stock firmware | Proprietary; excluded from the repository and Arch installer |
| ModemManager D-Bus introspection | `src/modem/userspace/mm/` | https://gitlab.freedesktop.org/mobile-broadband/ModemManager, `introspection/` at 1.22.0, unmodified | ModemManager's (daemon GPL-2.0-or-later; libmm-glib, generated from these files, LGPL-2.0-or-later) |
| TWRP 3.3.1-0 for star2lte | not in this repository | https://twrp.me | its own terms |
| Boot logo | `branding/shero_logo.ppm` | this project (`scripts/build/make_logo.py`) | GPL-2.0 |

The bundled Wi-Fi blobs are device firmware, separate from the kernel's own
source. They let `WLAN=1` builds load Wi-Fi firmware early in boot.
