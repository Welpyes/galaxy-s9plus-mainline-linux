#!/sbin/sh
# Filled by pack_twrp.py. Run only through TWRP's ZIP installer, not adb shell.
set -eu
umask 077

[ "$#" = 3 ] || exit 1
OUTFD=$2
case "$OUTFD" in ''|*[!0-9]*) exit 1 ;; esac

ui_print() {
	# Android mksh only accepts single-digit descriptors in >& redirections.
	# TWRP can pass a higher descriptor, such as 27, for its UI pipe.
	printf 'ui_print %s\nui_print\n' "$*" >>"/proc/self/fd/$OUTFD"
}

abort() {
	ui_print "ERROR: $*"
	ui_print "Installation stopped. Stay in recovery; do not reboot on a partial write."
	exit 1
}

BOOT_BYTES=@BOOT_BYTES@
USERDATA_BYTES=@USERDATA_BYTES@
BOOT=/dev/block/sda10
USERDATA=/dev/block/sda25
BYNAME=/dev/block/platform/11120000.ufs/by-name

for tool in getprop id readlink blockdev unzip sha256sum wc dd head sync stat mktemp cat rm rmdir umount; do
	command -v "$tool" >/dev/null 2>&1 || abort "Missing recovery tool: $tool"
done
[ "$(id -u)" = 0 ] || abort "Recovery must run as root."
[ "$(getprop ro.product.device)" = star2lte ] || abort "This ZIP is only for star2lte."
[ -n "$(getprop ro.twrp.version)" ] || abort "Boot TWRP before installing."
[ -b "$BOOT" ] && [ "$(readlink -f "$BYNAME/BOOT")" = "$BOOT" ] || abort "Unexpected BOOT mapping."
if [ "$USERDATA_BYTES" -gt 0 ]; then
	ui_print "WARNING: FULL INSTALL ERASES ALL USERDATA AND INTERNAL STORAGE."
	[ -b "$USERDATA" ] && [ "$(readlink -f "$BYNAME/USERDATA")" = "$USERDATA" ] || abort "Unexpected USERDATA mapping."
else
	ui_print "BOOT-only update. USERDATA will not be written."
fi

ZIP=$(readlink -f "$3") || abort "Cannot resolve ZIP path."
[ -f "$ZIP" ] || abort "Cannot read installer ZIP."
if [ "$USERDATA_BYTES" -gt 0 ]; then
	case "$ZIP" in
		/external_sd/*|/usb_otg/*|/sideload/package.zip) ;;
		*) abort "Put the full ZIP on microSD/USB storage, or use ADB sideload. Never internal storage." ;;
	esac
fi

check_capacity() {
	capacity=$(blockdev --getsize64 "$1") || abort "Cannot read partition size."
	case "$capacity" in ''|*[!0-9]*) abort "Invalid partition size." ;; esac
	[ "$2" -le "$capacity" ] || abort "Image does not fit $1."
}

assert_unmounted() {
	device=$(cat "/sys/class/block/${1##*/}/dev") || abort "Cannot identify partition device."
	while read -r mount_id parent_id mounted_device rest; do
		[ "$device" != "$mounted_device" ] || abort "$1 is mounted. Uncheck Data under Mount and retry."
	done < /proc/self/mountinfo
}

check_userdata_closed() {
	# Never write below an open decrypted USERDATA mapping.
	for mapping in /sys/class/block/dm-*/slaves/sda25; do
		[ ! -e "$mapping" ] || abort "Encrypted Data mapping is open. Reboot TWRP without decrypting Data."
	done
	while read -r source point rest; do
		case "$point" in /data|/data/*|/sdcard|/sdcard/*) abort "Data is still mounted. Uncheck Data under Mount." ;; esac
	done < /proc/mounts
	assert_unmounted "$USERDATA"
}

check_capacity "$BOOT" "$BOOT_BYTES"
assert_unmounted "$BOOT"
if [ "$USERDATA_BYTES" -gt 0 ]; then
	check_capacity "$USERDATA" "$USERDATA_BYTES"
fi

work=$(mktemp -d /tmp/s9p-install.XXXXXX) || abort "Cannot create recovery scratch directory."
scratch=$work/payload
trap 'rm -f "$scratch" "$work/manifest"; rmdir "$work"' EXIT
trap 'abort "Installation interrupted."' HUP INT TERM
# A here-document makes Android mksh use its possibly absent default temp dir.
printf '%s\n' '@MANIFEST@' > "$work/manifest" || abort "Cannot write payload manifest."

verify_scratch() {
	[ "$(wc -c < "$scratch")" -eq "$1" ] || abort "Image length mismatch."
	actual=$(sha256sum "$scratch") || abort "Checksum tool failed."
	[ "${actual%% *}" = "$2" ] || abort "Checksum mismatch."
}

extract() {
	unzip -p "$ZIP" "$1" > "$scratch" || abort "Cannot extract $1."
	verify_scratch "$2" "$3"
}

ui_print "Checking every payload before writing. This may take several minutes."
while read -r kind offset bytes digest member; do
	extract "$member" "$bytes" "$digest"
done < "$work/manifest"
rm -f "$scratch"

if [ "$USERDATA_BYTES" -gt 0 ]; then
	# Only unmount these exact mountpoints. Other aliases fail closed below.
	for target in /sdcard /data; do
		while read -r source point rest; do
			if [ "$point" = "$target" ]; then
				umount "$target" || abort "Cannot unmount $target. Uncheck Data under Mount."
			fi
		done < /proc/mounts
	done
	check_userdata_closed
fi

flash() {
	ui_print "Writing $1; verifying each readback. Do not disconnect power."
	while read -r kind offset bytes digest member; do
		[ "$kind" = "$1" ] || continue
		extract "$member" "$bytes" "$digest"
		assert_unmounted "$2"
		if [ "$kind" = userdata ]; then
			check_userdata_closed
		fi
		dd if="$scratch" of="$2" bs=1048576 seek="$offset" || abort "Write failed for $member."
		sync || abort "Cannot sync partition writes."
		if [ "$kind" = boot ]; then
			head -c "$bytes" "$2" > "$scratch" || abort "BOOT readback failed."
		else
			dd if="$2" of="$scratch" bs=1048576 skip="$offset" count="$((bytes / 1048576))" || abort "USERDATA readback failed."
		fi
		verify_scratch "$bytes" "$digest"
		ui_print "Verified $member"
	done < "$work/manifest"
}

# Commit BOOT last, after the entire filesystem has been written and verified.
if [ "$USERDATA_BYTES" -gt 0 ]; then
	flash userdata "$USERDATA"
fi
flash boot "$BOOT"
sync || abort "Final sync failed."
ui_print "INSTALL VERIFIED. RECOVERY was not changed."
ui_print "Reboot System when ready. Do not format Data or install the TWRP app."
exit 0
