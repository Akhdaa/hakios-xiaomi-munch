# HakiOS for the POCO F4 (`munch`)

HakiOS on the **Xiaomi POCO F4** (`munch`, also sold as the Redmi K40S): Qualcomm Snapdragon 870 (**SM8250-AC**),
Adreno 650, UFS. Apple's open-source Darwin kernel (XNU, xnu-8796.121.2) with an iOS 16.5 user space, built on
[HakiOS](https://github.com/oosexgang/hakios-xnu-kernel).

It runs from RAM: the phone is started with `fastboot boot`, nothing is flashed, no partition is written, and a
reboot gives the phone back to Android. This is a research bench with known defects, not a daily system.

**Latest release: [munch kit 1.2](https://github.com/Akhdaa/hakios-xiaomi-munch/releases/tag/kit-v1.2)** (1 December 2026).
How to use it: [The kit](#the-kit-the-easy-way).

`main` holds the port: HakiOS's tree with the device under `devices/munch/` and the changes the port needed in the
common tree.

## The kit (the easy way)

[Releases](https://github.com/Akhdaa/hakios-xiaomi-munch/releases) has the **munch kit**, the prebuilt kernel, our userland and a
Mu-Silicium build, half of a bootable package. The other half is made on your computer, from the iOS 16.5 IPSW (from
Apple's servers, 6.2 GB) and your own phone's firmware (root, read only).

1. Unzip the kit, connect the phone in Android with USB debugging on, and run `assemble.bat` (Windows with WSL) or
   `bash assemble.sh` (Linux). It first asks about a partition backup, sensors, System Check, Sileo and Wi-Fi.
2. Run `start.bat` in the `ios-munch` folder it makes.
3. Hold Power to go back to Android.

| Folder | What it is |
|---|---|
| `ios-munch/` | The package: `start.bat` boots iOS, `get-log.bat` saves the log. It holds Apple's files, your phone's firmware and your Wi-Fi password. |
| `munch-backups/` | The backup of your phone's partitions as `.img` files, made only if you ask for it. They are read from the phone and never written back by the kit. They can hold your IMEI, addresses and calibration. |

Keep both to yourself. Details: [devices/munch/kit/README.md](devices/munch/kit/README.md).

Experimental and not tested, outside the kit: booting the system from storage instead of RAM,
[tools/storage-boot](tools/storage-boot/README.md) (a file on `/data`) and [tools/ufs-boot](tools/ufs-boot/README.md)
(HakiOS's base design, a `darwin` partition).

## What works

"Works" means seen working on the phone in a RAM run, not only built. Details and measurements, part by part:
[devices/munch/README.md](devices/munch/README.md).

| Part | State | In short |
|---|---|---|
| Boot | works | `fastboot boot`, then the system image to RAM (about 100 s) |
| Display | works | 120 Hz by default in the kit (`PANEL_HZ=60` for 60 Hz); brightness, Auto-Brightness and Night Shift. The slider does not follow Auto-Brightness, as on hakios-alioth |
| Touch, buttons | works | 10 fingers; power and volume |
| CPU | works | all 8 cores; the clocks follow the load |
| GPU | works | Adreno 650 through Mesa (OpenGL ES), 305 to 670 MHz. System Check's GPU tab: 82 of 83 on the first run after boot, 83 of 83 when run again |
| Metal | works | in installed apps (`metal=1`). System Check's Metal tab: 94 of 98 pass, 3 skipped, 1 fails by design. The desktop stays on OpenGL ES |
| Wi-Fi | works | QCA6390; joins a network from Settings |
| Bluetooth | works | earbuds and speakers pair and play sound; the kit takes iOS's audio plug-in from your own IPSW. Other devices see the phone as "iPhone" |
| Sound, microphone | works | both speakers; Voice Memos records |
| Camera | partial | wide and front in Camera.app; the ultra-wide is not started |
| Flashlight | works | from Control Center, with its levels |
| Haptics | works | Awinic AW86927 |
| Sensors | works | light, motion, gyroscope, compass and rotation; proximity (`prox=1`) starts its service but finds no sensor in SEE yet |
| Battery | works | level and charging (`munch_charge=1`); slow from a computer's port |
| Auto-Lock | works | follows the Settings timeout; no dimming before the lock |
| Thermal | partial | the prime core and the GPU slow down when hot; the stop at 105 °C is not yet seen |
| Cellular | partial | X55, one SIM: registers on LTE with signal bars, and mobile data works (the kernel runs the data session itself, `munch_commcenter=0`). Calls and SMS do not work yet; the Control Center cellular switch stays grey. Dual SIM (`munch_dsds=1`) is off by default and not tested with this data path. The modem needs a cold start (power the phone fully off first) and its first start still fails now and then |
| IPA Installer | works | installs an app from a file picked with Choose File |
| Sileo | works | with the `JB=1` image (Procursus bootstrap) |
| Deep sleep | no | idle cores wait; no system suspend |
| Passcode | works | set, change and unlock with a passcode (`MUNCH_PASSCODE=1` image) |
| NFC | partial | NXP SN100 answers and the reader comes up (`nfc=2`); Core NFC reader sessions for apps (`corenfc`); reading cards and tags not yet tried on this phone |
| Tap to Wake | built | Settings > Accessibility > Touch > Tap to Wake (`touch_wake=3`); not yet tried |
| Apple ID, Face ID | no | no Apple services; there is no Secure Enclave |
| Data across reboots | no, by design | everything lives in RAM |

Known problems: the music panel on the lock screen flickers (MediaRemoteUI crashes and is started again); a tear
line can show while things move fast.

Early reset: a system before commit 23eb6c1 could reset to Android about 6 to 12 seconds after the kernel started, in
some boots only. The likely cause is the camera giving back SMMU match registers that another driver (the sound or the
sensors' DSP) had taken since. With the fix 21 boots on 30 November, watched for 5 minutes each, all stayed up, some of
them in the very order in which an earlier one had reset.

## What is here

| Path | What |
|---|---|
| `devices/munch/` | the device: drivers (display, touch, camera, torch, modem, Wi-Fi, audio, Bluetooth), configuration, UEFI platform sources, firmware script |
| `hakios-metal/` | the Metal driver for the Adreno, through the kernel's GPU driver, with its host tests |
| `userland/src/HakiosMetalCA.m` | the CoreAnimation plug-in that puts the desktop on Metal |
| `drivers/`, `xnuloader/`, `xnu/`, `userland/`, `tools/` | HakiOS's common tree with the changes this port needed |

## Not here, by design

- No file of iOS. The user space is laid out from an iPhone X IPSW (iOS 16.5, 20F66) you get yourself.
- No firmware of Qualcomm's or Xiaomi's. It comes off your own phone (`devices/munch/pull-firmware.sh`).
- No serial numbers, MAC addresses, IMEI, or sensor and modem calibration. The Mu-Silicium build and the device tree
  under `devices/munch/prebuilt/` are here, as in hakios-alioth; the tree's serial number and chip ID are zeroed.
- No keys, no activation, no Apple services (Apple ID, iCloud, App Store), no DRM circumvention.
- No writes to the phone's storage: no `fastboot flash`, no partition written. The modem's file systems, once
  cellular gets that far, are to be served read only.

## The phone it is developed on

This port is developed and tested on one phone, and parts of it are still fitted to that phone rather than read from
yours:

| | |
|---|---|
| Model | POCO F4, `22021211RG` (Global), `hwc=GLOBAL` |
| Memory, storage | 8 GB RAM, 256 GB UFS |
| Android on it | HyperOS 4, the Ki project's port (ID) by `@lukzy_kyy` (not Xiaomi's own build for munch) |
| Modem firmware | `2.5.1.c1-14.1-0324_0657_6488b87c` (Android's baseband version) |
| `reserved-memory` | as in [`prebuilt/device-tree.dtb`](devices/munch/prebuilt/device-tree.dtb): `removed_region@80b00000` (0x5300000 long), then `pil_gpu_region@8681a000`, `pil_slpi_region@88c00000`, `pil_adsp_region@8bb00000`, `cont_splash_region@9c000000` among the others |

What is fitted to this phone so far:

- The device tree the boot stage hands the kernel is this phone's (`devices/munch/prebuilt/device-tree.dtb`), not
  your phone's. With it are the Mu-Silicium build it boots (`prebuilt/SILICIUM_UEFI.fd`, `prebuilt/BootShim.bin`).
- Three drivers put their firmware at addresses taken from this phone's `reserved-memory`: the GPU's zap shader
  (`pil_gpu_region`, `0x8681a000`), the sensor DSP (`pil_slpi_region`, `0x88c00000`) and the audio DSP
  (`pil_adsp_region`, `0x8bb00000`). Firmware can move these regions: if the kernel stops early or a part does not
  start on your phone, compare yours. Taking them from your own phone is planned.
- The display: Silicium's framebuffer at `0x9c000000` (`cont_splash_region`; 1080 x 2400, 4320 bytes a row).

To compare yours, in Android: `adb shell ls /proc/device-tree/reserved-memory/` lists the regions with their
addresses (no root needed); with root, `adb shell su -c 'cat /sys/firmware/fdt' > fdt.bin` gives the whole tree
(`dtc -I dtb -O dts fdt.bin`). Don't share that file as it is: its `/chosen` node has your phone's serial number.

**If you try it on your own phone and something goes wrong, please
[open an issue](https://github.com/Akhdaa/hakios-xiaomi-munch/issues).** Say which phone it is (model, RAM, region,
ROM and firmware version) and what happened, and attach your `reserved-memory` list. Leave out anything personal:
the serial number, IMEI, Wi-Fi names and passwords, Bluetooth and MAC addresses.

This section follows [xiongnemo/hakios-alioth](https://github.com/xiongnemo/hakios-alioth)'s.

## Building and running

What you need and the full steps: [devices/munch/README.md](devices/munch/README.md#what-you-need). In short:

```sh
make munch_defconfig DEVICE=munch
make kernel JOBS=12
(cd userland && GL=1 REST=1 ./build.sh)
./xl ramdisk userland/system.apfs      # once per loader session
XL_SECS=1800 ./xl run
```

Every kernel argument: [docs/boot-args.md](docs/boot-args.md). From Windows without WSL, `tools/mk-winboot.sh`
makes a folder with `boot-ios.bat`. HakiOS's general guides: [docs/](docs/index.md).

## Documentation

Documentation of the port: [Telegram](https://t.me/ProjectIseng).

## Credits

[HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) and its team (the kernel port, loader, common drivers,
user space and hakios-metal), [xiongnemo/hakios-alioth](https://github.com/xiongnemo/hakios-alioth) (the POCO F3 / K40
port: GPU, Metal, display and camera code this port is adapted from),
[dekefake/hackios-op8pro](https://github.com/dekefake/hackios-op8pro) (the OnePlus 8 Pro port: X55, MHI and Sahara),
[Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) (UEFI), Mesa
(freedreno, ir3), Apple's open-source releases (xnu and friends), and Qualcomm's and Xiaomi's published Linux
kernel sources for the hardware details.

## Licenses

The XNU patch and the files derived from it are under the Apple Public Source License 2.0 ([LICENSE.APSL](LICENSE.APSL)),
the rest under MIT ([LICENSE](LICENSE)), as the file headers say. Third parties: [NOTICE](NOTICE),
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md), [COMPLIANCE.md](COMPLIANCE.md). What is and is not distributed:
[LEGAL.md](LEGAL.md). None of this is legal advice.

This is an independent research project, **not affiliated with or endorsed by Apple Inc. or Xiaomi**; "Darwin",
"iPhone", "XNU", "Apple" and "POCO" are named only to describe what the code works with. If you believe a file here
infringes anyone's rights, open an issue and it will be removed.
