#!/usr/bin/env python3
# USB catalogue coverage for xiongnemo/hakios-alioth 1102b85, 36890cd and bdcb463.
"""The catalogue of every boot-argument that the kernel, the loader and user space read.

usage: tools/boot-args.py [--markdown | --lst | --symbols | --check] [--root DIR]

  (none)      the catalogue, as text, grouped by driver
  --markdown  the catalogue as docs/boot-args.md has it
  --lst       the names, as configs/boot-args.lst has them (what tools/hakios-config.py checks CONFIG_BOOTARGS against)
  --symbols   a CONFIG_ symbol for each argument that has none in the table of tools/hakios-config.py, as configs/symbols.tsv has them
              (name, kind, argument, group, layers, files, one-line meaning where the source has a documentation line for it)
  --check     exit 1 if docs/boot-args.md, configs/boot-args.lst or configs/symbols.tsv is out of date with the source (CI runs this)

Why it exists. The kernel of this port is configured on its command line, and every driver reads its own
arguments: 194 in the kernel's files, 14 in the loader, 26 in user space. A handful of them are stable switches
that tools/hakios-config.py describes (CONFIG_GPU, CONFIG_WIFI ...). The rest are the knobs of bring-up: a driver's
steps, pauses, traces, test modes. Nobody can keep a hand-written list of two hundred of them true, so this finds
them in the source: a name that a driver reads is in the catalogue, one that nobody reads is not, and the check
fails the build when the two files disagree with the code. It says WHICH driver reads an argument and WHERE; what
an argument means is in the head of that file, and for the stable ones in tools/hakios-config.py (`help SYMBOL`).

What is looked for:
  the kernel   PE_parse_boot_argn("name" ...) and PE_parse_boot_arg_str("name" ...), in xnu/files/ and in the lines
               xnu/hakios.patch adds to Apple's files
  the loader   starts_with(c, "name=...") on the payload's command line, in xnuloader/
  user space   a name given to strstr()/strncmp() on sysctl kern.bootargs, in userland/src/ (seen: sb_delay=, touch_lat=1,
               ca_vbl=1 ...), or to the Metal plug-in's helper hm_boot_arg_set("metal_m2v=1")
"""
import argparse
import collections
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

