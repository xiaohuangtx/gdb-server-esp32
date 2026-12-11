"""网络方式(gdbs.py 连假的调试器 GDB 端口)：
- 读写内存、verify、status、只查看的 monitor 用监视连接，不停核；regs、reset 等用控制连接
- IDE 持有控制时拦截控制类操作，--takeover 才接管；旧固件退回停核并提示
- 网络方式做不到的用法(halt、resume、reset --halt、flash --no-reset)不连接就拒绝
- vFlash 烧录 + CRC 校验、保护范围、ping"""
import http.server
import os
import shutil
import struct
import tempfile
import threading
import unittest

from support import FIXTURES, FakeGdb, load_image, run, script_env

ELF = os.path.join(FIXTURES, "d5_O2.elf")


class Net(unittest.TestCase):
    mode = "new"

    def setUp(self):
        self.dev = FakeGdb(self.mode)

    def tmp(self):
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        return d

    def tearDown(self):
        self.dev.close()

    def gdbs(self, *args):
        """-> (退出码, 输出, 这次的连接记录)"""
        before = len(self.dev.log)
        rc, out = run("gdbs.py", "--host", "127.0.0.1", *args, env=script_env(GDBS_GDB_PORT=self.dev.port))
        return rc, out, [x for x in self.dev.log[before:] if not x.startswith("monitor ")]


class NoIde(Net):
    def test_read_only_commands_do_not_halt(self):
        for args in (["read", "0x20000000", "-n", "8"], ["write", "0x20000000", "5"], ["status"],
                     ["read", "g_x", "--elf", ELF], ["monitor", "info", "rtt"],
                     ["batch", "read", "0x20000000", "+", "write", "0x20000004", "1"]):
            with self.subTest(args):
                rc, out, log = self.gdbs(*args)
                self.assertEqual((rc, log), (0, ["WATCH"]), out)

    def test_control_commands_halt(self):
        for args in (["regs"], ["reset"], ["monitor", "fault"], ["batch", "read", "0x20000000", "+", "regs"],
                     ["batch", "reset", "--halt", "+", "regs"]):
            with self.subTest(args):
                rc, out, log = self.gdbs(*args)
                self.assertEqual((rc, log), (0, ["HALT"]), out)

    def test_status_shows_control_free(self):
        rc, out, _ = self.gdbs("status")
        self.assertIn("GDB 控制连接空闲", out)
        self.assertIn("mon: info", out)

    def test_regs(self):
        rc, out, _ = self.gdbs("regs", "--elf", ELF)
        self.assertIn("pc        0x08001234", out)
        self.assertIn("异常 3 HardFault", out)

    def test_refused_without_connecting(self):
        for args in (["halt"], ["resume"], ["reset", "--halt"], ["flash", ELF, "--no-reset"],
                     ["batch", "halt", "+", "resume"]):
            with self.subTest(args):
                rc, out, log = self.gdbs(*args)
                self.assertEqual((rc, log), (1, []), out)

    def test_write_value(self):
        self.gdbs("write", "0x20000010", "0x11223344")
        self.assertEqual(self.dev.read(0x20000010, 4), bytes.fromhex("44332211"))

    def test_flash_and_verify(self):
        rc, out, log = self.gdbs("flash", ELF)
        self.assertEqual(rc, 0, out)
        self.assertIn("FLASH OK", out)
        for addr, data in load_image(ELF):
            self.assertEqual(self.dev.read(addr, len(data)), data)
        self.assertEqual(self.dev.read(0x08000300, 4), b"\xff" * 4)  # 节之间的空隙没写
        rc, out, log = self.gdbs("verify", ELF)
        self.assertEqual((rc, log), (0, ["WATCH"]), out)
        self.assertIn("MATCH", out)
        self.dev.mem[0x08000010] ^= 0xFF
        rc, out, _ = self.gdbs("verify", ELF)
        self.assertEqual(rc, 1)
        self.assertIn("DIFFERENT", out)

    def test_flash_across_sector_sizes(self):
        # STM32F4 那样前面是小扇区、后面是大扇区：调试器按扇区大小报几段 memory-map
        self.dev.regions = [(0x08000000, 0x200, 0x100), (0x08000200, 0xFE00, 0x400)]
        image = os.path.join(self.tmp(), "fw.bin")
        with open(image, "wb") as f:
            f.write(bytes(range(256)) * 8)  # 0x08000000-0x08000800，跨两段
        rc, out, _ = self.gdbs("flash", image, "--addr", "0x08000000")
        self.assertEqual(rc, 0, out)
        self.assertEqual([x for x in self.dev.flashing if x[0] == "erase"], [("erase", 0x08000000, 0xA00)])
        self.assertEqual(self.dev.read(0x08000000, 0x800), bytes(range(256)) * 8)
        rc, out, _ = self.gdbs("flash", image, "--addr", "0x080FFF00")
        self.assertEqual(rc, 1)
        self.assertIn("不在 Flash 范围内", out)

    def test_flash_keep(self):
        rc, out, log = self.gdbs("flash", ELF, "--keep", "0x08000000-0x08000100")
        self.assertEqual((rc, log), (3, []), out)

    def test_flash_keep_same_sector(self):
        # 镜像 0x08000000-0x080000A0、0x08000400-0x08000414，扇区 1 KB：0x200 不在镜像里，但在要擦的扇区里
        rc, out, _ = self.gdbs("flash", ELF, "--keep", "0x08000200-0x08000300")
        self.assertEqual(rc, 3, out)
        self.assertIn("同一个扇区", out)
        self.assertEqual(self.dev.flashing, [])
        rc, out, _ = self.gdbs("flash", ELF, "--keep", "0x08000800-0x08001000")  # 别的扇区：照烧
        self.assertEqual(rc, 0, out)

    def test_flash_stamp(self):
        self.dev.mem.update({0x08000400 + i: v for i, v in enumerate(b"\x01\x02\x03\x04")})  # 别的产品
        rc, out, _ = self.gdbs("flash", ELF, "--stamp", "0x08000400")
        self.assertEqual(rc, 5, out)
        rc, out, _ = self.gdbs("flash", ELF, "--stamp", "0x08000400", "--force")
        self.assertEqual(rc, 0, out)


