#!/bin/bash
# Make the POCO F4 (munch) package on this computer. All kit questions come first.
# 1. Optionally back up the firmware partitions, then pull missing firmware groups from Android (read only).
# 2. Download and unpack the iOS 16.5 IPSW for the iPhone X.
# 3. Make the boot image with the IPSW's device tree, the loader, and the kit's prebuilt Mu-Silicium UEFI.
#    Nothing is compiled from EDK2.
# 4. Make the system image, root disk and payload.
# Keep ios-munch/ private: it holds Apple's files, the vendor's firmware, your Wi-Fi password and, with cellular,
# your modem's EFS (your IMEI).
#
# usage: assemble.sh [OUT_DIR]           (default: ios-munch beside the kit)
#   ADB=...            the adb to use (on WSL the kit fetches Google's Windows platform tools and uses their adb.exe)
#   IPSW=FILE          an iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw you already have (a Windows path works too;
#                      on Windows, drop the file on assemble.bat; without it the script asks, and a file dragged
#                      into the window is taken)
#   SSID=... PSK=...   the Wi-Fi network, instead of being asked
#   WIFI_SETUP=preconfigured (default) reuse or ask for a boot-time network. An empty name selects Settings.
#   WIFI_SETUP=settings      choose the network in Settings and omit any saved password from this package.
#   WIFI_RSSI_EVENT=1/0      report Wi-Fi signal strength immediately on reconnect (default 1).
#   FW_FROM=DIR        take the fw-* directories from DIR instead of the phone (a second assembly; an older
#                      munch-kit-* beside this one is found by itself, with its IPSW and IPSW extraction)
#   FW_PULL=1          pull every enabled firmware group again (complete groups are reused by default)
#   BACKUP=1/0         back up the firmware partitions as .img files before pulling firmware (default 0)
#   JB=1 / JB=0        add Sileo (a rootless jailbreak prefix) to the system, or not (asked when run in a terminal)
#   SYSTEM_CHECK=1/0   include the System Check IPA (default 1; asked when run in a terminal)
#   SENSORS=1/0        include SLPI firmware and calibration for working sensors (default 1; asked in a terminal)
#   PERSIST_IMG=FILE   with SENSORS=1, take calibration from an offline dump of your persist partition
#   CELLULAR=1/0       SIM, signal, SMS and calls (munch_cell=1, iOS's own CommCenter, data in the kernel). Reads your phone's modem EFS partitions (read only)
#                      into fw-efs: it holds your IMEI, so the package stays private (default 1; asked in a terminal)
#   SYSIMAGE_FROM=DIR  use an IPSW extraction already made (another tree's sysimage/)
#   BT_AUDIO=0        leave out the stock Bluetooth audio plug-in
#   PANEL_HZ=60|90    the panel at 60 or 90 Hz instead of 120 Hz
#   KIT_LANG=en|zh-Hans|zh-Hant  KIT_ARGS="KEY=VALUE ..."   the package's settings (settings.txt), without asking
# Matched panel and framebuffer rates adapted from printlndarling/hakios-thyme ff33411.
#
# The structure follows xiongnemo/hakios-alioth's kit (assemble.sh, kit-v1.4) for the Redmi K40.
# Wi-Fi setup adapted from xiongnemo/hakios-alioth c0bdf94.
# Wi-Fi signal reporting default adapted from xiongnemo/hakios-alioth 64b3ea8.
set -euo pipefail
WIFI_SETUP=${WIFI_SETUP:-preconfigured}
case "$WIFI_SETUP" in
	preconfigured|settings) ;;
	*) echo "assemble: WIFI_SETUP must be preconfigured or settings" >&2; exit 1 ;;
esac
WIFI_RSSI_EVENT=${WIFI_RSSI_EVENT:-1}
case "$WIFI_RSSI_EVENT" in
	0|1) ;;
	*) echo "assemble: WIFI_RSSI_EVENT must be 0 or 1" >&2; exit 1 ;;
