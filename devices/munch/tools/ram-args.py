#!/usr/bin/env python3
"""Print a local Munch RAM boot profile, with conservative thermal protection."""
# Matched refresh-rate soaks adapted from printlndarling/hakios-thyme ff33411.
# Daily touch trace default adapted from printlndarling/hakios-thyme bee6036.
# Profile adapted from printlndarling/hakios-thyme f9f560b, dc1cc4e and ba61f53.
import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
PROTECTED = {
    "bootcpu": "0",
    "cpus": "8",
    "cpu0_ram": "1",
    "cpufreq": "1",
    "battery": "1",
    "thermal": "1",
    "thermal_stop": "60",
    "thermal_battery_stop": "40",
    "thermal_rise_stop": "1",
    "touch_exit": "1",
}
FORBIDDEN = (
    "ufs", "var_store", "var_hfs", "root_apfs", "cpumask", "loader_return_after",
    "usbfree", "thermal_poll",
)


def boot_args(base, staged=False, soak_hz=None, touch_trace=False):
    """Apply the protected profile to munch_defconfig or an explicit RAM boot line."""
    args = {}
    for word in base.split():
        key, sep, value = word.partition("=")
        if not sep or not key or not value or key in args or "'" in word or '"' in word:
            raise ValueError(f"invalid or duplicate boot argument name {key!r}")
        if key.startswith(FORBIDDEN) or (key == "rd" and value != "md0"):
            raise ValueError(f"argument {key!r} is incompatible with the protected RAM profile")
        if key == "usb" and value not in ("0", "1"):
            raise ValueError("protected RAM boot keeps USB in the loader")
        args[key] = value

    args.update(PROTECTED)
    args["rd"] = "md0"
    args["touch_lat"] = "1" if touch_trace else "0"
    if staged:
        args["thermal_rise_stop"] = "2"
    if soak_hz is not None:
        args.update(panel_hz=str(soak_hz), fb_hz=str(soak_hz))
    return args


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", help="RAM boot arguments (defaults to munch_defconfig)")
    parser.add_argument("--staged-thermal", action="store_true", help="use staged cooling with the standard limits")
    parser.add_argument("--soak-hz", type=int, choices=(60, 90), help="match the panel and compositor rates for a soak")
    parser.add_argument("--touch-trace", action="store_true", help="enable touch latency tracing")
    options = parser.parse_args()
    try:
        base = options.base
        if base is None:
            base = subprocess.check_output(
                [sys.executable, ROOT / "tools/hakios-config.py", "args", "--defconfig", "munch"],
                cwd=ROOT, text=True,
            )
        args = boot_args(base, options.staged_thermal, options.soak_hz, options.touch_trace)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(2, f"ram-args: {error}\n")
    print(" ".join(f"{key}={value}" for key, value in args.items()))


if __name__ == "__main__":
    main()