KERNEL = re.compile(r'PE_parse_boot_arg(?:n|_str)?\(\s*"([A-Za-z0-9_.\-]+)"')
# XNU's TUNABLE(type, variable, "boot-arg name", default) reads the argument at start-up, in the files of the display and GPU
# drivers (C++) and in the sandbox stand-in: static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1). Also TUNABLE_WRITEABLE and
# TUNABLE_STR. (TUNABLE_DT, whose third argument is a device-tree path with slashes, does not match.)
STRING = re.compile(r'PE_parse_boot_arg_str\(\s*"([A-Za-z0-9_.\-]+)"')     # an argument read as text
TUNABLE = re.compile(r'\bTUNABLE\w*\(\s*[^,()]+,\s*[^,()]+,\s*"([A-Za-z0-9_.\-]+)"')
# Three drivers read their options through a small function that is given the name as a string, and the name is the
# literal at the call: option("modem_again") in hakios.mpss.c and hakios.adsp.c (a static function in each), and for
# Wi-Fi hakios_wifi_option("wifi_keep") with lx_os_option("wifi_irq") of the Linux layer in wifi/lx/src, which calls it.
# The idle preset also reads named arguments through hakios_idle_arg("bt_idle", ...).
# A scan for PE_parse_boot_argn("...") alone misses all of them (about forty names), so these are scanned too.
WRAPPED = re.compile(r'\b(?:hakios_wifi_option|lx_os_option|hakios_idle_arg)\(\s*"([a-z][a-z0-9_]*)"')
OPTION_DEF = re.compile(r'^option\(const char \*name\)', re.M)
OPTION_CALL = re.compile(r'\boption\(\s*"([a-z][a-z0-9_]*)"')
# ... and user space has its own: boot_arg("var_store") in init.c (a static function that reads sysctl kern.bootargs),
# and boot_arg_on("search_model", false) in inject_search.m.
BOOT_ARG_DEF = re.compile(r'^boot_arg(?:_on)?\(const char \*name(?:, bool otherwise)?\)', re.M)
BOOT_ARG_CALL = re.compile(r'\bboot_arg(?:_on)?\(\s*"([a-z][a-z0-9_]*)"')
LOADER = re.compile(r'(?:starts_with\((?:c|cmd|p|a|s)|dsu_token\(pi\.cmdline), "([a-z][a-z0-9_.]*)=')
# user space reads sysctl kern.bootargs into a buffer called arguments, args or argument, and looks in it with strstr:
# strstr(arguments, "gltrace_at="), strstr(args, "touch_lat=1"): the name is what stands before the =
USER = re.compile(r'(?:strstr|boot_arg_number(?:_default)?)\(\s*(?:arguments|args|argument|boot)\s*,\s*"([a-z][a-z0-9_]*)=')
# usbmount's boot_value parser and metal_allow.h's metal_allow_arg take the whole boot string and a bare key.
BOOT_VALUE = re.compile(r'\b(?:boot_value|metal_allow_arg|boot_arg_uint)\(\s*(?:args,\s*)?"([a-z][a-z0-9_]*)"')
# ... and the Metal plug-in has a helper that is given the whole word: hm_boot_arg_set("metal_m2v=1") in HakiosMetalCA.m
HM_ARG = re.compile(r'\b(?:hm_boot_arg_set|boot_word)\(\s*"([a-z][a-z0-9_]*)=')
# Based on xiongnemo/hakios-alioth 1da2607e (userland/src/inject_media.c).
# The media method table's final initializer is an optional whole-word boot argument.
MEDIA_GATE = re.compile(r',\s*"([a-z][a-z0-9_]*)=1"\s*\},')
WORD_ARG = re.compile(r'\b(?:has_boot_arg|boot_arg)\(\s*(?:arguments|args),\s*"([a-z][a-z0-9_]*)=')

# the group an argument is listed under: by the file that reads it (the first match decides)
GROUPS = [
    ("GPU and display", r"hakios\.(adreno|gpu)\.|MiniIO(Surface|MobileFramebuffer)|munch_dsi\.c|gl_osmesa|eagl(?:_app)?\.c"),
    ("Security stand-ins", r"kern_minimac|miniamfi|MiniAppleKeyStore"),
    ("Wi-Fi", r"hakios\.(wifi|wlfw|lx|sta|apple80211)\.|^lx_[a-z0-9]+\.c$"),     # wifi/lx/src/lx_*.c: the Linux layer
    ("Cellular", r"hakios\.(mpss|ipa|cell|nas|qmi)\."),
    ("Audio and battery", r"hakios\.(adsp|audio|sound|speaker|mic|virtio_sound|battery|battguard)\."),
    ("Cameras", r"hakios\.camera\."),
    ("Touch and buttons", r"hakios\.(goodix|input|buttons|virtio_input|munch_touch)\."),
    ("NFC and sensors", r"hakios\.munch_(nfc|slpi)\.|corenfc_server\.m"),
    ("Storage and APFS", r"hakios\.(ufs|ufshc|virtio_blk|sparse|apfs_check)\.|apfs_vfsops\."),
    ("USB", r"hakios\.(otg|usb|usbhost|usbhid|usbmsc|fs|exfat)\.|^usbmount\.c$"),
    ("Network", r"hakios\.(net|virtio_net)\."),
    ("Haptics and torch", r"hakios\.(haptic|torch)\."),
    ("Chip, thermal and PMIC", r"hakios\.(socinfo|thermal|pmic)\."),
    ("Version", r"hakios\.version\."),
    ("CPU, memory and boot", r"hakios\.cpufreq\.|GenericARMPE|loader_return|\(patch\)"),
    ("Debugging", r"user_exception_trace"),
    ("Loader", r"loader\.c"),
    ("User space", r"."),
]