esac
KIT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# A kit on a Windows drive: the work is done in the Linux file system (iOS's file names differ in case only, which
# a Windows drive cannot keep apart, and it is much faster); only the finished package is written beside the kit.
case "$KIT" in
/mnt/[a-z]/*)
	WORK=${MUNCH_WORK:-$HOME/$(basename "$KIT")}
	echo "Copying the kit to WSL, please wait"
	mkdir -p "$WORK"
	cp -a "$KIT/prebuilt" "$KIT/source" "$KIT/assemble.sh" "$KIT/README.md" "$WORK/"
	exec bash "$WORK/assemble.sh" "$(realpath -m "${1:-$KIT/../ios-munch}")"
	;;
esac
ROOT=$KIT/source
OUT=$(realpath -m "${1:-$KIT/../ios-munch}")
TOOLS=$KIT/.tools
mkdir -p "$TOOLS"
export PATH=$TOOLS:$PATH
log() { printf '\n== %s\n' "$*"; }
die() { echo "assemble: $*" >&2; exit 1; }
[ -f "$KIT/prebuilt/kernel-munch.bin" ] && [ -f "$KIT/prebuilt/kernel-munch.ver" ] && [ -d "$ROOT/devices/munch" ] || die "this is not an unpacked kit ($KIT)"

# A newer kit unpacked beside an older one (munch-kit-*): its IPSW, its IPSW extraction and its firmware are reused
# instead of being downloaded, unpacked or pulled again. IPSW=, SYSIMAGE_FROM= and FW_FROM= given here win; a firmware
# group the old kit lacks is still pulled from the phone. The newest older kit comes first.
IPSW_NAME=iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw
old_kits=()
while IFS= read -r -d '' old; do
	[ "$old" -ef "$KIT" ] || old_kits+=("$old")
done < <(find "$(dirname "$KIT")" -mindepth 1 -maxdepth 1 -type d -name 'munch-kit-*' -printf '%T@ %p\0' 2>/dev/null |
	sort -z -rn | sed -z 's/^[^ ]* //')
for old in "${old_kits[@]}"; do
	if [ -z "${IPSW:-}" ] && [ "$(stat -c %s "$KIT/$IPSW_NAME" 2>/dev/null)" != 6165698198 ] &&
	   [ "$(stat -c %s "$old/$IPSW_NAME" 2>/dev/null)" = 6165698198 ]; then
		IPSW=$old/$IPSW_NAME
		echo "Reusing the IPSW of $old"
	fi
	if [ -z "${SYSIMAGE_FROM:-}" ] && [ ! -f "$ROOT/sysimage/.done-rootfs" ] &&
	   [ -f "$old/source/sysimage/.done-rootfs" ] && [ -f "$old/source/sysimage/DeviceTree.d22ap.im4p" ]; then
		SYSIMAGE_FROM=$old/source/sysimage
		echo "Reusing the IPSW extraction of $old"
	fi
	if [ -z "${FW_FROM:-}" ] && compgen -G "$old/source/fw-*" > /dev/null; then
		FW_FROM=$old/source
		export FW_FROM
		echo "Reusing the firmware of $old (groups it lacks are pulled from the phone)"
	fi
done

# An IPSW the user already has: IPSW=FILE (a Windows path such as D:\Downloads\....ipsw works too, assemble.bat passes
# a file dropped on it this way), or, asked here when none is beside this kit or an older one, dragged into the window.
ipsw_path() {
	local p=${1//\"/}; p=${p//\'/}
	p=${p#"${p%%[![:space:]]*}"}; p=${p%"${p##*[![:space:]]}"}
	case "$p" in [A-Za-z]:\\*|\\\\*) wslpath -u "$p" 2>/dev/null || printf '%s' "$p" ;; *) printf '%s' "$p" ;; esac
}
if [ -n "${IPSW:-}" ]; then
	IPSW=$(ipsw_path "$IPSW")
	[ -f "$IPSW" ] || die "IPSW=$IPSW: no such file"
elif [ "$(stat -c %s "$KIT/$IPSW_NAME" 2>/dev/null)" != 6165698198 ] && [ -z "${SYSIMAGE_FROM:-}" ] &&
     [ ! -f "$ROOT/sysimage/.done-rootfs" ] && [ -t 0 ]; then
	printf '\n%s\n%s\n' "iOS 16.5 IPSW ($IPSW_NAME, 6.2 GB):" \
		"  already have it? Drag the file into this window and press Enter. Or just press Enter to download it from Apple."
	read -r -p "  > " answer || answer=
	if [ -n "$answer" ]; then
		IPSW=$(ipsw_path "$answer")
		if [ "$(stat -c %s "$IPSW" 2>/dev/null)" = 6165698198 ]; then
			echo "Using $IPSW"
		else
			echo "  $IPSW is not the 6 165 698 198-byte iOS 16.5 IPSW: downloading it instead."
			IPSW=
		fi
	fi
fi

backup_warning="They hold this phone's identity (IMEI, addresses, calibration): keep them private."

heading() {
	if [ -t 1 ] && [ -z "${NO_COLOR+x}" ] && [ "${TERM:-}" != dumb ]; then
		printf '\033[1m%s\033[0m\n' "$1"
	else
		printf '%s\n' "$1"
	fi
}

question() {
	question_number=$((question_number + 1))
	printf '\n'
	heading "[$question_number/$question_total] $1"
}

ask_yes_no() {
	local answer
	read -r -p "$3: " answer || { answer=; printf '\n'; }
	case "$2:$answer" in
		0:[yY]*) printf -v "$1" '%s' 1 ;;
		1:[nN]*) printf -v "$1" '%s' 0 ;;
		*) printf -v "$1" '%s' "$2" ;;
	esac
}

choice_row() {
	local value=no
	if [ "$2" = 1 ]; then value=yes; fi
	printf '  %-16s   %s\n' "$1" "$value"
}

# Wi-Fi settings imported by FW_FROM take precedence over the local cache.
wifi_dir=$ROOT/fw-wifi
if [ -n "${FW_FROM:-}" ] && [ -d "$FW_FROM/fw-wifi" ]; then wifi_dir=$FW_FROM/fw-wifi; fi

question_number=0
question_total=0
if [ -t 0 ]; then
	for option in BACKUP SENSORS CELLULAR SYSTEM_CHECK JB; do
		if [ -z "${!option:-}" ]; then
			question_total=$((question_total + 1))
		fi
	done
	if [ ! -f "$OUT/settings.txt" ] || [ -n "${KIT_LANG:-}${KIT_ARGS:-}" ]; then
		if [ -z "${KIT_LANG:-}" ]; then question_total=$((question_total + 1)); fi
		if [ -z "${KIT_ARGS+x}" ]; then question_total=$((question_total + 1)); fi
	fi
	if [ "$WIFI_SETUP" = preconfigured ] &&
	   { { [ -z "${SSID:-}" ] && [ ! -f "$wifi_dir/network" ]; } ||
	     { [ -n "${SSID:-}" ] && [ -z "${PSK:-}" ]; }; }; then
		question_total=$((question_total + 1))
	fi
fi

heading "POCO F4 (munch): iOS 16.5 package"
printf '  %-11s   %s\n' "Work folder" "$KIT" "Package" "$OUT"

if [ -z "${BACKUP:-}" ] && [ -t 0 ]; then
	question "Partition backup"
	printf '%s\n' \
		"  Saves the phone's firmware partitions as .img files in munch-backups/." \
		"  They can hold your IMEI and calibration: keep them private."
	ask_yes_no BACKUP 0 "  Make a backup? [y/N]"
fi
if [ -z "${SENSORS:-}" ] && [ -t 0 ]; then
	question "Sensors"
	printf '%s\n' \
		"  Light, motion, rotation and compass. Reads the calibration from the" \
		"  persist partition (read only); it stays on this computer."
	ask_yes_no SENSORS 1 "  Include the sensors? [Y/n]"
fi
if [ -z "${CELLULAR:-}" ] && [ -t 0 ]; then
	question "Cellular"
	printf '%s\n' \
		"  SIM, signal, SMS and calls through the X55 modem. Reads the modem's own EFS" \
		"  partitions from Android (root, read only; nothing is written to the phone)." \
		"  The copy holds your IMEI: it stays on this computer, so keep the package private."
	ask_yes_no CELLULAR 1 "  Include cellular? [Y/n]"
fi
if [ -z "${SYSTEM_CHECK:-}" ] && [ -t 0 ]; then
	question "System Check"
	printf '%s\n' "  Install the screen, GPU, camera and sensor test app over Wi-Fi at each RAM boot."
	ask_yes_no SYSTEM_CHECK 1 "  Include it? [Y/n]"
fi
if [ -z "${JB:-}" ] && [ -t 0 ]; then
	question "Sileo"
	printf '%s\n' \
		"  Rootless jailbreak prefix, about 130 MB. start.bat asks at each boot" \
		"  whether to use it."
	ask_yes_no JB 0 "  Include it? [y/N]"
fi

# The package's settings, settings.txt: boot-args start.bat puts on the kernel's line at every start, in place of the
# same keys' values. Asked once here, changed later in the file itself (settings.bat). A package made again keeps its
# file unless KIT_LANG or KIT_ARGS is given. Based on xiongnemo/hakios-alioth 82b96e5.
SETTINGS_KEEP=0
SETTINGS_WORDS=()
if [ -f "$OUT/settings.txt" ] && [ -z "${KIT_LANG:-}${KIT_ARGS:-}" ]; then
	SETTINGS_KEEP=1
else
	if [ -z "${KIT_LANG:-}" ] && [ -t 0 ]; then
		question "Language"
		printf '%s
' "  1) English   2) Simplified Chinese (lang=zh-Hans)   3) Traditional Chinese (lang=zh-Hant)"
		read -r -p "  System language [1]: " answer || { answer=; printf '\n'; }
		case "$answer" in 2) KIT_LANG=zh-Hans ;; 3) KIT_LANG=zh-Hant ;; *) KIT_LANG=en ;; esac
	fi
	if [ -z "${KIT_ARGS+x}" ] && [ -t 0 ]; then
		question "Other boot arguments"
		printf '%s
' "  Advanced: KEY=VALUE separated by spaces (docs/boot-args.md). Enter for none."
		read -r -p "  > " KIT_ARGS || { KIT_ARGS=; printf '\n'; }
	fi
	case "${KIT_LANG:-en}" in
		en) ;;
		zh-Hans|zh-Hant) SETTINGS_WORDS+=("lang=$KIT_LANG") ;;
		*) die "KIT_LANG must be en, zh-Hans or zh-Hant" ;;
	esac
	# (an array, never a plain $KIT_ARGS: a value such as metal_apps=* would be a file-name pattern)
	read -r -a extra_words <<< "${KIT_ARGS:-}" || true
	for word in "${extra_words[@]}"; do
		LC_ALL=C bash -c '[[ "$1" =~ ^[A-Za-z0-9_.]+=[[:graph:]]*$ ]]' _ "$word" ||
			die "\"$word\" is not KEY=VALUE (letters, digits and signs, no spaces)"
		case "${word%%=*}" in
			epoch|apps_token|apps_url|wifi_mac|dsu_*|ufs|ufs_*|root_apfs|var_store|var_hfs|var_hfs_new|rd|munch_passcode)
				die "${word%%=*} is set by the launcher itself, not in the package's settings" ;;
		esac
		SETTINGS_WORDS+=("$word")
	done
fi

if [ "$WIFI_SETUP" = preconfigured ] && { [ ! -f "$wifi_dir/network" ] || [ -n "${SSID:-}" ]; }; then
	if [ -z "${SSID:-}" ] && [ -t 0 ]; then
		question "Wi-Fi"
		printf '%s\n' \
			"  Leave the name empty to skip; you can join a network in Settings later."
		read -r -p "  Network name (SSID): " SSID || { SSID=; printf '\n'; }
	elif [ -z "${PSK:-}" ] && [ -t 0 ]; then
		question "Wi-Fi"
	fi
	if [ -n "${SSID:-}" ] && [ -z "${PSK:-}" ]; then
		read -r -s -p "  Password (hidden): " PSK || die "no Wi-Fi password given (PSK=...)"
		printf '\n'
	fi
	if [ -z "${SSID:-}" ]; then WIFI_SETUP=settings; fi
fi

SYSTEM_CHECK=${SYSTEM_CHECK:-1}
SENSORS=${SENSORS:-1}
CELLULAR=${CELLULAR:-1}
BACKUP=${BACKUP:-0}
case "$SYSTEM_CHECK" in 0|1) ;; *) die "SYSTEM_CHECK must be 0 or 1" ;; esac
case "$SENSORS" in 0|1) ;; *) die "SENSORS must be 0 or 1" ;; esac
case "$CELLULAR" in 0|1) ;; *) die "CELLULAR must be 0 or 1" ;; esac
case "$BACKUP" in 0|1) ;; *) die "BACKUP must be 0 or 1" ;; esac
export SENSORS CELLULAR

wifi_status=settings
if [ "$WIFI_SETUP" = preconfigured ] && [ -n "${SSID:-}" ]; then
	wifi_status=set
elif [ "$WIFI_SETUP" = preconfigured ] && [ -f "$wifi_dir/network" ]; then
	wifi_status=saved
fi
printf '\n'
heading "Your choices"
choice_row "Partition backup" "$BACKUP"
choice_row "Sensors" "$SENSORS"
choice_row "Cellular" "$CELLULAR"
choice_row "System Check" "$SYSTEM_CHECK"
choice_row "Sileo" "${JB:-0}"
printf '  %-16s   %s\n' "Wi-Fi" "$wifi_status"

# Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/kit/assemble.sh), MIT.
profile=$(python3 "$ROOT/tools/hakios-config.py" args --defconfig munch --fragment munch-live-camera)
case "${PANEL_HZ:-}" in
	60) panel_arg="panel_hz=60 fb_hz=60 " ;;
	90) panel_arg="panel_hz=90 fb_hz=90 fb_back=1 " ;;
	''|120) panel_arg="panel_hz=120 fb_hz=120 fb_back=1 " ;;
	*) die "PANEL_HZ must be 60, 90 or 120" ;;
esac
kver=$(cat "$KIT/prebuilt/kernel-munch.ver")

# The selected app paths need the matching prebuilt libraries in the kit.
for dylib in ipainstall IPAInstaller libhakios.ui.dylib libhakios.pb.dylib libhakios.search.dylib libhakios.np.dylib libhakios.air.dylib libhakios.metal.dylib libhakios.alioth-app.dylib \
	libhakios.appgl.dylib libhakios.appgl-inject.dylib libhakios.media.dylib; do
	[ -s "$KIT/prebuilt/userland/$dylib" ] || die "missing prebuilt userland library: $dylib"
done

PT=$TOOLS/platform-tools-windows
windows_platform_tools() {
	if [ ! -f "$PT/adb.exe" ]; then
		curl -fsSL -o "$TOOLS/pt.zip" https://dl.google.com/android/repository/platform-tools-latest-windows.zip
		rm -rf "$PT" "$TOOLS/pt" && mkdir -p "$PT" && unzip -q -o "$TOOLS/pt.zip" -d "$TOOLS/pt" &&
			cp "$TOOLS"/pt/platform-tools/* "$PT/" && rm -rf "$TOOLS/pt" "$TOOLS/pt.zip"
	fi
}

log "1/4 Android: optional partition backup, then firmware (adb, read only)"
pull_firmware=$ROOT/devices/munch/kit/pull-firmware.sh
needed_firmware=$(bash "$pull_firmware" "$ROOT" --needed)
if [ "$BACKUP" = 1 ] || [ -n "$needed_firmware" ]; then
	if [ -z "${ADB:-}" ]; then
		if grep -qi microsoft /proc/version 2>/dev/null; then
			windows_platform_tools
			ADB=$PT/adb.exe
			chmod +x "$ADB"
		elif command -v adb >/dev/null; then
			ADB=adb
		else
			die "no adb: install Android's platform tools, or set ADB=..."
		fi
	fi
	case "$ADB" in
		[a-zA-Z]:[\\/]*) ADB=$(wslpath -a -u "$ADB") || die "cannot convert the Windows ADB path" ;;
	esac
	command -v "$ADB" >/dev/null || die "no adb at $ADB (set ADB=path/to/adb)"
	[ "$("$ADB" get-state 2>/dev/null | tr -d '\r')" = device ] ||
		die "no phone in Android on adb (USB debugging on, this PC allowed)"
	export ADB
fi
if [ "$BACKUP" = 1 ]; then
	backup_dir="${OUT%/*}/munch-backups"
	case "$OUT" in /|"$backup_dir") die "choose a package path outside munch-backups" ;; esac
	printf 'Partition backup goes to %s. %s\n' "$backup_dir" "$backup_warning"
	dev=$("$ADB" shell getprop ro.product.device 2>/dev/null | tr -d '\r') ||
		die "partition backup failed: cannot check the connected Android device with adb"
	[ "$dev" = munch ] || die "partition backup failed: connect a POCO F4 (munch) in Android with USB debugging enabled"
	backup_args=(--yes --kit-firmware --adb="$ADB")
	if [ "$SENSORS" = 1 ]; then backup_args+=(--include-persist); fi
	(umask 077; python3 -u "$ROOT/tools/backup-partitions.py" "$backup_dir" "${backup_args[@]}") ||
		die "partition backup failed; assembly stopped before pulling firmware"
fi
if [[ " $needed_firmware " == *" fw-sensors "* ]] && [ -n "${PERSIST_IMG:-}" ] && ! command -v debugfs >/dev/null; then
	command -v apt-get >/dev/null || die "install e2fsprogs to read PERSIST_IMG"
	sudo apt-get update -qq
	sudo apt-get install -y -qq e2fsprogs >/dev/null
fi
bash "$pull_firmware" "$ROOT"
if [ "$WIFI_SETUP" = settings ]; then
	echo "Wi-Fi setup in Settings. The package carries no saved network."
elif [ -n "${SSID:-}" ]; then
	mkdir -p "$ROOT/fw-wifi"
	(umask 077; printf '%s\n%s\n' "$SSID" "$PSK" > "$ROOT/fw-wifi/network")
fi
wifi_file=1
if [ "$WIFI_SETUP" = settings ]; then wifi_file=0; fi

log "2/4 iOS 16.5 IPSW (iPhone X, 20F66): first download ~6.2 GB from Apple"
missing=
for t in python3 cc make clang curl unzip git; do command -v $t > /dev/null || missing="$missing $t"; done
command -v lld-link > /dev/null || command -v ld.lld > /dev/null || missing="$missing lld"
if [ -n "$missing" ]; then
	echo "missing:$missing"
	command -v apt-get > /dev/null || die "install:$missing"
	echo "installing them with apt (sudo may ask for your password)"
	sudo apt-get update -qq
	pkgs=$(echo "$missing" | sed 's/\bcc\b/build-essential/; s/\bmake\b/build-essential/')
	sudo apt-get install -y -qq $pkgs > /dev/null
fi
if ! command -v lld-link > /dev/null; then
	for l in lld ld.lld; do command -v $l > /dev/null && { ln -sf "$(command -v $l)" "$TOOLS/lld-link"; break; }; done
fi
command -v lld-link > /dev/null || die "no lld-link (install lld)"
# 7-Zip 23 or newer reads APFS: the official Linux build when the system's is older
if ! { command -v 7z > /dev/null && [ "$(7z 2>&1 | grep -o '7-Zip [0-9]*' | head -1 | awk '{print $2}')" -ge 23 ] 2> /dev/null; }; then
	echo "7-Zip 23 or newer: fetching the official Linux build"
	curl -fsSL https://github.com/ip7z/7zip/releases/download/25.01/7z2501-linux-x64.tar.xz | tar -xJ -C "$TOOLS" 7zz
	ln -sf "$TOOLS/7zz" "$TOOLS/7z"
fi
bt_audio=1
unpack_keep=${KEEP:-1}
if [ "${BT_AUDIO:-1}" = 0 ]; then
	echo "Bluetooth audio: disabled (BT_AUDIO=0)"
	bt_audio=0
	unpack_keep=${KEEP:-}
fi
if [ -n "${SYSIMAGE_FROM:-}" ]; then
	# an extraction already made (another tree's or kit's sysimage/): linked, not copied
	for d in rootfs cryptex cryptex-app 20F66__iPhone10,3_6; do
		[ -e "$ROOT/sysimage/$d" ] || cp -al "$SYSIMAGE_FROM/$d" "$ROOT/sysimage/$d"
	done
	cp -p "$SYSIMAGE_FROM"/{system.manifest,system.files,var.skel,rootfs.slt,DeviceTree.d22ap.im4p,cryptex-app.dmg} "$ROOT/sysimage/" 2> /dev/null || true
	cp -p "$SYSIMAGE_FROM"/.done-* "$ROOT/sysimage/" 2> /dev/null || true
	touch "$ROOT"/sysimage/.done-* "$ROOT/sysimage/system.manifest" 2> /dev/null || true
	# This kit chooses fewer of Apple's files than the older one (Xcode Previews left out, say): choose again
	# from the same listing and drop what is no longer chosen. Anything newly chosen means a fresh extraction.
	if [ -f "$ROOT/sysimage/rootfs.slt" ] && ! cmp -s "$SYSIMAGE_FROM/select-system.py" "$ROOT/sysimage/select-system.py"; then
		(cd "$ROOT/sysimage" && python3 select-system.py rootfs.slt system.files.new system.manifest.new > /dev/null) ||
			die "the system's file choice failed"
		if [ -z "$(comm -13 <(sort "$ROOT/sysimage/system.files") <(sort "$ROOT/sysimage/system.files.new"))" ]; then
			comm -23 <(sort "$ROOT/sysimage/system.files") <(sort "$ROOT/sysimage/system.files.new") |
				while IFS= read -r f; do rm -f -- "$ROOT/sysimage/rootfs/$f"; done
			mv "$ROOT/sysimage/system.files.new" "$ROOT/sysimage/system.files"
			mv "$ROOT/sysimage/system.manifest.new" "$ROOT/sysimage/system.manifest"
			touch "$ROOT/sysimage/.done-rootfs"
			echo "Reusing the IPSW extraction with this kit's file choice"
		else
			rm -f "$ROOT/sysimage/system.files.new" "$ROOT/sysimage/system.manifest.new" "$ROOT/sysimage/.done-rootfs"
		fi
	fi
fi
if [ ! -f "$ROOT/sysimage/.done-rootfs" ] || [ ! -f "$ROOT/sysimage/DeviceTree.d22ap.im4p" ]; then
	if [ -z "${IPSW:-}" ]; then
		IPSW=$KIT/iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw
		if [ ! -f "$IPSW" ] || [ "$(stat -c %s "$IPSW")" != 6165698198 ]; then
			url=$(curl -fsSL https://api.ipsw.me/v4/ipsw/iPhone10,3/20F66 | python3 -c 'import json,sys; print(json.load(sys.stdin)["url"])')
			case "$url" in https://updates.cdn-apple.com/*|https://*.apple.com/*) ;; *) die "no Apple URL for the IPSW ($url)";; esac
			echo "from $url"
			curl -fL -C - -o "$IPSW" "$url"
		fi
	fi
	[ "$(stat -c %s "$IPSW")" = 6165698198 ] || die "$IPSW is not the 6 165 698 198-byte iOS 16.5 IPSW"
	(cd "$ROOT" && KEEP="$unpack_keep" bash sysimage/unpack.sh "$IPSW") > "$KIT/unpack.log" 2>&1 ||
		{ tail -20 "$KIT/unpack.log"; die "the IPSW was not unpacked"; }
fi

log "3/4 boot: IPSW tree, loader, prebuilt Mu-Silicium UEFI (no EDK2 build)"
(cd "$ROOT/xnuloader" && rm -f identity.h && bash mkidentity.sh "$ROOT/sysimage/DeviceTree.d22ap.im4p" && bash build.sh) \
	> "$KIT/loader.log" 2>&1 || { tail -20 "$KIT/loader.log"; die "the loader did not build"; }
mkdir -p "$ROOT/devices/munch/prebuilt" && cp "$KIT"/prebuilt/silicium/* "$ROOT/devices/munch/prebuilt/"
mkdir -p "$OUT/bin" "$OUT/apps"
python3 "$ROOT/xnuloader/mkpayload.py" -o "$KIT/usb-payload.bin" loader.efi="$ROOT/xnuloader/loader.efi" --usb > /dev/null
(cd "$ROOT" && DEVICE=munch python3 mkxnuimg.py -p "$KIT/usb-payload.bin" -o "$OUT/xnu-usb.img" > /dev/null)

log "4/4 system image, root disk and payload with kit programs (packing 2.5 GB)"
# Optional Sileo prefix. JB defaults to off and removes a prefix left by an earlier run.
if [ "${JB:-0}" = 1 ]; then
	[ -d "$ROOT/jb/root/var/jb" ] || (cd "$ROOT" && bash tools/mk-jb.sh) > "$KIT/jb.log" 2>&1 ||
		{ tail -15 "$KIT/jb.log"; die "the jailbreak prefix was not fetched (log: $KIT/jb.log)"; }
	echo "Sileo: in (the prefix is copied to /var/jb at every boot)"
else
	rm -rf "$ROOT/jb"
fi
rm -rf "$ROOT/prebuilt/userland" "$ROOT/prebuilt/userland-files" && mkdir -p "$ROOT/prebuilt" &&
	cp -r "$KIT/prebuilt/userland" "$KIT/prebuilt/userland-files" "$ROOT/prebuilt/"
# Remove the baked copy left by an older assembly. SYSTEM=1 below rebuilds the image.
rm -rf "$ROOT/apps/SystemCheck.app"
rootfs_dmg=$ROOT/sysimage/rootfs.dmg
if [ ! -s "$rootfs_dmg" ] && [ -n "${SYSIMAGE_FROM:-}" ] && [ -s "$SYSIMAGE_FROM/rootfs.dmg" ]; then
	rootfs_dmg=$(realpath -- "$SYSIMAGE_FROM/rootfs.dmg")
fi
if [ "$bt_audio" = 1 ] && [ ! -s "$rootfs_dmg" ]; then
	echo "Bluetooth audio: continuing without it (sysimage/rootfs.dmg was not kept)"
	bt_audio=0
fi
# The Metal translation seed: iOS's own shaders (SceneKit, Core Image ...) translated here, from this IPSW, by the
# kit's translator, so apps do not wait for (or draw before) their translation on the phone. Without it the phone
# translates them as they come. The translator wants glibc 2.38 (Ubuntu 24.04).
seed_flags=()
seed_tool=$KIT/prebuilt/tools/air_metal_seed
if [ -x "$seed_tool" ] && { "$seed_tool" 2>&1 || true; } | grep -q "^Usage:"; then
	seed_flags=(METAL_SEED=1 AIR_METAL_SEED_TOOL="$seed_tool")
	echo "Metal: iOS's shaders are translated into the image"
elif [ -f "$seed_tool" ]; then
	echo "Metal: the shader translator does not run here (glibc 2.38 or newer needed); the phone translates them"
fi
# Cellular: the iPhone's own baseband firmware (Mav17, from the IPSW) for the stock CommCenter, the phone's EFS
# (fw-efs, pulled above) for the X55, and the telephony programs of the prebuilt set.
cell_flags=()
if [ "$CELLULAR" = 1 ]; then
	mav17=$ROOT/fw-baseband/Mav17
	if [ ! -s "$mav17/Info.plist" ]; then
		if [ -n "${FW_FROM:-}" ] && [ -s "$FW_FROM/fw-baseband/Mav17/Info.plist" ]; then
			mkdir -p "$mav17" && cp -R "$FW_FROM/fw-baseband/Mav17/." "$mav17/"
		else
			ipsw_file=${IPSW:-$KIT/$IPSW_NAME}
			[ -s "$ipsw_file" ] || die "cellular needs the IPSW for its baseband firmware: give IPSW=... or CELLULAR=0"
			python3 - "$ipsw_file" "$mav17" <<'EOF' || die "the baseband firmware (Mav17) was not taken from the IPSW"
import io, sys, zipfile
from pathlib import Path

ipsw, out = sys.argv[1], Path(sys.argv[2])
name = "Mav17-8.50.04.Release"
out.mkdir(parents=True, exist_ok=True)
with zipfile.ZipFile(ipsw) as z:
    bbfw = z.read(f"Firmware/{name}.bbfw")
    (out / f"{name}.plist").write_bytes(z.read(f"Firmware/{name}.plist"))
(out / f"{name}.bbfw").write_bytes(bbfw)
with zipfile.ZipFile(io.BytesIO(bbfw)) as z:
    z.extractall(out)
if not (out / "Info.plist").is_file():
    sys.exit("no Info.plist in the baseband firmware")
EOF
		fi
		echo "Cellular: the baseband firmware (Mav17) staged"
	fi
	[ -s "$ROOT/fw-efs/efs1.bin" ] && [ -s "$ROOT/fw-efs/efs2.bin" ] || die "cellular needs fw-efs (pulled from the phone above)"
	cell_flags=(MUNCH_COMMCENTER=1 MUNCH_DATA=1 MUNCH_SMS=1 MUNCH_EFS=1 MUNCH_EFS_DIR=../fw-efs)
	# calls need the stock callservicesd, which only the root filesystem image holds whole
	if [ -s "$rootfs_dmg" ]; then
		[ -s "$ROOT/sysimage/rootfs.dmg" ] || ln -sf "$rootfs_dmg" "$ROOT/sysimage/rootfs.dmg"
		cell_flags+=(MUNCH_VOICE=1)
	else
		echo "Cellular: calls left out (sysimage/rootfs.dmg was not kept); SIM, signal and SMS stay"
	fi
fi
(
	# build.sh stages sensor files whenever fw-sensors exists. Set a cached copy aside for this build.
	if [ "$SENSORS" = 0 ] && [ -d "$ROOT/fw-sensors" ]; then
		sensor_cache=$(mktemp -d "$ROOT/.fw-sensors.XXXXXX") || exit 1
		restore_sensor_cache() {
			if [ -e "$sensor_cache/fw-sensors" ] || [ -L "$sensor_cache/fw-sensors" ]; then
				mv -T -- "$sensor_cache/fw-sensors" "$ROOT/fw-sensors" || exit 1
			fi
			rmdir -- "$sensor_cache" || exit 1
		}
		trap restore_sensor_cache EXIT
		mv -- "$ROOT/fw-sensors" "$sensor_cache/" || exit 1
	fi
	# The system image cache does not track apps/ or SLPI firmware as inputs.
	cd "$ROOT/userland" && env HAKIOS_DEVICE=munch USB_IPHONE="${USB_IPHONE:-mux}" PREBUILT=1 GL=1 REST=1 METAL=1 SYSTEM=1 INCLUDE_WIFI_NETWORK="$wifi_file" \
		MUNCH_BT_AUDIO="$bt_audio" MUNCH_BT_AUDIO_DMG="$rootfs_dmg" MUNCH_BT_AUDIO_OPTIONAL=1 WIFI_AUTOJOIN="$wifi_file" WEATHER=1 GNSS=1 \
		${seed_flags[@]+"${seed_flags[@]}"} ${cell_flags[@]+"${cell_flags[@]}"} bash build.sh
) > "$KIT/userland.log" 2>&1 ||
	{ tail -30 "$KIT/userland.log"; die "the images were not made (log: $KIT/userland.log)"; }
U=$ROOT/userland
[ -f "$U/root.apfs" ] && [ -f "$U/system.apfs" ] || die "no root.apfs / system.apfs (log: $KIT/userland.log)"

mac=$(head -1 "$ROOT/fw-wifi/mac" | tr -d '\r ')
# The loader adds hw=munch. The kernel's arguments with fixed values (CPU, touch, sound, GPU, panel, Bluetooth,
# charging ... and alioth's daily set) are the munch kernel's own defaults (pexpert/gen/bootargs.c munch_defaults,
# as alioth's k40_defaults): the line keeps what the loader and user space read, the panel rate and this phone's own.
kernel_defaults=" cpufreq cpugov gov_idle touchscreen touch_sync haptic socinfo thermal pmic battery_stop munch_charge adsp sound mic munch_bt gpu gpu_recover gpu_push_ms fb_color fb_hole panel panel_level "
line=
for word in $profile; do
	case "$kernel_defaults" in *" ${word%%=*} "*) ;; *) line="$line $word" ;; esac
done
args="loader_return_after=86400 epoch=$(date +%s) wifi_mac=$mac ${panel_arg}fb_backlight=1${line} sb_delay=8"
# run156's tested user-space set: smoother Metal completion, proximity, NFC reader
args="$args metal_wait_qos=1 prox=1 nfc=2"
# The userland below is always built with WEATHER=1; its Open-Meteo adapter only starts with weather_standin=1
args="$args weather_standin=1"
if [ "$CELLULAR" = 1 ]; then
	# iOS's own CommCenter for the SIM, signal and Settings' Cellular page; the kernel keeps the LTE data bearer
	# (stock CommCenter never starts it on the X55), as the maintainer's tested line runs
	args="$args munch_cell=1 munch_commcenter=1 munch_cc_kernel_data=1"
fi
sensors_status=off
if [ "$SENSORS" = 1 ]; then
	args="$args slpi=1"
	sensors_status=on
fi
if [ "$bt_audio" = 1 ]; then
	if [ -s "$U/root/munch-bt-hal/BTAudioHALPlugin.driver/Info.plist" ]; then
		args="$args munch_bt_audio=1"
		echo "Bluetooth audio: the stock HAL was staged"
	else
		echo "Bluetooth audio: continuing without it (see $KIT/userland.log)"
	fi
fi
# start.bat's launcher refuses arguments it does not list: find that out here, not on the phone
args=$(python3 - "$ROOT/win-boot/boot-ios.ps1" "$OUT/boot-ios-ram.ps1" "$args" "$wifi_file" "$WIFI_RSSI_EVENT" <<'EOF'
import re, sys
from pathlib import Path

source, output, args, wifi_file, wifi_rssi_event = sys.argv[1:]
text = Path(source).read_text(encoding="utf-8-sig")
allowlist = re.search(r"\$allowedKeys = @\((.*?)\)", text, re.S)
if allowlist is None:
    sys.exit("assemble: missing PowerShell boot-argument allowlist")
allowed = set(re.findall(r"'([a-z0-9_]+)'", allowlist.group(1)))
# Stage the regular launcher with this kit's Wi-Fi options understood.
wifi_args = {"wifi_file": wifi_file, "wifi_rssi_event": wifi_rssi_event}
missing = [key for key in wifi_args if key not in allowed]
if missing:
    i = allowlist.end(1)
    text = text[:i] + "".join(f",'{key}'" for key in missing) + text[i:]
    allowed.update(missing)
args = [word for word in args.split() if word.split("=", 1)[0] not in wifi_args]
args.extend(f"{key}={value}" for key, value in wifi_args.items())
keys = [a.split("=", 1)[0] for a in args + ["jb=0"]]
bad = sorted({k for k in keys if k not in allowed} | {k for k in keys if keys.count(k) > 1})
if bad:
    sys.exit("assemble: not allowed (or given twice): " + " ".join(bad))
# Based on xiongnemo/hakios-alioth bcd1819. The kit wrapper supplies $kitApps
# to this launcher. Patch the exact stage/run points in the generated RAM copy.
def replace_once(old, new):
    global text
    if text.count(old) != 1:
        sys.exit("assemble: missing or ambiguous RAM launcher hook")
    text = text.replace(old, new, 1)

replace_once(
    "    $payload = Prepare-Payload $source",
    "    $payload = Prepare-Payload $source\n"
    "    if ($kitApps -and !$InstallIPA) {\n"
    "        $payload = (Update-KitPayload -Bytes $payload -AppsToken $kitApps.Token -BootSettings $kitSettings).Bytes\n"
    "    }",
)
replace_once(
    "        [IO.File]::WriteAllBytes($temporaryPayload, (Prepare-Payload $temporaryPayload))",
    "        $ipaPayload = Prepare-Payload $temporaryPayload\n"
    "        if ($kitApps) {\n"
    "            $ipaPayload = (Update-KitPayload -Bytes $ipaPayload -AppsToken $kitApps.Token -BootSettings $kitSettings).Bytes\n"
    "        }\n"
    "        [IO.File]::WriteAllBytes($temporaryPayload, $ipaPayload)",
)
replace_once(
    "    $null = Invoke-PlatformTool $fastboot @('stage', $temporaryPayload) 45",
    "    $null = Invoke-PlatformTool $fastboot @('stage', $temporaryPayload) 45\n"
    "    if ($kitApps) {\n"
    "        Remove-Item -LiteralPath $temporaryPayload -Force\n"
    "        $temporaryPayload = $null\n"
    "    }",
)
replace_once(
    "    Write-Host 'The kernel is running. iOS appears in about 30-45 seconds.'",
    "    Write-Host 'The kernel is running. iOS appears in about 30-45 seconds.'\n"
    "    if ($kitApps) { Send-KitApps $kitApps }",
)

with Path(output).open("w", encoding="utf-8-sig", newline="\r\n") as launcher:
    launcher.write(text)
print(" ".join(args))
EOF
) || die "win-boot/boot-ios.ps1 would refuse this package's arguments"
# Allow for " jb=0", space for the loader prefix, and the extended apps_token entry.
prefix=$((160 + ${#kver}))
apps_start=$(( ${#args} + 6 ))
(( apps_start >= 607 )) || apps_start=607
(( prefix + apps_start + 43 <= 1022 )) ||
	die "the Munch boot arguments exceed the loader's command-line budget"
# (kernel.ver: the loader hands it to the kernel as hakios_kver, where the drivers find the SoC: without -sm8250- none of
# the phone's drivers starts -- kit 1.0's crash at the Apple logo)
write_run_payload() {
	local payload=$1 cmdline=$2 token_at cmdline_growth
	python3 "$ROOT/xnuloader/mkpayload.py" -o "$payload" kernel="$KIT/prebuilt/kernel-munch.bin" ramdisk="$U/root.apfs" \
		--kernel-version "$kver" --cmdline "$cmdline" > /dev/null
	# Reserve space for the token, including XNUP's 16-byte entry padding.
	token_at=$(( ${#cmdline} + 1 ))
	(( token_at >= 607 )) || token_at=607
	cmdline_growth=$(( 16 * (((token_at + 43 + 16) / 16) - ((${#cmdline} + 16) / 16)) ))
	# The last MiB of the loader's 64 MiB region is reserved for the panic log.
	if (( $(stat -c %s "$payload") + cmdline_growth > (63 << 20) )); then
		rm -f -- "$payload"
		die "the payload with the app session token exceeds the loader's 63 MiB limit: $payload"
	fi
}
write_run_payload "$OUT/run-payload.bin" "$args"
# with Sileo in the system image, a second payload without it (jb=0): start.bat asks at each boot which one
rm -f "$OUT/run-payload-nojb.bin"
if [ "${JB:-0}" = 1 ]; then
	write_run_payload "$OUT/run-payload-nojb.bin" "$args jb=0"
fi
echo "copying the system image ($(( $(stat -c %s "$U/system.apfs") >> 20 )) MB)"
cp "$U/system.apfs" "$OUT/system.apfs"
cp "$ROOT/devices/munch/kit/start.bat" "$ROOT/devices/munch/kit/get-log.bat" \
	"$ROOT/devices/munch/kit/README-package.txt" "$OUT/"
cp "$ROOT/docs/porting/munch-dsu.md" "$OUT/DSU.md"
for launcher in boot-ios.ps1 apps-push.ps1 get-log.ps1 usbmux-winusb.py fetch-phone-log.ps1 fetch-phone-log.bat dsu-common.ps1 dsu.ps1 install-dsu.bat \
	dsu-status.bat remove-dsu.bat \
	reset-dsu-data.bat update-dsu.bat start-keep-data.bat; do
	cp "$ROOT/devices/munch/kit/$launcher" "$OUT/"
done
rm -f "$OUT/dsu-data-ready.txt"
cp "$ROOT/devices/munch/kit/settings.bat" "$OUT/"
# cmd.exe reads batch files with LF line ends badly (a goto can miss its label): CRLF in the package
for bat in "$OUT"/*.bat; do sed -i 's/\r$//; s/$/\r/' "$bat"; done
if [ "$SETTINGS_KEEP" = 0 ]; then
	{
		echo "# Settings added to the kernel's arguments at every start (start.bat reads this file). Save, and the next"
		echo "# start uses them; a key here wins over the same key in the package's own line."
		echo "# KEY=VALUE, one per line or separated by spaces; # starts a comment."
		echo "#"
		echo "#   lang=zh-Hans    Simplified Chinese (lang=zh-Hant: Traditional Chinese; no lang=: English)"
		echo "#   more: docs/boot-args.md in the source"
		echo "#"
		for word in "${SETTINGS_WORDS[@]}"; do echo "$word"; done
	} > "$OUT/settings.txt"
	echo "settings.txt: ${SETTINGS_WORDS[*]:-(none)}"
else
	echo "settings.txt kept: $(grep -v '^[[:space:]]*#' "$OUT/settings.txt" | tr -s ' \n' ' ' | sed 's/^ *$/(none)/')"
fi
if [ -f "$ROOT/sysimage/rootfs/System/Library/Filesystems/hfs.fs/newfs_hfs" ] &&
   [ -f "$U/root/bin/ipainstall" ] &&
   strings -a "$KIT/prebuilt/kernel-munch.bin" | grep -F 'invalid DSU data handoff' >/dev/null &&
   strings -a "$U/root/sbin/init" | grep -F 'Creating a journaled HFS Plus volume on userdata_gsi' >/dev/null &&
   strings -a "$U/root/bin/ipainstall" | grep -F 'containermanagerd did not provide a bundle container' >/dev/null; then
	printf '%s\n' 'The package contains the DSU kernel, init, IPA installer and formatter.' > "$OUT/dsu-data-ready.txt"
fi
windows_platform_tools
cp "$PT"/adb.exe "$PT"/fastboot.exe "$PT"/AdbWinApi.dll "$PT"/AdbWinUsbApi.dll "$OUT/bin/" 2> /dev/null || true
# Based on xiongnemo/hakios-alioth 8fd846e and 6513859 (release assets for apps/).
# A failed transfer must not leave a partial IPA for the launcher to install.
fetch_app_asset() {
	local url=$1 destination=$2 tmp
	tmp=$(mktemp "$OUT/apps/.download.XXXXXX") || return 1
	if curl -fsSL --max-time 180 -o "$tmp" "$url" && [ -s "$tmp" ] && mv -fT -- "$tmp" "$destination"; then
		return 0
	fi
	rm -f -- "$tmp"
	return 1
}

system_check_status=off
for app in ios-system-check:SystemCheck ios-map:Map; do
	repo=${app%%:*} ipa=${app##*:}
	marker="$OUT/apps/.$repo-release"
	previous=
	if [ -f "$marker" ]; then
		IFS= read -r previous < "$marker" || true
		case "$previous" in "$ipa"-*.ipa) ;; *) previous= ;; esac
		case "$previous" in */*|*\\*) previous= ;; esac
	fi
	if [ "$ipa" = SystemCheck ] && [ "$SYSTEM_CHECK" = 0 ]; then
		if [ -n "$previous" ]; then rm -f -- "$OUT/apps/$previous"; fi
		rm -f -- "$marker"
		continue
	fi
	url=$(curl -fsSL --max-time 30 "https://api.github.com/repos/xiongnemo/$repo/releases/latest" |
		grep -om1 "https://[^\"]*/$ipa-[^\"]*\.ipa" || true)
	if [ -n "$url" ]; then filename=$(basename "$url"); else filename=; fi
	if [ -n "$filename" ] && fetch_app_asset "$url" "$OUT/apps/$filename"; then
		if [ -n "$previous" ] && [ "$previous" != "$filename" ]; then rm -f -- "$OUT/apps/$previous"; fi
		printf '%s\n' "$filename" > "$marker"
		echo "apps/$filename"
		if [ "$ipa" = SystemCheck ]; then system_check_status="on (Wi-Fi IPA)"; fi
	else
		echo "$repo: no release available to fetch"
		if [ "$ipa" = SystemCheck ]; then
			if [ -n "$previous" ] && [ -s "$OUT/apps/$previous" ]; then
				system_check_status="on (cached Wi-Fi IPA)"
			else
				system_check_status="on (IPA unavailable)"
			fi
		fi
	fi
