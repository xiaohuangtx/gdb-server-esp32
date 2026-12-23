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
  discover            局域网里的调试器(mDNS)：名字、IP、连着什么芯片、GDB 是否被占着。不连调试端口、不停核
  ping                可达性(网络：只连 HTTP 端口，不停核、不踢人；USB：usb-server 在不在)
  status              目标、Flash、RTT、谁占着 GDB
  read ADDR|SYMBOL    读内存(不停核；网络方式要调试器固件支持 gdbs-watch，旧固件会短暂停核)
  write ADDR VALUE    写内存
  reset [--halt]      复位目标(--halt 只在 USB 方式有用：网络方式断开连接时目标总会继续运行)
  regs [--elf E]      读一次内核寄存器(不需要 gdb)：网络方式是连上那一刻的现场；USB 停核读完再恢复
  halt / resume       停核 / 继续运行(只在 USB 方式；网络方式停核留不到下一条命令，用 regs 或 gdb 子命令)
  fault [--elf E]     分析目标为什么进了故障处理(HardFault 等)
  image FILE          只看镜像：地址段、0xFF 填充、保护范围、指定地址的字(不连设备)
  flash FILE          烧录前检查 + 烧录 hex/bin/elf(网络：调试器增量烧录；USB：OpenOCD program)
  verify FILE         板上 Flash 和镜像是否一致
                      image/flash/verify 给 elf/axf/out 时，同目录有同名、同一次编译生成的 .hex 就用 hex，
                      没有才自己解析 elf
  send rtt|uart DATA  一次性发送并打印 -t 秒内收到的内容(会替换该端口上已有的客户端)
  monitor CMD...      网络：调试器的 monitor 命令(fault、info、rtt、speed ...)；USB：OpenOCD 命令。不需要 gdb
  batch S1 + S2 ...   在同一个连接里依次执行几个子命令(网络方式下停核能保持到 batch 结束)，
                      例如 batch reset --halt + regs --elf E + read 0x20000000 -n 16
  gdb CMD...          arm-none-eabi-gdb 批处理(只在需要回溯调用栈、按类型打印变量时用，要装 gdb)
  usb-server          前台运行 OpenOCD(放后台任务)，给 USB 方式用
  HTTP(要登录管理后台，只在用户要求或 TCP 做不到时用)：
  logs [-f]           调试器自己的运行日志(烧录失败细节、被拒绝的连接)
  dump uart|rtt       调试器缓存的串口 / RTT 输出(最多 32 KB，没人连着时也在缓存串口)
  config [k=v ...]    查看 / 修改调试器设置(串口波特率等)
  flm [list]          芯片特征(内核、ROM 表厂商、DEV_ID)、Flash 驱动、已上传的 FLM 算法
  flm find 型号       在本地 pack 目录(Keil、CMSIS-Toolbox、下载目录)和 Keil 在线 pack 索引里找算法
  flm add 来源 --device 型号 [--dry-run]
                      从 .FLM / .pack / pack 目录 / .pdsc / URL 选算法(按 .pdsc 定 Flash 和 RAM)，
                      只读检查 Flash 和 RAM 能读后上传，并绑定当前芯片(以后自动用它)
  flm bind ID / flm remove ID

