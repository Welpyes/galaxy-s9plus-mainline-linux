#!/bin/bash
# Called inside build-image.sh's disposable mount and PID namespaces.
set -euo pipefail
root=$1 cache=$2 mirror=$3 signer=$4

# pacman's CheckSpace needs a mount entry for / inside the chroot. Include
# the private procfs already mounted by unshare.
mount --rbind "$root" "$root"

# Package hooks and GnuPG launch other ARM binaries. Use a private emulator
# registration for rootless builds; never register a handler on the host.
if [[ $(uname -m) != aarch64 && $5 == --private-userns ]]; then
    read -r inside outside count < /proc/self/uid_map
    [[ $inside == 0 && $outside != 0 && $count == 1 ]] || exit 1
    binfmt=${root%/*}/binfmt
    mkdir "$binfmt"
    mount -t binfmt_misc none "$binfmt"
    magic='\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7\x00'
    mask='\xff\xff\xff\xff\xff\xff\xff\x00\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff'
    printf '%s\n' ":s9p-arm64:M::$magic:$mask:$(command -v qemu-aarch64-static):F" > "$binfmt/register"
fi
target() { env -i PATH=/usr/bin:/usr/sbin HOME=/root LANG=C chroot "$root" "/usr/bin/$1" "${@:2}"; }
target true || { echo 'An ARM64 binfmt_misc handler is required for package hooks' >&2; exit 1; }
for dev in null zero random urandom; do
    touch "$root/dev/$dev"
    mount --bind "/dev/$dev" "$root/dev/$dev"
done
mount --bind "$cache" "$root/var/cache/pacman/pkg"
rm -f "$root/etc/resolv.conf"
cp -L /etc/resolv.conf "$root/etc/resolv.conf"
printf 'Server = %s/$arch/$repo\n' "${mirror%/}" > "$root/etc/pacman.d/mirrorlist"

# Trust only the pinned ARM builder from the verified archive for this
# transaction. Each phone initializes its own local signing key at first boot.
keys=$root/tmp/build-keys
mkdir -m700 "$keys"
gpg --batch --homedir "$keys" --dearmor -o "$keys/pubring.gpg" \
    "$root/usr/share/pacman/keyrings/archlinuxarm.gpg"
printf '%s:6:\n' "$signer" | gpg --batch --homedir "$keys" --import-ownertrust
# QEMU user mode cannot apply the ARM Landlock/seccomp download filters.
# Limit the exception to this chroot; the phone keeps its stock pacman.conf.
options=(--gpgdir /tmp/build-keys --noconfirm)
if [[ $(uname -m) != aarch64 ]]; then options+=(--disable-sandbox); fi
# A mirror can drop the connection while sending extra.db. Retry only the
# refresh, then upgrade the entire system in one transaction.
for attempt in 1 2 3; do
    if target pacman -Sy "${options[@]}"; then break; fi
    ((attempt < 3)) || exit 1
done
target pacman -Su --needed "${options[@]}" \
    networkmanager wpa_supplicant iw usbutils bash-completion less htop tmux nano \
    alsa-utils alsa-ucm-conf pipewire pipewire-audio wireplumber pipewire-alsa pipewire-pulse
