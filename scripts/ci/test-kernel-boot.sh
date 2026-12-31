#!/bin/bash
# Run the exact arm64 Image on QEMU virt, with a disposable init instead of
# the phone's UFS handover. Never attach a host block device or a phone DTB.
set -euo pipefail
image=$(realpath "$1")
modules=$(realpath "$2")
releases=("$modules"/*-star2lte-tty*)
[[ ${#releases[@]} == 1 && -d ${releases[0]} ]]
release=${releases[0]##*/}
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
printf '%s\n' "$release" > expected-release
# Only load drivers that do not touch board-specific registers on insertion.
cp "${releases[0]}"/extra/s9p-sd/exfat.ko .
cp "${releases[0]}"/extra/s9p-audio/{soundcore,snd,snd-timer,snd-pcm,snd-compress,snd-soc-core}.ko .
cat > init <<'EOF'
#!/bin/sh
export PATH=/bin
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
mount -t sysfs sysfs /sys
# CONFIG_CMDLINE_FORCE selects the phone console. Write to virt's PL011 directly.
exec >/dev/ttyAMA0 2>&1
trap 'dmesg | tail -n 60; echo KERNEL_BOOT_FAILED; poweroff -f' EXIT
set -e
uname -a
test "$(uname -r)" = "$(cat /expected-release)"
test "$(cat /sys/devices/system/cpu/online)" = 0-1
grep -q 's9p_decon.resolution=720' /proc/cmdline
for name in exfat soundcore snd snd-timer snd-pcm snd-compress snd-soc-core; do
    insmod "/$name.ko"
done
lsmod
grep -qw exfat /proc/filesystems
test -d /sys/module/snd_soc_core
if dmesg | grep -E 'BUG:|Oops:|WARNING: CPU:|Unknown symbol'; then exit 1; fi
trap - EXIT
echo KERNEL_BOOT_OK
poweroff -f
EOF
chmod 755 init
printf '%s\n' init expected-release *.ko | cpio -o --quiet -H newc > test.cpio
timeout 120 qemu-system-aarch64 -machine virt -cpu cortex-a57 -smp 2 -m 1024 \
    -kernel "$image" -initrd test.cpio -net none -display none -serial stdio \
    -monitor none -no-reboot | tr -d '\r' | tee serial.log
grep -qx 'KERNEL_BOOT_OK' serial.log
