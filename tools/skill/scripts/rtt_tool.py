#!/usr/bin/env python3
"""RTT / 串口采集：连接调试器的 RTT 端口(19021)、串口透传端口(19022)或 USB 虚拟串口，逐行写日志
(带主机时间)；断线自动重连并写 `### disconnected` / `### reconnected` 标记；从 FIFO 读命令按行发给目标。

用法: rtt_tool.py <log> <fifo> [--host H] [--uart | --serial [DEV] [--baud N]] [--port P] [--tag T] [--hex [--gap S]]
  前台阻塞运行，请放到后台任务里。发命令：printf 'cmd\\n' > <fifo>，或用 rtt_cmd.py。
  --host   默认 $GDBS_HOST；GDBS_USB=1 时默认 127.0.0.1(gdbs.py usb-server 起的 OpenOCD RTT 服务)
  --uart   采串口透传(默认端口 $GDBS_UART_PORT 或 19022，行前缀 "[UART] ")；默认采 RTT($GDBS_RTT_PORT 或 19021)
  --serial 采 USB 虚拟串口(调试器接 USB 时，目标串口也出现在电脑上)，不给 DEV 自动找 /dev/cu.usbmodem*；
           --baud 设目标串口波特率(默认 115200，经 USB 设置但调试器不保存)。行前缀 "[UART] "
  --tag    行前缀，RTT 和串口写进同一个日志时用来区分
  --hex    二进制数据：线路空闲超过 --gap 秒(默认 0.05)算一包，每包一行十六进制。协议帧用它
  FIFO 里以 "hex:" 开头的行按十六进制发送(例如 hex:05 10)，否则按文本发送(带换行)
  RTT 虚拟终端(SEGGER_RTT_SetTerminal，数据里的 0xFF+终端号)：出现过终端切换后每行前面标 "N> "
  默认去掉 ANSI 颜色码(否则 `^...` 正则匹配不上)，--keep-ansi 保留
"""
import argparse
import os
import re
import selectors
import socket
import sys
import time

ap = argparse.ArgumentParser()
ap.add_argument("log")
ap.add_argument("fifo")
ap.add_argument("--host", default=os.environ.get("GDBS_HOST"))
ap.add_argument("--uart", action="store_true")
ap.add_argument("--serial", nargs="?", const="auto")
ap.add_argument("--baud", type=int, default=115200)
ap.add_argument("--port", type=int)
ap.add_argument("--tag")
ap.add_argument("--hex", action="store_true")
ap.add_argument("--gap", type=float, default=0.05)
ap.add_argument("--line-delay", type=float, default=0.05, help="发送的行之间的间隔秒数")
ap.add_argument("--keep-ansi", action="store_true")
a = ap.parse_args()
if a.serial:
    a.uart = True  # 串口数据：不解析 RTT 虚拟终端
elif not a.host:
    if os.environ.get("GDBS_USB") != "1":
        sys.exit("error: 没有调试器地址：设 GDBS_HOST 或加 --host(USB 方式设 GDBS_USB=1)")
    a.host = "127.0.0.1"
if a.port is None:
    a.port = int(os.environ.get("GDBS_UART_PORT", "19022") if a.uart else os.environ.get("GDBS_RTT_PORT", "19021"))
tag = (a.tag if a.tag is not None else ("[UART]" if a.uart else "")).strip()
tag = tag + " " if tag else ""

os.makedirs(os.path.dirname(os.path.abspath(a.log)), exist_ok=True)
if not os.path.exists(a.fifo):
    os.mkfifo(a.fifo)
fifo_fd = os.open(a.fifo, os.O_RDWR | os.O_NONBLOCK)  # O_RDWR：没有写者时也不会读到 EOF
log = open(a.log, "a", buffering=1, encoding="utf-8", errors="replace")
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
TERMINALS = b"0123456789ABCDEF"


def stamp():
    return time.strftime("%H:%M:%S")


def mark(msg):
    log.write("%s %s### %s\n" % (stamp(), tag, msg))


class Serial:
    """USB 虚拟串口，接口和非阻塞 socket 一样(fileno/recv/sendall/close)"""

    def __init__(self, dev):
        import termios
        self.fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        attr = termios.tcgetattr(self.fd)
        attr[0] = attr[1] = attr[3] = 0                              # 原始模式
        attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL       # 8N1
        attr[4] = attr[5] = getattr(termios, "B%d" % a.baud, a.baud)  # macOS 可以直接给数值
        termios.tcsetattr(self.fd, termios.TCSANOW, attr)

    def fileno(self):
        return self.fd

    def recv(self, n):
        return os.read(self.fd, n)

    def sendall(self, data):
        while data:
            try:
                data = data[os.write(self.fd, data):]
            except BlockingIOError:
                time.sleep(0.01)

    def close(self):
        os.close(self.fd)


