#!/bin/bash
# Package just the generic HID stack and the two S9+ Type-C modules.
# Usage: pack_usb_keyboard.sh <kernel.config> <dist/extras/kernel-release>
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
config=$(realpath "$1")
extras=$(realpath "$2")
release=${extras##*/}
out=$repo/dist/usb-keyboard
archive=s9p-usb-keyboard.tar.xz
mkdir -p "$out"
root=$(mktemp -d "$out/stage.XXXXXXXX")
trap 'rm -rf -- "$root"' EXIT
cp -R "$repo/device/arch-usb-keyboard/." "$root/"
install -Dm644 "$repo/device/arch/etc/sysctl.d/90-s9p-console.conf" "$root/etc/sysctl.d/90-s9p-console.conf"
lib=$root/usr/local/lib/s9p-usb-keyboard
mkdir -p "$lib/$release" "$root/etc/systemd/system/multi-user.target.wants"
ln -s ../s9p-usb-keyboard.service "$root/etc/systemd/system/multi-user.target.wants/"
sha256sum < "$config" > "$lib/$release/kernel.sha256"
for file in hid/{hid,usbhid,hid-generic}.ko usbc-dp/{s9p-usbc,s9p-usbhost}.ko; do
    expected=$(awk -v name="$file" '$2 == name {print $1}' "$extras/SHA256SUMS")
    printf '%s  %s\n' "$expected" "$extras/$file" | sha256sum -c -
    [[ $(modinfo -F vermagic "$extras/$file") == "$release "* ]] || {
        echo "Wrong kernel release for $file" >&2
        exit 1
    }
    install -m644 "$extras/$file" "$lib/$release/"
done
tar --owner=0 --group=0 --numeric-owner -cJf "$root/$archive" -C "$root" etc usr
mv "$root/$archive" "$out/"
(cd "$out" && sha256sum "$archive" > "$archive.sha256" && sha256sum -c "$archive.sha256")