# who SETS an argument when it is not the person: verified in the loader's command-line assembly and in xl
SET_BY = {
    "usbfree": "the munch loader (UEFI USB stopped for this run)",
    "ufs_shared_pa": "the loader (the address of its block-service page)",
    "battery_shared_pa": "the loader (the address of its charger page)",
    "hakios_kver": "the loader (from the payload's kernel.ver)",
    "hv_wdt_pet": "the loader, when it has armed the watchdog (the runner also passes it)",
    "epoch": "xl (the host's clock)",
    "loader_return_after": "xl (XL_SECS)",
    "sb_delay": "xl (XL_SB_DELAY)",
    # wifi=1 is "all of it, by itself": hakios_wifi_option() answers these as if they were given (wifi_lx=2 wifi_smmu=2
    # wifi_station=1 wifi_keep=1 wifi_irq=1 wifi_ba=1 wifi_wide=1) unless they are given otherwise
    "wifi_lx": "implied by wifi=1 (as 2)",
    "wifi_smmu": "implied by wifi=1 (as 2)",
    "wifi_station": "implied by wifi=1",
    "wifi_keep": "implied by wifi=1",
    "wifi_irq": "implied by wifi=1",
    "wifi_ba": "implied by wifi=1",
    "wifi_wide": "implied by wifi=1",
}


def tracked(root):
    result = subprocess.run(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--",
                             "drivers", "devices", "socs", "xnu", "xnuloader", "userland/src", "wifi/lx/src"],
                            cwd=root, capture_output=True)
    files = {os.fsdecode(p) for p in result.stdout.split(b"\0") if p}
    if not files:
        # An exported source tree has no index of its own. Limit discovery to source directories.
        for top in ("drivers", "wifi/lx/src", "xnuloader", "xnu/files", "userland/src"):
            for dirpath, _, names in os.walk(os.path.join(root, top)):
                files.update(os.path.relpath(os.path.join(dirpath, name), root) for name in names)
        files.update(("xnu/hakios.patch", "xnu/munch-files.patch"))
    # ... and the drivers of the SoC and device repositories checked out here (socs/*/drivers/, devices/*/drivers/, their
    # SoC layers): repositories of their own, which this one ignores, whose drivers read arguments all the same
    for top in ("socs", "devices"):
        for dirpath, _, names in os.walk(os.path.join(root, top)):
            rel = os.path.relpath(dirpath, root)
            if "/drivers" in "/" + rel.replace(os.sep, "/"):
                files.update(os.path.join(rel, n).replace(os.sep, "/") for n in names)
    return sorted(files)


