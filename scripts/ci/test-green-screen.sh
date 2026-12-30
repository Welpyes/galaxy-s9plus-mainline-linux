#!/bin/bash
# Exercise the boot script with a fake backlight and two Exynos framebuffers.
set -euo pipefail
cycle=$(dirname "$0")/../../device/arch/usr/local/sbin/s9p-green-screen
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
export SYSFS_ROOT=$root
panel=$root/class/backlight/panel
boot=$root/class/graphics/fb0
fb=$root/class/graphics/fb2
mode=$root/module/s9p_decon/parameters/panel_sleep
mkdir -p "$panel" "$boot" "$fb" "$root/decon" "$root/bootfb" "${mode%/*}"
echo N > "$mode"
ln -s "$root/decon" "$panel/device"
ln -s "$root/bootfb" "$boot/device"
echo exynosdrmfb > "$boot/name"
echo exynosdrmfb > "$fb/name"
echo untouched > "$boot/blank"
echo 0 > "$fb/blank"
echo 0 > "$panel/fix_green_screen"

# Check the state at the point the script would actually sleep. Make the
# real framebuffer appear on the first retry, after the boot framebuffer.
sleep() {
    case $1 in
        0.2) [[ -e $fb/device ]] || ln -s "$root/decon" "$fb/device" ;;
        5)   [[ $(<"$boot/blank") == untouched && $(<"$fb/blank") == 4 &&
                $(<"$panel/fix_green_screen") == 1 && $(<"$mode") == Y ]] || exit 2
             echo off >> "$root/cycles"
             return "${interrupt:-0}" ;;
        *)   exit 2 ;;
    esac
}
export -f sleep
export root panel fb boot mode
"$cycle"
[[ $(<"$root/cycles") == off && $(<"$fb/blank") == 0 && $(<"$mode") == N ]]
if interrupt=1 "$cycle"; then exit 1; fi
[[ $(wc -l < "$root/cycles") == 2 && $(<"$fb/blank") == 0 && $(<"$mode") == N ]]
echo Y > "$mode"
"$cycle"
[[ $(wc -l < "$root/cycles") == 3 && $(<"$fb/blank") == 0 && $(<"$mode") == Y ]]
rm "$mode"
if "$cycle"; then exit 1; fi
echo N > "$mode"
rm "$panel/fix_green_screen"
if "$cycle"; then exit 1; fi
[[ $(wc -l < "$root/cycles") == 3 && $(<"$boot/blank") == untouched && $(<"$fb/blank") == 0 ]]
echo 'Panel selection, full sleep, wake, mode restoration, interruption and missing controls passed.'
