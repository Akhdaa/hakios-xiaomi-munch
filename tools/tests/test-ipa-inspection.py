#!/usr/bin/env python3
# Host checks adapted from the cases in xiongnemo/hakios-alioth 86bbc2b, MIT.
"""Compile the IPA inspector on the host and check synthetic Mach-O metadata."""

import hashlib
import os
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ARM64 = 0x0100000C


def le(*values):
    return struct.pack("<" + "I" * len(values), *values)


def be(*values):
    return struct.pack(">" + "I" * len(values), *values)


def executable(subtype, *commands):
    body = b"".join(commands)
    return le(0xFEEDFACF, ARM64, subtype, 2, len(commands), len(body), 0, 0) + body


def code_signature(*, slots=1, page_shift=12, subtype=0, xml=b""):
    signature_at = 4096
    directory_size = 44 + 32 * slots
    entries = 2 if xml else 1
    directory_at = 12 + 8 * entries
    entitlement = be(0xFADE7171, len(xml) + 8) + xml if xml else b""
    blob_size = directory_at + directory_size + len(entitlement)
    load_signature = le(0x1D, 16, signature_at, blob_size)
    page = executable(subtype, load_signature).ljust(signature_at, b"\0")
    directory = be(0xFADE0C02, directory_size, 0x20001, 2, 44, 0, 0, slots, signature_at)
    directory += bytes((32, 2, 0, page_shift)) + be(0)
    index = be(0xFADE0CC0, blob_size, entries, 0, directory_at)
    if xml:
        index += be(5, directory_at + directory_size)
    return page + index + directory + hashlib.sha256(page).digest() * slots + entitlement


def fat(*slices):
    records, offset = [], 8 + len(slices) * 20
    for subtype, content in slices:
        records.append(be(ARM64, subtype, offset, len(content), 0))
        offset += len(content)
    return be(0xCAFEBABE, len(records)) + b"".join(records) + b"".join(content for _, content in slices)


def cases():
    signed = code_signature()
    arm64e = executable(2)
    lib = b"@rpath/liba.dylib\0"
    lib += bytes(-len(lib) % 8)
    dylib = le(0x80000018, 24 + len(lib), 24, 0, 0x010203, 0x010000) + lib
    min_os = le(0x32, 24, 2, 0x00100501, 0x00100500, 0)

    return {
        "signed": (signed, "arm64 1 0 1"),
        "changed": (signed[:900] + b"A" + signed[901:], "arm64 1 0 2"),
        "armv7": (le(0xFEEDFACE, 12, 9, 2, 0, 0, 0), "armv7 0 0 0"),
        "encrypted": (executable(0, le(0x2C, 24, 0, 0, 1, 0)), "arm64 1 1 0"),
        "arm64e": (arm64e, "arm64e 2 0 0"),
        "fat-arm64e": (fat((2, code_signature(subtype=2))), "arm64e 2 0 1"),
        "fat-arm64e-entitlements": (fat((2, code_signature(subtype=2, xml=b"<plist/>"))),
                                     "arm64e 2 0 1\n<plist/>"),
        "fat-signed": (fat((2, arm64e), (0, signed)), "arm64e, arm64 1 0 1"),
        "invalid-page-shift": (code_signature(page_shift=64), "arm64 1 0 3"),
        "zero-page-hashes": (code_signature(slots=0), "arm64 1 0 3"),
        "bad-fat-size": (be(0xCAFEBABE, 1, ARM64, 0, 28, 0xFFFFFFFF, 0).ljust(32, b"\0"), None),
        "bad-load-command": (executable(0, le(0x1D, 32)), None),
        "minimum-os-and-weak-library": (executable(0, min_os, dylib),
                                        "arm64 1 0 0\n16.5.1\n@rpath/liba.dylib 1.2.3 1"),
    }