def scan(root, keep=None):
    """{name: {"kernel": {files}, "loader": {files}, "user": {files}, "str": {files}}} found in the tracked source.
    `keep`, if given, is filled with {file name: text} of every source file read (the descriptions are taken from it)."""
    found = collections.defaultdict(lambda: {"kernel": set(), "loader": set(), "user": set(), "str": set()})
    for f in tracked(root):
        if not f.endswith((".c", ".cpp", ".m", ".h", ".patch")):
            continue
        try:
            text = open(os.path.join(root, f), encoding="utf-8", errors="replace").read()
        except OSError:
            continue
        base = os.path.basename(f)
        if keep is not None and f != "xnu/hakios.patch":
            keep[base] = text
        if f.startswith("xnu/") and f.endswith(".patch"):
            text = "\n".join(l[1:] for l in text.splitlines() if l.startswith("+") and not l.startswith("+++"))
            base = "(patch)"
        # the kernel's side: where the drivers are kept (xnu/files/ until they moved to drivers/<subsystem>/) and the Linux layer
        if f.startswith(("xnu/", "drivers/", "wifi/lx/src/")) or ("/drivers/" in f and f.startswith(("socs/", "devices/"))):
            for m in KERNEL.finditer(text):
                found[m.group(1)]["kernel"].add(base)
            for m in STRING.finditer(text):
                found[m.group(1)]["str"].add(base)
            for m in WRAPPED.finditer(text):
                found[m.group(1)]["kernel"].add(base)
            for m in TUNABLE.finditer(text):
                found[m.group(1)]["kernel"].add(base)
            if OPTION_DEF.search(text):             # a file that has its own option(name): its callers name arguments
                for m in OPTION_CALL.finditer(text):
                    found[m.group(1)]["kernel"].add(base)
        if f.startswith("xnuloader/") and f.endswith(".c"):
            for m in LOADER.finditer(text):
                found[m.group(1)]["loader"].add(base)
        if f.startswith("userland/src/"):
            for m in (*USER.finditer(text), *BOOT_VALUE.finditer(text), *WORD_ARG.finditer(text)):
                found[m.group(1)]["user"].add(base)
            if base == "inject_media.c":
                for m in MEDIA_GATE.finditer(text):
                    found[m.group(1)]["user"].add(base)
            for m in HM_ARG.finditer(text):
                found[m.group(1)]["user"].add(base)
            if BOOT_ARG_DEF.search(text):
                for m in BOOT_ARG_CALL.finditer(text):
                    found[m.group(1)]["user"].add(base)
    return found


def group_of(files):
    for group, pattern in GROUPS:
        if any(re.search(pattern, f) for f in sorted(files)):
            return group
    return "User space"


def symbols(root):
    """{boot-arg: CONFIG_SYMBOL} of the table in tools/hakios-config.py."""
    out = {}
    path = os.path.join(root, "tools", "hakios-config.py")
    if os.path.isfile(path):
        for line in open(path, encoding="utf-8"):
            m = re.match(r'\s+\("([A-Z0-9_]+)", "(?:bool|int|hex|str)", "([a-z0-9_]+)"', line)
            if m:
                out[m.group(2)] = "CONFIG_" + m.group(1)
    return out


# ---- symbols: one CONFIG_ symbol for each argument the table of tools/hakios-config.py does not already have -----------------

# arguments that the loader or the runner sets, not the person (SET_BY, except the ones wifi=1 implies): no symbol
def given_by_tools(name):
    why = SET_BY.get(name, "")
    return bool(why) and not why.startswith("implied")


# arguments whose value is an address or a window: 0x... (a decimal one would be a mistake)
HEX_NAME = re.compile(r"(_pa|_base|_buffer|_addr|_mem)$|^soc_(?!ipa_fw|pas_|ipa_stream)")

COMMENT_LINE = re.compile(r"^\s*(?:/\*+|\*+/?|//+)\s?(.*)$")


def _clean(text):
    return re.sub(r"\s+", " ", text).strip(" */-:;,")


def _sentence(text, limit=150):
    text = _clean(text)
    m = re.search(r"(?<=[a-z0-9\)])\.(?:\s|$)", text)
    if m and m.start() > 30:
        text = text[:m.start()]
    if len(text) > limit:
        text = text[:limit].rsplit(" ", 1)[0]
    return text


# a description that ends like this was cut in the middle of a sentence: it is not used
UNFINISHED = re.compile(r"(,|\band|\bor|\bwhich is what|\bthe|\bof|\bto|\bwith|\bin|\bfor|\bis|\bas|\ba|\bby|\bwhere|\bthat|\bnot|\bit|\(\w*)$")

