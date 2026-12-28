import struct
from pathlib import Path
import tempfile
import unittest

from tools.check_opengate_proxy import inspect_proxy


def box(name, body):
    return struct.pack(">I4s", 8 + len(body), name) + body


def proxy(sps, extra=b""):
    header = bytes(24) + struct.pack(">HH", 1920, 1080) + bytes(50)
    config = bytes.fromhex("0164002affe1") + struct.pack(">H", len(sps)) + sps + b"\0"
    payload = box(b"avc1", header + box(b"avcC", config) + extra)
    payload = box(b"stsd", struct.pack(">II", 0, 1) + payload)
    for name in (b"stbl", b"minf", b"mdia", b"trak", b"moov"):
        payload = box(name, payload)
    return box(b"mdat", b"unused") + payload


class ProxyTest(unittest.TestCase):
    og = bytes.fromhex("6764002aacd301e0089f97ff001b00206e0202020f1c3196")

    def scan(self, data):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "sample.mp4"
            path.write_bytes(data)
            result = inspect_proxy(path)
            self.assertEqual(path.read_bytes(), data)
            return result[0]

    def test_opengate(self):
        self.assertEqual(self.scan(proxy(self.og))["sps_dar"], "3/2")

    def test_conflicting_pasp(self):
        extra = box(b"pasp", struct.pack(">II", 1, 1))
        self.assertTrue(self.scan(proxy(self.og, extra))["conflicting_pasp"])

    def test_stock(self):
        for tail in ("0001f48000753042", "0001f480005dc042", "0001f4000061a842"):
            stock = bytes.fromhex("6764002aacd301e0089f966e02020280" + tail)
            self.assertEqual(self.scan(proxy(stock))["sps"], ["stock-template"])

    def test_unknown(self):
        self.assertIsNone(self.scan(proxy(self.og[:-1]))["sps_dar"])

    def test_truncated(self):
        with self.assertRaises(ValueError):
            self.scan(proxy(self.og)[:-1])