退出码：0 成功；1 错误；2 目标未连接 / 连不上调试器；3 写到保护范围；4 目标有读保护；
5 产品标识不同；6 调试器被占用(IDE 持有 GDB 控制连接、访问控制拒绝、要密码)
"""
import argparse
import base64
import json
import os
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # python -I 不会自动加脚本目录
import flm  # noqa: E402
from mcu_common import (Elf, ElfError, Serial, connect_tcp, find_serial, hex_bytes, is_elf,  # noqa: E402
                        list_serial_ports, mdns_browse, resolve, resolve_ip, setup_console)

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
    with open(path, encoding="ascii", errors="replace") as f:
        text = f.read()
    for n, line in enumerate(text.splitlines(), 1):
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


def open_elf(path):
    try:
        return Elf(path)
    except (OSError, ElfError) as e:
        die("读不了 ELF %s：%s" % (path, e))


def load_image(path, bin_addr=None):
    """-> [(addr, bytes)] 按地址升序、相邻合并"""
    if not os.path.isfile(path):
        die("找不到文件 " + path)
    if path.lower().endswith(".bin"):
        if bin_addr is None:
            die(".bin 不含地址，要给 --addr")
        with open(path, "rb") as f:
            return [(bin_addr, f.read())]
    if path.lower().endswith((".elf", ".axf", ".out")) and not is_elf(path):
        die("%s 不是 ELF 文件(TI 老版本的 .out 是 COFF 格式)：请让 IDE 另外输出 .hex" % path)
    if is_elf(path):  # 按文件头认(不看扩展名)：GCC .elf、Keil .axf、IAR/TI .out 都是 ELF
        mem, elf = {}, open_elf(path)
        try:
            segs = elf.load_segments()
        except ElfError as e:
            die(str(e))
        print("elf %s: 取数据方式 %s" % (os.path.basename(path), elf.method))
        for addr, data in segs:
            for i, v in enumerate(data):
                mem[addr + i] = v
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


def to_ihex(segs):
    """[(addr, bytes)] -> Intel HEX 文本"""
    out, upper = [], None

    def rec(addr16, typ, data):
        b = bytes([len(data), addr16 >> 8, addr16 & 0xFF, typ]) + data
        out.append(":%s%02X" % (b.hex().upper(), -sum(b) & 0xFF))
    for addr, data in segs:
        for o in range(0, len(data), 16):
            a = addr + o
            chunk = data[o:o + 16][:0x10000 - (a & 0xFFFF)]  # 不跨 64 KB 边界
            if a >> 16 != upper:
                upper = a >> 16
                rec(0, 4, struct.pack(">H", upper))
            rec(a & 0xFFFF, 0, chunk)
            if len(chunk) < len(data[o:o + 16]):  # 跨边界剩下的部分
                rest = data[o + len(chunk):o + 16]
                upper = (a + len(chunk)) >> 16
                rec(0, 4, struct.pack(">H", upper))
                rec(0, 0, rest)
    out.append(":00000001FF")
    return "\n".join(out) + "\n"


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
    for ext in (".elf", ".axf", ".out"):  # GCC / Keil / IAR、TI
        e = os.path.splitext(path)[0] + ext
        if is_elf(e):
            return e
    return None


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
    elf = elf_of(path)
    if elf:
        print("rtt: %s %s" % (os.path.basename(elf), "有 _SEGGER_RTT(调试版)" if open_elf(elf).has_symbol("_SEGGER_RTT")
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


def touched_ranges(segs, regions):
    """烧录实际会动到的范围：落在 Flash 里的部分按扇区放大(擦除是整扇区，同一扇区里镜像外的字节也被擦掉)，
    其余按字节。regions = [(start, length, sector_size)]"""
    out = []
    for addr, d in segs:
        end = addr + len(d)
        out.append((addr, end))
        for s, n, bs in regions:
            lo, hi = max(addr, s), min(end, s + n)
            if lo < hi:
                out.append((s + (lo - s) // bs * bs, min(s + n, s + -(-(hi - s) // bs) * bs)))
    return out


def keep_violations(segs, regions, keep):
    """[(擦写范围, 保护范围)]：按扇区算，保护范围和要擦的扇区共用时也算"""
    bad = []
    for lo, hi in sorted(set(touched_ranges(segs, regions))):
        for klo, khi in keep:
            if lo < khi and klo < hi:
                bad.append((max(lo, klo), min(hi, khi), klo, khi))
    return bad


def elf_symbol(elf, name):
    """-> (地址, 大小)；大小为 0(汇编里定义的)时按 4"""
    e = open_elf(elf)
    r = e.symbol(name)
    if r:
        return r[0], r[1] or 4
    near = sorted({x[0] for x in e.symbols() if x[0].startswith(name + ".") or x[0].lower() == name.lower()})
    die("%s 里没有符号 %s%s" % (elf, name, "；相近的(static 变量会被改名)：" + " ".join(near[:8]) if near else ""))


def addr2line(elf, pc, lr=None):
    """pc/lr -> 函数 + 源码行(读 elf 的符号表和 DWARF 行号表)"""
    e = open_elf(elf)
    print("  pc -> %s" % e.describe(pc))
    if lr is not None and lr >> 28 != 0xF and lr > 2:  # EXC_RETURN 不是代码地址
        # lr 是返回地址(调用指令的下一条)：往回 2 字节落在调用指令上，和 gdb 回溯一样显示调用处
        print("  lr -> %s (调用处)" % e.describe((lr & ~1) - 2))


# 和调试器 target.xml 的寄存器编号一致(g 包按这个顺序，每个 32 位小端)
REG_NAMES = ["r%d" % i for i in range(13)] + ["sp", "lr", "pc", "xpsr", "msp", "psp",
                                             "primask", "basepri", "faultmask", "control"]
EXCEPTIONS = {1: "Reset", 2: "NMI", 3: "HardFault", 4: "MemManage", 5: "BusFault", 6: "UsageFault",
              7: "SecureFault", 11: "SVCall", 12: "DebugMon", 14: "PendSV", 15: "SysTick"}


def print_regs(regs, elf):
    names = [n for n in REG_NAMES if n in regs]
    for i in range(0, len(names), 4):
        print("  ".join("%-9s 0x%08X" % (n, regs[n]) for n in names[i:i + 4]))
    if "xpsr" in regs:
        vect = regs["xpsr"] & 0x1FF
        print("mode      %s" % ("线程模式" if vect == 0 else "异常 %d %s" % (
            vect, EXCEPTIONS.get(vect, "(IRQ%d)" % (vect - 16) if vect >= 16 else ""))))
        if 2 <= vect <= 7:
            print("** 停在 %s 处理函数里：gdbs.py fault **" % EXCEPTIONS[vect])
    if elf and "pc" in regs:
        addr2line(elf, regs["pc"], regs.get("lr"))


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
        try:
            host = resolve_ip(host)
        except socket.gaierror as e:
            raise Fail("解析不了 %s(%s)：mDNS 不通就改用 IP" % (host, e), 2)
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

    def __init__(self, host, port, timeout=15, watch=False):
        """watch：只读写内存时请求监视连接(qSupported 带 gdbs-watch+)，没人控制时目标也不停。
        调试器固件支持时 self.watch_ok 为真；self.ide_control 表示另有控制连接(多半是 IDE)"""
        try:
            self.s = connect_tcp(host, port, timeout)
        except OSError as e:
            raise Fail("连不上 %s:%d：%s(调试器没上电/不在同一网络/mDNS 解析不了就改用 IP)" % (host, port, e), 2)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b""
        self.ack = True
        feats = self.cmd(b"qSupported:multiprocess-;xmlRegisters=arm" + (b";gdbs-watch+" if watch else b""))
        self.watch_ok = b"gdbs-watch+" in feats
        self.ide_control = b"gdbs-control=1" in feats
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

    def open(self, watch=False):
        """连上 3333。watch：只读写内存，请求不停核的监视连接(调试器固件太旧时退回控制连接，会短暂停核)。
        被访问控制拒绝(连上立即被关闭)且有 GDBS_PASSWORD 时，经 HTTP 登录一次放行本机再试"""
        for attempt in (0, 1):
            try:
                self.rsp = Rsp(self.host, self.port, watch=watch)
                if watch and not self.rsp.watch_ok and not self.rsp.watcher:
                    print("### 调试器固件不支持不停核读取(gdbs-watch)：这次目标会短暂暂停；升级调试器固件后不再停核",
                          file=sys.stderr)
                return self.rsp
            except Refused:
                if attempt or not os.environ.get("GDBS_PASSWORD"):
                    raise Fail("%s:%d 连上就被关闭：调试器开了访问控制，本机不在白名单里(也可能 GDB 服务被关闭了)。"
                               "请用户在管理后台「设置 → 访问控制」把本机加入白名单(一次即可)，"
                               "或给 GDBS_PASSWORD 让脚本登录一次放行本机(默认 8 小时)" % (self.host, self.port), 6)
                Http(self.host).call("GET", "/api/status")
                print("### 已经 HTTP 登录，放行本机", file=sys.stderr)

    def is_open(self):
        return self.rsp is not None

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
            print("### 控制连接：目标暂停中，结束后继续运行", file=sys.stderr)

    def status(self):
        r = self.rsp
        if r.watch_ok:
            mode = "监视连接(目标没有暂停)；GDB 控制连接%s" % ("被别人(多半是 IDE)占着" if r.ide_control else "空闲")
        elif r.watcher:
            mode = "只读监视连接：GDB 控制连接被别人(多半是 IDE)占着"
        else:
            mode = "控制连接(目标暂停中，结束后继续运行)"
        print("device  %s:%d  %s" % (self.host, self.port, mode))
        if r.watcher and not r.watch_ok:
            # 旧固件的监视连接：monitor 会接管控制权、踢掉 IDE，只看 Flash 布局
            for start, length, bs in r.flash_regions():
                print("flash   0x%08X+0x%X  sector 0x%X" % (start, length, bs))
        else:
            # 控制连接，或新固件的监视连接(monitor info / rtt 是只读查询，不接管)
            print(r.monitor("info").rstrip())
            print(r.monitor("rtt").rstrip())
            if not r.watcher and r.stop.startswith(b"T0b"):
                print("** 目标停在故障上(SIGSEGV)：gdbs.py fault **")
        try:
            vect = struct.unpack("<I", r.read(0xE000ED04, 4))[0] & 0x1FF  # ICSR.VECTACTIVE
            if 2 <= vect <= 7:
                print("** 目标卡在 %s 处理函数里：gdbs.py fault **" % {
                    2: "NMI", 3: "HardFault", 4: "MemManage", 5: "BusFault", 6: "UsageFault", 7: "SecureFault"}[vect])
        except Fail:
            pass

    # 断开连接时调试器一定让目标继续运行：停核只持续到这条命令结束
    STAYS_HALTED = ("网络方式下命令结束断开连接时，调试器一定让目标继续运行，停核留不到下一条命令。"
                    "看一次现场用 regs；要停着连续做几件事，用 batch 在一个连接里做完"
                    "(例如 batch reset --halt + regs + read 0x20000000 -n 16)；或改用 USB 方式")

    @classmethod
    def unsupported(cls, name, a, in_batch=False):
        """网络方式做不到的用法，连接之前就拒绝(连上 3333 就会停核，不要白停一次)。
        batch 里所有步骤共用一个连接，停核能保持到 batch 结束，所以 halt、reset --halt 可以用"""
        if name == "resume":
            return ("resume：网络方式下命令结束断开连接时目标都会继续运行，不需要 resume。"
                    "目标还停着多半是用户的 IDE 停住了它，在 IDE 里继续")
        if name == "halt" and not in_batch:
            return "halt：" + cls.STAYS_HALTED
        if name == "reset" and a.halt and not in_batch:
            return "reset --halt：" + cls.STAYS_HALTED
        if name == "flash" and a.no_reset:
            return ("flash --no-reset：" + cls.STAYS_HALTED +
                    "。而且不复位的话，目标会从烧录前停住的地方接着跑新代码")
        return None

    def reset(self, halt):
        self.control("复位")
        print(self.rsp.monitor("reset halt" if halt else "reset run").rstrip())

    def halt(self):
        self.control("停核")
        print(self.rsp.monitor("halt").rstrip())

    def monitor(self, cmds):
        if not (self.rsp.watch_ok and all(c.strip() in READONLY_MONITOR for c in cmds)):
            self.control("monitor 命令")
        for c in cmds:
            print(self.rsp.monitor(c).rstrip())

    def regs(self, elf):
        r = self.rsp
        g = r.cmd(b"g")
        if len(g) < 8 * len(REG_NAMES) or g.startswith(b"E"):
            raise Fail("读寄存器失败(目标没连上？)：%r" % g[:16], 2)
        vals = struct.unpack("<%dI" % len(REG_NAMES), bytes.fromhex(g[:8 * len(REG_NAMES)].decode()))
        if r.watcher:
            print("### 只读监视连接(IDE 连着)：IDE 让目标停着时是当前值；目标在运行时是 IDE 上次停下时的值(全 0 = 没有)",
                  file=sys.stderr)
        else:
            print("### 控制连接：目标停着时读到的现场，命令结束断开后继续运行", file=sys.stderr)
        print_regs(dict(zip(REG_NAMES, vals)), elf)


    def fault(self, elf):
        self.control("故障分析")
        text = self.rsp.monitor("fault")
        print(text.rstrip())
        m = re.search(r"pc (0x[0-9a-f]+)\s+lr (0x[0-9a-f]+)", text)
        if m and elf:
            addr2line(elf, int(m.group(1), 16), int(m.group(2), 16))

    def check_flash_access(self):
        self.control("烧录")

    def sector_layout(self):
        """[(start, length, sector_size)]，拿不到时为空"""
        return self.rsp.flash_regions()

    def flash(self, path, segs, a):
        r = self.rsp
        regions = r.flash_regions()
        if not regions:
            raise Fail("目标没有 Flash 驱动(monitor info 显示 no driver)：要用户在管理后台「Flash 算法」页上传芯片的 FLM")
        # 调试器按扇区大小分段报告(STM32F4：16K、64K、128K 各一段)：一个段可以跨几段，每段按自己的扇区对齐
        erase = []
        for addr, d in segs:
            end, covered = addr + len(d), addr
            for s, n, bs in sorted(regions):
                lo, hi = max(covered, s), min(end, s + n)
                if lo >= hi:
                    continue
                if lo != covered:  # 中间有不是 Flash 的空隙
                    break
                erase.append((s + (lo - s) // bs * bs, s + -(-(hi - s) // bs) * bs))
                covered = hi
            if covered != end:
                raise Fail("段 0x%08X-0x%08X 不在 Flash 范围内(%s)" % (addr, end, ", ".join(
                    "0x%08X+0x%X" % (s, n) for s, n, _ in regions)))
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

    def open(self, watch=False):
        self.ocd = Ocd(self.port)
        return self.ocd

    def is_open(self):
        return self.ocd is not None

    def close(self):
        if self.ocd:
            self.ocd.close()
            self.ocd = None

    def note_halt(self):
        pass

    def check_flash_access(self):
        pass

    def sector_layout(self):
        """[(start, length, sector_size)]：每个扇区一项(OpenOCD flash info N sectors)，拿不到时为空"""
        regions = []
        for bank in range(64):
            text = self.ocd.try_("flash info %d sectors" % bank)
            if text is None:
                break
            m = re.search(r"^#\d+ : \S+ at (0x[0-9a-fA-F]+)", text, re.M)
            if not m:
                break
            base = int(m.group(1), 16)
            for off, size in re.findall(r"^\s*#\s*\d+: (0x[0-9a-fA-F]+) \((0x[0-9a-fA-F]+) ", text, re.M):
                size = int(size, 16)
                if size:
                    regions.append((base + int(off, 16), size, size))
        return regions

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

    def read_regs(self, names):
        """目标要已经停着。OpenOCD 里 xpsr 叫 xPSR；M0 没有 basepri/faultmask，读不到的不返回"""
        regs = {}
        for name in names:
            m = re.search(r"0x[0-9a-fA-F]+", self.ocd.try_("reg %s" % ("xPSR" if name == "xpsr" else name)) or "")
            if m:
                regs[name] = int(m.group(0), 16)
        return regs

    def halted(self):
        """停核读现场，读完恢复原来的状态：-> (原来是否在运行, 恢复函数)"""
        o = self.ocd
        was_running = o("[target current] curstate") == "running"
        o("halt")
        return was_running, (lambda: o("resume") if was_running else None)

    def regs(self, elf):
        was_running, restore = self.halted()
        try:
            regs = self.read_regs(REG_NAMES)
        finally:
            restore()
        print("### %s" % ("目标原来在运行：停核读完已继续运行" if was_running else "目标停着(halt 状态，resume 继续)"),
              file=sys.stderr)
        print_regs(regs, elf)

    def halt(self):
        self.ocd("halt")
        pc = self.read_regs(["pc"]).get("pc")
        print("halted%s  (resume 继续；USB 方式停核会一直保持)" % ("  pc 0x%08X" % pc if pc is not None else ""))

    def resume(self):
        self.ocd("resume")
        print("running")

    def monitor(self, cmds):
        """USB 方式：OpenOCD 命令"""
        for c in cmds:
            out = self.ocd(c)
            if out:
                print(out)

    def fault(self, elf):
        """OpenOCD 没有调试器那样的故障分析：停核读出关键寄存器和压栈的现场，再继续运行"""
        was_running, restore = self.halted()
        try:
            regs = dict.fromkeys(("pc", "lr", "sp", "xpsr", "msp", "psp"), 0)
            regs.update(self.read_regs(list(regs)))
            vect = regs["xpsr"] & 0x1FF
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
            restore()

    def flash(self, path, segs, a):
        """把检查过的数据写成临时 hex 再交给 OpenOCD：不让 OpenOCD 自己解析 elf/axf，
        保证烧进去的字节和上面检查(保护范围、产品标识)用的完全一样"""
        o = self.ocd
        total = sum(len(d) for _, d in segs)
        with tempfile.TemporaryDirectory() as d:
            hexfile = os.path.join(d, "image.hex")
            with open(hexfile, "w", encoding="ascii") as f:
                f.write(to_ihex(segs))
            args = "{%s} verify%s" % (hexfile.replace("\\", "/"), "" if a.no_reset else " reset")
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


def cmd_ping(p, a):
    """可达性检查：网络方式只连 HTTP 端口——3333 一连就停核，19021/19022 一连就踢掉已有的客户端"""
    if a.usb or os.environ.get("GDBS_USB") == "1":
        port = env_port("GDBS_OCD_TCL_PORT", "6666")
        try:
            socket.create_connection(("127.0.0.1", port), timeout=2).close()
        except OSError:
            raise Fail("本机 OpenOCD(Tcl 端口 %d)没在运行：先在后台运行 gdbs.py usb-server" % port, 2)
        ports = list_serial_ports()
        print("usb-server OK  127.0.0.1:%d；串口 %s" % (port, " ".join(
            "%s%s" % (d, "(%04x:%04x)" % (v, i) if v is not None else "") for d, v, i in ports) or "没找到"))
        return
    host = a.host or os.environ.get("GDBS_HOST")
    if not host:
        die("没有调试器地址：加 --host gdb-xxxxxx.local(或 IP)，或设 GDBS_HOST", 2)
    port = env_port("GDBS_HTTP_PORT", "80")
    t0 = time.time()
    try:
        socket.getaddrinfo(host, port, type=socket.SOCK_STREAM)
        via = ""
    except socket.gaierror:
        via = "，系统解析不了，脚本自己查的 mDNS"
    try:
        infos = resolve(host, port)
    except socket.gaierror as e:
        raise Fail("解析不了 %s(%s)：调试器没上电、不在同一网络，或 mDNS 不通(改用 IP)" % (host, e), 2)
    t1 = time.time()
    errors = []
    for family, addr in infos:  # 可能先给 IPv6：挨个试
        s = socket.socket(family, socket.SOCK_STREAM)
        s.settimeout(3)
        try:
            s.connect(addr)
            break
        except OSError as e:
            errors.append("%s：%s" % (addr[0], e))
        finally:
            s.close()
    else:
        raise Fail("%s 端口 %d 连不上(%s)：调试器没上电、不在同一网络，或 GDBS_HTTP_PORT 不对" % (
            host, port, "；".join(errors)), 2)
    t2 = time.time()
    print("%s -> %s  解析 %.0f ms%s，端口 %d 连通 %.0f ms(没碰调试端口，目标没停)" % (
        host, addr[0], (t1 - t0) * 1000, via, port, (t2 - t1) * 1000))
    if t1 - t0 > 1 and addr[0] != host:
        print("mDNS 解析慢：之后可以直接用 IP，GDBS_HOST=%s" % addr[0])


def discover_status(ip):
    """不带密码取 /api/status -> (状态 dict, 说明)。不发 GDBS_PASSWORD：扫到的设备不一定是用户的"""
    port = env_port("GDBS_HTTP_PORT", "80")
    url = "http://%s%s/api/status" % (ip, "" if port == 80 else ":%d" % port)
    try:
        with urllib.request.urlopen(url, timeout=3) as r:
            return json.loads(r.read().decode("utf-8", "replace")), ""
    except urllib.error.HTTPError as e:
        return None, "设了管理密码，看不到目标" if e.code == 401 else "HTTP %d" % e.code
    except (urllib.error.URLError, OSError, ValueError) as e:
        return None, "HTTP 连不上(%s)" % getattr(e, "reason", e)


def discover_text(st):
    """/api/status -> 一行说明：目标、谁在用"""
    t = st.get("target", {})
    if t.get("external"):
        tgt = "目标被 USB/elaphureLink 占着%s" % ("(%s)" % t["external_host"] if t.get("external_host") else "")
    elif t.get("attached"):
        tgt = "%s %s，%s" % (t.get("core") or "?", (t.get("flash") or "Flash: no driver"), t.get("state") or "?")
    else:
        tgt = "目标未连接" + ("(%s)" % t["error"] if t.get("error") else "")
    parts = [st.get("version") or "?", tgt]
    if st.get("gdb", {}).get("connected"):
        parts.append("GDB 被 %s 占着" % (st["gdb"].get("client") or "别人"))
    return "  ".join(parts)


def cmd_discover(p, a):
    """局域网里的调试器：mDNS 找 _gdbserver._tcp 服务，不连调试端口、不停核"""
    found = mdns_browse("_gdbserver._tcp.local", timeout=a.t)
    if not found:
        raise Fail("局域网里没找到调试器(mDNS 没有应答)：调试器没上电、和电脑不在同一网络(路由器开了 AP 隔离、"
                   "访客网络)，或防火墙拦了 UDP 5353 的应答。知道地址就直接 --host 名字或 IP", 2)
    gdb_port = env_port("GDBS_GDB_PORT", "3333")
    rows = []
    for inst, v in sorted(found.items(), key=lambda x: (x[1]["host"] or x[0]).lower()):
        host = v["host"] or inst
        st, why = discover_status(v["ip"]) if v["ip"] and not a.no_status else (None, "")
        line = "%-22s %-15s" % (host, v["ip"] or "(没有 IPv4 地址)")
        if v["port"] and v["port"] != gdb_port:
            line += " GDB 端口 %d" % v["port"]
        line += "  " + (discover_text(st) if st else why)
        rows.append(line.rstrip())
    print("找到 %d 个调试器(没连调试端口，目标没停)：" % len(rows))
    for r in rows:
        print("  " + r)
    print("之后的命令用 --host <名字>(mDNS 慢或不通时用 IP)")


def symbol_or_addr(a):
    try:
        return num(a.what), None
    except ValueError:
        if not a.elf:
            die("按符号名要给 --elf")
        return elf_symbol(a.elf, a.what)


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


def cmd_regs(p, a):
    p.regs(a.elf)


def cmd_halt(p, a):
    p.halt()


def cmd_resume(p, a):
    p.resume()


def cmd_monitor(p, a):
    p.monitor(a.cmds)


def prefer_hex(path):
    """编译生成了 hex 就烧 hex：给的是 elf/axf/out 时，换成同目录同名、不比它旧的 .hex(IDE/构建自己转的，最可靠)。
    没有 hex，或 hex 比 elf 旧(不是这次编译生成的，烧了就是旧固件)，才自己解析 elf"""
    if not is_elf(path):
        return path
    name = os.path.basename(path)
    for ext in (".hex", ".HEX", ".ihex"):
        h = os.path.splitext(path)[0] + ext
        if not os.path.isfile(h):
            continue
        age = os.path.getmtime(path) - os.path.getmtime(h)
        if age <= 2:  # hex 在链接之后生成，同一次编译时不会比 elf 旧
            print("### 用编译生成的 %s(和 %s 同一次编译；有 hex 就不解析 elf)" % (os.path.basename(h), name))
            return h
        print("### %s 比 %s 旧 %.0f s，不是这次编译生成的，不用它：解析 %s" % (os.path.basename(h), name, age, name))
        return path
    print("### 没有和 %s 同名的 .hex：解析 %s" % (name, name))
    return path


def cmd_image(p, a):
    a.file = prefer_hex(a.file)
    segs = load_image(a.file, a.addr)
    sys.exit(3 if describe_image(a.file, segs, parse_ranges(a.keep), a.word) else 0)


def cmd_flash(p, a):
    keep = parse_ranges(a.keep if a.keep is not None else os.environ.get("GDBS_KEEP"))
    stamp = a.stamp if a.stamp is not None else (num(os.environ["GDBS_STAMP_ADDR"])
                                                if os.environ.get("GDBS_STAMP_ADDR") else None)
    if a.file.lower().endswith(".bin") and a.addr is None:
        die(".bin 不含地址，要给 --addr(应用不在 Flash 起始处时尤其不能省)")
    a.file = prefer_hex(a.file)
    segs = load_image(a.file, a.addr)
    if describe_image(a.file, segs, keep, stamp):
        raise Fail("镜像会写到保护范围，拒绝烧录(确认要烧整片再去掉 --keep / GDBS_KEEP)", 3)
    if not p.is_open():  # 镜像检查不需要目标：检查过了才连(连上就会停核)；batch 里已经连着
        p.open()
    p.check_flash_access()
    if keep:
        # 擦除按整扇区：保护范围和镜像在同一扇区里也会被擦掉，按调试器报告的扇区布局再查一遍
        regions = p.sector_layout()
        if not regions:
            raise Fail("拿不到目标的 Flash 扇区布局，没法确认保护范围不会被整扇区擦掉，拒绝烧录", 3)
        bad = keep_violations(segs, regions, keep)
        for lo, hi, klo, khi in bad:
            print("PROTECTED: 擦除 0x%08X-0x%08X(整扇区)，在保护范围 0x%08X-0x%08X 内" % (lo, hi, klo, khi),
                  file=sys.stderr)
        if bad:
            raise Fail("保护范围和镜像在同一个扇区里，擦除会清掉它，拒绝烧录(保护范围要按扇区对齐，"
                       "或者改镜像的地址)", 3)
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
    a.file = prefer_hex(a.file)
    segs = load_image(a.file, a.addr)
    p.note_halt()
    bad = p.verify(segs)
    if bad is None:
        print("MATCH: 板上的 Flash 和 %s 一致" % os.path.basename(a.file))
    else:
        print("DIFFERENT: 0x%08X 起的数据和镜像不同" % bad)
        sys.exit(1)


def cmd_send(p, a):
    eol = {"lf": "\n", "crlf": "\r\n", "cr": "\r", "none": ""}[a.eol]
    payload = hex_bytes(a.data) if a.hex else (a.data + eol).encode()
    if a.which == "uart" and p.kind == "usb":
        try:
            dev = Serial(find_serial(a.serial), a.baud)
            dev.write(payload)
        except OSError as e:
            raise Fail(str(e), 2)

        def rd(timeout):
            return dev.read(timeout)
    else:
        host = "127.0.0.1" if p.kind == "usb" else p.host
        port = env_port("GDBS_UART_PORT", "19022") if a.which == "uart" else env_port("GDBS_RTT_PORT", "19021")
        try:
            dev = connect_tcp(host, port, 5)
        except OSError as e:
            raise Fail("连不上 %s:%d：%s" % (host, port, e), 2)
        dev.sendall(payload)

        def rd(timeout):
            if not select.select([dev], [], [], timeout)[0]:
                return b""
            d = dev.recv(4096)
            if not d:
                raise ConnectionError("连接被关闭(访问控制拒绝？被别的客户端替换？)")
            return d
    print("### sent %r, 收 %.1f s ..." % (payload, a.t), file=sys.stderr)
    got, deadline = b"", time.time() + a.t
    try:
        while time.time() < deadline:
            got += rd(min(0.2, max(0.01, deadline - time.time())))
    except OSError as e:
        print("### %s" % e, file=sys.stderr)
    finally:
        dev.close()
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
        die("找不到 arm-none-eabi-gdb(设 GDBS_GDB)。大多数事不需要 gdb：寄存器 regs、内存 read/write、"
            "monitor 命令 monitor、停着做几件事 batch；只有回溯调用栈、按类型打印变量才要 gdb")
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
    sys.exit(run_gdb(resolve_ip(p.host), p.port, a.elf, a.cmds, a.timeout).returncode)


def openocd_too_old(openocd):
    """OpenOCD 0.12 起才有用到的 Tcl read_memory/write_memory 和 adapter serial：旧版返回它的版本号，
    够新或看不出来(含 0.11.0+dev 之类的开发版)返回 None"""
    try:
        out = subprocess.run([openocd, "--version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             timeout=10).stdout.decode("utf-8", "replace")
    except (OSError, subprocess.SubprocessError):
        return None
    m = re.search(r"Open On-Chip Debugger v?(\d+)\.(\d+)\.(\d+)(\S*)", out)
    if not m or "dev" in m.group(4) or (int(m.group(1)), int(m.group(2))) >= (0, 12):
        return None
    return "%s.%s.%s" % m.group(1, 2, 3)


def ocd_port(name, value):
    """OpenOCD 设端口的 Tcl 命令：0.12.0 正式版只有 gdb_port，之后的开发版改叫 gdb port(旧名报 DEPRECATED)，
    先试新名字，不行再用旧的"""
    return "if {[catch {%s port %s}]} {%s_port %s}" % (name, value, name, value)


def cmd_usb_server(p, a):
    """前台运行 OpenOCD；找到 RTT 控制块之前一直重试 rtt start。--stop 让正在运行的那个退出"""
    tcl_port = env_port("GDBS_OCD_TCL_PORT", "6666")
    if a.stop:
        try:
            ocd = Ocd(tcl_port)
        except Fail:
            print("usb-server 没在运行")
            return
        try:
            ocd.raw("shutdown")  # OpenOCD 退出，usb-server 随后退出
        except (Fail, OSError):
            pass
        print("usb-server 已停止")
        return
    openocd = shutil.which("openocd")
    if not openocd:
        die("找不到 openocd：macOS brew install open-ocd；Linux 用发行版的 openocd 包；"
            "Windows 下载 xPack OpenOCD 并把 bin 加进 PATH。网络方式不需要 OpenOCD")
    old = openocd_too_old(openocd)
    if old:
        die("OpenOCD %s 太旧，要 0.12 或更新(Ubuntu 22.04 等发行版自带的是 0.11)：改装 xPack OpenOCD "
            "(github.com/xpack-dev-tools/openocd-xpack)，把它的 bin 放到 PATH 前面" % old)
    target = a.target or os.environ.get("GDBS_OCD_TARGET")
    if not target:
        die("要给目标配置：--target target/stm32f0x.cfg 或 GDBS_OCD_TARGET(OpenOCD scripts/target/ 下)")
    vidpid = os.environ.get("GDBS_USB_VIDPID")  # 不给时 OpenOCD 找产品名带 CMSIS-DAP 的设备
    tapid = a.cputapid or os.environ.get("GDBS_OCD_CPUTAPID")
    serial = a.serial or os.environ.get("GDBS_USB_SERIAL")
    rtt_port = os.environ.get("GDBS_RTT_PORT", "19021")
    # 调试器是 CMSIS-DAP v2(USB bulk)；不指定时 OpenOCD 还会试 HID 和 TCP 后端
    cmd = [openocd, "-f", "interface/cmsis-dap.cfg", "-c", "catch {cmsis-dap backend usb_bulk}"]
    if vidpid:
        vp = vidpid.replace(":", " ")  # 新版 adapter usb vid_pid，0.12 正式版 cmsis_dap_vid_pid
        cmd += ["-c", "if {[catch {adapter usb vid_pid %s}]} {cmsis_dap_vid_pid %s}" % (vp, vp)]
    if serial:
        cmd += ["-c", "adapter serial %s" % serial]
    speed_env = os.environ.get("GDBS_USB_SPEED")
    speed = a.speed if a.speed is not None else int(speed_env) if speed_env else 4000
    cmd += ["-c", "transport select swd", "-c", "adapter speed %d" % speed]
    if tapid:
        cmd += ["-c", "set CPUTAPID %s" % tapid]
    cmd += ["-f", target]
    if a.speed is not None or speed_env:
        # 目标配置会改 SWD 时钟(stm32f4x 还在 reset-init 里调到 8 MHz)：指定了就在它之后再设一次，
        # reset-init 里原来的(时钟、PLL 设置)保留，最后再设回指定的
        cmd += ["-c", "adapter speed %d" % speed,
                "-c", 'set _gdbs_t [target current]; $_gdbs_t configure -event reset-init '
                      '"[$_gdbs_t cget -event reset-init]\n adapter speed %d"' % speed]
    cmd += [
            "-c", "bindto 127.0.0.1",
            "-c", ocd_port("gdb", os.environ.get("GDBS_GDB_PORT", "3333")),
            "-c", ocd_port("tcl", tcl_port),
            "-c", ocd_port("telnet", "disabled"),
            # GDB 断开后让目标继续运行(和网络方式一致)
            "-c", "[target current] configure -event gdb-detach { catch resume }",
            "-c", "init",
            "-c", "rtt setup %s %s {SEGGER RTT}" % tuple(a.rtt),
            "-c", "rtt server start %s 0" % rtt_port]
    print("### " + " ".join("'%s'" % c if " " in c else c for c in cmd), flush=True)
    proc = subprocess.Popen(cmd)

    def stop(signum, frame):
        raise KeyboardInterrupt

    # 后台任务被停掉时发的是 SIGTERM(或 SIGHUP、Windows 的 SIGBREAK)：也要带走 OpenOCD，
    # 否则它留下来一直占着 USB，网络方式也一直被挡着
    for name in ("SIGTERM", "SIGHUP", "SIGBREAK"):
        if hasattr(signal, name):
            signal.signal(getattr(signal, name), stop)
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
        try:
            proc.wait(5)
        except subprocess.TimeoutExpired:
            proc.kill()
        print("### usb-server 已停止，OpenOCD 已退出", flush=True)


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
    # 末尾依次是：终端切换表 / 空闲间隔表(各 8 B 一项)、收到时间表(8 B 一项)、发送记录(X-Log-Sent 字节)，都去掉
    hdr = lambda k: int(h.get(k, "0") or 0)
    tail = 8 * hdr("X-Rtt-Terminals" if a.which == "rtt" else "X-Uart-Gaps") + 8 * hdr("X-Log-Times") + hdr("X-Log-Sent")
    data = data[:len(data) - tail] if tail else data
    notes = h.get("X-Rtt-Notes" if a.which == "rtt" else "X-Uart-Notes")
    if notes:
        print("### notes: " + notes, file=sys.stderr)
    if a.output:
        with open(a.output, "wb") as f:
            f.write(data)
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


# ------------------------------------------------- FLM 烧录算法(HTTP；add 的只读检查走 3333 的监视连接)


def flm_api(a):
    if a.usb or os.environ.get("GDBS_USB") == "1":
        raise Fail("flm 只用于网络方式：USB 方式由 OpenOCD 自带的 Flash 驱动烧录")
    return http_of(a)


def flm_driver_text(target):
    if not target.get("attached"):
        return "目标未连接" + ("(%s)" % target["error"] if target.get("error") else "")
    if not target.get("flash"):
        return "没有(no driver)：这颗芯片要上传 FLM 算法"
    size, readable = target.get("flash_size", 0), target.get("flash_readable", 0)
    return "%s%s，0x%08X 起 %s%s" % (
        target["flash"], "" if target.get("flm_id", -1) >= 0 else "(内置驱动)", target.get("flash_start", 0),
        flm.size_text(size), "(调试口能读到 %s，算法也用于容量更大的芯片)" % flm.size_text(readable)
        if 0 < readable < size else "")


def flm_rule_tuple(r):
    return tuple(r.get(k, 0) for k in ("cpuid", "rom_id", "addr", "mask", "value"))


def cmd_flm(p, a):
    {"list": flm_list, "find": flm_find, "add": flm_add, "bind": flm_bind,
     "remove": flm_remove}[a.flm_cmd or "list"](a)


def flm_list(a):
    api = flm_api(a)
    data = api.call("GET", "/api/flm")
    target = api.call("GET", "/api/status").get("target", {})
    chip = data.get("chip")
    if chip:
        print("芯片：" + flm.chip_text(chip))
        hint = flm.chip_hint(chip)
        if hint:
            print("      DEV_ID 对应 " + hint)
    print("Flash 驱动：" + flm_driver_text(target))
    if not data.get("available"):
        print("调试器没有 flm 分区：要用串口烧一次完整固件(带新分区表)才能上传算法")
        return
    items = data.get("items", [])
    print("已上传的算法 %d / %d：" % (len(items), data.get("capacity", 0)))
    for f in items:
        marks = [m for m, on in (("当前使用", f["id"] == data.get("active")), ("强制使用", f["id"] == data.get("forced")),
                                 ("默认", f["id"] == data.get("default"))) if on]
        print("  #%d %s%s" % (f["id"], f["name"], "  [%s]" % "，".join(marks) if marks else ""))
        rules = ["%s%s" % ("[当前芯片] " if chip and flm_rule_tuple(r) == flm_rule_tuple(chip) else "", flm.chip_text(r))
                 for r in f.get("rules", [])]
        print("     %s · Flash 0x%08X 起 %s · 扇区 %s · RAM 0x%08X+0x%X · 规则：%s" % (
            f.get("device", ""), f["flash_start"], flm.size_text(f["flash_size"]), f.get("sectors", ""),
            f["ram_start"], f["ram_size"], "；".join(rules) or "没有"))


def flm_find(a):
    kw = a.keyword.strip()
    if len(kw) < 3:
        die("型号至少写 3 个字符，例如 STM32F407VG、GD32F303、nRF52840")
    found = flm.find_local(kw, a.dir or [], 6)
    found += flm.find_local(kw, flm.pack_roots(), 5)
    downloads = os.path.join(os.path.expanduser("~"), "Downloads")
    if os.path.isdir(downloads):
        found += flm.find_local(kw, [downloads], 1)
    if found:
        print("本地：")
        for r in found:
            devs = r["devices"]
            print("  [%s] %s%s" % (r["kind"], r["path"], "  (%s)" % r["pack"] if r["pack"] else ""))
            if devs:
                print("      型号：%s%s" % (", ".join(devs[:12]), " ...(共 %d 个)" % len(devs) if len(devs) > 12 else ""))
    else:
        print("本地：没找到(查过 %s)" % ", ".join(flm.pack_roots() + (a.dir or []) + [downloads]) or "本地：没找到")
    online = []
    if not a.offline:
        try:
            online = flm.find_online(kw, flm.load_index())[:10]
        except flm.FlmError as e:
            print("在线：读不了 Keil 的 pack 索引(%s)" % e)
        else:
            print("在线(Keil pack 索引)：" if online else "在线(Keil pack 索引)：没有名字相近的 pack")
            for r in online:
                print("  %s  (%s.%s %s)" % (r["url"], r["vendor"], r["name"], r["version"]))
    if found or online:
        print("下一步：gdbs.py flm add <上面的路径或 URL> --device <型号> --dry-run(在线的 pack 只下载用到的部分)")
    else:
        raise Fail("没找到 %s 的算法：问用户芯片厂商的 CMSIS-Pack 在哪，或换个写法(系列名，例如 STM32F4、GD32F30)" % kw)


def flm_pick(a):
    """-> (FLM 解析结果, 名称, ram_start, ram_size, 这个型号的 Flash 大小或 None)；打印选择过程"""
    try:
        pack = flm.Pack(a.src)
    except flm.FlmError as e:
        raise Fail(str(e))
    try:
        if pack.http:
            print("### 在线 pack %s(%s)，只下载用到的部分" % (pack.http.url, flm.size_text(pack.http.size)))
        devs, note = pack.devices()
        dev = alg = None
        if pack.flm_data is not None:
            path = next(iter(pack.files.values()))
        elif devs:
            dev, why = flm.select_device(devs, a.device)
            print("芯片：%s%s" % (dev["name"], "(%s)" % why if why else ""))
            alg = flm.select_algorithm(dev["algorithms"], a.algo)
            for x in dev["algorithms"]:
                print("  %s %s" % ("->" if x is alg else "  ", flm.algorithm_text(x)))
            path = alg["path"]
        else:
            if note:
                print("### " + note)
            flms = pack.flms()
            cands = [x for x in flms if a.algo and a.algo.lower() in x.rsplit("/", 1)[-1]] if a.algo else flms
            if len(cands) != 1:
                raise Fail("要用 --algo 从这些算法里选一个：%s" % ", ".join(pack.files[x] for x in flms))
            path = pack.files[cands[0]]
        f = flm.parse_flm(pack.read(path))
        if pack.http:
            print("### 下载了 %s" % flm.size_text(pack.http.downloaded))
    except flm.FlmError as e:
        raise Fail(str(e))
    finally:
        pack.close()
    chip_size = flm.chip_flash_size(f, alg, dev)
    ram_start, ram_size = flm.default_ram(f, dev, alg)
    if a.ram:
        ram_start, ram_size = a.ram
        ram_from = "--ram"
    elif alg and alg.get("ram_start") is not None and alg.get("ram_size"):
        ram_from = ".pdsc 里这个算法的 RAMstart/RAMsize"
    elif dev and dev.get("ram"):
        ram_from = ".pdsc 里芯片的 RAM(只取够用的大小)"
    else:
        ram_from = "默认值，没有芯片信息：要确认芯片的 RAM 在这里，否则用 --ram 给"
    stem = os.path.splitext(path.replace("\\", "/").rsplit("/", 1)[-1])[0]
    # 默认用 FLM 自己的设备描述(和管理后台一样)：算法不专属于某个型号，同一个算法再上传时能认出来
    name = a.name or f["device"].strip() or stem
    name = flm.utf8(name, 63).decode("utf-8")
    print("文件：%s" % path)
    print("名称：%s" % name)
    print("设备描述：%s" % f["device"])
    print("Flash：0x%08X 起 %s(算法的完整范围)，扇区 %s，页 %d B，擦除值 0x%02X，整片擦除%s" % (
        f["start"], flm.size_text(f["size"]), flm.describe_sectors(f), f["page"], f["empty"],
        "支持" if f["erase_chip"] != flm.NO_ENTRY else "不支持"))
    if chip_size is None:
        print("这个型号的 Flash：不知道(没有 .pdsc 的芯片信息)，只读检查只查起始地址")
    else:
        print("这个型号的 Flash：%s%s" % (flm.size_text(chip_size), "" if chip_size == f["size"] else
                                          "(比算法小：记录里不截短，同一种芯片容量更大的型号也能用)"))
    print("RAM：0x%08X+0x%X(%s；算法至少要 %d B)" % (ram_start, ram_size, ram_from, f["required"]))
    if ram_start % 4:
        raise Fail("RAM 起始地址要 4 字节对齐")
    if ram_size < f["required"]:
        raise Fail("RAM 不够：算法至少要 %d B(代码 %d B + 一页 %d B + 栈)" % (f["required"], len(f["image"]), f["page"]))
    return f, name, ram_start, ram_size, chip_size


def flm_check(a, f, ram_start, ram_size, chip_size):
    """只读检查：这个型号的 Flash 两端(不知道大小就只查起始)和 RAM 两端在芯片上都能读(监视连接，不停核)"""
    probe = NetProbe(a)
    probe.open(watch=True)
    bad = []
    checks = [("Flash 起始", f["start"])]
    if chip_size:
        checks.append(("Flash 末尾", f["start"] + chip_size - 4))
    checks += [("RAM 起始", ram_start), ("RAM 末尾", ram_start + ram_size - 4)]
    try:
        for what, addr in checks:
            try:
                probe.read(addr, 4)
            except Fail:
                bad.append("%s 0x%08X" % (what, addr))
    finally:
        probe.close()
    if bad:
        raise Fail("只读检查不过：%s 读不了。多半是型号选错了(Flash 容量或 RAM 不对)，也可能芯片开了读保护。"
                   "确认没选错时才加 --no-check" % "、".join(bad))
    print("只读检查：Flash 0x%08X%s、RAM 0x%08X-0x%08X 两端都能读" % (
        f["start"], "-0x%08X" % (f["start"] + chip_size - 1) if chip_size else "", ram_start, ram_start + ram_size - 1))


def same_algorithm(item, f, name, ram_start, ram_size):
    """调试器里的 item 是不是这个算法：代码、Flash 参数(含扇区表、超时、空值)、RAM 都一样。名称不算(管理后台可以改名)。
    旧固件不报 algo_crc 时只能比代码 CRC 和主要参数；更旧的连 image_crc 也不报，只能连名称一起比"""
    device = flm.utf8(f["device"], 63).decode("utf-8")  # 记录里最多存 63 字节
    if "algo_crc" in item:
        return (item.get("device"), item["ram_start"], item["ram_size"], item["algo_crc"]) == (
            device, ram_start, ram_size, flm.algo_crc(flm.build_record(f, name, ram_start, ram_size)))
    if (item.get("device"), item["flash_start"], item["flash_size"], item["page_size"], item["image_size"],
            item["ram_start"], item["ram_size"]) != (
            device, f["start"], f["size"], f["page"], len(f["image"]), ram_start, ram_size):
        return False
    if "image_crc" in item:
        return item["image_crc"] == zlib.crc32(f["image"]) & 0xFFFFFFFF
    return item["name"] == flm.utf8(name, 63).decode("utf-8")


def flm_add(a):
    f, name, ram_start, ram_size, chip_size = flm_pick(a)
    record = flm.build_record(f, name, ram_start, ram_size)
    if a.dry_run:
        print("DRY RUN：记录 %d B，没有上传" % len(record))
        return
    api = flm_api(a)
    data = api.call("GET", "/api/flm")
    if not data.get("available"):
        raise Fail("调试器没有 flm 分区：要用串口烧一次完整固件(带新分区表)才能上传算法")
    if len(record) > data.get("max_size", 0):
        raise Fail("算法太大(%d B，调试器最多 %d B)" % (len(record), data.get("max_size", 0)))
    bind = not a.no_bind
    if bind and not data.get("chip"):
        raise Fail("目标未连接，绑定不了：接好芯片再上传(或加 --no-bind 只上传)", 2)
    target = api.call("GET", "/api/status").get("target", {})
    if bind and target.get("flash") and target.get("flm_id", -1) < 0 and not a.force:
        raise Fail("这颗芯片已经在用内置驱动 %s，绑定 FLM 会代替它。用户要求改用 FLM 时才加 --force" % target["flash"])
    if not a.no_check:
        flm_check(a, f, ram_start, ram_size, chip_size)
    same = [x for x in data.get("items", []) if same_algorithm(x, f, name, ram_start, ram_size)]
    moved = []
    if same:
        fid = same[0]["id"]
        if same[0]["name"] == name:
            print("调试器里已有相同的算法 #%d %s，不重复上传" % (fid, name))
        else:
            print("调试器里已有相同的算法 #%d %s(代码一样，名称不同)，不重复上传，名称保持不变" % (fid, same[0]["name"]))
        if bind:
            moved = api.call("POST", "/api/flm/bind", {"id": fid}).get("moved_from", [])
    else:
        if len(data.get("items", [])) >= data.get("capacity", 0):
            raise Fail("算法槽位已满(%d 个)：先删掉不用的(gdbs.py flm 看列表，flm remove ID，要用户同意)" % data.get("capacity", 0))
        r = api.call("POST", "/api/flm" + ("?bind=1" if bind else ""), record, ctype="application/octet-stream")
        fid, moved = r["id"], r.get("moved_from", [])
        if bind and not r.get("bound"):
            raise Fail("已上传 #%d %s，但没有绑定芯片：%s" % (fid, name, r.get("bind_error", "")))
    if moved:
        print("这颗芯片原来绑定在 %s，已移到 #%d" % ("、".join(moved), fid))
    after = api.call("GET", "/api/flm")
    target = api.call("GET", "/api/status").get("target", {})
    print("Flash 驱动：" + flm_driver_text(target))
    if bind and after.get("active") != fid:
        raise Fail("已绑定 #%d，但目标现在用的是 #%s(可能强制使用了别的算法，看 gdbs.py flm)" % (fid, after.get("active")))
    print("FLM OK #%d %s%s；已经连着的 GDB/IDE 要重新连接才拿到新的 Flash 布局" % (
        fid, name, "，已绑定当前芯片" if bind else "(没有绑定)"))


def flm_bind(a):
    api = flm_api(a)
    moved = api.call("POST", "/api/flm/bind", {"id": a.id}).get("moved_from", [])
    if moved:
        print("这颗芯片原来绑定在 %s，已移过来" % "、".join(moved))
    print("Flash 驱动：" + flm_driver_text(api.call("GET", "/api/status").get("target", {})))
    print("OK")


def flm_remove(a):
    api = flm_api(a)
    api.call("DELETE", "/api/flm", {"id": a.id})
    print("已删除 #%d；Flash 驱动：%s" % (a.id, flm_driver_text(api.call("GET", "/api/status").get("target", {}))))


NO_PROBE = {"ping", "discover", "image", "usb_server", "logs", "dump", "config", "flm"}  # 不连调试端口(flm add 自己连)
SELF_OPEN = {"gdb", "send", "flash"}                               # 自己管理连接


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    # 通用参数写在子命令前后都行：子命令那份默认 SUPPRESS，没写时不会盖掉主命令解析到的值
    common = argparse.ArgumentParser(add_help=False)
    for parser, default in ((ap, None), (common, argparse.SUPPRESS)):
        parser.add_argument("--host", default=default, help="默认 $GDBS_HOST")
        parser.add_argument("--usb", action="store_true", default=default or False,
                            help="经 USB(OpenOCD)，默认看 $GDBS_USB")
        parser.add_argument("--takeover", action="store_true", default=default or False,
                            help="允许踢掉已有的 GDB 控制连接(用户的 IDE)，要用户同意")
    subs = ap.add_subparsers(dest="cmd", required=True)

    def sub(name):
        return subs.add_parser(name, parents=[common])

    sub("ping")
    p = sub("discover")
    p.add_argument("-t", type=float, default=2.0, help="等 mDNS 应答多少秒，默认 2")
    p.add_argument("--no-status", action="store_true", help="只列名字和 IP，不取各调试器的状态(HTTP)")
    sub("status")
    p = sub("read")
    p.add_argument("what", help="地址或符号名(要 --elf)")
    p.add_argument("-n", type=int, help="字节数，默认 4 或符号大小")
    p.add_argument("--elf")
    p = sub("write")
    p.add_argument("what", help="地址或符号名(要 --elf)")
    p.add_argument("value", type=num)
    p.add_argument("-w", "--width", type=int, choices=(1, 2, 4), help="字节数，默认 4 或符号大小")
    p.add_argument("--elf")
    p = sub("reset")
    p.add_argument("--halt", action="store_true", help="停在复位向量")
    p = sub("fault")
    p.add_argument("--elf", help="给了就把 pc/lr 换成函数和源码行(脚本自己读 elf)")
    p = sub("regs")
    p.add_argument("--elf", help="给了就把 pc/lr 换成函数和源码行(脚本自己读 elf)")
    sub("halt")
    sub("resume")
    p = sub("image")
    p.add_argument("file")
    p.add_argument("--addr", type=num, help=".bin 的起始地址")
    p.add_argument("--keep", default=os.environ.get("GDBS_KEEP", ""))
    p.add_argument("--word", type=num)
    p = sub("flash")
    p.add_argument("file")
    p.add_argument("--addr", type=num, help=".bin 的起始地址(必需)")
    p.add_argument("--keep", help="保护范围，默认 $GDBS_KEEP")
    p.add_argument("--stamp", type=num, help="产品标识字地址，默认 $GDBS_STAMP_ADDR")
    p.add_argument("--force", action="store_true", help="产品标识不同也烧(用户确认后)")
    p.add_argument("--no-reset", action="store_true", help="烧完不复位、保持暂停(只在 USB 方式)")
    p = sub("verify")
    p.add_argument("file")
    p.add_argument("--addr", type=num)
    p = sub("send")
    p.add_argument("which", choices=("rtt", "uart"))
    p.add_argument("data")
    p.add_argument("--hex", action="store_true", help="data 是十六进制，例如 '05 10'；收到的也按十六进制打印")
    p.add_argument("--eol", choices=("lf", "crlf", "cr", "none"), default="lf")
    p.add_argument("-t", type=float, default=1.0, help="发送后收多少秒")
    p.add_argument("--serial", default="auto", help="USB 方式的串口(COMn、/dev/ttyACMn、/dev/cu.usbmodem...)，默认按调试器的 USB VID/PID 找")
    p.add_argument("--baud", type=int, default=115200)
    p = sub("monitor")
    p.add_argument("cmds", nargs="+", metavar="CMD", help='例如 "fault"、"rtt 0x24000000 0x80000"')
    p = sub("batch")
    p.add_argument("steps", nargs=argparse.REMAINDER, help="子命令，用单独的 + 分开")
    p = sub("gdb")
    p.add_argument("--elf")
    p.add_argument("--timeout", type=float, default=100)
    p.add_argument("cmds", nargs="+", metavar="CMD")
    p = sub("usb-server")
    p.add_argument("--target", help="OpenOCD 目标配置，默认 $GDBS_OCD_TARGET")
    p.add_argument("--cputapid", help="兼容芯片的 DPIDR，默认 $GDBS_OCD_CPUTAPID")
    p.add_argument("--serial", help="接了多个调试器时选 USB 序列号，默认 $GDBS_USB_SERIAL")
    p.add_argument("--speed", type=int, help="SWD 时钟 kHz，默认 $GDBS_USB_SPEED，都没给时 4000(目标配置可能改掉)")
    p.add_argument("--rtt", nargs=2, default=("0x20000000", "0x10000"), metavar=("START", "SIZE"),
                   help="RTT 控制块搜索范围")
    p.add_argument("--stop", action="store_true", help="停掉正在运行的 usb-server(OpenOCD 一并退出)")
    p = sub("logs")
    p.add_argument("-f", "--follow", action="store_true")
    p = sub("dump")
    p.add_argument("which", choices=("rtt", "uart"))
    p.add_argument("--hex", action="store_true")
    p.add_argument("-o", "--output")
    p = sub("config")
    p.add_argument("set", nargs="*", metavar="key=value")
    p = sub("flm")
    fs = p.add_subparsers(dest="flm_cmd")
    fs.add_parser("list", parents=[common], help="芯片特征、Flash 驱动、已上传的算法")
    q = fs.add_parser("find", parents=[common], help="在本地 pack 目录和 Keil 在线索引里找算法")
    q.add_argument("keyword", help="型号或系列，例如 STM32F407VG、GD32F303")
    q.add_argument("--dir", action="append", help="再找这个目录(可多次)，例如工程目录")
    q.add_argument("--offline", action="store_true", help="不查在线索引")
    q = fs.add_parser("add", parents=[common], help="从 .FLM / .pack / pack 目录 / .pdsc / URL 选算法，上传并绑定当前芯片")
    q.add_argument("src", help=".FLM、.pack、已安装的 pack 目录、.pdsc，或 .pack/.FLM 的 URL")
    q.add_argument("--device", help="芯片型号(pack 里的 Dname，前缀即可，例如 STM32F407VG)")
    q.add_argument("--algo", help="算法文件名的一部分(不用 pack 的默认算法时)")
    q.add_argument("--name", help="在调试器里显示的名字，默认是 FLM 的设备描述")
    q.add_argument("--ram", nargs=2, type=num, metavar=("START", "SIZE"), help="算法用的 RAM，默认取 .pdsc 的")
    q.add_argument("--dry-run", action="store_true", help="只解析和显示，不连调试器")
    q.add_argument("--no-bind", action="store_true", help="只上传，不绑定当前芯片")
    q.add_argument("--no-check", action="store_true", help="不做 Flash/RAM 只读检查(确认没选错时)")
    q.add_argument("--force", action="store_true", help="芯片已有内置驱动时也绑定 FLM(用户要求时)")
    for name in ("bind", "remove"):
        q = fs.add_parser(name, parents=[common], help="把当前芯片绑定到这个算法" if name == "bind" else "删除这个算法")
        q.add_argument("id", type=int)

    return ap


BATCH_DENY = NO_PROBE | {"gdb", "send", "batch"}
WATCH_OK = {"read", "write", "verify", "status"}  # 网络方式用监视连接：目标不停
# 只查看的 monitor 命令：调试器固件允许监视连接发，不接管控制权
READONLY_MONITOR = {"help", "info", "rtt", "speed", "incremental", "faultcatch"}


def watch_step(step, sa):
    return step in WATCH_OK or (step == "monitor" and all(c.strip() in READONLY_MONITOR for c in sa.cmds))


def parse_batch(ap, a):
    """batch 的参数按 + 分成几步，每步用同一个解析器解析 -> [(名字, 参数)]"""
    steps, cur = [], []
    for x in a.steps + ["+"]:
        if x == "+":
            if cur:
                steps.append(cur)
            cur = []
        else:
            cur.append(x)
    if not steps:
        die("batch 后面要跟子命令，用 + 分开，例如 batch reset --halt + regs + read 0x20000000")
    out = []
    for argv in steps:
        sa = ap.parse_args(argv)
        name = sa.cmd.replace("-", "_")
        if name in BATCH_DENY:
            die("batch 里不能用 %s" % sa.cmd)
        for k in ("host", "usb", "takeover"):  # 通用参数以 batch 本身的为准，步骤里写了也算
            setattr(a, k, getattr(a, k) or getattr(sa, k))
        out.append((name, sa, argv))
    for _, sa, _ in out:
        for k in ("host", "usb", "takeover"):
            setattr(sa, k, getattr(a, k))
    return out


def main():
    setup_console()
    ap = build_parser()
    a = ap.parse_args()
    name = a.cmd.replace("-", "_")
    probe = None
    try:
        if name in NO_PROBE:
            globals()["cmd_" + name](None, a)
            return
        steps = parse_batch(ap, a) if name == "batch" else [(name, a, None)]
        probe = make_probe(a)
        for step, sa, _ in steps:
            why = NetProbe.unsupported(step, sa, name == "batch") if probe.kind == "net" else None
            if why:
                raise Fail(why)
        if name in SELF_OPEN:
            globals()["cmd_" + name](probe, a)
            return
        # 只读写内存(不需要停核、不需要控制权)：网络方式请求监视连接，目标不停
        probe.open(watch=all(watch_step(step, sa) for step, sa, _ in steps))  # USB 方式忽略 watch
        for step, sa, argv in steps:
            if argv:
                print("### " + " ".join(argv), flush=True)
            globals()["cmd_" + step](probe, sa)
            sys.stdout.flush()
    except Fail as e:
        die(str(e), e.code)
    except Refused:
        die("连接被调试器关闭(访问控制拒绝？被别的连接替换？)", 6)
    finally:
        if probe is not None:
            probe.close()


if __name__ == "__main__":
    main()