MUNCH_FEATURE_ARGS = {
    "bb_state": "1 publishes IOKit bootstage and BasebandState for the alternate X55 CommCenter bridge. Default 0.",
    "blk_wfe": "1 enables an event-stream wait in the loader's block mailbox loop. Default 0.",
    # Based on xiongnemo/hakios-alioth d6b3900f (docs/alioth/boot-args.md).
    "cam_bigout": "1–30 scales a matching Photo-format video data output from the smaller NV12 preview every Nth frame. Still photos and movie formats keep their sensor rendering. Default 0.",
    "cam_graphlog": "1 logs the first two pictures and every hundredth picture at each capture graph output, including destination, size, pixel format and latency. Default 0.",
    "cam_layerlog": "1 traces preview notifications, image queue slot and size, capture connection, session and covering layers in the app. Default 0.",
    "cam_nofence": "1 disables fence support in the mediaserverd preview image queue sink for spatial preview layers. Default 0.",
    "cam_noprimary": "1 disables primary capture rect modification in mediaserverd, giving Magnifier a sized preview without the stitcher. Default 0.",
    "cam_sinklog": "1 traces the preview sink, image queue payload, enqueue attempts, primary rect and first displayed frame in mediaserverd. Default 0.",
    "ca_metal": "1 enables the experimental CoreAnimation Metal compositor in backboardd. Default 0.",
    "cc_d22": "0 leaves CommCenter's hardware configuration getter alone instead of answering D22/D53g (thyme). Default 1.",
    "munch_cell": "1 turns on the tested cellular profile in one switch (as alioth's dualsim=1): SIM (one SIM, as on alioth; munch_dsds=1 adds the second), signal, SMS, calls and airplane mode through the X55 and the stock CommCenter (impl2), modem NV writes guarded; an argument also given on the line keeps its own value. Default 0.",
    "munch_dsds": "1 turns on dual SIM (as alioth's dualsim=1): the CommCenter DSDS shim, dual SIM capability, a stable label per slot and the second SIM's GW session; 2 also logs CommCenter's label probes; default 0, one SIM.",
    "munch_cc_trace": "1 logs which CommCenter XPC requests each client sends and the shape of each answer (class or nil, error code; never a value), for the first few calls of each. Default 0.",
    "airplane": "1 starts iOS in airplane mode with Wi-Fi kept on (the three settings iOS writes, each only when absent; alioth e6aec69). Default 0.",
    "haptic_bst_ignore": "1 plays through a boost short circuit flag alone instead of resetting the haptic chip, as Android masks it (alioth eefbb2c). Default 0.",
    "loader_return_wall": "1 counts loader_return_after on CNTVCT_EL0, which runs on during system sleep, so a test run that slept still ends on time (alioth 03ba485). Default 0.",
    "lsd_hrn": "0 leaves +[LSHRNSupport deviceConfiguredForHRN] as it is (lsd waits for mobileactivationd, the clipboard and identifierForVendor hang); default 1 answers NO at once (alioth b651072).",
    "corenfc": "Core NFC service is enabled when nfc=2. Set 0 to disable the service.",
    "corenfc_ndef": "1 enables Core NFC NDEF reader sessions. Requires nfc=2. Default 0.",
    # Based on xiongnemo/hakios-alioth ea642d49 (docs/alioth/boot-args.md).
    "ddr_demand": "1 adjusts the display-on MC0 and SH0 vote to GPU load, CPU load and input. Requires cpufreq=1, ddr=2 and a running CPU governor. kern.hakios.ddr_demand toggles it and kern.hakios.ddr_vote reports the vote. Default 0.",
    "ddr_low": "Idle display-on memory vote while demand voting is enabled. Range 1 to one below the full boot vote. Default 1024.",
    "ddr_hold_ms": "Time a busy sample or display wake holds the full memory vote with demand enabled. Clamped to 250–60000 ms. Default 2000.",
    "ddr_cpu_pct": "Busiest core load in a CPU group that requests full memory bandwidth with demand enabled. Range 10–100 percent. Default 70.",
    "disp_census": "1 logs frame delivery while the panel sleeps and measures panel wake time. Default 0.",
    "disp_off_ar": "1 pauses display autorefresh while the panel sleeps. Default 0.",
    "dsu_boot": "1 loads a plaintext DSU system into RAM for an explicit one-shot boot. Default 0.",
    "dsu_data": "1 keeps /private/var on DSU HFS+, 2 uses the DSU archive. Requires a verified live DSU map and write plan. Default 0.",
    "dsu_newfs": "1 permits first-time formatting of a newly claimed DSU HFS+ data area. Default 0.",
    "var_hfs_new": "1 permits DSU HFS+ formatting when the first block is empty. The loader injects 2 on a fresh claim. Default 0.",
    "dt_buttons": "0 suppresses the loader's buttons and multi-touch nodes on Munch. Default 1.",
    "fpd_hfs": "0 disables File Provider eligibility for the Munch RAM or HFS+ data volume. Default 1.",
    "gov_idle_pct": "Set the CPU load threshold for governor idle waits to 10–90%. Omit to keep the built-in threshold.",
    "gov_why": "Report why the CPU governor could not take an idle wait. Set 0 to suppress the report.",
    "haptic_trim": "Override the Munch AW86927 resonance trim (0–63). Omit for the stock trim.",
    "hfs_fpfs": "0 disables the HFS+ and RAM sync-root compatibility and the two neutral VFS read replies. Default 1.",
    "iokit_miss": "0 suppresses the bounded IOKit missing-provider class census. Default 1.",
    "keys_dark_ms": "Poll buttons every 20–100 ms while the panel is blanked. Omit for the normal interval.",
    "lang": "Seed RAM preferences before launchd, for example zh-Hans or zh-Hant. Default is unset.",
    "logsave": "Capture the console into RAM-backed /private/var/log/hakios on Munch. Set 0 to disable.",
    "logsave_dark_ms": "Poll the console every 200–2000 ms while blanked. Omit for the normal 100 ms interval.",
    "logsave_rotate": "Rotate logs at the requested size in MiB and compress closed segments. Default 16; 0 writes one file per boot.",
    "mad_eap": "1 makes the 802.1X client's MobileActivation query return an unavailable result immediately. Default 0.",
    "mad_fast": "0 disables the immediate unactivated identity reply to apsd. Default 1.",
    "metal_memoryless": "0 disables the Metal memoryless render-target capability. Default 1.",
    "nfc": "0 disables NFC, 1 runs the NCI handshake, and 2 starts the reader. Default 0 on Munch.",
    "nfc_poll_v": "1 adds diagnostic NFC-V polling with nfc=2. Default 0.",
    "otg_fast_ms": "Sample USB host faults every 2–100 ms. Omit for the normal 250 ms interval.",
    "prox": "1 looks up SEE proximity and enables HID proximity if the service is available. Default 0.",
    "sensor_dark": "1 samples orientation and light once per second while blanked. Default 0.",
    "surf_events": "1 enables MiniIOSurface shared events and listener delivery. Default 0.",
    "tap_to_wake": "0 seeds the switch off, 1 retains the iOS initial setting. By default Munch seeds the switch on if it has no saved value.",
    "touch_crc0": "1 accepts complete zero-CRC FT3658U frames. 2 also tries shifted or idle-tail frames. Default 0.",
    "touch_dark_stop": "1 pauses FT3658U reports while blanked and touch detection is disabled. Default 0.",
    "touch_dummy": "Override the number of SPI dummy bytes in FT3658U report reads. Default 3.",
    "touch_read_ctrl": "Override the FT3658U report read control byte. Default 0xA0. 0x80 reads without CRC.",
    "touch_wake": "0 disables wake, 1 allows a tap, 2 requires two taps, and 3 follows the iOS setting. Default 3 on Munch.",
    "usb_hsphy": "1 reads USB HS PHY tuning. 2 also votes on its existing rail. Default 0.",
    "usb_idle_ms": "Poll USB every 5–200 ms while detached. Omit to keep the normal interval.",
    "usb_syslog": "Stream live kernel messages and report the Wi-Fi IPv4 address over paired USB (usb=3, default off).",
    "usb_live": "1 publishes USB volumes as separate Files locations. Build with LIVEFS=1. Default 0.",
    "usbmsc_quiet": "1 delays commands after attach and reduces health-check traffic. Default 0.",
    "wifi_leave_quiet": "1 suppresses link-down when a Wi-Fi leave finds no active link. Default 0.",
    "wifi_ps_dark": "1 enables station power saving while the panel is blanked. Default 0.",
}


