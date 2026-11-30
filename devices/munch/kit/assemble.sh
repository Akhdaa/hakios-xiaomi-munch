#!/bin/bash
# Make the POCO F4 (munch) package on this computer. All kit questions come first.
# 1. Optionally back up the firmware partitions, then pull missing firmware groups from Android (read only).
# 2. Download and unpack the iOS 16.5 IPSW for the iPhone X.
# 3. Make the boot image with the IPSW's device tree, the loader, and the kit's prebuilt Mu-Silicium UEFI.
#    Nothing is compiled from EDK2.
# 4. Make the system image, root disk and payload.
# Keep ios-munch/ private: it holds Apple's files, the vendor's firmware and your Wi-Fi password.
#
# usage: assemble.sh [OUT_DIR]           (default: ios-munch beside the kit)
#   ADB=...            the adb to use (on WSL the kit fetches Google's Windows platform tools and uses their adb.exe)
#   IPSW=FILE          an iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw you already have
#   SSID=... PSK=...   the Wi-Fi network, instead of being asked
#   FW_FROM=DIR        take the fw-* directories from DIR instead of the phone (a second assembly)
#   FW_PULL=1          pull every enabled firmware group again (complete groups are reused by default)
#   BACKUP=1/0         back up the firmware partitions as .img files before pulling firmware (default 0)
#   JB=1 / JB=0        add Sileo (a rootless jailbreak prefix) to the system, or not (asked when run in a terminal)
#   SYSTEM_CHECK=1/0   include the System Check app (default 1; asked when run in a terminal)
#   SENSORS=1/0        include SLPI firmware and calibration for working sensors (default 1; asked in a terminal)
#   PERSIST_IMG=FILE   with SENSORS=1, take calibration from an offline dump of your persist partition
#   SYSIMAGE_FROM=DIR  use an IPSW extraction already made (another tree's sysimage/)
#   BT_AUDIO=0        leave out the stock Bluetooth audio plug-in
#   PANEL_HZ=60       the panel at 60 Hz instead of 120 Hz
#
# The structure follows xiongnemo/hakios-alioth's kit (assemble.sh, kit-v1.4) for the Redmi K40.
set -euo pipefail
KIT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# A kit on a Windows drive: the work is done in the Linux file system (iOS's file names differ in case only, which
# a Windows drive cannot keep apart, and it is much faster); only the finished package is written beside the kit.
case "$KIT" in
/mnt/[a-z]/*)
	WORK=${MUNCH_WORK:-$HOME/$(basename "$KIT")}
	echo "assemble: the kit is on a Windows drive; working in $WORK, the package beside the kit"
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

backup_warning="They hold this phone's identity (IMEI, addresses, calibration): keep them private."
if [ -z "${BACKUP:-}" ] && [ -t 0 ]; then
	read -r -p "Back up the phone's firmware partitions as .img files first? $backup_warning [y/N] " answer || answer=
	case "$answer" in [yY]*) BACKUP=1;; *) BACKUP=0;; esac
fi
if [ -z "${SENSORS:-}" ] && [ -t 0 ]; then
	read -r -p "Build with working sensors (light, motion, rotation, compass)? It reads the calibration from your phone's persist partition, read only, and it stays on your computer [Y/n] " answer || answer=
	case "$answer" in [nN]*) SENSORS=0;; *) SENSORS=1;; esac
fi
if [ -z "${SYSTEM_CHECK:-}" ] && [ -t 0 ]; then
	read -r -p "Include System Check (a test app for the screen, GPU, camera and sensors)? [Y/n] " answer || answer=
	case "$answer" in [nN]*) SYSTEM_CHECK=0;; *) SYSTEM_CHECK=1;; esac
fi
if [ -z "${JB:-}" ] && [ -t 0 ]; then
	read -r -p "Add Sileo (a rootless jailbreak prefix, ~130 MB)? start.bat then asks at each boot whether to use it [y/N] " answer || answer=
	case "$answer" in [yY]*) JB=1;; *) JB=0;; esac
fi

# Wi-Fi settings imported by FW_FROM take precedence over the local cache.
wifi_dir=$ROOT/fw-wifi
if [ -n "${FW_FROM:-}" ] && [ -d "$FW_FROM/fw-wifi" ]; then wifi_dir=$FW_FROM/fw-wifi; fi
if [ ! -f "$wifi_dir/network" ] || [ -n "${SSID:-}" ]; then
	if [ -z "${SSID:-}" ] && [ -t 0 ]; then read -r -p "Wi-Fi name (SSID), empty to skip: " SSID || SSID=; fi
	if [ -n "${SSID:-}" ] && [ -z "${PSK:-}" ]; then
		read -r -s -p "its password: " PSK || die "no Wi-Fi password given (PSK=...)"
		echo
	fi
fi

SYSTEM_CHECK=${SYSTEM_CHECK:-1}
SENSORS=${SENSORS:-1}
BACKUP=${BACKUP:-0}
case "$SYSTEM_CHECK" in 0|1) ;; *) die "SYSTEM_CHECK must be 0 or 1" ;; esac
case "$SENSORS" in 0|1) ;; *) die "SENSORS must be 0 or 1" ;; esac
case "$BACKUP" in 0|1) ;; *) die "BACKUP must be 0 or 1" ;; esac
export SENSORS

# Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/kit/assemble.sh), MIT.
profile=$(python3 "$ROOT/tools/hakios-config.py" args --defconfig munch --fragment munch-live-camera)
case "${PANEL_HZ:-}" in
	60) panel_arg= ;;
	''|120) panel_arg="panel_hz=120 fb_hz=120 fb_back=1 " ;;
	*) die "PANEL_HZ must be 60 or 120" ;;
esac
kver=$(cat "$KIT/prebuilt/kernel-munch.ver")

# The selected app paths need the matching prebuilt libraries in the kit.
for dylib in ipainstall IPAInstaller libhakios.ui.dylib libhakios.pb.dylib libhakios.search.dylib libhakios.air.dylib libhakios.metal.dylib libhakios.alioth-app.dylib \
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

log "1/4 the phone in Android: optional partition backup, then firmware (adb, read only)"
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
if [ -n "${SSID:-}" ]; then
	mkdir -p "$ROOT/fw-wifi"
	(umask 077; printf '%s\n%s\n' "$SSID" "$PSK" > "$ROOT/fw-wifi/network")
elif [ ! -f "$ROOT/fw-wifi/network" ]; then
	echo "no network kept: join Wi-Fi in Settings after each boot"
fi

log "2/4 the iOS 16.5 IPSW (iPhone X, 20F66): about 6.2 GB from Apple's servers the first time"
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

log "3/4 the boot image: the IPSW device tree, the loader and prebuilt Mu-Silicium UEFI (nothing compiled from EDK2)"
(cd "$ROOT/xnuloader" && rm -f identity.h && bash mkidentity.sh "$ROOT/sysimage/DeviceTree.d22ap.im4p" && bash build.sh) \
	> "$KIT/loader.log" 2>&1 || { tail -20 "$KIT/loader.log"; die "the loader did not build"; }
mkdir -p "$ROOT/devices/munch/prebuilt" && cp "$KIT"/prebuilt/silicium/* "$ROOT/devices/munch/prebuilt/"
mkdir -p "$OUT/bin"
python3 "$ROOT/xnuloader/mkpayload.py" -o "$KIT/usb-payload.bin" loader.efi="$ROOT/xnuloader/loader.efi" --usb > /dev/null
(cd "$ROOT" && DEVICE=munch python3 mkxnuimg.py -p "$KIT/usb-payload.bin" -o "$OUT/xnu-usb.img" > /dev/null)

log "4/4 the system image, root disk and payload, with the kit's programs (mostly packing 2.5 GB)"
# Optional Sileo prefix. JB defaults to off and removes a prefix left by an earlier run.
if [ "${JB:-0}" = 1 ]; then
	[ -d "$ROOT/jb/root/var/jb" ] || (cd "$ROOT" && bash tools/mk-jb.sh) > "$KIT/jb.log" 2>&1 ||
		{ tail -15 "$KIT/jb.log"; die "the jailbreak prefix was not fetched (log: $KIT/jb.log)"; }
	echo "Sileo: in (the prefix is copied to /var/jb at every boot)"
else
	rm -rf "$ROOT/jb"
fi
rm -rf "$ROOT/prebuilt/userland" && mkdir -p "$ROOT/prebuilt" && cp -r "$KIT/prebuilt/userland" "$ROOT/prebuilt/userland"
mkdir -p "$ROOT/apps"
system_check_status=off
if [ "$SYSTEM_CHECK" = 0 ]; then
	rm -rf "$ROOT/apps/SystemCheck.app"
else
	# Prefer the kit's own build (xiongnemo/ios-system-check 580e9ec, MIT), then a previously staged app or the latest release.
	if [ -d "$KIT/prebuilt/apps/SystemCheck.app" ]; then
		rm -rf "$ROOT/apps/SystemCheck.app"
		cp -R "$KIT/prebuilt/apps/SystemCheck.app" "$ROOT/apps/"
		echo "apps: System Check (the kit's build)"
	elif [ ! -d "$ROOT/apps/SystemCheck.app" ]; then
		url=$(curl -fsSL https://api.github.com/repos/xiongnemo/ios-system-check/releases/latest | grep -o 'https://[^"]*/SystemCheck-[^"]*\.ipa' | head -1 || true)
		if [ -n "$url" ]; then
			curl -fsSL -o "$TOOLS/SystemCheck.ipa" "$url" && rm -rf "$TOOLS/ipa" &&
				unzip -q "$TOOLS/SystemCheck.ipa" 'Payload/*' -d "$TOOLS/ipa" &&
				mv "$TOOLS/ipa/Payload/SystemCheck.app" "$ROOT/apps/" && echo "apps: System Check (xiongnemo/ios-system-check)"
		fi
	fi
	if [ -d "$ROOT/apps/SystemCheck.app" ]; then
		system_check_status=on
	else
		system_check_status="on (app unavailable)"
	fi
fi
rootfs_dmg=$ROOT/sysimage/rootfs.dmg
if [ "$bt_audio" = 1 ] && [ ! -s "$rootfs_dmg" ]; then
	if [ -n "${SYSIMAGE_FROM:-}" ] && [ -s "$SYSIMAGE_FROM/rootfs.dmg" ]; then
		rootfs_dmg=$(realpath -- "$SYSIMAGE_FROM/rootfs.dmg")
	else
		echo "Bluetooth audio: continuing without it (sysimage/rootfs.dmg was not kept)"
		bt_audio=0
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
	cd "$ROOT/userland" && HAKIOS_DEVICE=munch PREBUILT=1 GL=1 REST=1 METAL=1 SYSTEM=1 MUNCH_BT_AUDIO="$bt_audio" \
		MUNCH_BT_AUDIO_DMG="$rootfs_dmg" MUNCH_BT_AUDIO_OPTIONAL=1 bash build.sh
) > "$KIT/userland.log" 2>&1 ||
	{ tail -30 "$KIT/userland.log"; die "the images were not made (log: $KIT/userland.log)"; }
