"""串口：POSIX 用伪终端实测(读、写、超时、rtt_tool.py --serial 收发、拔掉后等待)；
Windows 的代码用模拟的 kernel32 和注册表跑一遍(任何平台都能跑)"""
import ctypes
import os
import select
import shutil
import sys
import tempfile
import threading
import time
import types
import unittest
from unittest import mock

from support import mcu_common, run, start, wait_for


class FakeTarget:
    """伪终端的主端当目标串口：回显收到的行("uart-echo: ...")，每 0.2 s 发一行 hb"""

    def __init__(self):
        import tty
        self.master, slave = os.openpty()
        tty.setraw(slave)  # 不然伪终端自己会把收到的再回显回来
        self.name = os.ttyname(slave)
        self.slave = slave
        self.stop = threading.Event()
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        buf, last = b"", 0.0
        try:
            while not self.stop.is_set():
                if time.time() - last > 0.2:
                    os.write(self.master, b"hb\n")
                    last = time.time()
                if select.select([self.master], [], [], 0.05)[0]:
                    buf += os.read(self.master, 1024)
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        os.write(self.master, b"uart-echo: " + line.strip() + b"\n")
        except (OSError, ValueError):  # close() 关掉了伪终端(模拟拔掉)
            return

    def close(self):
        self.stop.set()
        for fd in (self.master, self.slave):
            try:
                os.close(fd)
            except OSError:
                pass


@unittest.skipUnless(hasattr(os, "openpty") and os.name != "nt", "要 POSIX 伪终端")
class PosixSerial(unittest.TestCase):
    def setUp(self):
        self.target = FakeTarget()

    def tearDown(self):
        self.target.close()

    def test_read_write_timeout(self):
        s = mcu_common.Serial(self.target.name, 115200)
        try:
            self.assertTrue(wait_for(lambda: b"hb" in s.read(0.3)))
            s.write(b"AT\n")
            got = b""
            for _ in range(20):
                got += s.read(0.1)
                if b"uart-echo: AT" in got:
                    break
            self.assertIn(b"uart-echo: AT", got)
        finally:
            s.close()

    def test_collector_and_send(self):
        d = tempfile.mkdtemp()
        p = start("rtt_tool.py", "--serial", self.target.name, "--dir", d)
        try:
            self.assertTrue(wait_for(lambda: "已连接" in run("rtt_cmd.py", "--dir", d, "--status")[1], timeout=10))
            rc, out = run("rtt_cmd.py", "--dir", d, "--uart", "AT+X", "-w", r"uart-echo: AT\+X", "-t", "5", "-x", "hb")
            self.assertEqual(rc, 0, out)
            self.assertIn("[UART] uart-echo: AT+X", out)
            self.target.close()  # 拔掉

            def waiting():
                with open(os.path.join(d, "run.log"), encoding="utf-8") as f:
                    return "等待串口" in f.read()
            self.assertTrue(wait_for(waiting, timeout=10))
            rc, out = run("rtt_cmd.py", "--dir", d, "--stop", "--all")
            self.assertIn("已停止", out)
            self.assertEqual(p.wait(5), 0)
        finally:
            if p.poll() is None:
                p.kill()
            shutil.rmtree(d, ignore_errors=True)

    def test_send_uart_usb(self):
        rc, out = run("gdbs.py", "--usb", "send", "uart", "PING", "--serial", self.target.name, "-t", "0.8")
        self.assertEqual(rc, 0, out)
        self.assertIn("uart-echo: PING", out)


