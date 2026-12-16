#!/bin/bash
# Munch cellular integration follows JopangJovan/hackios-xnu-kernel-umi (MIT).
# X55 RTP media staging follows printlndarling/hakios-thyme f5561db.
# Based on xiongnemo/hakios-alioth 2de2be2 devices/redmi-k40/overlays/userland/build.sh (MODEM boolean).
# Based on xiongnemo/hakios-alioth 3e2a831 devices/redmi-k40/overlays/userland/build.sh (eapolclient hook).
# Based on xiongnemo/hakios-alioth 39af317 devices/redmi-k40/overlays/userland/build.sh (baseband helper logging).
# Build the user-space side of the bring-up.
# RAM keybag setup follows JopangJovan/hackios-xnu-kernel-umi 0afc2bf.
# USB volume mounting follows xiongnemo/hakios-alioth 63f25b7.
# X55 RAM-image EFS staging follows JopangJovan/hackios-xnu-kernel-umi (MIT).
# Wi-Fi file inclusion follows xiongnemo/hakios-alioth 3870751.
#
#   hello            one raw-syscall program; as a RAM disk on its own it boots through mockfs
#   root.apfs        the small image: our init and test programs, etc/rc, and the launchd jobs
#                    (LaunchDaemons/), an APFS container (../tools/apfs/mkapfs.py). It travels in
#                    the payload next to the kernel (the second RAM disk, /dev/md1) and is mounted
#                    on /redwood. Rebuilt every time.
#                      RC=<file>    etc/rc: rc.launchd (default) hands process 1 to the Darwin launchd
#                                   after init's checks; rc.darwin runs a few Darwin programs and halts
#                      GNSS=1        stage the X55 GNSS feeder, Location Services helper and locationd job
#                                    (on by default on munch; GNSS=0 leaves them out)
#                      WIFI_AUTOJOIN=1 build the opt-in saved-network association helper
#                      MUNCH_OSLOG_APPS=1 Safari's, WebKit's and the media daemons' os_log on the console (munch_oslog_tail)
#                      INCLUDE_WIFI_NETWORK=0 leave the saved Wi-Fi network out of this RAM image
#                      WEATHER=1    build the opt-in local WeatherDaemon adapter
#                      MUNCH_DATA=1 include the Munch mobile data clients
#                      MUNCH_VOICE=1 stage the CallKit provider and Phone hook (requires MUNCH_SMS=1)
#                      MUNCH_VOICE_CAL_DIR=DIR stage private Munch speaker/mic calibration tables
#                      MUNCH_SMS=1   stage the imagent SMS bridge (requires a telephony profile)
#                      MUNCH_TEL_OLD=1 register the legacy service for tel_old=1 on RAM boots
#                      MUNCH_PASSCODE=1 stage stock keybagd for munch_passcode=1 RAM boots
#                      ZH_IME=1     Chinese IME data (LinguisticData, ~255 MiB, on re-extraction) and English fallback
#                                   resources in zh_CN/zh-Hans.lproj (thyids 908d271); off by default for the RAM budget
#                      MUNCH_COMMCENTER=1 stage the stock 20F66 CommCenter for the Munch RAM SIM profile
#                      TELEPHONY=1   build the X55 CoreTelephony replacement and stage its launch job
#                      JOBS="..."   labels of the stock Darwin launchd jobs to load (default: DARWIN_JOBS)
#                      REST=1       ... and the rest of them, started only when asked for (see mkjobs.py)
#                      WIFID=0      without wifid, Darwin's Wi-Fi daemon, which is in by default (see below)
#                      OSLOG="..."  labels whose os_log output goes to the console ("all": every one of JOBS).
#                                   Defaults: backboardd and, in the native Munch job set, baseband boot events.
#                      INJECT="..." the programs started with a library of ours, "LIBRARY NAME..." per line
#                                   (default: src/inject.c in backboardd, src/inject_sb.c in SpringBoard,
#                                   src/inject_media.c in mediaserverd);
#                                   init hands the list to the kernel (etc/inject.conf -> sysctl kern.exec_inject)
#                      EXTRA="..."  more programs for /redwood/bin (files on this machine): one-off
#                                   diagnostics, which a file given as RC_JOBS can then run
#                      EXTRA_SHARE="..." directories on this machine to copy whole into /redwood/share,
#                                   each under its own name: the data a one-off diagnostic reads, when it
#                                   needs more than a program (tools/air/intrincheck.py --emit writes such
#                                   a directory). This goes into the boot volume, which every recipe
#                                   carries and which the flash recipe puts in RAM, so its size is paid
#                                   for at every boot -- a few megabytes, not more
#                      RC_JOBS=<file> what the job com.hakios.demo runs: rc.jobs (default), or
#                                   rc.jobs.unlock, which also swipes the lock screen away (for the phone,
#                                   where nothing else can touch the screen yet).
#                                   A job list cannot assume a shell. Darwin 16.5's own root has none at all
#                                   -- /bin is df and ps, and nothing else -- so a line beginning /bin/sh
#                                   fails with "No such file or directory" and status 127 on a flash-root
#                                   boot. The /var/jb/bin/sh that rc.jobs.jb and rc.jobs.sileo run is the
#                                   package manager's prefix, which only a JB=1 image carries. And init
#                                   runs these lines itself (src/init.c, run_command): words split on
#                                   blanks, no quoting, no variable assignment, no redirection beyond a
#                                   trailing ">> FILE" and "&". So a program that needs a value passed to
#                                   it needs an option for it, not an environment variable -- which is why
#                                   air_run grew --buffer.
#                      GL=1         with an OpenGL ES implementation for the window server: Mesa
#                                   (tools/mk-mesa.sh fetches and builds it) behind src/eagl.c, as
#                                   lib/libOSMesa.8.dylib (15 MB) and lib/libhakios.gl.dylib. Where the
#                                   kernel has started the phone's GPU, CoreAnimation then draws with its
#                                   OpenGL ES renderer, by that GPU (boot-arg gpu=1); anywhere else -- QEMU,
#                                   no boot-arg, no firmware in ../fw-gpu -- the library is not even loaded
#                                   and nothing changes (src/inject.c, opengl_es()).
#                                   GL=1 also includes Mesa EAGL for installed apps (appgl, appgl_lazy).
#                                   GL=test: only the library and bin/gl_test (a triangle, src/gl_test.c;
#                                   RC_JOBS=rc.jobs.gltest runs it); the window server stays as it is.
#                      TURNIP=1     with Turnip, Mesa's Vulkan driver for the Adreno (tools/mk-turnip.sh), as
#                                   lib/libvulkan_freedreno.dylib (11 MB), and bin/vk_test, which runs it once round
#                                   (src/vk_test.c; RC_JOBS=rc.jobs.vktest): the first piece of a Metal on Vulkan
#                      M2V=1        (with TURNIP=1) and UniXNU's Metal on Vulkan (tools/mk-m2v.sh: AdrenoMetal's
#                                   frontend over metal2vulkan), in bin/m2v_test, which opens it as a Metal device
#                                   and draws (src/m2v_test.m; RC_JOBS=rc.jobs.m2vtest)
#                      ADSP=1       with the audio DSP's firmware from ../fw-audio in fw/ (20 MB; for the
#                                   kernel's adsp_step=N, drivers/audio/hakios.adsp.c, which runs before the root is
#                                   mounted). Not beside GL=1: the two do not fit the 64 MB the loader takes with
#                                   the kernel. adsp=1 needs none of it: the system image has the firmware in /fw.
#                      USB_IPHONE=mux stages paired USB services for RAM boots. USB_IPHONE=1 also stages the CDC shell.
#                      MUNCH_BT_AUDIO=1  stage the stock Bluetooth HAL for munch_bt_audio=1 in RAM boots.
#                      MUNCH_ABM_LOG=1   with MUNCH_COMMCENTER=1, CommCenter/ABM os_log to the console, masked
#                                   (com.hakios.abm-log tails /private/var/log/abm). Off by default.
#                      MUNCH_ABM_LOG_ALL=1  with MUNCH_ABM_LOG=1, every line of it, not only the baseband ones
#                      MODEM=1      stage checked local MPSS firmware in system.apfs /fw on Redwood.
#                                   This does not start the modem; the XNU MPSS driver is still required.
#   system.apfs      the system image, the root filesystem (the resident RAM disk, /dev/md0), an
#                    APFS container: the part of Darwin userland 16.5 chosen by ../sysimage/select-system.py at
#                    its real paths, the dyld shared cache, and src/stage0.c as /sbin/launchd (the
#                    real one is /sbin/launchd.darwin). 2.5 GB; upload once per loader session with
#                    `xl ramdisk userland/system.apfs`. Rebuilt when missing, when its inputs
#                    (stage0, the manifest, the cryptex files) are newer, when this recipe changes
#                    on Munch, or with SYSTEM=1.
#   flashboot.apfs   FLASHBOOT=1: the RAM part of a boot whose root is the Darwin volume on the phone's
#                    flash (see below); with CRYPTEXES=flash the boot volume alone, the cryptexes being
#                    on the flash. FLASHBOOT=1 also decides what goes into root.apfs: the job list is
#                    then made for the whole Darwin volume (mkjobs.py --root-volume), so it holds daemons
#                    -- fairplayd, identityservicesd, passd ... -- that the system image has not got.
#                    That root.apfs is for a flash boot; a RAM boot wants one built without FLASHBOOT=1,
#                    or launchd will fail to start those few when something asks for them.
#
#   KIT_COMPILE_ONLY=1  stop after collecting the signed kit programs, before building disk images
#   PREBUILT=1       do not compile anything: take our programs from ../prebuilt/userland (this is also
#                    what happens when the cross toolchain is not set up, see ../xnu-deps/setup.sh);
#                    the images are then made of them and of the Darwin files alone (python3). What the
#                    feature blocks compile ($DYN, the RAM build's telephony, logsave, Wi-Fi join ...)
#                    comes from ../prebuilt/userland-files, the signed copies a build from source keeps
#                    in obj/kit-files (tools/make-kit.sh ships them)
#   METAL_SEED=1   include a host-generated AIR translation seed in a Munch METAL=1 RAM build (made from
#                    this extraction; with PREBUILT=1 by AIR_METAL_SEED_TOOL, the kit's prebuilt translator).
#   CHECK=1          check every image (every container) as it is made: apfsck has to find it clean and
#                    the kernel's apfs_lib has to read every volume back as the directory it was made of
#                    (../tools/apfs/check-image.sh; the system image takes a few minutes more)
set -e
# a copy of a tree that shares its files' data: hard links (Linux), clones of the files (macOS's APFS, whose cp has no -l)
linkcopy() { if [ "$(uname)" = Darwin ]; then cp -cRp "$1" "$2"; else cp -al "$1" "$2"; fi; }
cd "$(dirname "$(readlink -f "$0")")"
source ../xnu-env.sh

