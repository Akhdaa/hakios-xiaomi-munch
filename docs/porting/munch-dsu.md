# Boot HakiOS from Android DSU on the POCO F4

DSU stores the kit's system image in an Android-managed file. Mu-Silicium still
boots through fastboot into RAM. The loader reads the APFS system into RAM
from that file. The default `start.bat` uploads the system over USB and keeps
iOS data in RAM. The DSU procedures are experimental on Munch.

Use the assembled Windows kit with the matching loader, kernel and userland.
Keep the package and the phone private. The system and kept iOS data are
plaintext on the phone's flash and are readable with root or other raw
storage access. An iOS passcode does not encrypt either image. The Munch
RAM passcode profile and UFS persistence cannot be combined.

## Install and verify a read-only boot

1. Start Android normally and connect only the POCO F4 over USB. Enable USB
   debugging, authorize the PC and allow root for **Shell** in KernelSU.
   Android must provide `gsi_tool` and the standard local DSU slot. In the kit
   directory, pass the phone's Android USB identifier privately using
   `-Serial` or the session's `ANDROID_SERIAL` variable. Keep it out of logs.
2. Run `install-dsu.bat -DryRun`. For a system-only trial run
   `install-dsu.bat -SystemOnly -Apply`, or use
   `install-dsu.bat -DataGiB 16 -Apply` if you intend to test keeping data
   later. Type `INSTALL` after reviewing the plan. The system takes 4 GiB.
   The data choices are 16, 32 or 48 GiB. System-only installation reserves
   2 GiB, which the loader leaves unused. The install checks that at least
   10 GiB remain free on `/data`, allowing for a temporary copy and Android's
   Virtual A/B space. The USB copy and installation can take several minutes.
3. Run `dsu-status.bat`. Wait for **DSU is disabled for Android boot**.
   The installer uses `gsi_tool install --no-reboot` and disables the slot
   immediately in the same detached Android process. A cable disconnect can
   hide the remaining progress. Check status in Android before rebooting.
4. Run `powershell -File .\boot-ios.ps1 -Dsu`. It starts a RAM loader, binds
   the current Android DSU map, loads `system_gsi` from storage and compares
   its SHA-256 with the kit's `system.apfs`. The small payload starts iOS with
   RAM data. Verify that iOS reaches the home screen and that a test change
   is gone after reboot. Use `start.bat` for the normal USB-upload boot.

For manual inspection from an idle Munch loader, `oem dsu` reports the APFS
size and `oem dsu load` reads that image into the resident RAM slot. Stage the
small kernel payload before loading, then check `oem verify` against the
local image. When used without an Android binding this diagnostic scan
accepts only matching checksummed copies found on `metadata`. The Windows
launcher obtains the live map before leaving Android. An explicit
`dsu_boot=1` in a one-shot payload with a small ramdisk enables the loader's
read-only DSU load. The default one-shot boot needs no DSU.

## Keep iOS data

Install with at least 16 GiB of DSU data first. A keep-data package has
`dsu-data-ready.txt` after assembly with the matching rebuilt prebuilts
and the iOS `newfs_hfs` tool. In Android, run
`start-keep-data.bat -Apply`, review the partition-relative offsets and
lengths, then type `KEEP`. First boot creates a case-sensitive journaled
HFS+ volume on `userdata_gsi`. After confirming that the console reports
HFS+ mounted on `/private/var`, make a disposable test file. End the run
through the loader, then start keep-data again and check that it survived:

```powershell
.\bin\fastboot.exe -s $env:LOADER_SERIAL oem stop
.\bin\fastboot.exe -s $env:LOADER_SERIAL getvar result
# Repeat getvar result until it reports returned, then reboot into Android.
.\bin\fastboot.exe -s $env:LOADER_SERIAL reboot
```

Set `LOADER_SERIAL` privately to the **loader's** USB identifier for these
commands. It differs from Android's USB identifier.
If formatting or the mount fails, init reports the error and uses RAM data.

Use `start-keep-data.bat -Archive -Apply` for the alternative packed
`var_store` mode. It uses the 2 GiB archive slots at logical offsets 8 GiB
and 10 GiB inside `userdata_gsi`. Use a clean loader return so the save job
can finish. HFS+ and archive mode claim the area in different formats.
Reset the data before changing modes. The installed system stays the same.

## Update, reset and remove

- From **the new matching kit**, run `update-dsu.bat -Apply` in Android.
  After the loader verifies the new image in RAM and lists the physical
  ranges, type `UPDATE`. It writes the new container into `system_gsi`,
  flushes and verifies the bytes by reading them back. The update leaves
  `userdata_gsi` allocated. Power loss can leave a partial system image.
  Retry the update from Android if the APFS header still passes. If the loader
  refuses the header or the live map, the normal RAM boot is available. A
  DSU reinstall removes the saved data along with the old system.
- `reset-dsu-data.bat -Apply` and `RESET` use Android's DSU reset to zero
  the first 4 KiB of `userdata_gsi`. The next keep-data boot makes a fresh
  volume. A reset discards access to old iOS data and does not securely erase
  the old blocks. If the first HFS format was interrupted, reset before
  trying to format again.
- `remove-dsu.bat -Apply` and `REMOVE` use Android's `gsi_tool wipe` to
  remove both DSU files and their metadata. All saved iOS data is lost. Use
  `dsu-status.bat` to confirm Android reports no DSU.
- Write commands show a plan by default. `-DryRun` suppresses all phone traffic
  in the DSU scripts even with `-Apply`. The kit requires a fresh map from
  Android for each keep-data boot or update. If Android failed to disable the
  slot, stay in Android and disable it using `gsi_tool disable` as root.
  Android's install arms a one-shot DSU boot before the disable. The APFS
  payload cannot boot as an Android GSI. If Android attempts the one-shot,
  let it return to regular Android and check status there before proceeding.

The UEFI loader selects the GPT partitions named `metadata` and `userdata`.
It checks media geometry, liblp checksums, the Android-supplied map fingerprint,
source device, bounds and overlap before serving writes. It publishes only
the virtual data area to the kernel in keep-data mode. iOS's live data writes
use the HFS+ journal in that mode. An orderly loader return syncs the mounted HFS+ volume and flushes UFS. Android's DSU service owns allocation and
deletion of both pinned files.

[Android gsi_tool source](https://android.googlesource.com/platform/system/gsid/+/refs/heads/main/gsi_tool.cpp)
[Android libfiemap map format](https://android.googlesource.com/platform/system/core/+/d179cbc/fs_mgr/libfiemap/metadata.cpp)
