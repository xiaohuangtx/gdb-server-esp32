"""测试的公共部分：脚本路径、跑脚本的辅助函数，和在测试进程里用线程跑的假服务端
(调试器的 GDB 端口、OpenOCD 的 Tcl 端口、RTT/串口透传端口)。只用标准库，Windows / Linux / macOS 都能跑。"""
import json
import os
import re
import socket
import struct
import subprocess
import sys
import threading
import time

TESTS = os.path.dirname(os.path.abspath(__file__))
SCRIPTS = os.path.join(os.path.dirname(TESTS), "scripts")
FIXTURES = os.path.join(TESTS, "fixtures")
sys.path.insert(0, SCRIPTS)

import gdbs  # noqa: E402
import mcu_common  # noqa: E402,F401  (给测试用)


def script_env(**extra):
    """跑脚本用的环境：去掉会影响结果的 GDBS_* 变量，再加上测试要的"""
    env = {k: v for k, v in os.environ.items() if not k.startswith("GDBS_")}
    env["PYTHONIOENCODING"] = "utf-8"
    env.update({k: str(v) for k, v in extra.items()})
    return env


def run(script, *args, env=None, timeout=30):
    """-> (退出码, stdout+stderr)"""
    p = subprocess.run([sys.executable, "-I", os.path.join(SCRIPTS, script)] + [str(a) for a in args],
                       capture_output=True, env=env or script_env(), timeout=timeout)
    return p.returncode, (p.stdout + p.stderr).decode("utf-8", "replace")


def start(script, *args, env=None):
    """后台跑脚本 -> Popen"""
    return subprocess.Popen([sys.executable, "-I", os.path.join(SCRIPTS, script)] + [str(a) for a in args],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env or script_env())


def wait_for(cond, timeout=5.0, step=0.05):
    end = time.time() + timeout
    while time.time() < end:
        if cond():
            return True
        time.sleep(step)
    return cond()


def close_socket(s):
    """真正关掉 socket：Linux 上另一个线程阻塞在 accept()/recv() 时只 close() 关不掉
    (监听的端口还能连上，连接也不会断)，要先 shutdown() 唤醒它；macOS 上对监听 socket
    shutdown 会报错，忽略"""
    try:
        s.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass
    s.close()


class TcpServer:
    """127.0.0.1 上系统分配的端口；每个连接一个线程跑 handle(conn)"""

    def __init__(self, port=0):
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", port))
        self.sock.listen(8)
        self.port = self.sock.getsockname()[1]
        self.log = []
        self.closed = False
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while not self.closed:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(conn,), daemon=True).start()

    def _serve(self, conn):
        try:
            self.handle(conn)
        except OSError:
            pass
        finally:
            conn.close()

    def close(self):
        self.closed = True
        close_socket(self.sock)


