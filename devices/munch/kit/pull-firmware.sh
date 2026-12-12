#!/bin/bash
# devices/munch/kit/pull-firmware.sh ROOT [--needed]: cache the POCO F4 firmware in ROOT/fw-*.
# All phone access is read only via adb. --needed lists the groups requiring the phone and does not contact it.
# ADB=... selects adb, FW_PULL=1 refreshes all enabled groups, FW_FROM=DIR imports another cache,
# SENSORS=0 skips the sensor DSP, and PERSIST_IMG=FILE supplies calibration from an ext4 image.
# CELLULAR=1 also reads the phone's own modem EFS partitions (mdm1m9kefs1-3) into fw-efs: read only, never written
# back; the copy holds this phone's IMEI and stays private in this computer's kit source and package.
set -euo pipefail
ROOT=${1:?the kit source directory}
mode=${2:-}
A=${ADB:-adb}
SENSORS=${SENSORS:-1}
CELLULAR=${CELLULAR:-0}
FW_FROM=${FW_FROM:-}
die() { echo "pull-firmware: $*" >&2; exit 1; }
case "$SENSORS" in 0|1) ;; *) die "SENSORS must be 0 or 1" ;; esac
case "$CELLULAR" in 0|1) ;; *) die "CELLULAR must be 0 or 1" ;; esac
case "$mode" in ''|--needed) ;; *) die "unknown option: $mode" ;; esac
sensor_pull=$(dirname "$(realpath -- "${BASH_SOURCE[0]}")")/../pull-sensors.sh
if [ -n "$FW_FROM" ]; then FW_FROM=$(realpath -m -- "$FW_FROM"); fi
cd "$ROOT"
groups=(fw-gpu fw-audio fw-wifi fw-bluetooth fw-camera fw-haptic fw-sensors fw-modem fw-efs)

any_file() {
	local path
	for path in "$@"; do
		if [ -f "$path" ] && [ -s "$path" ]; then return 0; fi
	done
	return 1
}
has_files() {
	[ -d "$1" ] && [ -n "$(find "$1" -type f -size +0c -print -quit)" ]
}
has_sensor_firmware() {
	local dir=$1
	[ -s "$dir/slpi/slpi.mdt" ] && any_file "$dir"/slpi/slpi.b[0-9][0-9] &&
		[ -d "$dir/sensors/vendor/etc/sensors" ] && [ -d "$dir/sensors/usr/lib/qcom/adsp" ] &&
		[ -d "$dir/sensors/sys/devices/soc0" ] && [ -d "$dir/sensors/mnt/vendor/persist/sensors" ]
}
has_required_files() {
	local group=$1 dir=$2
	case "$group" in
		fw-gpu) [ -s "$dir/a650_gmu.bin" ] && [ -s "$dir/a650_sqe.fw" ] && any_file "$dir"/a650_zap.* ;;
		fw-audio) [ -s "$dir/adsp.mdt" ] && any_file "$dir"/adsp.b[0-9][0-9] ;;
		fw-wifi) [ -s "$dir/amss20.bin" ] && has_files "$dir/qca6390" && has_files "$dir/wlan" ;;
		fw-bluetooth) [ -s "$dir/htbtfw20.tlv" ] && [ -s "$dir/htnv20.bin" ] ;;
		fw-sensors) has_sensor_firmware "$dir" ;;
		fw-modem) has_files "$dir/sdx55m" ;;
		fw-efs) [ -s "$dir/efs1.bin" ] && [ -s "$dir/efs2.bin" ] ;;
		fw-haptic|fw-camera) return 0 ;; # some Android builds omit optional blobs
	esac
}
inventory_dir=.munch-firmware
group_complete() {
	local group=$2 dir=$1/$2 manifest=$1/$inventory_dir/$2 entry path
	[ -d "$dir" ] && has_required_files "$group" "$dir" || return 1
	if [ -f "$manifest" ]; then
		# Every file the successful pull found, including optional files and split firmware segments.
		while IFS= read -r -d '' entry; do
			path=$dir/${entry:1}
			case "$entry" in
				f*) [ -f "$path" ] && [ -s "$path" ] || return 1 ;;
				e*) [ -f "$path" ] || return 1 ;;
				l*) [ -L "$path" ] || return 1 ;;
				*) return 1 ;;
			esac
		done < "$manifest"
		return 0
	fi
	# Check the known layout for caches made before inventories were recorded.
	case "$group" in
		fw-haptic) [ -s "$dir/aw8697_haptic.bin" ] ;;
		fw-camera) any_file "$dir"/com.qti.sensormodule.munch_*.bin && any_file "$dir"/com.qti.tuned.munch_*.bin ;;
		fw-sensors)
			has_files "$dir/sensors/vendor/etc/sensors" && has_files "$dir/sensors/usr/lib/qcom/adsp" &&
				has_files "$dir/sensors/sys/devices/soc0" && has_files "$dir/sensors/mnt/vendor/persist/sensors" ;;
		*) return 0 ;;
	esac
}

