"""mDNS：查询包的格式、应答解析(名字压缩、大小写、只认问的那个名字的 A 记录)、系统解析不了时改用 mDNS；
找局域网里的调试器(PTR/SRV/A、缺的再问)和 discover 的输出"""
import contextlib
import io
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


SVC = "_gdbserver._tcp.local"


def srv(port, host):
    return struct.pack(">HHH", 0, 0, port) + name(host)


def browse_reply(records):
    """PTR 查询的应答包：records 同 answer()"""
    pkt = struct.pack(">HHHHHH", 0, 0x8400, 0, len(records), 0, 0)
    for rname, rtype, rdata in records:
        pkt += rname + struct.pack(">HHIH", rtype, 1, 120, len(rdata)) + rdata
    return pkt


class Browse(unittest.TestCase):
    """mdns_browse：PTR -> 实例、SRV -> 主机名和端口、A -> IP；应答里缺的再问"""

    def browse(self, rounds, query=None):
        """rounds：依次每次 _mdns_collect 返回的包；记下每次问的问题"""
        asked, rounds = [], list(rounds)

        def collect(qs, timeout):
            asked.append([q[12:] for q in qs])
            return rounds.pop(0) if rounds else []
        with mock.patch.object(mcu_common, "_mdns_collect", collect), \
                mock.patch.object(mcu_common, "mdns_query", query or (lambda h, timeout=0: None)):
            return mcu_common.mdns_browse(SVC, timeout=0.1), asked

    def test_full_answer(self):
        """ESP-IDF 的 mdns 在应答里带上 SRV 和 A：一次就够"""
        inst = "GDB-A1B2C3." + SVC
        pkt = browse_reply([(name(SVC), 12, name(inst)),
                            (name(inst), 33, srv(3333, "gdb-a1b2c3.local")),
                            (name("gdb-a1b2c3.local"), 1, bytes([192, 168, 1, 50])),
                            (name("other.local"), 1, bytes([10, 0, 0, 9]))])  # 别的主机：不要
        got, asked = self.browse([[pkt]])
        self.assertEqual(got, {inst: {"host": "gdb-a1b2c3.local", "port": 3333, "ip": "192.168.1.50"}})
        self.assertEqual(asked, [[name(SVC) + struct.pack(">HH", 12, 0x8001)]])  # PTR, 要单播回复

    def test_two_devices_and_repeats(self):
        """两台调试器各自应答，第二轮重复的应答不会多出设备"""
        a, b = "GDB-A1B2C3." + SVC, "bench." + SVC
        pa = browse_reply([(name(SVC), 12, name(a)), (name(a), 33, srv(3333, "gdb-a1b2c3.local")),
                           (name("gdb-a1b2c3.local"), 1, bytes([192, 168, 1, 50]))])
        pb = browse_reply([(name(SVC), 12, name(b)), (name(b), 33, srv(3334, "bench.local")),
                           (name("bench.local"), 1, bytes([192, 168, 1, 51]))])
        got, _ = self.browse([[pa, pb, pa]])
        self.assertEqual(sorted((v["host"], v["port"], v["ip"]) for v in got.values()),
                         [("bench.local", 3334, "192.168.1.51"), ("gdb-a1b2c3.local", 3333, "192.168.1.50")])

    def test_missing_srv_and_a(self):
        """只回了 PTR：再问 SRV；SRV 里的主机名没有 A 记录：按名字查 IP"""
        inst = "GDB-A1B2C3." + SVC
        ptr = browse_reply([(name(SVC), 12, b"\x0aGDB-A1B2C3\xc0\x0c")])  # 实例名后半截是压缩指针
        srv_pkt = browse_reply([(name(inst), 33, srv(3333, "gdb-a1b2c3.local"))])
        got, asked = self.browse([[ptr], [srv_pkt]], query=lambda h, timeout=0: "10.0.0.7")
        self.assertEqual(got, {inst: {"host": "gdb-a1b2c3.local", "port": 3333, "ip": "10.0.0.7"}})
        self.assertEqual(asked[1], [name(inst) + struct.pack(">HH", 33, 0x8001)])

    def test_nothing_and_garbage(self):
        bad = browse_reply([(name(SVC), 12, name("x." + SVC))])[:-5]  # 截断
        got, _ = self.browse([[b"", b"\x00\x01garbage", bad, b"\xff" * 30]])
        self.assertEqual(got, {})