CC="xnu-clang -arch arm64 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -Wall -Wextra"
LD="-Wl,-e,_start -Wl,-pagezero_size,0x100000000"
DYN_CC="xnu-clang -arch arm64 -isysroot ${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk -O1"
# $DYN ... -o OUT: compiled, and OUT noted for the kit (obj/kit-files.list); with PREBUILT=1 OUT is the kit's
# prebuilt copy instead. Signing a prebuilt copy is skipped: it was signed when it was kept.
dyn() {
	local out= prev= arg
	for arg in "$@"; do
		if [ "$prev" = -o ]; then out=$arg; fi
		prev=$arg
	done
	if [ -n "$PREBUILT" ]; then
		local copy="../prebuilt/userland-files/$out"
		# obj/'s programs are prebuilt/userland's own (tools/make-kit.sh leaves the same file out of the other)
		case "$out" in obj/*) [ -f "$copy" ] || copy="../prebuilt/userland/${out#obj/}" ;; esac
		if [ -z "$out" ] || [ ! -f "$copy" ]; then
			echo "build.sh: the kit has no prebuilt ${out:-output} for this option" >&2
			return 1
		fi
		mkdir -p "$(dirname "$out")"
		cmp -s "$copy" "$out" || cp "$copy" "$out"
		return 0
	fi
	$DYN_CC "$@" || return
	if [ -n "$out" ]; then echo "$out" >> obj/kit-files.list; fi
}
DYN=dyn
DARWIN=../sysimage
CACHE=$DARWIN/20F66__iPhone10,3_6
# sysimage/rootfs and sysimage/cryptex must be this copy's own directories of hard links, the way
# tools/new-workspace.sh makes them. A symlink to another copy's tree makes sysroot a symlink too, because
# cp -a does not follow one, and then every rm -rf and mv below edits the shared extraction in place. That
# happened on 19 October 2026: 491 LaunchDaemons, NanoLaunchDaemons, LaunchAngels, xpc/launchd.plist and
# private/var went out of the main copy's tree, and only the hard links in the other copies still held them.
for d in rootfs cryptex cryptex-app; do
	[ -L $DARWIN/$d ] || continue
	echo "build.sh: sysimage/$d is a symlink to $(readlink $DARWIN/$d)" >&2
	echo "build.sh: it has to be a directory of this copy's own: rm it and cp -al the original over," >&2
	echo "build.sh: as tools/new-workspace.sh does. Building against a link damages the shared tree." >&2
	exit 1
done
# The stock Darwin jobs given to launchd, roughly in the order they were brought up.
DARWIN_JOBS=${JOBS-"
	com.apple.notifyd com.apple.cfprefsd.xpc.daemon com.apple.cfprefsd.xpc.daemon.system com.apple.logd
	com.apple.syslogd com.apple.distnoted.xpc.daemon com.apple.diagnosticd com.apple.fseventsd
	com.apple.containermanagerd com.apple.containermanagerd.system com.apple.runningboardd
	com.apple.backboardd com.apple.mobile.usermanagerd com.apple.mobilegestalt.xpc com.apple.lsd
	com.apple.powerd com.apple.analyticsd com.apple.logd_helper
	com.apple.iconservices.iconservicesagent com.apple.pluginkit.pkd
	com.apple.SpringBoard
"}
# Darwin's own Wi-Fi daemon, for Settings to have a Wi-Fi to show: the kernel answers it in
# drivers/wifi/hakios.apple80211.c. With the radio (wifi=1) and wifi_settings=1, Settings scans and can
# join or switch networks through the station queue.
# It is in by default now, because it costs nothing where there is no radio at all: in QEMU it comes up, talks
# to itself about country codes and sits there -- 114 processes started against 119 without it, no crash, never
# restarted -- and it answers what the rest of the system keeps asking for anyway. com.apple.wifi.manager, which
# wifid registers itself rather than declaring in its plist, fell from 30 failed lookups a session to 3,
# com.apple.private.corewifi-xpc from 1 to none, and the session's whole failed-lookup count from 331 to 305.
# (Count a QEMU run log with its duplicate lines removed: run-darwin.sh prints launchd's log twice.)
# WIFID=0 leaves it out.
[ "${WIFID-1}" != 0 ] && DARWIN_JOBS="$DARWIN_JOBS com.apple.wifid"
# The device the image is for: the configuration's, or HAKIOS_DEVICE (a kit has no .config).
is_munch() { [ "${HAKIOS_DEVICE:-}" = munch ] || grep -qx 'CONFIG_DEVICE="munch"' ../.config 2>/dev/null; }
# munch: GNSS (Location Services on, the X55's GPS) is on by default: locationd's Mescal signer no longer waits on
# fairplayd (src/munch_locationd_mescal.c), and the phone got a fix on 2026-12-14. GNSS=0 leaves it out.
if [ -z "${GNSS+x}" ] && [ -z "$FLASHBOOT" ] && is_munch; then GNSS=1; fi
if [ "${GNSS:-0}" = 1 ] && [[ " $DARWIN_JOBS " != *[[:space:]]com.apple.locationd[[:space:]]* ]]; then
	DARWIN_JOBS="$DARWIN_JOBS com.apple.locationd"
fi
# The POCO F4's Bluetooth (the kernel's munch_bt=4: the QCA6390 over UART, an H4 transport for iOS): Darwin's own
# bluetoothd and BlueTool, with libhakios.bt (src/munch_bluetooth.c) inside them, as tools/munch-bt-test-image.sh made it
# for its test images. In when the firmware is there (../fw-bluetooth); BT=0 leaves it out.
if [ "${BT-1}" != 0 ] && [ -f ../fw-bluetooth/htbtfw20.tlv ]; then
	DARWIN_JOBS="$DARWIN_JOBS com.apple.BlueTool com.apple.bluetoothd com.apple.tccd com.apple.securityd"
	BT_INJECT="
/redwood/lib/libhakios.bt.dylib BlueTool bluetoothd"
fi
# The programs (file names) started with a library of ours inside them: "LIBRARY NAME..." per line
# (src/inject.c is libhakios.dylib, src/inject_sb.c is libhakios.sb.dylib, src/inject_media.c is
# libhakios.media.dylib).
# What Sileo runs from /bin (see the package manager's prefix below): the system image's /bin, or the
# boot volume's bin, bound over the Darwin volume's /bin when that is the root (src/init.c, flash_root).
SILEO_BIN="chmod cp mkdir mv rm"
# (libhakios.tweaks is the tweak loader of the package manager's prefix, src/inject_tweaks.c: in
# SpringBoard the library above opens it, here it is named for the programs that have no library of
# ours -- Settings, where a tweak's own pane belongs. Add a program's name to have tweaks in it.)
INJECT_SET=${INJECT+x}
INJECT=${INJECT-"/redwood/lib/libhakios.dylib backboardd containermanagerd containermanagerd_system
/redwood/lib/libhakios.sb.dylib SpringBoard
/redwood/lib/libhakios.media.dylib mediaserverd
/redwood/lib/libhakios.app.dylib Sileo
/redwood/lib/libhakios.tweaks.dylib Preferences
/redwood/lib/libhakios.motion.dylib SystemCheck Compass
/redwood/lib/libhakios.at.dylib assistivetouchd${BT_INJECT:-}"}
if [ -z "$INJECT_SET" ] && is_munch; then
	INJECT="$INJECT
/redwood/lib/libhakios.notify.dylib *.app *.appex"
fi
if [ -z "$INJECT_SET" ] && [ -z "$FLASHBOOT" ]; then
	INJECT="$INJECT
/redwood/lib/libhakios.pb.dylib PosterBoard
/redwood/lib/libhakios.search.dylib searchd
/redwood/lib/libhakios.lsd.dylib lsd"
fi
if [ -z "$INJECT_SET" ] && [ "${APPLEID:-0}" = 1 ]; then
	INJECT="$INJECT
/redwood/lib/libhakios.anisette16.dylib akd
/redwood/lib/libhakios.keychain16.dylib akd accountsd appleaccountd AppStore appstored amsaccountsd amsengagementd storekitd itunesstored cdpd cloudd com.apple.sbd ProtectedCloudKeySyncing bird cloudphotod ckdiscretionaryd
/redwood/lib/libhakios.appleaccount16.dylib accountsd appleaccountd Preferences AAUIFollowUpExtension AppleIDSettings AppleAccountUIService AppleIDSetupUIService
/redwood/lib/libhakios.store16.dylib accountsd AppStore appstored amsaccountsd amsengagementd storekitd itunesstored
/redwood/lib/libhakios.compat16.dylib AppStore appstored amsaccountsd installd
/redwood/lib/libhakios.icloud16.dylib cdpd cloudd
/redwood/lib/libhakios.apns16.dylib apsd
/redwood/lib/libhakios.fairplay.dylib fairplayd.H2"
fi
# Ported from xiongnemo/hakios-alioth 687ed2d, 309861a and 803ca79 overlays/userland/build.sh.
if is_munch && [ -z "$FLASHBOOT" ] && [ -d "$DARWIN/rootfs/usr/lib" ]; then
	DARWIN_JOBS="$DARWIN_JOBS com.apple.apsd com.apple.FileProvider"
	if [ "${LIVEFS:-0}" = 1 ]; then
		DARWIN_JOBS="$DARWIN_JOBS com.apple.filesystems.userfsd com.apple.filesystems.userfs_helper com.apple.filesystems.livefileproviderd"
	fi
	if [ -z "$INJECT_SET" ]; then
		INJECT="$INJECT
/redwood/lib/libhakios.mad.dylib apsd eapolclient
/redwood/lib/libhakios.fpd.dylib fileproviderd"
		if [ "${LIVEFS:-0}" = 1 ]; then
			INJECT="$INJECT
/redwood/lib/libhakios.uvfs.dylib UVFSService"
		fi
	fi
fi
mkdir -p obj
rm -f obj/kit-files.list

USB_IPHONE=${USB_IPHONE:-0}
usb_serial_shell=$USB_IPHONE
if [ "$USB_IPHONE" = mux ]; then USB_IPHONE=1; fi
if [ "$USB_IPHONE" = 1 ]; then
	if [ -n "$FLASHBOOT" ] || [ ! -d "$DARWIN/rootfs/usr/lib" ] ||
	    [ ! -x "$DARWIN/rootfs/usr/libexec/lockdownd" ] ||
	    [ ! -x "$DARWIN/rootfs/usr/libexec/remotepairingdeviced" ] ||
	    [ ! -x "$DARWIN/rootfs/usr/libexec/afcd" ] ||
	    [ ! -x "$DARWIN/rootfs/usr/libexec/diagnosticd" ]; then
		echo "build.sh: USB_IPHONE=1 requires the Darwin RAM system with lockdownd, remotepairingdeviced, afcd and diagnosticd" >&2
		exit 1
	fi
	DARWIN_JOBS="$DARWIN_JOBS com.apple.mobile.lockdown com.apple.dt.remotepairingdeviced com.apple.afcd"
	case " $DARWIN_JOBS " in
	*com.apple.diagnosticd*) ;;
	*) DARWIN_JOBS="$DARWIN_JOBS com.apple.diagnosticd" ;;
	esac
	# launchd strips DYLD variables from job plists. init installs this per-program injection.
	INJECT="$INJECT
/redwood/lib/libhakios.usb-syslog.dylib diagnosticd"
fi
# lockdownd keeps the name Settings > General > About > Name sets: without it the name goes back to "iPhone" as the
# page closes. xiongnemo/hakios-alioth runs it in every image (devices/redmi-k40/overlays/userland/build.sh); here
# mkjobs.py keeps its socket on 127.0.0.1.
LOCKDOWN=0
if [ "$USB_IPHONE" != 1 ] && [ -z "$FLASHBOOT" ] && is_munch && [ -x "$DARWIN/rootfs/usr/libexec/lockdownd" ]; then
	DARWIN_JOBS="$DARWIN_JOBS com.apple.mobile.lockdown"
	LOCKDOWN=1
fi

if [ -z "$PREBUILT" ] && ! command -v ld64 >/dev/null; then PREBUILT=1; fi
# the prebuilt copies are signed already (and a kit has no ldid)
if [ -n "$PREBUILT" ]; then LDID=true; fi
if [ "${MUNCH_PASSCODE:-0}" = 1 ]; then
	if ! is_munch || [ -n "$FLASHBOOT" ] || [ -n "$PREBUILT" ] ||
	    [ ! -x "$DARWIN/rootfs/usr/libexec/keybagd" ] ||
	    [ ! -x "$DARWIN/rootfs/usr/libexec/profiled" ] ||
	    [ ! -x "$DARWIN/rootfs/usr/libexec/securityd" ]; then
		echo "build.sh: MUNCH_PASSCODE=1 needs a Munch RAM SDK build with stock 20F66 keybagd, profiled and securityd" >&2
		exit 1
	fi
	if ! awk '$1 == "/redwood/lib/libhakios.sb.dylib" {
		for (i = 2; i <= NF; i++) if ($i == "SpringBoard") found = 1
	} END { exit !found }' <<< "$INJECT"; then
		echo "build.sh: MUNCH_PASSCODE=1 needs the standard SpringBoard injection mapping" >&2
		exit 1
	fi
fi
if [ -z "${METAL+x}" ] && [ -z "$PREBUILT" ] && [ "$GL" = 1 ] && [ "$REST" = 1 ] &&
	grep -qx 'CONFIG_DEVICE="munch"' ../.config 2>/dev/null; then
	METAL=1
fi
MRUI_EXEC=
if is_munch && [ -z "$FLASHBOOT" ]; then
	MRUI_EXEC=" MediaRemoteUI"
fi
if [ "${METAL:-0}" = 1 ] && [ -z "$INJECT_SET" ]; then
	INJECT="$INJECT
/redwood/lib/libhakios.alioth-app.dylib *.app$MRUI_EXEC"
fi
if [ "$GL" = 1 ] && [ -z "$INJECT_SET" ]; then
	INJECT="$INJECT
/redwood/lib/libhakios.appgl-inject.dylib *.app *.appex"
fi
if [ -n "$PREBUILT" ]; then
	echo "build.sh: not compiling, using the programs in prebuilt/userland"
	for f in ../prebuilt/userland/*; do
		# keep a file that did not change (and its time stamp): system.apfs depends on stage0
		cmp -s "$f" "obj/$(basename "$f")" || cp "$f" obj/
	done
	cp obj/hello hello
else
	$CC $LD -o hello src/hello.c
	$CC -Ilibmini -c libmini/mini.c -o obj/mini.o
	$CC -c libmini/start.S -o obj/start.o
	for prog in init child stage0 var_store; do
		$CC -Ilibmini $LD -o obj/$prog.new src/$prog.c obj/mini.o obj/start.o
		# keep the old file (and its time stamp) when nothing changed: system.apfs depends on stage0
		cmp -s obj/$prog.new obj/$prog && rm obj/$prog.new || mv obj/$prog.new obj/$prog
	done
fi

if [ -z "$INJECT_SET" ] && is_munch; then
	INJECT="$INJECT
/redwood/lib/libhakios.ui.dylib *.app *.appex$MRUI_EXEC"
	if [ -n "$MRUI_EXEC" ]; then
		# MediaRemoteUI compatibility from xiongnemo/hakios-alioth 62a484f and abaad16, MIT.
		INJECT="$INJECT
/redwood/lib/libhakios.np.dylib SpringBoard"
	fi
fi

if [ "${WEATHER:-0}" = 1 ] && [ -z "$INJECT_SET" ]; then
	INJECT="$INJECT
/redwood/lib/libhakios.weather.dylib Weather WeatherWidget"
fi

# Native daemon and injection layout from JopangJovan/hackios-xnu-kernel-umi (MIT).
if [ "${MUNCH_COMMCENTER:-0}" = 1 ]; then
	commcenter=System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter
	commcenter_job=System/Library/LaunchDaemons/com.apple.CommCenter.plist
	commcenter_helpers=(MobileHelper RootHelper)
	if ! is_munch || [ -n "$FLASHBOOT" ] ||
	    [ "${TELEPHONY:-0}" = 1 ] || [ "${MUNCH_TEL_OLD:-0}" = 1 ] ||
	    [ ! -x "$DARWIN/rootfs/$commcenter" ] || [ ! -f "$DARWIN/rootfs/$commcenter_job" ]; then
		echo "build.sh: MUNCH_COMMCENTER=1 requires a Munch RAM SDK build with the stock 20F66 daemon and job, and TELEPHONY=0" >&2
		exit 1
	fi
	for helper in "${commcenter_helpers[@]}"; do
		if [ ! -x "$DARWIN/rootfs/$commcenter$helper" ] ||
		    [ ! -f "$DARWIN/rootfs/${commcenter_job%.plist}$helper.plist" ]; then
			echo "build.sh: MUNCH_COMMCENTER=1 requires the stock CommCenter$helper executable and job" >&2
			exit 1
		fi
	done
	python3 - "$DARWIN/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'PYTHON'
import plistlib
import sys
from pathlib import Path

version = Path(sys.argv[1])
if not version.is_file() or plistlib.loads(version.read_bytes()).get("ProductBuildVersion") != "20F66":
    raise SystemExit("build.sh: MUNCH_COMMCENTER=1 requires an iOS 16.5 (20F66) system extraction")
PYTHON
	SYSTEM=1
	INJECT="$INJECT
/redwood/lib/libhakios.munch-commcenter.dylib CommCenter"
	if [ "${GNSS:-0}" = 1 ]; then
		INJECT="$INJECT
/redwood/lib/libhakios.munch-locationd.dylib locationd"
	fi
fi

# The Settings and Control Center clients use the UMI data-control design (MIT).
if [ "${MUNCH_DATA:-0}" = 1 ]; then
	if { [ "${TELEPHONY:-0}" != 1 ] && [ "${MUNCH_COMMCENTER:-0}" != 1 ]; } ||
	    [ -n "$FLASHBOOT" ] || ! is_munch; then
		echo "build.sh: MUNCH_DATA=1 requires HAKIOS_DEVICE=munch, a telephony profile and a RAM SDK build" >&2
		exit 1
	fi
fi

MUNCH_CELL_CONTROLS=0
if { [ "${TELEPHONY:-0}" = 1 ] || [ "${MUNCH_COMMCENTER:-0}" = 1 ]; } &&
    [ -z "$FLASHBOOT" ] && is_munch; then
	MUNCH_CELL_CONTROLS=1
	if [ -z "$INJECT_SET" ] || [ "${MUNCH_COMMCENTER:-0}" = 1 ]; then
		INJECT="$INJECT
/redwood/lib/libhakios.munch-cell.dylib SpringBoard Preferences"
	fi
fi

if [ "${MUNCH_SMS:-0}" = 1 ]; then
	sms_job=com.apple.imagent
	if [ "${MUNCH_DATA:-0}" != 1 ] || { [ "${TELEPHONY:-0}" != 1 ] && [ "${MUNCH_COMMCENTER:-0}" != 1 ]; } || [ -n "$FLASHBOOT" ] ||
	    [ ! -f "$DARWIN/rootfs/System/Library/LaunchDaemons/$sms_job.plist" ] ||
	    [ ! -x "$DARWIN/rootfs/System/Library/PrivateFrameworks/IMCore.framework/imagent.app/imagent" ]; then
		echo "build.sh: MUNCH_SMS=1 requires MUNCH_DATA=1, a telephony profile, the SDK and the stock imagent job and executable" >&2
		exit 1
	fi
	if [[ " $DARWIN_JOBS " != *[[:space:]]com.apple.imagent[[:space:]]* ]]; then
		DARWIN_JOBS="$DARWIN_JOBS com.apple.imagent"
	fi
	if [ "${MUNCH_COMMCENTER:-0}" = 1 ]; then
		INJECT="$INJECT
/redwood/lib/libhakios.munch-sms.dylib imagent"
	elif [ -z "$INJECT_SET" ]; then
		INJECT="$INJECT
/redwood/lib/libhakios.sms.dylib imagent"
	fi
fi

if [ "${MUNCH_TEL_OLD:-0}" = 1 ] &&
    { [ "${TELEPHONY:-0}" != 1 ] || [ -n "$FLASHBOOT" ] || [ -n "$PREBUILT" ]; }; then
	echo "build.sh: MUNCH_TEL_OLD=1 requires TELEPHONY=1 and a RAM build from source" >&2
	exit 1
fi
STAGED_JOBS=()
if [ "${MUNCH_VOICE:-0}" = 1 ]; then
	voice_job=com.apple.telephonyutilities.callservicesd
	callservicesd=System/Library/PrivateFrameworks/TelephonyUtilities.framework/callservicesd
	if [ "${MUNCH_SMS:-0}" != 1 ] ||
	    { [ "${TELEPHONY:-0}" != 1 ] && [ "${MUNCH_COMMCENTER:-0}" != 1 ]; } || [ -n "$FLASHBOOT" ] ||
	    [ ! -f "$DARWIN/rootfs/System/Library/LaunchDaemons/$voice_job.plist" ] ||
	    { [ ! -x "$DARWIN/rootfs/$callservicesd" ] && [ ! -s "$DARWIN/rootfs.dmg" ]; } ||
	    [ ! -s "$DARWIN/system.manifest" ] || [ ! -s "$CACHE/dyld_shared_cache_arm64" ]; then
		echo "build.sh: MUNCH_VOICE=1 requires MUNCH_SMS=1, a telephony SDK profile and the stock callservicesd job, system image inputs and binary or rootfs.dmg" >&2
		exit 1
	fi
	# Stage the original signed binary at its stock path. The thinned
	# extraction may omit it because of its framework executable size limit.
	if [ ! -x "$DARWIN/rootfs/$callservicesd" ]; then
		mkdir -p "obj/munch-voice/${callservicesd%/*}"
		if ! 7z x -so "$DARWIN/rootfs.dmg" "$callservicesd" > "obj/munch-voice/$callservicesd" ||
		    [ ! -s "obj/munch-voice/$callservicesd" ]; then
			rm -f "obj/munch-voice/$callservicesd"
			echo "build.sh: could not extract $callservicesd from $DARWIN/rootfs.dmg" >&2
			exit 1
		fi
		chmod 0755 "obj/munch-voice/$callservicesd"
		STAGED_JOBS=(--staged-root obj/munch-voice)
	fi
	if [[ " $DARWIN_JOBS " != *[[:space:]]com.apple.telephonyutilities.callservicesd[[:space:]]* ]]; then
		DARWIN_JOBS="$DARWIN_JOBS com.apple.telephonyutilities.callservicesd"
	fi
	if [ -z "$INJECT_SET" ] || [ "${MUNCH_COMMCENTER:-0}" = 1 ]; then
		INJECT="$INJECT
/redwood/lib/libhakios.munch-phone.dylib MobilePhone"
	fi
fi

# --- the small image ------------------------------------------------------------------------------
rm -rf root
mkdir -p root/sbin root/bin root/etc root/share root/LaunchDaemons
if [ "${MUNCH_COMMCENTER:-0}" = 1 ]; then
	mkdir -p root/lib
	$DYN -target arm64-apple-ios16.5 -Wall -Wextra -Werror -dynamiclib -fobjc-arc \
	    -I../xnu/files/bsd -framework CoreFoundation -framework Foundation -framework CoreTelephony -framework IOKit \
	    -install_name /redwood/lib/libhakios.munch-commcenter.dylib \
	    src/munch_commcenter_boot.c src/munch_commcenter_state.m src/munch_commcenter_dsds.c src/munch_commcenter_labels.c \
	    src/munch_commcenter_trace.m \
	    src/munch_commcenter_actrace.c \
	    src/munch_commcenter_ticket.c \
	    -lMobileGestalt \
	    -o root/lib/libhakios.munch-commcenter.dylib
	if [ "${GNSS:-0}" = 1 ]; then
		$DYN -target arm64-apple-ios16.5 -Wall -Wextra -Werror -dynamiclib -fobjc-arc \
		    -install_name /redwood/lib/libhakios.munch-locationd.dylib \
		    -o root/lib/libhakios.munch-locationd.dylib src/munch_locationd.m src/munch_locationd_mescal.c
	fi
	$DYN -target arm64-apple-ios16.5 -Wall -Wextra -Werror \
	    -o root/bin/munch_abm_log src/munch_abm_log.c
	"${LDID:-ldid}" -S root/bin/munch_abm_log
	printf '1\n' > root/etc/munch-commcenter
fi
if [ "$MUNCH_CELL_CONTROLS" = 1 ]; then
	mkdir -p root/lib
	$DYN -dynamiclib -fobjc-arc -framework UIKit -framework Foundation \
	    -install_name /redwood/lib/libhakios.munch-cell.dylib -o root/lib/libhakios.munch-cell.dylib src/munch_cell_settings.m
fi
if [ "${MUNCH_VOICE:-0}" = 1 ]; then
	mkdir -p root/lib
	$DYN -dynamiclib -fobjc-arc -framework UIKit -framework Foundation \
	    -install_name /redwood/lib/libhakios.munch-phone.dylib -o root/lib/libhakios.munch-phone.dylib src/munch_voice_phone.m
	$DYN -dynamiclib -fobjc-arc -framework UIKit -framework Foundation -I../xnu/files/bsd/sys \
	    -install_name /redwood/lib/libhakios.call-route.dylib -o root/lib/libhakios.call-route.dylib src/inject_call_route.m
	"${LDID:-ldid}" -S root/lib/libhakios.call-route.dylib
	if [ -z "$INJECT_SET" ]; then
		INJECT="$INJECT
/redwood/lib/libhakios.call-route.dylib InCallService"
	fi
	if [ "${MUNCH_COMMCENTER:-0}" = 1 ]; then
		$DYN -target arm64-apple-ios16.5 -Wall -Wextra -Werror -fobjc-arc -framework Foundation -framework CallKit -framework Security \
		    -Wl,-sectcreate,__TEXT,__info_plist,src/hk_telephony.voice-info.plist -o root/bin/munch_voice src/munch_voice.m
		"${LDID:-ldid}" -Icom.apple.coretelephony -Ssrc/munch_voice.entitlements root/bin/munch_voice
		amr=obj/amr-arm64
		if [ -f "$amr/lib/libopencore-amrnb.a" ] && [ -f "$amr/lib/libopencore-amrwb.a" ] &&
		    [ -f "$amr/lib/libvo-amrwbenc.a" ]; then
			$DYN -Os -Wl,-dead_strip -Wl,-x -I"$amr/include" -o root/bin/volte_rtp src/volte_rtp.c \
			    "$amr/lib/libopencore-amrnb.a" "$amr/lib/libopencore-amrwb.a" "$amr/lib/libvo-amrwbenc.a" -lc++ -lpthread
		fi
	fi
	if [ -n "${MUNCH_VOICE_CAL_DIR:-}" ]; then
		mkdir -p root/fw
		for table in cvs-static cvp-device cvp-static cvp-dynamic columns-7 columns-8 columns-9; do
			test -s "$MUNCH_VOICE_CAL_DIR/$table.bin" || { echo "build.sh: missing Munch voice table $table" >&2; exit 1; }
			install -m 0600 "$MUNCH_VOICE_CAL_DIR/$table.bin" "root/fw/munch-voice-$table.bin"
		done
	fi
fi
if [ "${MUNCH_SMS:-0}" = 1 ]; then
	mkdir -p root/lib
	if [ "${MUNCH_COMMCENTER:-0}" = 1 ]; then
		$DYN -target arm64-apple-ios16.5 -Wall -Wextra -Werror -dynamiclib -fobjc-arc -I../xnu/files/bsd \
		    -framework Foundation -framework CoreTelephony \
		    -install_name /redwood/lib/libhakios.munch-sms.dylib -o root/lib/libhakios.munch-sms.dylib src/munch_commcenter_sms.m
	else
		$DYN -dynamiclib -fobjc-arc -framework Foundation -framework CoreTelephony \
		    -install_name /redwood/lib/libhakios.sms.dylib -o root/lib/libhakios.sms.dylib src/inject_sms.m
	fi
fi
if [ "$usb_serial_shell" = 1 ] || [ "${KIT_USB_TOOLS:-0}" = 1 ]; then
	$DYN -o obj/usbsh src/usbsh.c
fi
if [ "$USB_IPHONE" = 1 ] || [ "${KIT_USB_TOOLS:-0}" = 1 ]; then
	$DYN -iwithsysroot /usr/include/libxml2 -lxml2 -o obj/usbmux src/usbmux.c src/usb_plist.c
	$DYN -dynamiclib -framework CoreFoundation -lMobileGestalt -install_name /redwood/lib/libhakios.usbid.dylib \
	    -o obj/libhakios.usbid.dylib src/usb_lockdown_id.c
	$DYN -dynamiclib -fblocks -I../drivers/core -llockdown -framework CoreFoundation \
	    -install_name /redwood/lib/libhakios.usb-syslog.dylib -o obj/libhakios.usb-syslog.dylib \
	    src/usb-syslog.c src/syslog-kmsg.c
	"${LDID:-ldid}" -S obj/libhakios.usb-syslog.dylib
fi
if [ "$USB_IPHONE" = 1 ]; then
	mkdir -p root/lib
	cp obj/usbmux root/bin/
	cp obj/libhakios.usbid.dylib obj/libhakios.usb-syslog.dylib root/lib/
	install -m 0644 com.hakios.usbmux.plist root/LaunchDaemons/
	if [ "$usb_serial_shell" = 1 ]; then
		cp obj/usbsh root/bin/
		install -m 0644 com.hakios.usbsh.plist root/LaunchDaemons/
	fi
	python3 mkusb-udid.py ../fw-usb/udid root/fw/usb-udid
fi
# APPLEID=1: Apple ID, iCloud and App Store sign-in without a Secure Enclave (src/appleid/: buhuo666/xiaomi-pad5-nabu-ipad-os's
# common mainline, MIT), with the on-device anisette service src/munch_anisetted.mm (nx789j-hakios-ios26's redwood_anisetted,
# MPL-2.0) over apple-auth and mbedTLS (tools/mk-appleid-deps.sh). The service's FairPlay endpoints and decrypt worker are
# built in by default (MUNCH_FAIRPLAY=1; MUNCH_FAIRPLAY=0 leaves them out). The fairplayd stand-in is always built here,
# and sapd is staged when SAPD_DIR (or $HOME/hakios-build/sapd) holds it.
if [ "${APPLEID:-0}" = 1 ]; then
	if [ -z "${SAPD_DIR+set}" ] && [ -x "$HOME/hakios-build/sapd/sapd-ios" ] && [ -d "$HOME/hakios-build/sapd/sap-cache/apple-assets-v2" ]; then
		SAPD_DIR="$HOME/hakios-build/sapd"
	fi
	AID=${APPLEID_DEPS:-../xnu-deps/build/appleid}
	[ -f "$AID/prefix/lib/libapple_auth.a" ] || { echo "build.sh: APPLEID=1 needs $AID (tools/mk-appleid-deps.sh)" >&2; exit 1; }
	mkdir -p root/lib root/sbin root/share/appleid
	for hook in akd16:anisette16 appleaccount16:appleaccount16 keychain16:keychain16 store16:store16 icloud16:icloud16 \
	    apns16:apns16 compat16:compat16; do
		$DYN -miphoneos-version-min=16.0 -fobjc-arc -dynamiclib -framework Foundation -framework Security -lobjc -lMobileGestalt \
		    -Isrc/appleid -install_name "/redwood/lib/libhakios.${hook#*:}.dylib" \
		    -o "obj/libhakios.${hook#*:}.dylib" "src/appleid/munch_${hook%%:*}.m"
		cp "obj/libhakios.${hook#*:}.dylib" root/lib/
	done
	$DYN -miphoneos-version-min=16.0 -fblocks -dynamiclib -framework CoreFoundation -framework IOKit -lobjc -Wl,-undefined,dynamic_lookup \
	    -install_name /redwood/lib/libhakios.fairplay.dylib -o obj/libhakios.fairplay.dylib src/appleid/inject_fairplay.c
	cp obj/libhakios.fairplay.dylib root/lib/
	$DYN -miphoneos-version-min=16.0 -fobjc-arc -framework Foundation -lobjc -o obj/munch_anisetted_launch src/appleid/munch_anisetted_launch.m
	xnu-clang++ -arch arm64 -isysroot "${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk" -miphoneos-version-min=16.0 -std=c++20 -fobjc-arc -O2 \
	    -DMUNCH_FAIRPLAY="${MUNCH_FAIRPLAY:-1}" \
	    -I"$AID/prefix/include" -I"$AID/apple-auth/include" -I"$AID/apple-auth/src" -o obj/munch_anisetted src/munch_anisetted.mm \
	    "$AID/apple-auth/src/store/core.cpp" "$AID/prefix/lib/libapple_auth.a" "$AID/prefix/lib/libmbedtls.a" \
	    "$AID/prefix/lib/libmbedx509.a" "$AID/prefix/lib/libmbedcrypto.a" -framework Foundation -framework Security -framework CoreFoundation
	"${LDID:-ldid}" -S obj/munch_anisetted
	install -m 0755 obj/munch_anisetted obj/munch_anisetted_launch root/sbin/
	install -m 0644 org.munch.anisetted.plist root/LaunchDaemons/
	if [ -n "${SAPD_DIR:-}" ] && [ -x "$SAPD_DIR/sapd-ios" ] && [ -d "$SAPD_DIR/sap-cache/apple-assets-v2" ]; then
		install -m 0644 org.munch.sapd.plist root/LaunchDaemons/
	fi
	cp src/appleid/LICENSE.nabu "$AID/apple-auth/LICENSE" root/share/appleid/ 2>/dev/null || true
fi
if [ "${MUNCH_PASSCODE:-0}" = 1 ]; then
	mkdir -p root/lib
	$DYN -miphoneos-version-min=16.5 -Wall -Wextra -Werror -framework IOKit -o root/bin/munch_keybag_boot src/munch_keybag_boot.c
	$DYN -miphoneos-version-min=16.5 -Wall -Wextra -Werror -fblocks -dynamiclib -framework CoreFoundation -lobjc \
	    -install_name /redwood/lib/libhakios.munch-passcode.dylib \
	    -o root/lib/libhakios.munch-passcode.dylib src/munch_passcode_relock.c
fi
if is_munch && [ -z "$FLASHBOOT" ] && [ -d "$DARWIN/rootfs/usr/lib" ]; then
	$DYN -o obj/logsave src/logsave.c -lz
	install -m 0755 obj/logsave root/bin/
	install -m 0644 com.hakios.logsave.plist root/LaunchDaemons/
	mkdir -p root/lib
	for hook in mad fpd uvfs; do
		$DYN -dynamiclib -framework Foundation -install_name "/redwood/lib/libhakios.$hook.dylib" \
		    -o "root/lib/libhakios.$hook.dylib" "src/inject_$hook.m"
	done
	$DYN -fobjc-arc -framework Foundation -I../xnu/files/bsd/sys -o root/bin/corenfc_server src/corenfc_server.m src/ndef.c
	"${LDID:-ldid}" -Ssrc/corenfc_server.entitlements root/bin/corenfc_server
	$DYN -fobjc-arc -framework Foundation -framework CoreNFC -sectcreate __TEXT __info_plist src/corenfc_probe-Info.plist \
	    -o root/bin/corenfc_probe src/corenfc_probe.m
	"${LDID:-ldid}" -Ssrc/corenfc_probe.entitlements root/bin/corenfc_probe
	install -m 0644 com.hakios.corenfc.plist root/LaunchDaemons/
	for tool in livefs_probe livefs_auto livefs_mounter; do
		$DYN -fobjc-arc -framework Foundation -o "root/bin/$tool" "src/$tool.m"
		"${LDID:-ldid}" "-Ssrc/$tool.entitlements" "root/bin/$tool"
	done
	$DYN -o obj/usbmount src/usbmount.c
	cp obj/usbmount root/bin/
	install -m 0644 com.hakios.usbmount.plist root/LaunchDaemons/
fi
cp obj/init root/sbin/init
cp obj/child root/bin/child
# The data volume into the flash and back (src/var_store.c), and the job that saves it when a run
# ends: the program and its job together, away from the Darwin job list below, which several working
# copies are editing at once.
[ -f obj/var_store ] && cp obj/var_store root/bin/
install -m 0644 com.hakios.varstore.plist root/LaunchDaemons/
echo "Darwin on hakios: image built $(date '+%Y-%m-%d %H:%M')" > root/etc/motd
# 300000 bytes, byte i = (i*31 + (i>>8)) & 0xff; init verifies it through read() and mmap()
python3 -c "import sys; sys.stdout.buffer.write(bytes((i*31 + (i>>8)) & 0xff for i in range(300000)))" > root/share/pattern.bin
# EXTRA_SHARE: whole directories of data for a one-off diagnostic, each under its own name. Here and
# not in root/bin, because what goes in is not a program: a generated test suite is modules and the
# bytes they read, and the job list runs it by its own run.sh. -L so that a directory assembled out
# of symbolic links arrives as files, since the image is made from this tree and not from the links'
# targets.
for d in $EXTRA_SHARE; do
	[ -d "$d" ] || { echo "build.sh: EXTRA_SHARE: $d is not a directory"; exit 1; }
	cp -rL "$d" root/share/
done
# Metal's compiled shader stages from an earlier boot (tools/metal-cache-seed.sh puts them in
# userland/hakios-metal-cache): the window server reads them from /redwood/share/hakios-metal-cache
# (HakiosMetalCA.m: HM_CACHE_SEED) instead of compiling CoreAnimation's shaders during the first minute
# of the boot. Stages compiled by another build of the compiler are filed under other names and simply
# not found, so a stale seed costs room and nothing else.
rm -rf root/share/hakios-metal-cache
if [ -d hakios-metal-cache ] && [ -n "$(ls hakios-metal-cache 2>/dev/null)" ]; then
	cp -r hakios-metal-cache root/share/
	echo "build.sh: $(ls hakios-metal-cache | wc -l | tr -d ' ') compiled Metal stages seeded into /redwood/share/hakios-metal-cache"
fi
if [ -d $DARWIN/rootfs/usr/lib ]; then
	if [ -z "$PREBUILT" ]; then
		# ordinary dynamically linked programs of our own, built against the Darwin SDK
		$DYN -o obj/hello_dyn src/hello_dyn.c
		$DYN -framework CoreFoundation -o obj/svc_test src/svc_test.c
		$DYN -Wno-four-char-constants -framework CoreFoundation -framework IOSurface -o obj/surf_test src/surf_test.c
		$DYN -o obj/rwtouch src/rwtouch.c
		$DYN -framework CoreFoundation -framework AudioToolbox -framework AVFoundation -lobjc -o obj/sound_test src/sound_test.c
		$DYN -framework CoreFoundation -lMobileGestalt -o obj/mg_test src/mg_test.c
		$DYN -framework CoreFoundation -framework AVFoundation -lobjc -o obj/torch_test src/torch_test.c
		$DYN -O2 -o obj/camera_test src/camera_test.c src/camera_isp.c
		$DYN -fobjc-arc -framework Foundation -framework AVFoundation -o obj/camera_avtest src/camera_avtest.m
		# (the microphone as an application records: allowed to, by an entitlement, if ldid is there)
		$DYN -framework CoreFoundation -framework AVFoundation -lobjc -o obj/record_test src/record_test.c &&
			{ ${LDID:-ldid} -Ssrc/record_test.entitlements obj/record_test 2>/dev/null ||
			  echo "build.sh: no ldid: record_test is unsigned, and the system may not let it record"; }
		$DYN -o obj/cpu_test src/cpu_test.c
		# which processes take the processors, every few seconds (src/cputop.c; rc.jobs.cputop)
		$DYN -o obj/cputop src/cputop.c
		$DYN -Wall -o obj/psample src/psample.c
		$DYN -framework CoreFoundation -framework IOSurface -o obj/cow_test src/cow_test.c
		$DYN -framework CoreFoundation -framework CoreGraphics -framework IOSurface -o obj/cg_test src/cg_test.c
		if grep -qx 'CONFIG_DEVICE="munch"' ../.config 2>/dev/null; then
			# The host payload tool still uses the standalone LaunchServices installer.
			$DYN -fobjc-arc -framework Foundation -o obj/munch_ipa_install src/munch_ipa_install.m
			$DYN -fobjc-arc -framework Foundation -framework MobileCoreServices -lz \
				-sectcreate __TEXT __info_plist src/ipainstall-Info.plist \
				-o obj/ipainstall src/ipainstall.m src/adhoc_sign.c
			"${LDID:-ldid}" -Ssrc/ipainstall.entitlements obj/ipainstall
			$DYN -fobjc-arc -framework Foundation -framework UIKit -framework UniformTypeIdentifiers \
				-o obj/IPAInstaller src/installer/main.m
			install -m 0755 obj/ipainstall root/bin/
			install -m 0644 com.hakios.apps.plist root/LaunchDaemons/
		fi
		# what Darwin here believes about Metal, and what CoreImage does without it (src/metal_test.m);
		# OpenGLES for the CIContext made over an EAGLContext, which is deprecated and the point
		$DYN -fobjc-arc -Wno-deprecated-declarations -framework Foundation -framework CoreGraphics \
			-framework CoreImage -framework IOKit -framework Metal -framework OpenGLES \
			-lMobileGestalt -o obj/metal_test src/metal_test.m
		# what CoreAnimation and UIKit believe the screen's frame rate is (src/fps_info.m)
		$DYN -fobjc-arc -framework Foundation -framework QuartzCore -o obj/fps_info src/fps_info.m
		$DYN -o obj/shm_test src/shm_test.c
		$DYN -o obj/apfs_mmap_test src/apfs_mmap_test.c
		$DYN -o obj/vol_ls src/vol_ls.c
		# mode, owner, flags and extended ACL of paths: the system containers' (src/aclinfo.c, alioth d950f00)
		$DYN -o obj/aclinfo src/aclinfo.c
		$DYN -framework CoreFoundation -framework CoreGraphics -framework ImageIO -o obj/snap_test src/snap_test.c
		$DYN -framework CoreFoundation -framework CoreGraphics -framework CoreText -o obj/font_test src/font_test.c
		$DYN -fobjc-arc -framework Foundation -framework SystemConfiguration -o obj/net_test src/net_test.m
		# (with an entitlement for "battery_test open URL", if ldid is there: src/battery_test.c)
		$DYN -framework CoreFoundation -framework IOKit -lsqlite3 -o obj/battery_test src/battery_test.c &&
			{ ${LDID:-ldid} -Ssrc/battery_test.entitlements obj/battery_test 2>/dev/null ||
			  echo "build.sh: no ldid: battery_test is unsigned, and SpringBoard will not open URLs for it"; }
		# (the keychain answers only a program that has a keychain access group: signed with one, if ldid is there)
		$DYN -framework CoreFoundation -framework Security -o obj/keychain_test src/keychain_test.c &&
			{ ${LDID:-ldid} -Ssrc/keychain_test.entitlements obj/keychain_test 2>/dev/null ||
			  echo "build.sh: no ldid: keychain_test is unsigned, and the keychain will refuse it (-34018)"; }
		# (and wifid's way of keeping a network's password, by wifid's name: src/wifipw_test.c)
		$DYN -framework CoreFoundation -framework Security -o obj/wifipw_test src/wifipw_test.c &&
			{ ${LDID:-ldid} -Ssrc/wifipw_test.entitlements obj/wifipw_test 2>/dev/null ||
			  echo "build.sh: no ldid: wifipw_test is unsigned, and the keychain will refuse it (-34018)"; }
		# our library for inside stock Darwin programs (the jobs in INJECT are started with it)
		$DYN -dynamiclib -install_name /redwood/lib/libhakios.dylib -framework CoreFoundation -framework IOKit -lobjc \
			-o obj/libhakios.dylib src/inject.c
		$DYN -dynamiclib -install_name /redwood/lib/libhakios.sb.dylib -framework CoreFoundation -framework CoreGraphics -framework IOKit -framework IOSurface -lobjc \
			-o obj/libhakios.sb.dylib src/inject_sb.c
		# ... the tweak loader of the package manager's prefix (src/inject_tweaks.c): it goes into a
		# program either as the one library the kernel inserts or opened by a library of ours
		$DYN -dynamiclib -install_name /redwood/lib/libhakios.tweaks.dylib -framework CoreFoundation -lobjc \
			-o obj/libhakios.tweaks.dylib src/inject_tweaks.c src/inject_prefs.c
		if [ "${METAL:-0}" = 1 ]; then
			MM=../xnu-deps/build/mesa-metal/out
			[ -s "$MM/libhakios.air.dylib" ] &&
				[ "$(cat "$MM/built-from" 2>/dev/null)" = "$(bash ../tools/mk-mesa-metal.sh --stamp)" ] ||
				bash ../tools/mk-mesa-metal.sh
			cp "$MM/libhakios.air.dylib" obj/
			$DYN -dynamiclib -install_name /redwood/lib/libhakios.metal.dylib -framework Foundation \
				-framework IOKit -framework Metal -lobjc -Wno-deprecated-declarations -o obj/libhakios.metal.dylib \
				src/alioth_metal.m src/alioth_drawable.m src/alioth_mps.m
			# Ported from xiongnemo/hakios-alioth 830e03c overlays/userland/build.sh.
			$DYN -fobjc-arc -framework Foundation -framework QuartzCore -framework CoreGraphics -framework Metal \
			    -framework IOSurface -framework ImageIO -framework IOKit -o obj/ca_metal_probe src/ca_metal_probe.m
			$DYN -dynamiclib -install_name /redwood/lib/libhakios.alioth-app.dylib -lobjc \
				-o obj/libhakios.alioth-app.dylib src/inject_alioth_metal.c
			# (2026-12-13, ported from xiongnemo/hakios-alioth 678f84d) the Metal plug-in AliothMetal.bundle's executable
			# (src/alioth_metal_plugin.m): the small class Metal's own discovery loads in every process that asks for a
			# device once the kernel names it (boot-arg metal_plugin=1); it decides per process (src/metal_allow.h) and
			# hands Metal this driver's AliothMetalDevice, or nothing. A bundle (MH_BUNDLE), no ARC as the driver; ad hoc
			# signed when ldid is here, without entitlements. The root takes it into lib/AliothMetal.bundle below.
			$DYN -bundle -framework Foundation -framework IOKit -framework Metal -lobjc -o obj/AliothMetal \
				src/alioth_metal_plugin.m
			# (what discovery needs of it: the class, a subclass of Metal's _MTLDevice; no +load of its own)
			plugin_nm=$(llvm-nm obj/AliothMetal 2> /dev/null || true)
			if [ -n "$plugin_nm" ]; then
				grep -q '_OBJC_CLASS_\$_AliothMetalPlugin$' <<< "$plugin_nm" &&
					grep -q ' U _OBJC_CLASS_\$__MTLDevice$' <<< "$plugin_nm" ||
					{ echo "build.sh: obj/AliothMetal has no AliothMetalPlugin, or it is not a _MTLDevice" >&2; exit 1; }
				echo "build.sh: the Metal plug-in AliothMetal: class AliothMetalPlugin, a subclass of _MTLDevice"
			fi
			{ ${LDID:-ldid} -S obj/AliothMetal 2>/dev/null && echo "build.sh: the Metal plug-in AliothMetal, ad hoc signed"; } ||
			  echo "build.sh: no ldid: the Metal plug-in AliothMetal is unsigned"
		fi
		if is_munch; then
			$DYN -dynamiclib -install_name /redwood/lib/libhakios.ui.dylib -framework CoreFoundation \
				-framework IOSurface -lobjc -o obj/libhakios.ui.dylib src/inject_ui.c
			if [ -z "$FLASHBOOT" ]; then
				$DYN -dynamiclib -fobjc-arc -framework Foundation -framework UIKit -framework QuartzCore \
					-framework CoreGraphics -install_name /redwood/lib/libhakios.np.dylib \
					-o obj/libhakios.np.dylib src/inject_np.m
			fi
		fi
		# ... and inside an application, to say what killed it (src/inject_app.c)
		$DYN -dynamiclib -install_name /redwood/lib/libhakios.app.dylib -lobjc \
			-o obj/libhakios.app.dylib src/inject_app.c
		# ... and the sensors for applications: the compass and CoreMotion from the sensor DSP (src/inject_motion.c,
		# from xiongnemo/hakios-alioth's inject_ui.c)
		$DYN -O2 -dynamiclib -install_name /redwood/lib/libhakios.motion.dylib -lobjc \
			-o obj/libhakios.motion.dylib src/inject_motion.c
		# The notification hooks from Alioth's UI injector and AssistiveTouch's Home fallback.
		$DYN -fblocks -dynamiclib -install_name /redwood/lib/libhakios.notify.dylib -lobjc \
			-o obj/libhakios.notify.dylib src/inject_notify.c
		$DYN -dynamiclib -install_name /redwood/lib/libhakios.at.dylib -lobjc \
			-o obj/libhakios.at.dylib src/inject_at.c
		if [ -z "$FLASHBOOT" ]; then
			$DYN -dynamiclib -fobjc-arc -framework Foundation -install_name /redwood/lib/libhakios.pb.dylib \
				-o obj/libhakios.pb.dylib src/inject_pb.m
			# Ported from xiongnemo/hakios-alioth 367a1f6 (devices/redmi-k40/overlays/userland/build.sh), MIT.
			# The Spotlight init hook releases its receiver on failure, so build it without ARC.
			$DYN -dynamiclib -framework Foundation -install_name /redwood/lib/libhakios.search.dylib \
				-o obj/libhakios.search.dylib src/inject_search.m
			# Ported from xiongnemo/hakios-alioth b651072: identifiers for vendor -- the clipboard of every app --
			# no longer wait for ever on mobileactivationd's activation record (src/inject_lsd.m; lsd_hrn=0: as before)
			$DYN -dynamiclib -framework Foundation -install_name /redwood/lib/libhakios.lsd.dylib \
				-o obj/libhakios.lsd.dylib src/inject_lsd.m
		fi
		# ... and Bluetooth inside bluetoothd and BlueTool (src/munch_bluetooth.c)
		$DYN -fblocks -dynamiclib -install_name /redwood/lib/libhakios.bt.dylib -framework CoreFoundation -framework IOKit \
			-o obj/libhakios.bt.dylib src/munch_bluetooth.c
		$DYN -O2 -dynamiclib -install_name /redwood/lib/libhakios.media.dylib -framework CoreFoundation -framework CoreMedia \
			-framework CoreVideo -framework IOSurface -lobjc \
			-o obj/libhakios.media.dylib src/inject_media.c src/camera_device.c src/camera_isp.c
		# the output device of the audio server: a plug-in for CoreAudio's HAL
		$DYN -bundle -framework CoreFoundation -o obj/HakiosAudio src/audio_plugin.c
		# the plug-in Metal loads when the kernel names it (metal_driver=hakios with nonzero metal)
		# (src/HakiosMetal.m, src/hakios_metallib.c; tools/metal-plugin-test.sh tries the same objects on a Mac)
		# With hakios-metal (hakios-metal/ in this tree, `make ios` in it; or one beside this tree, or at HAKIOS_METAL=): buffers in
		# the GPU's memory, command buffers, and blits done by the GPU when the kernel has one (gpu=1). Without it, the plug-in as before.
		# (out/ios/ since hakios-metal took vcvkk's history; out/darwin/ is where the older trees built it)
		HM=${HAKIOS_METAL:-}
		if [ -z "$HM" ]; then
			HM=../hakios-metal
			[ -f $HM/out/ios/libhakios-metal.a ] || [ ! -f ../../hakios-metal/out/ios/libhakios-metal.a ] || HM=../../hakios-metal
		fi
		METAL_GPU=
		for HM_OUT in $HM/out/ios $HM/out/darwin; do
			if [ -f $HM_OUT/libhakios-metal.a ]; then
				METAL_GPU="-DHAKIOS_METAL_GPU -I$HM/include $HM_OUT/libhakios-metal.a -lc++ -framework IOKit -framework IOSurface"
				# built with its compiler (make ios MESA=1): Mesa's archives of our iOS build too, as hakios-metal's
				# tools/compiler.mk lists them (HAKIOS_METAL_IOS_MESA_LIBS)
				if nm -g $HM_OUT/libhakios-metal.a 2>/dev/null | grep -q " U _air_"; then
					MB=../xnu-deps/build/mesa/build-softpipe-freedreno
					for a in src/compiler/air/libair.a src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/isa/libir3encode.a \
					    src/freedreno/isa/libir3decode.a src/compiler/isaspec/libisaspec.a src/compiler/nir/libnir.a \
					    src/compiler/libcompiler.a src/freedreno/fdl/libfreedreno_layout.a \
					    src/freedreno/common/libfreedreno_common.a src/util/libmesa_util.a src/util/libmesa_util_sse41.a \
					    src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a; do
						METAL_GPU="$METAL_GPU $MB/$a"
					done
					METAL_GPU="$METAL_GPU -lz -lm"
					echo "build.sh: ... with its compiler (Mesa's archives from $MB)"
				fi
				echo "build.sh: HakiosMetal with hakios-metal ($HM_OUT)"
				break
			fi
		done
		# the plug-in itself is hakios-metal's now (plugin/, where it is tested); the copy in src/ is for a tree without it
		METAL_SRC=src
		if [ -f $HM/plugin/HakiosMetal.m ]; then
			METAL_SRC=$HM/plugin
			echo "build.sh: HakiosMetal from $HM/plugin"
		fi
		if [ "${METAL_PLUGIN:-}" = ca ]; then
			# METAL_PLUGIN=ca: the plug-in that serves CoreAnimation's window server (src/HakiosMetalCA.m, vcvkk's with
			# this tree's shader choice), over hakios-metal built with its compiler (make ios MESA=1); the window server
			# also wants QuartzCore's default.metallib (tools/ca-metallib.py, EXTRA_SHARE=, boot-arg ca_metallib=)
			echo "build.sh: HakiosMetal for CoreAnimation (src/HakiosMetalCA.m)"
			# M2V=1: with UniXNU's Metal on Vulkan inside, the device boot-arg metal_m2v=1 gives the window server
			# without M2V the bridge's weak imports stay undefined (HakiosMetalCA.m checks them before use)
			M2V_OBJS="-Wl,-U,_native_bridge_metal_open -Wl,-U,_native_bridge_metal_first_problem -Wl,-U,_native_bridge_metal_status"
			M2V_OBJS="$M2V_OBJS -Wl,-U,_native_bridge_metal_formats -Wl,-U,_native_bridge_metal_variant_hook"
			if [ -n "${M2V:-}" ] && [ -f ../xnu-deps/build/m2v/out/frontend.o ]; then
				M2V_OBJS="../xnu-deps/build/m2v/out/frontend.o ../xnu-deps/build/m2v/out/libadreno_metal_bridge.a -framework CoreFoundation -lc++ -Wl,-dead_strip"
				echo "build.sh: with UniXNU's Metal on Vulkan (metal_m2v=1)"
			fi
			$DYN -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lobjc \
				-I$HM/include -o obj/HakiosMetal src/HakiosMetalCA.m $METAL_GPU $M2V_OBJS
		else
		$DYN -bundle -framework Foundation -framework Metal -lobjc -I$METAL_SRC -o obj/HakiosMetal $METAL_SRC/HakiosMetal.m \
			$METAL_SRC/hakios_metallib.c $METAL_GPU
		fi
		if [ -n "$GL" ]; then
			# the OpenGL ES library, and the table of functions that hands CoreAnimation's calls to it
			# (Mesa says beside the library what it was built from: one from other patches is built again)
			M=../xnu-deps/build/mesa/out
			[ -s "$M/libOSMesa.8.dylib" ] && [ -s "$M/gl.xml" ] && [ -s "$M/exported-gl.txt" ] &&
				[ -s "$M/built-from" ] && [ "$(cat "$M/built-from")" = "$(bash ../tools/mk-mesa.sh --stamp)" ] ||
				../tools/mk-mesa.sh
			python3 ./mkeagl_full.py src/eagl_slots.txt $M/gl.xml $M/exported-gl.txt src/eagl.c > obj/eagl_gen.h
			$DYN -dynamiclib -install_name /redwood/lib/libhakios.gl.dylib -Iobj -framework CoreFoundation \
				-framework IOKit -framework IOSurface -lobjc $M/libOSMesa.8.dylib -o obj/libhakios.gl.dylib \
				src/eagl.c src/gl_osmesa.c src/ca_probe.c
			if [ "$GL" = 1 ]; then
				./mkeagl.py src/eagl_slots.txt $M/gl.xml $M/exported-gl.txt src/eagl_app.c --app-table > obj/eagl_app_gen.h
				$DYN -dynamiclib -install_name /redwood/lib/libhakios.appgl.dylib -Iobj -framework CoreFoundation \
					-framework IOKit -framework IOSurface -lobjc $M/libOSMesa.8.dylib -o obj/libhakios.appgl.dylib \
					src/eagl_app.c src/gl_osmesa_app.c src/ca_probe.c
				$DYN -dynamiclib -install_name /redwood/lib/libhakios.appgl-inject.dylib -lobjc \
					-o obj/libhakios.appgl-inject.dylib src/inject_appgl.c
				# Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/build.sh), MIT.
				# Init selects this injector for appgl_media=1 so only that boot loads CoreVideo early.
				$DYN -dynamiclib -install_name /redwood/lib/libhakios.appgl-bridge.dylib -lobjc -weak_framework CoreVideo \
					-DAPPGL_CORE_VIDEO -o obj/libhakios.appgl-bridge.dylib src/inject_appgl.c
			fi
			$DYN -framework CoreFoundation -framework IOKit $M/libOSMesa.8.dylib -o obj/gl_test src/gl_test.c
			# ... and what this GPU makes of an unsigned integer turned into a float (src/u2f_test.c)
			$DYN $M/libOSMesa.8.dylib -o obj/u2f_test src/u2f_test.c
			cp $M/libOSMesa.8.dylib obj/
			# air_run draws with a Metal shader translated by the AIR frontend
			# and reads the pixels back (docs/air.md). It is built inside the
			# Mesa build, because it needs Gallium itself and not the gl*
			# entry points this library exports; AIR=1 tools/mk-mesa.sh makes
			# it, and it is copied in when it is there.
			[ -f $M/air_run ] && cp $M/air_run obj/air_run
		fi
		if [ -n "${TURNIP:-}" ]; then
			# Turnip and its smallest whole round (src/vk_test.c): built by tools/mk-turnip.sh into the Mesa tree's out/
			M=../xnu-deps/build/mesa/out
			[ -f $M/libvulkan_freedreno.dylib ] || ../tools/mk-turnip.sh
			$DYN -I../xnu-deps/build/mesa/mesa-25.0.7/include -o obj/vk_test src/vk_test.c
			cp $M/libvulkan_freedreno.dylib obj/
			if [ -n "${M2V:-}" ]; then
				V=../xnu-deps/build/m2v/out
				[ -f $V/frontend.o ] || ../tools/mk-m2v.sh
				${DYN_CC/xnu-clang/xnu-clang++} -fobjc-arc -o obj/m2v_test src/m2v_test.m $V/frontend.o $V/libadreno_metal_bridge.a \
					-framework Foundation -framework Metal -framework IOSurface -framework CoreFoundation -lc++ -lobjc
			fi
		fi
	fi
	if [ "${TELEPHONY:-0}" = 1 ]; then
		if [ -n "$PREBUILT" ]; then
			echo "build.sh: TELEPHONY=1 requires the iOS 16.5 SDK build" >&2
			exit 1
		fi
		if [ "${MUNCH_VOICE:-0}" = 1 ]; then
			$DYN -DHAKIOS_MUNCH_VOICE=1 -fobjc-arc -framework Foundation -framework CoreTelephony -framework CallKit -framework Security \
			    -Wl,-sectcreate,__TEXT,__info_plist,src/hk_telephony.voice-info.plist -o obj/hk_telephony src/hk_telephony.m
			"${LDID:-ldid}" -Icom.apple.coretelephony -Ssrc/hk_telephony.voice-entitlements obj/hk_telephony
		else
			$DYN -fobjc-arc -framework Foundation -framework CoreTelephony -framework Security \
			    -o obj/hk_telephony src/hk_telephony.m
			"${LDID:-ldid}" -Ssrc/hk_telephony.entitlements obj/hk_telephony
		fi
		install -m 0755 obj/hk_telephony root/bin/
	fi
	if [ "${GNSS:-0}" = 1 ]; then
		if [ -z "$FLASHBOOT" ] && [ ! -x "$DARWIN/rootfs/usr/libexec/locationd" ]; then
			echo "build.sh: locationd is missing. Refresh the system extraction with KEEP=1 sysimage/unpack.sh" >&2
			exit 1
		fi
		# PREBUILT=1 (a kit): dyn takes the kit's signed gnss_feed and loc_enable; ldid re-signs them the same way
		for tool in gnss_feed loc_enable; do
			# (loc_enable, alioth's whole: sqlite3 for --all's Photos rows)
			$DYN -fobjc-arc -framework Foundation -framework CoreLocation $([ "$tool" = loc_enable ] && echo -lsqlite3) \
			    -o "obj/$tool" "src/$tool.m"
			"${LDID:-ldid}" "-Ssrc/$tool.entitlements" "obj/$tool"
			install -m 0755 "obj/$tool" root/bin/
		done
	fi
	if [ "${WIFI_AUTOJOIN:-0}" = 1 ]; then
		if [ "${WIFID-1}" = 0 ]; then
			echo "build.sh: WIFI_AUTOJOIN=1 requires the iOS 16.5 SDK build and wifid" >&2
			exit 1
		fi
		$DYN -framework CoreFoundation -F "${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk/System/Library/PrivateFrameworks" 		    -framework MobileWiFi -o obj/hk_wifijoin src/hk_wifijoin.c
		"${LDID:-ldid}" -Ssrc/hk_wifijoin.entitlements obj/hk_wifijoin
		install -m 0755 obj/hk_wifijoin root/bin/
		install -m 0644 com.hakios.wifijoin.plist root/LaunchDaemons/
	fi
	# MUNCH_OSLOG_APPS=1: the os_log of Safari, WebKit's services and the media daemons on the console
	# (src/munch_oslog_tail.m, logd's live stream; rate-limited, munch_oslog_rate=), for applications OSLOG= cannot reach
	if [ "${MUNCH_OSLOG_APPS:-0}" = 1 ]; then
		$DYN -fobjc-arc -framework Foundation -o obj/munch_oslog_tail src/munch_oslog_tail.m
		"${LDID:-ldid}" -Ssrc/munch_oslog_tail.entitlements obj/munch_oslog_tail
		install -m 0755 obj/munch_oslog_tail root/bin/
		install -m 0644 com.hakios.oslog-tail.plist root/LaunchDaemons/
	fi
	if [ "${WEATHER:-0}" = 1 ]; then
		mkdir -p root/lib
		$DYN -dynamiclib -fobjc-arc -framework Foundation -install_name /redwood/lib/libhakios.weather.dylib 		    -o root/lib/libhakios.weather.dylib src/weather_standin.m
	fi
	cp obj/hello_dyn obj/svc_test obj/surf_test obj/rwtouch obj/mg_test root/bin/
	[ -f obj/cpu_test ] && cp obj/cpu_test root/bin/        # (a prebuilt/ from before this program has none)
	[ -f obj/cputop ] && cp obj/cputop root/bin/
	[ -f obj/psample ] && cp obj/psample root/bin/
	[ -f obj/cow_test ] && cp obj/cow_test root/bin/
	[ -f obj/cg_test ] && cp obj/cg_test root/bin/
	[ -f obj/shm_test ] && cp obj/shm_test root/bin/
	[ -f obj/apfs_mmap_test ] && cp obj/apfs_mmap_test root/bin/
	[ -f obj/vol_ls ] && cp obj/vol_ls root/bin/
	[ -f obj/aclinfo ] && cp obj/aclinfo root/bin/
	[ -f obj/snap_test ] && cp obj/snap_test root/bin/
	[ -f obj/font_test ] && cp obj/font_test root/bin/
	[ -f obj/metal_test ] && cp obj/metal_test root/bin/
	[ -f obj/fps_info ] && cp obj/fps_info root/bin/
	[ -f obj/net_test ] && cp obj/net_test root/bin/
	[ -f obj/battery_test ] && cp obj/battery_test root/bin/
	[ -f obj/keychain_test ] && cp obj/keychain_test root/bin/
	[ -f obj/wifipw_test ] && cp obj/wifipw_test root/bin/
	[ -f obj/sound_test ] && cp obj/sound_test root/bin/
	[ -f obj/torch_test ] && cp obj/torch_test root/bin/
	[ -f obj/camera_test ] && cp obj/camera_test root/bin/
	[ -f obj/camera_avtest ] && cp obj/camera_avtest root/bin/
	[ -f obj/record_test ] && cp obj/record_test root/bin/
	if is_munch && [ -f obj/munch_ipa_install ]; then
		cp obj/munch_ipa_install root/bin/
	fi
	# (from source these are put there above; a prebuilt/ from before the installer has neither)
	if [ -n "$PREBUILT" ] && is_munch && [ -f obj/ipainstall ] && [ -f obj/IPAInstaller ]; then
		install -m 0755 obj/ipainstall root/bin/
		install -m 0644 com.hakios.apps.plist root/LaunchDaemons/
	fi
	for f in $EXTRA; do cp "$f" root/bin/; done
	# /dev and /private/var exist so that this image can also be the root on its own:
	# devfs is mounted on /dev, and init puts a ramfs on /private/var
	mkdir -p root/dev root/private/var
	mkdir -p root/lib
	cp obj/libhakios.dylib obj/libhakios.sb.dylib root/lib/
	[ -f obj/libhakios.media.dylib ] && cp obj/libhakios.media.dylib root/lib/     # (as with cpu_test)
	[ -f obj/libhakios.app.dylib ] && cp obj/libhakios.app.dylib root/lib/
	[ -f obj/libhakios.motion.dylib ] && cp obj/libhakios.motion.dylib root/lib/
	[ -f obj/libhakios.notify.dylib ] && cp obj/libhakios.notify.dylib root/lib/
	[ -f obj/libhakios.at.dylib ] && cp obj/libhakios.at.dylib root/lib/
	if [ -z "$FLASHBOOT" ]; then
		for dylib in libhakios.pb.dylib libhakios.search.dylib libhakios.lsd.dylib; do
			if [ -f obj/$dylib ]; then cp obj/$dylib root/lib/; fi
		done
	fi
	[ -f obj/libhakios.bt.dylib ] && [ -n "${BT_INJECT:-}" ] && cp obj/libhakios.bt.dylib root/lib/
	if [ "${METAL:-0}" = 1 ] && [ -f obj/ca_metal_probe ]; then
		install -m 0755 obj/ca_metal_probe root/bin/
	fi
	[ -f obj/libhakios.tweaks.dylib ] && cp obj/libhakios.tweaks.dylib root/lib/
	if [ -f obj/HakiosAudio ]; then
		mkdir -p root/lib/HakiosAudio.driver
		cp obj/HakiosAudio root/lib/HakiosAudio.driver/
		cp src/audio_plugin.plist root/lib/HakiosAudio.driver/Info.plist
	fi
	if is_munch && [ -f obj/libhakios.ui.dylib ]; then
		cp obj/libhakios.ui.dylib root/lib/
		if [ -z "$FLASHBOOT" ] && [ -f obj/libhakios.np.dylib ]; then
			cp obj/libhakios.np.dylib root/lib/
		fi
	fi
	if [ -f obj/HakiosMetal ]; then
		mkdir -p root/lib/HakiosMetal.bundle
		cp obj/HakiosMetal root/lib/HakiosMetal.bundle/
		cp src/HakiosMetal.plist root/lib/HakiosMetal.bundle/Info.plist
	fi
	# (2026-12-13, alioth 678f84d) the Metal plug-in, which the system image's /System/Library/Extensions/AliothMetal.bundle
	# links to (below); Metal opens it only where the kernel names it (boot-arg metal_plugin=1)
	if [ "${METAL:-0}" = 1 ] && [ -f obj/AliothMetal ]; then
		mkdir -p root/lib/AliothMetal.bundle
		cp obj/AliothMetal root/lib/AliothMetal.bundle/
		cp src/alioth_metal_plugin.plist root/lib/AliothMetal.bundle/Info.plist
	fi
	if [ -n "${TURNIP:-}" ]; then
		cp obj/libvulkan_freedreno.dylib root/lib/
		cp obj/vk_test root/bin/
		[ -f obj/m2v_test ] && cp obj/m2v_test root/bin/
	fi
	if [ -n "$GL" ]; then
		cp obj/libOSMesa.8.dylib root/lib/
		cp obj/gl_test root/bin/
		if [ -f obj/u2f_test ]; then cp obj/u2f_test root/bin/; fi   # an "if": see the inject.conf loop below
		[ -f obj/air_run ] && cp obj/air_run root/bin/
		[ "$GL" = test ] || cp obj/libhakios.gl.dylib root/lib/
		if [ "$GL" = 1 ] && [ -f obj/libhakios.appgl.dylib ] && [ -f obj/libhakios.appgl-inject.dylib ]; then
			cp obj/libhakios.appgl.dylib obj/libhakios.appgl-inject.dylib root/lib/
			if [ -f obj/libhakios.appgl-bridge.dylib ]; then cp obj/libhakios.appgl-bridge.dylib root/lib/; fi
		fi
	fi
	if [ "${METAL:-0}" = 1 ]; then
		for dylib in libhakios.air.dylib libhakios.metal.dylib libhakios.alioth-app.dylib; do
			source="obj/$dylib"
			[ -z "$PREBUILT" ] || source="../prebuilt/userland/$dylib"
			cp "$source" root/lib/
		done
		mkdir -p root/share/alioth-metal
		cp ../tools/mesa/metal/LICENSE.* root/share/alioth-metal/
	fi
	# a program is not started with a library that is not there: it would not start at all
	echo "$INJECT" | while read -r library names; do
		# a /redwood/lib library only if it was actually built; any other path (e.g. a tweak loader
		# in /var/jb) as it is, since it lives on the prefix and is there at run time
		case "$library" in
		"") ;;
		# an "if" and not "&& echo": a last line whose library is absent would make the loop,
		# and with it the pipeline and the whole build under set -e, fail -- which is what a tree
		# with only prebuilt/userland in it does, since not every injection library is shipped there
		/redwood/lib/*) if [ -f "root/lib/${library#/redwood/lib/}" ]; then echo "$library $names"; fi ;;
		*) echo "$library $names" ;;
		esac
	done > root/etc/inject.conf
	# Ported from xiongnemo/hakios-alioth 226b0f0 (devices/redmi-k40/overlays/userland/build.sh), MIT.
	# Both init and the kernel reserve one byte of the 4096-byte buffer for NUL.
	inject_bytes=$(wc -c < root/etc/inject.conf)
	if [ "$inject_bytes" -ge 4096 ]; then
		echo "build.sh: inject.conf is $inject_bytes bytes; kern.exec_inject takes 4095 at most" >&2
		exit 1
	fi
	cp $DARWIN/var.skel root/etc/var.skel              # the directories init creates in /private/var
	# time zones: the template's links go in a circle until the time zone daemon has run (/usr/share/zoneinfo
	# points back into /var); point them at the data that ships with the system, and use this machine's zone
	zone=$(timedatectl show -p Timezone --value 2>/dev/null || true); zone=${zone:-UTC}
	sed -i.bak -e 's|^l\t/usr/share/zoneinfo\t/private/var/db/timezone/zoneinfo$|l\t/usr/share/zoneinfo.default\t/private/var/db/timezone/zoneinfo|' \
		-e "s|^l\t/var/db/timezone/zoneinfo/[^\t]*\t/private/var/db/timezone/localtime\$|l\t/var/db/timezone/zoneinfo/$zone\t/private/var/db/timezone/localtime|" root/etc/var.skel
	rm -f root/etc/var.skel.bak
	if [ "$USB_IPHONE" = 1 ] || [ "$LOCKDOWN" = 1 ]; then
		grep -q '	/private/var/root/Library/Lockdown$' root/etc/var.skel ||
		    printf 'd\t700\t0\t0\t/private/var/root/Library/Lockdown\n' >> root/etc/var.skel
		grep -q '	/private/var/db/lockdown$' root/etc/var.skel ||
		    printf 'd\t700\t213\t213\t/private/var/db/lockdown\n' >> root/etc/var.skel
	fi
	# ... and the files of ours it puts there (var/): those under mobile/ belong to the user mobile
	cp -r var root/var
	if is_munch; then
		cp -r var.munch/. root/var/
		# init needs the directory before it can copy the seed. Some extractions already list it.
		if ! grep -q $'^d\t.*\t/private/var/preferences/SystemConfiguration$' root/etc/var.skel; then
			printf 'd\t755\t0\t0\t/private/var/preferences/SystemConfiguration\n' >> root/etc/var.skel
		fi
	fi
	(cd root/var && find . -type f | sed 's|^\./||' | sort) | while read -r f; do
		case $f in mobile/*) owner=501 ;; *) owner=0 ;; esac
		printf 'f\t644\t%s\t%s\t/private/var/%s\t/var/%s\n' $owner $owner "$f" "$f"
	done >> root/etc/var.skel
	# Preference seeds from xiongnemo/hakios-alioth for Munch's volatile data volume.
	if is_munch && [ -z "$FLASHBOOT" ]; then
		cp -r var.munch-ram root/var.munch-ram
		(cd root/var.munch-ram && find . -type f | sed 's|^\./||' | sort) | while read -r f; do
			printf 'r\t644\t501\t501\t/private/var/%s\t/var.munch-ram/%s\n' "$f" "$f"
		done >> root/etc/var.skel
	fi
	# mobile's own temporary directory, $HOME/tmp, which Darwin's template does not have: an application of
	# mobile's without a data container of its own keeps its temporary files there -- Sileo, registered from
	# the prefix with the root on the flash, downloads every package and index there, and without it each
	# download ended in "No such file or directory"
	printf 'd\t700\t501\t501\t/private/var/mobile/tmp\n' >> root/etc/var.skel
	# Metal's compiled shader stages (HakiosMetalCA.m: HM_CACHE_DIR): in /var/db so that var_store keeps them (it
	# leaves tmp out), open to every user like tmp, since the window server may not be root
	printf 'd\t1777\t0\t0\t/private/var/db/hakios-metal-cache\n' >> root/etc/var.skel
	# A key of ours for root, when there is one: ssh/authorized_keys, never in the repository (like
	# fw-*). dropbear from the package manager's prefix reads it and lets us in over the phone's
	# Wi-Fi, which saves rebuilding an image for every question one wants to ask a running Darwin. It
	# refuses a key whose directory anyone but its owner may write, hence the 700.
	# SHARE=1: no keys in an image that is going to somebody else. ssh_host_ed25519_key is a
	# private key, and it would be leaving this machine inside a 2.5 GB container
	if [ -z "$SHARE" ] && [ -f ../ssh/authorized_keys ]; then
		mkdir -p root/var/root/.ssh
		printf 'd\t700\t0\t0\t/private/var/root/.ssh\n' >> root/etc/var.skel
		# the key that lets us in, and the host's own key beside it: made here and not on the
		# phone, because ssh-keygen asks who uid 0 is and gets "No user exists for uid 0" --
		# it asks through libiosexec, which reads a database the bootstrap does not ship (see
		# init.c, where it is now built at every boot); the key is made here all the same,
		# since nothing should depend on the order of those two
		for k in authorized_keys ssh_host_ed25519_key ssh_host_ed25519_key.pub; do
			[ -f ../ssh/$k ] || continue
			cp ../ssh/$k root/var/root/.ssh/$k
			printf 'f\t600\t0\t0\t/private/var/root/.ssh/%s\t/var/root/.ssh/%s\n' $k $k >> root/etc/var.skel
		done
	fi
	if [ "$USB_IPHONE" = 1 ]; then
		# The loopback address must exist before launchd creates its listening socket.
		{ echo '/redwood/bin/usbmux --prepare-loopback'; cat "${RC:-rc.launchd}"; } > root/etc/rc
	else
		cp ${RC:-rc.launchd} root/etc/rc
	fi
	cp ${RC_JOBS:-rc.jobs} root/etc/rc.jobs
	# QUIET=1: launchd's own standard error goes nowhere (src/init.c). It says a few thousand
	# lines about its own business in the first minutes and pushes everything else out of the
	# kernel's log; the daemons keep their own standard error on the console all the same.
	rm -f root/etc/quiet
	[ -n "$QUIET" ] && : > root/etc/quiet
	# the jobs the Darwin launchd will see (/System/Library/LaunchDaemons is a symlink to this directory).
	# With FLASHBOOT=1 the root will be Apple's whole volume on the flash, not the part of it that fits in
	# the system image, so mkjobs.py judges "is this daemon's program there" by the listing of the volume
	# and not by what select-system.py extracted here (--root-volume; seven jobs turn on the difference,
	# fairplayd among them).
	install -m 0644 com.hakios.demo.plist com.hakios.wifi.plist root/LaunchDaemons/
	if [ -z "$PREBUILT" ] || is_munch; then
		install -m 0644 com.hakios.cellular-data.plist root/LaunchDaemons/
	fi
	VOLUME=""
	[ -n "$FLASHBOOT" ] && [ -f $DARWIN/rootfs.slt ] && VOLUME="--root-volume $DARWIN/rootfs.slt"
	OSLOG_DEFAULT=com.apple.backboardd
	# APPLEID=1: the App Store's engagement daemon is let through mkjobs' DENY (the nabu hooks expect it; without it
	# the App Store asks com.apple.xpc.amsengagementd over and over and never shows its pages)
	JOBS_ALLOW=${ALLOW:-}
	[ "${APPLEID:-0}" = 1 ] && JOBS_ALLOW="$JOBS_ALLOW com.apple.amsengagementd"
	[ -n "$DARWIN_JOBS" ] && ALLOW="$JOBS_ALLOW" USB_IPHONE="$USB_IPHONE" OSLOG=${OSLOG-"$OSLOG_DEFAULT"} OSLOG_DEBUG="${OSLOG_DEBUG:-}" ./mkjobs.py ${REST:+--rest} $VOLUME "${STAGED_JOBS[@]}" $DARWIN/rootfs root/LaunchDaemons $DARWIN_JOBS
	if is_munch && [ "${LIVEFS:-0}" = 1 ] && [ -x root/bin/livefs_mounter ]; then
		install -m 0644 com.apple.filesystems.livefileproviderd.livefs.plist \
		    root/LaunchDaemons/com.apple.filesystems.livefileproviderd.plist
	fi
	if [ "${GNSS:-0}" = 1 ]; then
		install -m 0644 com.hakios.gnss.plist com.hakios.location.plist root/LaunchDaemons/
		mkdir -p root/LocationBundles/HakiosGNSS.bundle
		cp HakiosGNSS.Info.plist root/LocationBundles/HakiosGNSS.bundle/Info.plist
	fi
	if [ "${TELEPHONY:-0}" = 1 ]; then
		rm -f root/LaunchDaemons/com.apple.CommCenter.plist root/LaunchDaemons/com.apple.CommCenter-noncellular.plist \
		    root/LaunchDaemons/com.apple.CellularPlanDaemon.plist
		install -m 0644 com.hakios.telephony.plist root/LaunchDaemons/
		if [ "${MUNCH_TEL_OLD:-0}" = 1 ]; then
			python3 - root/LaunchDaemons/com.hakios.telephony.plist <<'PYTHON'
import plistlib
import sys
from pathlib import Path

path = Path(sys.argv[1])
job = plistlib.loads(path.read_bytes())
job["MachServices"]["com.apple.commcenter.xpc"] = True
path.write_bytes(plistlib.dumps(job))
PYTHON
		fi
	fi
	if [ "${MUNCH_SMS:-0}" = 1 ] || [ "${MUNCH_VOICE:-0}" = 1 ]; then
		python3 - "${MUNCH_SMS:-0}" "${MUNCH_VOICE:-0}" "${MUNCH_COMMCENTER:-0}" <<'PYTHON'
import plistlib
import sys
from pathlib import Path

sms, voice, native = sys.argv[1:]
labels = []
if sms == "1":
    labels.append("com.apple.imagent")
if voice == "1":
    labels.append("com.apple.telephonyutilities.callservicesd")
    if native != "1":
        labels.append("com.hakios.telephony")
for label in labels:
    path = Path("root/LaunchDaemons") / f"{label}.plist"
    job = plistlib.loads(path.read_bytes())
    job["StandardOutPath"] = "/dev/null"
    job["StandardErrorPath"] = "/dev/null"
    job.get("EnvironmentVariables", {}).pop("OS_ACTIVITY_DT_MODE", None)
    if label == "com.hakios.telephony":
        job["RunAtLoad"] = True
        job["MachServices"]["com.hakios.munch.voice"] = True
    path.write_bytes(plistlib.dumps(job))
PYTHON
	fi
fi
# Ported from xiongnemo/hakios-alioth 2e06102 overlays/userland/build.sh.
if is_munch && [ -z "$FLASHBOOT" ] && [ -d ../jb/extra ]; then
	for deb in ../jb/extra/*.deb; do
		[ -f "$deb" ] || continue
		dpkg-deb --fsys-tarfile "$deb" | python3 - root/LaunchDaemons 3<&0 <<'PYTHON'
import os, plistlib, sys, tarfile
from pathlib import PurePosixPath

with os.fdopen(3, 'rb') as archive, tarfile.open(fileobj=archive, mode='r|*') as tar:
    for member in tar:
        path = PurePosixPath(member.name)
        if (not member.isfile() or path.parts[:-1] != ('var', 'jb', 'Library', 'LaunchDaemons')
                or path.suffix != '.plist' or member.size > 1024 * 1024):
            continue
        job = plistlib.load(tar.extractfile(member))
        if job.get('Label') != path.stem or not job.get('MachServices'):
            continue
        for key in ('RunAtLoad', 'KeepAlive', 'StartInterval', 'StartCalendarInterval',
                    'WatchPaths', 'QueueDirectories', 'StartOnMount', 'LaunchEvents'):
            job.pop(key, None)
        try:
            with open(os.path.join(sys.argv[1], path.name), 'xb') as out:
                plistlib.dump(job, out)
        except FileExistsError:
            continue
PYTHON
	done
fi
# (12-05) our long-running jobs kept alive under memory pressure: iOS gives every job EnablePressuredExit and
# EnableTransactions, so a daemon with no transaction open counts as idle -- jetsam's JETSAM_REASON_MEMORY_IDLE_EXIT
# took com.hakios.usbmux, logsave and bluetool in battery run [masked] (camera in use), and a pressured exit is a clean
# one: KeepAlive does not bring it back (the PC lost the phone's usbmux, the console's file stopped). Each com.hakios.*
# job that runs at load or is kept alive gets both false; jobs started on demand by a Mach service keep the default.
python3 - root/LaunchDaemons <<'PYEOF'
# (as text, before the last </dict>: our plists' comments hold "--", which launchd takes and an XML parser does not)
import glob, os, re, sys
for path in sorted(glob.glob(os.path.join(sys.argv[1], 'com.hakios.*.plist'))):
    text = open(path, encoding='utf-8').read()
    if not (re.search(r'<key>RunAtLoad</key>\s*<true/>', text) or re.search(r'<key>KeepAlive</key>\s*<(true/|dict)', text)):
        continue
    if '<key>EnablePressuredExit</key>' in text:
        continue
    at = text.rindex('</dict>')
    text = (text[:at] + '\t<key>EnablePressuredExit</key>\n\t<false/>\n\t<key>EnableTransactions</key>\n\t<false/>\n'
            + text[at:])
    open(path, 'w', encoding='utf-8').write(text)
    print('  %s: kept under memory pressure (EnablePressuredExit, EnableTransactions false)' % os.path.basename(path))
PYEOF
# The kit's copies of what $DYN compiled, signed as they are now (tools/make-kit.sh: prebuilt/userland-files)
if [ -z "$PREBUILT" ] && [ -f obj/kit-files.list ]; then
	rm -rf obj/kit-files
	sort -u obj/kit-files.list | while read -r f; do
		case "$f" in root/*|obj/*) ;; *) continue ;; esac
		if [ -f "$f" ] && [ ! -L "$f" ]; then
			mkdir -p "obj/kit-files/$(dirname "$f")"
			cp -p "$f" "obj/kit-files/$f"
		fi
	done
fi
if [ "${KIT_COMPILE_ONLY:-0}" = 1 ]; then
    [ -d obj/kit-files ] || { echo "build.sh: no compiled kit files" >&2; exit 1; }
    exit 0
fi
# firmware of the phone's own hardware, where somebody has pulled it from the phone's Android into ../fw-gpu
# (it is the vendor's and never in the repository): the kernel's GPU bring-up, drivers/gpu/hakios.adreno.c, finds it in fw/
if [ -d ../fw-gpu ]; then
	mkdir -p root/fw
	cp ../fw-gpu/* root/fw/
fi
# ... and the image of the Wi-Fi DSP, from /vendor/firmware_mnt/image of the same Android into ../fw-wifi
# (drivers/wifi/hakios.wifi.c; 7.6 MB), with what the radio's firmware is sent once it runs: this phone's
# board data and the regulatory database (image/qca6750 there; 60 and 24 KB)
if [ -f ../fw-wifi/wpss.mdt ]; then
	mkdir -p root/fw
	install -m 0644 ../fw-wifi/wpss.mdt ../fw-wifi/wpss.b0[2-9] root/fw/
	for f in bd_m20gl.elf regdb_xiaomi.bin; do
		[ -f ../fw-wifi/qca6750/$f ] && install -m 0644 ../fw-wifi/qca6750/$f root/fw/
	done
fi
# ... or a QCA6390's on PCIe (the POCO F4's, devices/munch/drivers/wifi): /vendor/firmware_mnt/image/qca6390 and
# /vendor/firmware/wlan of its Android in ../fw-wifi -- the firmware MHI starts (4.3 MB), then what ath11k sends it: M3's,
# the regulatory database, the board data (bd_l11rgl.elf: a GLOBAL phone's, ro.boot.hwc)
if [ -f ../fw-wifi/amss20.bin ]; then
	mkdir -p root/fw
	install -m 0644 ../fw-wifi/amss20.bin root/fw/
	for f in m3.bin regdb.bin bdwlan.elf bd_l11rgl.elf; do
		[ -f ../fw-wifi/$f ] && install -m 0644 ../fw-wifi/$f root/fw/
	done
fi
# The boot-time network goes only into the private RAM image, next to either radio's firmware.
rm -f root/fw/network
if [ "${INCLUDE_WIFI_NETWORK:-1}" != 0 ] && [ -z "$SHARE" ] && [ -f ../fw-wifi/network ] &&
   { [ -f ../fw-wifi/wpss.mdt ] || [ -f ../fw-wifi/amss20.bin ]; }; then
	install -m 0600 ../fw-wifi/network root/fw/network
fi
# The POCO F4's QCA6390 Bluetooth firmware and generic board configuration.
if [ -f ../fw-bluetooth/htbtfw20.tlv ] && [ -f ../fw-bluetooth/htnv20.bin ]; then
	mkdir -p root/fw
	install -m 0644 ../fw-bluetooth/htbtfw20.tlv ../fw-bluetooth/htnv20.bin root/fw/
fi
# ... and the vibration motor's waveforms, the phone's /vendor/firmware/aw8697_haptic.bin, from ../fw-haptic
# (drivers/haptic/hakios.haptic.c, haptic=3; 3.6 KB, the vendor's and not in the repository either)
if [ -f ../fw-haptic/aw8697_haptic.bin ]; then
	mkdir -p root/fw
	install -m 0644 ../fw-haptic/aw8697_haptic.bin root/fw/
fi
# ... and the cameras' register tables (drivers/camera/hakios.camera.c, cam=2 and up), made by tools/camsensor.py out of
# the sensors' module files of Android's camera stack, the phone's /vendor/lib64/camera/com.qti.sensormodule.
# hakios_<maker>_<sensor>_<camera>.bin, in ../fw-camera (the vendor's: neither they nor the tables are in the
# repository): camera-<sensor>.tab
# Munch wide and front use their own table names. The other sensors keep their existing names.
# The current Munch stream code uses the Sunny wide and front modules when both makers are present.
for module in ../fw-camera/com.qti.sensormodule.hakios_*.bin ../fw-camera/com.qti.sensormodule.munch_*.bin; do
	[ -f "$module" ] || continue
	sensor=$(basename "$module" .bin | sed 's/^com\.qti\.sensormodule\.[a-z]*_[a-z]*_\([a-z0-9]*\)_.*/\1/')
	mkdir -p root/fw
	case "${module##*/}" in
		com.qti.sensormodule.munch_sunny_ov64b40_wide.bin|com.qti.sensormodule.munch_sunny_imx596_front.bin)
			../tools/camsensor.py "$module" "root/fw/camera-munch-$sensor.tab" >/dev/null ;;
	esac
	../tools/camsensor.py "$module" "root/fw/camera-$sensor.tab" >/dev/null