plan_firmware() {
	local group
	needed=()
	imports=()
	skips=()
	for group in "${groups[@]}"; do
		if [ "$group" = fw-sensors ] && [ "$SENSORS" = 0 ]; then continue; fi
		if [ "$group" = fw-efs ] && [ "$CELLULAR" = 0 ]; then continue; fi
		if [ "$group" = fw-efs ]; then
			# this phone's own: from an older kit of the same computer when it has one, else read from the phone
			if [ "${FW_PULL:-}" != 1 ] && group_complete . "$group"; then skips+=("$group")
			elif [ -n "$FW_FROM" ] && has_required_files "$group" "$FW_FROM/$group" && ! [ "$FW_FROM/$group" -ef "$group" ]; then
				imports+=("$group")
			else needed+=("$group"); fi
			continue
		fi
		if [ -n "$FW_FROM" ]; then
			# An explicit source remains authoritative for the non-sensor groups; sensors can fall back to adb.
			if { [ "$group" != fw-sensors ] && [ -d "$FW_FROM/$group" ]; } ||
					{ [ "$group" = fw-sensors ] && has_sensor_firmware "$FW_FROM/$group"; }; then
				if [ "$FW_FROM/$group" -ef "$group" ]; then skips+=("$group")
				else imports+=("$group"); fi
			elif [ "$group" = fw-sensors ] && ! has_sensor_firmware "$group"; then
				needed+=("$group")
			else
				skips+=("$group")
			fi
		elif [ "${FW_PULL:-}" = 1 ] || ! group_complete . "$group"; then
			needed+=("$group")
		else
			skips+=("$group")
		fi
	done
}
if [ "$mode" = --needed ]; then
	plan_firmware
	echo "${needed[*]}"
	exit 0
fi
# Decide and publish under the same lock for pulls sharing this source tree.
exec 9<.
flock -x 9
plan_firmware
for group in "${skips[@]}"; do
	if [ -d "$group" ]; then echo "pull-firmware: $group cached; skipped"
	else echo "pull-firmware: $group not supplied by FW_FROM; skipped"; fi
done
if [ "$SENSORS" = 0 ]; then echo "pull-firmware: fw-sensors disabled"; fi
if [ "$CELLULAR" = 0 ]; then echo "pull-firmware: fw-efs disabled (no cellular)"; fi
if [ "${#needed[@]}" -gt 0 ]; then
	[ "$("$A" get-state 2>/dev/null | tr -d '\r')" = device ] || die "no phone in Android on adb (USB debugging on, this PC allowed)"
	dev=$("$A" shell getprop ro.product.device | tr -d '\r')
	[ "$dev" = munch ] || die "this kit is for the POCO F4 (munch); this phone is '$dev'"
	root_id=$("$A" shell su -c id </dev/null 2>/dev/null | tr -d '\r') || die "no root: allow su for the shell on the phone"
	[[ "$root_id" == *uid=0* ]] || die "no root: allow su for the shell on the phone (Magisk, KernelSU)"
	echo "pull-firmware: $("$A" shell getprop ro.build.version.incremental | tr -d '\r') on a munch"