class FakeGdb(TcpServer):
    """调试器的 GDB 端口。mode：
      new  新固件、没人控制：第一个包决定，qSupported 带 gdbs-watch+ 就是监视连接(不停核)，否则停核成为控制连接
      ide  新固件、IDE 持有控制：都是监视连接，控制类包算接管
      old  旧固件、没人控制：连上就停核(不认 gdbs-watch+)
    self.log 按连接记 HALT / WATCH / TAKEOVER；内存是个 dict，Flash 0x08000000+64K 初始 0xFF，支持 vFlash 烧录和 qCRC；
    self.unmapped 里的 [lo, hi) 读了回 E01(不存在的地址)"""

    REGS = [0x10 + i for i in range(13)] + [0x20001F00, 0xFFFFFFF9, 0x08001234, 0x01000003, 0x20001F00, 0, 0, 0, 0, 0]
    FLASH = (0x08000000, 0x10000, 0x400)

    def __init__(self, mode="new"):
        self.mode = mode
        self.mem = {}
        self.flashing = []
        self.unmapped = []
        self.regions = None  # [(start, length, blocksize)]：像调试器那样按扇区大小分几段，默认整块一段
        super().__init__()

    def read(self, addr, n):
        lo, size, _ = self.FLASH
        return bytes(self.mem.get(a, 0xFF if lo <= a < lo + size else 0) for a in range(addr, addr + n))

    def handle(self, c):
        buf, ack = b"", True
        role = {"old": "primary", "ide": "watcher"}.get(self.mode)
        if role == "primary":
            self.log.append("HALT")

        def send(body):
            body = body.encode() if isinstance(body, str) else body
            c.sendall(b"$" + body + b"#%02x" % (sum(body) & 0xFF))
        while True:
            d = c.recv(65536)
            if not d:
                return
            buf += d
            while b"$" in buf and b"#" in buf[buf.index(b"$"):] and len(buf) >= buf.index(b"#", buf.index(b"$")) + 3:
                i = buf.index(b"$")
                j = buf.index(b"#", i)
                raw, buf = buf[i + 1:j], buf[j + 3:]
                p = re.sub(rb"}(.)", lambda m: bytes([m.group(1)[0] ^ 0x20]), raw, flags=re.S)
                if ack:
                    c.sendall(b"+")
                text = p.decode("latin-1")
                if role is None:
                    role = "watch" if text.startswith("qSupported") and "gdbs-watch+" in text else "primary"
                    self.log.append("WATCH" if role == "watch" else "HALT")
                control = (text[:1] != "" and text[0] in "cCsSZzGPR") or text.startswith(("vFlash", "vCont;")) or (
                    text.startswith("qRcmd,") and (self.mode == "old" or bytes.fromhex(text[6:]).decode()
                                                   not in ("info", "rtt", "help", "speed")))
                if control and role in ("watch", "watcher"):
                    role = "primary"
                    self.log.append("TAKEOVER")
                if text.startswith("qSupported"):
                    f = "PacketSize=1000;QStartNoAckMode+;qXfer:memory-map:read+"
                    if self.mode != "old" and "gdbs-watch+" in text:
                        f += ";gdbs-watch+;gdbs-control=%d" % (self.mode == "ide")
                    send(f)
                elif text == "QStartNoAckMode":
                    send("OK")
                    ack = False
                elif text == "?":
                    send("T05" if role == "primary" else "S05")
                elif text == "g":
                    send("".join(struct.pack("<I", v).hex() for v in self.REGS))
                elif text.startswith("qRcmd,"):
                    cmd = bytes.fromhex(text[6:]).decode()
                    self.log.append("monitor " + cmd)
                    send("O" + ("mon: %s\n" % cmd).encode().hex())
                    send("OK")
                elif text.startswith("qXfer:memory-map:read::"):
                    send("l<memory-map>%s</memory-map>" % "".join(
                        '<memory type="flash" start="0x%x" length="0x%x">'
                        '<property name="blocksize">0x%x</property></memory>' % r
                        for r in (self.regions or [self.FLASH])))
                elif text.startswith("m"):
                    a, n = (int(x, 16) for x in text[1:].split(","))
                    if any(a < hi and a + n > lo for lo, hi in self.unmapped):
                        send("E01")
                    else:
                        send(self.read(a, n).hex())
                elif text.startswith("M"):
                    a, rest = text[1:].split(",", 1)
                    for k, v in enumerate(bytes.fromhex(rest.split(":")[1])):
                        self.mem[int(a, 16) + k] = v
                    send("OK")
                elif text.startswith("qCRC:"):
                    a, n = (int(x, 16) for x in text[5:].split(","))
                    send("C%08x" % gdbs.gdb_crc32(self.read(a, n)))
                elif text.startswith("vFlashErase:"):
                    a, n = (int(x, 16) for x in text[12:].split(","))
                    self.flashing.append(("erase", a, n))
                    for k in range(a, a + n):
                        self.mem.pop(k, None)
                    send("OK")
                elif p.startswith(b"vFlashWrite:"):
                    head, data = p[12:].split(b":", 1)
                    for k, v in enumerate(data):
                        self.mem[int(head, 16) + k] = v
                    send("OK")
                elif text == "vFlashDone":
                    send("OK")
                elif text == "D":
                    send("OK")
                else:
                    send("")