class Discover(unittest.TestCase):
    """gdbs.py discover：每台调试器一行，带上不登录就能取到的状态"""

    def run_discover(self, found, statuses, *argv):
        def status(ip):
            return statuses[ip]
        from support import gdbs
        out = io.StringIO()
        with mock.patch.object(gdbs, "mdns_browse", lambda s, timeout: found), \
                mock.patch.object(gdbs, "discover_status", status), contextlib.redirect_stdout(out):
            gdbs.cmd_discover(None, gdbs.build_parser().parse_args(["discover"] + list(argv)))
        return out.getvalue()

    def test_list(self):
        found = {"GDB-A1B2C3." + SVC: {"host": "gdb-a1b2c3.local", "port": 3333, "ip": "192.168.1.50"},
                 "bench." + SVC: {"host": "bench.local", "port": 3334, "ip": "192.168.1.51"},
                 "old." + SVC: {"host": "old.local", "port": 3333, "ip": None}}
        st = {"version": "v1.4.0", "target": {"attached": True, "core": "Cortex-M4", "flash": "", "state": "running"},
              "gdb": {"connected": True, "client": "192.168.1.9"}}
        out = self.run_discover(found, {"192.168.1.50": (st, ""), "192.168.1.51": (None, "设了管理密码，看不到目标")})
        lines = out.splitlines()
        self.assertIn("找到 3 个调试器", lines[0])
        self.assertRegex(lines[1], r"bench\.local +192\.168\.1\.51 +GDB 端口 3334  设了管理密码")
        self.assertRegex(lines[2], r"gdb-a1b2c3\.local +192\.168\.1\.50 +v1\.4\.0  Cortex-M4 Flash: no driver，running"
                                   r"  GDB 被 192\.168\.1\.9 占着")
        self.assertIn("old.local", lines[3])
        self.assertIn("没有 IPv4 地址", lines[3])

    def test_no_status(self):
        found = {"GDB-A1B2C3." + SVC: {"host": "gdb-a1b2c3.local", "port": 3333, "ip": "192.168.1.50"}}
        out = self.run_discover(found, {}, "--no-status")  # 取状态就会 KeyError
        self.assertRegex(out, r"gdb-a1b2c3\.local +192\.168\.1\.50\n")

    def test_none_found(self):
        from support import gdbs
        with self.assertRaises(gdbs.Fail) as e:
            self.run_discover({}, {})
        self.assertEqual(e.exception.code, 2)

    def test_status_http(self):
        """取状态：不发密码(设了 GDBS_PASSWORD 也不发)；401 说明设了密码；连不上照样列出"""
        import http.server
        import threading
        from support import gdbs
        seen = []

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                seen.append((self.path, self.headers.get("Authorization")))
                self.send_response(401)
                self.end_headers()
                self.wfile.write(b"Unauthorized")

            def log_message(self, *args):
                pass

        srv = http.server.HTTPServer(("127.0.0.1", 0), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        env = {"GDBS_HTTP_PORT": str(srv.server_address[1]), "GDBS_PASSWORD": "secret"}
        with mock.patch.dict(gdbs.os.environ, env):
            self.assertEqual(gdbs.discover_status("127.0.0.1"), (None, "设了管理密码，看不到目标"))
        self.assertEqual(seen, [("/api/status", None)])
        with mock.patch.dict(gdbs.os.environ, {"GDBS_HTTP_PORT": "1"}):
            st, why = gdbs.discover_status("127.0.0.1")
        self.assertIsNone(st)
        self.assertIn("HTTP 连不上", why)


if __name__ == "__main__":
    unittest.main()
