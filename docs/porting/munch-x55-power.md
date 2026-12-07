# POCO F4 external modem power sequence

The munch overlay identifies the board as Kona. Its enabled `qcom,mdm0` node matches `qcom,ext-sdx55m`, which selects `sdx55m_setup_hw` and `sdx55m_pon_ops`. PCIe 2's MHI client references this node. The board overlay adds no reset pin.

| Signal | Munch assignment |
| --- | --- |
| AP2MDM STATUS | TLMM South GPIO 56, active high. Linux initially drives it low and raises it at power-on. |
| AP2MDM ERRFATAL | TLMM South GPIO 57, active high. Linux initializes it low and clears it for power-on. A high signals an AP crash. |
| MDM2AP STATUS / ERRFATAL | TLMM South inputs 3 / 1 respectively, active high. STATUS reports modem state. ERRFATAL reports a fault. |
| AP2MDM SOFT_RESET / VDDMIN, MDM2AP PBLRDY / VDDMIN | No GPIO assignments in mdm0. The VDDMIN mode, IRQ name and pinctrl comments do not supply a GPIO number. |
| PCIe PERST | TLMM South GPIO 85, active low. Its scope is the PCIe endpoint reset. |
| PMX55 modem PON | SPMI slave 8, peripheral base 0x800, marked `qcom,modem-reset`. The HakiOS extracts report channel 13 owned by another execution environment. |

Kona's active GPIO state sets function 0 and disables bias on all four eSoC pins. It uses 16 mA on the AP outputs and 8 mA on the modem inputs. The suspend state specifies 8 mA for both groups.

| Operation | e404 sequence on munch |
| --- | --- |
| First power-on | Probe selects the active pinctrl state, drives 56 and 57 low and configures 3 and 1 as inputs. `ESOC_PWR_ON` clears 57, calls the SDX55 warm-reset operation, sleeps 150 ms, then drives 56 high. With PBLRDY absent it queues `ESOC_REQ_IMG`, enables the eSoC IRQs and runs the link power-on hooks. There is no pre-link wait for GPIO 3 high. The generic 20 polls at 5–6 ms and extra 200 ms apply only to hardware with PBLRDY. The separate STATUS watchdog after image transfer is 120 s if GPIO 3 is still low. |
| PMX55 warm reset | `qpnp_pon_modem_pwr_off(PON_POWER_OFF_WARM_RESET)` writes offset 0x63 = 0, waits 500 µs, writes 0x62 = 0x01 and 0x63 = 0x80, waits 500 µs, then writes 0x64 = 0xa5. The PMIC helper returns on a write error. The first-power-on caller proceeds after invoking the reset. |
| Graceful shutdown | `qcom,pil-force-shutdown` skips the subsystem framework's preliminary sysmon call. In ordinary non-crash shutdown, `mdm_subsys_shutdown` issues `ESOC_PWR_OFF` when the previous sysmon result is clear. It disables eSoC IRQs, clears the ready/debug state and calls `sysmon_send_shutdown`. The QMI path waits up to 500 ms for the response and up to 10 s for the shutdown ACK. The driver then invokes the link power-off hooks and `ESOC_FORCE_PWR_OFF`. A previous sysmon error can select the force command directly. |
| Forced power-off | `ESOC_FORCE_PWR_OFF` drives 56 low, queues `ESOC_REQ_SHUTDOWN` and calls `sdx55m_power_down`, which issues the same PMX55 **warm reset**. The optional booting pinctrl state is absent. The force command has no STATUS-low polling loop or specified GPIO-low hold time. |
| Crash/status wait | `mdm_wait_for_status_low` polls GPIO 3 against a 3,000 ms deadline and calls the SDX55 warm-reset operation on timeout. The crash/SSR paths use this helper. Primary crash first asserts GPIO 57. Ordinary graceful shutdown waits for the sysmon ACK. |
| Cold reset / retry | SDX55 has no `.cold_reset` callback. The boot-failure action named `COLD_RESET` cleans up the link, calls `mdm_power_down` and retries power-on. Both SDX55 reset operations select PMX55 warm reset. The separate S3 action adds a 1,000 ms delay. The GPIO pulses in the MDM9x55 and SDX50M operations belong to those modem types. |

## Source locations

All paths are relative to the local e404 kernel.

- Board wiring and pad settings are in `arch/arm64/boot/dts/vendor/qcom/{munch-sm8250-overlay.dts,munch-sm8250.dtsi,xiaomi-sm8250-common.dtsi,kona.dtsi,kona-pinctrl.dtsi,kona-pcie.dtsi,kona-mhi.dtsi,kona-pmic-overlay.dtsi}`. The TLMM tile assignments are in `drivers/pinctrl/qcom/pinctrl-kona.c`.
- The GPIO command dispatch, probe and status wait are in `drivers/esoc/esoc-mdm-4x.c`. The per-modem callbacks and first-PON sequence are in `drivers/esoc/esoc-mdm-pon.c`. The callback wrappers and timing constants are in `drivers/esoc/esoc-mdm.h`.
- The shutdown and retry call order is in `drivers/esoc/esoc-mdm-drv.c`. The warm-reset register sequence is in `drivers/input/misc/qpnp-power-on.c`. The response and ACK waits are in `drivers/soc/qcom/sysmon-qmi.c` and `drivers/soc/qcom/subsystem_restart.c`.