done
# ... and their colour tuning (libhakios.media's processor, src/camera_isp.c), made by tools/camtuning.py out of the
# cameras' tuning files beside them, com.qti.tuned.hakios_<maker>_<sensor>_<camera>.bin: camera-<sensor>.isp
for tuned in ../fw-camera/com.qti.tuned.hakios_*.bin; do
	[ -f "$tuned" ] || continue
	sensor=$(basename "$tuned" .bin | sed 's/^com\.qti\.tuned\.hakios_[a-z]*_\([a-z0-9]*\)_.*/\1/')
	mkdir -p root/fw
	../tools/camtuning.py "$tuned" "root/fw/camera-$sensor.isp" >/dev/null
done
# ... and the files the POCO F4's sensor DSP asks for over FastRPC (devices/munch/drivers/sensors, slpi=1), laid out as it
# names them: ../fw-sensors/sensors (vendor/etc/sensors, mnt/vendor/persist/sensors, usr/lib/qcom/adsp, sys/devices/soc0;
# the phone's and the owner's own, never in the repository): /redwood/fw/sensors, 3 MB
if [ -d ../fw-sensors/sensors/vendor/etc/sensors ]; then
	rm -rf root/fw/sensors
	mkdir -p root/fw/sensors
	cp -R ../fw-sensors/sensors/. root/fw/sensors/
