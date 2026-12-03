#!/usr/bin/env python3
"""调试器(GDB server 探针，网络或 USB)的命令行工具：调试 ARM Cortex-M 目标。只用 Python 标准库。

两种连接方式：
  网络(默认)：直接用 GDB 远程协议连调试器的 3333 端口(不需要 gdb)，RTT 19021、串口 19022 也是 TCP。
             不登录管理后台；只有调试器日志、串口缓存、调试器设置走 HTTP(见下)。
  USB(GDBS_USB=1 或 --usb)：调试器的 USB 口是 CMSIS-DAP，由 OpenOCD 驱动。先在后台运行
             `gdbs.py usb-server`(GDB 3333、RTT 19021、Tcl 6666，都只监听本机)，其余命令经 Tcl 端口操作。

环境变量：
  GDBS_HOST       调试器主机名或 IP(网络方式必需)，例如 gdb-a1b2c3.local
  GDBS_USB=1      用 USB；GDBS_OCD_TARGET 目标配置(usb-server 必需，例如 target/stm32f0x.cfg)、
                  GDBS_OCD_CPUTAPID(兼容芯片的 DPIDR，例如 0x0bc11477)、GDBS_USB_SPEED(kHz，默认 4000)、
                  GDBS_USB_SERIAL(接了多个调试器时选哪个)、GDBS_USB_VIDPID(改过 VID/PID 时，例如 0x1234:0x5678)
  GDBS_PASSWORD   只在 TCP 端口被访问控制拒绝、或用到 HTTP 命令时才用(用户名固定 admin)
  GDBS_GDB_PORT / GDBS_RTT_PORT / GDBS_UART_PORT / GDBS_HTTP_PORT / GDBS_OCD_TCL_PORT   端口改过时
  GDBS_KEEP       烧录保护范围 "0x08000000-0x08005000,..."；GDBS_STAMP_ADDR 产品标识字地址

子命令(各自 -h 看参数)：
  status              目标、Flash、RTT、谁占着 GDB
  read ADDR|SYMBOL    读内存(USB 不停核；网络方式没有 IDE 连着时会短暂停核)
  write ADDR VALUE    写内存
  reset [--halt]      复位目标
  fault [--elf E]     分析目标为什么进了故障处理(HardFault 等)
  image FILE          只看镜像：地址段、0xFF 填充、保护范围、指定地址的字(不连设备)
  flash FILE          烧录前检查 + 烧录 hex/bin/elf(网络：调试器增量烧录；USB：OpenOCD program)
  verify FILE         板上 Flash 和镜像是否一致
  send rtt|uart DATA  一次性发送并打印 -t 秒内收到的内容(会替换该端口上已有的客户端)
  gdb CMD...          arm-none-eabi-gdb 批处理
  usb-server          前台运行 OpenOCD(放后台任务)，给 USB 方式用
  HTTP(要登录管理后台，只在用户要求或 TCP 做不到时用)：
  logs [-f]           调试器自己的运行日志(烧录失败细节、被拒绝的连接)
  dump uart|rtt       调试器缓存的串口 / RTT 输出(最多 32 KB，没人连着时也在缓存串口)
  config [k=v ...]    查看 / 修改调试器设置(串口波特率等)

退出码：0 成功；1 错误；2 目标未连接 / 连不上调试器；3 写到保护范围；4 目标有读保护；
5 产品标识不同；6 调试器被占用(IDE 持有 GDB 控制连接、访问控制拒绝、要密码)
"""
import argparse
import base64
import glob
import json
import os
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

READ_CHUNK = 2046  # 'm' 包一次最多读的字节数(调试器包长 4096：(4096 - 4) / 2)


def die(msg, code=1):
    print("error: " + msg, file=sys.stderr)
    sys.exit(code)


class Fail(Exception):
    """带退出码的错误"""

    def __init__(self, msg, code=1):
        super().__init__(msg)
        self.code = code


def num(s):
    return int(s, 0)


def env_port(name, default):
    return int(os.environ.get(name, default))


# ---------------------------------------------------------------- 镜像


def load_ihex(path):
    """Intel HEX -> {addr: byte}；和管理后台一样，重叠时文件里靠后的记录优先"""
    mem, base = {}, 0
    for n, line in enumerate(open(path, encoding="ascii", errors="replace"), 1):
        line = line.strip()
        if not line:
            continue
        if not line.startswith(":"):
            die("%s:%d: 不是 Intel HEX 记录" % (path, n))
        b = bytes.fromhex(line[1:])
        if len(b) != b[0] + 5 or sum(b) & 0xFF:
            die("%s:%d: 长度或校验和错误" % (path, n))
        typ, data = b[3], b[4:4 + b[0]]
        if typ == 0:
            a = base + ((b[1] << 8) | b[2])
            for i, v in enumerate(data):
                mem[a + i] = v
        elif typ == 1:
            break
        elif typ in (2, 4):
            base = ((data[0] << 8) | data[1]) * (16 if typ == 2 else 65536)
    return mem


def is_elf(path):
    return path.lower().endswith((".elf", ".axf", ".out"))


def load_image(path, bin_addr=None):
    """-> [(addr, bytes)] 按地址升序、相邻合并"""
    if not os.path.isfile(path):
        die("找不到文件 " + path)
    if path.lower().endswith(".bin"):
        if bin_addr is None:
            die(".bin 不含地址，要给 --addr")
        return [(bin_addr, open(path, "rb").read())]
    if is_elf(path):
        objcopy = shutil.which("arm-none-eabi-objcopy")
        if not objcopy:
            die("arm-none-eabi-objcopy 不在 PATH 里(或直接给 .hex)")
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "x.hex")
            subprocess.run([objcopy, "-O", "ihex", path, out], check=True)
            mem = load_ihex(out)
    else:
        mem = load_ihex(path)
    if not mem:
        die("镜像里没有数据")
    segs, start, prev = [], None, None
    for a in sorted(mem):
        if start is None:
            start = a
        elif a != prev + 1:
            segs.append((start, bytes(mem[x] for x in range(start, prev + 1))))
            start = a
        prev = a
    segs.append((start, bytes(mem[x] for x in range(start, prev + 1))))
    return segs


