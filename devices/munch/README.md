# POCO F4 (munch, Snapdragon 870 / SM8250-AC)

HakiOS on the Xiaomi POCO F4: the XNU kernel with the iOS 16.5 user space, started from RAM with
`fastboot boot`. Nothing is flashed and no partition of the phone is written; a reboot brings Android back
as it was. This is a bring-up for people who want to work on it, not a system for daily use.

Status as of 30 November 2026. "Works" means seen working on the phone, not only built.

## What works

| Part | State | Notes |
|---|---|---|
| Boot | works | Mu-Silicium UEFI and the loader by `fastboot boot`, the system image uploaded to RAM (about 100 s for 2.5 GB); several kernels in one loader session without uploading again |
| Display | works | 1080 x 2400 at 120 Hz by default in the kit (`panel_hz=120 fb_hz=120 fb_back=1`; `PANEL_HZ=60` for 60 Hz), with the camera hole kept black. The MDP runs at 400 MHz with MMCX, MC0 and SH0 voted through RPMh. Settings and Control Center change the physical brightness, smooth over the whole slider (11 bits). The panel switches to 120 Hz once early in the kernel's start, which can show as one flicker. The brightness comes back after a lock. Night Shift works; `fb_night=N` shows N percent of its tint (65 by default). It sleeps when blanked and wakes with the power key |
| Touch | works | FocalTech FT3658U on SPI, 10 fingers |
| Buttons | works | power and volume |
| CPU | works | all 8 cores; each group's clock follows its load (`cpugov`, like schedutil with the device tree's frequency tables): idle 883 / 825 / 844 MHz, up to 1804 / 2419 / 2745 MHz; lower caps while the screen is off |
| GPU | works | Adreno 650 through Mesa (OpenGL ES), the default; the clock follows the load between 305 and 670 MHz (`gpu_dcvs`). System Check's GPU tab: 82 of 83 on the first run after boot (`scenekit.default` is short of 30 frames a second), 83 of 83 when run again |
| Metal | works | with `metal=1` installed apps get a Metal device through Mesa (adapted from [xiongnemo/hakios-alioth](https://github.com/xiongnemo/hakios-alioth)); System Check's Metal tab (98 tests, built from source at 580e9ec): 94 pass, 3 skipped, 1 fails by design (`metal.services`). The desktop stays on OpenGL ES |
| Wi-Fi | works | QCA6390 on PCIe 0 with the phone's own firmware; joins a network from Settings |
| Sound | works | both speakers (TFA9874) through the audio DSP |
| Haptics | works | Awinic AW86927 |
| Sensors | works | the sensor DSP (`slpi=1`): ambient light, accelerometer, gyroscope, compass and rotation; CoreMotion and Compass answer. Auto-Brightness drives the panel (`AppleARMBacklight` and the light code are hakios-alioth's); the slider does not follow it, as there. `bl_auto_pct` scales it |
| Battery | works | level, voltage, current and temperature from the fuel gauge, shown in the status bar. Charging works with `munch_charge=1` (19 November, RAM test): the PM8150B charger's watchdog is petted (its bite stopped charging before), and on a wall charger or charging port the input limit goes to 1500 mA and the battery current to 1800 mA, only through the charger channels this system owns. On a wall charger the level rose from 55 to 58 % in about 5 minutes; from a computer's port (500 mA) it charges slowly. `munch_charger_look=1` prints the charger's registers once, read only |
| Auto-Lock | works | the kernel follows the Settings timeout via SpringBoard. Changing 1 Minute to 30 Seconds took effect in the same RAM session and locked after 30 s of inactivity. Dimming before lock is still open |
| Sileo | works | with the `JB=1` image (Procursus bootstrap); SSH is installed but not tried |
| IPA Installer | works | installs an app from a file picked with Choose File |
| Camera | partial | OV64B40 wide and IMX596 front previews work in Camera.app, switching included; the first frame came about 0.8 s (front) and 2.5 s (wide) after the start on 30 November. PLL0 is held up by an RPMh vote (MX at SVS_L1, MMCX at NOM; the levels are from the munch Android kernel). Only the SMMU match registers the hypervisor took are given back at the end. DW9800V autofocus is driven; OIS and exposure compensation are unverified. The OV8856 ultra-wide answers the ID probe; the iPhone X camera configuration exposes wide and front only |
| Flashlight | works | Control Center switches the PM8150L torch on and off and adjusts its level (`munch_torch=3`). The switching sequence, the hardware safety timer off included, is hakios-alioth's; no software time limit (`torch_max_s` sets one). A fault, 45 °C at the battery or the PMIC's temperature alarm puts it out |
| Thermal | partial | 25 sensors read; the prime core and the GPU are slowed when hot; the stop at 105 degrees has not been seen |
| Microphone | works | WCD938x ADC1 over SoundWire into decimator 0 (`mic=4`): Voice Memos records |
| Cellular | partial | The X55 enters mission mode over PCIe 2, and both SIMs registered on LTE in the supplied RAM boot evidence. SpringBoard showed signal and operator. The dual-subscription provider, stock Cellular pane, Control Center status, and alternate line 2 signal query still need a RAM boot check. The MHI host and Sahara are from [hackios-op8pro](https://github.com/dekefake/hackios-op8pro). |
| Bluetooth | works | QCA6390 on QUP0 SE6, on by default (`munch_bt=4`, bluetoothd and BlueTool in the standard image). Earbuds and speakers pair and connect from Settings and play A2DP (AAC-LC, 460800 baud). The kit takes iOS's audio plug-in from the user's own IPSW (`munch_bt_audio=1`). CoreBluetooth discovery is still open |
| Tap to Wake | works | a double tap wakes the locked screen when **Settings > Accessibility > Touch > Tap to Wake** is on (`touch_wake=3`, 11 December RAM test) |
| Deep sleep | not yet | idle cores wait in WFI; no power collapse, no system suspend |
| Passcode, Apple ID, Face ID | not yet | there is no Secure Enclave |
| Persistent data | by design not | everything lives in RAM; a reboot loses it |

Known problems: the music panel on the lock screen flickers (its process, MediaRemoteUI, crashes and is
started again); a tear line can show while things move fast; a run that ends on a core other than the boot
core used to hang and is believed fixed.

Early reset: before commit 23eb6c1 some boots reset to Android about 6 to 12 seconds after the kernel's start. The camera
tries four SMMU match registers, the hypervisor takes two, and the end of a camera stream used to write all four back,
over a driver that had taken one of the other two since: in the boot whose log reached the end, the sound's (stream
0x1801). With the fix 21 boots on 30 November, watched for 5 minutes each, all stayed up, some of them in the same order.

## What you need

- A POCO F4 with an unlocked bootloader, USB debugging on, and a PC with adb and fastboot.
- The iOS 16.5 (20F66) IPSW for the iPhone X, which the build takes the user space from. It is not in
  this repository and must not be added to it.
- The phone's own firmware, taken from your own phone by `devices/munch/pull-firmware.sh` into `fw-*/`
  (GPU, Wi-Fi, Bluetooth, audio DSP, haptics, camera tables, modem). It is the vendor's: never commit it.
- The UEFI binaries from your own phone's `xbl`, put under `devices/munch/uefi/files/Binaries/` (`devices/munch/uefi/apply.sh` builds the UEFI with them).

## Running it

The easy way is the [munch kit](kit/README.md) (1.2 is the latest). From this source:

```sh
make munch_defconfig DEVICE=munch
make kernel JOBS=12
(cd userland && GL=1 REST=1 ./build.sh)
./xl ramdisk userland/system.apfs      # once per loader session
XL_SECS=1800 ./xl run                  # the kernel's arguments come from the .config
```

`tools/mk-winboot.sh` makes a folder with `boot-ios.bat` for starting it from Windows without WSL.
The general guide is `docs/getting-started/`; every kernel argument is in `docs/boot-args.md`.

### Cellular in RAM

Use the Munch kernel configuration and build the iOS 16.5 RAM image from
source with `HAKIOS_DEVICE=munch SYSTEM=1 TELEPHONY=1`. Add the selected
arguments once to the working RAM boot line.

| Profile | Arguments | Extra image options |
| --- | --- | --- |
| SIM and signal | `munch_modem=7 munch_modem_sim=1 baseband=1` | |
| SIM and data | `munch_modem=7 munch_modem_sim=1 baseband=1 munch_modem_data=1` | `MUNCH_DATA=1` |
| SIM, data, SMS and calls | `munch_modem=7 munch_modem_sim=1 baseband=1 munch_modem_data=1 munch_modem_sms=1 munch_modem_voice=1 munch_modem_voice_audio=1 adsp=1 sound=4 mic=4` | `MUNCH_DATA=1 MUNCH_SMS=1 MUNCH_VOICE=1` |

`baseband=1` is the separate loader option that exposes cellular
capability to iOS. The SIM profile uses the stock Settings > Cellular pane.
With the data profile, `munch_cell_page=1` selects the HakiOS page for that
RAM session. Keep `/private/var` in RAM and use the local iOS 16.5
extraction and audio inputs required by the existing SMS and call builds.

### CPU composition at 120 Hz

Put `fb_back=1 panel_hz=120 fb_hz=120 fb_direct=1` early in the payload command line, before longer app and driver
options. With a matching loader, `fb_back=1` reserves a RAM slot in EFI and flips complete CPU-composited frames on
the panel's TE. Direct scan-out still uses CoreAnimation's surfaces. If no suitable slot is available, the kernel
logs the fallback to the boot framebuffer. The default `fb_back=0` keeps the existing display path at either rate.

Third-party app notification authorization is denied without a prompt by default.
Pass `notify_ask=1` to restore the prompt. AssistiveTouch's Home uses the existing Home
button input when its native HID device is unavailable. Pass `at_home=0` to disable the fallback.

With `wifi=1`, Wi-Fi uses HE on access points that support it. Pass `wifi_he=0` to use legacy
association. The PCIe WLAN-off request waits up to 300 ms for a firmware reply. Use
`wifi_off_wait=N` for a different wait of up to 10,000 ms, or `wifi_off_wait=0` for the full timeout.

## Idle wakeups

`idle_set=1` enables the measured idle intervals from the reference port.
An explicit argument overrides the preset, including zero. For example,
`idle_set=1 bt_idle=0` keeps the Bluetooth bridge on its baseline cadence.
The preset itself is off by default. Munch's event-driven torch driver
reports `torch_idle` when selected and already stops monitoring once dark.

## Bluetooth in RAM

For a regular RAM image, build from source with
`MUNCH_BT_AUDIO=1 bash userland/build.sh`. The build takes the signed Bluetooth
HAL from the local iOS 16.5 `sysimage/rootfs.dmg`. Boot with
`wifi=1 munch_bt=4 munch_bt_audio=1` to make it available alongside the speaker HAL.
With `munch_bt_rfr=1`, the UART receiver uses its FIFO watermark for flow control.
Test that option separately after pairing and playback work.

### Bluetooth test image

Build the munch kernel and the small userland tree first, then run
`bash tools/munch-bt-test-image.sh`. The script builds
`logs/munch-bt-ios/ios-bluetooth-payload.bin` for `munch_bt=3` and embeds the
small APFS with the QCA6390 firmware, the stock Bluetooth launch jobs, and a
CoreBluetooth scan probe. Use the existing `userland/system.apfs` as the
resident system image. Start the first test from a fresh Mu-Silicium boot.

The first builds reached CoreBluetooth state 5 about 50 seconds after kernel start.
The 14 November build starts Bluetooth after Wi-Fi radio bring-up and logged
`iOS H4BC transport ready` in the first 12-second snapshot. That build caused
severe system lag. An idle wait in the UART worker builds but is untested. The controller accepts legacy BLE scan
parameters, start and stop, and sends advertising events. The CoreBluetooth
probe received zero devices. Classic discovery in Settings connected TWS
earbuds and opened an AAC-LC A2DP streaming channel.
Use `MUNCH_BT_AUDIO=1` to stage the stock Bluetooth audio plug-in from your own
local `sysimage/rootfs.dmg`. `MUNCH_BT_MODE=4` selects the experimental 460800
baud bridge, verified on the phone with AAC-LC playback. Mode 3 retains the
115200 baud baseline. `MUNCH_BT_SCAN=0` leaves out the automatic scan probe
and verbose Bluetooth daemon logs.
The image returns to the loader after five minutes. Previous warm kernel
restarts sometimes hung while configuring the UART.

## Rules of this port

- Only `fastboot boot` and RAM. No `fastboot flash`, no writes to any partition.
- The modem's file systems, when cellular gets that far, are to be served read-only, with the modem's
  writes kept in memory.
- Serial numbers, MAC addresses, IMEI and firmware stay out of the repository.

---

The rest of this file was made by `tools/new-device.py` from the phone's device tree.

## The device tree's numbers

Made by `tools/new-device.py` on 2026-11-06, from the file munch-live.dtb. Edit it as the port goes.

| What | Value |
|---|---|
| Board (the tree's `model`) | Qualcomm Technologies, Inc. xiaomi munch |
| Compatible | `qcom,kona-mtp qcom,kona qcom,mtp` |

## The SoC addresses

No reference tree to compare with (devices/redwood/prebuilt/device-tree.dtb is missing).

| Argument | Value | Against the reference |
|---|---|---|
| `soc_ipa_base` | `0x1e40000` |  |
| `soc_gsi_base` | `0x1e04000` |  |
| `soc_ipcc` | `0x408000` |  |
| `soc_aoss` | `0xc300000` |  |
| `soc_rsc` | `0x18220000` |  |
| `soc_apps_smmu` | `0x15000000` |  |
| `soc_cmd_db` | `(not found)` | **missing**: the tree has no node this was read from; see the table in devices/redwood/README.md |
| `soc_mpss_mem` | `(not found)` | **missing**: the tree has no node this was read from; see the table in devices/redwood/README.md |
| `modem_ipa_fw_at` | `(not found)` | **missing**: the tree has no node this was read from; see the table in devices/redwood/README.md |
| `soc_smem` | `0x80900000` |  |
| `soc_imem` | `0x14600000` |  |
| `soc_ipa_stream` | `0x5c0` |  |
| `soc_ipa_stream_uc` | `0x5c2` |  |
| `soc_pas_mpss` | `(not found)` | **missing**: the tree has no node this was read from; see the table in devices/redwood/README.md |
| `soc_pas_ipa` | `0xf` |  |
| `soc_ipa_fw` | `ipa_fws` |  |

`soc.args` is what `tools/soc-args.py` read out of the tree; `pull-soc.sh` makes it again from the phone on
adb. The run scripts add it to the kernel command line. Where each argument comes from in the tree:
`devices/redwood/README.md`.

## What is this phone's own

The kernel, loader and user space know nothing about a phone: addresses, interrupts, rails and firmware
come from its tree and its Android. What is written for one phone is the list below. The head of each file
says where its numbers came from; that is the map of what to rewrite.

- [ ] **UEFI**: the firmware that starts the loader: devices/redwood/uefi/ is a port of Mu-Silicium; the vendor's drivers are extracted from your own phone (uefi/README.md)
- [ ] **Display, buttons, touch**: drivers/input/hakios.input.c, hakios.buttons.c, hakios.goodix.c (the reference phone's controller; another phone has another)
- [ ] **Storage**: hakios.ufs.c and hakios.ufshc.c (UFS); a phone with eMMC needs another driver
- [ ] **CPU clocks**: hakios.cpufreq.c
- [ ] **GPU**: hakios.adreno.c (Adreno 642L here: another generation needs its own firmware and registers)
- [ ] **Wi-Fi**: hakios.wifi.c, hakios.lx.c and wifi/lx/ (the WCN6750 radio of the reference phone)
- [ ] **Audio and battery**: hakios.adsp.c, hakios.audio.c, hakios.sound.c, hakios.speaker.c, hakios.mic.c, hakios.battery.c
- [ ] **Cellular**: hakios.mpss.c, hakios.qmi.c, hakios.nas.c, hakios.ipa.c, hakios.cell.c; soc.args carries the addresses, the IPA layout is for IPA 4.11 (docs/cellular.md)
- [ ] **Haptics and cameras**: hakios.haptic.c, hakios.camera.c

## Configuration

The kernel's settings are layered the way an Android kernel's are: the common kernel, the SoC's, this phone's
(`docs/configs.md`). Two short files make this phone a configuration:

    configs/munch.config          CONFIG_DEVICE="munch"   and whatever is true of this phone only
    configs/munch_defconfig       #include common_defconfig
                                   #include <the SoC's fragment: sc7280.config for the SC7280 family>
                                   #include munch.config

Then `make munch_defconfig`. Turn on only what this phone has been shown to do; `tools/hakios-config.py check` says what the
choice needs.

The drivers are part of the configuration too (`docs/drivers-config.md`): every one is built unless a configuration leaves it out,
and the addresses, pins and rails in each are the reference phone's. Leave out in `configs/munch.config` what has not been
ported to this phone yet (`# CONFIG_HAKIOS_GOODIX is not set`, ...; `configs/qemu_defconfig` leaves out all of them), and put
each one back when it has been made to work here. `tools/hakios-config.py show` lists what is built in.

## Firmware

Pulled from your own phone, never committed: `devices/redwood/pull-firmware.sh`, or
`pull-firmware-root.sh` where the firmware is readable by root only. Check with `make doctor`.

## Before you open a pull request

`tools/provenance-check.py` must pass: no vendor firmware, no UEFI drivers, no Apple files in the tree.

## The repository

A HakiOS device repository: what is true of this device and of no other. The kernel, the loader, the drivers and the tools are
the common repository's; the sm8250 family's facts are in `soc/`, carried with the device. How the three are put together:
[docs/porting/repositories.md](https://github.com/oosexgang/hakios-xnu-kernel/blob/main/docs/porting/repositories.md).

| File | What |
|---|---|
| `metal.args` | what `tools/metal-run.sh` gives this phone: its cores, its panel's rate, the threads that copy frames, the touch poll |
| `device.conf` | what the device is, and how far each part of it works: its page in the documentation is made from it |
| `configs/munch_defconfig` | the common kernel, the SoC's fragment, this device's: `make munch_defconfig` |
| `configs/munch.config` | what is this device's own: the drivers built in, the arguments it needs |
| `soc/` | its SoC family's layer (sm8250): `soc.conf`, `configs/sm8250.config`, the SoC's drivers; carried here so that this one repository is all the device needs |
| `drivers/` | drivers of its own, if it needs any (`drivers/<subsystem>/conf`, as in the common repository) |

Every phone driver of the common repository is left out to begin with: their addresses and pins are the phone they were written
for. Put one back in `configs/munch.config` when it has been made to work here, and say so in `device.conf`.

Check with `tools/hakios-device.py check munch`.

### USB host and external disks

The RAM-boot USB host port follows xiongnemo/hakios-alioth 086d6e3, 4a893b6,
4d09acb, ff55025 and bdcb463. The host and exFAT paths build for munch. Phone validation is pending.

| Boot arguments | Default and behavior |
| --- | --- |
| `otg=1` | OTG defaults to off. Read the PM8150B's Type-C, boost and USB input status and the USB controller. `otg_xhci=0` skips the xHCI capability read, which is enabled by default. |
| `otg=2` | Enable dual-role Type-C with try-sink when the port is free and the sink policy is idle. The boost ceiling defaults to 1000 mA. `otg_ma=N` selects 500 to 2000 mA, rounded down to the nearest 500 mA step and clamped to that range. |
| `otg=3` | With the controller lent by the loader, run the USB host after the port first becomes free. The USB 2 path supports hubs, wired keyboards, mice, lock LEDs and Consumer-page media keys. |
| `usb=2` or `usb=3` | USB is off in the default munch configuration. With either mode selected and `otg` omitted, switch to host for an attached USB device and return to CDC ACM (`usb=2`) or iPhone usbmux (`usb=3`) for the computer. Set `usb_host=0` for device-only. Explicit `otg=0` also disables automatic host selection. |
| `otg_verbose=1`, `otg_debug=1`, `otg_step_ms=N`, `otg_poll_us=N` | Automatic mode's full Type-C diagnostics and libpayload diagnostics default off. Host bring-up pauses default to 0 ms, capped at 5000 ms per step. Host polling defaults to 2000 µs, clamped to 500–20,000 µs. |
| `otg_pool_pa=PA` | Normally set by the loader. It reserves 2 MiB below 3 GiB with 64 KiB alignment after the display reservation. An explicit address must be claimable by EFI and match the handoff in the device tree. Without a loader reservation the kernel tries to allocate contiguous DMA memory below 4 GiB. |
| `pointer_ctx=0` | The pointer conversion fallback defaults on for USB mice. Use 0 to disable it. |
| `usbmsc=1` | Off by default. Publish a USB Bulk-Only disk at `/dev/usbdisk0` and primary MBR or GPT partitions at `/dev/usbdisk0sN`, with `r`-prefixed raw nodes. The daemon mounts supported volumes in Files under **On My iPhone**. |
| `usb_live=1` | Use an image built with `LIVEFS=1` for the external drive's own **Locations** entry. USB mass storage publishes `disk9[sN]` and its IOMedia entry. The mount daemon attaches, detaches and reconciles the corresponding Files locations. |
| `otg_fast_ms=10 usb_hsphy=1 usbmsc_quiet=1` | USB disk diagnostics. Sample Type-C/boost fault latches more often, read PHY tuning and delay the first mass-storage command. Each setting defaults to off. |
| `usbmsc_write=1`, `ntfs_write=1` | Both default off. The first allows writes to external USB media and enables read-write FAT and HFS Plus mounts. NTFS also needs the second flag and a non-browsable VFS mount, which makes its experimental write mode unsuitable as a Files acceptance test. APFS and exFAT are mounted read-only by the daemon. |

When testing, boot from the matching loader's live fastboot session and keep the system and
`/private/var` in RAM. Run `otg=1` first. Use `usb=3 usbmsc=1` for an automatic-role
storage test. A powered hub can supply disks with high startup current. Fetch the run log
after the controller returns to the loader. The mount daemon keeps its log at
`/private/var/tmp/usbmount.log` in RAM.

The power driver prevents charge22 sink policy from treating locally sourced VBUS as a charger. A boost fault, VBUS error or water detection during dual-role operation forces sink-only mode for the rest of the run.

The exFAT implementation is built in. The FAT and NTFS import expects existing local Git
checkouts of Apple `msdosfs-788.100.31` and `ntfs-168` at the revisions recorded by
`xnu/usbfs/usbfs.sh`. Put them at those names under `xnu-src/` or set `MSDOSFS_SRC`
and `NTFS_SRC` before preparing the kernel. The importer reports which sources it found.
A kernel built without those sources logs FAT or NTFS as unavailable when `usbmsc=1`.

### Alioth feature port for the next RAM boot

These features are integrated for the next Munch test. The observed results in alioth's
status and screenshots apply to alioth. See the [boot-argument catalogue](../../docs/boot-args.md)
for options and defaults.

| Feature | Munch test |
|---|---|
| NFC and Core NFC | Start with `nfc=1` for the NCI handshake. Use `nfc=2` with a test tag for Core NFC, and add `corenfc_ndef=1` for NDEF. The board describes an NCI controller at I²C address `0x28`. Confirm the chip and NCI version from the handshake. |
| Touch and side button | The FT3658U follows the iOS Tap to Wake setting by default (works, see above). `touch_wake=0` disables touch wake. `touch_crc0=1` and `2` are opt-in FocalTech report-recovery modes for replacement screens. |
| Proximity | `slpi=1 prox=1` asks SEE for its proximity service and leases it when needed. The DSP has to publish a compatible service for HID proximity and pocket suppression to work. |
| Files and diagnostics | **On My iPhone** uses the RAM-backed data volume. `fpd_hfs=0` and `hfs_fpfs=0` disable the compatibility paths. The console keeper writes under `/private/var/log/hakios` in RAM. `logsave_rotate=4` splits it into 4 MiB segments, with compression while idle. |
| Power at rest | Exercise each option against the same baseline. `wifi_ps_dark=1`, `touch_dark_stop=1`, `disp_off_ar=1`, `sensor_dark=1` and the poll-interval options are opt-in. `disp_census=1` measures frame delivery while blanked and panel wake time. |
| Metal | The compositor test is opt-in with `ca_metal=1` on a Metal image. The offscreen `ca_metal_probe` exercises the renderer independently. `surf_events=1` enables shared-event listeners. |
| Wi-Fi Settings | `wifi_leave_quiet=1` suppresses a duplicate link-down notification when there is no active association. Exercise **Forget This Network** and rejoin on an authorized test network. |

For a patch from an issue, include the Munch hardware variant, the boot arguments involved,
the expected behavior and a privacy-scrubbed log. State whether the screen or other relevant
hardware was replaced. Include a link to the source change or issue when carrying a fix forward.
Replacement hardware is supported on a best-effort basis.
[Alioth FocalTech report issue](https://github.com/xiongnemo/hakios-alioth/issues/4)