fi
# ... and with ADSP=1 the image of the audio DSP, from the same place into ../fw-audio (drivers/audio/hakios.adsp.c):
# adsp.mdt and adsp.b02 to adsp.b36, 20 MB. Only when asked for: beside GL=1 the payload would be more than the 64 MB
# the loader takes.
if [ -n "$ADSP" ] && [ -f ../fw-audio/adsp.mdt ]; then
	mkdir -p root/fw
	install -m 0644 ../fw-audio/adsp.mdt ../fw-audio/adsp.b0[2-9] ../fw-audio/adsp.b[1-9][0-9] root/fw/
	# (the POCO F4's amplifiers' configuration, /vendor/firmware/tfa98xx.cnt: devices/munch/drivers/audio/hakios.munch_amp.c)
	[ -f ../fw-audio/tfa98xx.cnt ] && install -m 0644 ../fw-audio/tfa98xx.cnt root/fw/
fi
# Firmware that is not there is otherwise silent at build time and speaks only much later, deep in a
# device log -- "adreno: THE GPU IS NOT STARTED: the small image has no fw/a660_gmu.bin" cost a phone
# slot on 19 October 2026. It is the vendor's and never in the repository, so a copy made with bare
# git worktree add has none of it, and neither has one whose tools/new-workspace.sh predates the fw-*
# loop there. Say what went in and what was not there to go in; what each one is for is above.
fwhave= fwnone=
for d in gpu wifi haptic camera audio; do
	if [ -d ../fw-$d ]; then fwhave="$fwhave $d"; else fwnone="$fwnone $d"; fi
