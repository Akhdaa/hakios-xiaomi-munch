iOS 16.5 on the POCO F4 (munch), in RAM

  1. Connect the phone in Android (USB debugging on) or in fastboot (Power + Volume Down).
  2. Run start.bat and press Enter (1: boot in RAM; with Sileo in the package it then asks whether to boot with it).
     It boots Mu-Silicium and the loader with "fastboot boot", uploads system.apfs (about 100 s) and starts the
     kernel. iOS appears about 30-45 s later.
  3. A reboot (hold Power) brings Android back. Nothing is ever flashed or written to the phone's storage.

Logs: get-log.bat saves the phone's log into logs\ by USB or by Wi-Fi, whichever is there (only one is needed):
  - the phone in HakiOS's loader on USB (after iOS ended): the loader's copy of the log, with the Wi-Fi MAC address,
    serial number and app session token blanked out;
  - For live USB logs on Windows, put this line in settings.txt before starting the updated RAM package.
      usb=3 usb_syslog=1 usb_gadget=3 usb_host=0
    Use the Apple USB driver and Apple Mobile Device Service, Python 3.8+, and libimobiledevice DLLs
    matching Python's architecture (in bin or on PATH). Connect the phone and accept the Trust prompt.
    get-log.bat -Usb captures new kernel messages for ten seconds in logs\phone-usb-<time>.log, even
    with Wi-Fi off. To print the phone's current Wi-Fi IPv4 address, run python usbmux-winusb.py --address.
  - iOS running, the PC on the same Wi-Fi: the whole console log (kernel and programs) of the newest boots, as
    logs\phone-console-<time>.zip. It may hold your Wi-Fi network's name: look before you share it.
If all attempts fail, get-log reports why. Not after a reboot to Android: the log lives in RAM. fetch-phone-log.bat is the
Wi-Fi way alone; the phone's last address is kept in phone-ip.txt.

start.bat's menu, optional entries:
  2    boot with the system image from Android's DSU slot (seconds instead of the upload; data stays in RAM)
  4-7  DSU status, install (system image only), update, remove: needs Magisk root and the phone in Android.
       The DSU is Android's own "Dynamic System" files in /data; no partition is changed. See DSU.md.
  8    get-log, 9 settings (below). The same tools are also there as separate .bat files.

Settings: settings.bat opens settings.txt, boot arguments start.bat adds at every start (lang=zh-Hans, ...);
a key there replaces the package's own value. Storage and passcode modes are not taken from it.

This folder holds Apple's files (from the IPSW), your phone's firmware and your Wi-Fi password: keep it to yourself.

Apps installed at boot

  Drop unencrypted .ipa files in apps\ and run start.bat. Once iOS has joined Wi-Fi, the
  launcher finds the phone and sends the apps. Connect both devices to the same Wi-Fi
  network and leave the boot window open until it reports the result. If Windows shows a
  firewall prompt, allow access on the private network.

  The kit downloads System Check (when selected), Map and LocalSend 1.19.0 when available.
  The read-only DSU boot (-Dsu) also installs apps in RAM. Apps reinstall on each RAM boot
  and their data is lost at reboot. Use the on-device IPA Installer for keep-data sessions.

  LocalSend is licensed under Apache-2.0. See apps\LocalSend-LICENSE.txt.
  Source: https://github.com/localsend/localsend

Optional Android DSU boot and kept iOS data

  See DSU.md before installing. install-dsu.bat, dsu-status.bat,
  start-keep-data.bat, update-dsu.bat, reset-dsu-data.bat and remove-dsu.bat
  use the Android DSU slot. Writing actions show a plan unless you pass
  -Apply, then ask for confirmation. Supply the Android USB device privately
  using -Serial or ANDROID_SERIAL. Add -DryRun for a plan without a phone.
  After installation, boot-ios.ps1 -Dsu starts the read-only DSU test.