fi

# A root tar stream from the phone into FILE. exec-out carries the bytes raw (adb shell, even with -T, has
# mangled them on Windows: "tar: Skipping to next header"), and the phone's own tar messages stay out of the
# stream. The stream is checked before it is unpacked; a broken one says what came instead.
fetch_tar() { # FILE SCRIPT
	local file=$1 script=$2
	"$A" exec-out "su -c '$script'" > "$file" || return 1
	[ -s "$file" ] || return 0
	if ! tar -tf "$file" > /dev/null 2>&1; then
		echo "pull-firmware: the phone's tar stream is broken ($(wc -c < "$file") bytes; it starts:" \
		    "$(head -c 120 "$file" | tr -c '[:print:]' '.'))" >&2
		return 1
	fi
}
rtar() { # DIR TO PATTERNS: unpack a root tar stream from the phone.
	local dir=$1 to=$2 patterns=$3
	mkdir -p "$to"
	fetch_tar "$tmp/group.tar" "cd $dir && tar -cf - $patterns 2>/dev/null" || return 1
	[ -s "$tmp/group.tar" ] || { echo "pull-firmware: nothing of '$patterns' in $dir" >&2; return 1; }
	tar -C "$to" -xf "$tmp/group.tar"
}
optional_rtar() {
	local dir=$1 to=$2 patterns=$3
	# No match is valid for optional blobs. A failed adb transfer must still fail the group.
	fetch_tar "$tmp/optional.tar" "[ -d $dir ] || exit 0; cd $dir || exit 1; set --; for f in $patterns; do if [ -e \"\$f\" ] || [ -L \"\$f\" ]; then set -- \"\$@\" \"\$f\"; fi; done; if [ \"\$#\" -gt 0 ]; then tar -cf - \"\$@\" 2>/dev/null; fi" || return 1
	if [ -s "$tmp/optional.tar" ]; then
		mkdir -p "$to"
		tar -C "$to" -xf "$tmp/optional.tar"
	fi
}
pull_group() {
	local group=$1 stage=$2 persist=${PERSIST_IMG:-} name size
	mkdir -p "$stage"
	case "$group" in
		fw-gpu) rtar /vendor/firmware "$stage" 'a650_gmu.bin a650_sqe.fw a650_zap.*' ;;
		fw-audio)
			rtar /vendor/firmware_mnt/image "$stage" 'adsp.mdt adsp.b??'
			optional_rtar /vendor/firmware "$stage" 'tfa98xx.cnt'
			mkdir -p "$stage/android"
			optional_rtar /vendor/etc "$stage/android" 'mixer_paths.xml mixer_paths_overlay_static.xml mixer_paths_overlay_dynamic.xml audio_platform_info_intcodec.xml'
			;;
		fw-wifi)
			rtar /vendor/firmware_mnt/image "$stage" 'qca6390'
			rtar /vendor/firmware "$stage" 'wlan'
			cp -R "$stage/qca6390/." "$stage/"
			cp -R "$stage/wlan/." "$stage/"
			for name in mac network; do
				if [ -f "$group/$name" ]; then cp -p -- "$group/$name" "$stage/"; fi
			done
			;;
		fw-bluetooth) rtar /vendor/bt_firmware/image "$stage" 'htbtfw20.tlv htnv20.bin' ;;
		fw-efs)
			# Read only: each partition is read with cat and nothing is written to the phone. The X55 restarts
			# before it registers without its own EFS; the RAM boot hands it this copy, and the modem's own
			# writes to it are dropped.
			chmod 0700 "$stage"
			for name in 1 2 3; do
				(umask 077; "$A" exec-out "su -c 'p=/dev/block/bootdevice/by-name/mdm1m9kefs$name; [ -e \$p ] || p=/dev/block/by-name/mdm1m9kefs$name; [ -e \$p ] && cat \$p'" > "$stage/efs$name.bin")
				if [ ! -s "$stage/efs$name.bin" ]; then rm -f "$stage/efs$name.bin"; continue; fi
				size=$(stat -c %s "$stage/efs$name.bin")
				[ "$size" -ge 512 ] && [ "$size" -le $((8 << 20)) ] || die "mdm1m9kefs$name read back $size bytes"
			done
			;;
		fw-camera) optional_rtar /vendor/lib64/camera "$stage" 'com.qti.sensormodule.munch_*.bin com.qti.tuned.munch_*.bin' ;;
		fw-haptic) optional_rtar /vendor/firmware "$stage" 'aw8697_haptic.bin' ;;
		fw-sensors)
			if [ -n "$persist" ]; then persist=$(realpath -m -- "$persist"); fi
			bash "$sensor_pull" "$persist" "$tmp"
			;;
		fw-modem)
			rtar /vendor/firmware_mnt/image "$stage" 'sdx55m'
			optional_rtar /vendor/firmware_mnt/image "$stage/image" 'modem_pr sdx55'
			;;
	esac
}
publish_group() {
	local group=$1
	if [ -e "$group" ] || [ -L "$group" ]; then mv -T -- "$group" "$tmp/previous-$group"; fi
	mv -T -- "$tmp/$group" "$group"
	if [ -f "$tmp/$group.files" ]; then
		mv -T -- "$tmp/$group.files" "$inventory_dir/$group"
	else
		rm -f -- "$inventory_dir/$group"
	fi
}
if [ "${#needed[@]}" -gt 0 ] || [ "${#imports[@]}" -gt 0 ]; then
	mkdir -p "$inventory_dir"
	tmp=$(mktemp -d "$PWD/.firmware-pull.XXXXXX")
	cleanup() {
		local group
		for group in "${groups[@]}"; do
			if ! [ -e "$group" ] && ! [ -L "$group" ] &&
					{ [ -e "$tmp/previous-$group" ] || [ -L "$tmp/previous-$group" ]; }; then
				mv -T -- "$tmp/previous-$group" "$group" || return 1
			fi
		done
		rm -rf -- "$tmp"
	}
	trap cleanup EXIT
	trap 'exit 1' HUP INT TERM
	for group in "${imports[@]}"; do
		echo "pull-firmware: $group from $FW_FROM"
		cp -r -- "$FW_FROM/$group" "$tmp/$group"
		if [ -f "$FW_FROM/$inventory_dir/$group" ]; then
			cp -- "$FW_FROM/$inventory_dir/$group" "$tmp/$group.files"
		fi
		publish_group "$group"
	done
	for group in "${needed[@]}"; do
		echo "pull-firmware: pulling $group"
		stage=$tmp/$group
		pull_group "$group" "$stage"
		has_required_files "$group" "$stage" || die "$group is missing required files"
		(cd "$stage" && find . ! -path './mac' ! -path './network' \( \
			-type l -printf 'l%P\0' -o -type f -empty -printf 'e%P\0' -o -type f -printf 'f%P\0' \)
		) > "$tmp/$group.files"
		# Keep the Wi-Fi credentials private when setting permissions on firmware.
		if [ "$group" = fw-efs ]; then chmod -R u+rw,go-rwx "$stage"
		else find "$stage" ! -type l ! -path "$stage/network" -exec chmod u+rw,go+r {} +; fi
		publish_group "$group"
	done
fi
# The Wi-Fi address is a random locally administered one, made here.
if [ -z "$FW_FROM" ] && [ ! -s fw-wifi/mac ]; then
	printf '02:%02x:%02x:%02x:%02x:%02x\n' $((RANDOM % 256)) $((RANDOM % 256)) $((RANDOM % 256)) $((RANDOM % 256)) $((RANDOM % 256)) > fw-wifi/mac
fi
