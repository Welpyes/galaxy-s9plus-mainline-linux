# Install audio and microSD on the original Arch console image

These local AArch64 packages are for the Exynos Galaxy S9+ (`star2lte`).
They leave BOOT, RECOVERY and your installed system in place. No TWRP step
is needed. If you already flashed the full **audio + microSD** image, both
drivers are present as untracked files. Skip the three driver packages on that image.

If you use PipeWire, the separate [WirePlumber playback rule](arch-pipewire.md)
works on both installations. ALSA-only systems can skip it.

## Check the kernel

Run `uname -rv` on the phone. For the `7.1.0.19-1` packages, it must print:

```text
7.1.0-star2lte-tty-dirty #19 SMP PREEMPT Thu Dec 31 00:14:07 AWST 2026
```

Older kernels can report the same `uname -r`. Stop if the full line differs.
The services check the build string before loading modules. Do not force a
module load or use `pacman --overwrite` to bypass an existing file conflict.

## Install as root

Copy the package folder, including `SHA256SUMS`, to the phone. Change into
that folder. The local packages are unsigned. Use a trusted copy and check
the hashes. The original image accepts unsigned local packages and requires
signatures for repository dependencies. Keep those settings intact.

```bash
sha256sum -c SHA256SUMS
```

Stop on any error. Connect to Wi-Fi for the audio dependencies. Check that
`s9p-pacman-keyring.service` has finished and the system clock is correct.
If the repository databases are stale, perform a normal full `pacman -Syu`
first. Avoid partial upgrades. Review pacman's transaction before accepting.

```bash
pacman -U --needed ./star2lte-*.pkg.tar.zst
systemctl enable s9p-sd.service s9p-audio.service
```

Reboot the phone yourself when ready. To start both immediately on the
matching kernel, run `systemctl start s9p-sd.service s9p-audio.service`.
The audio service reads the phone's stock VENDOR partition read-only on
first use. Without the Calliope firmware, audio skips startup; microSD
can still work. No firmware or generic kernel is in these packages.

For just one driver, install `star2lte-kmod-base` and the desired package
in the same `pacman -U` command. Enable only its service.

| Package | Contents | Service |
|---|---|---|
| `star2lte-kmod-base` | Kernel metadata for Arch's `depmod` hook and the build check | None |
| `star2lte-microsd` | Board driver, exFAT and UHS-I defaults | `s9p-sd.service` |
| `star2lte-audio` | ALSA drivers, card profile and firmware helper | `s9p-audio.service` |

The original console has all microSD prerequisites. Audio adds the repository's
`alsa-utils`, `alsa-ucm-conf`, `alsa-lib`, `alsa-topology-conf`, `fftw` and
`libsamplerate` if missing. Pacman manages their versions. Existing ALSA
defaults in `/etc/asound.conf` and `~/.asoundrc` take precedence. To override
the slot's UHS-I setting, copy `/usr/lib/modprobe.d/s9p-sd.conf` to
`/etc/modprobe.d/` and edit your copy.

## Check and remove

```bash
systemctl status s9p-sd s9p-audio --no-pager
lsblk -f
aplay -l
arecord -l
```

The speakers are the default output. Keep the gain low because Samsung's
speaker protection is unavailable. Choose `plughw:S9,0` explicitly for
headphones. There is no automatic jack detection. Start with headphones
off your ears. For microSD, check the partition name in `lsblk -f`, mount
read-only for the first test and unmount before removing the card.

To remove both packages, close audio applications and unmount the card first.
Run the following and reboot manually to clear the loaded modules. Do not
unload ABOX while the phone is running.

```bash
systemctl disable s9p-sd.service s9p-audio.service
pacman -R star2lte-audio star2lte-microsd star2lte-kmod-base
```

Keep the base package if either driver remains installed. Firmware copied
from VENDOR and repository dependencies stay on disk after removal.