done
echo "build.sh: fw/: $(ls -1 root/fw 2>/dev/null | wc -l) files from ../fw-*:${fwhave:- none present}${fwnone:+, absent:$fwnone}"
# The images are what somebody would be handed to run this on a second phone, and two of the things
# build.sh puts in them are secrets: the Wi-Fi network's name and passphrase, and the host's own
# private key for ssh. Both are one small file inside 2.5 GB, and nobody would notice either leave.
secrets=
[ -f root/fw/network ] && secrets="$secrets fw/network (the name and passphrase of your Wi-Fi)"
[ -f root/var/root/.ssh/ssh_host_ed25519_key ] &&
	secrets="$secrets /var/root/.ssh/ssh_host_ed25519_key (a private key)"
if [ -n "$secrets" ]; then
	echo "build.sh: this image carries:$secrets"
	echo "build.sh: do not pass it on as it is; SHARE=1 builds the same image without them."
fi
# When the Darwin volume on the phone's flash is to become the root (boot-arg root_apfs=ufs_darwin,
# with flashboot.apfs resident; src/init.c, flash_root): an empty directory to hide Darwin's
# NanoLaunchDaemons and LaunchAngels with,
# xpc without launchd.plist (launchd would read that list of all of Darwin's jobs instead of
# LaunchDaemons) and the audio server's plug-in directory with only our device in it.
mkdir -p root/empty root/xpc root/hal
for f in extensions.plist extensions.plist.sig; do
	[ -f $DARWIN/rootfs/System/Library/xpc/$f ] && cp $DARWIN/rootfs/System/Library/xpc/$f root/xpc/