def describe(name, files, texts):
    """The one-line meaning of an argument, when a file that reads it has a documentation line for it: a comment that starts
    with `name=value` (or just the name) and then, after two spaces or a colon or a dash, says what it does. "" if not."""
    if name in MUNCH_FEATURE_ARGS:
        return MUNCH_FEATURE_ARGS[name]
    pattern = re.compile(r"^(?:boot-?args?[:\s]+)?(?:the )?" + re.escape(name) + r"(?:=[^\s:]*)?(?:\s{2,}|\s*:\s+|\s+--?\s+)(?:[-:]\s*)?"
                         r"([A-Za-z(].{9,})$", re.I)
    for f in sorted(files):
        lines = texts.get(f, "").splitlines()
        for i, line in enumerate(lines):
            m = COMMENT_LINE.match(line)
            hit = pattern.match(m.group(1).strip()) if m else None
            if not hit:
                continue
            text = hit.group(1)
            if i + 1 < len(lines) and len(_clean(text)) < 90 and not _clean(text).endswith("."):
                nxt = COMMENT_LINE.match(lines[i + 1])
                if nxt and nxt.group(1).strip() and not re.match(r"^[a-z0-9_]+(=|\s{2,})", nxt.group(1).strip()):
                    text += " " + nxt.group(1)
            text = _sentence(text)
            if len(text) >= 15 and not UNFINISHED.search(text) and text.count("(") == text.count(")") and not re.match(r"(and|or|then|but)", text):
                return text
    return ""


