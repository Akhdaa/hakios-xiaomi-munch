# POCO F4 Control Center implementation plan

**Goal** — Make the iOS Control Center flashlight switch the physical LED and make its brightness slider change the panel's light while the UI keeps drawing.

**Approach** — Diagnose the two paths in separate runs. Reuse the media bridge for the flashlight and the display service and DCS panel driver for brightness. Fix the first boundary that fails.

## Phone run constraints

- Set `DEVICE=munch` explicitly and verify the loader identifies the phone as `munch`. Boot the RAM image with `fastboot boot`.
- Check the effective boot arguments and launch job before each run. Leave `persist` untouched, including reads. No partition writes, `fastboot flash`, `ufs_write=1`, or `var_store=1`. Keep `logdump` disabled and collect RAM logs over USB with `xl log`.
- Give the owner a duration before starting. Ask before rebooting out of a session they might be using. Keep device identifiers and firmware out of the records.

## 1. Flashlight

On 10 November the owner confirmed the Control Center flashlight on a munch RAM boot with `munch_torch=3 cam=5 cam_fake=1`. The USB log shows repeated on and off and successful requests at 250, 500, 850 and 1000. Timeout, shutdown on loader return, and the Camera check remain open.

- [ ] Start with `userland/src/torch_test.c`. Check `AVFlashlight` availability, on, a lower level, and off. Then operate Control Center manually. `userland/rc.jobs.torch` has redwood touch coordinates and uses `torch_max_s`; use `munch_torch_secs` for the munch timeout check.
- [ ] Trace the chain in order. Check that the loader advertises flash, the kernel publishes `/dev/hakios-torch`, the media injection publishes the camera vendor, and `camera_device.c` forwards `TorchLevel`. Match `munch-torch: Darwin asks for ...` with the physical LED.
- [ ] Fix the first boundary that fails. If the node or camera is missing when media starts, check startup order in `userland/src/inject_media.c` and the drivers. If the request reaches the kernel, check ownership, PMIC status and readback in `devices/munch/drivers/camera/hakios.munch_torch.c`. Keep the existing current limit and never write through an SPMI channel owned by another execution environment.
- [ ] Confirm repeated on and off from Control Center, a visible difference between low and high, and LED off after the timeout and on normal return to the loader. Confirm Camera still behaves as it did before the change.

## 2. Brightness

`panel=2` already controls physical panel light over DCS. A previous run with `fb_backlight=1` made the slider move, then the UI stopped drawing and `backboardd` logged EDR timeouts. The current service changes pixel values. The cause of the timeout is still open.

**10 November run.** The panel applied level 300 in both configurations. With `fb_backlight=1`,
backboardd logged repeated libEDR send timeouts and SpringBoard took 25.16 s to start. The owner
reported a slow UI. After returning to the original RAM payload, SpringBoard took 6.30 s and the
sample had zero EDR timeouts. Touch registration and events were present.

**11 November run.** Disabling EDR scaling still produced 23 IPC timeouts. The EDR port had a
send right but no receiver in backboardd. Starting iOS's EDR server gave it a receive right and
restored steady drawing. After startup the log had no more EDR timeouts. The Settings slider's
`DisplayBrightness` values reached the panel after forwarding them through `HakiosBacklight`.
The panel applied 1 through 2047, the normal range in
[E404's munch DTS](https://github.com/dumpcode404/xiaomi_sm8250_kernel_e404_fork/blob/d3ae19bd24f2f8cca25aaf7755003f402ac56847/arch/arm64/boot/dts/vendor/xiaomi/munch-sm8250.dtsi#L216-L220).
Control Center additionally asks whether brightness control is available before enabling its slider.
With SpringBoard reporting the HakiOS backlight service to that check, the owner confirmed the
Control Center slider. The RAM log shows repeated physical updates, including levels 1 and 2047,
with zero EDR timeouts in the later sample. A separate lock/wake check remains open.

- [ ] With `panel=2 fb_backlight=0`, wait for panel initialization and use `kern.hakios.panel_brightness` to confirm low, medium and high, then lock and wake. Compare with a short run changing only `fb_backlight=1`. Record service registration, first brightness request and reply, last rendered frame, and first EDR timeout. Check whether the UI freezes without touching the slider.
- [ ] Fix the display handshake where the trace shows a missing or blocked operation. Keep `fb_backlight=1` out of the default config while it can freeze. If it stalls before any brightness request, investigate registration and the rendering handshake before changing panel commands.
- [ ] Once the handshake is stable, route accepted requests from `HakiosBacklight::setProperties` in `xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp` to the existing munch DCS driver. Map and clamp to 1–2047. Apply on a worker so slider requests do not wait for DSI, coalesce drags to the latest value, and keep the last request in RAM across lock and wake. Track requested and applied levels separately. The driver currently reports success on a missed DSI window, so distinguish a deferred packet from a completed transfer.
- [ ] Confirm low, middle and high visibly change the panel. Drag repeatedly while the UI animates, then lock and wake at a low level. Expect the last level to return and the UI to keep drawing.

## Closeout

Budget roughly 3–5 minutes per initial phone run once the image is in RAM. After both paths work independently, repeat both in one RAM session. Record observed results and relevant USB log lines in `MEMORY.md` and `devices/munch/README.md`. Export any changes made in the XNU tree with `xnu/export.sh` before committing kernel changes.

See the [Metal and Bluetooth plan](2026-11-10-munch-metal-bluetooth.md) for the GPU bring-up and MTK comparison.
