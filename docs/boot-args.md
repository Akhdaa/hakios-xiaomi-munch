# Boot-arguments

Made by `tools/boot-args.py --markdown`; CI fails if it is out of date with the source (`tools/boot-args.py --check`).

Every argument that the kernel, the loader or user space of this port reads, and which file reads it. **899 arguments**: 671 read by the kernel, 43 by the loader, 254 by user space (one is read in more than one place).

This is a catalogue of what exists and who reads it, not a manual. What an argument means is in the head of the file that reads it. The stable switches have a symbol in the configuration (`tools/hakios-config.py help SYMBOL`, `docs/configs.md`); the rest are the knobs of bring-up (a driver's steps, pauses, traces, test modes) and can change with the driver. Any of them can be given in a configuration with `CONFIG_BOOTARGS="name=value ..."`, which checks that each name is in this list. What the arguments of the two Metal paths do: [Metal on the Adreno](reference/metal.md#boot-arguments).

Layers: **K** the kernel, **L** the loader, **U** user space (through `sysctl kern.bootargs`).

## Munch feature options

| Argument | Behavior |
|---|---|
| `airplane` | 1 starts iOS in airplane mode with Wi-Fi kept on (the three settings iOS writes, each only when absent; alioth e6aec69). Default 0. |
| `bb_state` | 1 publishes IOKit bootstage and BasebandState for the alternate X55 CommCenter bridge. Default 0. |
| `blk_wfe` | 1 enables an event-stream wait in the loader's block mailbox loop. Default 0. |
| `ca_metal` | 1 enables the experimental CoreAnimation Metal compositor in backboardd. Default 0. |
| `cam_bigout` | 1–30 scales a matching Photo-format video data output from the smaller NV12 preview every Nth frame. Still photos and movie formats keep their sensor rendering. Default 0. |
| `cam_graphlog` | 1 logs the first two pictures and every hundredth picture at each capture graph output, including destination, size, pixel format and latency. Default 0. |
| `cam_layerlog` | 1 traces preview notifications, image queue slot and size, capture connection, session and covering layers in the app. Default 0. |
| `cam_nofence` | 1 disables fence support in the mediaserverd preview image queue sink for spatial preview layers. Default 0. |
| `cam_noprimary` | 1 disables primary capture rect modification in mediaserverd, giving Magnifier a sized preview without the stitcher. Default 0. |
| `cam_sinklog` | 1 traces the preview sink, image queue payload, enqueue attempts, primary rect and first displayed frame in mediaserverd. Default 0. |
| `cc_d22` | 0 leaves CommCenter's hardware configuration getter alone instead of answering D22/D53g (thyme). Default 1. |
| `corenfc` | Core NFC service is enabled when nfc=2. Set 0 to disable the service. |
| `corenfc_ndef` | 1 enables Core NFC NDEF reader sessions. Requires nfc=2. Default 0. |
| `ddr_cpu_pct` | Busiest core load in a CPU group that requests full memory bandwidth with demand enabled. Range 10–100 percent. Default 70. |
| `ddr_demand` | 1 adjusts the display-on MC0 and SH0 vote to GPU load, CPU load and input. Requires cpufreq=1, ddr=2 and a running CPU governor. kern.hakios.ddr_demand toggles it and kern.hakios.ddr_vote reports the vote. Default 0. |
| `ddr_hold_ms` | Time a busy sample or display wake holds the full memory vote with demand enabled. Clamped to 250–60000 ms. Default 2000. |
| `ddr_low` | Idle display-on memory vote while demand voting is enabled. Range 1 to one below the full boot vote. Default 1024. |
| `disp_census` | 1 logs frame delivery while the panel sleeps and measures panel wake time. Default 0. |
| `disp_off_ar` | 1 pauses display autorefresh while the panel sleeps. Default 0. |
| `dsu_boot` | 1 loads a plaintext DSU system into RAM for an explicit one-shot boot. Default 0. |
| `dsu_data` | 1 keeps /private/var on DSU HFS+, 2 uses the DSU archive. Requires a verified live DSU map and write plan. Default 0. |
| `dsu_newfs` | 1 permits first-time formatting of a newly claimed DSU HFS+ data area. Default 0. |
| `dt_buttons` | 0 suppresses the loader's buttons and multi-touch nodes on Munch. Default 1. |
| `fpd_hfs` | 0 disables File Provider eligibility for the Munch RAM or HFS+ data volume. Default 1. |
| `gov_idle_pct` | Set the CPU load threshold for governor idle waits to 10–90%. Omit to keep the built-in threshold. |
| `gov_why` | Report why the CPU governor could not take an idle wait. Set 0 to suppress the report. |
| `haptic_bst_ignore` | 1 plays through a boost short circuit flag alone instead of resetting the haptic chip, as Android masks it (alioth eefbb2c). Default 0. |
| `haptic_trim` | Override the Munch AW86927 resonance trim (0–63). Omit for the stock trim. |
| `hfs_fpfs` | 0 disables the HFS+ and RAM sync-root compatibility and the two neutral VFS read replies. Default 1. |
| `iokit_miss` | 0 suppresses the bounded IOKit missing-provider class census. Default 1. |
| `keys_dark_ms` | Poll buttons every 20–100 ms while the panel is blanked. Omit for the normal interval. |
| `lang` | Seed RAM preferences before launchd, for example zh-Hans or zh-Hant. Default is unset. |
| `loader_return_wall` | 1 counts loader_return_after on CNTVCT_EL0, which runs on during system sleep, so a test run that slept still ends on time (alioth 03ba485). Default 0. |
| `logsave` | Capture the console into RAM-backed /private/var/log/hakios on Munch. Set 0 to disable. |
| `logsave_dark_ms` | Poll the console every 200–2000 ms while blanked. Omit for the normal 100 ms interval. |
| `logsave_rotate` | Rotate logs at the requested size in MiB and compress closed segments. Default 16; 0 writes one file per boot. |
| `lsd_hrn` | 0 leaves +[LSHRNSupport deviceConfiguredForHRN] as it is (lsd waits for mobileactivationd, the clipboard and identifierForVendor hang); default 1 answers NO at once (alioth b651072). |
| `mad_eap` | 1 makes the 802.1X client's MobileActivation query return an unavailable result immediately. Default 0. |
| `mad_fast` | 0 disables the immediate unactivated identity reply to apsd. Default 1. |
| `metal_memoryless` | 0 disables the Metal memoryless render-target capability. Default 1. |
| `munch_cc_trace` | 1 logs which CommCenter XPC requests each client sends and the shape of each answer (class or nil, error code; never a value), for the first few calls of each. Default 0. |
| `munch_cell` | 1 turns on the tested cellular profile in one switch (as alioth's dualsim=1): SIM (one SIM, as on alioth; munch_dsds=1 adds the second), signal, SMS, calls and airplane mode through the X55 and the stock CommCenter (impl2), modem NV writes guarded; an argument also given on the line keeps its own value. Default 0. |
| `munch_dsds` | 1 turns on dual SIM (as alioth's dualsim=1): the CommCenter DSDS shim, dual SIM capability, a stable label per slot and the second SIM's GW session; 2 also logs CommCenter's label probes; default 0, one SIM. |
| `nfc` | 0 disables NFC, 1 runs the NCI handshake, and 2 starts the reader. Default 0 on Munch. |
| `nfc_poll_v` | 1 adds diagnostic NFC-V polling with nfc=2. Default 0. |
| `otg_fast_ms` | Sample USB host faults every 2–100 ms. Omit for the normal 250 ms interval. |
| `prox` | 1 looks up SEE proximity and enables HID proximity if the service is available. Default 0. |
| `sensor_dark` | 1 samples orientation and light once per second while blanked. Default 0. |
| `surf_events` | 1 enables MiniIOSurface shared events and listener delivery. Default 0. |
| `tap_to_wake` | 0 seeds the switch off, 1 retains the iOS initial setting. By default Munch seeds the switch on if it has no saved value. |
| `touch_crc0` | 1 accepts complete zero-CRC FT3658U frames. 2 also tries shifted or idle-tail frames. Default 0. |
| `touch_dark_stop` | 1 pauses FT3658U reports while blanked and touch detection is disabled. Default 0. |
| `touch_dummy` | Override the number of SPI dummy bytes in FT3658U report reads. Default 3. |
| `touch_read_ctrl` | Override the FT3658U report read control byte. Default 0xA0. 0x80 reads without CRC. |
| `touch_wake` | 0 disables wake, 1 allows a tap, 2 requires two taps, and 3 follows the iOS setting. Default 3 on Munch. |
| `usb_hsphy` | 1 reads USB HS PHY tuning. 2 also votes on its existing rail. Default 0. |
| `usb_idle_ms` | Poll USB every 5–200 ms while detached. Omit to keep the normal interval. |
| `usb_live` | 1 publishes USB volumes as separate Files locations. Build with LIVEFS=1. Default 0. |
| `usb_syslog` | Stream live kernel messages and report the Wi-Fi IPv4 address over paired USB (usb=3, default off). |
| `usbmsc_quiet` | 1 delays commands after attach and reduces health-check traffic. Default 0. |
| `var_hfs_new` | 1 permits DSU HFS+ formatting when the first block is empty. The loader injects 2 on a fresh claim. Default 0. |
| `wifi_leave_quiet` | 1 suppresses link-down when a Wi-Fi leave finds no active link. Default 0. |
| `wifi_ps_dark` | 1 enables station power saving while the panel is blanked. Default 0. |

## GPU and display (195)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `adreno` | K | `hakios.adreno.c` | `CONFIG_ADRENO` |  |
| `adreno_blind` | K | `hakios.adreno.c` | `CONFIG_ADRENO_BLIND` |  |
| `adreno_dirty` | K | `hakios.adreno.c` | `CONFIG_ADRENO_DIRTY` |  |
| `adreno_fine` | K | `hakios.adreno.c` | `CONFIG_ADRENO_FINE` |  |
| `adreno_keep` | K | `hakios.adreno.c` | `CONFIG_ADRENO_KEEP` |  |
| `adreno_only` | K | `hakios.adreno.c` | `CONFIG_ADRENO_ONLY` |  |
| `adreno_pause` | K | `hakios.adreno.c` | `CONFIG_ADRENO_PAUSE` |  |
| `adreno_return` | K | `hakios.adreno.c` | `CONFIG_ADRENO_RETURN` |  |
| `adreno_skip` | K | `hakios.adreno.c` | `CONFIG_ADRENO_SKIP` |  |
| `adreno_speed` | K | `hakios.adreno.c` | `CONFIG_ADRENO_SPEED` |  |
| `adreno_stale_clocks` | K | `hakios.adreno.c` | `CONFIG_ADRENO_STALE_CLOCKS` |  |
| `adreno_stream1` | K | `hakios.adreno.c` | `CONFIG_ADRENO_STREAM1` |  |
| `adreno_watch` | K | `hakios.adreno.c` | `CONFIG_ADRENO_WATCH` |  |
| `appgl_discard` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_DISCARD` |  |
| `appgl_errors` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_ERRORS` |  |
| `appgl_finish` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_FINISH` |  |
| `appgl_fps` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_FPS` |  |
| `appgl_mark` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_MARK` |  |
| `appgl_seed` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_SEED` |  |
| `appgl_sum` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_SUM` |  |
| `appgl_surfaces` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_SURFACES` |  |
| `appgl_wait_ms` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_WAIT_MS` |  |
| `appgl_watch` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_WATCH` |  |
| `appgl_way` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_WAY` |  |
| `appgl_ways` | U | `eagl.c`, `eagl_app.c` | `CONFIG_APPGL_WAYS` |  |
| `bl_auto_pct` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_BL_AUTO_PCT` |  |
| `bl_dim_ms` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_BL_DIM_MS` |  |
| `bl_panel_dim` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_BL_PANEL_DIM` |  |
| `board_pil_gpu` | K | `hakios.adreno.c` | `CONFIG_BOARD_PIL_GPU` |  |
| `board_pil_gpu_size` | K | `hakios.adreno.c` | `CONFIG_BOARD_PIL_GPU_SIZE` |  |
| `ddr_vote` | K | `hakios.cpufreq.c`, `munch_dsi.c` | `CONFIG_DDR_VOTE` |  |
| `disp_census` | K | `munch_dsi.c` | `CONFIG_DISP_CENSUS` |  |
| `disp_off_ar` | K | `munch_dsi.c` | `CONFIG_DISP_OFF_AR` |  |
| `display_probe` | K | `hakios.adreno.c` | `CONFIG_DISPLAY_PROBE` |  |
| `fb_back` | KL | `MiniIOMobileFramebuffer.cpp`, `loader.c` | `CONFIG_FB_BACK` |  |
| `fb_backlight` | KU | `MiniIOMobileFramebuffer.cpp`, `inject.c`, `inject_sb.c`, `munch_dsi.c` | `CONFIG_FB_BACKLIGHT` |  |
| `fb_beam` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_BEAM` |  |
| `fb_beat` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_BEAT` |  |
| `fb_bind` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_BIND` |  |
| `fb_ca_hz` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_CA_HZ` |  |
| `fb_clear_sync` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_CLEAR_SYNC` |  |
| `fb_cmd_sync` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_CMD_SYNC` |  |
| `fb_color` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_COLOR` |  |
| `fb_corner` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_CORNER` |  |
| `fb_diff` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_DIFF` |  |
| `fb_direct` | KL | `MiniIOMobileFramebuffer.cpp`, `loader.c` | `CONFIG_FB_DIRECT` |  |
| `fb_direct_use` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_DIRECT_USE` |  |
| `fb_filter` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_FILTER` |  |
| `fb_hole` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_HOLE` |  |
| `fb_hole_x` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_HOLE_X` |  |
| `fb_hole_y` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_HOLE_Y` |  |
| `fb_hz` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_HZ` |  |
| `fb_intf` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_INTF` |  |
| `fb_measure` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_MEASURE` |  |
| `fb_night` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_NIGHT` |  |
| `fb_opaque` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_OPAQUE` |  |
| `fb_present_lead` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_PRESENT_LEAD` |  |
| `fb_present_now` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_PRESENT_NOW` |  |
| `fb_pri` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_PRI` |  |
| `fb_queue` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_QUEUE` |  |
| `fb_rows` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_ROWS` |  |
| `fb_scan` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_SCAN` |  |
| `fb_scan_miss` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_SCAN_MISS` |  |
| `fb_sleep` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_SLEEP` |  |
| `fb_slots` | KL | `MiniIOMobileFramebuffer.cpp`, `loader.c` | `CONFIG_FB_SLOTS` |  |
| `fb_slots_more` | KL | `MiniIOMobileFramebuffer.cpp`, `loader.c` | `CONFIG_FB_SLOTS_MORE` |  |
| `fb_slots_pa` | KL | `MiniIOMobileFramebuffer.cpp`, `loader.c` | `CONFIG_FB_SLOTS_PA` |  |
| `fb_stats` | K | `MiniIOMobileFramebuffer.cpp`, `hakios.adreno.c` | `CONFIG_FB_STATS` |  |
| `fb_swap_async` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_SWAP_ASYNC` |  |
| `fb_swap_early` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_SWAP_EARLY` |  |
| `fb_swap_wait` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_SWAP_WAIT` |  |
| `fb_threads` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_THREADS` |  |
| `fb_vsync` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_VSYNC` |  |
| `fb_vsync_dark` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_VSYNC_DARK` |  |
| `fb_vsync_lead` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_VSYNC_LEAD` |  |
| `fb_yuv` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FB_YUV` |  |
| `fbheight` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FBHEIGHT` |  |
| `fbscale` | KU | `MiniIOMobileFramebuffer.cpp`, `inject.c` | `CONFIG_FBSCALE` |  |
| `fbsubtype` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FBSUBTYPE` |  |
| `fbtrace` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_FBTRACE` |  |
| `fbwidth` | KU | `MiniIOMobileFramebuffer.cpp`, `inject_sb.c` | `CONFIG_FBWIDTH` |  |
| `gl_drawn_seed` | KU | `MiniIOSurface.cpp`, `eagl.c`, `eagl_app.c` | `CONFIG_GL_DRAWN_SEED` |  |
| `gl_driver_prio` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GL_DRIVER_PRIO` |  |
| `gl_gpu_trace` | U | `gl_osmesa.c`, `gl_osmesa_app.c` | `CONFIG_GL_GPU_TRACE` |  |
| `gl_ir3_threads` | U | `gl_osmesa.c`, `gl_osmesa_app.c` | `CONFIG_GL_IR3_THREADS` |  |
| `gl_nodefer` | U | `gl_osmesa.c`, `gl_osmesa_app.c` | `CONFIG_GL_NODEFER` |  |
| `gl_restore_sysmem_draws` | U | `gl_osmesa.c`, `gl_osmesa_app.c` | `CONFIG_GL_RESTORE_SYSMEM_DRAWS` |  |
| `gl_state_stream` | U | `gl_osmesa.c`, `gl_osmesa_app.c` | `CONFIG_GL_STATE_STREAM` |  |
| `gl_wrap_once` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GL_WRAP_ONCE` |  |
| `glblit` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLBLIT` |  |
| `glcensus` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLCENSUS` |  |
| `glcheck` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLCHECK` |  |
| `glcopy` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLCOPY` |  |
| `glearly` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLEARLY` |  |
| `glenv` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLENV` |  |
| `glfetch` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLFETCH` |  |
| `glframes` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLFRAMES` |  |
| `glgroup` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLGROUP` |  |
| `glnumbers` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLNUMBERS` |  |
| `glplain` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLPLAIN` |  |
| `glprecision` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLPRECISION` |  |
| `glprobe` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLPROBE` |  |
| `glprof` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLPROF` |  |
| `glprof_thread` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLPROF_THREAD` |  |
| `glshaders` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLSHADERS` |  |
| `glshow` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLSHOW` |  |
| `glshow_part` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLSHOW_PART` |  |
| `glshow_zoom` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLSHOW_ZOOM` |  |
| `glskip` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLSKIP` |  |
| `glslow` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLSLOW` |  |
| `glsync` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLSYNC` |  |
| `gltargetcopy` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTARGETCOPY` |  |
| `gltrace` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE` |  |
| `gltrace_at` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_AT` |  |
| `gltrace_corners` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_CORNERS` |  |
| `gltrace_draws` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_DRAWS` |  |
| `gltrace_frames` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_FRAMES` |  |
| `gltrace_function` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_FUNCTION` |  |
| `gltrace_lit` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_LIT` |  |
| `gltrace_look` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_LOOK` |  |
| `gltrace_place` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_PLACE` |  |
| `gltrace_shaders` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_SHADERS` |  |
| `gltrace_uniforms` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLTRACE_UNIFORMS` |  |
| `glwait` | U | `eagl.c`, `eagl_app.c` | `CONFIG_GLWAIT` |  |
| `gpu` | K | `hakios.adreno.c` | `CONFIG_GPU` |  |
| `gpu_anim_floor` | K | `hakios.adreno.c` | `CONFIG_GPU_ANIM_FLOOR` |  |
| `gpu_cached` | K | `hakios.gpu.cpp` | `CONFIG_GPU_CACHED` |  |
| `gpu_dcvs` | K | `hakios.adreno.c` | `CONFIG_GPU_DCVS` |  |
| `gpu_exact` | K | `hakios.adreno.c` | `CONFIG_GPU_EXACT` |  |
| `gpu_fixes` | K | `hakios.adreno.c` | `CONFIG_GPU_FIXES` |  |
| `gpu_hwcg` | K | `hakios.adreno.c` | `CONFIG_GPU_HWCG` |  |
| `gpu_inval_scan` | K | `hakios.gpu.cpp` | `CONFIG_GPU_INVAL_SCAN` |  |
| `gpu_irq` | K | `hakios.adreno.c` | `CONFIG_GPU_IRQ` |  |
| `gpu_keep` | K | `hakios.gpu.cpp` | `CONFIG_GPU_KEEP` |  |
| `gpu_level` | K | `hakios.adreno.c` | `CONFIG_GPU_LEVEL` |  |
| `gpu_log` | K | `hakios.adreno.c` | `CONFIG_GPU_LOG` |  |
| `gpu_push_gpuonly` | K | `hakios.gpu.cpp` | `CONFIG_GPU_PUSH_GPUONLY` |  |
| `gpu_push_ms` | K | `hakios.gpu.cpp` | `CONFIG_GPU_PUSH_MS` |  |
| `gpu_push_write` | K | `hakios.gpu.cpp` | `CONFIG_GPU_PUSH_WRITE` |  |
| `gpu_recover` | K | `hakios.gpu.cpp` | `CONFIG_GPU_RECOVER` |  |
| `gpu_ring_switch` | K | `hakios.adreno.c` | `CONFIG_GPU_RING_SWITCH` |  |
| `gpu_sleep` | K | `hakios.gpu.cpp` | `CONFIG_GPU_SLEEP` |  |
| `gpu_sleep_cx` | K | `hakios.adreno.c` | `CONFIG_GPU_SLEEP_CX` |  |
| `gpu_sleep_test` | K | `hakios.adreno.c` | `CONFIG_GPU_SLEEP_TEST` |  |
| `gpu_spaces` | K | `hakios.adreno.c` | `CONFIG_GPU_SPACES` |  |
| `gpu_test_hang` | K | `hakios.gpu.cpp` | `CONFIG_GPU_TEST_HANG` |  |
| `gpu_test_nomem` | K | `hakios.gpu.cpp` | `CONFIG_GPU_TEST_NOMEM` |  |
| `gpu_wrap` | K | `hakios.gpu.cpp` | `CONFIG_GPU_WRAP` |  |
| `gpu_wrap_ms` | K | `hakios.gpu.cpp` | `CONFIG_GPU_WRAP_MS` |  |
| `gpugov` | K | `hakios.adreno.c` | `CONFIG_GPUGOV` |  |
| `gpugov_down` | K | `hakios.adreno.c` | `CONFIG_GPUGOV_DOWN` |  |
| `gpugov_down_ms` | K | `hakios.adreno.c` | `CONFIG_GPUGOV_DOWN_MS` |  |
| `gpugov_idle` | K | `hakios.adreno.c` | `CONFIG_GPUGOV_IDLE` |  |
| `gpugov_jump` | K | `hakios.adreno.c` | `CONFIG_GPUGOV_JUMP` |  |
| `gpugov_touch_ms` | K | `hakios.adreno.c` | `CONFIG_GPUGOV_TOUCH_MS` |  |
| `gpugov_up` | K | `hakios.adreno.c` | `CONFIG_GPUGOV_UP` |  |
| `hakios_kver` | K | `MiniIOMobileFramebuffer.cpp`, `hakios.version.c` |  | the loader (from the payload's kernel.ver) |
| `hdb_screen` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_HDB_SCREEN` |  |
| `mdp_clk` | K | `munch_dsi.c` | `CONFIG_MDP_CLK` |  |
| `mesa_cache` | U | `alioth_metal.m`, `gl_osmesa.c`, `gl_osmesa_app.c` | `CONFIG_MESA_CACHE` |  |
| `mesa_cache_files` | U | `alioth_metal.m`, `gl_osmesa.c`, `gl_osmesa_app.c` | `CONFIG_MESA_CACHE_FILES` |  |
| `metal` | KU | `HakiosMetal.m`, `MiniIOMobileFramebuffer.cpp`, `inject_alioth_metal.c`, `inject_sb.c` | `CONFIG_METAL` |  |
| `metal_driver` | KU | `MiniIOMobileFramebuffer.cpp`, `inject_alioth_metal.c` | `CONFIG_METAL_DRIVER` |  |
| `metal_plugin` | KU | `MiniIOMobileFramebuffer.cpp`, `alioth_metal_plugin.m` | `CONFIG_METAL_PLUGIN` |  |
| `metal_procs` | KU | `MiniIOMobileFramebuffer.cpp`, `alioth_metal_plugin.m` | `CONFIG_METAL_PROCS` |  |
| `panel` | K | `munch_dsi.c` | `CONFIG_PANEL` |  |
| `panel_11bit` | K | `munch_dsi.c` | `CONFIG_PANEL_11BIT` |  |
| `panel_bl_curve` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_PANEL_BL_CURVE` |  |
| `panel_bl_nits` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_PANEL_BL_NITS` |  |
| `panel_check` | K | `munch_dsi.c` | `CONFIG_PANEL_CHECK` |  |
| `panel_dcs` | K | `munch_dsi.c` | `CONFIG_PANEL_DCS` |  |
| `panel_hs` | K | `munch_dsi.c` | `CONFIG_PANEL_HS` |  |
| `panel_hz` | K | `hakios.munch_flip.c`, `munch_dsi.c` | `CONFIG_PANEL_HZ` |  |
| `panel_level` | K | `MiniIOMobileFramebuffer.cpp`, `munch_dsi.c` | `CONFIG_PANEL_LEVEL` |  |
| `panel_pause` | K | `munch_dsi.c` | `CONFIG_PANEL_PAUSE` |  |
| `panel_sleep` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_PANEL_SLEEP` |  |
| `panel_te120` | K | `munch_dsi.c` | `CONFIG_PANEL_TE120` |  |
| `rec_mb` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_REC_MB` |  |
| `rec_ring` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_REC_RING` |  |
| `rec_secs` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_REC_SECS` |  |
| `rec_start` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_REC_START` |  |
| `rec_step` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_REC_STEP` |  |
| `refresh_idle` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_REFRESH_IDLE` |  |
| `refresh_idle_ms` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_REFRESH_IDLE_MS` |  |
| `screen_power` | K | `MiniIOMobileFramebuffer.cpp` | `CONFIG_SCREEN_POWER` |  |
| `surf_clear` | K | `MiniIOSurface.cpp` | `CONFIG_SURF_CLEAR` |  |
| `surf_events` | K | `MiniIOSurface.cpp` | `CONFIG_SURF_EVENTS` |  |
| `surf_wrap` | K | `MiniIOSurface.cpp` | `CONFIG_SURF_WRAP` |  |
| `surftrace` | K | `MiniIOSurface.cpp` | `CONFIG_SURFTRACE` |  |
| `surftrace_of` | K | `MiniIOSurface.cpp` | `CONFIG_SURFTRACE_OF` |  |
| `touch_lat` | KU | `HakiosMetalCA.m`, `MiniIOMobileFramebuffer.cpp`, `eagl.c`, `eagl_app.c`, `hakios.goodix.c`, `hakios.gpu.cpp`, `hakios.input.c`, `hakios.munch_touch.c`, `inject.c`, `inject_sb.c` | `CONFIG_TOUCH_LAT` |  |
| `touch_sync` | K | `MiniIOMobileFramebuffer.cpp`, `hakios.input.c` | `CONFIG_TOUCH_SYNC` |  |
| `var_store` | KLU | `gl_osmesa.c`, `gl_osmesa_app.c`, `gnss_bootargs.h`, `hakios.munch_x55.c`, `hakios.otg.c`, `init.c`, `inject_np.m`, `inject_ui.c`, `loader.c`, `usbmount.c` | `CONFIG_VAR_STORE` |  |
| `vblur` | U | `eagl.c`, `eagl_app.c` | `CONFIG_VBLUR` |  |
| `wifi_ps_dark` | K | `munch_dsi.c` | `CONFIG_WIFI_PS_DARK` |  |

## Security stand-ins (3)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `munch_passcode` | KLU | `MiniAppleKeyStore.cpp`, `init.c`, `inject_sb.c`, `loader.c` | `CONFIG_MUNCH_PASSCODE` |  |
| `privs` | K | `kern_minimac.c` | `CONFIG_PRIVS` |  |
| `sbx` | K | `kern_minimac.c` | `CONFIG_SBX` |  |

## Wi-Fi (56)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `pcie_sid` | K | `hakios.munch_mhi.c`, `hakios.wifi.c` | `CONFIG_PCIE_SID` |  |
| `pcie_sid_mask` | K | `hakios.munch_mhi.c`, `hakios.wifi.c` | `CONFIG_PCIE_SID_MASK` |  |
| `wifi` | KU | `hakios.wifi.c`, `hk_wifijoin.c` | `CONFIG_WIFI` |  |
| `wifi_again` | K | `hakios.wifi.c` | `CONFIG_WIFI_AGAIN` |  |
| `wifi_answers` | K | `hakios.apple80211.c` | `CONFIG_WIFI_ANSWERS` |  |
| `wifi_ask` | K | `hakios.wifi.c` | `CONFIG_WIFI_ASK` |  |
| `wifi_ba` | K | `lx_80211.c` | `CONFIG_WIFI_BA` | implied by wifi=1 |
| `wifi_cal` | K | `hakios.wlfw.c` | `CONFIG_WIFI_CAL` |  |
| `wifi_ce_storm` | K | `lx_bus.c` | `CONFIG_WIFI_CE_STORM` |  |
| `wifi_dirty` | K | `hakios.wifi.c` | `CONFIG_WIFI_DIRTY` |  |
| `wifi_eap_assoc` | K | `hakios.apple80211.c` | `CONFIG_WIFI_EAP_ASSOC` |  |
| `wifi_eap_wait` | K | `lx_80211.c` | `CONFIG_WIFI_EAP_WAIT` |  |
| `wifi_file` | K | `hakios.wifi.c` | `CONFIG_WIFI_FILE` |  |
| `wifi_fine` | K | `hakios.wifi.c` | `CONFIG_WIFI_FINE` |  |
| `wifi_he` | K | `lx_80211.c` | `CONFIG_WIFI_HE` |  |
| `wifi_hold` | K | `lx_bus.c` | `CONFIG_WIFI_HOLD` |  |
| `wifi_ht_ampdu` | K | `lx_80211.c` | `CONFIG_WIFI_HT_AMPDU` |  |
| `wifi_idle` | K | `hakios.munch_mhi.c`, `hakios.wifi.c`, `lx_base.c`, `lx_bus.c` | `CONFIG_WIFI_IDLE` |  |
| `wifi_irq` | K | `lx_bus.c` | `CONFIG_WIFI_IRQ` | implied by wifi=1 |
| `wifi_join` | K | `lx_bus.c` | `CONFIG_WIFI_JOIN` |  |
| `wifi_keep` | K | `hakios.wifi.c` | `CONFIG_WIFI_KEEP` | implied by wifi=1 |
| `wifi_leave_quiet` | K | `hakios.sta.c` | `CONFIG_WIFI_LEAVE_QUIET` |  |
| `wifi_listen` | K | `hakios.wifi.c` | `CONFIG_WIFI_LISTEN` |  |
| `wifi_loud` | K | `hakios.wifi.c` | `CONFIG_WIFI_LOUD` |  |
| `wifi_lx` | K | `hakios.wifi.c`, `lx_bus.c` | `CONFIG_WIFI_LX` | implied by wifi=1 (as 2) |
| `wifi_lx_step` | K | `lx_base.c` | `CONFIG_WIFI_LX_STEP` |  |
| `wifi_mac` | K | `hakios.wifi.c` | `CONFIG_WIFI_MAC` |  |
| `wifi_mimo` | K | `lx_80211.c` | `CONFIG_WIFI_MIMO` |  |
| `wifi_mission` | K | `hakios.wlfw.c` | `CONFIG_WIFI_MISSION` |  |
| `wifi_mon_ms` | K | `lx_base.c` | `CONFIG_WIFI_MON_MS` |  |
| `wifi_new` | K | `hakios.wifi.c` | `CONFIG_WIFI_NEW` |  |
| `wifi_off_wait` | K | `lx_bus.c` | `CONFIG_WIFI_OFF_WAIT` |  |
| `wifi_pause` | K | `hakios.wifi.c` | `CONFIG_WIFI_PAUSE` |  |
| `wifi_predeauth` | K | `lx_80211.c` | `CONFIG_WIFI_PREDEAUTH` |  |
| `wifi_quiet` | K | `lx_bus.c` | `CONFIG_WIFI_QUIET` |  |
| `wifi_radio_read` | K | `hakios.wifi.c` | `CONFIG_WIFI_RADIO_READ` |  |
| `wifi_ready` | K | `hakios.wlfw.c` | `CONFIG_WIFI_READY` |  |
| `wifi_retry` | K | `hakios.sta.c` | `CONFIG_WIFI_RETRY` |  |
| `wifi_return` | K | `hakios.wifi.c` | `CONFIG_WIFI_RETURN` |  |
| `wifi_rssi_bounds` | K | `hakios.apple80211.c` | `CONFIG_WIFI_RSSI_BOUNDS` |  |
| `wifi_rssi_event` | K | `hakios.apple80211.c` | `CONFIG_WIFI_RSSI_EVENT` |  |
| `wifi_rssi_threshold` | K | `hakios.apple80211.c` | `CONFIG_WIFI_RSSI_THRESHOLD` |  |
| `wifi_sae` | K | `hakios.apple80211.c`, `lx_80211.c` | `CONFIG_WIFI_SAE` |  |
| `wifi_scan` | K | `lx_bus.c` | `CONFIG_WIFI_SCAN` |  |
| `wifi_set_root` | K | `hakios.apple80211.c` | `CONFIG_WIFI_SET_ROOT` |  |
| `wifi_settings` | K | `hakios.sta.c` | `CONFIG_WIFI_SETTINGS` |  |
| `wifi_smmu` | K | `hakios.wifi.c` | `CONFIG_WIFI_SMMU` | implied by wifi=1 (as 2) |
| `wifi_station` | K | `lx_bus.c` | `CONFIG_WIFI_STATION` | implied by wifi=1 |
| `wifi_step` | K | `hakios.wifi.c` | `CONFIG_WIFI_STEP` |  |
| `wifi_test_fail` | K | `hakios.sta.c` | `CONFIG_WIFI_TEST_FAIL` |  |
| `wifi_wait` | K | `hakios.wifi.c` | `CONFIG_WIFI_WAIT` |  |
| `wifi_watch` | K | `hakios.wifi.c` | `CONFIG_WIFI_WATCH` |  |
| `wifi_wide` | K | `lx_80211.c` | `CONFIG_WIFI_WIDE` | implied by wifi=1 |
| `wifi_wpa3_refuse` | K | `hakios.apple80211.c` | `CONFIG_WIFI_WPA3_REFUSE` |  |
| `wifi_wpa_strict` | K | `lx_80211.c` | `CONFIG_WIFI_WPA_STRICT` |  |
| `wifi_wq_idle` | K | `hakios.wifi.c`, `lx_base.c` | `CONFIG_WIFI_WQ_IDLE` |  |

## Cellular (54)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `cell_ipv4_guard` | K | `hakios.cell.c` | `CONFIG_CELL_IPV4_GUARD` |  |
| `modem` | K | `hakios.mpss.c` | `CONFIG_MODEM` |  |
| `modem_again` | K | `hakios.mpss.c` | `CONFIG_MODEM_AGAIN` |  |
| `modem_apn` | K | `hakios.mpss.c` | `CONFIG_MODEM_APN` |  |
| `modem_buffer` | K | `hakios.mpss.c` | `CONFIG_MODEM_BUFFER` |  |
| `modem_data_nobind` | K | `hakios.mpss.c` | `CONFIG_MODEM_DATA_NOBIND` |  |
| `modem_data_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_DATA_OFF` |  |
| `modem_data_wait` | K | `hakios.mpss.c` | `CONFIG_MODEM_DATA_WAIT` |  |
| `modem_dpm_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_DPM_OFF` |  |
| `modem_ipa` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA` |  |
| `modem_ipa_bus_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_BUS_OFF` |  |
| `modem_ipa_data_off` | K | `hakios.ipa.c` | `CONFIG_MODEM_IPA_DATA_OFF` |  |
| `modem_ipa_data_trace` | K | `hakios.cell.c`, `hakios.ipa.c` | `CONFIG_MODEM_IPA_DATA_TRACE` |  |
| `modem_ipa_fw` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_FW` |  |
| `modem_ipa_fw_at` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_FW_AT` |  |
| `modem_ipa_gsi_enable` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_GSI_ENABLE` |  |
| `modem_ipa_item` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_ITEM` |  |
| `modem_ipa_no_probe` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_NO_PROBE` |  |
| `modem_ipa_quiet` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_QUIET` |  |
| `modem_ipa_raw` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_RAW` |  |
| `modem_ipa_routes` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_ROUTES` |  |
| `modem_ipa_skip_uc` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_SKIP_UC` |  |
| `modem_ipa_smmu_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_IPA_SMMU_OFF` |  |
| `modem_keep` | K | `hakios.mpss.c` | `CONFIG_MODEM_KEEP` |  |
| `modem_listen` | K | `hakios.mpss.c` | `CONFIG_MODEM_LISTEN` |  |
| `modem_nas_wait` | K | `hakios.mpss.c` | `CONFIG_MODEM_NAS_WAIT` |  |
| `modem_new` | K | `hakios.mpss.c` | `CONFIG_MODEM_NEW` |  |
| `modem_no_ipa_qmi` | K | `hakios.mpss.c` | `CONFIG_MODEM_NO_IPA_QMI` |  |
| `modem_no_nav` | K | `hakios.mpss.c` | `CONFIG_MODEM_NO_NAV` |  |
| `modem_no_tftp` | K | `hakios.mpss.c` | `CONFIG_MODEM_NO_TFTP` |  |
| `modem_online` | K | `hakios.mpss.c` | `CONFIG_MODEM_ONLINE` |  |
| `modem_pause` | K | `hakios.mpss.c` | `CONFIG_MODEM_PAUSE` |  |
| `modem_return` | K | `hakios.mpss.c` | `CONFIG_MODEM_RETURN` |  |
| `modem_rmtfs_delay` | K | `hakios.mpss.c` | `CONFIG_MODEM_RMTFS_DELAY` |  |
| `modem_rmtfs_rw_fake` | K | `hakios.mpss.c` | `CONFIG_MODEM_RMTFS_RW_FAKE` |  |
| `modem_rmtfs_rw_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_RMTFS_RW_OFF` |  |
| `modem_share_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_SHARE_OFF` |  |
| `modem_share_test` | K | `hakios.mpss.c` | `CONFIG_MODEM_SHARE_TEST` |  |
| `modem_sim_probe_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_SIM_PROBE_OFF` |  |
| `modem_sim_switch_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_SIM_SWITCH_OFF` |  |
| `modem_step` | K | `hakios.mpss.c` | `CONFIG_MODEM_STEP` |  |
| `modem_wait` | K | `hakios.mpss.c` | `CONFIG_MODEM_WAIT` |  |
| `modem_wda_off` | K | `hakios.mpss.c` | `CONFIG_MODEM_WDA_OFF` |  |
| `soc_cmd_db` | K | `hakios.mpss.c` | `CONFIG_SOC_CMD_DB` |  |
| `soc_gsi_base` | K | `hakios.ipa.c` | `CONFIG_SOC_GSI_BASE` |  |
| `soc_imem` | K | `hakios.mpss.c` | `CONFIG_SOC_IMEM` |  |
| `soc_ipa_base` | K | `hakios.ipa.c` | `CONFIG_SOC_IPA_BASE` |  |
| `soc_ipa_fw` | K | `hakios.mpss.c` | `CONFIG_SOC_IPA_FW` |  |
| `soc_ipa_stream` | K | `hakios.mpss.c` | `CONFIG_SOC_IPA_STREAM` |  |
| `soc_ipa_stream_uc` | K | `hakios.mpss.c` | `CONFIG_SOC_IPA_STREAM_UC` |  |
| `soc_mpss_mem` | K | `hakios.mpss.c` | `CONFIG_SOC_MPSS_MEM` |  |
| `soc_pas_ipa` | K | `hakios.mpss.c` | `CONFIG_SOC_PAS_IPA` |  |
| `soc_pas_mpss` | K | `hakios.mpss.c` | `CONFIG_SOC_PAS_MPSS` |  |
| `soc_smem` | K | `hakios.mpss.c`, `hakios.socinfo.c` | `CONFIG_SOC_SMEM` |  |

## Audio and battery (60)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `adsp` | K | `hakios.adsp.c` | `CONFIG_ADSP` |  |
| `adsp_again` | K | `hakios.adsp.c` | `CONFIG_ADSP_AGAIN` |  |
| `adsp_apr_wait` | K | `hakios.adsp.c` | `CONFIG_ADSP_APR_WAIT` |  |
| `adsp_keep` | K | `hakios.adsp.c` | `CONFIG_ADSP_KEEP` |  |
| `adsp_listen` | K | `hakios.adsp.c` | `CONFIG_ADSP_LISTEN` |  |
| `adsp_mdt_strict` | K | `hakios.adsp.c` | `CONFIG_ADSP_MDT_STRICT` |  |
| `adsp_new` | K | `hakios.adsp.c` | `CONFIG_ADSP_NEW` |  |
| `adsp_pause` | K | `hakios.adsp.c` | `CONFIG_ADSP_PAUSE` |  |
| `adsp_queue_repair` | K | `hakios.adsp.c` | `CONFIG_ADSP_QUEUE_REPAIR` |  |
| `adsp_return` | K | `hakios.adsp.c` | `CONFIG_ADSP_RETURN` |  |
| `adsp_step` | K | `hakios.adsp.c` | `CONFIG_ADSP_STEP` |  |
| `adsp_wait` | K | `hakios.adsp.c` | `CONFIG_ADSP_WAIT` |  |
| `amp_hold_ms` | K | `hakios.sound.c` | `CONFIG_AMP_HOLD_MS` |  |
| `amp_lead_ms` | K | `hakios.sound.c` | `CONFIG_AMP_LEAD_MS` |  |
| `amp_look_ms` | K | `hakios.sound.c` | `CONFIG_AMP_LOOK_MS` |  |
| `battery` | KL | `hakios.adsp.c`, `hakios.battery.c`, `hakios.munch_battery.c`, `loader.c` | `CONFIG_BATTERY` |  |
| `battery_shared_pa` | K | `hakios.battery.c` |  | the loader (the address of its charger page) |
| `battery_stop` | K | `hakios.battguard.c`, `hakios.munch_battery.c` | `CONFIG_BATTERY_STOP` |  |
| `battery_stop_poll` | K | `hakios.battguard.c` | `CONFIG_BATTERY_STOP_POLL` |  |
| `battery_time` | K | `hakios.battery.cpp` | `CONFIG_BATTERY_TIME` |  |
| `battmgr` | K | `hakios.adsp.c` | `CONFIG_BATTMGR` |  |
| `glink_follow` | K | `hakios.adsp.c` | `CONFIG_GLINK_FOLLOW` |  |
| `glink_idle` | K | `hakios.adsp.c`, `hakios.munch_slpi.c` | `CONFIG_GLINK_IDLE` |  |
| `mic` | K | `hakios.mic.c` | `CONFIG_MIC` |  |
| `mic_adc` | K | `hakios.mic.c` | `CONFIG_MIC_ADC` |  |
| `mic_dec` | K | `hakios.mic.c` | `CONFIG_MIC_DEC` |  |
| `mic_idle` | K | `hakios.mic.c` | `CONFIG_MIC_IDLE` |  |
| `mic_input` | K | `hakios.mic.c` | `CONFIG_MIC_INPUT` |  |
| `mic_lane` | K | `hakios.mic.c` | `CONFIG_MIC_LANE` |  |
| `mic_main` | K | `hakios.mic.c` | `CONFIG_MIC_MAIN` |  |
| `mic_mport` | K | `hakios.mic.c` | `CONFIG_MIC_MPORT` |  |
| `mic_off1` | K | `hakios.mic.c` | `CONFIG_MIC_OFF1` |  |
| `mic_reset_func` | K | `hakios.mic.c` | `CONFIG_MIC_RESET_FUNC` |  |
| `mic_secs` | K | `hakios.mic.c` | `CONFIG_MIC_SECS` |  |
| `mic_si` | K | `hakios.mic.c` | `CONFIG_MIC_SI` |  |
| `mic_tap` | K | `hakios.mic.c` | `CONFIG_MIC_TAP` |  |
| `mic_test` | K | `hakios.mic.c` | `CONFIG_MIC_TEST` |  |
| `munch_mic_dual` | K | `hakios.mic.c` | `CONFIG_MUNCH_MIC_DUAL` |  |
| `munch_modem_voice` | KU | `hakios.adsp.c`, `hakios.munch_x55.c`, `hakios.sound.c`, `hk_telephony.m`, `munch_voice.m`, `munch_voice_phone.m` | `CONFIG_MUNCH_MODEM_VOICE` |  |
| `munch_modem_voice_audio` | K | `hakios.adsp.c`, `hakios.munch_x55.c`, `hakios.sound.c` | `CONFIG_MUNCH_MODEM_VOICE_AUDIO` |  |
| `rec_sound` | K | `hakios.audio.c` | `CONFIG_REC_SOUND` |  |
| `rec_sound_fed` | K | `hakios.audio.c` | `CONFIG_REC_SOUND_FED` |  |
| `rec_sound_mic` | K | `hakios.audio.c` | `CONFIG_REC_SOUND_MIC` |  |
| `root_apfs` | KLU | `hakios.adsp.c`, `hakios.munch_x55.c`, `hakios.otg.c`, `hakios.sound.c`, `init.c`, `inject_ui.c`, `loader.c`, `usbmount.c` | `CONFIG_ROOT_APFS` |  |
| `sound` | K | `hakios.munch_amp.c`, `hakios.sound.c` | `CONFIG_SOUND` |  |
| `sound_below` | K | `hakios.sound.c` | `CONFIG_SOUND_BELOW` |  |
| `sound_bits` | K | `hakios.sound.c` | `CONFIG_SOUND_BITS` |  |
| `sound_feed_wait` | K | `hakios.sound.c` | `CONFIG_SOUND_FEED_WAIT` |  |
| `sound_gain` | K | `hakios.sound.c` | `CONFIG_SOUND_GAIN` |  |
| `sound_guard_as` | K | `hakios.sound.c` | `CONFIG_SOUND_GUARD_AS` |  |
| `sound_idle` | K | `hakios.sound.c` | `CONFIG_SOUND_IDLE` |  |
| `sound_pause` | K | `hakios.sound.c` | `CONFIG_SOUND_PAUSE` |  |
| `sound_rate` | K | `hakios.sound.c` | `CONFIG_SOUND_RATE` |  |
| `sound_reclaim` | K | `hakios.sound.c` | `CONFIG_SOUND_RECLAIM` |  |
| `sound_secs` | K | `hakios.sound.c` | `CONFIG_SOUND_SECS` |  |
| `sound_step_pause_ms` | K | `hakios.sound.c` | `CONFIG_SOUND_STEP_PAUSE_MS` |  |
| `speaker_probe` | K | `hakios.munch_speaker.c`, `hakios.speaker.c` | `CONFIG_SPEAKER_PROBE` |  |
| `virtio_sound` | K | `hakios.virtio_sound.c` | `CONFIG_VIRTIO_SOUND` |  |
| `voice_audio` | K | `hakios.munch_x55.c`, `hakios.sound.c` | `CONFIG_VOICE_AUDIO` |  |
| `voice_mic` | K | `hakios.sound.c` | `CONFIG_VOICE_MIC` |  |

## Cameras (14)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `cam` | KL | `hakios.camera.c`, `loader.c` | `CONFIG_CAM` |  |
| `cam_after` | K | `hakios.camera.c` | `CONFIG_CAM_AFTER` |  |
| `cam_fake` | K | `hakios.camera.c` | `CONFIG_CAM_FAKE` |  |
| `cam_fake_fps` | K | `hakios.camera.c` | `CONFIG_CAM_FAKE_FPS` |  |
| `cam_frames` | K | `hakios.camera.c` | `CONFIG_CAM_FRAMES` |  |
| `cam_gain` | K | `hakios.camera.c` | `CONFIG_CAM_GAIN` |  |
| `cam_imx582` | K | `hakios.camera.c` | `CONFIG_CAM_IMX582` |  |
| `cam_keep_mb` | K | `hakios.camera.c` | `CONFIG_CAM_KEEP_MB` |  |
| `cam_mode` | K | `hakios.camera.c` | `CONFIG_CAM_MODE` |  |
| `cam_pattern` | K | `hakios.camera.c` | `CONFIG_CAM_PATTERN` |  |
| `cam_sensor` | K | `hakios.camera.c` | `CONFIG_CAM_SENSOR` |  |
| `cam_settle` | K | `hakios.camera.c` | `CONFIG_CAM_SETTLE` |  |
| `cam_shutter` | K | `hakios.camera.c` | `CONFIG_CAM_SHUTTER` |  |
| `cam_vblank` | K | `hakios.camera.c` | `CONFIG_CAM_VBLANK` |  |

## Touch and buttons (32)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `buttons` | K | `hakios.buttons.c` | `CONFIG_BUTTONS` |  |
| `buttons_steps` | K | `hakios.buttons.c` | `CONFIG_BUTTONS_STEPS` |  |
| `keys_dark_ms` | K | `hakios.buttons.c` | `CONFIG_KEYS_DARK_MS` |  |
| `keys_let_go` | K | `hakios.buttons.c` | `CONFIG_KEYS_LET_GO` |  |
| `loader_leave` | K | `hakios.input.c` | `CONFIG_LOADER_LEAVE` |  |
| `press_power` | K | `hakios.buttons.c` | `CONFIG_PRESS_POWER` |  |
| `press_power_ms` | K | `hakios.buttons.c` | `CONFIG_PRESS_POWER_MS` |  |
| `press_power_n` | K | `hakios.buttons.c` | `CONFIG_PRESS_POWER_N` |  |
| `screen_capture` | KL | `hakios.input.c`, `hakios.munch_flip.c`, `loader.c` | `CONFIG_SCREEN_CAPTURE` |  |
| `syssleep` | K | `(patch)`, `GenericARMPE.cpp`, `hakios.buttons.c`, `hakios.cpufreq.c` | `CONFIG_SYSSLEEP` |  |
| `touch_confirm` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_CONFIRM` |  |
| `touch_crc0` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_CRC0` |  |
| `touch_dark` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_DARK` |  |
| `touch_dark_stop` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_DARK_STOP` |  |
| `touch_dummy` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_DUMMY` |  |
| `touch_edge` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_EDGE` |  |
| `touch_exit` | K | `hakios.input.c` | `CONFIG_TOUCH_EXIT` |  |
| `touch_flip` | K | `hakios.goodix.c`, `hakios.munch_touch.c` | `CONFIG_TOUCH_FLIP` |  |
| `touch_ghost` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_GHOST` |  |
| `touch_guard` | K | `hakios.input.c` | `CONFIG_TOUCH_GUARD` |  |
| `touch_lift` | K | `hakios.goodix.c`, `hakios.munch_touch.c` | `CONFIG_TOUCH_LIFT` |  |
| `touch_lift_ms` | K | `hakios.goodix.c`, `hakios.munch_touch.c` | `CONFIG_TOUCH_LIFT_MS` |  |
| `touch_min_area` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_MIN_AREA` |  |
| `touch_poll_us` | K | `hakios.goodix.c`, `hakios.munch_touch.c` | `CONFIG_TOUCH_POLL_US` |  |
| `touch_rate` | K | `hakios.goodix.c` | `CONFIG_TOUCH_RATE` |  |
| `touch_read_ctrl` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_READ_CTRL` |  |
| `touch_spi_hz` | K | `hakios.goodix.c`, `hakios.munch_touch.c` | `CONFIG_TOUCH_SPI_HZ` |  |
| `touch_stat` | K | `hakios.munch_touch.c` | `CONFIG_TOUCH_STAT` |  |
| `touch_sync_lead` | K | `hakios.input.c` | `CONFIG_TOUCH_SYNC_LEAD` |  |
| `touch_wake` | KU | `hakios.input.c`, `inject.c` | `CONFIG_TOUCH_WAKE` |  |
| `touchscreen` | K | `hakios.buttons.c`, `hakios.goodix.c`, `hakios.munch_touch.c` | `CONFIG_TOUCHSCREEN` |  |
| `virtio_input` | K | `hakios.virtio_input.c` | `CONFIG_VIRTIO_INPUT` |  |

## NFC and sensors (17)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `corenfc` | U | `corenfc_server.m` | `CONFIG_CORENFC` |  |
| `corenfc_ndef` | U | `corenfc_server.m` | `CONFIG_CORENFC_NDEF` |  |
| `nfc` | KU | `corenfc_server.m`, `hakios.munch_nfc.c` | `CONFIG_NFC` |  |
| `nfc_poll_v` | K | `hakios.munch_nfc.c` | `CONFIG_NFC_POLL_V` |  |
| `orient_heartbeat` | K | `hakios.munch_slpi.c` | `CONFIG_ORIENT_HEARTBEAT` |  |
| `prox` | KU | `hakios.munch_slpi.c`, `inject.c` | `CONFIG_PROX` |  |
| `slpi` | KU | `hakios.munch_slpi.c`, `inject.c` | `CONFIG_SLPI` |  |
| `slpi_again` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_AGAIN` |  |
| `slpi_als_hz` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_ALS_HZ` |  |
| `slpi_keep` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_KEEP` |  |
| `slpi_listen` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_LISTEN` |  |
| `slpi_new` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_NEW` |  |
| `slpi_pause` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_PAUSE` |  |
| `slpi_return` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_RETURN` |  |
| `slpi_rpc_wait` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_RPC_WAIT` |  |
| `slpi_step` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_STEP` |  |
| `slpi_wait` | K | `hakios.munch_slpi.c` | `CONFIG_SLPI_WAIT` |  |

## Storage and APFS (44)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `apfs_cheap` | K | `apfs_vfsops.c` | `CONFIG_APFS_CHEAP` |  |
| `apfs_check` | K | `hakios.apfs_check.c` | `CONFIG_APFS_CHECK` |  |
| `apfs_chunk` | K | `hakios.apfs_check.c` | `CONFIG_APFS_CHUNK` |  |
| `apfs_contents` | K | `hakios.apfs_check.c` | `CONFIG_APFS_CONTENTS` |  |
| `apfs_depth` | K | `hakios.apfs_check.c` | `CONFIG_APFS_DEPTH` |  |
| `apfs_dev` | K | `hakios.apfs_check.c` | `CONFIG_APFS_DEV` |  |
| `apfs_hash` | K | `hakios.apfs_check.c` | `CONFIG_APFS_HASH` |  |
| `apfs_max` | K | `hakios.apfs_check.c` | `CONFIG_APFS_MAX` |  |
| `apfs_meta_cluster` | K | `apfs_vfsops.c` | `CONFIG_APFS_META_CLUSTER` |  |
| `apfs_mnt` | K | `hakios.apfs_check.c` | `CONFIG_APFS_MNT` |  |
| `apfs_par` | K | `apfs_vfsops.c` | `CONFIG_APFS_PAR` |  |
| `apfs_root_c` | K | `apfs_vfsops.c` | `CONFIG_APFS_ROOT_C` |  |
| `apfs_root_v` | K | `apfs_vfsops.c` | `CONFIG_APFS_ROOT_V` |  |
| `apfs_round` | K | `apfs_vfsops.c` | `CONFIG_APFS_ROUND` |  |
| `apfs_skip` | K | `hakios.apfs_check.c` | `CONFIG_APFS_SKIP` |  |
| `apfs_sparse` | K | `hakios.sparse.c` | `CONFIG_APFS_SPARSE` |  |
| `apfs_store_len` | K | `hakios.apfs_check.c` | `CONFIG_APFS_STORE_LEN` |  |
| `apfs_store_note` | K | `hakios.apfs_check.c` | `CONFIG_APFS_STORE_NOTE` |  |
| `apfs_store_seed` | K | `hakios.apfs_check.c` | `CONFIG_APFS_STORE_SEED` |  |
| `apfs_subtree` | K | `hakios.apfs_check.c` | `CONFIG_APFS_SUBTREE` |  |
| `apfs_threads` | K | `hakios.apfs_check.c` | `CONFIG_APFS_THREADS` |  |
| `apfs_ubc_read` | K | `apfs_vfsops.c` | `CONFIG_APFS_UBC_READ` |  |
| `apfs_volume` | K | `hakios.apfs_check.c` | `CONFIG_APFS_VOLUME` |  |
| `apfs_volume_at` | K | `hakios.apfs_check.c` | `CONFIG_APFS_VOLUME_AT` |  |
| `apfs_walkers` | K | `hakios.apfs_check.c` | `CONFIG_APFS_WALKERS` |  |
| `apfs_write_at` | K | `hakios.apfs_check.c` | `CONFIG_APFS_WRITE_AT` |  |
| `apfs_write_byte` | K | `hakios.apfs_check.c` | `CONFIG_APFS_WRITE_BYTE` |  |
| `apfs_write_len` | K | `hakios.apfs_check.c` | `CONFIG_APFS_WRITE_LEN` |  |
| `apfs_write_path` | K | `hakios.apfs_check.c` | `CONFIG_APFS_WRITE_PATH` |  |
| `dsu_data` | KLU | `(patch)`, `hakios.ufs.c`, `init.c`, `ipainstall.m`, `loader.c` | `CONFIG_DSU_DATA` |  |
| `ufs_bench` | K | `hakios.ufs.c` | `CONFIG_UFS_BENCH` |  |
| `ufs_check` | K | `hakios.ufs.c` | `CONFIG_UFS_CHECK` |  |
| `ufs_native` | KLU | `hakios.ufs.c`, `init.c`, `loader.c` | `CONFIG_UFS_NATIVE` |  |
| `ufs_native_bench` | K | `hakios.ufs.c` | `CONFIG_UFS_NATIVE_BENCH` |  |
| `ufs_native_buffer` | K | `hakios.ufshc.c` | `CONFIG_UFS_NATIVE_BUFFER` |  |
| `ufs_native_check` | K | `hakios.ufs.c` | `CONFIG_UFS_NATIVE_CHECK` |  |
| `ufs_native_hang` | K | `hakios.ufshc.c` | `CONFIG_UFS_NATIVE_HANG` |  |
| `ufs_native_leave` | K | `hakios.ufshc.c` | `CONFIG_UFS_NATIVE_LEAVE` |  |
| `ufs_native_slots` | K | `hakios.ufshc.c` | `CONFIG_UFS_NATIVE_SLOTS` |  |
| `ufs_native_spin` | K | `hakios.ufshc.c` | `CONFIG_UFS_NATIVE_SPIN` |  |
| `ufs_shared_pa` | K | `hakios.ufs.c` |  | the loader (the address of its block-service page) |
| `ufs_write` | KLU | `hakios.otg.c`, `hakios.ufs.c`, `init.c`, `loader.c` | `CONFIG_UFS_WRITE` |  |
| `var_save_ms` | K | `hakios.ufs.c` | `CONFIG_VAR_SAVE_MS` |  |
| `virtio_blk` | K | `hakios.virtio_blk.c` | `CONFIG_VIRTIO_BLK` |  |

## USB (25)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `hw` | KU | `hakios.otg.c`, `hakios.usb.c`, `init.c`, `inject.c`, `inject_prefs.c`, `inject_sb.c`, `inject_search.m` | `CONFIG_HW` |  |
| `munch_charge_pd` | K | `hakios.munch_battery.c`, `hakios.usbhost.c` | `CONFIG_MUNCH_CHARGE_PD` |  |
| `ntfs_write` | KU | `hakios.fs.c`, `usbmount.c` | `CONFIG_NTFS_WRITE` |  |
| `otg` | KL | `hakios.otg.c`, `hakios.usb.c`, `loader.c` | `CONFIG_OTG` |  |
| `otg_debug` | K | `hakios.usbhost.c` | `CONFIG_OTG_DEBUG` |  |
| `otg_fast_ms` | K | `hakios.otg.c` | `CONFIG_OTG_FAST_MS` |  |
| `otg_ma` | K | `hakios.otg.c` | `CONFIG_OTG_MA` |  |
| `otg_poll_us` | K | `hakios.usbhost.c` | `CONFIG_OTG_POLL_US` |  |
| `otg_pool_pa` | KL | `hakios.usbhost.c`, `loader.c` | `CONFIG_OTG_POOL_PA` |  |
| `otg_step_ms` | K | `hakios.usbhost.c` | `CONFIG_OTG_STEP_MS` |  |
| `otg_verbose` | K | `hakios.otg.c` | `CONFIG_OTG_VERBOSE` |  |
| `otg_xhci` | K | `hakios.otg.c` | `CONFIG_OTG_XHCI` |  |
| `usb` | KL | `(patch)`, `hakios.otg.c`, `hakios.usb.c`, `loader.c` | `CONFIG_USB` |  |
| `usb_gadget` | KL | `hakios.usb.c`, `loader.c` | `CONFIG_USB_GADGET` |  |
| `usb_host` | KL | `hakios.otg.c`, `loader.c` | `CONFIG_USB_HOST` |  |
| `usb_hsphy` | K | `hakios.usbhost.c` | `CONFIG_USB_HSPHY` |  |
| `usb_idle_ms` | K | `hakios.usb.c` | `CONFIG_USB_IDLE_MS` |  |
| `usb_live` | KU | `hakios.usbmsc.c`, `inject_uvfs.m`, `usbmount.c` | `CONFIG_USB_LIVE` |  |
| `usb_name` | K | `hakios.usb.c` | `CONFIG_USB_NAME` |  |
| `usb_pd` | K | `hakios.otg.c` | `CONFIG_USB_PD` |  |
| `usbfree` | K | `hakios.usb.c` |  | the munch loader (UEFI USB stopped for this run) |
| `usbmsc` | KLU | `hakios.fs.c`, `hakios.usbmsc.c`, `loader.c`, `usbmount.c` | `CONFIG_USBMSC` |  |
| `usbmsc_quiet` | K | `hakios.usbmsc.c` | `CONFIG_USBMSC_QUIET` |  |
| `usbmsc_write` | K | `hakios.usbmsc.c` | `CONFIG_USBMSC_WRITE` |  |
| `var_hfs` | KLU | `hakios.munch_x55.c`, `hakios.otg.c`, `init.c`, `inject_ui.c`, `loader.c`, `usbmount.c` | `CONFIG_VAR_HFS` |  |

## Network (4)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `net_idle` | K | `hakios.net.c` | `CONFIG_NET_IDLE` |  |
| `net_names` | K | `hakios.net.c` | `CONFIG_NET_NAMES` |  |
| `net_trace` | K | `hakios.net.c` | `CONFIG_NET_TRACE` |  |
| `virtio_net` | K | `hakios.virtio_net.c` | `CONFIG_VIRTIO_NET` |  |

## Haptics and torch (13)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `haptic` | K | `hakios.haptic.c` | `CONFIG_HAPTIC` |  |
| `haptic_bst_ignore` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_BST_IGNORE` |  |
| `haptic_effect` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_EFFECT` |  |
| `haptic_i2c_fix` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_I2C_FIX` |  |
| `haptic_idle` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_IDLE` |  |
| `haptic_recover` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_RECOVER` |  |
| `haptic_tap_floor` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_TAP_FLOOR` |  |
| `haptic_tap_wave` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_TAP_WAVE` |  |
| `haptic_trim` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_TRIM` |  |
| `haptic_warm` | K | `hakios.haptic.c` | `CONFIG_HAPTIC_WARM` |  |
| `torch` | KL | `hakios.torch.c`, `loader.c` | `CONFIG_TORCH` |  |
| `torch_max_s` | K | `hakios.munch_torch.c`, `hakios.torch.c` | `CONFIG_TORCH_MAX_S` |  |
| `torch_secs` | K | `hakios.munch_torch.c`, `hakios.torch.c` | `CONFIG_TORCH_SECS` |  |

## Chip, thermal and PMIC (13)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `cpufreq` | K | `hakios.cpufreq.c`, `hakios.thermal.c` | `CONFIG_CPUFREQ` |  |
| `pmic` | K | `hakios.pmic.c` | `CONFIG_PMIC` |  |
| `pmic_list` | K | `hakios.pmic.c` | `CONFIG_PMIC_LIST` |  |
| `soc_smem_size` | K | `hakios.socinfo.c` | `CONFIG_SOC_SMEM_SIZE` |  |
| `socinfo` | K | `hakios.socinfo.c` | `CONFIG_SOCINFO` |  |
| `thermal` | K | `hakios.thermal.c` | `CONFIG_THERMAL` |  |
| `thermal_battery_stop` | K | `hakios.thermal.c` | `CONFIG_THERMAL_BATTERY_STOP` |  |
| `thermal_hold` | K | `hakios.thermal.c` | `CONFIG_THERMAL_HOLD` |  |
| `thermal_log` | K | `hakios.thermal.c` | `CONFIG_THERMAL_LOG` |  |
| `thermal_poll` | K | `hakios.thermal.c` | `CONFIG_THERMAL_POLL` |  |
| `thermal_rise_stop` | K | `hakios.thermal.c` | `CONFIG_THERMAL_RISE_STOP` |  |
| `thermal_slow` | K | `hakios.thermal.c` | `CONFIG_THERMAL_SLOW` |  |
| `thermal_stop` | K | `hakios.thermal.c` | `CONFIG_THERMAL_STOP` |  |

## CPU, memory and boot (48)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `applog` | K | `(patch)` | `CONFIG_APPLOG` |  |
| `applog_name` | K | `(patch)` | `CONFIG_APPLOG_NAME` |  |
| `bootcpu` | KL | `loader.c`, `loader_return.c` | `CONFIG_BOOTCPU` |  |
| `clock_floor` | K | `GenericARMPE.cpp` | `CONFIG_CLOCK_FLOOR` |  |
| `cpu0_ram` | KL | `loader.c`, `loader_return.c` | `CONFIG_CPU0_RAM` |  |
| `cpufreq_hwtop` | K | `hakios.cpufreq.c` | `CONFIG_CPUFREQ_HWTOP` |  |
| `cpufreq_prime_mhz` | K | `hakios.cpufreq.c` | `CONFIG_CPUFREQ_PRIME_MHZ` |  |
| `cpugov` | K | `hakios.cpufreq.c` | `CONFIG_CPUGOV` |  |
| `cpuload` | K | `hakios.cpufreq.c` | `CONFIG_CPULOAD` |  |
| `ddr` | K | `hakios.cpufreq.c` | `CONFIG_DDR` |  |
| `ddr_cpu_pct` | K | `hakios.cpufreq.c` | `CONFIG_DDR_CPU_PCT` |  |
| `ddr_demand` | K | `hakios.cpufreq.c` | `CONFIG_DDR_DEMAND` |  |
| `ddr_hold_ms` | K | `hakios.cpufreq.c` | `CONFIG_DDR_HOLD_MS` |  |
| `ddr_low` | K | `hakios.cpufreq.c` | `CONFIG_DDR_LOW` |  |
| `ddr_off` | K | `hakios.cpufreq.c` | `CONFIG_DDR_OFF` |  |
| `ddr_rest` | K | `hakios.cpufreq.c` | `CONFIG_DDR_REST` |  |
| `ddr_sleep_tcs` | K | `hakios.cpufreq.c` | `CONFIG_DDR_SLEEP_TCS` |  |
| `epoch` | K | `GenericARMPE.cpp` |  | xl (the host's clock) |
| `exec_env` | K | `(patch)` | `CONFIG_EXEC_ENV` |  |
| `gov_idle` | K | `hakios.cpufreq.c` | `CONFIG_GOV_IDLE` |  |
| `gov_idle_pct` | K | `hakios.cpufreq.c` | `CONFIG_GOV_IDLE_PCT` |  |
| `gov_why` | K | `hakios.cpufreq.c` | `CONFIG_GOV_WHY` |  |
| `halt_to_loader` | K | `loader_return.c` | `CONFIG_HALT_TO_LOADER` |  |
| `hfs_fpfs` | K | `(patch)`, `ramfs.c` | `CONFIG_HFS_FPFS` |  |
| `hv_wdt_pet` | K | `loader_return.c` |  | the loader, when it has armed the watchdog (the runner also passes it) |
| `iokit_miss` | K | `(patch)` | `CONFIG_IOKIT_MISS` |  |
| `loader_quiesce_irqoff` | K | `loader_return.c` | `CONFIG_LOADER_QUIESCE_IRQOFF` |  |
| `loader_return_after` | KL | `loader.c`, `loader_return.c` |  | xl (XL_SECS) |
| `loader_return_wall` | K | `loader_return.c` | `CONFIG_LOADER_RETURN_WALL` |  |
| `machine_name` | K | `GenericARMPE.cpp` | `CONFIG_MACHINE_NAME` |  |
| `membench` | K | `hakios.cpufreq.c` | `CONFIG_MEMBENCH` |  |
| `munch_modem` | KU | `GenericARMPE.cpp`, `hakios.munch_modem.c`, `hakios.munch_x55.c`, `hk_telephony.m`, `init.c`, `inject_sb.c`, `inject_sms.m`, `munch_cell_settings.m`, `munch_voice_phone.m`, `net_test.m` | `CONFIG_MUNCH_MODEM` |  |
| `psci_probe` | K | `loader_return.c` | `CONFIG_PSCI_PROBE` |  |
| `rd` | KL | `(patch)`, `loader.c` | `CONFIG_RD` |  |
| `regtrace` | K | `(patch)` | `CONFIG_REGTRACE` |  |
| `return_cpu` | K | `loader_return.c` | `CONFIG_RETURN_CPU` |  |
| `return_panic` | K | `loader_return.c` | `CONFIG_RETURN_PANIC` |  |
| `screen_off_mhz` | K | `hakios.cpufreq.c` | `CONFIG_SCREEN_OFF_MHZ` |  |
| `sleep_clock` | K | `hakios.cpufreq.c` | `CONFIG_SLEEP_CLOCK` |  |
| `small_cores` | K | `(patch)` | `CONFIG_SMALL_CORES` |  |
| `small_cores_after` | K | `GenericARMPE.cpp` | `CONFIG_SMALL_CORES_AFTER` |  |
| `systrace` | K | `(patch)`, `user_exception_trace.c` | `CONFIG_SYSTRACE` |  |
| `systrace_name` | K | `(patch)` | `CONFIG_SYSTRACE_NAME` |  |
| `tcp_log` | K | `loader_return.c` | `CONFIG_TCP_LOG` |  |
| `test_hang` | K | `loader_return.c` | `CONFIG_TEST_HANG` |  |
| `usb_syslog` | K | `(patch)` | `CONFIG_USB_SYSLOG` |  |
| `xpcproxy_idversion` | K | `(patch)` | `CONFIG_XPCPROXY_IDVERSION` |  |
| `xpcproxy_strict` | K | `(patch)` | `CONFIG_XPCPROXY_STRICT` |  |

## Debugging (6)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `ustacks` | K | `user_exception_trace.c` | `CONFIG_USTACKS` |  |
| `ustacks_at` | K | `user_exception_trace.c` | `CONFIG_USTACKS_AT` |  |
| `ustacks_count` | K | `user_exception_trace.c` | `CONFIG_USTACKS_COUNT` |  |
| `ustacks_ms` | K | `user_exception_trace.c` | `CONFIG_USTACKS_MS` |  |
| `ustacks_threads` | K | `user_exception_trace.c` | `CONFIG_USTACKS_THREADS` |  |
| `ustacks_tname` | K | `user_exception_trace.c` | `CONFIG_USTACKS_TNAME` |  |

## Loader (17)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `baseband` | KLU | `hakios.munch_x55.c`, `init.c`, `loader.c` | `CONFIG_BASEBAND` |  |
| `blk_wfe` | L | `loader.c` | `CONFIG_BLK_WFE` |  |
| `cpumask` | L | `loader.c` | `CONFIG_CPUMASK` |  |
| `cpus` | L | `loader.c` | `CONFIG_CPUS` |  |
| `dsu_boot` | L | `loader.c` | `CONFIG_DSU_BOOT` |  |
| `dsu_newfs` | L | `loader.c` | `CONFIG_DSU_NEWFS` |  |
| `dt_buttons` | LU | `inject_prefs.c`, `loader.c` | `CONFIG_DT_BUTTONS` |  |
| `dt_serial` | L | `loader.c` | `CONFIG_DT_SERIAL` |  |
| `gamut` | L | `loader.c` | `CONFIG_GAMUT` |  |
| `munch_bb_dt` | L | `loader.c` | `CONFIG_MUNCH_BB_DT` |  |
| `munch_cell` | LU | `gnss_bootargs.h`, `loader.c` | `CONFIG_MUNCH_CELL` |  |
| `munch_modem_impl` | KLU | `hakios.munch_modem.c`, `loader.c`, `munch_commcenter_sms.m`, `munch_voice.m`, `munch_voice_phone.m` | `CONFIG_MUNCH_MODEM_IMPL` |  |
| `munch_torch` | KL | `hakios.munch_torch.c`, `loader.c` | `CONFIG_MUNCH_TORCH` |  |
| `serial` | L | `loader.c` | `CONFIG_SERIAL` |  |
| `ufs` | LU | `init.c`, `loader.c` | `CONFIG_UFS` |  |
| `ufs_probe` | LU | `init.c`, `loader.c` | `CONFIG_UFS_PROBE` |  |
| `var_hfs_new` | LU | `init.c`, `loader.c` | `CONFIG_VAR_HFS_NEW` |  |

## User space (298)

| Argument | Layer | Read by | Configuration | Set by |
|---|---|---|---|---|
| `af_fast` | U | `camera_device.c` | `CONFIG_AF_FAST` |  |
| `af_notify` | U | `camera_device.c` | `CONFIG_AF_NOTIFY` |  |
| `af_probe` | U | `camera_device.c` | `CONFIG_AF_PROBE` |  |
| `af_status` | U | `camera_device.c` | `CONFIG_AF_STATUS` |  |
| `airplane` | U | `init.c` | `CONFIG_AIRPLANE` |  |
| `anim_max` | U | `inject_sb.c` | `CONFIG_ANIM_MAX` |  |
| `app_hang_trace` | U | `munch_locationd.m` | `CONFIG_APP_HANG_TRACE` |  |
| `app_images` | U | `inject_ui.c` | `CONFIG_APP_IMAGES` |  |
| `appci` | U | `inject_appgl.c` | `CONFIG_APPCI` |  |
| `appgl` | U | `inject_appgl.c` | `CONFIG_APPGL` |  |
| `appgl_lazy` | U | `inject_appgl.c` | `CONFIG_APPGL_LAZY` |  |
| `appgl_media` | U | `init.c` | `CONFIG_APPGL_MEDIA` |  |
| `appmodel` | U | `inject_ui.c` | `CONFIG_APPMODEL` |  |
| `apps_token` | U | `ipainstall.m` | `CONFIG_APPS_TOKEN` |  |
| `at_home` | U | `inject_at.c` | `CONFIG_AT_HOME` |  |
| `autounlock` | U | `inject_sb.c` | `CONFIG_AUTOUNLOCK` |  |
| `bb_state` | K | `hakios.munch_baseband.cpp` | `CONFIG_BB_STATE` |  |
| `bt` | K | `hakios.bt.c` | `CONFIG_BT` |  |
| `bt_again` | K | `hakios.bt.c` | `CONFIG_BT_AGAIN` |  |
| `bt_idle` | K | `hakios.munch_bt.c` | `CONFIG_BT_IDLE` |  |
| `bt_irq` | K | `hakios.munch_bt.c` | `CONFIG_BT_IRQ` |  |
| `ca_metal` | U | `inject.c` | `CONFIG_CA_METAL` |  |
| `ca_metallib` | U | `inject.c` | `CONFIG_CA_METALLIB` |  |
| `ca_probe` | U | `ca_probe.c` | `CONFIG_CA_PROBE` |  |
| `ca_prof` | U | `HakiosMetalCA.m` | `CONFIG_CA_PROF` |  |
| `ca_vbl` | U | `inject.c` | `CONFIG_CA_VBL` |  |
| `caenv` | U | `inject.c`, `inject_sb.c` | `CONFIG_CAENV` |  |
| `cam_af_sample` | U | `camera_device.c` | `CONFIG_CAM_AF_SAMPLE` |  |
| `cam_bigout` | U | `camera_device.c` | `CONFIG_CAM_BIGOUT` |  |
| `cam_gather` | U | `camera_device.c` | `CONFIG_CAM_GATHER` |  |
| `cam_graphlog` | U | `inject_media.c` | `CONFIG_CAM_GRAPHLOG` |  |
| `cam_layerlog` | U | `inject_ui.c` | `CONFIG_CAM_LAYERLOG` |  |
| `cam_nofence` | U | `inject_media.c` | `CONFIG_CAM_NOFENCE` |  |
| `cam_noprimary` | U | `inject_media.c` | `CONFIG_CAM_NOPRIMARY` |  |
| `cam_phy_base` | K | `hakios.munch_camera.c` | `CONFIG_CAM_PHY_BASE` |  |
| `cam_pieces` | U | `camera_device.c` | `CONFIG_CAM_PIECES` |  |
| `cam_profile` | U | `camera_device.c` | `CONFIG_CAM_PROFILE` |  |
| `cam_rails` | K | `hakios.munch_camera.c` | `CONFIG_CAM_RAILS` |  |
| `cam_rgb` | U | `camera_device.c` | `CONFIG_CAM_RGB` |  |
| `cam_sat` | U | `camera_device.c` | `CONFIG_CAM_SAT` |  |
| `cam_sinklog` | U | `inject_media.c` | `CONFIG_CAM_SINKLOG` |  |
| `cam_stats` | U | `camera_device.c` | `CONFIG_CAM_STATS` |  |
| `cam_tone` | U | `camera_device.c` | `CONFIG_CAM_TONE` |  |
| `cblog` | U | `inject.c` | `CONFIG_CBLOG` |  |
| `cc_d22` | U | `munch_commcenter_dsds.c` | `CONFIG_CC_D22` |  |
| `cc_fade` | U | `inject_sb.c` | `CONFIG_CC_FADE` |  |
| `charge_cp` | K | `hakios.munch_battery.c` | `CONFIG_CHARGE_CP` |  |
| `charge_cp_mw` | K | `hakios.munch_battery.c` | `CONFIG_CHARGE_CP_MW` |  |
| `cpu_suspend` | K | `psci_smp.c` | `CONFIG_CPU_SUSPEND` |  |
| `cpu_suspend_min` | K | `psci_smp.c` | `CONFIG_CPU_SUSPEND_MIN` |  |
| `dl_max` | U | `inject_sb.c` | `CONFIG_DL_MAX` |  |
| `fpd_hfs` | U | `inject_fpd.m` | `CONFIG_FPD_HFS` |  |
| `fr_log` | U | `inject_ui.c` | `CONFIG_FR_LOG` |  |
| `fr_min` | U | `inject_ui.c` | `CONFIG_FR_MIN` |  |
| `fr_min_all` | U | `inject_ui.c` | `CONFIG_FR_MIN_ALL` |  |
| `gl` | U | `inject.c`, `inject_sb.c` | `CONFIG_GL` |  |
| `glcompile` | U | `inject.c` | `CONFIG_GLCOMPILE` |  |
| `glink_irq` | K | `hakios.ipcc.c` | `CONFIG_GLINK_IRQ` |  |
| `glno` | U | `inject.c` | `CONFIG_GLNO` |  |
| `glsb3` | U | `inject.c` | `CONFIG_GLSB3` |  |
| `glyes` | U | `inject.c` | `CONFIG_GLYES` |  |
| `gnss_seed_auth` | K | `hakios.munch_x55.c` | `CONFIG_GNSS_SEED_AUTH` |  |
| `gnss_seed_for` | U | `gnss_feed.m` | `CONFIG_GNSS_SEED_FOR` |  |
| `gnss_still` | U | `gnss_feed.m` | `CONFIG_GNSS_STILL` |  |
| `idle_set` | K | `hakios.idle.h` | `CONFIG_IDLE_SET` |  |
| `ioreport` | K | `MiniIOReport.cpp` | `CONFIG_IOREPORT` |  |
| `ipa_inspect` | U | `ipa_inspect_boot.h` | `CONFIG_IPA_INSPECT` |  |
| `ipa_sign` | U | `ipainstall.m` | `CONFIG_IPA_SIGN` |  |
| `jb` | U | `init.c` | `CONFIG_JB` |  |
| `lang` | U | `init.c` | `CONFIG_LANG` |  |
| `layercheck` | U | `inject_ui.c` | `CONFIG_LAYERCHECK` |  |
| `loc_photos_v2` | U | `loc_enable.m` | `CONFIG_LOC_PHOTOS_V2` |  |
| `loc_poll` | U | `loc_enable.m` | `CONFIG_LOC_POLL` |  |
| `logsave` | U | `logsave.c` | `CONFIG_LOGSAVE` |  |
| `logsave_dark_ms` | U | `logsave.c` | `CONFIG_LOGSAVE_DARK_MS` |  |
| `logsave_rotate` | U | `logsave.c` | `CONFIG_LOGSAVE_ROTATE` |  |
| `lsd_hrn` | U | `inject_lsd.m` | `CONFIG_LSD_HRN` |  |
| `m2v_utrace` | U | `HakiosMetalCA.m` | `CONFIG_M2V_UTRACE` |  |
| `mad_eap` | U | `inject_mad.m` | `CONFIG_MAD_EAP` |  |
| `mad_fast` | U | `inject_mad.m` | `CONFIG_MAD_FAST` |  |
| `mdm_idle` | K | `hakios.munch_modem.c`, `hakios.munch_x55.c` | `CONFIG_MDM_IDLE` |  |
| `mdm_irq` | K | `hakios.munch_modem.c` | `CONFIG_MDM_IRQ` |  |
| `metal_air_cache` | U | `alioth_metal.m` | `CONFIG_METAL_AIR_CACHE` |  |
| `metal_air_disk` | U | `alioth_metal.m` | `CONFIG_METAL_AIR_DISK` |  |
| `metal_all` | U | `HakiosMetalCA.m` | `CONFIG_METAL_ALL` |  |
| `metal_apps` | U | `metal_allow.h` | `CONFIG_METAL_APPS` |  |
| `metal_bind_filter` | U | `alioth_metal.m` | `CONFIG_METAL_BIND_FILTER` |  |
| `metal_blit` | U | `HakiosMetalCA.m` | `CONFIG_METAL_BLIT` |  |
| `metal_ca_uber` | U | `HakiosMetalCA.m` | `CONFIG_METAL_CA_UBER` |  |
| `metal_cache` | U | `HakiosMetalCA.m` | `CONFIG_METAL_CACHE` |  |
| `metal_damage` | U | `HakiosMetalCA.m` | `CONFIG_METAL_DAMAGE` |  |
| `metal_defer` | U | `HakiosMetalCA.m` | `CONFIG_METAL_DEFER` |  |
| `metal_draw_lean` | U | `alioth_metal.m` | `CONFIG_METAL_DRAW_LEAN` |  |
| `metal_drawable_peek` | U | `alioth_metal.m` | `CONFIG_METAL_DRAWABLE_PEEK` |  |
| `metal_dump` | U | `HakiosMetalCA.m` | `CONFIG_METAL_DUMP` |  |
| `metal_dump_air` | U | `alioth_metal.m` | `CONFIG_METAL_DUMP_AIR` |  |
| `metal_fd_debug` | U | `alioth_metal.m` | `CONFIG_METAL_FD_DEBUG` |  |
| `metal_fd_trace` | U | `alioth_metal.m` | `CONFIG_METAL_FD_TRACE` |  |
| `metal_fd_vsc` | U | `alioth_metal.m` | `CONFIG_METAL_FD_VSC` |  |
| `metal_few_hops` | U | `alioth_metal.m` | `CONFIG_METAL_FEW_HOPS` |  |
| `metal_flutter` | U | `metal_allow.h` | `CONFIG_METAL_FLUTTER` |  |
| `metal_fps` | U | `HakiosMetalCA.m` | `CONFIG_METAL_FPS` |  |
| `metal_gmem` | U | `HakiosMetalCA.m` | `CONFIG_METAL_GMEM` |  |
| `metal_gmem_draws` | U | `HakiosMetalCA.m` | `CONFIG_METAL_GMEM_DRAWS` |  |
| `metal_gmem_off` | U | `HakiosMetalCA.m` | `CONFIG_METAL_GMEM_OFF` |  |
| `metal_gmem_search` | U | `alioth_metal.m` | `CONFIG_METAL_GMEM_SEARCH` |  |
| `metal_gpu_t2t` | U | `alioth_metal.m` | `CONFIG_METAL_GPU_T2T` |  |
| `metal_gpu_trace` | U | `alioth_metal.m` | `CONFIG_METAL_GPU_TRACE` |  |
| `metal_index_walk` | U | `alioth_metal.m` | `CONFIG_METAL_INDEX_WALK` |  |
| `metal_ir3_threads` | U | `alioth_metal.m` | `CONFIG_METAL_IR3_THREADS` |  |
| `metal_keep_desc` | U | `alioth_metal.m` | `CONFIG_METAL_KEEP_DESC` |  |
| `metal_lazy_memoryless` | U | `alioth_metal.m` | `CONFIG_METAL_LAZY_MEMORYLESS` |  |
| `metal_luma_boost` | U | `HakiosMetalCA.m` | `CONFIG_METAL_LUMA_BOOST` |  |
| `metal_m2v` | U | `HakiosMetalCA.m` | `CONFIG_METAL_M2V` |  |
| `metal_memoryless` | U | `alioth_metal.m` | `CONFIG_METAL_MEMORYLESS` |  |
| `metal_msaa_clear` | U | `alioth_metal.m` | `CONFIG_METAL_MSAA_CLEAR` |  |
| `metal_nodefer` | U | `alioth_metal.m` | `CONFIG_METAL_NODEFER` |  |
| `metal_out_once` | U | `alioth_metal.m` | `CONFIG_METAL_OUT_ONCE` |  |
| `metal_present_after_gpu` | U | `alioth_metal.m` | `CONFIG_METAL_PRESENT_AFTER_GPU` |  |
| `metal_profile` | U | `alioth_metal.m` | `CONFIG_METAL_PROFILE` |  |
| `metal_ptr_slots` | U | `alioth_metal.m` | `CONFIG_METAL_PTR_SLOTS` |  |
| `metal_run_thread` | U | `alioth_metal.m` | `CONFIG_METAL_RUN_THREAD` |  |
| `metal_skip` | U | `HakiosMetalCA.m` | `CONFIG_METAL_SKIP` |  |
| `metal_spec_control` | U | `HakiosMetalCA.m` | `CONFIG_METAL_SPEC_CONTROL` |  |
| `metal_state_stream` | U | `alioth_metal.m` | `CONFIG_METAL_STATE_STREAM` |  |
| `metal_stats` | U | `alioth_metal.m` | `CONFIG_METAL_STATS` |  |
| `metal_strict` | U | `alioth_metal.m` | `CONFIG_METAL_STRICT` |  |
| `metal_submit_now` | U | `alioth_metal.m` | `CONFIG_METAL_SUBMIT_NOW` |  |
| `metal_tile_depth` | U | `alioth_metal.m` | `CONFIG_METAL_TILE_DEPTH` |  |
| `metal_tile_resolve` | U | `alioth_metal.m` | `CONFIG_METAL_TILE_RESOLVE` |  |
| `metal_tile_skip` | U | `alioth_metal.m` | `CONFIG_METAL_TILE_SKIP` |  |
| `metal_trace` | U | `HakiosMetalCA.m` | `CONFIG_METAL_TRACE` |  |
| `metal_ubo_align` | U | `alioth_metal.m` | `CONFIG_METAL_UBO_ALIGN` |  |
| `metal_upload` | U | `alioth_metal.m` | `CONFIG_METAL_UPLOAD` |  |
| `metal_wait_batch` | U | `alioth_metal.m` | `CONFIG_METAL_WAIT_BATCH` |  |
| `metal_wait_qos` | U | `alioth_metal.m` | `CONFIG_METAL_WAIT_QOS` |  |
| `metal_watch` | U | `inject.c` | `CONFIG_METAL_WATCH` |  |
| `metal_work_lazy` | U | `alioth_metal.m` | `CONFIG_METAL_WORK_LAZY` |  |
| `metal_work_pool` | U | `alioth_metal.m` | `CONFIG_METAL_WORK_POOL` |  |
| `metal_ycbcr` | U | `alioth_metal.m` | `CONFIG_METAL_YCBCR` |  |
| `motion_hook` | U | `inject_motion.c` | `CONFIG_MOTION_HOOK` |  |
| `mrui_metal` | U | `inject_alioth_metal.c`, `inject_ui.c`, `metal_allow.h` | `CONFIG_MRUI_METAL` |  |
| `mrui_nobackdrop` | U | `inject_ui.c` | `CONFIG_MRUI_NOBACKDROP` |  |
| `munch_abm_nv_guard` | K | `hakios.munch_baseband.cpp` | `CONFIG_MUNCH_ABM_NV_GUARD` |  |
| `munch_alt_ims` | K | `hakios.munch_baseband.cpp` | `CONFIG_MUNCH_ALT_IMS` |  |
| `munch_alt_rtpok` | K | `hakios.munch_baseband.cpp` | `CONFIG_MUNCH_ALT_RTPOK` |  |
| `munch_alt_vops` | K | `hakios.munch_baseband.cpp` | `CONFIG_MUNCH_ALT_VOPS` |  |
| `munch_apn` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_APN` |  |
| `munch_bt` | K | `hakios.munch_bt.c` | `CONFIG_MUNCH_BT` |  |
| `munch_bt_audio` | U | `init.c` | `CONFIG_MUNCH_BT_AUDIO` |  |
| `munch_bt_rfr` | K | `hakios.munch_bt.c` | `CONFIG_MUNCH_BT_RFR` |  |
| `munch_cam` | K | `hakios.munch_camera.c` | `CONFIG_MUNCH_CAM` |  |
| `munch_cc_actrace` | U | `munch_commcenter_actrace.c` | `CONFIG_MUNCH_CC_ACTRACE` |  |
| `munch_cc_kernel_data` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_CC_KERNEL_DATA` |  |
| `munch_cc_ticket` | U | `munch_commcenter_ticket.c` | `CONFIG_MUNCH_CC_TICKET` |  |
| `munch_cc_trace` | U | `munch_commcenter_trace.m` | `CONFIG_MUNCH_CC_TRACE` |  |
| `munch_cell_page` | U | `munch_cell_settings.m` | `CONFIG_MUNCH_CELL_PAGE` |  |
| `munch_charge` | K | `hakios.munch_battery.c` | `CONFIG_MUNCH_CHARGE` |  |
| `munch_charge_limit` | K | `hakios.munch_battery.c` | `CONFIG_MUNCH_CHARGE_LIMIT` |  |
| `munch_charge_qc` | K | `hakios.munch_battery.c` | `CONFIG_MUNCH_CHARGE_QC` |  |
| `munch_charge_typec` | K | `hakios.munch_battery.c` | `CONFIG_MUNCH_CHARGE_TYPEC` |  |
| `munch_charger_look` | K | `hakios.munch_battery.c` | `CONFIG_MUNCH_CHARGER_LOOK` |  |
| `munch_commcenter` | KU | `hakios.munch_x55.c`, `init.c`, `munch_cell_settings.m`, `munch_commcenter_sms.m`, `munch_locationd.m`, `munch_voice.m`, `munch_voice_phone.m` | `CONFIG_MUNCH_COMMCENTER` |  |
| `munch_dsds` | KU | `hakios.munch_x55.c`, `munch_commcenter_dsds.c` | `CONFIG_MUNCH_DSDS` |  |
| `munch_flip` | K | `hakios.munch_flip.c` | `CONFIG_MUNCH_FLIP` |  |
| `munch_loc_enable` | U | `loc_enable.m` | `CONFIG_MUNCH_LOC_ENABLE` |  |
| `munch_modem_ap2mdm` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_AP2MDM` |  |
| `munch_modem_assist` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_ASSIST` |  |
| `munch_modem_ats` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_ATS` |  |
| `munch_modem_cached` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_CACHED` |  |
| `munch_modem_cold` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_COLD` |  |
| `munch_modem_crash_reason` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_CRASH_REASON` |  |
| `munch_modem_cycle` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_CYCLE` |  |
| `munch_modem_data` | KU | `hakios.munch_x55.c`, `hk_telephony.m`, `inject_sms.m`, `munch_cell_settings.m`, `munch_voice_phone.m`, `net_test.m` | `CONFIG_MUNCH_MODEM_DATA` |  |
| `munch_modem_done_cycle` | K | `hakios.munch_pcie2.c`, `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_DONE_CYCLE` |  |
| `munch_modem_dsd_probe` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_DSD_PROBE` |  |
| `munch_modem_impl2_dump` | K | `hakios.munch_pcie2.c` | `CONFIG_MUNCH_MODEM_IMPL2_DUMP` |  |
| `munch_modem_ipv6` | KU | `hakios.munch_x55.c`, `hk_telephony.m`, `net_test.m` | `CONFIG_MUNCH_MODEM_IPV6` |  |
| `munch_modem_keep` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_KEEP` |  |
| `munch_modem_l23_abort` | K | `hakios.munch_pcie2.c` | `CONFIG_MUNCH_MODEM_L23_ABORT` |  |
| `munch_modem_l23_rounds` | K | `hakios.munch_modem.c`, `hakios.munch_pcie2.c` | `CONFIG_MUNCH_MODEM_L23_ROUNDS` |  |
| `munch_modem_live_handoff` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_LIVE_HANDOFF` |  |
| `munch_modem_loc` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_LOC` |  |
| `munch_modem_m3_linux` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_M3_LINUX` |  |
| `munch_modem_m3_ms` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_M3_MS` |  |
| `munch_modem_m3_nowake` | K | `hakios.munch_pcie2.c`, `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_M3_NOWAKE` |  |
| `munch_modem_m3_retry_ms` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_M3_RETRY_MS` |  |
| `munch_modem_m3_strict` | K | `hakios.munch_pcie2.c`, `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_M3_STRICT` |  |
| `munch_modem_m3_wait_ms` | K | `hakios.munch_pcie2.c`, `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_M3_WAIT_MS` |  |
| `munch_modem_manifest` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_MANIFEST` |  |
| `munch_modem_mission_cycle` | K | `hakios.munch_pcie2.c`, `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_MISSION_CYCLE` |  |
| `munch_modem_msi` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_MSI` |  |
| `munch_modem_online` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_ONLINE` |  |
| `munch_modem_online_prep` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_ONLINE_PREP` |  |
| `munch_modem_opmode` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_OPMODE` |  |
| `munch_modem_phys` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_PHYS` |  |
| `munch_modem_pm_aspm` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_PM_ASPM` |  |
| `munch_modem_pm_legacy` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_PM_LEGACY` |  |
| `munch_modem_qrtr_rehello` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_QRTR_REHELLO` |  |
| `munch_modem_refgen_100` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_REFGEN_100` |  |
| `munch_modem_restart_secs` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_RESTART_SECS` |  |
| `munch_modem_sahara_echo_mode` | K | `hakios.munch_pcie2.c`, `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_SAHARA_ECHO_MODE` |  |
| `munch_modem_sahara_secs` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_SAHARA_SECS` |  |
| `munch_modem_secondary_gw` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_SECONDARY_GW` |  |
| `munch_modem_secs` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_SECS` |  |
| `munch_modem_sim` | KU | `hakios.munch_x55.c`, `hk_telephony.m`, `init.c`, `inject_sb.c`, `inject_sms.m`, `munch_cell_settings.m`, `munch_voice_phone.m`, `net_test.m` | `CONFIG_MUNCH_MODEM_SIM` |  |
| `munch_modem_sms` | KU | `hakios.munch_x55.c`, `hk_telephony.m`, `inject_sms.m`, `munch_commcenter_sms.m`, `munch_voice.m`, `munch_voice_phone.m` | `CONFIG_MUNCH_MODEM_SMS` |  |
| `munch_modem_socreset` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_SOCRESET` |  |
| `munch_modem_tbu` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_TBU` |  |
| `munch_modem_telephony` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_TELEPHONY` |  |
| `munch_modem_tftp_blk` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_TFTP_BLK` |  |
| `munch_modem_tftp_harden` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_TFTP_HARDEN` |  |
| `munch_modem_tftp_window` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_TFTP_WINDOW` |  |
| `munch_modem_time` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_TIME` |  |
| `munch_modem_warm_retrain` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_WARM_RETRAIN` |  |
| `munch_modem_watch` | K | `hakios.munch_modem.c` | `CONFIG_MUNCH_MODEM_WATCH` |  |
| `munch_modem_xtra` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_XTRA` |  |
| `munch_modem_xtra_msg` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_XTRA_MSG` |  |
| `munch_modem_xtra_part` | K | `hakios.munch_x55.c` | `CONFIG_MUNCH_MODEM_XTRA_PART` |  |
| `munch_torch_ma` | K | `hakios.munch_torch.c` | `CONFIG_MUNCH_TORCH_MA` |  |
| `munch_torch_secs` | K | `hakios.munch_torch.c` | `CONFIG_MUNCH_TORCH_SECS` |  |
| `munch_wifi_autojoin` | U | `hk_wifijoin.c` | `CONFIG_MUNCH_WIFI_AUTOJOIN` |  |
| `munch_wifi_irq` | K | `hakios.munch_mhi.c` | `CONFIG_MUNCH_WIFI_IRQ` |  |
| `notify_ask` | U | `inject_notify.c` | `CONFIG_NOTIFY_ASK` |  |
| `np_probe` | U | `inject_np.m` | `CONFIG_NP_PROBE` |  |
| `pb_store` | U | `inject_pb.m` | `CONFIG_PB_STORE` |  |
| `pcie2_cardsub` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_CARDSUB` |  |
| `pcie2_dsds_probe` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_DSDS_PROBE` |  |
| `pcie2_eetrace` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_EETRACE` |  |
| `pcie2_ims_f0v4` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_IMS_F0V4` |  |
| `pcie2_ims_v4` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_IMS_V4` |  |
| `pcie2_imsdcm_ask_family` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_IMSDCM_ASK_FAMILY` |  |
| `pcie2_imsdcm_keep_ask` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_IMSDCM_KEEP_ASK` |  |
| `pcie2_imsdcm_nobind` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_IMSDCM_NOBIND` |  |
| `pcie2_keep` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_KEEP` |  |
| `pcie2_no_sms` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_NO_SMS` |  |
| `pcie2_nr` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_NR` |  |
| `pcie2_pdc_cmcc` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_PDC_CMCC` |  |
| `pcie2_pdc_keep` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_PDC_KEEP` |  |
| `pcie2_perst` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_PERST` |  |
| `pcie2_perst_early` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_PERST_EARLY` |  |
| `pcie2_pon_late` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_PON_LATE` |  |
| `pcie2_power` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_POWER` |  |
| `pcie2_survey` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_SURVEY` |  |
| `pcie2_uiswitch` | K | `hakios.munch_pcie2.c` | `CONFIG_PCIE2_UISWITCH` |  |
| `pcie_hold` | K | `hakios.munch_pcie.c` | `CONFIG_PCIE_HOLD` |  |
| `pcie_mhi_wait` | K | `hakios.munch_mhi.c` | `CONFIG_PCIE_MHI_WAIT` |  |
| `pcie_probe` | K | `hakios.munch_pcie.c` | `CONFIG_PCIE_PROBE` |  |
| `pcie_qrtr_wait` | K | `hakios.munch_mhi.c` | `CONFIG_PCIE_QRTR_WAIT` |  |
| `pcie_rddm` | K | `hakios.munch_mhi.c` | `CONFIG_PCIE_RDDM` |  |
| `pcie_slow` | K | `hakios.munch_pcie.c` | `CONFIG_PCIE_SLOW` |  |
| `pcie_wait` | K | `hakios.munch_pcie.c` | `CONFIG_PCIE_WAIT` |  |
| `pointer_ctx` | U | `inject.c` | `CONFIG_POINTER_CTX` |  |
| `power_hold` | U | `inject_sb.c` | `CONFIG_POWER_HOLD` |  |
| `prof` | K | `hakios_prof.c` | `CONFIG_PROF` |  |
| `prof_after` | K | `hakios_prof.c` | `CONFIG_PROF_AFTER` |  |
| `prof_name` | K | `hakios_prof.c` | `CONFIG_PROF_NAME` |  |
| `prof_secs` | K | `hakios_prof.c` | `CONFIG_PROF_SECS` |  |
| `prof_us` | K | `hakios_prof.c` | `CONFIG_PROF_US` |  |
| `ramfs_keep_mb` | K | `ramfs.c` | `CONFIG_RAMFS_KEEP_MB` |  |
| `ramfs_mb` | K | `ramfs.c` | `CONFIG_RAMFS_MB` |  |
| `ramfs_physmap` | K | `ramfs.c` | `CONFIG_RAMFS_PHYSMAP` |  |
| `ramfs_swap` | K | `ramfs.c` | `CONFIG_RAMFS_SWAP` |  |
| `return_trace` | K | `hakios.munch_flip.c` | `CONFIG_RETURN_TRACE` |  |
| `sb_delay` | U | `inject_sb.c` |  | xl (XL_SB_DELAY) |
| `sb_reflect` | U | `inject_sb.c` | `CONFIG_SB_REFLECT` |  |
| `search_model` | U | `inject_search.m` | `CONFIG_SEARCH_MODEL` |  |
| `sensor_dark` | U | `inject.c` | `CONFIG_SENSOR_DARK` |  |
| `sleep_census` | K | `hakios.sleep_census.c` | `CONFIG_SLEEP_CENSUS` |  |
| `sleep_census_apss` | K | `hakios.sleep_census.c` | `CONFIG_SLEEP_CENSUS_APSS` |  |
| `sleep_wake_after` | K | `psci_smp.c` | `CONFIG_SLEEP_WAKE_AFTER` |  |
| `sound_amp_strict` | K | `hakios.munch_amp.c` | `CONFIG_SOUND_AMP_STRICT` |  |
| `sound_dump` | K | `hakios.munch_amp.c` | `CONFIG_SOUND_DUMP` |  |
| `state_shaders` | U | `ipainstall.m` | `CONFIG_STATE_SHADERS` |  |
| `switcher_wallpaper` | U | `inject_sb.c` | `CONFIG_SWITCHER_WALLPAPER` |  |
| `tap_to_wake` | U | `inject_sb.c` | `CONFIG_TAP_TO_WAKE` |  |
| `tel_old` | U | `hk_telephony.m` | `CONFIG_TEL_OLD` |  |
| `torch_idle` | K | `hakios.munch_torch.c` | `CONFIG_TORCH_IDLE` |  |
| `tu_debug` | U | `HakiosMetalCA.m` | `CONFIG_TU_DEBUG` |  |
| `ui_lite` | U | `inject_sb.c` | `CONFIG_UI_LITE` |  |
| `usb_trust_retry` | U | `usbmux.c` | `CONFIG_USB_TRUST_RETRY` |  |
| `var_fix` | U | `init.c` | `CONFIG_VAR_FIX` |  |
| `var_fix_clean` | U | `init.c` | `CONFIG_VAR_FIX_CLEAN` |  |
| `var_hfs_mask` | U | `init.c` | `CONFIG_VAR_HFS_MASK` |  |
| `voice_below` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_BELOW` |  |
| `voice_codec_diag` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_CODEC_DIAG` |  |
| `voice_cvp` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_CVP` |  |
| `voice_qrtr_fwd` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_QRTR_FWD` |  |
| `voice_route` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_ROUTE` |  |
| `voice_route_ios` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_ROUTE_IOS` |  |
| `voice_sat` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_SAT` |  |
| `voice_servreg_fwd` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_SERVREG_FWD` |  |
| `voice_volume` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_VOLUME` |  |
| `voice_vsid` | K | `hakios.munch_x55.c` | `CONFIG_VOICE_VSID` |  |
| `wallpaper_cache` | U | `inject_sb.c` | `CONFIG_WALLPAPER_CACHE` |  |
| `wallpaper_freeze` | U | `inject_sb.c` | `CONFIG_WALLPAPER_FREEZE` |  |
| `wds_apn_local` | K | `hakios.munch_baseband.cpp` | `CONFIG_WDS_APN_LOCAL` |  |
| `weather_standin` | U | `weather_standin.m` | `CONFIG_WEATHER_STANDIN` |  |