done

# LocalSend upstream ships the source under Apache-2.0. The devtools workflow builds the pinned iOS IPA.
localsend=https://github.com/xiongnemo/ios-alioth-devtools/releases/download/localsend-1.19.0
if fetch_app_asset "$localsend/LocalSend-LICENSE.txt" "$OUT/apps/LocalSend-LICENSE.txt" &&
	fetch_app_asset "$localsend/LocalSend-1.19.0.ipa" "$OUT/apps/LocalSend-1.19.0.ipa"; then
	echo "apps/LocalSend-1.19.0.ipa"
else
	echo "LocalSend: no release available to fetch"
fi
rm -f "$KIT/usb-payload.bin"
printf '\n'
heading "Done"
printf '  %-16s   %s\n' "Package" "$OUT" \
	"System Check" "$system_check_status" "Sensors" "$sensors_status"
if [ "$BACKUP" = 1 ]; then
	printf '  %-16s   %s\n' "Partition backup" "$backup_dir"
	printf '%s\n' \
		"  Backups hold this phone's identity (IMEI, addresses, calibration)." \
		"  Keep them private."
else
	printf '  %-16s   %s\n' "Partition backup" "off"
fi
printf '%s\n' "" \
	"  With the phone connected in Android or fastboot, run start.bat." \
	"  Nothing is flashed. Reboot to return to Android." \
	"" \
	"  Keep the package private. It holds Apple's files, the vendor's" \
	"  firmware and your Wi-Fi password."
