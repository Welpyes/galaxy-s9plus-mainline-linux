#!/bin/bash
# Package the already built ARM64 modules on either an Arch or Ubuntu host.
# All package files live under /usr. Pacman's kmod hook owns the depmod index.
set -euo pipefail
umask 022
export LC_ALL=C
repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
. "$repo/scripts/build/env.sh"
mount_build
kernel=$BUILD/src/mainline/out
modules=$(realpath "${ARCH_MODULES:-$repo/dist/arch-modules}")
release=$(cat "$kernel/include/config/kernel.release")
uts=$(sed -n 's/^#define UTS_VERSION "\(.*\)"$/\1/p' "$kernel/include/generated/utsversion.h")
[[ $release == *-star2lte-tty* && $uts =~ ^#([0-9]+)\  ]] || {
    echo 'Expected a completed star2lte TTY build' >&2; exit 1;
}
version=${release%%-*}.${BASH_REMATCH[1]}-1
out=${PKGDEST:-$repo/dist/arch-packages/$version}
[[ ! -e $out ]] || { echo "Choose an unused PKGDEST: $out" >&2; exit 1; }
(cd "$modules" && sha256sum -c --quiet SHA256SUMS)
for f in modules.builtin modules.builtin.modinfo; do
    cmp "$kernel/$f" "$modules/$release/$f"
done
epoch=${SOURCE_DATE_EPOCH:-$(stat -c %Y "$kernel/include/generated/utsversion.h")}
mkdir -p "$(dirname "$out")"
work=$(mktemp -d "$(dirname "$out")/.pacman.XXXXXXXX")
work=$(realpath "$work")
trap 'rm -rf -- "$work"' EXIT
mkdir "$work/output"
lib=usr/lib/modules/$release
units=usr/lib/systemd/system
base=star2lte-kmod-base

# Generate the same .PKGINFO and compressed .MTREE formats pacman uses for
# local dependency resolution and pacman -Qkk. No host package list or paths.
package() (
    name=$1 description=$2
    shift 2
    cd "$work/$name"
    size=$(find usr -type f -printf '%s\n' | awk '{s += $1} END {print s}')
    {
        echo "pkgname = $name"
        echo 'pkgbase = star2lte-drivers'
        echo 'xdata = pkgtype=split'
        echo "pkgver = $version"
        echo "pkgdesc = $description ($release ${uts%% *})"
        echo 'url = https://github.com/Welpyes/galaxy-s9plus-mainline-linux'
        echo "builddate = $epoch"
        echo 'packager = star2lte local build'
        echo "size = $size"
        echo 'arch = aarch64'
        echo 'license = GPL-2.0-only'
        printf 'depend = %s\n' "$@"
    } > .PKGINFO
    find . -exec touch -h -d "@$epoch" {} +
    tar=(bsdtar --uid 0 --gid 0 --uname root --gname root --no-xattrs --no-acls --no-fflags)
    "${tar[@]}" -cf - --format=mtree --options='!all,use-set,type,uid,gid,mode,time,size,sha256,link' \
        .PKGINFO usr | gzip -n > .MTREE
    touch -d "@$epoch" .MTREE
    "${tar[@]}" -cf "$work/output/$name-$version-aarch64.pkg.tar.zst" --zstd .PKGINFO .MTREE usr
)

# Several BOOT images share uname -r, and CONFIG_MODVERSIONS is off. Check
# the full build string before either service touches firmware or hardware.
root=$work/$base
install -Dm644 -t "$root/$lib" "$modules/$release"/modules.builtin{,.modinfo}
: > "$root/$lib/modules.order"
mkdir -p "$root/usr/lib/star2lte"
printf '%s %s\n' "$release" "$uts" > "$root/usr/lib/star2lte/kernel-version"
cat > "$root/usr/lib/star2lte/check-kernel" <<'EOF'
#!/bin/sh
expected=$(cat /usr/lib/star2lte/kernel-version) || exit 1
if [ "$(uname -rv)" != "$expected" ]; then
    echo "Skipping star2lte drivers: expected kernel $expected" >&2
    exit 1
fi
EOF
chmod 755 "$root/usr/lib/star2lte/check-kernel"
package "$base" 'Galaxy S9+ kernel module metadata' kmod coreutils

driver() {
    local group=$1 unit=$2 file
    mkdir -p "$root/$units"
    # The full image installs its units locally. Put package-owned copies in
    # the vendor directories and leave administrator overrides in /etc alone.
    sed -e '/^\[Service\]$/a ExecCondition=/usr/lib/star2lte/check-kernel' \
        -e 's|/usr/local/lib/s9p-audio/|/usr/lib/s9p-audio/|g' \
        "$unit" > "$root/$units/$group.service"
    for file in "$modules/$release/extra/$group/"*.ko; do
        grep -Fxq "$(sha256sum < "$file" | cut -d' ' -f1)  ${file#"$modules/"}" "$modules/SHA256SUMS"
        [[ $(modinfo -F vermagic "$file") == "$release "* ]]
        install -Dm644 -t "$root/$lib/extra/$group" "$file"
    done
}

root=$work/star2lte-microsd
sd=$repo/extras/microsd/files/etc
driver s9p-sd "$sd/systemd/system/s9p-sd.service"
install -Dm644 -t "$root/usr/lib/modprobe.d" "$sd/modprobe.d/s9p-sd.conf"
package star2lte-microsd 'Galaxy S9+ microSD slot and exFAT' "$base=$version" systemd

root=$work/star2lte-audio
audio=$repo/device/arch
driver s9p-audio "$audio/etc/systemd/system/s9p-audio.service"
install -Dm755 -t "$root/usr/lib/s9p-audio" "$audio/usr/local/lib/s9p-audio/"{firmware,load}
ucm=usr/share/alsa/ucm2/conf.d/s9p-audio
install -Dm644 -t "$root/$ucm" "$repo/extras/audio/files/$ucm/"*.conf
install -Dm644 "$repo/scripts/build/s9p-audio.conf" "$root/usr/share/alsa/cards/s9p-audio.conf"
package star2lte-audio 'Galaxy S9+ speakers, headphones and internal microphones' \
    "$base=$version" systemd bash util-linux grep alsa-utils alsa-ucm-conf

(cd "$work/output" && sha256sum *.pkg.tar.zst > SHA256SUMS && sha256sum -c SHA256SUMS)
mv -T "$work/output" "$out"
echo "Packages for $release $uts: $out"
