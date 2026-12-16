# Munch kernel host tests

Based on xiongnemo/hakios-alioth 90a291f `devices/redmi-k40/hosttests`, with its PSCI and GIC models from the upstream HakiOS workbench. The suite compiles the actual kernel source against a small fake kernel. EPSS, the GIC, the PSCI firmware, the SPMI observer, and time are modeled in memory.

```sh
bash devices/munch/hosttests/run.sh --worktree
bash devices/munch/hosttests/run.sh --worktree psci_sleep_test
bash devices/munch/hosttests/run.sh --worktree --mutations
```

Without `--worktree`, the runner reads the kernel sources from `HEAD`. Use `--rev REV` to select another commit. The runner needs Bash, Git, a C and C++ compiler, and `timeout`. Mutation checks also use Python 3. It builds in a temporary directory and applies AddressSanitizer and UndefinedBehaviorSanitizer when available. `CC` and `CXX` select the compilers. `HOSTTESTS_VERBOSE=1` prints simulated kernel messages as they arrive. `HOSTTESTS_SECONDS` sets the timeout for each scenario.

| Test | Coverage |
| --- | --- |
| `psci_sleep_test` | CPU_OFF and the sleep token, keeping shared interrupts enabled, bounded wait for secondaries, late refusal, virtual timer cadence, power-key and VBUS wake, wake deadline, test timer, missing key reads, loader stop, and watchdog timing. |
| `gic_v3_irq_test` | Per-core shutdown and CPU_ON reinitialization, priority masking, SPI bounds, extended interrupt IDs, distributor mapping and SGI affinity. |
| `buttons_test` | PM8150 PON and GPIO6 plus PM8150B USB input through the SPMI observer. Checks short and sustained read failures, debounce after recovery, a completed wake press, and read-only wake-source polling. |
| `cpufreq_sleep_test` | Opt-in through `syssleep=1` with `cpufreq=1`, CPU-frequency vote save and restore for shared and per-core EPSS registers, and the lowest permitted Munch row. |
| `battery_time_test` | Default off, unplugged and charging estimates, reset on charger or clock change, warm-up, minimum current, unavailable data, bounds, and the microamp averaging fix. |

The mutation runner changes one line in a scratch copy and expects at least one scenario to fail. A live RAM boot is needed to verify the IOKit sleep callbacks, calendar updates, actual PSCI firmware, PMIC and interrupt timing.

The DDR demand test runs the full frequency driver against modeled EPSS, command database and RPMh registers. It exercises idle, CPU, GPU, touch, sleep, wake, runtime control and failed votes. Run `bash devices/munch/hosttests/run.sh --worktree ddr_demand_test` and repeat with `--mutations`. Based on xiongnemo/hakios-alioth 29f29481, itself after lingchenma/hackios-xnu-kernel-umi 32ca205 (devices/redmi-k40/hosttests/README.md).
