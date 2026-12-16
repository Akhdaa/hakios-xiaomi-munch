#!/usr/bin/env python3
"""Replay the live USB syslog tests on a host with a synthetic kernel ring."""
# Based on printlndarling/hakios-thyme c7511a7 (devices/thyme/tools/test-syslog-usb.py)
import ctypes as c
from pathlib import Path
import select
import socket
import subprocess
import tempfile
import threading
import unittest

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "userland/src"
WIRE = ROOT / "tools/tests/test-usbmux-wire.c"
BATCH_SIZE = 4096
LIVE = 2**64 - 1


class Batch(c.Structure):
    _fields_ = [("first", c.c_uint64), ("next", c.c_uint64), ("data", c.c_char * BATCH_SIZE)]


class Ring:
    def __init__(self):
        self.data = bytearray()
        self.enabled = True

    def read(self, name, dst, size, arg, arglen):
        if not self.enabled or name != b"kern.hakios_usb_kmsg" or arglen != 8:
            return -1
        cursor = c.cast(arg, c.POINTER(c.c_uint64))[0]
        tail = len(self.data)
        start = tail if cursor == LIVE else max(cursor, tail - BATCH_SIZE)
        data = self.data[start:start + BATCH_SIZE]
        batch = c.cast(dst, c.POINTER(Batch)).contents
        batch.first, batch.next = start, start + len(data)
        c.memmove(dst + Batch.data.offset, bytes(data), len(data))
        size[0] = Batch.data.offset + len(data)
        return 0


class SyslogTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        tmp = Path(cls.tmp.name)
        (tmp / "sys").mkdir()
        (tmp / "sys/sysctl.h").write_text(
            "int sysctlbyname(const char *, void *, size_t *, void *, size_t);\n")
        (tmp / "ring.c").write_text("""
#include "syslog-kmsg.h"
int (*read_fixture)(const char *, void *, size_t *, void *, size_t);
int sysctlbyname(const char *n, void *v, size_t *s, void *c, size_t z) {
    return read_fixture(n, v, s, c, z);
}
size_t state_size(void) { return sizeof(struct syslog_kmsg); }
""")
        # Exercise the actual relay loop with local sockets. Supply only the iOS
        # connection accessors, Darwin socket options and interface list for the host.
        relay = (SRC / "usb-syslog.c").read_text()
        functions = relay[relay.index("static bool\nwifi_address"):relay.index("static void\nusb_checkin")]
        (tmp / "relay.c").write_text("""
#include "syslog-kmsg.h"
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifndef SO_NOSIGPIPE
#define SO_NOSIGPIPE 0x1022
#endif
struct test_connection { int fd, secure; };
typedef struct test_connection *lockdown_connection;
static int fixture_setsockopt(int fd, int level, int option, const void *value, socklen_t n) {
    if (fd < 0 || level != SOL_SOCKET) return -1;
    if (option == SO_NOSIGPIPE && n == sizeof(int)) return *(const int *)value == 1 ? 0 : -1;
    if (option == SO_SNDTIMEO && n == sizeof(struct timeval))
        return ((const struct timeval *)value)->tv_sec > 0 ? 0 : -1;
    return -1;
}
#define setsockopt fixture_setsockopt
static int lockdown_get_socket(lockdown_connection c) { return c->fd; }
static int lockdown_get_securecontext(lockdown_connection c) { return c->secure; }
static ssize_t lockdown_send(lockdown_connection c, const void *p, size_t n) {
    return write(c->fd, p, n > 5 ? 5 : n);
}
static int fixture_interfaces(struct ifaddrs **p) {
    static struct sockaddr_in address = { .sin_family = AF_INET };
    static struct ifaddrs wifi = { .ifa_name = "en0", .ifa_flags = IFF_UP,
        .ifa_addr = (struct sockaddr *)&address };
    inet_pton(AF_INET, "192.0.2.1", &address.sin_addr);
    *p = &wifi;
    return 0;
}
#define getifaddrs fixture_interfaces
#define freeifaddrs(p) ((void)(p))
""" + functions + """
void run_relay(int fd, int secure) {
    struct test_connection conn = {fd, secure};
    stream_log(&conn);
}
""")
        subprocess.run(["cc", "-shared", "-fPIC", "-Wall", "-Werror", "-I", tmp, "-I", SRC,
                        "-I", ROOT / "drivers/core", SRC / "syslog-kmsg.c", tmp / "ring.c", tmp / "relay.c",
                        "-o", tmp / "ring.so"], check=True)
        cls.lib = c.CDLL(str(tmp / "ring.so"))
        cls.lib.syslog_kmsg_available.restype = c.c_bool
        cls.lib.syslog_kmsg_begin.restype = c.c_bool
        cls.callback = c.CFUNCTYPE(c.c_int, c.c_char_p, c.c_void_p, c.POINTER(c.c_size_t),
                                  c.c_void_p, c.c_size_t)

    def setUp(self):
        self.ring = Ring()
        self.reader = type(self).callback(self.ring.read)
        c.c_void_p.in_dll(self.lib, "read_fixture").value = c.cast(self.reader, c.c_void_p).value

    def connect(self):
        state = c.create_string_buffer(self.lib.state_size())
        self.assertTrue(self.lib.syslog_kmsg_begin(state))
        return state

    def read(self, state):
        out = c.create_string_buffer(16384)
        size = self.lib.syslog_kmsg_read(state, out, len(out))
        self.assertGreaterEqual(size, 0)
        return out.raw[:size]

    def test_two_clients_idle_reconnect_and_no_replay(self):
        self.ring.data.extend(b"before\n")
        a, b = self.connect(), self.connect()
        self.assertEqual(self.read(a), b"")
        self.ring.data.extend(b"fresh")
        self.assertEqual(self.read(a), b"")
        self.ring.data.extend(b"\n")
        for state in (a, b):
            self.assertEqual(self.read(state), b"fresh\n\0")
            self.assertEqual(self.read(state), b"")
        reopened = self.connect()
        self.ring.data.extend(b"after reconnect\n")
        self.assertEqual(self.read(reopened), b"after reconnect\n\0")

    def test_lost_prefix_and_long_lines(self):
        self.ring.data.extend(b"partial")
        state = self.connect()
        self.ring.data.extend(b" suffix\ncomplete\n")
        self.assertEqual(self.read(state), b"complete\n\0")
        self.ring.data.extend(b"x" * 5000 + b"\nnext\n")
        result = self.read(state)
        self.assertIn(b"ring overwrite", result)
        self.assertTrue(result.endswith(b"next\n\0"))
        self.assertNotIn(b"xxx", result)
        self.ring.data.extend(b"y" * 4096)
        self.assertEqual(self.read(state), b"")
        self.ring.data.extend(b"suffix\nvisible\n")
        self.assertEqual(self.read(state), b"[overlong kernel line omitted]\n\0visible\n\0")

    def test_disabled(self):
        self.ring.enabled = False
        self.assertFalse(self.lib.syslog_kmsg_available())
        self.assertFalse(self.lib.syslog_kmsg_begin(c.create_string_buffer(self.lib.state_size())))

    def test_relay_requires_tls_and_streams_after_idle(self):
        device, host = socket.socketpair()
        with device, host:
            host.settimeout(3)
            self.lib.run_relay(device.fileno(), 0)
            self.assertFalse(select.select([host], [], [], 0)[0])
            worker = threading.Thread(target=self.lib.run_relay, args=(device.fileno(), 1))
            worker.start()
            try:
                with host.makefile("rb") as received:
                    self.assertEqual(received.readline(), b"HakiOS munch USB syslog/1 192.0.2.1\n")
                    self.assertEqual(received.read(1), b"\0")
                    self.ring.data.extend(b"new kernel message\n")
                    self.assertEqual(received.readline(), b"new kernel message\n")
                    self.assertEqual(received.read(1), b"\0")
            finally:
                host.close()
                worker.join(3)
            self.assertFalse(worker.is_alive())

    def test_munch_mux_wire(self):
        # Compile the complete packet path through port_input. Only platform startup,
        # the Darwin socket length field and the notification API need substitutes.
        tmp = Path(self.tmp.name)
        source = (SRC / "usbmux.c").read_text().split("/* A host that tried before launchd")[0]
        source = source.replace('#include <notify.h>', '#define NOTIFY_STATUS_OK 0\nint notify_post(const char *);')
        for name in ("gnss_bootargs.h", "usb_identity.h"):
            source = source.replace(f'#include "{name}"', "")
        source = source.replace(".sin_len = sizeof(to), ", "")
        (tmp / "usbmux-host.inc").write_text(source)
        binary = tmp / "wire"
        subprocess.run(["cc", "-O2", "-ffunction-sections", "-Wl,--gc-sections",
                        "-D__printflike(a,b)=", "-DSO_NOSIGPIPE=0", "-I", tmp, "-I", SRC,
                        "-I/usr/include/libxml2", WIRE, SRC / "usb_plist.c", "-lxml2", "-o", binary], check=True)
        subprocess.run([binary], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