class WindowsSerial(unittest.TestCase):
    """在任何平台上用模拟的 kernel32 跑 Windows 分支：结构体大小、调用顺序、参数"""

    def test_win32_calls(self):
        calls = []

        class Fn:
            def __init__(self, name):
                self.name, self.argtypes, self.restype = name, None, None

            def __call__(self, *args):
                calls.append(self.name)
                u32 = ctypes.POINTER(ctypes.c_uint32)
                if self.name == "CreateFileW":
                    self.test.assertEqual(args[0], "\\\\.\\COM7")
                    return 0x1234
                if self.name == "GetCommState":
                    self.test.assertEqual(ctypes.cast(args[1], u32)[0], 28)  # DCBlength
                if self.name == "SetCommState":
                    dcb = ctypes.cast(args[1], u32)
                    self.test.assertEqual((dcb[0], dcb[1], dcb[2]), (28, 921600, 0x1011))  # fBinary + DTR/RTS
                if self.name == "SetCommTimeouts":
                    t = ctypes.cast(args[1], u32)
                    self.test.assertEqual([t[i] for i in range(5)], [0xFFFFFFFF, 0xFFFFFFFF, 100, 0, 2000])
                if self.name == "ReadFile":
                    ctypes.memmove(args[1], b"hi", 2)
                    ctypes.cast(args[3], u32)[0] = 2
                if self.name == "WriteFile":
                    ctypes.cast(args[3], u32)[0] = args[2]
                return 1

        test = self

        class K32:
            def __getattr__(self, name):
                f = Fn(name)
                f.test = test
                setattr(self, name, f)
                return f
        with mock.patch.object(ctypes, "WinDLL", lambda *a, **k: K32(), create=True), \
                mock.patch.object(ctypes, "get_last_error", lambda: 0, create=True), \
                mock.patch.object(mcu_common.os, "name", "nt"):
            s = mcu_common.Serial("COM7", 921600)
            self.assertEqual(s.read(0.1), b"hi")
            s.write(b"AT\r\n")
            s.close()
        self.assertEqual(calls, ["CreateFileW", "GetCommState", "SetCommState", "SetCommTimeouts", "ReadFile",
                                 "WriteFile", "CloseHandle"])

    def test_registry_lookup(self):
        """注册表：SERIALCOMM 里的串口 + Enum\\USB 下按 VID/PID 反查，选中调试器的 COM7"""
        enum = r"SYSTEM\CurrentControlSet\Enum\USB"
        reg = {
            r"HARDWARE\DEVICEMAP\SERIALCOMM": {"values": [("\\Device\\USBSER000", "COM7"),
                                                          ("\\Device\\Serial0", "COM1"),
                                                          ("\\Device\\USBSER001", "COM9")]},
            enum: {"keys": ["VID_303A&PID_4010&MI_02", "VID_1A86&PID_7523", "ROOT_HUB30"]},
            enum + r"\VID_303A&PID_4010&MI_02": {"keys": ["7&1a2b&0&0002"]},
            enum + r"\VID_303A&PID_4010&MI_02\7&1a2b&0&0002\Device Parameters": {"PortName": "COM7"},
            enum + r"\VID_1A86&PID_7523": {"keys": ["5&abc"]},
            enum + r"\VID_1A86&PID_7523\5&abc\Device Parameters": {"PortName": "COM9"},
            enum + r"\ROOT_HUB30": {"keys": []},
        }
        w = types.ModuleType("winreg")
        w.HKEY_LOCAL_MACHINE = ""

        def open_key(k, sub):
            path = k + "\\" + sub if k else sub
            if path not in reg:
                raise OSError(path)
            return path

        def nth(seq, i):
            if i >= len(seq):
                raise OSError
            return seq[i]
        w.OpenKey = open_key
        w.EnumValue = lambda k, i: nth(reg[k].get("values", []), i) + (1,)
        w.EnumKey = lambda k, i: nth(reg[k].get("keys", []), i)
        w.QueryValueEx = lambda k, n: (reg[k][n], 1) if n in reg[k] else (_ for _ in ()).throw(OSError())
        env = {k: v for k, v in os.environ.items() if k != "GDBS_USB_VIDPID"}
        with mock.patch.dict(sys.modules, {"winreg": w}), mock.patch.object(mcu_common.os, "name", "nt"), \
                mock.patch.dict(os.environ, env, clear=True):
            ports = mcu_common.list_serial_ports()
            self.assertEqual(ports, [("COM1", None, None), ("COM7", 0x303A, 0x4010), ("COM9", 0x1A86, 0x7523)])
            self.assertEqual(mcu_common.find_serial(), "COM7")


if __name__ == "__main__":
    unittest.main()
