#!/usr/bin/env python3
"""Read the paired munch RAM console through the Windows Apple USB driver."""
# Based on printlndarling/hakios-thyme c7511a7 (devices/thyme/tools/usbmux-winusb.py)
# Based on printlndarling/hakios-thyme 0ced500 (devices/thyme/tools/lockdown-usb.c)
import argparse
from contextlib import contextmanager, ExitStack
import ctypes as c
from ctypes.util import find_library
from datetime import datetime
import ipaddress
import os
from pathlib import Path
import re
import shutil
import sys
import time

HERE = Path(__file__).resolve().parent
GREETING = b"HakiOS munch USB syslog/1 "
MAX_RECORD = 4097  # One 4096-byte kernel line and its newline, before NUL.


class RelayError(Exception):
    pass


def load_library():
    if os.name == "nt":
        for name in ("libimobiledevice-1.0-6.dll", "libimobiledevice-1.0.dll", "imobiledevice.dll"):
            path = HERE / "bin" / name
            if not path.is_file():
                found = shutil.which(name)
                if not found:
                    continue
                path = Path(found).resolve()
            with os.add_dll_directory(str(path.parent)):
                return c.CDLL(str(path))
    else:
        name = find_library("imobiledevice-1.0")
        if name:
            return c.CDLL(name)
    raise RelayError("Install the libimobiledevice runtime and its dependencies in bin or on PATH.")


def bind_library(lib):
    handle = c.c_void_p
    strings = c.POINTER(c.c_char_p)
    signatures = {
        "idevice_get_device_list": [c.POINTER(strings), c.POINTER(c.c_int)],
        "idevice_device_list_free": [strings],
        "idevice_new": [c.POINTER(handle), c.c_char_p],
        "idevice_free": [handle],
        "syslog_relay_client_start_service": [handle, c.POINTER(handle), c.c_char_p],
        "syslog_relay_client_free": [handle],
        "syslog_relay_receive_with_timeout": [handle, c.c_void_p, c.c_uint32, c.POINTER(c.c_uint32), c.c_uint],
    }
    for name, signature in signatures.items():
        getattr(lib, name).argtypes = signature


@contextmanager
def usb_stream(lib):
    with ExitStack() as cleanup:
        devices = c.POINTER(c.c_char_p)()
        count = c.c_int()
        if lib.idevice_get_device_list(c.byref(devices), c.byref(count)):
            raise RelayError("Cannot reach the local USB device service.")
        cleanup.callback(lib.idevice_device_list_free, devices)
        if count.value != 1:
            raise RelayError("Connect one munch USB device and check the Apple USB driver.")
        device, client = c.c_void_p(), c.c_void_p()
        if lib.idevice_new(c.byref(device), devices[0]):
            raise RelayError("The USB device disconnected.")
        cleanup.callback(lib.idevice_free, device)
        if lib.syslog_relay_client_start_service(device, c.byref(client), b"HakiOS get-log"):
            raise RelayError("Cannot start USB syslog. Check the RAM boot options and the Trust prompt.")
        cleanup.callback(lib.syslog_relay_client_free, client)
        buffer = c.create_string_buffer(8192)

        def receive():
            size = c.c_uint32()
            code = lib.syslog_relay_receive_with_timeout(client, buffer, len(buffer), c.byref(size), 250)
            if code not in (0, -4, -5):
                raise RelayError("USB log stream disconnected.")
            return buffer.raw[:size.value]
        yield receive


def records(receive, seconds):
    deadline = time.monotonic() + seconds
    pending = bytearray()
    while time.monotonic() < deadline:
        pending.extend(receive())
        while (end := pending.find(0)) >= 0:
            if end > MAX_RECORD or not pending[:end].endswith(b"\n"):
                raise RelayError("Invalid USB log record.")
            yield bytes(pending[:end - 1])
            del pending[:end + 1]
        if len(pending) > MAX_RECORD:
            raise RelayError("USB log record exceeds the limit.")


def wifi_address(record):
    if not record.startswith(GREETING):
        raise RelayError("The USB device did not announce the munch debug relay.")
    value = record[len(GREETING):]
    if value == b"-":
        return None
    try:
        return str(ipaddress.IPv4Address(value.decode("ascii")))
    except (ValueError, UnicodeError):
        raise RelayError("Invalid Wi-Fi address in the USB greeting.") from None


PRIVATE_LINE = re.compile(
    r"serial|ssid|\b(?:imei|imsi|iccid|msisdn|psk|password|passphrase|udid)\d*\b", re.I)
MAC = re.compile(r"(?<![\da-f])(?:[\da-f]{2}[:-]){5}[\da-f]{2}(?![\da-f])", re.I)
TOKEN = re.compile(
    r"""((?:apps_token|wifi_mac)\s*=\s*)(?:"(?:\\.|[^"\\])*(?:"|$)|'(?:\\.|[^'\\])*(?:'|$)|\S*)""", re.I)


def hide_private(record):
    line = record.decode("utf-8", errors="replace").replace("\r", "")
    if PRIVATE_LINE.search(line):
        return "[private line omitted]"
    line = TOKEN.sub(r"\1<hidden>", line)
    line = MAC.sub("<hidden>", line)
    return re.sub(r"(?<!\d)(?:\d{15}|\d{19,20})(?!\d)", "<hidden>", line)


def capture(receive, seconds, directory, address_only=False):
    # Keep the same generator for the greeting and data coalesced with it.
    stream = records(receive, seconds)
    first = next(stream, None)
    if first is None:
        raise RelayError("No USB greeting. Check usb=3 usb_syslog=1 and the image profile.")
    address = wifi_address(first)
    if address_only:
        if not address:
            raise RelayError("The phone has no active Wi-Fi IPv4 address.")
        print(address)
        return
    if address:
        print("ADDRESS " + address, flush=True)
    output = None
    try:
        for record in stream:
            if output is None:
                directory.mkdir(exist_ok=True, parents=True)
                name = datetime.now().strftime("phone-usb-%Y%m%d-%H%M%S-%f.log")
                output = (directory / name).open("x", encoding="utf-8", newline="\n")
            output.write(hide_private(record) + "\n")
    finally:
        if output is not None:
            output.close()
            print("FILE " + name, flush=True)
    if output is None:
        raise RelayError("USB relay connected, but no complete kernel line arrived during capture.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--address", action="store_true", help="read only the current Wi-Fi address over USB")
    parser.add_argument("--seconds", type=int, default=10, choices=range(1, 301), metavar="1..300")
    args = parser.parse_args()
    try:
        lib = load_library()
        bind_library(lib)
        with usb_stream(lib) as receive:
            capture(receive, args.seconds, HERE / "logs", args.address)
    except RelayError as error:
        print("ERROR " + str(error), file=sys.stderr)
        return 1
    except (OSError, AttributeError):
        print("ERROR Cannot load the USB runtime or save the log. Check bin, Python architecture and logs permissions.",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