done
[ -d root/lib/HakiosAudio.driver ] && ln -s /redwood/lib/HakiosAudio.driver root/hal/HakiosAudio.driver
if [ "${MUNCH_BT_AUDIO:-0}" = 1 ]; then
	# The stock HAL is required by bluetoothd for A2DP (dekefake/hackios-op8pro 37f3812).
	# Stage it alongside the speaker HAL for the RAM-only bind mount in init.
	# Kit assembly can point at a retained DMG in SYSIMAGE_FROM and treat staging failure as optional.
	if ! (
		rootfs_dmg=${MUNCH_BT_AUDIO_DMG:-$DARWIN/rootfs.dmg}
		if [ -n "$FLASHBOOT" ] || [ -z "${BT_INJECT:-}" ] || [ ! -s ../fw-bluetooth/htnv20.bin ] ||
		    [ ! -s "$rootfs_dmg" ] || [ ! -L root/hal/HakiosAudio.driver ] ||
		    [ ! -s root/lib/libhakios.bt.dylib ] || ! command -v 7z >/dev/null; then
			echo "build.sh: MUNCH_BT_AUDIO=1 needs a RAM build with Bluetooth firmware, userland, the speaker HAL, 7z and the IPSW's rootfs.dmg" >&2
			exit 1
		fi
		plugin=System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver
		staging=$(mktemp -d .munch-bt-hal.XXXXXX) || exit 1
		trap 'rm -rf -- "$staging"' EXIT
		if ! 7z x -y -o"$staging" "$rootfs_dmg" "$plugin/*" >/dev/null; then
			echo "build.sh: could not extract the stock Bluetooth HAL from $rootfs_dmg" >&2
			exit 1
		fi
		if [ ! -s "$staging/$plugin/Info.plist" ] || [ ! -s "$staging/$plugin/BTAudioHALPlugin" ] ||
		    [ ! -s "$staging/$plugin/_CodeSignature/CodeResources" ]; then
			echo "build.sh: the stock Bluetooth HAL bundle is incomplete" >&2
			exit 1
		fi
		mkdir "$staging/munch-bt-hal" || exit 1
		mv "$staging/$plugin" "$staging/munch-bt-hal/" || exit 1
		cp -P root/hal/HakiosAudio.driver "$staging/munch-bt-hal/" || exit 1
		mv "$staging/munch-bt-hal" root/
	); then
		[ "${MUNCH_BT_AUDIO_OPTIONAL:-0}" = 1 ] || exit 1
		echo "build.sh: continuing without Bluetooth audio" >&2
	fi
