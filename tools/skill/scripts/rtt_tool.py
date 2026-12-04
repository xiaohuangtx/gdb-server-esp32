#!/usr/bin/env python3
"""RTT / 串口采集(后台常驻)：连接调试器的 RTT 端口(19021)、串口透传端口(19022)或 USB 虚拟串口，逐行写日志
(带主机时间，精确到毫秒)；断线自动重连并写 `### disconnected` / `### reconnected` 标记。
发命令、停止、查看状态都用 rtt_cmd.py(经本机 127.0.0.1 上的控制端口，Windows / Linux / macOS 通用)。

用法: rtt_tool.py [--host H] [--uart | --serial [DEV] [--baud N]] [--dir D] [--log FILE] [--hex [--gap S]] ...
  前台阻塞运行，请放到后台任务里。
  --host   默认 $GDBS_HOST；GDBS_USB=1 时默认 127.0.0.1(gdbs.py usb-server 起的 OpenOCD RTT 服务)
  --uart   采串口透传(默认端口 $GDBS_UART_PORT 或 19022，行前缀 "[UART] ")；默认采 RTT($GDBS_RTT_PORT 或 19021)
  --serial 采 USB 虚拟串口(调试器接 USB 时，目标串口也出现在电脑上)；不给 DEV 就按调试器的 USB VID/PID 找
           (Windows 是 COMn，Linux /dev/ttyACMn，macOS /dev/cu.usbmodem...)；--baud 设目标串口波特率(默认 115200)
  --dir    采集目录，默认 $GDBS_LOG_DIR 或 <系统临时目录>/mcu-debug。日志默认 <dir>/run.log(RTT 和串口写进同一个，
           得到一条合并的时间线)；控制文件 <dir>/rtt.ctl 或 <dir>/uart.ctl(记着控制端口，rtt_cmd.py 读它)
  --tag    行前缀，默认 RTT 无前缀、串口 "[UART]"
  --hex    二进制数据：线路空闲超过 --gap 秒(默认 0.05)算一包，每包一行十六进制。协议帧用它
  RTT 虚拟终端(SEGGER_RTT_SetTerminal，数据里的 0xFF+终端号)：出现过终端切换后每行前面标 "N> "
  默认去掉 ANSI 颜色码(否则 `^...` 正则匹配不上)，--keep-ansi 保留
  同一个目录里同一路(rtt / uart)只能有一个在运行
"""
import argparse
import json
import os
import re
import select
import signal
import socket
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # python -I 不会自动加脚本目录
from mcu_common import Serial, connect_tcp, ctl_request, find_serial, hex_bytes, log_dir, setup_console  # noqa: E402

setup_console()
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--host", default=os.environ.get("GDBS_HOST"))
ap.add_argument("--uart", action="store_true")
ap.add_argument("--serial", nargs="?", const="auto")
ap.add_argument("--baud", type=int, default=115200)
ap.add_argument("--port", type=int)
ap.add_argument("--dir", default=log_dir())
ap.add_argument("--log")
ap.add_argument("--tag")
ap.add_argument("--hex", action="store_true")
ap.add_argument("--gap", type=float, default=0.05)
ap.add_argument("--line-delay", type=float, default=0.05, help="连续发送之间至少间隔的秒数")
ap.add_argument("--keep-ansi", action="store_true")
a = ap.parse_args()
if a.serial:
    a.uart = True  # 串口数据：不解析 RTT 虚拟终端
elif not a.host:
    if os.environ.get("GDBS_USB") != "1":
        sys.exit("error: 没有调试器地址：加 --host gdb-xxxxxx.local(或 IP)，或设 GDBS_HOST；USB 方式设 GDBS_USB=1 或用 --serial")
    a.host = "127.0.0.1"
if a.port is None:
    a.port = int(os.environ.get("GDBS_UART_PORT", "19022") if a.uart else os.environ.get("GDBS_RTT_PORT", "19021"))
tag = (a.tag if a.tag is not None else ("[UART]" if a.uart else "")).strip()
tag = tag + " " if tag else ""
channel = "uart" if a.uart else "rtt"

os.makedirs(a.dir, exist_ok=True)
log_path = os.path.abspath(a.log or os.path.join(a.dir, "run.log"))
ctl_path = os.path.join(a.dir, channel + ".ctl")
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
TERMINALS = b"0123456789ABCDEF"
lock = threading.RLock()       # 写日志
send_lock = threading.Lock()   # 发送：串行化，保证行间隔
stopping = threading.Event()   # 让主循环退出
closed = threading.Event()     # 停止标记已写：之后不再写数据
state = {"src": None, "last_send": 0.0}

