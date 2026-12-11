"""RTT / 串口采集(rtt_tool.py 连假的 RTT 端口，rtt_cmd.py / rtt_check.py 经控制端口操作)：
收发、十六进制、超时退出码、断线重连、停止、拒绝重复启动、残留控制文件、RTT 和串口合并、按包记录"""
import json
import os
import re
import shutil
import signal
import tempfile
import time
import unittest

from support import FakeRtt, close_socket, run, start, wait_for


class Collector(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.rtt = FakeRtt()
        self.procs = []

    def tearDown(self):
        run("rtt_cmd.py", "--dir", self.dir, "--stop", "--all")
        for p in self.procs:
            if p.poll() is None:
                p.kill()
            p.wait(5)
        self.rtt.close()
        shutil.rmtree(self.dir, ignore_errors=True)

    def collector(self, *args, port=None):
        p = start("rtt_tool.py", "--host", "127.0.0.1", "--port", port or self.rtt.port, "--dir", self.dir, *args)
        self.procs.append(p)
        ctl = os.path.join(self.dir, ("uart" if "--uart" in args else "rtt") + ".ctl")

        def ready():  # 控制文件是这个进程写的(可能有上一个进程留下的)，并且连上了
            try:
                with open(ctl) as f:
                    if json.load(f)["pid"] != p.pid:
                        return False
            except (OSError, ValueError):
                return False
            status = run("rtt_cmd.py", "--dir", self.dir, "--status")[1]
            return re.search(r"(?m)^%s .*已连接" % os.path.basename(ctl)[:-4], status) is not None
        self.assertTrue(wait_for(ready, timeout=10), "采集没有启动")
        return p

    def cmd(self, *args):
        return run("rtt_cmd.py", "--dir", self.dir, *args)

    def log(self):
        try:
            with open(os.path.join(self.dir, "run.log"), encoding="utf-8") as f:
                return f.read()
        except OSError:
            return ""

    def test_send_and_wait(self):
        self.collector()
        rc, out = self.cmd("状态 中文", "-w", "echo: 状态", "-t", "5", "-x", "tick")
        self.assertEqual(rc, 0, out)
        self.assertRegex(out, r"(?m)^\d\d:\d\d:\d\d\.\d{3} echo: 状态 中文$")   # 毫秒时间戳
        self.assertIn("### sent '状态 中文\\n'", out)
        self.assertNotIn("tick", out)

    def test_wait_ignores_sent_echo(self):
        # 日志里自己记的 "### sent 'abc\n'" 不算应答：目标只回 "echo: abc"，等 "sent 'abc" 要超时
        self.collector()
        rc, out = self.cmd("abc", "-w", "sent 'abc", "-t", "1")
        self.assertEqual(rc, 1, out)
        self.assertIn("### sent 'abc\\n'", out)

    def test_hex(self):
        self.collector()
        rc, out = self.cmd("hex:41 42 0a", "-w", "echo: AB", "-t", "5", "-x", "tick")
        self.assertEqual(rc, 0, out)

    def test_wait_only_and_timeout(self):
        self.collector()
        self.assertEqual(self.cmd("-w", "tick", "-t", "5", "-q", "0")[0], 0)
        rc, out = self.cmd("-w", "NEVER", "-t", "1")
        self.assertEqual(rc, 1)
        self.assertIn("!!! TIMEOUT", out)

    def test_duplicate_refused(self):
        self.collector()
        rc, out = run("rtt_tool.py", "--host", "127.0.0.1", "--port", self.rtt.port, "--dir", self.dir)
        self.assertEqual(rc, 1)
        self.assertIn("已经有一个", out)

    def test_reconnect(self):
        self.collector()
        port = self.rtt.port
        self.rtt.close()
        if getattr(self.rtt, "current", None):
            close_socket(self.rtt.current)
        self.assertTrue(wait_for(lambda: "### disconnected" in self.log()))
        rc, out = self.cmd("x", "-t", "0")
        self.assertEqual(rc, 1)
        self.assertIn("没连上", out)
        # 同一个端口上重新起服务端
        for _ in range(50):
            try:
                self.rtt = FakeRtt(port)
                break
            except OSError:
                time.sleep(0.1)
        else:
            self.skipTest("原端口被占了，没法重开")
        self.assertTrue(wait_for(lambda: "### reconnected" in self.log(), timeout=10))
        rc, out = self.cmd("again", "-w", "echo: again", "-t", "5", "-x", "tick")
        self.assertEqual(rc, 0, out)

    def test_stop(self):
        p = self.collector()
        rc, out = self.cmd("--status")
        self.assertIn("已连接", out)
        rc, out = self.cmd("--stop")
        self.assertIn("已停止(pid %d)" % p.pid, out)
        self.assertEqual(p.wait(5), 0)
        self.assertFalse(os.path.exists(os.path.join(self.dir, "rtt.ctl")))
        self.assertIn("### stopped (rtt_cmd.py --stop)", self.log().strip().splitlines()[-1])
        rc, out = run("rtt_check.py", "--dir", self.dir)
        self.assertIn("collector stopped", out)
        rc, out = self.cmd("x")
        self.assertEqual(rc, 1)
        self.assertIn("没在运行", out)

    def test_killed_leaves_stale_ctl(self):
        p = self.collector()
        p.kill()            # 不走正常退出：控制文件留下来
        p.wait(5)
        rc, out = self.cmd("x")
        self.assertIn("上次没有正常退出", out)
        self.collector()    # 不妨碍重新启动
        rc, out = self.cmd("y", "-w", "echo: y", "-t", "5", "-x", "tick")
        self.assertEqual(rc, 0, out)

    @unittest.skipIf(os.name == "nt", "Windows 上没有 SIGTERM 投递")
    def test_sigterm(self):
        p = self.collector()
        p.send_signal(signal.SIGTERM)
        p.wait(5)
        self.assertRegex(self.log().strip().splitlines()[-1], r"### stopped \(signal \d+\)")

    def test_rtt_and_uart_merged(self):
        uart = FakeRtt()
        try:
            self.collector()
            self.collector("--uart", "--hex", port=uart.port)
            rc, out = self.cmd("--status")
            self.assertTrue(re.search(r"(?m)^rtt ", out) and re.search(r"(?m)^uart ", out), out)
            self.assertEqual(self.cmd("--uart", "hex:61 62 0a", "-w", r"\[UART\] .*65 63 68 6f", "-t", "5")[0], 0)
            log = self.log()
            self.assertRegex(log, r"(?m)^[\d:.]+ \[ +\d+\] tick$")        # RTT 行没有前缀
            self.assertRegex(log, r"(?m)^[\d:.]+ \[UART\] ([0-9a-f]{2} )+")  # 串口按包十六进制
            self.cmd("--stop", "--all")
            self.assertEqual(self.cmd("--status")[1].strip(), "没有在运行的采集(%s)" % self.dir)
        finally:
            uart.close()

    def test_check(self):
        self.collector()
        self.assertTrue(wait_for(lambda: self.log().count("tick") >= 3))
        rc, out = run("rtt_check.py", "--dir", self.dir, "--stale", "15",
                      "--ts-regex", r"\[\s*(\d+)\] tick", "--max-gap", "1000")
        self.assertEqual(rc, 0, out)
        self.assertIn("no gaps", out)


if __name__ == "__main__":
    unittest.main()
