# POCO F4 Metal and Bluetooth implementation plan

This follows the [Control Center plan](2026-11-10-munch-control-center.md). Bring up Bluetooth first, then Metal on the Adreno 650, real camera frames, and sensors. The owner confirmed YouTube playback during the Bluetooth test.

## Phone run constraints

Use the munch loader and `fastboot boot` with the image in RAM. Leave `persist` untouched, including reads. No flash or partition writes, no `ufs_write=1` or `var_store=1`. Keep logs in RAM and collect them via USB. Do not reuse MTK's `boot_a`, eMMC root, persistent data, or run scripts. Review the effective arguments before any run, estimate its duration before starting, and ask before interrupting the owner's session with a reboot.

`tools/metal-run.sh` defaults to `PERSIST=1` and appends write flags. Use the direct `xl` RAM flow with an explicit munch argument list. Keep the owner's firmware, vendor data, device IDs and the supplied QuartzCore library out of Git.

## What the mtk branch proves

Snapshot: [`c36d664`](https://github.com/oosexgang/hakios-xnu-kernel/commit/c36d664121623009962254a7e7ff06ec91530884).

- **Metal.** The [README](https://github.com/oosexgang/hakios-xnu-kernel/blob/c36d664121623009962254a7e7ff06ec91530884/README.md) reports CoreAnimation rendering the home screen and Control Center on the Infinix Hot 20 (Helio G85, Mali-G52) through AIR → NIR → Mesa Panfrost. The [Metal run notes](https://github.com/oosexgang/hakios-xnu-kernel/blob/c36d664121623009962254a7e7ff06ec91530884/docs/metal-x6826b-plan.md#4-synchronisation-and-the-display) record mixed or doubled frames on the asynchronous path, while a synchronous run drew them correctly. Bring over the debugging method: check completed frames and surface lifetime, with a synchronous baseline before tuning. Use the local Freedreno/ir3 backend for the Adreno.
- **Bluetooth.** The [run notes](https://github.com/oosexgang/hakios-xnu-kernel/blob/c36d664121623009962254a7e7ff06ec91530884/docs/bluetooth-x6826b.md) report `PoweredOn`, six BLE results in 10 seconds in run 711, classic discovery in Settings, and a discoverable name in run 762. Pairing reached confirmation and remained incomplete. A2DP, HFP and HID are listed as follow-up. The README's Bluetooth status predates this work.
- **Portable Bluetooth boundary.** [The porting notes](https://github.com/oosexgang/hakios-xnu-kernel/blob/c36d664121623009962254a7e7ff06ec91530884/docs/bluetooth-mtk-porting.md) and [`redwood_btsk.c`](https://github.com/oosexgang/hakios-xnu-kernel/blob/c36d664121623009962254a7e7ff06ec91530884/xnu/files/bsd/dev/redwood_btsk.c) show the contract between iOS `bluetoothd` and the kernel: I/O Registry service, kernel control `com.apple.uart.sk.bluetooth`, and a Skywalk channel carrying H4 packets. The MT6631 STP/BTIF power-up and controller quirks belong to the Infinix hardware. The generic MTK skeleton has only been compiled.

## 1. Metal on munch

### Confirm the chip and build the probe

- [x] With OpenGL ES active, the HakiosGPU query on munch reported A650 `0x06050002` (raw ID `0x206050002`), 1152 KiB GMEM, highest bank bit 16, UBWC swizzle `0x6`, macro tile mode 0, and zero GPU faults. See `logs/munch-metal/query/fresh-03.log`. The current Metal entry point still rejects the A650.
- [x] Build the Mesa 25.0.7 host AIR compiler and iOS probe. `compiler-smoke CHIP_ID=0x06050002` selected FD650 and passed AIR to ir3. The arm64 probe supports `--query` and `--blit-only` on munch. Use the query before submitting GPU commands.
- [ ] Introduce a chip profile selected from the kernel ID and thread it through the compiler, texture layout, and affected command and render setup. Use A650 properties and the matching Freedreno/Turnip paths as evidence for CCU, tiling, and cache flush values. Preserve the redwood profile and refusal of unsupported IDs. Keep shader fixtures and cache entries separate by chip. A whitelist change by itself would still send redwood settings to the A650.

### Prove output before enabling the window server

- [x] Run `--blit-only` from a fresh RAM boot with the GLES desktop. The 500,000-byte copy matched byte for byte, all five fills passed, and there were zero GPU resets (`logs/munch-metal/blit/cold-01.log`).
- [x] Run the first A650 compute shader. `--compute-only` compiled AIR for the device and returned 64 correct words with 960 canaries intact and zero faults (`logs/munch-metal/compute/fresh-03.log`).
- [x] Run the A650 offscreen triangle with `--render-only`. Both shaders compiled, all 2016 interior and 2016 exterior pixels matched, the fence completed, and the GPU fault count stayed at zero (`logs/munch-metal/render/fresh-08.log`).
- [x] Expose the A650 blit device only to `metal_test` with `metal=1` and `HAKIOS_METAL_A650_BLIT_PROBE=1`. Metal.framework found the device and the GPU queue passed copy/fill (`logs/munch-metal/framework/fresh-01.log`).
- [x] Test known-output compute and render through Metal.framework. The A650 completed both workloads in the isolated `metal_test` RAM build (`logs/munch-metal/framework-shaders/fresh-20261112-002600-03.log`).
- [ ] Build the CA image with `METAL_PLUGIN=ca`, keep the GLES path available, and supply the local QuartzCore library through `ca_metallib=`. Start with the munch 60 Hz configuration and keep the brightness experiment off. Verify `backboardd` actually presents Metal frames, then exercise unlock, Home, Control Center, Settings scroll, and repeated lock/wake. If frames tear or mix, compare a synchronous run and correlate fence completion with IOSurface reuse. Tune throughput only after stable output and zero GPU faults in the baseline.
- [ ] With both changes independently proven, run the brightness acceptance checks again under Metal. Record renderer selection, output, faults and frame timing from USB logs.

## 2. Bluetooth reference for munch

- [x] Confirm the transport in the Android Bluetooth HAL at runtime. Android identifies Hastings and uses `/dev/ttyHS0`, mapped to QUPv3 SE6 at `0x00998000` on GPIO 16–19. The saved munch device tree identifies `BT_EN` on GPIO 21 and `SW_CTRL` on GPIO 124. SLIMbus is described separately under the audio codec. E404 agrees on the wiring and overrides both AON and DIG to PM8150 S6 on munch. Android uses `htbtfw20.tlv` and `htnv20.bin` from its read-only firmware mount.
- [x] Get a ROM reply under HakiOS. With Wi-Fi supplying the shared rails, `munch_bt=1` received the QCA version command response (status 0, subcommand 0x19, payload length 18) at 115200 baud. The kernel returned to the loader.
- [x] Initialize the controller and receive BLE advertising reports under `munch_bt=2`. The RAM test passed Reset, Read Local Version, Read Local Supported Features, Read Buffer Size, and LE Read Buffer Size. With explicit HCI and LE event masks the controller returned four advertising reports in five seconds.
- [ ] Verify the wake acknowledgement on hardware and check sustained Wi-Fi and Bluetooth coexistence. A cold run stopped a 150 ms scan successfully. During a five-second scan the controller repeatedly sent QCA wake indications while the host waited for the HCI reply. The wake reply passed a host test. The next warm run hung during UART setup before it reached the scan.
- [ ] Once HCI is reliable, map the MTK kernel control, channel and registry service to the munch transport. Gate publication on controller readiness and check only the iOS launch jobs and protocol behavior the munch trace requires. Derive controller quirks from observed HCI replies. Verify `PoweredOn`, BLE scan from an app, and discovery in Settings before pairing an owned device. Pairing and audio are separate milestones. Keys and other mutable state stay in RAM and expire on reboot.

The `munch_bt=3` build wires the QCA UART to the H4BC channel and the native
`bluetoothd` job. The host verified the generated payload, firmware, jobs, and
H4 packet framing. Hardware acceptance is pending.

Update `MEMORY.md` and `devices/munch/README.md` only with observed progress. Keep Metal and Bluetooth runs separate until each has a stable baseline.