class FakeOcd(TcpServer):
    """OpenOCD 的 Tcl 端口(命令和应答都以 0x1a 结尾)。目标一开始在运行；M0：没有 basepri/faultmask；
    program 把交过来的 hex 内容存到 self.programmed"""

    REG = dict({"r%d" % i: i for i in range(13)}, pc=0x08001234, lr=0x08000F01, sp=0x20001F00,
               xPSR=0x21000000, msp=0x20001F00, psp=0, primask=0, control=0)

    def __init__(self):
        self.state = "running"
        self.programmed = None
        self.shutdown = False
        super().__init__()

    def run(self, cmd):
        if cmd == "[target current] curstate":
            return 0, self.state
        if cmd in ("halt", "reset halt"):
            self.state = "halted"
            return 0, ""
        if cmd in ("resume", "reset run"):
            self.state = "running"
            return 0, ""
        m = re.match(r"reg (\S+)$", cmd)
        if m:
            if self.state != "halted":
                return 1, "target not halted"
            return (0, "%s (/32): 0x%08x" % (m.group(1), self.REG[m.group(1)])) if m.group(1) in self.REG \
                else (1, "not found")
        m = re.match(r"read_memory (\S+) 32 (\d+)", cmd)
        if m:
            return 0, " ".join(["0x0"] * int(m.group(2)))
        m = re.match(r"flash info (\d+) sectors$", cmd)
        if m:  # 和 OpenOCD 0.12 的输出一样：一个 bank，64 x 1 KB(扇区偏移相对 bank 起始)
            if m.group(1) != "0":
                return 1, "flash bank '#%s' is out of bounds" % m.group(1)
            return 0, "#0 : stm32f1x at 0x08000000, size 0x00010000, buswidth 0, chipwidth 0\n" + "\n".join(
                "\t#%3d: 0x%08x (0x400 1kB) not protected" % (i, i * 0x400) for i in range(64)) + "\nSTM32F10x"
        m = re.match(r"program \{([^}]*)\}", cmd)
        if m:
            with open(m.group(1)) as f:
                self.programmed = f.read()
            return 0, ""
        return 0, ""

    def handle(self, c):
        buf = b""
        while True:
            d = c.recv(65536)
            if not d:
                return
            buf += d
            while b"\x1a" in buf:
                raw, buf = buf.split(b"\x1a", 1)
                m = re.search(r"catch \{(.*)\} _r\]", raw.decode())
                cmd = m.group(1) if m else raw.decode()
                self.log.append(cmd)
                if cmd == "shutdown":
                    self.shutdown = True
                    return
                rc, text = self.run(cmd)
                c.sendall(("%d|%s" % (rc, text)).encode() + b"\x1a")


class FakeRtt(TcpServer):
    """RTT / 串口透传端口：每 0.2 s 发一行 "[  毫秒] tick"，收到的行回 "echo: ..."。只服务最新的客户端"""

    def handle(self, c):
        self.current = c
        stop = threading.Event()

        def tick():
            n = 0
            while not stop.is_set():
                try:
                    c.sendall(b"[%6d] tick\n" % n)
                except OSError:
                    return
                n += 200
                stop.wait(0.2)
        threading.Thread(target=tick, daemon=True).start()
        buf = b""
        try:
            while True:
                d = c.recv(4096)
                if not d:
                    return
                buf += d
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    c.sendall(b"echo: " + line + b"\n")
        finally:
            stop.set()


def load_image(path):
    """gdbs.load_image，不打印提示"""
    import contextlib
    import io
    with contextlib.redirect_stdout(io.StringIO()):
        return gdbs.load_image(path)


def write_json(path, obj):
    with open(path, "w") as f:
        json.dump(obj, f)