fi
# Programs and libraries of more than 4 MB (Turnip, UniXNU's Metal on Vulkan: TURNIP=1, M2V=1) live in the system
# image, in /usr/local/redwood, with a link in their place here: the small image is loaded with the kernel, in the
# 64 MB the loader takes for both (with them it grew from 6.6 to 26 MB).
rm -rf big
if [ "${METAL_SEED:-0}" = 1 ] && [ "${METAL:-0}" = 1 ] && [ -z "$FLASHBOOT" ] &&
    [ -f root/lib/libhakios.air.dylib ] && { [ -z "$PREBUILT" ] || [ -n "${AIR_METAL_SEED_TOOL:-}" ]; } && is_munch; then
	bash ../tools/mk-metal-seed.sh "$DARWIN/rootfs" big/share/hakios-metal-seed
	ln -s /usr/local/redwood/share/hakios-metal-seed root/share/hakios-metal-seed
fi
for f in $(cd root && find lib bin -type f -size +4M 2>/dev/null); do
	mkdir -p big/$(dirname $f)
	mv root/$f big/$f
	ln -s /usr/local/redwood/$f root/$f
	echo "build.sh: $f ($(stat -c %s big/$f) bytes) in the system image, /usr/local/redwood/$f"
done
[ -d big ] && SYSTEM=1          # (the links point into it: it is made again with them)
# the image: zlib where it saves room (a small file whole in its attribute, as Apple keeps them); fw/
# as it is, which the kernel's drivers use where it lies in memory (drivers/storage/hakios.image.c)
# The /redwood image is read-only. Process 1 binds this alternate job directory
# only for the Munch SIM boot, preserving the baseline launchd namespace.
if [ "${MUNCH_COMMCENTER:-0}" = 1 ]; then
	rm -f root/LaunchDaemons/{com.hakios.telephony,com.apple.CommCenter,com.apple.CommCenter-noncellular,com.apple.CellularPlanDaemon}.plist
	linkcopy root/LaunchDaemons root/LaunchDaemons.munch-commcenter
	# The bridge jobs belong to the native profile selected by init.
	[ "${MUNCH_SMS:-0}" != 1 ] || rm -f "root/LaunchDaemons/$sms_job.plist"
	[ "${MUNCH_VOICE:-0}" != 1 ] || rm -f "root/LaunchDaemons/$voice_job.plist"
	# Based on xiongnemo/hakios-alioth 39af317. Scope the boot logs to the native
	# job set. Munch stages Mav17 independently of the MODEM build option.
	# MUNCH_ABM_LOG=1 only. The daemons keep their stock jobs; their os_log goes to
	# /private/var/log/abm (a capped RAM volume), and com.hakios.abm-log forwards it masked and rate
	# limited, baseband lines only; CommCenter and abm-helper at debug level, into the
	# file and never straight to the console. (run146 wrapped the daemons in the relay
	# with debug on and the console as output; every boot ended at launchd's start.)
	# Off, the jobs are staged as run141 had them.
	if [ "${MUNCH_ABM_LOG:-0}" = 1 ]; then
		cc_oslog="com.apple.CommCenter com.apple.abm-helper com.apple.CommCenterRootHelper com.apple.WirelessRadioManager"
		# CommCenter's and abm-helper's baseband boot is logged at info/debug only.
		OSLOG=${OSLOG-"$cc_oslog"} OSLOG_DEBUG=${OSLOG_DEBUG-"com.apple.CommCenter com.apple.abm-helper"} \
		    ./mkjobs.py --munch-commcenter --abm-log-skeleton root/etc/var.skel \
		        "$DARWIN/rootfs" root/LaunchDaemons.munch-commcenter
	else
		install -m 0644 "$DARWIN/rootfs/$commcenter_job" root/LaunchDaemons.munch-commcenter/
		for helper in "${commcenter_helpers[@]}"; do
			install -m 0644 "$DARWIN/rootfs/${commcenter_job%.plist}$helper.plist" root/LaunchDaemons.munch-commcenter/
		done
		# launchd can start the job while the bridge waits. Keep Mach lookups
		# from queuing against a daemon whose main has yet to run.
		python3 - root/LaunchDaemons.munch-commcenter <<'PYTHON'
import plistlib
import sys
from pathlib import Path

path = Path(sys.argv[1]) / "com.apple.CommCenter.plist"
job = plistlib.loads(path.read_bytes())
for name, options in job["MachServices"].items():
    # ABM's QMI clients can connect before its own ATCS listener checks in.
    if name == "com.apple.commcenter.atcs.xpc":
        continue
    if options is True:
        options = {}
        job["MachServices"][name] = options
    if isinstance(options, dict):
        options["HideUntilCheckIn"] = True
path.write_bytes(plistlib.dumps(job))
PYTHON
	fi
	if [ "${GNSS:-0}" = 1 ]; then
		python3 - root/LaunchDaemons.munch-commcenter <<'PYTHON'
import plistlib
import sys
from pathlib import Path

jobs = Path(sys.argv[1])
locationd = jobs / "com.apple.locationd.plist"
loc_enable = jobs / "com.hakios.location.plist"
daemon = plistlib.loads(locationd.read_bytes())
helper = plistlib.loads(loc_enable.read_bytes())
# Use Alioth's on-demand locationd policy, preserving its stock Mach listeners.
for key in ("RunAtLoad", "KeepAlive", "StartInterval", "LaunchEvents"):
    daemon.pop(key, None)
# loc_enable bounds its native boot request. Retry transient failures until it succeeds.
helper.update(KeepAlive={"SuccessfulExit": False}, ThrottleInterval=30)
for path, job in ((locationd, daemon), (loc_enable, helper)):
    staged = path.with_suffix(".tmp")
    staged.write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_BINARY))
    staged.chmod(0o644)
    staged.replace(path)  # The original may be a hard link into the baseline job set.
PYTHON
	fi
	# The reference disables the stock Visual Voicemail job for SDX55 calls and SMS.
	rm -f root/LaunchDaemons.munch-commcenter/com.apple.voicemail.vmd.plist
	if [ "${MUNCH_VOICE:-0}" = 1 ]; then
		install -m 0644 com.hakios.munch.voice.plist root/LaunchDaemons.munch-commcenter/
		if [ -x root/bin/volte_rtp ]; then
			install -m 0644 com.hakios.volte-rtp.plist root/LaunchDaemons.munch-commcenter/
		fi
	fi
elif [ -f root/LaunchDaemons/com.hakios.telephony.plist ] && [ -z "$FLASHBOOT" ] && is_munch; then
	linkcopy root/LaunchDaemons root/LaunchDaemons.munch
	python3 - <<'PYTHON'
import plistlib
from pathlib import Path

path = Path("root/LaunchDaemons.munch/com.hakios.telephony.plist")
job = plistlib.loads(path.read_bytes())
job["MachServices"].update({
    "com.apple.commcenter.xpc": True,
    "com.apple.commcenter.carrierspace.xpc": True,
})
# linkcopy may have hard-linked this file to the baseline job.
path.unlink()
path.write_bytes(plistlib.dumps(job))
PYTHON
fi
# Keep the disabled boot's launchd namespace intact, including telephony profiles.
if [ "${MUNCH_PASSCODE:-0}" = 1 ]; then
	for jobs in root/LaunchDaemons root/LaunchDaemons.munch root/LaunchDaemons.munch-commcenter; do
		[ -d "$jobs" ] || continue
		passcode_jobs="$jobs.passcode"
		linkcopy "$jobs" "$passcode_jobs"
		for job in com.apple.mobile.keybagd com.apple.managedconfiguration.profiled com.apple.securityd; do
			[ -f "$passcode_jobs/$job.plist" ] ||
			    ./mkjobs.py "$DARWIN/rootfs" "$passcode_jobs" "$job"
			test -s "$passcode_jobs/$job.plist"
		done
	done
fi
(set -o pipefail; python3 ../tools/apfs/mkapfs.py -z --plain fw -o root.apfs redwood=root | tail -1)
[ -z "$CHECK" ] || ../tools/apfs/check-image.sh root.apfs redwood=root

# --- the RAM part of a boot off the flash: FLASHBOOT=1 -> flashboot.apfs --------------------------------
# With the Darwin volume on the phone's flash as the root, all that has to come from RAM is what is not
# on it -- the two cryptexes, OS with the dyld shared cache and App -- and what starts the boot: three
# APFS containers back to back in the one resident image. The first, the boot volume, is the root the
# kernel starts from (rd=md0): stage0 as /sbin/launchd mounts the small image on /redwood and runs its
# init, which with boot-arg root_apfs=DEV mounts the volume on /flash, makes it the root and moves the
# boot volume to the volume's /private/preboot, then mounts the second container -- the OS cryptex -- on
# the boot volume's empty Cryptexes/OS and the third -- Apple's App cryptex as it is -- on Cryptexes/App:
# /private/preboot/Cryptexes/OS and App, where the volume's own /System/Cryptexes/OS and App point and
# where Darwin grafts the cryptexes (src/init.c, flash_root; the kernel's apfs takes "/dev/md0,c=1" and
# "c=2", and bsd/vm/vm_unix.c takes a shared cache from Cryptexes/OS). CRYPTEX_IMAGE=FILE:
# Apple's own image of the cryptex as it is instead of this one remade (2.6 GB against 1 GB: too much
# for the phone's memory beside Darwin, not for QEMU's). Upload it with `xl ramdisk userland/flashboot.apfs`.
# CRYPTEXES=flash: the boot volume alone (20 MB) -- the cryptexes are Apple's images as they are on the
# flash, in darwin right after the Darwin volume (../tools/darwin-write.py put them there), and init mounts
# them from there, the same containers 1 and 2 of the root's own device.
if [ -n "$FLASHBOOT" ] && [ -f $CACHE/dyld_shared_cache_arm64 ]; then
	rm -rf flashboot flashboot.os
	mkdir -p flashboot/sbin flashboot/redwood flashboot/dev flashboot/flash flashboot/Cryptexes/OS flashboot/Cryptexes/App
	cp obj/stage0 flashboot/sbin/launchd
	# the OS cryptex, and the shared cache in it, only where this image will carry it:
	# with CRYPTEXES=flash the cryptexes are read from the phone's flash and this tree is
	# built and thrown away unused. The guard ends with the cache: everything after it goes
	# into the boot volume, which every recipe carries, flash cryptexes included
	if [ "$CRYPTEXES" != flash ]; then
		if [ -d $DARWIN/cryptex ]; then linkcopy $DARWIN/cryptex flashboot.os; else mkdir -p flashboot.os; fi
		D=flashboot.os/System/Library/Caches/com.apple.dyld
		mkdir -p $D
		for f in $CACHE/dyld_shared_cache_arm64*; do
			case "$f" in *.symbols) continue ;; esac
			# -f: a cryptex fetched with the cache already in it would otherwise stop the build
			ln -f "$f" $D/
		done
	fi
	# the audio DSP's firmware and the speaker amplifiers' configuration, as in the system image's /fw: the kernel
	# reads the firmware as soon as there is a root (this image, adsp=1), the configuration maybe later -- by then
	# from the Darwin volume's /fw, which src/init.c (flash_root) binds to this
	if [ -f ../fw-audio/adsp.mdt ]; then
		mkdir -p flashboot/fw
		cp ../fw-audio/adsp.mdt ../fw-audio/adsp.b0[2-9] ../fw-audio/adsp.b[1-9][0-9] flashboot/fw/
	fi
	if [ -f ../fw-audio/aw882xx_acf.bin ]; then
		mkdir -p flashboot/fw
		cp ../fw-audio/aw882xx_acf.bin flashboot/fw/
	fi
	# the package manager's prefix, when tools/mk-jb.sh has fetched one: /jb of the boot volume, which is
	# /private/preboot/jb once the Darwin volume is the root -- the volume where a rootless jailbreak keeps its
	# Procursus on an iPhone as well; init grafts it onto /var/jb (src/init.c, mount_writable)
	if [ -d ../jb/root/var/jb ]; then
		cp -a ../jb/root/var/jb flashboot/jb
		mkdir -p flashboot/jb-rw        # where init mounts the prefix's writable copy (src/init.c)
		# and what Sileo runs from /bin, for init to put over the Darwin volume's /bin (see the system image below)
		mkdir -p flashboot/jb-bin
		for c in $SILEO_BIN; do
			ln -s /var/jb/usr/bin/$c flashboot/jb-bin/$c
		done
		echo "  the package manager's prefix: $(du -sh flashboot/jb | cut -f1) as /jb of the boot volume"
	fi
	python3 ../tools/apfs/mkapfs.py -z --plain fw -o flashboot.boot.apfs Boot=flashboot | tail -1
	[ -z "$CHECK" ] || ../tools/apfs/check-image.sh flashboot.boot.apfs Boot=flashboot
	# the third container: Apple's App cryptex as it is (10 MB; unpack.sh), for the boot volume's Cryptexes/App
	APP=""
	[ -f $DARWIN/cryptex-app.dmg ] && APP=$DARWIN/cryptex-app.dmg
	if [ "$CRYPTEXES" = flash ]; then
		mv flashboot.boot.apfs flashboot.apfs
	elif [ -n "$CRYPTEX_IMAGE" ]; then
		cat flashboot.boot.apfs "$CRYPTEX_IMAGE" $APP > flashboot.apfs
	else
		python3 ../tools/apfs/mkapfs.py -z -o flashboot.os.apfs OS=flashboot.os | tail -1
		[ -z "$CHECK" ] || ../tools/apfs/check-image.sh flashboot.os.apfs OS=flashboot.os
		cat flashboot.boot.apfs flashboot.os.apfs $APP > flashboot.apfs
		rm -f flashboot.os.apfs
	fi
	rm -rf flashboot flashboot.os flashboot.boot.apfs
	echo "flashboot.apfs: $(( $(stat -c %s flashboot.apfs) / 1048576 )) MB"
fi

# --- the system image -----------------------------------------------------------------------------
x55_efs_source=${MUNCH_EFS_DIR:-../fw-modem/efs-dump}   # the kit: ../fw-efs
x55_efs_args=()
mav17_source=
if [ "${MUNCH_COMMCENTER:-0}" = 1 ] && is_munch && [ -z "$FLASHBOOT" ] && [ -d ../fw-baseband/Mav17 ]; then
	mav17_source=../fw-baseband/Mav17
fi
# MUNCH_EFS=1: the phone's own X55 EFS (fw-modem/efs-dump, read only) goes into this PRIVATE image; never share it
if [ "${MUNCH_EFS:-0}" = 1 ] && is_munch && [ -z "$FLASHBOOT" ] && [ -d ../fw-modem/sdx55m ] &&
    { [ -e "$x55_efs_source" ] || [ -L "$x55_efs_source" ]; }; then
	x55_efs_args=(--efs-source "$x55_efs_source")
fi
sapd_source=
if [ -n "${SAPD_DIR:-}" ] && [ -x "$SAPD_DIR/sapd-ios" ] && [ -d "$SAPD_DIR/sap-cache/apple-assets-v2" ]; then
	sapd_source=$SAPD_DIR
