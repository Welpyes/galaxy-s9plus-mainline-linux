#!/bin/bash
# Test first-boot firmware handling and codec sequencing without a phone.
set -euo pipefail
src=$(dirname "$0")/../../device/arch/usr/local/lib/s9p-audio
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
export root
mkdir -p "$root"/{run,dev,vendor/firmware,sys/class/block/{sda21,mmcblk0p1}}
fw=$root/usr/lib/firmware
vendor=$root/vendor/firmware
echo PARTNAME=VENDOR > "$root/sys/class/block/mmcblk0p1/uevent"
touch "$root/dev/sda21"
# Rewrite only the fixture copies. Never mount a device or run modprobe.
sed -e "s|/usr/lib/firmware|$fw|g; s|/sys/|$root/sys/|g; s|/dev/|$root/dev/|g" \
    -e "s|/run/|$root/run/|g; s/! -b /! -f /" "$src/firmware" > "$root/firmware"
sed "s|/sys/|$root/sys/|g; s|/proc/|$root/proc/|g; s|/etc/udev/|$root/etc/udev/|g" "$src/load" > "$root/load"
mount() {
    [[ $* == "-t ext4 -o ro,noload,nodev,nosuid,noexec $root/dev/sda21 $root/run/s9p-vendor."* ]] || exit 2
    mkdir "$6/firmware"
    cp -a "$root/vendor/firmware/." "$6/firmware/"
    echo mount >> "$root/mounts"
}
mountpoint() { [[ -d $2/firmware ]]; }
umount() {
    [[ $1 == "$root/run/s9p-vendor."* ]] || exit 2
    rm -r "$1/firmware"
    echo umount >> "$root/mounts"
}
modprobe() { echo "$*" >> "$root/mods"; }
udevadm() { [[ $* == 'wait --timeout=5 /dev/snd/controlC1' ]] || exit 2; echo udev >> "$root/restore"; }
systemctl() { [[ $* == 'start sound.target' ]] || exit 2; echo sound >> "$root/restore"; }
amixer() { echo "$*" >> "$root/mix"; }
alsaucm() { echo "$*" > "$root/routes"; }
sleep() { :; }
export -f mount mountpoint umount modprobe udevadm systemctl amixer alsaucm sleep

if bash "$root/firmware"; then exit 1; fi
[[ ! -e $root/mounts ]]
echo PARTNAME=VENDOR > "$root/sys/class/block/sda21/uevent"
echo sram > "$vendor/calliope_sram.bin"
ln -s calliope_sram.bin "$vendor/calliope_dram.bin"
if bash "$root/firmware"; then exit 1; fi
[[ ! -e $fw/calliope_sram.bin && $(<"$root/mounts") == $'mount\numount' ]]
rm "$vendor/calliope_dram.bin"
echo dram > "$vendor/calliope_dram.bin"
echo params > "$vendor/dsm.bin"
echo ignore > "$vendor/unrelated.bin"
bash "$root/firmware"
for f in calliope_sram.bin calliope_dram.bin dsm.bin; do cmp "$fw/$f" "$vendor/$f"; done
[[ ! -e $fw/unrelated.bin && -z $(ls -A "$root/run") ]]
bash "$root/firmware"
[[ $(<"$root/mounts") == $'mount\numount\nmount\numount' ]]

if bash "$root/load"; then exit 1; fi
if grep -q s9p-abox "$root/mods"; then exit 1; fi
mkdir -p "$root/sys/bus/platform/devices/cs47l92-codec/driver" "$root/proc/asound/card1"/{pcm0c,pcm0p,pcm1p}
ln -s card1 "$root/proc/asound/S9"
bash "$root/load"
[[ $(<"$root/restore") == $'udev\nsound' ]]
[[ $(tail -3 "$root/mods") == $'s9p-abox vss=0\ns9p-max98512\ns9p-abox-pcm' ]]
[[ $(wc -l < "$root/mix") == 3 ]]
[[ $(<"$root/routes") == '-c hw:S9 set _verb HiFi set _enadev Mic set _enadev Headphones set _enadev Speaker' ]]
mkdir -p "$root/etc/udev/rules.d"
ln -s /dev/null "$root/etc/udev/rules.d/90-alsa-restore.rules"
bash "$root/load"
[[ $(<"$root/restore") == $'udev\nsound' ]]
echo 'Audio firmware, read-only mount, cached boot, missing codec and ALSA routes passed.'