U=$ROOT/userland
[ -f "$U/root.apfs" ] && [ -f "$U/system.apfs" ] || die "no root.apfs / system.apfs (log: $KIT/userland.log)"

mac=$(head -1 "$ROOT/fw-wifi/mac" | tr -d '\r ')
# The loader adds hw=munch. The framebuffer follows the panel rate when fb_hz is absent.
args="loader_return_after=86400 epoch=$(date +%s) fb_backlight=1 gpu_recover=1 munch_bt=4 mic=4 munch_charge=1 wifi_mac=$mac $panel_arg$profile sb_delay=8"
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
python3 - "$ROOT/win-boot/boot-ios.ps1" "$args jb=0" <<'EOF' || die "win-boot/boot-ios.ps1 would refuse this package's arguments"
import re, sys
text = open(sys.argv[1], encoding="utf-8-sig").read()
allowed = set(re.findall(r"'([a-z0-9_]+)'", re.search(r"\$allowedKeys = @\((.*?)\)", text, re.S).group(1)))
keys = [a.split("=", 1)[0] for a in sys.argv[2].split()]
bad = sorted({k for k in keys if k not in allowed} | {k for k in keys if keys.count(k) > 1})
if bad:
    sys.exit("assemble: not allowed (or given twice): " + " ".join(bad))