def serial_device():
    if a.serial != "auto":
        return a.serial if os.path.exists(a.serial) else None
    import glob
    found = sorted(glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/ttyACM*"))
    if len(found) > 1:
        sys.exit("error: 找到多个 USB 串口(%s)：用 --serial 指定" % " ".join(found))
    return found[0] if found else None


def connect():
    """调试器每个端口只接受一个客户端，新连接会替换旧连接：别人(nc、另一个采集进程)连上来时我们被断开，
    马上重连又会把对方踢掉。连上后很快又被断开时退避，并在日志里说明。"""
    delay = 0.5
    while a.serial:
        dev = serial_device()
        try:
            if dev:
                return Serial(dev)
        except OSError:
            pass
        time.sleep(1)  # 拔掉了：等它回来
    while True:
        try:
            s = socket.create_connection((a.host, a.port), timeout=3)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
            # Wi-Fi 断了不会收到 FIN：靠 keepalive 发现(约 25 s)
            for opt, val in (("TCP_KEEPALIVE", 10), ("TCP_KEEPIDLE", 10), ("TCP_KEEPINTVL", 5), ("TCP_KEEPCNT", 3)):
                if hasattr(socket, opt):
                    try:
                        s.setsockopt(socket.IPPROTO_TCP, getattr(socket, opt), val)
                    except OSError:
                        pass
            s.setblocking(False)
            return s
        except OSError:
            time.sleep(delay)
            delay = min(delay * 2, 5)


class Text:
    """按换行拼行；RTT 时解析虚拟终端切换(0xFF + 终端号)"""

    def __init__(self):
        self.buf = b""
        self.term = 0
        self.terms_seen = False
        self.pending_ff = False

    def feed(self, data):
        if not a.uart:
            data = self.terminals(data)
        self.buf += data
        self.split()

    def split(self):
        while b"\n" in self.buf:
            line, self.buf = self.buf.split(b"\n", 1)
            self.emit(line)

    def terminals(self, data):
        out = bytearray()
        for b in data:
            if self.pending_ff:
                self.pending_ff = False
                if b in TERMINALS:
                    t = TERMINALS.index(b)
                    if t != self.term:
                        # 切换前的数据(含没有换行的半行)都算旧终端的
                        self.buf += bytes(out)
                        out = bytearray()
                        self.split()
                        self.flush()
                    self.term, self.terms_seen = t, True
                    continue
                out.append(0xFF)
            if b == 0xFF:
                self.pending_ff = True
                continue
            out.append(b)
        return bytes(out)

    def emit(self, line):
        text = line.decode("utf-8", "replace").rstrip("\r")
        if not a.keep_ansi:
            text = ANSI.sub("", text)
        text = text.rstrip()
        if text:
            pre = "%X> " % self.term if self.terms_seen else ""
            log.write("%s %s%s%s\n" % (stamp(), tag, pre, text))

    def flush(self):
        if self.buf:
            self.emit(self.buf)
            self.buf = b""

    def idle(self):
        pass


class Hex:
    """线路空闲超过 --gap 秒算一包，每包一行十六进制"""

    def __init__(self):
        self.buf = b""
        self.last = 0.0

    def feed(self, data):
        self.buf += data
        self.last = time.time()

    def idle(self):
        if self.buf and time.time() - self.last >= a.gap:
            self.flush()

    def flush(self):
        if self.buf:
            log.write("%s %s%s\n" % (stamp(), tag, " ".join("%02x" % b for b in self.buf)))
            self.buf = b""


def send_lines(sock, raw):
    for one in raw.splitlines():
        text = one.decode("utf-8", "replace")
        if text.startswith("hex:"):
            # 和管理后台一样：分隔符之间奇数个数字的那组前面补 0("5 10" = 05 10)
            groups = [g for g in re.split(r"[\s,:-]+", text[4:]) if g]
            try:
                payload = bytes.fromhex("".join("0" * (len(g) % 2) + g for g in groups))
            except ValueError:
                mark("bad hex %r, not sent" % text)
                continue
        else:
            payload = one + b"\n"
        try:
            sock.sendall(payload)
        except OSError:
            mark("send failed (disconnected) %r" % text)
            return
        mark("sent %r" % (text if text.startswith("hex:") else payload))
        time.sleep(a.line_delay)


rx = Hex() if a.hex else Text()
sock = connect()
mark("connected %s" % ("serial %s %d" % (serial_device(), a.baud) if a.serial else "%s:%d" % (a.host, a.port)))
sel = selectors.DefaultSelector()
sel.register(sock, selectors.EVENT_READ, "sock")
sel.register(fifo_fd, selectors.EVENT_READ, "fifo")
connected_at, quick_drops = time.time(), 0
while True:
    events = sel.select(timeout=min(a.gap, 0.2) if a.hex else 1.0)
    rx.idle()
    for key, _ in events:
        if key.data == "fifo":
            send_lines(sock, os.read(fifo_fd, 4096))
            continue
        try:
            data = sock.recv(4096)
        except BlockingIOError:
            continue
        except OSError:
            data = b""
        if data:
            rx.feed(data)
            continue
        sel.unregister(sock)
        sock.close()
        rx.flush()
        mark("disconnected")
        quick_drops = quick_drops + 1 if time.time() - connected_at < 5 and not a.serial else 0
        if quick_drops >= 3:
            mark("连上就被断开 %d 次：别的客户端在用这个端口(调试器只接受一个，新连接替换旧连接)，"
                 "或访问控制拒绝了本机(gdbs.py status 登录一次)。30 s 后再试" % quick_drops)
            time.sleep(30)
        else:
            time.sleep(1)
        sock = connect()
        connected_at = time.time()
        sel.register(sock, selectors.EVENT_READ, "sock")
        mark("reconnected")
