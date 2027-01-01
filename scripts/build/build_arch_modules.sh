#!/bin/bash
# Build just the Arch console's internal audio and microSD drivers. The
# finished BOOT tree supplies the configuration, release and kernel exports.
set -euo pipefail
umask 022
PROJ=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
. "$PROJ/scripts/build/env.sh"
mount_build
SRC=$(realpath "$BUILD/src/mainline")
check_kernel_base "$SRC"
DEST=$(realpath -m "${ARCH_MODULES:-$PROJ/dist/arch-modules}")
[[ ! -e $DEST ]] || { echo "Choose an unused ARCH_MODULES directory: $DEST" >&2; exit 1; }
[[ -s $SRC/out/vmlinux.symvers ]] || { echo 'Run build_stable.sh first' >&2; exit 1; }
KREL=$(cat "$SRC/out/include/config/kernel.release")
[[ $KREL == "${kernel_tag#v}-star2lte-tty"* ]] || { echo "Rebuild BOOT for Linux $kernel_tag first" >&2; exit 1; }
export ARCH=arm64 CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
work=$(mktemp -d "$(realpath "$BUILD")/arch-modules.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
obj=$work/obj
mod=$work/modules
mkdir -p "$obj" "$mod/madera/mfd"
cd "$SRC"

# Select the hidden codec as an in-tree machine driver would. Keep the
# upstream sources, stable output and built-in USB/HID configuration intact.
cp Kconfig "$work/Kconfig"
cat >> "$work/Kconfig" <<'EOF'

config SND_SOC_CS47L92
	default m if SND_SOC && MFD_CS47L92
EOF
build() { make -s -j"$(nproc)" O="$obj" KBUILD_KCONFIG="$work/Kconfig" "$@"; }
cp out/.config "$obj/"
scripts/config --file "$obj/.config" -m SOUND -m SND -m SND_SOC -e SND_PCM_TIMER \
    -m MFD_MADERA -m MFD_MADERA_SPI -e MFD_CS47L92 -m GPIO_MADERA \
    -m REGULATOR_ARIZONA_MICSUPP -m EXFAT_FS
build olddefconfig
scripts/diffconfig out/.config "$obj/.config" > "$work/changes"
if grep -Ev '^\+[A-Z0-9_]+ n$|^[+ ](SND|SOUND|MFD_(MADERA|CS47L92)|MADERA|PINCTRL_(MADERA|CS47L92)|GPIO_MADERA|REGULATOR_ARIZONA|FW_CS_DSP|EXFAT)' "$work/changes"; then
    echo 'Unexpected changes to the BOOT configuration' >&2
    exit 1
fi
build modules_prepare
cmp out/include/config/kernel.release "$obj/include/config/kernel.release"
# Only vmlinux and the modules in this single build may supply symbols.
# out/Module.symvers can include optional modules from an older build.
cp out/vmlinux.symvers "$obj/Module.symvers"
cp -r sound fs/exfat "$PROJ/src/sdcard" "$mod/"
cp -r "$PROJ/src/sound" "$mod/board"
cp drivers/mfd/{madera-core.c,cs47l92-tables.c,madera-spi.c,madera.h} \
   drivers/pinctrl/cirrus/{pinctrl-madera-core.c,pinctrl-cs47l92.c,pinctrl-madera.h} \
   drivers/gpio/gpio-madera.c drivers/irqchip/irq-madera.c \
   drivers/regulator/arizona-micsupp.c drivers/firmware/cirrus/cs_dsp.{c,h} "$mod/madera/mfd/"
cp drivers/pinctrl/{pinctrl-utils.h,core.h,pinmux.h} "$mod/madera/"
cat > "$mod/madera/mfd/Makefile" <<'EOF'
madera-objs := madera-core.o cs47l92-tables.o
pinctrl-madera-objs := pinctrl-madera-core.o pinctrl-cs47l92.o
obj-m += madera.o madera-spi.o pinctrl-madera.o gpio-madera.o irq-madera.o arizona-micsupp.o cs_dsp.o
EOF
echo 'obj-m += sound/ madera/mfd/ board/ sdcard/ exfat/' > "$mod/Makefile"
build M="$mod" modules

out=$work/bundle
mkdir -p "$out/$KREL/extra/s9p-sd" "$out/$KREL/extra/s9p-audio"
cp out/modules.builtin{,.modinfo} "$out/$KREL/"
cp "$mod/sdcard/s9p-sd-board.ko" "$mod/exfat/exfat.ko" "$out/$KREL/extra/s9p-sd/"
find "$mod/sound" "$mod/madera" "$mod/board" -name '*.ko' ! -name snd-soc-hdmi-codec.ko \
    -exec cp -t "$out/$KREL/extra/s9p-audio/" {} +
for name in s9p-audio-board s9p-abox s9p-abox-pcm s9p-max98512 snd-soc-cs47l92 madera-spi; do
    test -s "$out/$KREL/extra/s9p-audio/$name.ko" || { echo "Missing module: $name" >&2; exit 1; }
done
"${CROSS_COMPILE}strip" --strip-debug "$out/$KREL"/extra/*/*.ko
(cd "$out" && sha256sum "$KREL"/modules.builtin* "$KREL"/extra/*/*.ko > SHA256SUMS)
mkdir -p "$(dirname "$DEST")"
mv -T "$out" "$DEST"
echo "Arch modules for $KREL: $DEST"