def parse_ranges(s):
    out = []
    for part in filter(None, (p.strip() for p in (s or "").split(","))):
        lo, hi = part.split("-")
        out.append((num(lo), num(hi)))
    return out


def image_word(segs, addr):
    for a, d in segs:
        if a <= addr and addr + 4 <= a + len(d):
            return struct.unpack_from("<I", d, addr - a)[0]
    return None


def elf_of(path):
    if is_elf(path):
        return path
    e = os.path.splitext(path)[0] + ".elf"
    return e if os.path.isfile(e) else None


def describe_image(path, segs, keep, word):
    """打印地址段和 0xFF 填充；返回写到保护范围的段(空 = 没有)"""
    total = sum(len(d) for _, d in segs)
    print("image %s: %d B in %d segment(s)" % (os.path.basename(path), total, len(segs)))
    for a, d in segs:
        ff = d.count(0xFF) == len(d)
        print("  segment 0x%08X-0x%08X %7d B%s" % (a, a + len(d), len(d), "  (all 0xFF fill)" if ff else ""))
        if ff:
            continue
        for m in re.finditer(rb"\xff{1024,}", d):  # 合并固件常用大片 0xFF 覆盖(擦掉)参数区
            print("    0xFF fill 0x%08X-0x%08X %6d B  <- 烧录会清掉这里原有的数据" % (
                a + m.start(), a + m.end(), m.end() - m.start()))
    elf, nm = elf_of(path), shutil.which("arm-none-eabi-nm")
    if elf and nm:
        out = subprocess.run([nm, elf], capture_output=True, text=True).stdout
        print("rtt: %s %s" % (os.path.basename(elf), "有 _SEGGER_RTT(调试版)" if "_SEGGER_RTT" in out
                              else "没有 _SEGGER_RTT -> 发布版：RTT 不会有输出，看门狗可能开着"))
    if word is not None:
        v = image_word(segs, word)
        print("word 0x%08X = %s" % (word, "absent" if v is None else "0x%08X" % v))
    bad = []
    for a, d in segs:
        for klo, khi in keep:
            if a < khi and klo < a + len(d):
                bad.append((max(a, klo), min(a + len(d), khi), klo, khi))
    for lo, hi, klo, khi in bad:
        print("PROTECTED: 镜像写 0x%08X-0x%08X，在保护范围 0x%08X-0x%08X 内" % (lo, hi, klo, khi), file=sys.stderr)
    return bad


def nm_symbol(elf, name):
    nm = shutil.which("arm-none-eabi-nm")
    if not nm:
        die("arm-none-eabi-nm 不在 PATH 里")
    out = subprocess.run([nm, "-S", elf], capture_output=True, text=True).stdout
    for line in out.splitlines():
        p = line.split()
        if len(p) == 4 and p[3] == name:
            return int(p[0], 16), int(p[1], 16)
        if len(p) == 3 and p[2] == name:
            return int(p[0], 16), 4
    die("%s 里没有符号 %s(static 变量可能被改名，用 arm-none-eabi-nm 查)" % (elf, name))


def addr2line(elf, pc, lr):
    a2l = shutil.which("arm-none-eabi-addr2line")
    if not a2l:
        return
    out = subprocess.run([a2l, "-f", "-p", "-e", elf, "0x%x" % pc, "0x%x" % (lr & ~1)],
                         capture_output=True, text=True).stdout.strip().splitlines()
    for tag, line in zip(("pc", "lr"), out):
        print("  %s -> %s" % (tag, line))


_CRC_TABLE = []
for _i in range(256):
    _c = _i << 24
    for _ in range(8):
        _c = ((_c << 1) ^ 0x04C11DB7 if _c & 0x80000000 else _c << 1) & 0xFFFFFFFF
    _CRC_TABLE.append(_c)


def gdb_crc32(data, crc=0xFFFFFFFF):
    """GDB qCRC 用的 CRC：多项式 0x04C11DB7，高位在前，初值 0xFFFFFFFF，不取反"""
    for b in data:
        crc = ((crc << 8) & 0xFFFFFFFF) ^ _CRC_TABLE[((crc >> 24) ^ b) & 0xFF]
    return crc


# ---------------------------------------------------------------- HTTP(只用于少数功能)


class Http:
    def __init__(self, host):
        port = env_port("GDBS_HTTP_PORT", "80")
        h = "[%s]" % host if ":" in host else host
        self.base = "http://%s%s" % (h, "" if port == 80 else ":%d" % port)
        pw = os.environ.get("GDBS_PASSWORD", "")
        self.auth = "Basic " + base64.b64encode(("admin:" + pw).encode()).decode() if pw else None

    def call(self, method, path, body=None, ctype="application/json", timeout=30, raw=False):
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
        req = urllib.request.Request(self.base + path, data=body, method=method)
        if body is not None:
            req.add_header("Content-Type", ctype)
        if self.auth:
            req.add_header("Authorization", self.auth)
        try:
            resp = urllib.request.urlopen(req, timeout=timeout)
        except urllib.error.HTTPError as e:
            text = e.read().decode("utf-8", "replace")
            if e.code == 401:
                raise Fail("管理后台设了密码：要用户给 GDBS_PASSWORD(用户名固定 admin)", 6)
            try:
                text = json.loads(text).get("error", text)
            except ValueError:
                pass
            raise Fail("%s (HTTP %d)" % (text, e.code))
        except (urllib.error.URLError, OSError) as e:
            raise Fail("连不上 %s：%s" % (self.base, getattr(e, "reason", e)), 2)
        data = resp.read()
        return (data, resp.headers) if raw else json.loads(data.decode("utf-8", "replace") or "{}")


# ---------------------------------------------------------------- 网络：GDB 远程协议


class Refused(Exception):
    """连上后立即被调试器关闭：访问控制拒绝，或被别的连接替换"""