# 同一路只能有一个：两个采集进程会在调试器的端口上互相踢(新连接替换旧连接)
if os.path.exists(ctl_path):
    try:
        r = ctl_request(ctl_path, {"op": "ping"})
        sys.exit("error: 这一路(%s)已经有一个 rtt_tool.py 在运行(pid %s，日志 %s)：要换参数先 rtt_cmd.py --stop%s" % (
            channel, r.get("pid"), r.get("log"), " --uart" if a.uart else ""))
    except (OSError, ValueError, KeyError):
        pass  # 上次没正常退出留下的，接着用

log = open(log_path, "a", buffering=1, encoding="utf-8", errors="replace")


def stamp():
    """主机时间，精确到毫秒：看命令发出后多久有响应、两路日志的先后"""
    t = time.time()
    return time.strftime("%H:%M:%S", time.localtime(t)) + ".%03d" % (t % 1 * 1000)


def write_line(text):
    with lock:
        log.write("%s %s%s\n" % (stamp(), tag, text))


def mark(msg):
    write_line("### " + msg)


# ---------------------------------------------------------------- 数据源


class Tcp:
    def __init__(self, sock):
        self.s = sock
        self.s.settimeout(None)

    def read(self, timeout):
        if not select.select([self.s], [], [], timeout)[0]:
            return b""
        try:
            d = self.s.recv(4096)
        except OSError as e:
            raise ConnectionError(str(e))
        if not d:
            raise ConnectionError("closed")
        return d

    def write(self, data):
        self.s.sendall(data)

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def connect():
    """调试器每个端口只接受一个客户端，新连接会替换旧连接：别人(nc、另一个采集进程)连上来时我们被断开，
    马上重连又会把对方踢掉。连上后很快又被断开时退避，并在日志里说明。停止时返回 None"""
    if a.serial:
        last_err = None
        while not stopping.is_set():
            try:
                dev = find_serial(a.serial)
                src = Serial(dev, a.baud)
                src.desc = "serial %s %d" % (dev, a.baud)
                return src
            except OSError as e:
                if str(e) != last_err:  # 同样的原因只记一次
                    mark("等待串口：%s" % e)
                    print("### 等待串口：%s" % e, file=sys.stderr, flush=True)
                    last_err = str(e)
            stopping.wait(1)
        return None
    delay = 0.5
    while not stopping.is_set():
        try:
            s = connect_tcp(a.host, a.port, 3)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
            # Wi-Fi 断了不会收到 FIN：靠 keepalive 发现(约 25 s)
            for opt, val in (("TCP_KEEPALIVE", 10), ("TCP_KEEPIDLE", 10), ("TCP_KEEPINTVL", 5), ("TCP_KEEPCNT", 3)):
                if hasattr(socket, opt):
                    try:
                        s.setsockopt(socket.IPPROTO_TCP, getattr(socket, opt), val)
                    except OSError:
                        pass
            src = Tcp(s)
            src.desc = "%s:%d" % (a.host, a.port)
            return src
        except OSError:
            stopping.wait(delay)
            delay = min(delay * 2, 5)
    return None


# ---------------------------------------------------------------- 拼行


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
            write_line(("%X> " % self.term if self.terms_seen else "") + text)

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
            write_line(" ".join("%02x" % b for b in self.buf))
            self.buf = b""


rx = Hex() if a.hex else Text()


# ---------------------------------------------------------------- 控制端口(rtt_cmd.py 用)


def send_line(text):
    """-> None 成功，否则是错误说明"""
    if text.startswith("hex:"):
        try:
            payload = hex_bytes(text[4:])
        except ValueError:
            return "十六进制写错了：%r" % text
    else:
        payload = (text + "\n").encode()
    with send_lock:
        src = state["src"]
        if src is None:
            mark("not sent (disconnected) %r" % text)
            return "目标端口没连上(断线重连中)，没有发出去"
        wait = state["last_send"] + a.line_delay - time.time()
        if wait > 0:
            time.sleep(wait)
        try:
            src.write(payload)
        except OSError as e:
            mark("send failed %r: %s" % (text, e))
            return "发送失败：%s" % e
        state["last_send"] = time.time()
    mark("sent %r" % (text if text.startswith("hex:") else text + "\n"))
    return None