EOF
# Include the loader prefix, kernel version and direct-scanout slot handoff, plus the optional " jb=0".
prefix=$((160 + ${#kver}))
(( prefix + ${#args} + 5 <= 1022 )) ||
	die "the Munch boot arguments exceed the loader's command-line budget"
# (kernel.ver: the loader hands it to the kernel as hakios_kver, where the drivers find the SoC: without -sm8250- none of
# the phone's drivers starts -- kit 1.0's crash at the Apple logo)
write_run_payload() {
	local payload=$1 cmdline=$2
	python3 "$ROOT/xnuloader/mkpayload.py" -o "$payload" kernel="$KIT/prebuilt/kernel-munch.bin" ramdisk="$U/root.apfs" \
		--kernel-version "$kver" --cmdline "$cmdline" > /dev/null
	# The last MiB of the loader's 64 MiB region is reserved for the panic log.
	if [ "$(stat -c %s "$payload")" -gt $((63 << 20)) ]; then
		rm -f -- "$payload"
		die "the payload is more than the loader takes (63 MiB): $payload"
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
cp "$ROOT/win-boot/boot-ios.ps1" "$ROOT/devices/munch/kit/start.bat" "$ROOT/devices/munch/kit/get-log.bat" \
	"$ROOT/devices/munch/kit/README-package.txt" "$OUT/"
windows_platform_tools
cp "$PT"/adb.exe "$PT"/fastboot.exe "$PT"/AdbWinApi.dll "$PT"/AdbWinUsbApi.dll "$OUT/bin/" 2> /dev/null || true
rm -f "$KIT/usb-payload.bin"
echo
echo "assemble: the package is $OUT"
echo "  System Check: $system_check_status"
echo "  Sensors: $sensors_status"
if [ "$BACKUP" = 1 ]; then
	echo "  Partition backup: $backup_dir. $backup_warning"
else
	echo "  Partition backup: off"
fi
echo "  With the phone in Android (or fastboot) and connected, run start.bat there. Nothing is flashed; a reboot brings Android back."
echo "  It holds Apple's files, the vendor's firmware and your Wi-Fi password: keep it to yourself."