class Rsp:
    """最小的 GDB 远程协议客户端。调试器的 3333 端口：第一个连接是控制连接(连上就停核，断开后继续运行)；
    已有控制连接(多半是 IDE)时是只读监视连接(不停核，能读写内存；monitor/continue/flash 等会接管并踢掉 IDE)"""

    def __init__(self, host, port, timeout=15):
        try:
            self.s = socket.create_connection((host, port), timeout=timeout)
        except OSError as e:
            raise Fail("连不上 %s:%d：%s(调试器没上电/不在同一网络/mDNS 解析不了就改用 IP)" % (host, port, e), 2)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b""
        self.ack = True
        feats = self.cmd(b"qSupported:multiprocess-;xmlRegisters=arm")
        m = re.search(rb"PacketSize=([0-9a-fA-F]+)", feats)
        self.packet_size = int(m.group(1), 16) if m else 4096
        if b"QStartNoAckMode+" in feats and self.cmd(b"QStartNoAckMode") == b"OK":
            self.ack = False
        self.stop = self.cmd(b"?")
        # 监视连接对 ? 固定回 S05；控制连接回 T..(停核原因，T0b = 停在故障上)
        self.watcher = self.stop.startswith(b"S")

    def _read(self):
        try:
            d = self.s.recv(65536)
        except socket.timeout:
            raise Fail("调试器 %.0f s 没有应答" % self.s.gettimeout(), 2)
        except ConnectionResetError:
            d = b""
        except OSError as e:
            raise Fail("连接断开：%s" % e, 2)
        if not d:
            raise Refused()
        self.buf += d

    def send(self, payload):
        self.s.sendall(b"$" + payload + b"#%02x" % (sum(payload) & 0xFF))

    def recv(self):
        while b"$" not in self.buf:
            self.buf = b""  # 丢掉 +/- 应答
            self._read()
        self.buf = self.buf[self.buf.index(b"$"):]
        while True:
            i = self.buf.find(b"#")
            if i >= 0 and len(self.buf) >= i + 3:
                break
            self._read()
        raw, self.buf = self.buf[1:i], self.buf[i + 3:]
        if self.ack:
            self.s.sendall(b"+")
        out, j = bytearray(), 0
        while j < len(raw):
            if raw[j] == 0x7D:
                out.append(raw[j + 1] ^ 0x20)
                j += 2
            else:
                out.append(raw[j])
                j += 1
        return bytes(out)

    def cmd(self, payload, output=None):
        self.send(payload)
        while True:
            r = self.recv()
            if output is not None and r.startswith(b"O") and r != b"OK":
                output.append(bytes.fromhex(r[1:].decode()).decode("utf-8", "replace"))
                continue
            return r

    def monitor(self, text):
        out = []
        r = self.cmd(b"qRcmd," + text.encode().hex().encode(), out)
        if r != b"OK":
            raise Fail("monitor %s 失败：%r" % (text, r))
        return "".join(out)

    def read(self, addr, length):
        out = b""
        while len(out) < length:
            n = min(READ_CHUNK, length - len(out))
            r = self.cmd(b"m%x,%x" % (addr + len(out), n))
            if not r or r.startswith(b"E"):
                raise Fail("读 0x%08X 失败(地址不可访问？读保护？目标没连上？)" % (addr + len(out)), 2)
            out += bytes.fromhex(r.decode())
        return out

    def write(self, addr, data):
        if self.cmd(b"M%x,%x:%s" % (addr, len(data), data.hex().encode())) != b"OK":
            raise Fail("写 0x%08X 失败" % addr, 2)

    def crc(self, addr, length):
        r = self.cmd(b"qCRC:%x,%x" % (addr, length))
        if not r.startswith(b"C"):
            raise Fail("qCRC 0x%08X 失败(读保护？)" % addr, 2)
        return int(r[1:], 16)

    def xfer(self, obj):
        data, off = b"", 0
        while True:
            r = self.cmd(b"qXfer:%s:read::%x,%x" % (obj, off, 0x800))
            if not r or r[:1] not in (b"m", b"l"):
                return data
            data += r[1:]
            off += len(r) - 1
            if r[:1] == b"l":
                return data

    def flash_regions(self):
        """[(start, length, blocksize)]，没有 Flash 驱动时为空"""
        xml = self.xfer(b"memory-map").decode("utf-8", "replace")
        return [(int(a, 16), int(b, 16), int(c, 16)) for a, b, c in re.findall(
            r'<memory type="flash" start="0x([0-9a-fA-F]+)" length="0x([0-9a-fA-F]+)">\s*'
            r'<property name="blocksize">0x([0-9a-fA-F]+)</property>', xml)]

    @staticmethod
    def escape(data):
        return re.sub(rb"[#$}*]", lambda m: bytes([0x7D, m.group(0)[0] ^ 0x20]), data)

    def close(self):
        try:
            self.send(b"D")  # 断开：控制连接断开后调试器清掉断点、让目标继续运行
            self.s.settimeout(2)
            self.recv()
        except (Refused, Fail, OSError):
            pass
        self.s.close()