class WithIde(Net):
    mode = "ide"

    def test_read_only_allowed(self):
        rc, out, log = self.gdbs("status")
        self.assertEqual((rc, log), (0, []), out)  # 没有接管
        self.assertIn("被别人(多半是 IDE)占着", out)

    def test_control_refused(self):
        for args in (["reset"], ["monitor", "fault"], ["flash", ELF]):
            with self.subTest(args):
                rc, out, log = self.gdbs(*args)
                self.assertEqual((rc, log), (6, []), out)

    def test_takeover(self):
        rc, out, log = self.gdbs("reset", "--takeover")
        self.assertEqual((rc, log), (0, ["TAKEOVER"]), out)


class OldFirmware(Net):
    mode = "old"

    def test_read_falls_back(self):
        rc, out, log = self.gdbs("read", "0x20000000")
        self.assertEqual((rc, log), (0, ["HALT"]), out)
        self.assertIn("固件不支持不停核读取", out)


class Dump(unittest.TestCase):
    """dump rtt|uart：/api/rtt、/api/uart 的正文是输出，后面跟着终端切换表(串口是空闲间隔表)、
    收到时间表和发送记录，只打印输出"""

    def serve(self, path, text, entries):
        sent = struct.pack("<5I", 1, 2, 30, 0, 3) + b"abc"

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                body = text + b"\xff\xfe" * 4 * entries + b"\x01" * 8 * 2 + sent
                self.send_response(200)
                self.send_header("X-Rtt-Terminals" if path == "/api/rtt" else "X-Uart-Gaps", str(entries))
                self.send_header("X-Log-Times", "2")
                self.send_header("X-Log-Sent", str(len(sent)))
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        srv = http.server.HTTPServer(("127.0.0.1", 0), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        return srv.server_address[1]

    def test_dump(self):
        for which, entries in (("rtt", 2), ("uart", 1), ("rtt", 0)):
            port = self.serve("/api/" + which, b"hello\nworld\n", entries)
            rc, out = run("gdbs.py", "--host", "127.0.0.1", "dump", which, env=script_env(GDBS_HTTP_PORT=port))
            self.assertEqual((rc, out), (0, "hello\nworld\n"), which)


class Ping(unittest.TestCase):
    def test_ping(self):
        srv = http.server.HTTPServer(("127.0.0.1", 0), http.server.BaseHTTPRequestHandler)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        try:
            rc, out = run("gdbs.py", "--host", "localhost", "ping",
                          env=script_env(GDBS_HTTP_PORT=srv.server_address[1]))
            self.assertEqual(rc, 0, out)
            self.assertIn("127.0.0.1", out)
        finally:
            srv.shutdown()
            srv.server_close()

    def test_ping_unreachable(self):
        rc, out = run("gdbs.py", "--host", "127.0.0.1", "ping", env=script_env(GDBS_HTTP_PORT=1))
        self.assertEqual(rc, 2, out)


if __name__ == "__main__":
    unittest.main()