def sym_name(arg):
    return re.sub(r"[^A-Z0-9]", "_", arg.upper())


def symbol_rows(found, texts, curated):
    """[(NAME, kind, arg, group, layers, files, description)] for every argument without a symbol of its own in the table of
    tools/hakios-config.py. kind is "arg": y (= 1), a number, or a quoted string; "hex" for an address."""
    rows = []
    for arg, d in sorted(found.items()):
        if arg in curated or given_by_tools(arg):
            continue
        files = sorted(d["kernel"] | d["loader"] | d["user"])
        kind = "hex" if HEX_NAME.search(arg) else "arg"
        rows.append((sym_name(arg), kind, arg, group_of(d["kernel"] | d["loader"] | d["user"]), layers(d), ",".join(files),
                     describe(arg, d["kernel"] | d["loader"] | d["user"], texts)))
    return rows


def tsv(rows):
    return "".join("\t".join(r) + "\n" for r in rows)


def layers(d):
    return "".join(letter for key, letter in (("kernel", "k"), ("loader", "l"), ("user", "u")) if d[key])


def lst(found):
    return "".join("%s\t%s\n" % (name, layers(d)) for name, d in sorted(found.items()))


def markdown(found, config):
    groups = collections.defaultdict(list)
    for name, d in found.items():
        groups[group_of(d["kernel"] | d["loader"] | d["user"])].append((name, d))
    lines = [
        "# Boot-arguments",
        "",
        "Made by `tools/boot-args.py --markdown`; CI fails if it is out of date with the source (`tools/boot-args.py --check`).",
        "",
        "Every argument that the kernel, the loader or user space of this port reads, and which file reads it. **%d arguments**: "
        "%d read by the kernel, %d by the loader, %d by user space (one is read in more than one place)." % (
            len(found), sum(1 for d in found.values() if d["kernel"]), sum(1 for d in found.values() if d["loader"]),
            sum(1 for d in found.values() if d["user"])),
        "",
        "This is a catalogue of what exists and who reads it, not a manual. What an argument means is in the head of the file "
        "that reads it. The stable switches have a symbol in the configuration (`tools/hakios-config.py help SYMBOL`, "
        "`docs/configs.md`); the rest are the knobs of bring-up (a driver's steps, pauses, traces, test modes) and can change "
        "with the driver. Any of them can be given in a configuration with `CONFIG_BOOTARGS=\"name=value ...\"`, which checks "
        "that each name is in this list. What the arguments of the two Metal paths do: "
        "[Metal on the Adreno](reference/metal.md#boot-arguments).",
        "",
        "Layers: **K** the kernel, **L** the loader, **U** user space (through `sysctl kern.bootargs`).",
        "",
        "## Munch feature options",
        "",
        "| Argument | Behavior |",
        "|---|---|",
    ]
    lines += ["| `%s` | %s |" % (name, desc) for name, desc in sorted(MUNCH_FEATURE_ARGS.items()) if name in found]
    lines.append("")
    for group in [g for g, _ in GROUPS if g in groups]:
        rows = sorted(groups[group])
        lines += ["## %s (%d)" % (group, len(rows)), "", "| Argument | Layer | Read by | Configuration | Set by |", "|---|---|---|---|---|"]
        for name, d in rows:
            files = sorted(d["kernel"] | d["loader"] | d["user"])
            lines.append("| `%s` | %s | %s | %s | %s |" % (
                name, "".join(x.upper() for x in layers(d)), ", ".join("`%s`" % f for f in files),
                "`%s`" % config[name] if name in config else "", SET_BY.get(name, "")))
        lines.append("")
    return "\n".join(lines).rstrip() + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    what = ap.add_mutually_exclusive_group()
    what.add_argument("--markdown", action="store_true")
    what.add_argument("--lst", action="store_true")
    what.add_argument("--symbols", action="store_true")
    what.add_argument("--check", action="store_true")
    ap.add_argument("--root", default=ROOT)
    args = ap.parse_args()
    root = os.path.abspath(args.root)
    texts = {}
    found = scan(root, keep=texts)
    config = symbols(root)
    rows = symbol_rows(found, texts, set(config))
    for row in rows:
        config[row[2]] = "CONFIG_" + row[0]

    if args.markdown:
        sys.stdout.write(markdown(found, config))
    elif args.symbols:
        sys.stdout.write(tsv(rows))
    elif args.lst:
        sys.stdout.write(lst(found))
    elif args.check:
        bad = 0
        for rel, want in (("docs/boot-args.md", markdown(found, config)), ("configs/boot-args.lst", lst(found)),
                          ("configs/symbols.tsv", tsv(rows))):
            path = os.path.join(root, rel)
            have = open(path, encoding="utf-8", newline="").read().replace("\r\n", "\n") if os.path.isfile(path) else None
            if have != want:
                bad += 1
                print("boot-args: %s is %s: run  tools/boot-args.py --%s > %s" % (
                    rel, "missing" if have is None else "out of date with the source", "markdown" if rel.endswith(".md") else "symbols" if rel.endswith(".tsv") else "lst", rel))
        unknown = sorted(a for a in config if a not in found)
        for a in unknown:
            bad += 1
            print("boot-args: the configuration table names %s, which no driver reads" % a)
        if not bad:
            print("boot-args: %d arguments; docs/boot-args.md and configs/boot-args.lst are current; every configuration symbol "
                  "is an argument that is read" % len(found))
        sys.exit(1 if bad else 0)
    else:
        by = collections.defaultdict(list)
        for name, d in found.items():
            by[group_of(d["kernel"] | d["loader"] | d["user"])].append((name, d))
        for group in [g for g, _ in GROUPS if g in by]:
            print("%s (%d)" % (group, len(by[group])))
            for name, d in sorted(by[group]):
                print("  %-26s %-3s %s" % (name, layers(d).upper(), ", ".join(sorted(d["kernel"] | d["loader"] | d["user"]))))


if __name__ == "__main__":
    main()
