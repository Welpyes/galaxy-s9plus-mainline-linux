#!/bin/bash
# Build a raw USERDATA image. BOOT already contains the S9+ kernel and initramfs.
set -euo pipefail
umask 022
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if (( EUID != 0 )); then
    # Preserve numeric ownership without mounting the image or using host root.
    exec unshare --user --map-auto --map-root-user --mount --pid --fork \
        bash "$REPO/image/build-image.sh" --private-userns
fi
. "$REPO/image/common/lib.sh"  # log, die and make_ext4
. "$REPO/scripts/build/env.sh"  # pinned kernel tag
WORK=${WORK:-$REPO/.build}
OUT=${OUT:-$REPO/dist/image}
modules=${ARCH_MODULES:-$REPO/dist/arch-modules}
[[ -s $modules/SHA256SUMS ]] || die 'run scripts/build/build_arch_modules.sh for the matching BOOT first'
(cd "$modules" && sha256sum --quiet -c SHA256SUMS)
releases=("$modules"/*-star2lte-tty*)
[[ ${#releases[@]} == 1 && -d ${releases[0]} ]] || die 'expected one star2lte TTY module release'
krel=${releases[0]##*/}
[[ $krel == "${kernel_tag#v}-star2lte-tty"* ]] || die "expected modules for Linux $kernel_tag, found $krel"
mirror=${ARCH_ARM_MIRROR:-https://de3.mirror.archlinuxarm.org}
archive=ArchLinuxARM-aarch64-latest.tar.gz
signer=68B3537F39A313B3E574D06777193F152BDBE6A6
image=s9plus-arch-rootfs.img
for tool in curl bsdtar gpg gpgv openssl mke2fs e2fsck systemctl chroot sha256sum unshare mount; do
    command -v "$tool" >/dev/null || die "missing host tool: $tool"
done
qemu=()
if [[ $(uname -m) != aarch64 ]]; then
    emulator=$(command -v qemu-aarch64-static) || die 'put qemu-aarch64-static on PATH'
    qemu=(/tmp/qemu-aarch64-static)
fi
mkdir -p "$WORK/downloads" "$OUT"
WORK=$(realpath "$WORK")
OUT=$(realpath "$OUT")
stage=$(mktemp -d "$WORK/arch.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
R=$stage/root
mkdir -m700 "$stage/gpg"
mkdir "$R"

fetch() {
    local url=$1 file=$WORK/downloads/$2
    [[ ! -s $file ]] || return 0
    curl --proto '=https' --proto-redir '=https' --retry 3 -fsSL "$url" -o "$stage/$2"
    mv "$stage/$2" "$file"
}

log 'Verify the generic Arch Linux ARM root filesystem'
fetch "$mirror/os/$archive" "$archive"
fetch "$mirror/os/$archive.sig" "$archive.sig"
fetch https://raw.githubusercontent.com/archlinuxarm/archlinuxarm-keyring/master/archlinuxarm.gpg archlinuxarm.gpg
gpg --no-options --batch --homedir "$stage/gpg" --dearmor -o "$stage/keys.gpg" \
    "$WORK/downloads/archlinuxarm.gpg"
tarball=$WORK/downloads/$archive
gpgv --keyring "$stage/keys.gpg" --status-fd 1 "$tarball.sig" "$tarball" > "$stage/signature"
grep -Fq "[GNUPG:] VALIDSIG $signer " "$stage/signature" || die 'unexpected Arch Linux ARM signer'
sha256sum "$tarball"
bsdtar -xpf "$tarball" --numeric-owner -C "$R"
grep -qx ID=archarm "$R/usr/lib/os-release" || die 'expected an Arch Linux ARM root filesystem'
[[ -x $R/sbin/init ]] || die 'the S9+ initramfs requires /sbin/init'

arm() { chroot "$R" "${qemu[@]}" "/usr/bin/$1" "${@:2}"; }
units() { systemctl --root="$R" --no-reload --quiet "$@"; }
if ((${#qemu[@]})); then install -m755 "$emulator" "$R${qemu[0]}"; fi
log 'Remove the generic kernel, firmware bundle and unused services'
units disable sshd.service systemd-networkd.service systemd-resolved.service systemd-timesyncd.service
# No bootloader, kernel or module hooks in the offline tree. Invoke ldconfig
# explicitly: cross-builds do not require a global binfmt_misc registration.
mkdir "$R/tmp/nohooks"
# pacman follows each /dev/null mask with stat(). The offline tree has no
# devtmpfs; a temporary empty file is sufficient for this transaction.
touch "$R/dev/null"
for hook in "$R"/usr/share/libalpm/hooks/*.hook; do
    ln -s /dev/null "$R/tmp/nohooks/${hook##*/}"
done
mv "$R/usr/bin/ldconfig" "$R/tmp/ldconfig"
arm pacman -Rns --noconfirm --noscriptlet --hookdir /tmp/nohooks \
    linux-aarch64 linux-firmware openssh dhcpcd netctl net-tools ex-vi-compat which
mv "$R/tmp/ldconfig" "$R/usr/bin/ldconfig"
arm ldconfig
rm -rf "$R/tmp/nohooks" "$R"/usr/lib/modules/* "$R"/boot/initramfs-*.img

log 'Update Arch Linux ARM and install networking, ALSA, PipeWire and console tools'
# Leave all mounts behind when the package transaction exits, even on failure.
mkdir -p "$WORK/packages"
unshare --mount --pid --fork --mount-proc="$R/proc" bash "$REPO/image/arch-packages.sh" \
    "$R" "$WORK/packages" "$mirror" "$signer" "${1:-}"
arm pacman -Dk
arm pacman -Qqe
rm -rf "$R/tmp/build-keys"
log "Install internal audio and microSD modules for $krel"
mkdir -p "$R/usr/lib/modules/$krel"
cp -a --no-preserve=ownership "$modules/$krel/." "$R/usr/lib/modules/$krel/"
# BOOT has built-ins only; every loadable driver here is external.
: > "$R/usr/lib/modules/$krel/modules.order"
arm depmod -a "$krel"
for mod in exfat s9p-sd-board s9p-audio-board pinctrl-madera gpio-madera madera-spi \
           snd-soc-cs47l92 s9p-abox s9p-max98512 s9p-abox-pcm; do
    arm modprobe -n -S "$krel" "$mod"
done
rm -f "$R"/etc/ssh/ssh_host_* "$R/var/lib/systemd/random-seed" "$R/var/lib/dbus/machine-id"
rm -f "$R/etc/resolv.conf"
: > "$R/etc/resolv.conf"
: > "$R/etc/machine-id"

log 'Configure the console login'
# Fresh images have a known console password unless the builder overrides it.
IMAGE_PASSWORD=${IMAGE_PASSWORD:-changeme}
[[ ${#IMAGE_PASSWORD} -ge 8 ]] || die 'use at least eight characters for IMAGE_PASSWORD'
hash=$(printf '%s\n' "$IMAGE_PASSWORD" | openssl passwd -6 -stdin)
unset IMAGE_PASSWORD
printf 'root:%s\nalarm:!\n' "$hash" | arm chpasswd -e
unset hash
# USB serial logins have no local seat for logind's sound device ACLs.
# Keep the stock account locked until the owner sets its password.
arm usermod -aG audio alarm
rm -f "$R/etc/shadow-" "$R/tmp/qemu-aarch64-static" "$R"/dev/{null,zero,random,urandom}
echo s9plus > "$R/etc/hostname"
echo LANG=C.UTF-8 > "$R/etc/locale.conf"
printf 'KEYMAP=us\nFONT=latarcyrheb-sun32\n' > "$R/etc/vconsole.conf"
ln -sfn ../usr/share/zoneinfo/UTC "$R/etc/localtime"
echo 'LABEL=s9plus-root / ext4 defaults,noatime,x-systemd.growfs 0 0' > "$R/etc/fstab"

# Copy only the device support needed for a text console. In particular,
# the Ubuntu first-boot hardware installer and desktop extras stay out.
base=$REPO/device/base
install -Dm644 "$base/etc/NetworkManager/conf.d/default-wifi-powersave-on.conf" \
    "$R/etc/NetworkManager/conf.d/10-s9p-wifi.conf"
for f in etc/systemd/{logind.conf.d/10-s9plus.conf,system.conf.d/s9p-watchdog.conf,system/s9p-stability.service} \
         usr/local/sbin/{s9p-stability,usb-gadget}; do
    install -D -m"$(stat -c %a "$base/$f")" "$base/$f" "$R/$f"
done
cp -a --no-preserve=ownership "$REPO/device/arch/." "$R/"
cp -a --no-preserve=ownership "$REPO/extras/microsd/files/." "$R/"
# Arch's PipeWire sockets exclude root. Keep direct ALSA for its console
# without overriding pipewire-alsa for the regular user's speaker-test.
mv "$R/etc/asound.conf" "$R/root/.asoundrc"
install -Dm644 -t "$R/etc/wireplumber/wireplumber.conf.d" \
    "$REPO/scripts/build/51-star2lte-pipewire.conf"
for unit in sockets.target.wants/{pipewire,pipewire-pulse}.socket pipewire.service.wants/wireplumber.service; do
    [[ -L $R/etc/systemd/user/$unit ]] || die "missing user service link: $unit"
done
ucm=usr/share/alsa/ucm2/conf.d/s9p-audio
install -Dm644 -t "$R/$ucm" "$REPO/extras/audio/files/$ucm/"*.conf
# Only s9p-audio sets the initial gains and routes. Both the sound.target
# service and udev otherwise restore arbitrary saved values during card probe.
units mask alsa-restore.service
ln -s /dev/null "$R/etc/udev/rules.d/90-alsa-restore.rules"
# USB host and HID are built into the TTY kernel. Never pick up modules
# from a previous build just because the old archive is still in dist/.
[[ ! -e $R/etc/systemd/system/s9p-usb-keyboard.service ]]
units mask sleep.target suspend.target hibernate.target hybrid-sleep.target suspend-then-hibernate.target
units enable getty@tty1.service s9p-stability.service usb-gadget.service s9p-green-screen.service
units enable NetworkManager.service systemd-timesyncd.service s9p-pacman-keyring.service
units enable s9p-sd.service s9p-audio.service
units disable NetworkManager-wait-online.service
units set-default multi-user.target
[[ -x $R/usr/local/sbin/s9p-green-screen && -x $R/usr/bin/agetty && ! -e $R/usr/bin/sshd ]]
for cmd in NetworkManager nmcli nmtui wpa_supplicant iw rfkill lsusb nano less htop tmux \
           aplay arecord amixer alsaucm lsblk pipewire pipewire-pulse wireplumber wpctl pw-play pw-top speaker-test; do
    [[ -x $R/usr/bin/$cmd ]] || die "missing target command: $cmd"
done
compgen -G "$R/usr/lib/NetworkManager/*/libnm-device-plugin-wifi.so" >/dev/null || die 'missing Wi-Fi plugin'
log 'Create the ext4 USERDATA image'
make_ext4 "$R" "$stage/$image" s9plus-root '' 320
(cd "$stage" && sha256sum "$image" > SHA256SUMS)
mv -f "$stage/$image" "$stage/SHA256SUMS" "$OUT/"
(cd "$OUT" && sha256sum -c SHA256SUMS)
echo "Arch Linux ARM: $OUT/$image"
