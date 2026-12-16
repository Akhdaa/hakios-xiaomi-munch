#!/usr/bin/env python3
"""Exercise the Windows reader without the Apple USB driver or a device."""
# Based on printlndarling/hakios-thyme c7511a7 (devices/thyme/tools/test-usbmux-winusb.py)
from contextlib import redirect_stdout
import ctypes as c
from io import StringIO
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch

reader = runpy.run_path(str(Path(__file__).resolve().parents[2] / "devices/munch/kit/usbmux-winusb.py"))
RelayError = reader["RelayError"]
GREETING = reader["GREETING"]


class Transport:
    def __init__(self, count=1, start=0):
        self.count = count
        self.start = start
        self.closed = []
        self.devices = (c.c_char_p * 2)(b"fixture", None)

    def idevice_get_device_list(self, devices, count):
        c.cast(count, c.POINTER(c.c_int))[0] = self.count
        c.cast(devices, c.POINTER(c.POINTER(c.c_char_p)))[0] = self.devices
        return 0

    def idevice_device_list_free(self, devices):
        self.closed.append("list")

    def idevice_new(self, device, name):
        assert name == b"fixture"
        c.cast(device, c.POINTER(c.c_void_p))[0] = 1
        return 0

    def idevice_free(self, device):
        self.closed.append("device")

    def syslog_relay_client_start_service(self, device, client, label):
        c.cast(client, c.POINTER(c.c_void_p))[0] = 2
        return self.start

    def syslog_relay_client_free(self, client):
        self.closed.append("service")

    def syslog_relay_receive_with_timeout(self, client, buffer, length, received, timeout):
        c.memmove(buffer, b"ok", 2)
        c.cast(received, c.POINTER(c.c_uint32))[0] = 2
        return 0


class BridgeTest(unittest.TestCase):
    def test_service_and_cleanup(self):
        transport = Transport()
        with reader["usb_stream"](transport) as receive:
            self.assertEqual(receive(), b"ok")
        self.assertEqual(transport.closed, ["service", "device", "list"])

    def test_absence_multiple_and_refused_service(self):
        for count, start, closed in [(0, 0, ["list"]), (2, 0, ["list"]), (1, -3, ["device", "list"])]:
            transport = Transport(count, start)
            with self.assertRaises(RelayError), reader["usb_stream"](transport):
                self.fail("unexpected USB connection")
            self.assertEqual(transport.closed, closed)


class CaptureTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.logs = Path(tmp.name) / "logs"

    def capture(self, chunks, address_only=False):
        ticks = iter(range(1000))
        data = iter(chunks)
        def receive():
            item = next(data, b"")
            if isinstance(item, Exception):
                raise item
            return item
        with patch("time.monotonic", side_effect=ticks), redirect_stdout(StringIO()) as output:
            reader["capture"](receive, 50, self.logs, address_only)
        return output.getvalue()

    def test_direct_wifi_hint(self):
        out = self.capture([GREETING + b"192.0.2.1\n\0"], True)
        self.assertEqual(out, "192.0.2.1\n")
        self.assertFalse(self.logs.exists())

    def test_chunked_stream_redacted_before_save_without_wifi(self):
        secret = b"fixture-value"
        key = b"apps_token" + b"="
        mac = b":".join([b"ab"] * 6)
        stream = GREETING + b"-\n\0" + key + secret + b" wifi_mac" + b"=" + mac
        stream += b"\n\0soc_serial" + b"=" + secret + b"\n\0next\n\0"
        self.capture([stream[:7], stream[7:34], stream[34:50], stream[50:]])
        path, = self.logs.glob("phone-usb-*.log")
        log = path.read_bytes()
        self.assertNotIn(secret, log)
        self.assertNotIn(mac, log)
        self.assertIn(key + b"<hidden>", log)
        self.assertTrue(log.endswith(b"next\n"))

    def test_unterminated_and_escaped_quotes_do_not_expose_token_fragments(self):
        key = b"apps_token" + b"="
        for value in (b'"first second', br'"first\" second"'):
            self.assertEqual(reader["hide_private"](key + value), "apps_token" + "=<hidden>")

    def test_no_log_for_absent_greeting_invalid_device_or_idle(self):
        for chunks in [[], [b"other device\n\0"], [GREETING + b"invalid\n\0"],
                       [GREETING + b"-\n\0"], [b"x" * 5000]]:
            with self.assertRaises(RelayError):
                self.capture(chunks)
            self.assertFalse(self.logs.exists())

    def test_disconnect_preserves_only_complete_redacted_records(self):
        with self.assertRaises(RelayError):
            self.capture([GREETING + b"-\n\0one\n\0incomplete", RelayError("disconnect")])
        path, = self.logs.glob("*.log")
        self.assertEqual(path.read_bytes(), b"one\n")


if __name__ == "__main__":
    unittest.main()