def check_mach_o(temp, compiler):
    probe = temp / "probe.c"
    probe.write_text(r"""
#include <stdio.h>
#include <stdlib.h>
#include "adhoc_sign.h"

int
main(int argc, char **argv)
{
    struct adhoc_report report;
    char *xml;
    size_t xml_len;

    if (argc != 2 || adhoc_inspect(argv[1], &report, &xml, &xml_len) != 0) {
        return 1;
    }
    printf("%s %d %d %d\n", report.archs, report.runs, report.encrypted, report.signature);
    if (report.minos[0]) {
        puts(report.minos);
    }
    for (int i = 0; i < report.nlibs; i++) {
        printf("%s %s %u\n", report.libs[i], report.libs_version[i], report.libs_weak[i]);
    }
    if (xml != NULL) {
        printf("%.*s\n", (int)xml_len, xml);
        free(xml);
    }
    return 0;
}
""")
    binary = temp / "probe"
    src = ROOT / "userland" / "src"
    subprocess.run([*compiler, "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror", "-I", src,
                    probe, src / "adhoc_sign.c", "-o", binary], check=True)
    for name, (content, expected) in cases().items():
        fixture = temp / name
        fixture.write_bytes(content)
        result = subprocess.run([binary, fixture], capture_output=True, text=True)
        if expected is None:
            assert result.returncode == 1, (name, result)
        else:
            assert (result.returncode, result.stdout.strip()) == (0, expected), (name, result)
        print("PASS", name)


def check_boot_gate(temp, compiler):
    headers = temp / "sys"
    headers.mkdir()
    (headers / "mount.h").write_text("""
struct statfs { char f_fstypename[16]; };
int statfs(const char *path, struct statfs *fs);
""")
    (headers / "sysctl.h").write_text("""
#include <stddef.h>
int sysctlbyname(const char *name, void *out, size_t *size, void *in, size_t input_size);
""")
    probe = temp / "boot.c"
    probe.write_text(r"""
#include <stdio.h>
#include "ipa_inspect_boot.h"

static char **parameters;

int
statfs(const char *path, struct statfs *fs)
{
    const char *type = parameters[strcmp(path, "/private/var/run") == 0 ? 3 : 2];
    return strlcpy(fs->f_fstypename, type, sizeof(fs->f_fstypename)) < sizeof(fs->f_fstypename) ? 0 : -1;
}

int
sysctlbyname(const char *name, void *out, size_t *size, void *in, size_t input_size)
{
    (void)name;
    (void)in;
    (void)input_size;
    return strlcpy(out, parameters[1], *size) < *size ? 0 : -1;
}

int
main(int argc, char **argv)
{
    if (argc != 4) {
        return 2;
    }
    parameters = argv;
    puts(ipa_inspect_enabled() ? "enabled" : "disabled");
    return 0;
}
""")
    binary = temp / "boot"
    subprocess.run([*compiler, "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror", "-I", temp,
                    "-I", ROOT / "userland" / "src", probe, "-o", binary], check=True)
    inputs = (
        ("", "ramfs", "ramfs", "disabled"),
        ("ipa_inspect=0", "ramfs", "ramfs", "disabled"),
        ("ipa_inspect=1", "ramfs", "ramfs", "enabled"),
        ("ipa_inspect=10", "ramfs", "ramfs", "disabled"),
        ("other_ipa_inspect=1", "ramfs", "ramfs", "disabled"),
        ("ipa_inspect=1 var_store=0", "ramfs", "ramfs", "enabled"),
        ("ipa_inspect=1 var_store=0 var_store=1", "ramfs", "ramfs", "disabled"),
        ("ipa_inspect=1 var_hfs=disk1", "ramfs", "ramfs", "disabled"),
        ("ipa_inspect=1 root_apfs=disk1", "ramfs", "ramfs", "disabled"),
        ("ipa_inspect=1", "hfs", "ramfs", "disabled"),
        ("ipa_inspect=1", "ramfs", "apfs", "disabled"),
    )
    for args, fstype, runtype, expected in inputs:
        out = subprocess.check_output([binary, args, fstype, runtype], text=True).strip()
        assert out == expected, (args, fstype, runtype, expected, out)
        print(f"PASS boot gate {args or '(default)'} {fstype}/{runtype}")


def main():
    compiler = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory(prefix="ipa-inspection-") as dirname:
        check_mach_o(Path(dirname), compiler)
        check_boot_gate(Path(dirname), compiler)


if __name__ == "__main__":
    main()
