"""mDNS：查询包的格式、应答解析(名字压缩、大小写、只认问的那个名字的 A 记录)、系统解析不了时改用 mDNS"""
import socket
import struct
import unittest
from unittest import mock

from support import mcu_common


def name(n):
    return b"".join(bytes([len(x)]) + x.encode() for x in n.split(".")) + b"\0"


def answer(qname, records):
    """应答包：问题部分带 qname；records: [(名字 bytes(可以是压缩指针), 类型, rdata)]"""
    pkt = struct.pack(">HHHHHH", 0, 0x8400, 1, len(records), 0, 0) + name(qname) + struct.pack(">HH", 1, 1)
    for rname, rtype, rdata in records:
        pkt += rname + struct.pack(">HHIH", rtype, 0x8001, 120, len(rdata)) + rdata
    return pkt


class FakeUdp:
    """记下发出的包，收到时返回预设的应答"""
    sent = []
    replies = []

    def __init__(self, *a):
        pass

    def setsockopt(self, *a):
        pass

    def settimeout(self, t):
        pass

    def sendto(self, data, addr):
        FakeUdp.sent.append((data, addr))

    def recvfrom(self, n):
        if FakeUdp.replies:
            return FakeUdp.replies.pop(0), ("192.168.1.50", 5353)
        raise socket.timeout()

    def close(self):
        pass


class Mdns(unittest.TestCase):
    def query(self, host, replies):
        FakeUdp.sent, FakeUdp.replies = [], list(replies)
        with mock.patch.object(mcu_common.socket, "socket", FakeUdp):
            return mcu_common.mdns_query(host, timeout=0.2)

    def test_query_packet(self):
        self.query("gdb-a1b2c3.local", [])
        data, addr = FakeUdp.sent[0]
        self.assertEqual(addr, ("224.0.0.251", 5353))
        self.assertEqual(data[12:], name("gdb-a1b2c3.local") + struct.pack(">HH", 1, 0x8001))  # A, IN + 单播回复

    def test_answer(self):
        pkt = answer("gdb-a1b2c3.local", [(b"\xc0\x0c", 1, bytes([192, 168, 1, 50]))])  # 指向问题里的名字
        self.assertEqual(self.query("gdb-a1b2c3.local", [pkt]), "192.168.1.50")

    def test_case_and_other_records(self):
        pkt = answer("x.local", [(name("other.local"), 1, bytes([10, 0, 0, 1])),      # 别的名字：不要
                                 (name("GDB-A1B2C3.local"), 16, b"\x03abc"),          # TXT：不要
                                 (name("GDB-A1B2C3.local"), 1, bytes([10, 0, 0, 2]))])
        self.assertEqual(self.query("gdb-a1b2c3.local", [pkt]), "10.0.0.2")

    def test_garbage_and_no_answer(self):
        self.assertIsNone(self.query("gdb-a1b2c3.local", [b"\x00\x01garbage", b"\xff" * 30]))

    def test_resolve_falls_back(self):
        def fail(host, *a, **k):
            raise socket.gaierror("forced")
        with mock.patch.object(mcu_common.socket, "getaddrinfo", fail), \
                mock.patch.object(mcu_common, "mdns_query", lambda h: "192.168.1.77"):
            mcu_common._mdns_cache.clear()
            self.assertEqual(mcu_common.resolve("gdb-zz.local", 80), [(socket.AF_INET, ("192.168.1.77", 80))])
            with self.assertRaises(socket.gaierror):
                mcu_common.resolve("not-mdns.example", 80)  # 不是 .local 的照样报错


if __name__ == "__main__":
    unittest.main()