class NetProbe:
    kind = "net"

    def __init__(self, a):
        self.host = a.host or os.environ.get("GDBS_HOST")
        if not self.host:
            die("没有调试器地址：设 GDBS_HOST=gdb-xxxxxx.local(或 IP)，或加 --host；USB 方式设 GDBS_USB=1", 2)
        self.port = env_port("GDBS_GDB_PORT", "3333")
        self.takeover = a.takeover
        self.rsp = None

    def open(self):
        """连上 3333。被访问控制拒绝(连上立即被关闭)且有 GDBS_PASSWORD 时，经 HTTP 登录一次放行本机再试"""
        for attempt in (0, 1):
            try:
                self.rsp = Rsp(self.host, self.port)
                return self.rsp
            except Refused:
                if attempt or not os.environ.get("GDBS_PASSWORD"):
                    raise Fail("%s:%d 连上就被关闭：调试器开了访问控制，本机不在白名单里(也可能 GDB 服务被关闭了)。"
                               "请用户在管理后台「设置 → 访问控制」把本机加入白名单(一次即可)，"
                               "或给 GDBS_PASSWORD 让脚本登录一次放行本机(默认 8 小时)" % (self.host, self.port), 6)
                Http(self.host).call("GET", "/api/status")
                print("### 已经 HTTP 登录，放行本机", file=sys.stderr)

    def control(self, what):
        """要控制连接才能做的事：IDE 持有控制连接时拒绝，除非 --takeover"""
        if self.rsp.watcher and not self.takeover:
            raise Fail("GDB 控制连接被别人(多半是用户的 IDE)占着，%s会接管并踢掉它。请用户断开 IDE 调试，"
                       "或用户同意后加 --takeover" % what, 6)

    def close(self):
        if self.rsp:
            self.rsp.close()
            self.rsp = None

    def read(self, addr, length):
        return self.rsp.read(addr, length)

    def write(self, addr, data):
        self.rsp.write(addr, data)

    def note_halt(self):
        if not self.rsp.watcher:
            print("### 控制连接：目标暂停中，结束后继续运行(IDE 连着时是只读监视连接，不停核)", file=sys.stderr)

    def status(self):
        r = self.rsp
        print("device  %s:%d  %s" % (self.host, self.port, "只读监视连接：GDB 控制连接被别人(多半是 IDE)占着"
                                    if r.watcher else "控制连接(目标暂停中，结束后继续运行)"))
        if r.watcher:
            for start, length, bs in r.flash_regions():
                print("flash   0x%08X+0x%X  sector 0x%X" % (start, length, bs))
        else:
            print(r.monitor("info").rstrip())
            print(r.monitor("rtt").rstrip())
            if r.stop.startswith(b"T0b"):
                print("** 目标停在故障上(SIGSEGV)：gdbs.py fault **")
        try:
            vect = struct.unpack("<I", r.read(0xE000ED04, 4))[0] & 0x1FF  # ICSR.VECTACTIVE
            if 2 <= vect <= 7:
                print("** 目标卡在 %s 处理函数里：gdbs.py fault **" % {
                    2: "NMI", 3: "HardFault", 4: "MemManage", 5: "BusFault", 6: "UsageFault", 7: "SecureFault"}[vect])
        except Fail:
            pass

    def reset(self, halt):
        self.control("复位")
        print(self.rsp.monitor("reset halt" if halt else "reset run").rstrip())

    def fault(self, elf):
        self.control("故障分析")
        text = self.rsp.monitor("fault")
        print(text.rstrip())
        m = re.search(r"pc (0x[0-9a-f]+)\s+lr (0x[0-9a-f]+)", text)
        if m and elf:
            addr2line(elf, int(m.group(1), 16), int(m.group(2), 16))

    def check_flash_access(self):
        self.control("烧录")

    def flash(self, path, segs, a):
        r = self.rsp
        regions = r.flash_regions()
        if not regions:
            raise Fail("目标没有 Flash 驱动(monitor info 显示 no driver)：要用户在管理后台「Flash 算法」页上传芯片的 FLM")
        erase = []
        for addr, d in segs:
            end = addr + len(d)
            reg = [g for g in regions if g[0] <= addr and end <= g[0] + g[1]]
            if not reg:
                raise Fail("段 0x%08X-0x%08X 不在 Flash 范围内(%s)" % (addr, end, ", ".join(
                    "0x%08X+0x%X" % (s, n) for s, n, _ in regions)))
            s, _, bs = reg[0]
            erase.append((s + (addr - s) // bs * bs, s + -(-(end - s) // bs) * bs))
        merged = []
        for lo, hi in sorted(erase):
            if merged and lo <= merged[-1][1]:
                merged[-1] = (merged[-1][0], max(merged[-1][1], hi))
            else:
                merged.append((lo, hi))
        total = sum(len(d) for _, d in segs)
        print("programming %d B via GDB vFlash (调试器增量烧录：没变的扇区不擦不写) ..." % total)
        t0 = time.time()
        r.monitor("reset halt")
        r.s.settimeout(120)
        for lo, hi in merged:
            if r.cmd(b"vFlashErase:%x,%x" % (lo, hi - lo)) != b"OK":
                raise Fail("擦除 0x%08X-0x%08X 失败(写保护？调试器日志：gdbs.py logs)" % (lo, hi))
        chunk = max(256, (r.packet_size - 64) // 2)  # 最坏每个字节都要转义
        for addr, d in segs:
            for o in range(0, len(d), chunk):
                if r.cmd(b"vFlashWrite:%x:" % (addr + o) + r.escape(d[o:o + chunk])) != b"OK":
                    raise Fail("写 0x%08X 失败(调试器日志：gdbs.py logs)" % (addr + o))
        if r.cmd(b"vFlashDone") != b"OK":
            raise Fail("烧录失败(vFlashDone，调试器日志：gdbs.py logs)")
        for addr, d in segs:
            if r.crc(addr, len(d)) != gdb_crc32(d):
                raise Fail("校验失败：0x%08X 起 %d 字节和镜像不同" % (addr, len(d)))
        if not a.no_reset:
            r.monitor("reset run")
        print("FLASH OK  %d B in %.1f s, verified%s" % (total, time.time() - t0,
                                                       "" if a.no_reset else ", reset and running"))

    def verify(self, segs):
        for addr, d in segs:
            if self.rsp.crc(addr, len(d)) != gdb_crc32(d):
                return addr
        return None


# ---------------------------------------------------------------- USB：OpenOCD


class Ocd:
    """OpenOCD Tcl RPC(本机 6666 端口)：命令以 0x1a 结尾，应答也以 0x1a 结尾"""

    def __init__(self, port):
        try:
            self.s = socket.create_connection(("127.0.0.1", port), timeout=5)
        except OSError:
            raise Fail("连不上本机 OpenOCD(Tcl 端口 %d)：先在后台运行 gdbs.py usb-server" % port, 2)
        self.s.settimeout(120)

    def raw(self, command):
        self.s.sendall(command.encode() + b"\x1a")
        buf = b""
        while not buf.endswith(b"\x1a"):
            d = self.s.recv(65536)
            if not d:
                raise Fail("OpenOCD 断开了连接", 2)
            buf += d
        return buf[:-1].decode("utf-8", "replace")

    def __call__(self, command):
        """执行命令，出错抛 Fail"""
        r = self.raw("set _rc [catch {%s} _r]; format \"%%d|%%s\" $_rc $_r" % command)
        code, _, text = r.partition("|")
        if code != "0":
            raise Fail("OpenOCD: %s -> %s" % (command, text.strip()), 2)
        return text.strip()

    def try_(self, command):
        try:
            return self(command)
        except Fail:
            return None

    def close(self):
        self.s.close()


class UsbProbe:
    kind = "usb"

    def __init__(self, a):
        self.port = env_port("GDBS_OCD_TCL_PORT", "6666")
        self.ocd = None

    def open(self):
        self.ocd = Ocd(self.port)
        return self.ocd

    def close(self):
        if self.ocd:
            self.ocd.close()
            self.ocd = None

    def note_halt(self):
        pass

    def check_flash_access(self):
        pass

    def read(self, addr, length):
        first = addr & ~3
        words = (addr + length - first + 3) // 4
        out = b""
        for i in range(0, words, 1024):
            n = min(1024, words - i)
            r = self.ocd("read_memory 0x%x 32 %d" % (first + i * 4, n))
            vals = [int(x, 0) for x in r.split()]
            if len(vals) != n:
                raise Fail("读 0x%08X 失败：%s" % (first + i * 4, r), 2)
            out += struct.pack("<%dI" % n, *vals)
        return out[addr - first:addr - first + length]

    def write(self, addr, data):
        if addr % 4 == 0 and len(data) % 4 == 0:
            vals = struct.unpack("<%dI" % (len(data) // 4), data)
            self.ocd("write_memory 0x%x 32 {%s}" % (addr, " ".join("0x%x" % v for v in vals)))
        elif addr % 2 == 0 and len(data) == 2:
            self.ocd("write_memory 0x%x 16 {0x%x}" % (addr, struct.unpack("<H", data)[0]))
        else:
            self.ocd("write_memory 0x%x 8 {%s}" % (addr, " ".join("0x%x" % b for b in data)))

    def status(self):
        o = self.ocd
        t = o("target current")
        print("usb     %s  target %s  %s  adapter %s kHz" % (
            o.try_("version") or "OpenOCD", t, o("%s curstate" % t), o.try_("adapter speed") or "?"))
        for bank in re.findall(r"\{([^{}]*)\}", o.try_("flash list") or ""):
            kv = bank.split()
            d = dict(zip(kv[::2], kv[1::2]))
            if "base" in d:
                print("flash   %s 0x%08X+0x%X" % (d.get("name"), int(d["base"], 0), int(d.get("size", "0"), 0)))
        ch = o.try_("rtt channellist")
        print("rtt     %s" % ("127.0.0.1:%s 通道 0  %s" % (os.environ.get("GDBS_RTT_PORT", "19021"), ch)
                              if ch else "还没找到控制块(usb-server 会一直重试)"))
        try:
            vect = struct.unpack("<I", self.read(0xE000ED04, 4))[0] & 0x1FF
            if 2 <= vect <= 7:
                print("** 目标卡在异常 %d 的处理函数里：gdbs.py fault **" % vect)
        except Fail:
            pass

    def reset(self, halt):
        self.ocd("reset halt" if halt else "reset run")
        print("reset %s OK" % ("halt" if halt else "run"))

    def fault(self, elf):
        """OpenOCD 没有调试器那样的故障分析：停核读出关键寄存器和压栈的现场，再继续运行"""
        o = self.ocd
        was_running = o("[target current] curstate") == "running"
        o("halt")
        try:
            regs = {}
            for name in ("pc", "lr", "sp", "xPSR", "msp", "psp"):
                m = re.search(r"0x[0-9a-fA-F]+", o.try_("reg %s" % name) or "")
                regs[name] = int(m.group(0), 16) if m else 0
            vect = regs["xPSR"] & 0x1FF
            names = {3: " (HardFault)", 4: " (MemManage)", 5: " (BusFault)", 6: " (UsageFault)"}
            print("halted in exception %d%s  pc 0x%08X lr 0x%08X msp 0x%08X psp 0x%08X" % (
                vect, names.get(vect, ""), regs["pc"], regs["lr"], regs["msp"], regs["psp"]))
            for name, addr in (("CFSR", 0xE000ED28), ("HFSR", 0xE000ED2C), ("MMFAR", 0xE000ED34), ("BFAR", 0xE000ED38)):
                try:
                    print("  %-5s 0x%08X" % (name, struct.unpack("<I", self.read(addr, 4))[0]))
                except Fail:
                    print("  %-5s 读不到(M0/M0+ 没有)" % name)
            if vect in names and regs["lr"] >> 28 == 0xF:
                sp = regs["psp"] if regs["lr"] & 4 else regs["msp"]
                f = struct.unpack("<8I", self.read(sp, 32))
                print("  stacked (%s 0x%08X): r0 0x%08X r1 0x%08X r2 0x%08X r3 0x%08X r12 0x%08X lr 0x%08X "
                      "pc 0x%08X xpsr 0x%08X" % (("PSP" if regs["lr"] & 4 else "MSP", sp) + f))
                print("  出错的指令在压栈的 pc 0x%08X" % f[6])
                if elf:
                    addr2line(elf, f[6], f[5])
            elif vect in names:
                print("  lr 已不是 EXC_RETURN(处理函数改过 lr)：在处理函数入口设断点再复现，或改用网络方式(调试器会在出错那一刻停核分析)")
            else:
                print("  目标不在故障处理中")
        finally:
            if was_running:
                o("resume")

    def flash(self, path, segs, a):
        o = self.ocd
        total = sum(len(d) for _, d in segs)
        args = "{%s}" % os.path.abspath(path)
        if path.lower().endswith(".bin"):
            args += " 0x%x" % segs[0][0]
        args += " verify" + ("" if a.no_reset else " reset")
        print("programming %d B via OpenOCD program ..." % total)
        t0 = time.time()
        o("program %s" % args)
        # 换了固件 RTT 控制块地址可能变了：重新找(usb-server 也会一直重试)
        o.try_("rtt stop")
        o.try_("rtt start")
        print("FLASH OK  %d B in %.1f s, verified%s" % (total, time.time() - t0,
                                                       "" if a.no_reset else ", reset and running"))

    def verify(self, segs):
        for addr, d in segs:
            for off in range(0, len(d), 4096):
                blk = d[off:off + 4096]
                if self.read(addr + off, len(blk)) != blk:
                    return addr + off
        return None


def make_probe(a):
    return UsbProbe(a) if a.usb or os.environ.get("GDBS_USB") == "1" else NetProbe(a)


# ---------------------------------------------------------------- 子命令


def cmd_status(p, a):
    p.status()


def symbol_or_addr(a):
    try:
        return num(a.what), None
    except ValueError:
        if not a.elf:
            die("按符号名要给 --elf")
        return nm_symbol(a.elf, a.what)


def cmd_read(p, a):
    addr, size = symbol_or_addr(a)
    length = a.n or size or 4
    p.note_halt()
    data = p.read(addr, length)
    for off in range(0, len(data), 16):
        chunk = data[off:off + 16]
        words = " ".join("%08x" % struct.unpack_from("<I", chunk, i)[0] for i in range(0, len(chunk) - 3, 4)) \
            if (addr + off) % 4 == 0 else ""
        print("0x%08X: %-47s  %s" % (addr + off, " ".join("%02x" % b for b in chunk), words))
    if length in (1, 2, 4):
        v = int.from_bytes(data, "little")
        sv = v - (1 << (8 * length)) if v >> (8 * length - 1) else v
        print("value = %d (0x%X)%s" % (v, v, "  signed %d" % sv if sv != v else ""))


def cmd_write(p, a):
    addr, size = symbol_or_addr(a)
    width = a.width or (min(size, 4) if size in (1, 2, 4) else 4)
    data = (a.value & ((1 << (8 * width)) - 1)).to_bytes(width, "little")
    p.note_halt()
    p.write(addr, data)
    print("0x%08X <- 0x%X (%d B)" % (addr, a.value, width))


def cmd_reset(p, a):
    p.reset(a.halt)


def cmd_fault(p, a):
    p.fault(a.elf)


def cmd_image(p, a):
    segs = load_image(a.file, a.addr)
    sys.exit(3 if describe_image(a.file, segs, parse_ranges(a.keep), a.word) else 0)


def cmd_flash(p, a):
    keep = parse_ranges(a.keep if a.keep is not None else os.environ.get("GDBS_KEEP"))
    stamp = a.stamp if a.stamp is not None else (num(os.environ["GDBS_STAMP_ADDR"])
                                                if os.environ.get("GDBS_STAMP_ADDR") else None)
    if a.file.lower().endswith(".bin") and a.addr is None:
        die(".bin 不含地址，要给 --addr(应用不在 Flash 起始处时尤其不能省)")
    segs = load_image(a.file, a.addr)
    if describe_image(a.file, segs, keep, stamp):
        raise Fail("镜像会写到保护范围，拒绝烧录(确认要烧整片再去掉 --keep / GDBS_KEEP)", 3)
    p.check_flash_access()
    # 读保护：Flash 读不出来、CPUID 能读，就当作开了读保护
    try:
        p.read(segs[0][0] & ~3, 4)
    except Fail:
        try:
            p.read(0xE000ED00, 4)
        except Fail:
            raise Fail("目标没连上(CPUID 也读不了)：检查接线/供电/共地，或降低 SWD 时钟", 2)
        raise Fail("Flash 0x%08X 读不出来、CPUID 能读：多半开了读保护(RDP)。解除 = 整片擦除(bootloader、参数、标定全丢)，"
                   "不要自动解除，告诉用户由用户决定" % segs[0][0], 4)
    if stamp is not None:
        want = image_word(segs, stamp)
        have = struct.unpack("<I", p.read(stamp, 4))[0]
        print("stamp 0x%08X: board 0x%08X, image %s" % (stamp, have, "absent" if want is None else "0x%08X" % want))
        if want is not None and have not in (want, 0xFFFFFFFF) and not a.force:
            raise Fail("板上的产品标识和镜像不同：可能是别的产品/型号的板子。确认后加 --force", 5)
    p.flash(a.file, segs, a)


def cmd_verify(p, a):
    segs = load_image(a.file, a.addr)
    p.note_halt()
    bad = p.verify(segs)
    if bad is None:
        print("MATCH: 板上的 Flash 和 %s 一致" % os.path.basename(a.file))
    else:
        print("DIFFERENT: 0x%08X 起的数据和镜像不同" % bad)
        sys.exit(1)


def hex_bytes(s):
    """和管理后台一样：分隔符之间奇数个数字的那组前面补 0("5 10" = 05 10)"""
    groups = [g for g in re.split(r"[\s,:-]+", s) if g]
    return bytes.fromhex("".join("0" * (len(g) % 2) + g for g in groups))


def open_serial(dev, baud):
    import termios
    fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attr = termios.tcgetattr(fd)
    attr[0] = attr[1] = attr[3] = 0                                # iflag oflag lflag：原始模式
    attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL         # 8N1
    attr[4] = attr[5] = getattr(termios, "B%d" % baud, baud)       # macOS 可以直接给数值
    termios.tcsetattr(fd, termios.TCSANOW, attr)
    return fd


def find_serial(dev):
    if dev and dev != "auto":
        return dev
    found = sorted(glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/ttyACM*"))
    if len(found) != 1:
        raise Fail("找到 %d 个 USB 串口(%s)：用 --serial 指定" % (len(found), " ".join(found) or "无"), 2)
    return found[0]


def cmd_send(p, a):
    eol = {"lf": "\n", "crlf": "\r\n", "cr": "\r", "none": ""}[a.eol]
    payload = hex_bytes(a.data) if a.hex else (a.data + eol).encode()
    if a.which == "uart" and p.kind == "usb":
        fd = open_serial(find_serial(a.serial), a.baud)
        os.write(fd, payload)
        rd, waitable, close = (lambda: os.read(fd, 4096)), fd, (lambda: os.close(fd))
    else:
        host = "127.0.0.1" if p.kind == "usb" else p.host
        port = env_port("GDBS_UART_PORT", "19022") if a.which == "uart" else env_port("GDBS_RTT_PORT", "19021")
        try:
            s = socket.create_connection((host, port), timeout=5)
        except OSError as e:
            raise Fail("连不上 %s:%d：%s" % (host, port, e), 2)
        s.sendall(payload)
        rd, waitable, close = (lambda: s.recv(4096)), s, s.close
    print("### sent %r, 收 %.1f s ..." % (payload, a.t), file=sys.stderr)
    got, deadline = b"", time.time() + a.t
    while time.time() < deadline:
        if select.select([waitable], [], [], max(0, deadline - time.time()))[0]:
            try:
                d = rd()
            except BlockingIOError:
                continue
            if not d:
                print("### 连接被关闭(访问控制拒绝？被别的客户端替换？)", file=sys.stderr)
                break
            got += d
    close()
    if a.hex:
        print(" ".join("%02x" % b for b in got))
    else:
        sys.stdout.write(got.decode("utf-8", "replace"))
        if got and not got.endswith(b"\n"):
            print()


def run_gdb(host, port, elf, cmds, timeout):
    """gdb 批处理。命令写进命令文件执行：某条出错就停(-ex 会接着执行，连不上也照样往下走)"""
    gdb = os.environ.get("GDBS_GDB") or shutil.which("arm-none-eabi-gdb")
    if not gdb:
        die("找不到 arm-none-eabi-gdb(设 GDBS_GDB)")
    lines = ["set pagination off", "set confirm off", "set tcp connect-timeout 5",
             "target extended-remote %s:%d" % (host, port)] + list(cmds)
    with tempfile.NamedTemporaryFile("w", suffix=".gdb", delete=False) as f:
        f.write("\n".join(lines) + "\n")
    try:
        return subprocess.run([gdb, "-nx", "-batch"] + ([elf] if elf else []) + ["-x", f.name], timeout=timeout)
    finally:
        os.unlink(f.name)


# 只读监视连接能做的：读写内存/变量、查符号。其余(monitor、continue、step、break、写寄存器、load)
# 会让监视连接接管为控制连接，踢掉原来的(多半是用户的 IDE)
READ_ONLY = re.compile(r"^\s*(x(/\S+)?|p|print|output|ptype|whatis|info\s+(symbol|line|address|scope|types|variables|functions)"
                       r"|list|disassemble|echo|printf|dump|set\s+(print|var|variable)|show)\b")


def cmd_gdb(p, a):
    if p.kind == "usb":
        sys.exit(run_gdb("127.0.0.1", env_port("GDBS_GDB_PORT", "3333"), a.elf, a.cmds, a.timeout).returncode)
    watcher = p.open().watcher
    p.close()
    if watcher:
        bad = [c for c in a.cmds if not READ_ONLY.match(c)]
        if bad and not a.takeover:
            raise Fail("GDB 控制连接被别人(多半是 IDE)占着：本次只能做只读操作(x/print/set var 等，目标不停)。"
                       "这些命令会接管并踢掉它：%s。用户同意后再加 --takeover" % bad, 6)
        print("### 只读监视连接：目标不停，寄存器是缓存值", file=sys.stderr)
    sys.exit(run_gdb(p.host, p.port, a.elf, a.cmds, a.timeout).returncode)


def cmd_usb_server(p, a):
    """前台运行 OpenOCD；找到 RTT 控制块之前一直重试 rtt start"""
    openocd = shutil.which("openocd")
    if not openocd:
        die("找不到 openocd(brew install open-ocd)")
    target = a.target or os.environ.get("GDBS_OCD_TARGET")
    if not target:
        die("要给目标配置：--target target/stm32f0x.cfg 或 GDBS_OCD_TARGET(OpenOCD scripts/target/ 下)")
    vidpid = os.environ.get("GDBS_USB_VIDPID")  # 不给时 OpenOCD 找产品名带 CMSIS-DAP 的设备
    tapid = a.cputapid or os.environ.get("GDBS_OCD_CPUTAPID")
    serial = a.serial or os.environ.get("GDBS_USB_SERIAL")
    rtt_port = os.environ.get("GDBS_RTT_PORT", "19021")
    tcl_port = env_port("GDBS_OCD_TCL_PORT", "6666")
    # 调试器是 CMSIS-DAP v2(USB bulk)；不指定时 OpenOCD 还会试 HID 和 TCP 后端
    cmd = [openocd, "-f", "interface/cmsis-dap.cfg", "-c", "catch {cmsis-dap backend usb_bulk}"]
    if vidpid:
        vp = vidpid.replace(":", " ")  # 新版 adapter usb vid_pid，0.12 正式版 cmsis_dap_vid_pid
        cmd += ["-c", "if {[catch {adapter usb vid_pid %s}]} {cmsis_dap_vid_pid %s}" % (vp, vp)]
    if serial:
        cmd += ["-c", "adapter serial %s" % serial]
    cmd += ["-c", "transport select swd", "-c", "adapter speed %d" % a.speed]
    if tapid:
        cmd += ["-c", "set CPUTAPID %s" % tapid]
    cmd += ["-f", target,
            "-c", "bindto 127.0.0.1",
            "-c", "gdb port %s" % os.environ.get("GDBS_GDB_PORT", "3333"),
            "-c", "tcl port %d" % tcl_port,
            "-c", "telnet port disabled",
            # GDB 断开后让目标继续运行(和网络方式一致)
            "-c", "[target current] configure -event gdb-detach { catch resume }",
            "-c", "init",
            "-c", "rtt setup %s %s {SEGGER RTT}" % tuple(a.rtt),
            "-c", "rtt server start %s 0" % rtt_port]
    print("### " + " ".join("'%s'" % c if " " in c else c for c in cmd), flush=True)
    proc = subprocess.Popen(cmd)
    found, ocd = False, None
    try:
        while proc.poll() is None:
            time.sleep(2 if found else 1)
            try:
                if ocd is None:
                    ocd = Ocd(tcl_port)
                ch = ocd.try_("rtt channellist")
                if not ch:
                    ocd.try_("rtt start")
                    ch = ocd.try_("rtt channellist")
                if bool(ch) != found:
                    found = bool(ch)
                    print("### RTT %s" % ("控制块已找到，127.0.0.1:%s" % rtt_port if found else "控制块丢了，重新查找"),
                          flush=True)
            except Fail:
                ocd = None
        sys.exit(proc.returncode)
    except KeyboardInterrupt:
        proc.terminate()


# ------------------------------------------------- HTTP 子命令


def http_of(a):
    host = a.host or os.environ.get("GDBS_HOST")
    if not host:
        die("HTTP 命令要调试器地址：GDBS_HOST", 2)
    return Http(host)


def cmd_logs(p, a):
    api, boot, since = http_of(a), None, None
    while True:
        q = "" if boot is None else "?boot=%s&since=%s" % (boot, since)
        data, h = api.call("GET", "/api/logs" + q, raw=True)
        if boot is not None and h.get("X-Log-Reset") == "1":
            print("### device log restarted (调试器重启或缓存被覆盖)")
        sys.stdout.write(data.decode("utf-8", "replace"))
        sys.stdout.flush()
        boot, since = h.get("X-Log-Boot"), h.get("X-Log-Next")
        if not a.follow:
            return
        time.sleep(1)


def cmd_dump(p, a):
    data, h = http_of(a).call("GET", "/api/%s" % a.which, raw=True)
    n = int(h.get("X-Rtt-Terminals" if a.which == "rtt" else "X-Uart-Gaps", "0") or 0)
    data = data[:len(data) - 8 * n] if n else data  # 去掉末尾的终端切换表 / 空闲间隔表
    notes = h.get("X-Rtt-Notes" if a.which == "rtt" else "X-Uart-Notes")
    if notes:
        print("### notes: " + notes, file=sys.stderr)
    if a.output:
        open(a.output, "wb").write(data)
        print("%d B -> %s" % (len(data), a.output))
    elif a.hex:
        for o in range(0, len(data), 16):
            print("%06x: %s" % (o, " ".join("%02x" % b for b in data[o:o + 16])))
    else:
        sys.stdout.write(data.decode("utf-8", "replace"))


def cmd_config(p, a):
    api = http_of(a)
    if not a.set:
        print(json.dumps(api.call("GET", "/api/config"), indent=1, ensure_ascii=False))
        return
    body = {}
    for kv in a.set:
        k, _, v = kv.partition("=")
        if k == "password":
            die("不经脚本改管理密码，让用户在管理后台改")
        for conv in (num, float, str):
            try:
                body[k] = conv(v)
                break
            except ValueError:
                pass
    api.call("POST", "/api/config", body)
    print("OK", json.dumps(body))


NO_PROBE = {"image", "usb_server", "logs", "dump", "config"}  # 不连调试端口
SELF_OPEN = {"gdb", "send"}                                        # 自己管理连接


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", help="默认 $GDBS_HOST")
    ap.add_argument("--usb", action="store_true", help="经 USB(OpenOCD)，默认看 $GDBS_USB")
    ap.add_argument("--takeover", action="store_true", help="允许踢掉已有的 GDB 控制连接(用户的 IDE)，要用户同意")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status")
    p = sub.add_parser("read")
    p.add_argument("what", help="地址或符号名(要 --elf)")
    p.add_argument("-n", type=int, help="字节数，默认 4 或符号大小")
    p.add_argument("--elf")
    p = sub.add_parser("write")
    p.add_argument("what", help="地址或符号名(要 --elf)")
    p.add_argument("value", type=num)
    p.add_argument("-w", "--width", type=int, choices=(1, 2, 4), help="字节数，默认 4 或符号大小")
    p.add_argument("--elf")
    p = sub.add_parser("reset")
    p.add_argument("--halt", action="store_true", help="停在复位向量")
    p = sub.add_parser("fault")
    p.add_argument("--elf", help="给了就用 addr2line 把 pc/lr 换成源码行")
    p = sub.add_parser("image")
    p.add_argument("file")
    p.add_argument("--addr", type=num, help=".bin 的起始地址")
    p.add_argument("--keep", default=os.environ.get("GDBS_KEEP", ""))
    p.add_argument("--word", type=num)
    p = sub.add_parser("flash")
    p.add_argument("file")
    p.add_argument("--addr", type=num, help=".bin 的起始地址(必需)")
    p.add_argument("--keep", help="保护范围，默认 $GDBS_KEEP")
    p.add_argument("--stamp", type=num, help="产品标识字地址，默认 $GDBS_STAMP_ADDR")
    p.add_argument("--force", action="store_true", help="产品标识不同也烧(用户确认后)")
    p.add_argument("--no-reset", action="store_true", help="烧完不复位运行")
    p = sub.add_parser("verify")
    p.add_argument("file")
    p.add_argument("--addr", type=num)
    p = sub.add_parser("send")
    p.add_argument("which", choices=("rtt", "uart"))
    p.add_argument("data")
    p.add_argument("--hex", action="store_true", help="data 是十六进制，例如 '05 10'；收到的也按十六进制打印")
    p.add_argument("--eol", choices=("lf", "crlf", "cr", "none"), default="lf")
    p.add_argument("-t", type=float, default=1.0, help="发送后收多少秒")
    p.add_argument("--serial", default="auto", help="USB 方式的串口设备，默认自动找 /dev/cu.usbmodem*")
    p.add_argument("--baud", type=int, default=115200)
    p = sub.add_parser("gdb")
    p.add_argument("--elf")
    p.add_argument("--timeout", type=float, default=100)
    p.add_argument("cmds", nargs="+", metavar="CMD")
    p = sub.add_parser("usb-server")
    p.add_argument("--target", help="OpenOCD 目标配置，默认 $GDBS_OCD_TARGET")
    p.add_argument("--cputapid", help="兼容芯片的 DPIDR，默认 $GDBS_OCD_CPUTAPID")
    p.add_argument("--serial", help="接了多个调试器时选 USB 序列号，默认 $GDBS_USB_SERIAL")
    p.add_argument("--speed", type=int, default=int(os.environ.get("GDBS_USB_SPEED", "4000")))
    p.add_argument("--rtt", nargs=2, default=("0x20000000", "0x10000"), metavar=("START", "SIZE"),
                   help="RTT 控制块搜索范围")
    p = sub.add_parser("logs")
    p.add_argument("-f", "--follow", action="store_true")
    p = sub.add_parser("dump")
    p.add_argument("which", choices=("rtt", "uart"))
    p.add_argument("--hex", action="store_true")
    p.add_argument("-o", "--output")
    p = sub.add_parser("config")
    p.add_argument("set", nargs="*", metavar="key=value")

    a = ap.parse_args()
    name = a.cmd.replace("-", "_")
    fn = globals()["cmd_" + name]
    probe = None
    try:
        if name in NO_PROBE:
            fn(None, a)
        else:
            probe = make_probe(a)
            if name not in SELF_OPEN:
                probe.open()
            fn(probe, a)
    except Fail as e:
        die(str(e), e.code)
    except Refused:
        die("连接被调试器关闭(访问控制拒绝？被别的连接替换？)", 6)
    finally:
        if probe is not None:
            probe.close()


if __name__ == "__main__":
    main()