def handle(conn):
    try:
        conn.settimeout(10)
        buf = b""
        while not buf.endswith(b"\n"):
            d = conn.recv(65536)
            if not d:
                return
            buf += d
        req = json.loads(buf.decode("utf-8"))
        op = req.get("op")
        if op == "ping":
            src = state["src"]
            resp = {"ok": True, "pid": os.getpid(), "log": log_path, "channel": channel,
                    "source": getattr(src, "desc", None), "connected": src is not None}
        elif op == "send":
            err = send_line(str(req.get("line", "")))
            resp = {"ok": err is None, "error": err}
        elif op == "stop":
            resp = {"ok": True, "pid": os.getpid()}
        else:
            resp = {"ok": False, "error": "unknown op %r" % op}
        if op == "stop":
            shutdown("rtt_cmd.py --stop", exit_main=False)  # 先写完停止标记再应答：rtt_cmd 收到应答时日志已经完整
        conn.sendall(json.dumps(resp, ensure_ascii=False).encode() + b"\n")
        if op == "stop":
            stopping.set()  # 应答发出去之后才让主循环退出(进程退出会带走这个线程)
    except (OSError, ValueError):
        pass
    finally:
        conn.close()


def serve(server):
    while not stopping.is_set():
        try:
            conn, _ = server.accept()
        except OSError:
            return
        threading.Thread(target=handle, args=(conn,), daemon=True).start()


def shutdown(why, exit_main=True):
    """停止：日志末尾写 ### stopped(rtt_check 认得)，删掉控制文件。读循环最多 0.5 s 内发现并退出"""
    with lock:
        if closed.is_set():
            return
        closed.set()
        rx.flush()
        mark("stopped (%s)" % why)
        log.flush()
    try:
        with open(ctl_path, encoding="utf-8") as f:
            mine = json.load(f).get("pid") == os.getpid()
        if mine:
            os.remove(ctl_path)
    except (OSError, ValueError):
        pass
    if exit_main:
        stopping.set()


server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
server.bind(("127.0.0.1", 0))  # 只听本机，端口由系统分配，记在控制文件里
server.listen(8)
tmp = ctl_path + ".%d.tmp" % os.getpid()
with open(tmp, "w", encoding="utf-8") as f:
    json.dump({"port": server.getsockname()[1], "pid": os.getpid(), "log": log_path, "channel": channel}, f)
os.replace(tmp, ctl_path)
threading.Thread(target=serve, args=(server,), daemon=True).start()

for name in ("SIGTERM", "SIGINT", "SIGHUP", "SIGBREAK"):  # 没有的信号(Windows 没有 SIGHUP)跳过
    if hasattr(signal, name):
        signal.signal(getattr(signal, name), lambda signum, frame: shutdown("signal %d" % signum))

print("### log %s\n### ctl %s" % (log_path, ctl_path), flush=True)

# ---------------------------------------------------------------- 主循环：连接、读、断线重连

first, quick_drops = True, 0
while not stopping.is_set():
    src = connect()
    if src is None:
        break
    with send_lock:
        state["src"] = src
    mark(("connected %s" if first else "reconnected %s") % src.desc)
    first, connected_at = False, time.time()
    try:
        while not stopping.is_set():
            # Windows 上同一个串口句柄的读和写会排队：串口读超时短一点，发命令不用等太久
            data = src.read(min(a.gap, 0.2) if a.hex else (0.1 if a.serial else 0.5))
            with lock:
                if closed.is_set():  # 停止标记之后不再写数据
                    break
                if data:
                    rx.feed(data)
                rx.idle()
    except (OSError, ValueError):
        pass
    with send_lock:
        state["src"] = None
    src.close()
    if stopping.is_set():
        break
    with lock:
        rx.flush()
        mark("disconnected")
    quick_drops = quick_drops + 1 if time.time() - connected_at < 5 and not a.serial else 0
    if quick_drops >= 3:
        mark("连上就被断开 %d 次：别的客户端在用这个端口(调试器只接受一个，新连接替换旧连接)，"
             "或访问控制拒绝了本机(gdbs.py status 看一下)。30 s 后再试" % quick_drops)
        stopping.wait(30)
    else:
        stopping.wait(1)
shutdown("exit")
