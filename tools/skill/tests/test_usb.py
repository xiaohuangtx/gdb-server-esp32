"""USB 方式(gdbs.py 连假的 OpenOCD Tcl 端口)：
- regs 停核读完恢复运行；halt / resume 状态保持；batch
- 烧录交给 OpenOCD 的是检查过的数据(临时 hex)，不是原始 elf；保护范围拒绝时不烧
- usb-server --stop；被 SIGTERM 停掉时带走 OpenOCD(POSIX)"""
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest

from support import FIXTURES, FakeOcd, SCRIPTS, load_image, run, script_env, wait_for
from test_elf import ihex_map, seg_map

ELF = os.path.join(FIXTURES, "d5_O2.elf")


class Usb(unittest.TestCase):
    def setUp(self):
        self.ocd = FakeOcd()

    def tearDown(self):
        self.ocd.close()

    def gdbs(self, *args):
        return run("gdbs.py", "--usb", *args, env=script_env(GDBS_OCD_TCL_PORT=self.ocd.port))

    def test_regs_resumes(self):
        rc, out = self.gdbs("regs")
        self.assertEqual(rc, 0, out)
        self.assertIn("线程模式", out)
        self.assertNotIn("basepri", out)                  # M0 没有：读不到的不列
        self.assertEqual(self.ocd.state, "running")       # 原来在运行：读完恢复

    def test_halt_resume(self):
        self.gdbs("halt")
        self.assertEqual(self.ocd.state, "halted")
        rc, out = self.gdbs("regs")
        self.assertIn("目标停着", out)
        self.assertEqual(self.ocd.state, "halted")        # 原来停着：读完还停着
        self.gdbs("resume")
        self.assertEqual(self.ocd.state, "running")

    def test_batch(self):
        rc, out = self.gdbs("batch", "halt", "+", "regs", "+", "resume")
        self.assertEqual(rc, 0, out)
        self.assertEqual(self.ocd.state, "running")

    def test_flash_programs_checked_image(self):
        rc, out = self.gdbs("flash", ELF)
        self.assertEqual(rc, 0, out)
        self.assertIsNotNone(self.ocd.programmed, "没有调用 program")
        self.assertEqual(ihex_map(self.ocd.programmed), seg_map(load_image(ELF)))
        self.assertNotIn(0x08000300, ihex_map(self.ocd.programmed))  # 空隙不写

    def test_flash_keep(self):
        rc, out = self.gdbs("flash", ELF, "--keep", "0x08000000-0x08000100")
        self.assertEqual(rc, 3, out)
        self.assertIsNone(self.ocd.programmed)

    def test_flash_keep_same_sector(self):
        rc, out = self.gdbs("flash", ELF, "--keep", "0x08000200-0x08000300")  # 镜像外，但和镜像同一个 1 KB 扇区
        self.assertEqual(rc, 3, out)
        self.assertIsNone(self.ocd.programmed)
        rc, out = self.gdbs("flash", ELF, "--keep", "0x08000800-0x08001000")
        self.assertEqual(rc, 0, out)
        self.assertIsNotNone(self.ocd.programmed)

    def test_monitor_is_openocd(self):
        self.gdbs("monitor", "reset halt")
        self.assertEqual(self.ocd.state, "halted")

    def test_stop(self):
        rc, out = self.gdbs("usb-server", "--stop")
        self.assertIn("已停止", out)
        self.assertTrue(wait_for(lambda: self.ocd.shutdown))

    def test_stop_not_running(self):
        self.ocd.close()
        rc, out = run("gdbs.py", "--usb", "usb-server", "--stop", env=script_env(GDBS_OCD_TCL_PORT=self.ocd.port))
        self.assertIn("没在运行", out)


@unittest.skipIf(os.name == "nt", "要 shell 脚本")
class UsbServerVersion(unittest.TestCase):
    def run_with(self, version):
        with tempfile.TemporaryDirectory() as d:
            fake = os.path.join(d, "openocd")
            with open(fake, "w") as f:  # 假的 openocd：只答 --version，真启动时立即退出
                f.write("#!/bin/sh\n[ \"$1\" = --version ] && { echo 'Open On-Chip Debugger %s' >&2; exit 0; }\n"
                        "echo started; for a in \"$@\"; do echo \"arg: $a\"; done; exit 3\n" % version)
            os.chmod(fake, 0o755)
            env = script_env(PATH=d + os.pathsep + os.environ.get("PATH", ""), GDBS_OCD_TCL_PORT=1)
            p = subprocess.run([sys.executable, "-I", os.path.join(SCRIPTS, "gdbs.py"), "--usb", "usb-server",
                                "--target", "x.cfg"], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               timeout=30)
            return p.returncode, p.stdout.decode("utf-8", "replace")

    def test_old_refused(self):
        rc, out = self.run_with("0.11.0")
        self.assertNotEqual(rc, 0, out)
        self.assertIn("0.11.0 太旧", out)
        self.assertNotIn("started", out)

    def test_new_and_dev_accepted(self):
        for version in ("0.12.0", "0.11.0+dev-00123-gabcdef", "xPack Open On-Chip Debugger 0.12.0+dev"):
            rc, out = self.run_with(version)
            self.assertIn("started", out, version)

    def test_port_commands_fall_back(self):
        # 0.12.0 正式版没有 "gdb port"，只有 gdb_port：每个端口都要能退回旧名字
        rc, out = self.run_with("0.12.0")
        args = [line[5:] for line in out.splitlines() if line.startswith("arg: ")]
        for name, value in (("gdb", "3333"), ("tcl", "1"), ("telnet", "disabled")):
            self.assertIn("if {[catch {%s port %s}]} {%s_port %s}" % (name, value, name, value), args)


@unittest.skipIf(os.name == "nt", "要 POSIX 信号和 shell 脚本")
class UsbServerCleanup(unittest.TestCase):
    def test_sigterm_takes_openocd_along(self):
        with tempfile.TemporaryDirectory() as d:
            pidfile = os.path.join(d, "openocd.pid")
            fake = os.path.join(d, "openocd")
            with open(fake, "w") as f:  # 假的 openocd：记下自己的 pid，一直睡
                f.write("#!/bin/sh\n[ \"$1\" = --version ] && { echo 'Open On-Chip Debugger 0.12.0' >&2; exit 0; }\n"
                        "echo $$ > '%s'\nexec sleep 300\n" % pidfile)
            os.chmod(fake, 0o755)
            env = script_env(PATH=d + os.pathsep + os.environ.get("PATH", ""), GDBS_OCD_TCL_PORT=1)
            p = subprocess.Popen([sys.executable, "-I", os.path.join(SCRIPTS, "gdbs.py"), "--usb", "usb-server",
                                  "--target", "x.cfg"], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                def pid_written():
                    if not os.path.exists(pidfile):
                        return None
                    with open(pidfile) as f:
                        return f.read().strip()
                self.assertTrue(wait_for(pid_written))
                pid = int(pid_written())
                p.send_signal(signal.SIGTERM)
                p.wait(10)

                def gone():
                    try:
                        os.kill(pid, 0)
                        return False
                    except ProcessLookupError:
                        return True
                self.assertTrue(wait_for(gone), "OpenOCD 被留下来了")
            finally:
                if p.poll() is None:
                    p.kill()
                time.sleep(0.1)


if __name__ == "__main__":
    unittest.main()