fi
if [ -f $DARWIN/system.manifest ] && [ -f $CACHE/dyld_shared_cache_arm64 ] &&
	{ [ ! -f system.apfs ] || [ obj/stage0 -nt system.apfs ] || [ $DARWIN/system.manifest -nt system.apfs ] ||
	  { is_munch && [ build.sh -nt system.apfs ]; } ||
	  [ $DARWIN/cryptex -nt system.apfs ] || [ $DARWIN/cryptex-app -nt system.apfs ] ||
	  { [ -x root/bin/ipainstall ] && [ obj/IPAInstaller -nt system.apfs ]; } ||
	  { [ -d ../fw-modem/sdx55m ] && { [ ../fw-modem/sdx55m -nt system.apfs ] ||
	    [ ../devices/munch/sdx55m-sahara.txt -nt system.apfs ] || [ ../devices/munch/stage-x55.py -nt system.apfs ]; }; } ||
	  { [ "${#x55_efs_args[@]}" -ne 0 ] && { [ ! -f obj/system-x55-efs ] ||
	    [ "$x55_efs_source" -nt system.apfs ] || [ "$x55_efs_source/efs1.bin" -nt system.apfs ] ||
	    [ "$x55_efs_source/efs2.bin" -nt system.apfs ] || [ "$x55_efs_source/efs3.bin" -nt system.apfs ]; }; } ||
	  { [ "${#x55_efs_args[@]}" -eq 0 ] && [ -f obj/system-x55-efs ]; } ||
	  { [ -n "$sapd_source" ] && { [ ! -f obj/system-sapd ] || [ "$sapd_source/sapd-ios" -nt system.apfs ]; }; } ||
	  { [ -z "$sapd_source" ] && [ -f obj/system-sapd ]; } ||
	  [ -n "$mav17_source" ] || [ -e obj/system-mav17 ] ||
	  [ -n "$SYSTEM" ] || [ "${MUNCH_VOICE:-0}" = 1 ]; }; then
	(
	trap 'rm -rf sysroot; if [ -n "$system_temp" ]; then rm -f "$system_temp"; fi' EXIT
	system_temp=
	# what sysimage/select-system.py has chosen since sysimage/rootfs was extracted is not in it, and would not be
	# in the image either (so it was once with the audio plug-ins and the system's sounds: Darwin found no
	# speaker and played nothing, though our device was there and the kernel's side worked)
	if [ -f $DARWIN/.done-rootfs ] && [ $DARWIN/select-system.py -nt $DARWIN/.done-rootfs ]; then
		echo "build.sh: sysimage/select-system.py has changed since sysimage/rootfs was extracted: run KEEP=1 sysimage/unpack.sh" >&2
		exit 1
	fi
	rm -rf sysroot
	linkcopy $DARWIN/rootfs sysroot                   # hard links or clones: no copies of the 0.5 GB
	if [ -n "$mav17_source" ]; then
		# Based on xiongnemo/hakios-alioth 0641051, e9eafc6 and a383a27.
		# BBUpdater needs loose files. The preboot key is the loader's hash.
		bb_hash=726564776F6F64$(printf '%082d' 0)
		bb_hash_lower=$(printf '%s' "$bb_hash" | tr 'A-F' 'a-f')
		bb_path=usr/local/standalone/firmware/Baseband/Mav17
		bb_preboot="sysroot/private/preboot/$bb_hash/$bb_path"
		rm -rf "sysroot/$bb_path" "$bb_preboot"
		mkdir -p "sysroot/$bb_path" "$bb_preboot"
		cp -R "$mav17_source/." "sysroot/$bb_path/"
		python3 ./stage-mav17.py "sysroot/$bb_path"
		linkcopy "sysroot/$bb_path/." "$bb_preboot/"
		if [ ! -e "sysroot/private/preboot/$bb_hash_lower" ]; then
			ln -s "$bb_hash" "sysroot/private/preboot/$bb_hash_lower"
		fi
	fi
	# CommCenter finds a SIM's carrier bundle by an MCC-MNC link beside the bundles (as alioth's link for its own SIM).
	# The 20F66 image ships the bundles but none of those links, so the APN came up empty or from the modem. Link every
	# MCC-MNC a bundle lists in its own SupportedSIMs to that bundle, and nothing else: a SIM linked to another carrier's
	# bundle is taken as roaming.
	if [ "${MUNCH_COMMCENTER:-0}" = 1 ] && is_munch; then
		python3 - "sysroot/System/Library/Carrier Bundles/iPhone" <<'PY'
import os, plistlib, sys
root = sys.argv[1]
claims = {}
for name in sorted(os.listdir(root)):
    path = os.path.join(root, name)
    if not name.endswith(".bundle") or os.path.islink(path):
        continue
    try:
        with open(os.path.join(path, "carrier.plist"), "rb") as f:
            sims = plistlib.load(f).get("SupportedSIMs", [])
    except (OSError, plistlib.InvalidFileException):
        continue
    for sim in map(str, sims):
        if sim.isdigit():
            claims.setdefault(sim, set()).add(name)
made = 0
for sim, names in claims.items():
    if len(names) == 1 and not os.path.lexists(os.path.join(root, sim)):
        os.symlink(names.pop(), os.path.join(root, sim))
        made += 1
print(f"build.sh: {made} carrier bundle links from the bundles' own SupportedSIMs")
PY
	fi
	if [ "${#STAGED_JOBS[@]}" -ne 0 ]; then
		mkdir -p "sysroot/${callservicesd%/*}"
		rm -f "sysroot/$callservicesd"
		install -m 0755 "obj/munch-voice/$callservicesd" "sysroot/$callservicesd"
	fi
	# launchd must load our choice of jobs, not all 500 that Darwin has
	rm -rf sysroot/System/Library/LaunchDaemons sysroot/System/Library/NanoLaunchDaemons \
		sysroot/System/Library/LaunchAngels sysroot/System/Library/xpc/launchd.plist
	ln -s /redwood/LaunchDaemons sysroot/System/Library/LaunchDaemons
	mkdir -p sysroot/redwood sysroot/sbin
	# where the kernel mounts the Darwin root container off the phone's flash (boot-arg apfs_volume=):
	# Darwin has no /System/Volumes, and nothing can make a directory in this image once it is built
	mkdir -p sysroot/System/Volumes/Darwin
	# the applications Darwin installs on its first boot are system applications here (see select-system.py)
	if [ -d sysroot/private/var/staged_system_apps ]; then
		mv sysroot/private/var/staged_system_apps/* sysroot/Applications/
		rm -rf sysroot/private/var
	fi
	mv sysroot/sbin/launchd sysroot/sbin/launchd.darwin
	cp obj/stage0 sysroot/sbin/launchd
	# the applications' frame rate: on a phone CoreAnimation holds every process to 60 frames a second unless its
	# bundle says CADisableMinimumFrameDurationOnPhone, which no application of an iPhone X's system does; the panel
	# here runs at 120 (IOMFBDisplayRefresh, MiniIOMobileFramebuffer.cpp). New files, not edits: sysroot's are links
	python3 mkhighrate.py sysroot
	if [ "${MUNCH_COMMCENTER:-0}" = 1 ] && [ "${MUNCH_VOICE:-0}" = 1 ]; then
		# As on UMI, let Phone participate in the system CallKit lifecycle.
		python3 - sysroot/Applications/MobilePhone.app/Info.plist <<'PYTHON'
import plistlib
import sys
from pathlib import Path

path = Path(sys.argv[1])
data = path.read_bytes()
info = plistlib.loads(data)
modes = info.setdefault("UIBackgroundModes", [])
if "voip" not in modes:
    modes.append("voip")
    mode = path.stat().st_mode & 0o777
    path.unlink()
    path.write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_BINARY if data.startswith(b"bplist") else plistlib.FMT_XML))
    path.chmod(mode)
PYTHON
	fi
	# ... and applications from ../apps/*.app (git-ignored: other people's builds, e.g. xiongnemo/ios-system-check's
	# SystemCheck.app for the sensors, GPU and motion): system applications, which LaunchServices finds by walking
	# /Applications at every boot
	for app in ../apps/*.app; do
		[ -d "$app" ] && rm -rf "sysroot/Applications/${app##*/}" && cp -R "$app" sysroot/Applications/
	done
	if [ -x root/bin/ipainstall ]; then
		installer=sysroot/Applications/IPAInstaller.app
		rm -rf "$installer"
		mkdir -p "$installer"
		cp obj/IPAInstaller src/installer/Info.plist "$installer/"
		cp -R src/installer/en.lproj src/installer/zh-Hans.lproj "$installer/"
		printf 'APPL????' > "$installer/PkgInfo"
	fi
	# the audio DSP's firmware, the phone's own from ../fw-audio (never in the repository), where the kernel reads
	# it once the root is mounted (drivers/audio/hakios.adsp.c, adsp=1): 20 MB that do not fit beside GL=1 in the small image
	if [ -f ../fw-audio/adsp.mdt ]; then
		mkdir -p sysroot/fw
		cp ../fw-audio/adsp.mdt ../fw-audio/adsp.b0[2-9] ../fw-audio/adsp.b[1-9][0-9] sysroot/fw/
	fi
	# the POCO F4's sensor DSP firmware, its own /vendor/firmware_mnt/image/slpi.* from ../fw-sensors/slpi (never in the
	# repository), read by devices/munch/drivers/sensors (slpi=1) once the root is mounted: 7.6 MB
	if [ -f ../fw-sensors/slpi/slpi.mdt ]; then
		mkdir -p sysroot/fw
		cp ../fw-sensors/slpi/slpi.mdt ../fw-sensors/slpi/slpi.b[0-9][0-9] sysroot/fw/
	fi
	# MPSS firmware is much too large for the small boot image. Keep it in the system APFS,
	# only when explicitly requested, after checking every loadable segment against this DTB.
	# This stages the files; a separate XNU MPSS driver is still required to start the modem.
	if ! is_munch && [ "${MODEM:-0}" = 1 ]; then
		[ -f ../fw-modem/modem.mdt ] || { echo "build.sh: MODEM=1 needs ../fw-modem/modem.mdt" >&2; exit 1; }
		../devices/redwood/tools/modem_firmware.py --dtb ../devices/redwood/prebuilt/device-tree.dtb --firmware-dir ../fw-modem \
			--node /soc/qcom,mss@4080000 >/dev/null
		mkdir -p sysroot/fw
		cp ../fw-modem/modem.mdt ../fw-modem/modem.b[0-9][0-9] sysroot/fw/
		# ... and the firmware partition's image/ (its mcfg configurations and the registry's *.jsn, pulled from
		# the phone's /vendor/firmware_mnt/image into ../fw-modem/image), which the modem reads over TFTP (hakios.mpss.c)
		if [ -d ../fw-modem/image ]; then
			rm -rf sysroot/fw/image && cp -R ../fw-modem/image sysroot/fw/image
		fi
	fi
	# the POCO F4's external modem, a Snapdragon X55 (devices/munch/drivers/modem/hakios.munch_modem.c): the images its boot
	# loader asks for over MHI, the ROM's own from ../fw-modem/sdx55m (devices/munch/pull-firmware.sh; never in the repository)
	if [ -d ../fw-modem/sdx55m ]; then
		# Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/build.sh), MIT.
		python3 ../devices/munch/stage-x55.py ../devices/munch/sdx55m-sahara.txt ../fw-modem/sdx55m \
		    sysroot/fw/sdx55m "${x55_efs_args[@]}"
		# ... and the firmware partition's image/ (its modem_pr/mcfg carrier configurations), which the X55 reads over TFTP
		# (hakios.munch_x55.c; fw-modem/image, pulled read only from the phone's /vendor/firmware_mnt/image)
		if [ -d ../fw-modem/image ] && { is_munch || [ "${MODEM:-0}" != 1 ]; }; then
			rm -rf sysroot/fw/image && cp -R ../fw-modem/image sysroot/fw/image
		fi
	fi
	# ... and the speaker amplifiers' configuration, the phone's /vendor/etc/aw882xx_acf.bin (drivers/audio/hakios.speaker.c,
	# for sound=3): Android's own register values, which are not in the repository either
	if [ -f ../fw-audio/aw882xx_acf.bin ]; then
		mkdir -p sysroot/fw
		cp ../fw-audio/aw882xx_acf.bin sysroot/fw/
	fi
	# ... or the POCO F4's TFA9874s' (devices/munch/drivers/audio/hakios.munch_amp.c): its /vendor/firmware/tfa98xx.cnt
	if [ -f ../fw-audio/tfa98xx.cnt ]; then
		mkdir -p sysroot/fw
		cp ../fw-audio/tfa98xx.cnt sysroot/fw/
	fi
	# the package manager's prefix, when tools/mk-jb.sh has fetched one: the Procursus bootstrap with
	# Sileo in it, as /jb. It cannot live at /var/jb in the image -- /private/var is a memory
	# filesystem made afresh at every boot -- so init copies it there (src/init.c, copy_tree).
	if [ -d ../jb/root/var/jb ]; then
		rm -rf sysroot/jb
		cp -a ../jb/root/var/jb sysroot/jb
		# the applications of the prefix are system applications here: LaunchServices builds its
		# database afresh at every boot by walking /Applications, which is how their icons appear
		for app in sysroot/jb/Applications/*.app; do
			[ -d "$app" ] && cp -a "$app" sysroot/Applications/
		done
		# Sileo moves, copies and removes files as root with /bin/mv, /bin/cp, /bin/rm, /bin/mkdir and
		# /bin/chmod -- where a jailbreak with a writable root keeps them -- and Darwin's /bin has df and ps
		# alone: every one of those spawns failed with nothing said, and the package it had downloaded never
		# reached apt's archives ("Unable to fetch some archives"). The prefix's own programs, by those names.
		for c in $SILEO_BIN; do
			ln -sf /var/jb/usr/bin/$c sysroot/bin/$c
		done
		echo "  the package manager's prefix: $(du -sh sysroot/jb | cut -f1) as /jb (init puts it at /var/jb)"
	fi
	# our audio device, where the audio server looks for such plug-ins (and for no others: Apple's are left out)
	mkdir -p sysroot/System/Library/Audio/Plug-Ins/HAL
	ln -s /redwood/lib/HakiosAudio.driver sysroot/System/Library/Audio/Plug-Ins/HAL/HakiosAudio.driver
	# the plug-in Metal opens when the accelerator names it (metal_driver=hakios with nonzero metal)
	rm -rf sysroot/usr/local/redwood
	[ -d big ] && mkdir -p sysroot/usr/local && cp -a big sysroot/usr/local/redwood
	if [ -n "${SAPD_DIR:-}" ] && [ -x "$SAPD_DIR/sapd-ios" ] && [ -d "$SAPD_DIR/sap-cache/apple-assets-v2" ]; then
		mkdir -p sysroot/usr/local/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2
		install -m 0755 "$SAPD_DIR/sapd-ios" sysroot/usr/local/sapd
		install -m 0644 "$SAPD_DIR"/sap-cache/apple-assets-v2/* sysroot/usr/local/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/
		echo "build.sh: sapd + SAP cache placed at /usr/local/sapd"
	fi
	mkdir -p sysroot/System/Library/Extensions
	[ -d root/lib/HakiosMetal.bundle ] && ln -sfn /redwood/lib/HakiosMetal.bundle sysroot/System/Library/Extensions/HakiosMetal.bundle
	# (2026-12-13, alioth 678f84d) the port's Metal plug-in where Metal's own discovery looks (the only folder it takes):
	# with the boot-arg metal_plugin=1 the kernel's accelerator names "AliothMetal" (src/alioth_metal_plugin.m). A link
	# into the root disk, as the audio device's; a root without the Metal driver leaves it dangling, and Metal then finds
	# no bundle and no device -- as without the boot-arg.
	ln -sfn /redwood/lib/AliothMetal.bundle sysroot/System/Library/Extensions/AliothMetal.bundle
	# the OS cryptex: on a device a separate volume grafted at /System/Cryptexes/OS. It holds the dyld
	# shared cache (dyld looks there first) and a few libraries and resources outside the cache.
	mkdir -p sysroot/System/Cryptexes
	if [ -d $DARWIN/cryptex ]; then linkcopy $DARWIN/cryptex sysroot/System/Cryptexes/OS; fi
	# the App cryptex, the same way: Safari's daemons (eight launchd jobs run them from there), its settings and
	# the bundles around it, which the root's links reach (System/Library/PreferenceBundles/MobileSafariSettings.bundle...)
	if [ -d $DARWIN/cryptex-app ]; then linkcopy $DARWIN/cryptex-app sysroot/System/Cryptexes/App; fi
	D=sysroot/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld
	mkdir -p $D
	for f in $CACHE/dyld_shared_cache_arm64*; do
		case "$f" in *.symbols) continue ;; esac     # symbolication data, never mapped
		# -f: a cryptex fetched with the cache already in it would otherwise stop the build
		ln -f "$f" $D/
	done
	system_manifest=$DARWIN/system.manifest
	if is_munch; then
		# Unlink just these application bundles from the staging copy, after all apps have been staged.
		rm -rf sysroot/Applications/Sidecar.app "sysroot/Applications/Feedback Assistant iOS.app"
		# mkapfs restores manifest-only directories and symlinks, so omit those same bundles there.
		awk -F '\t' '$4 !~ /^Applications\/(Sidecar|Feedback Assistant iOS)\.app(\/|$)/' \
			"$system_manifest" > obj/system.manifest
		system_manifest=obj/system.manifest
		# Based on thyids/hakios-xiaomi-munch 908d271. Fill in English non-string
		# resources missing from the Simplified Chinese localizations (ZH_IME=1 only:
		# each linked file is written again into the RAM system image).
		[ "${ZH_IME:-0}" = 1 ] && python3 - sysroot <<'PYTHON'
import os
import sys

linked = 0
for root, dirs, files in os.walk(sys.argv[1]):
    english = os.path.join(root, 'en.lproj')
    has_english = 'en.lproj' in dirs and not os.path.islink(english)
    if not has_english and not any(name.endswith('.loctable') for name in files):
        continue
    fallback = []
    if has_english:
        with os.scandir(english) as resources:
            fallback = [entry for entry in resources
                        if entry.is_file(follow_symlinks=False)
                        and not entry.name.endswith(('.strings', '.stringsdict'))]
    for locale in ('zh_CN.lproj', 'zh-Hans.lproj'):
        localized = os.path.join(root, locale)
        if os.path.islink(localized):
            continue
        os.makedirs(localized, exist_ok=True)
        for entry in fallback:
            try:
                os.link(entry.path, os.path.join(localized, entry.name))
            except FileExistsError:
                continue
            linked += 1
print(f'zh_CN: linked {linked} fallback resources')
PYTHON
	fi
	# zlib where it saves room, as Apple keeps the root (a small file whole in its attribute): 5.4 GB of
	# files in 2.5 GB, what fits into the phone's RAM beside Darwin
	set -o pipefail
	if [ -f sysroot/fw/sdx55m/mdm1m9kefs1.bin ] || [ -n "$mav17_source" ]; then
		# A private image is published atomically with mode 0600. A later flash build regenerates it.
		system_temp=$(mktemp .system-x55.XXXXXX)
		[ ! -f sysroot/fw/sdx55m/mdm1m9kefs1.bin ] || touch obj/system-x55-efs
		[ -z "$mav17_source" ] || touch obj/system-mav17
		python3 ../tools/apfs/mkapfs.py -z -o "$system_temp" "System=sysroot,manifest=$system_manifest" | tail -1
		mv -f "$system_temp" system.apfs
	else
		python3 ../tools/apfs/mkapfs.py -z -o system.apfs "System=sysroot,manifest=$system_manifest" | tail -1
	fi
	[ -f sysroot/fw/sdx55m/mdm1m9kefs1.bin ] || rm -f obj/system-x55-efs
	[ -n "$mav17_source" ] || rm -f obj/system-mav17
	if [ -f sysroot/usr/local/sapd ]; then touch obj/system-sapd; else rm -f obj/system-sapd; fi
	[ -z "$CHECK" ] || ../tools/apfs/check-image.sh system.apfs "System=sysroot,manifest=$system_manifest"
	)
fi
