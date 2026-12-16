"""mcu-debug 脚本的公共部分，只用 Python 标准库，Windows / Linux / macOS 通用：
  - 控制台输出编码
  - 主机名解析(系统解析不了 .local 时自己发 mDNS 查询)、TCP 连接
  - ELF：烧录用的段、符号表、地址 -> 函数名 + 源码行(DWARF 2~5 行号表)，不需要 arm-none-eabi 工具链
  - 串口：POSIX 用 termios，Windows 用 Win32 API(ctypes)；按 USB VID/PID 找调试器的虚拟串口
"""
import os
import posixpath
import re
import socket
import struct
import sys
import time

DEFAULT_VIDPID = (0x303A, 0x4010)  # 调试器固件默认的 USB VID/PID(固件 menuconfig 可改，改了设 GDBS_USB_VIDPID)


def setup_console():
    """输出被管道接走时(Agent 调用)Windows 上默认是 ANSI 代码页，中文会报 UnicodeEncodeError：统一 UTF-8。
    换行也统一为 \\n：Windows 默认写成 \\r\\n，调用方按行匹配(正则的 $)时会多一个 \\r"""
    for s in (sys.stdout, sys.stderr):
        try:
            s.reconfigure(encoding="utf-8", errors="replace", newline="\n")
        except (AttributeError, ValueError):
            pass


def log_dir():
    """RTT/串口采集的默认目录：$GDBS_LOG_DIR，否则系统临时目录下的 mcu-debug"""
    import tempfile
    return os.environ.get("GDBS_LOG_DIR") or os.path.join(tempfile.gettempdir(), "mcu-debug")


def ctl_request(path, req, timeout=5):
    """向 rtt_tool.py 的控制端口(本机 TCP，端口记在控制文件里)发一个请求 -> 应答 dict。
    控制文件不存在抛 FileNotFoundError，进程不在了(连接被拒)抛 ConnectionRefusedError"""
    import json
    with open(path, encoding="utf-8") as f:
        info = json.load(f)
    with socket.create_connection(("127.0.0.1", info["port"]), timeout=timeout) as s:
        s.sendall(json.dumps(req).encode() + b"\n")
        buf = b""
        while not buf.endswith(b"\n"):
            d = s.recv(65536)
            if not d:
                break
            buf += d
    return json.loads(buf.decode("utf-8"))


def hex_bytes(s):
    """和管理后台一样：分隔符之间奇数个数字的那组前面补 0("5 10" = 05 10)"""
    groups = [g for g in re.split(r"[\s,:-]+", s) if g]
    return bytes.fromhex("".join("0" * (len(g) % 2) + g for g in groups))


# ---------------------------------------------------------------- 网络


_mdns_cache = {}


def mdns_query(name, timeout=1.5):
    """一次性 mDNS 查询(RFC 6762 §5.1)：向 224.0.0.251:5353 问 A 记录，响应方单播回到我们的端口。
    不依赖系统的 mDNS 支持(Linux 没装 avahi/nss-mdns、部分 Windows 解析不了 .local)"""
    q = _mdns_question(name, 1)  # A, IN + 要单播回复
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
        deadline = time.time() + timeout
        for _ in range(2):
            s.sendto(q, ("224.0.0.251", 5353))
            end = min(deadline, time.time() + timeout / 2)
            while time.time() < end:
                s.settimeout(max(0.01, end - time.time()))
                try:
                    data, _ = s.recvfrom(4096)
                except (socket.timeout, OSError):
                    break
                ip = _mdns_answer(data, name)
                if ip:
                    return ip
    finally:
        s.close()
    return None


def _dns_name(data, off):
    """-> (名字, 下一个字段的偏移)，处理压缩指针"""
    parts, end, jumps = [], None, 0
    while True:
        n = data[off]
        if n & 0xC0 == 0xC0:
            if end is None:
                end = off + 2
            off = ((n & 0x3F) << 8) | data[off + 1]
            jumps += 1
            if jumps > 20:
                raise ValueError("loop")
            continue
        if n == 0:
            return ".".join(parts), (end if end is not None else off + 1)
        parts.append(data[off + 1:off + 1 + n].decode("utf-8", "replace"))
        off += 1 + n


def _dns_records(data):
    """应答包 -> [(名字(小写，不带末尾的点), 类型, rdata 的偏移, rdata 长度)]；不是应答或包坏了 -> 已解析出的部分"""
    out = []
    try:
        _, flags, qd, an, ns, ar = struct.unpack_from(">HHHHHH", data)
        if not flags & 0x8000:  # 不是应答
            return out
        off = 12
        for _ in range(qd):
            _, off = _dns_name(data, off)
            off += 4
        for _ in range(an + ns + ar):
            rname, off = _dns_name(data, off)
            rtype, _, _, rdlen = struct.unpack_from(">HHIH", data, off)
            off += 10
            if off + rdlen > len(data):
                break
            out.append((rname.lower().rstrip("."), rtype, off, rdlen))
            off += rdlen
    except (struct.error, IndexError, ValueError):
        pass
    return out


def _mdns_answer(data, name):
    name = name.lower().rstrip(".")
    for rname, rtype, off, rdlen in _dns_records(data):
        if rtype == 1 and rdlen == 4 and rname == name:
            return socket.inet_ntoa(data[off:off + 4])
    return None


def _mdns_question(name, qtype):
    return struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0) + b"".join(
        bytes([len(x)]) + x.encode() for x in name.rstrip(".").split(".")) + b"\0" + struct.pack(">HH", qtype, 0x8001)


def _local_ipv4():
    """本机各网卡的 IPv4(不含回环)：mDNS 组播只从一张网卡发出去，多网卡(网线 + Wi-Fi、虚拟网卡)时要每张都发"""
    ips = set()
    try:
        for i in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ips.add(i[4][0])
    except OSError:
        pass
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("224.0.0.251", 5353))  # UDP connect 不发包，只选出默认的出口网卡
        ips.add(s.getsockname()[0])
    except OSError:
        pass
    finally:
        s.close()
    return sorted(ip for ip in ips if not ip.startswith("127.") and ip != "0.0.0.0")


def _mdns_collect(queries, timeout):
    """从每张网卡把 queries 组播出去，收 timeout 秒内的全部应答包。源端口不是 5353，按 RFC 6762 §6.7
    应答单播回到我们的端口(和 mdns_query 一样不用加入组播组、不占 5353)"""
    import select
    socks = []
    for ip in _local_ipv4() or [None]:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
            if ip:
                s.bind((ip, 0))
                s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(ip))
            socks.append(s)
        except OSError:
            s.close()
    packets = []
    try:
        deadline = time.time() + timeout
        for rnd in range(2):  # 发两轮：组播 UDP 可能丢
            for s in socks:
                for q in queries:
                    try:
                        s.sendto(q, ("224.0.0.251", 5353))
                    except OSError:
                        pass
            end = deadline if rnd else time.time() + timeout / 2
            while socks:
                left = end - time.time()
                if left <= 0:
                    break
                ready = select.select(socks, [], [], left)[0]
                for s in ready:
                    try:
                        packets.append(s.recvfrom(4096)[0])
                    except OSError:
                        pass
    finally:
        for s in socks:
            s.close()
    return packets


def _mdns_services(packets, service):
    """应答包 -> {实例全名: {"host", "port", "ip"}}，没出现的字段为 None"""
    service = service.lower().rstrip(".")
    found, srv, addr = {}, {}, {}
    for data in packets:
        for rname, rtype, off, rdlen in _dns_records(data):
            try:
                if rtype == 12 and rname == service:  # PTR -> 实例
                    found.setdefault(_dns_name(data, off)[0].rstrip("."), None)
                elif rtype == 33 and rdlen > 6:        # SRV -> 主机名 + 端口
                    port = struct.unpack_from(">H", data, off + 4)[0]
                    srv[rname] = (_dns_name(data, off + 6)[0].rstrip("."), port)
                elif rtype == 1 and rdlen == 4:        # A
                    addr.setdefault(rname, socket.inet_ntoa(data[off:off + 4]))
            except (struct.error, IndexError, ValueError):
                pass
    out = {}
    for inst in found:
        host, port = srv.get(inst.lower(), (None, None))
        out[inst] = {"host": host, "port": port, "ip": addr.get(host.lower()) if host else None}
    return out


def mdns_browse(service, timeout=2.0):
    """局域网里提供 service(例如 _gdbserver._tcp.local)的设备 -> {实例全名: {"host", "port", "ip"}}。
    应答里没带 SRV / A 时再单独问一次"""
    packets = _mdns_collect([_mdns_question(service, 12)], timeout)
    out = _mdns_services(packets, service)
    missing = [i for i, v in out.items() if not v["host"]]
    if missing:  # 和第一轮的包合在一起解析(PTR 在第一轮里)
        packets += _mdns_collect([_mdns_question(i, 33) for i in missing], min(timeout, 1.0))
        out = _mdns_services(packets, service)
    for v in out.values():
        if v["host"] and not v["ip"]:
            v["ip"] = mdns_query(v["host"], timeout=1.0)
    return out


def resolve(host, port):
    """-> [(family, sockaddr)]。系统解析不了的 .local 名字改用内置的 mDNS 查询"""
    try:
        return [(i[0], i[4]) for i in socket.getaddrinfo(host, port, type=socket.SOCK_STREAM)]
    except socket.gaierror:
        if not host.lower().rstrip(".").endswith(".local"):
            raise
        ip = _mdns_cache.get(host.lower()) or mdns_query(host)
        if not ip:
            raise socket.gaierror("mDNS 也查不到 %s" % host)
        _mdns_cache[host.lower()] = ip
        return [(socket.AF_INET, (ip, port))]


def resolve_ip(host):
    """主机名 -> IP 字符串(给 gdb、HTTP 用)"""
    return resolve(host, 0)[0][1][0]


def connect_tcp(host, port, timeout):
    """解析出的地址挨个试(可能先给 IPv6)；全部失败抛 OSError，消息里带每个地址的错误"""
    errors = []
    for family, addr in resolve(host, port):
        s = socket.socket(family, socket.SOCK_STREAM)
        s.settimeout(timeout)
        try:
            s.connect(addr)
            return s
        except OSError as e:
            errors.append("%s：%s" % (addr[0], e))
            s.close()
    raise OSError("；".join(errors) or "没有地址")


# ---------------------------------------------------------------- ELF / DWARF


class ElfError(Exception):
    pass


def _uleb(d, o):
    v = shift = 0
    while True:
        b = d[o]
        o += 1
        v |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return v, o


def _sleb(d, o):
    v = shift = 0
    while True:
        b = d[o]
        o += 1
        v |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            if b & 0x40:
                v -= 1 << shift
            return v, o


def _text(b):
    """ELF 里的字符串：GCC 是 UTF-8；中文 Windows 上的 Keil/IAR 按 ANSI 代码页(GBK)写路径"""
    try:
        return b.decode("utf-8")
    except UnicodeDecodeError:
        try:
            return b.decode("gb18030")
        except UnicodeDecodeError:
            return b.decode("utf-8", "replace")


def _cstr(d, o):
    e = d.index(b"\0", o)
    return _text(d[o:e]), e + 1


def _form(d, o, f, asz, osz, version, const, dstr, line_str):
    """读一个 DWARF 属性值 -> (值, 新偏移)；字符串、整数以外的值为 None"""
    if f == 0x08:                                   # string
        return _cstr(d, o)
    if f in (0x0E, 0x1F):                           # strp / line_strp
        p = int.from_bytes(d[o:o + osz], "little")
        return _cstr(dstr if f == 0x0E else line_str, p)[0], o + osz
    if f in (0x0B, 0x0C, 0x11, 0x25, 0x29):        # data1 flag ref1 strx1 addrx1
        return d[o], o + 1
    if f in (0x05, 0x12, 0x26, 0x2A):              # data2 ref2 strx2 addrx2
        return int.from_bytes(d[o:o + 2], "little"), o + 2
    if f in (0x27, 0x2B):                          # strx3 addrx3
        return None, o + 3
    if f in (0x06, 0x13, 0x1C, 0x28, 0x2C):        # data4 ref4 ref_sup4 strx4 addrx4
        return int.from_bytes(d[o:o + 4], "little"), o + 4
    if f in (0x07, 0x14, 0x20):                    # data8 ref8 ref_sig8
        return int.from_bytes(d[o:o + 8], "little"), o + 8
    if f in (0x17, 0x1D):                          # sec_offset strp_sup
        return int.from_bytes(d[o:o + osz], "little"), o + osz
    if f == 0x10:                                   # ref_addr：DWARF 2 是地址大小
        n = asz if version == 2 else osz
        return int.from_bytes(d[o:o + n], "little"), o + n
    if f == 0x01:                                   # addr
        return int.from_bytes(d[o:o + asz], "little"), o + asz
    if f in (0x0F, 0x15, 0x1A, 0x1B, 0x22, 0x23):  # udata ref_udata strx addrx loclistx rnglistx
        return _uleb(d, o)
    if f == 0x0D:                                   # sdata
        return _sleb(d, o)
    if f == 0x19:                                   # flag_present
        return 1, o
    if f == 0x21:                                   # implicit_const
        return const, o
    if f == 0x1E:                                   # data16
        return None, o + 16
    if f in (0x09, 0x18):                          # block exprloc
        n, o = _uleb(d, o)
        return None, o + n
    if f in (0x0A, 0x03, 0x04):                    # block1 block2 block4
        n = {0x0A: 1, 0x03: 2, 0x04: 4}[f]
        return None, o + n + int.from_bytes(d[o:o + n], "little")
    if f == 0x16:                                   # indirect
        f2, o = _uleb(d, o)
        return _form(d, o, f2, asz, osz, version, const, dstr, line_str)
    raise ValueError("DWARF form 0x%x" % f)


def is_elf(path):
    try:
        with open(path, "rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


class Elf:
    """32/64 位小端 ELF。只解析用到的部分：节、程序头、符号表、.debug_line"""

    def __init__(self, path):
        self.path = path
        try:
            with open(path, "rb") as f:
                data = f.read()
            self._parse(data)
        except (struct.error, IndexError, ValueError) as e:
            raise ElfError("%s 损坏或不完整(%s)" % (path, e))

    def _parse(self, d):
        path = self.path
        self.d = d
        if d[:4] != b"\x7fELF":
            raise ElfError("%s 不是 ELF 文件(TI 老版本的 .out 是 COFF 格式，请让 IDE 另外输出 hex)" % path)
        if len(d) < 52:
            raise ElfError("%s 不完整" % path)
        if d[5] != 1:
            raise ElfError("%s 是大端 ELF，不支持" % path)
        self.is64 = d[4] == 2
        if self.is64:
            (self.phoff, self.shoff) = struct.unpack_from("<QQ", d, 32)
            phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from("<HHHHH", d, 54)
        else:
            (self.phoff, self.shoff) = struct.unpack_from("<II", d, 28)
            phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from("<HHHHH", d, 42)
        self.phdrs = []
        for i in range(phnum):
            o = self.phoff + i * phentsize
            if self.is64:
                typ, _, off, vaddr, paddr, filesz, memsz = struct.unpack_from("<IIQQQQQ", d, o)
            else:
                typ, off, vaddr, paddr, filesz, memsz = struct.unpack_from("<IIIIII", d, o)
            self.phdrs.append((typ, off, vaddr, paddr, filesz, memsz))
        raw = []
        for i in range(shnum):
            o = self.shoff + i * shentsize
            if self.is64:
                name, typ, flags, addr, off, size, link = struct.unpack_from("<IIQQQQI", d, o)
            else:
                name, typ, flags, addr, off, size, link = struct.unpack_from("<IIIIIII", d, o)
            raw.append([name, typ, flags, addr, off, size, link])
        strtab = raw[shstrndx][4] if shstrndx < len(raw) else 0
        self.sections = []
        for name, typ, flags, addr, off, size, link in raw:
            self.sections.append({"name": _cstr(d, strtab + name)[0] if strtab else "", "type": typ,
                                  "flags": flags, "addr": addr, "off": off, "size": size, "link": link})
        self._syms = None
        self._lines = None

    def section(self, name):
        for s in self.sections:
            if s["name"] == name:
                return s
        return None

    def section_data(self, name):
        s = self.section(name)
        return self.d[s["off"]:s["off"] + s["size"]] if s else b""

    # -------- 烧录用的段(和 objcopy -O ihex 一样：有内容的 SHF_ALLOC 节，按装载地址 LMA)

    def check_firmware(self):
        """烧录前确认这是 Cortex-M 的可执行 ELF：误拿 RISC-V、Xtensa(ESP32)、x86 的 ELF 或 .o 来烧就拒绝"""
        machine, = struct.unpack_from("<H", self.d, 18)
        etype, = struct.unpack_from("<H", self.d, 16)
        if self.is64 or machine != 40:  # EM_ARM
            names = {3: "x86", 62: "x86-64", 94: "Xtensa(ESP32)", 183: "AArch64", 243: "RISC-V"}
            raise ElfError("%s 是 %s 的 ELF，不是 ARM Cortex-M 固件" % (
                self.path, names.get(machine, "machine %d" % machine) + (" 64 位" if self.is64 else "")))
        if etype != 2:  # ET_EXEC
            raise ElfError("%s 不是链接好的可执行文件(ELF 类型 %d%s)" % (self.path, etype, "，是编译出的目标文件 .o" if etype == 1 else ""))

    def is_armlink(self):
        """Keil MDK(ARM Compiler 5/6)的链接器：.comment 里有 "Tool: armlink" """
        c = self.section_data(".comment")
        return b"Tool: armlink" in c or b"ArmLink" in c

    def load_segments(self):
        """-> [(装载地址, bytes)]：烧进 Flash 的数据，和各工具链自己生成的 hex 一致。
        - Keil(armlink)：按程序头(PT_LOAD)取整个装载区域，和 Keil 的 hex 一样包括节之间的对齐填充
          (objcopy 处理 Keil 的 .axf 会把 RW 初值放到 RAM 地址上，烧出来的固件是错的)
        - GCC 等其他工具链：按节取(和 objcopy -O ihex、工程自己的 hex 一样)，地址用所在装载段换算出的装载地址；
          节之间空着的地址不写——链接脚本可能在那里留了参数区，按程序头取会把它填成 0
        self.method 记下用的是哪种"""
        self.check_firmware()
        loads = [p for p in self.phdrs if p[0] == 1 and p[4] > 0]  # PT_LOAD 且有文件内容(.bss 只有 memsz)
        for _, off, _, _, filesz, _ in loads:
            if off + filesz > len(self.d):
                raise ElfError("%s 不完整：装载段超出文件末尾(编译中断了？)" % self.path)
        secs = [x for x in self.sections if x["flags"] & 2 and x["type"] != 8 and x["size"]]  # 有内容的 SHF_ALLOC
        out = []
        if self.is_armlink() or not secs:
            self.method = "装载区域(程序头)" + ("，Keil armlink" if secs else "，没有节表")
            for _, off, _, paddr, filesz, _ in loads:
                out.append((paddr, self.d[off:off + filesz]))
        else:
            self.method = "按节(和 objcopy 一样)"
            for x in secs:
                for _, off, _, paddr, filesz, _ in loads:
                    if off <= x["off"] and x["off"] + x["size"] <= off + filesz:
                        out.append((paddr + (x["off"] - off), self.d[x["off"]:x["off"] + x["size"]]))
                        break
        if not out:
            raise ElfError("%s 里没有要烧录的数据" % self.path)
        return out

    # -------- 符号表

    def symbols(self):
        """-> [(name, value, size, type, bind)]；type 2 = FUNC，1 = OBJECT；bind 1 = GLOBAL"""
        if self._syms is None:
            self._syms = []
            for s in self.sections:
                if s["type"] != 2:  # SHT_SYMTAB
                    continue
                strs = self.sections[s["link"]]["off"]
                ent = 24 if self.is64 else 16
                for o in range(s["off"] + ent, s["off"] + s["size"], ent):  # 第 0 项是空符号
                    if self.is64:
                        name, info, _, shndx, value, size = struct.unpack_from("<IBBHQQ", self.d, o)
                    else:
                        name, value, size, info, _, shndx = struct.unpack_from("<IIIBBH", self.d, o)
                    if name and shndx != 0:  # 有名字、已定义
                        self._syms.append((_cstr(self.d, strs + name)[0], value, size, info & 0xF, info >> 4))
        return self._syms

    def symbol(self, name):
        """-> (地址, 大小) 或 None；同名的局部符号(static)有多个时优先全局的"""
        found = [x for x in self.symbols() if x[0] == name and x[3] in (0, 1, 2)]
        if not found:
            return None
        found.sort(key=lambda x: x[4] != 1)
        _, value, size, typ, _ = found[0]
        return (value & ~1 if typ == 2 else value), size  # Thumb 函数地址最低位是 1

    def has_symbol(self, name):
        return any(x[0] == name for x in self.symbols())

    def function_at(self, addr):
        """-> "func+0x12" 或 None"""
        best = None
        for name, value, size, typ, _ in self.symbols():
            if typ == 2 and size and (value & ~1) <= addr < (value & ~1) + size:
                if best is None or size < best[1]:
                    best = (name, size, addr - (value & ~1))
        if best is None:
            return None
        return best[0] + ("+0x%x" % best[2] if best[2] else "")

    # -------- 行号表

    def line_at(self, addr):
        """-> "file:line" 或 None(没有调试信息)"""
        if self._lines is None:
            self._lines = self._parse_lines()
        import bisect
        i = bisect.bisect_right(self._lines, (addr, float("inf"))) - 1
        if i >= 0:
            start, end, path, line = self._lines[i]
            if start <= addr < end:
                return "%s:%s" % (path, line or "?")  # 行号 0 = 编译器生成的代码，没有对应的源码行
        return None

    def describe(self, addr):
        """像 addr2line -f -p：'func at file:line'"""
        func = self.function_at(addr)
        line = self.line_at(addr)
        if func is None and line is None:
            return "?? (0x%08X 不在任何函数里)" % addr
        return "%s at %s" % (func or "??", line or "??(elf 没有调试信息)")

    def _comp_dirs(self):
        """.debug_line 偏移 -> 编译目录。DWARF 4 及以前行号表头里没有编译目录，要从编译单元的第一个 DIE 里读"""
        info, abbrev = self.section_data(".debug_info"), self.section_data(".debug_abbrev")
        dstr, line_str = self.section_data(".debug_str"), self.section_data(".debug_line_str")
        out, o = {}, 0
        while o + 11 <= len(info):
            try:
                length = struct.unpack_from("<I", info, o)[0]
                off64 = length == 0xFFFFFFFF
                p = o + (12 if off64 else 4)
                if off64:
                    length = struct.unpack_from("<Q", info, o + 4)[0]
                end = p + length
                version = struct.unpack_from("<H", info, p)[0]
                p += 2
                osz = 8 if off64 else 4
                if version >= 5:
                    asz = info[p + 1]
                    aoff = struct.unpack_from("<Q" if off64 else "<I", info, p + 2)[0]
                    p += 2 + osz
                else:
                    aoff = struct.unpack_from("<Q" if off64 else "<I", info, p)[0]
                    asz = info[p + osz]
                    p += osz + 1
                code, p = _uleb(info, p)
                attrs = self._abbrev(abbrev, aoff, code)
                comp = stmt = None
                for at, form, const in attrs:
                    val, p = _form(info, p, form, asz, osz, version, const, dstr, line_str)
                    if at == 0x1B:
                        comp = val
                    elif at == 0x10:
                        stmt = val
                if isinstance(comp, str) and isinstance(stmt, int):
                    out[stmt] = comp
                o = end
            except (IndexError, struct.error, ValueError):
                break
        return out

    @staticmethod
    def _abbrev(d, o, code):
        """-> [(attr, form, implicit_const)]"""
        while True:
            c, o = _uleb(d, o)
            if c == 0:
                raise ValueError("abbrev %d not found" % code)
            _, o = _uleb(d, o)
            o += 1  # children
            attrs = []
            while True:
                at, o = _uleb(d, o)
                form, o = _uleb(d, o)
                const = None
                if form == 0x21:
                    const, o = _sleb(d, o)
                if at == 0 and form == 0:
                    break
                attrs.append((at, form, const))
            if c == code:
                return attrs

    def _parse_lines(self):
        d = self.section_data(".debug_line")
        line_str = self.section_data(".debug_line_str")
        dstr = self.section_data(".debug_str")
        rows = []
        o = 0
        comp_dirs = self._comp_dirs()
        while o + 4 <= len(d):
            try:
                o = self._parse_unit(d, o, line_str, dstr, rows, comp_dirs.get(o, ""))
            except (IndexError, struct.error, ValueError, KeyError):
                break  # 坏了的单元：已解析的照样能用
        rows.sort()
        return rows

    def _parse_unit(self, d, o, line_str, dstr, rows, comp_dir):
        length = struct.unpack_from("<I", d, o)[0]
        o += 4
        off64 = length == 0xFFFFFFFF
        if off64:
            length = struct.unpack_from("<Q", d, o)[0]
            o += 8
        end = o + length
        version = struct.unpack_from("<H", d, o)[0]
        o += 2
        addr_size = 8 if self.is64 else 4
        if version >= 5:
            addr_size = d[o]
            o += 2  # address_size, segment_selector_size
        hlen = struct.unpack_from("<Q" if off64 else "<I", d, o)[0]
        o += 8 if off64 else 4
        prog = o + hlen
        min_inst = d[o]
        o += 1
        if version >= 4:
            o += 1  # maximum_operations_per_instruction
        default_stmt, line_base, line_range, opcode_base = d[o], struct.unpack_from("<b", d, o + 1)[0], d[o + 2], d[o + 3]
        o += 4
        std_lens = list(d[o:o + opcode_base - 1])
        o += opcode_base - 1

        def form(f, o):
            return _form(d, o, f, addr_size, 8 if off64 else 4, version, None, dstr, line_str)

        if version >= 5:
            def entries(o):
                n_fmt = d[o]
                o += 1
                fmt = []
                for _ in range(n_fmt):
                    ct, o = _uleb(d, o)
                    f, o = _uleb(d, o)
                    fmt.append((ct, f))
                count, o = _uleb(d, o)
                out = []
                for _ in range(count):
                    e = {}
                    for ct, f in fmt:
                        e[ct], o = form(f, o)
                    out.append(e)
                return out, o
            dirs, o = entries(o)
            dirs = [x.get(1, "") for x in dirs]
            files, o = entries(o)
            files = [(x.get(1, "?"), x.get(2, 0)) for x in files]
        else:
            dirs = [comp_dir]  # 0 = 编译目录(DWARF 4 及以前头里没有，从 .debug_info 取)
            while d[o]:
                s, o = _cstr(d, o)
                dirs.append(s)
            o += 1
            files = [None]
            while d[o]:
                s, o = _cstr(d, o)
                di, o = _uleb(d, o)
                _, o = _uleb(d, o)
                _, o = _uleb(d, o)
                files.append((s, di))
            o += 1

        def absolute(x):
            return x.startswith(("/", "\\")) or re.match(r"[A-Za-z]:[\\/]", x)

        def join(a, b):
            if not a or absolute(b):
                return b
            j = a.rstrip("/\\") + "/" + b
            return posixpath.normpath(j) if "\\" not in j else j

        def path(i):
            if i >= len(files) or files[i] is None:
                return "?"
            name, di = files[i]
            dirname = dirs[di] if di < len(dirs) else ""
            return join(join(dirs[0], dirname) if di else dirname, name)

        o = prog
        addr, file, line, seq = 0, 1, 1, []

        def emit():
            seq.append((addr, file, line))

        def end_seq():
            for i in range(len(seq) - 1):
                a, f, ln = seq[i]
                b = seq[i + 1][0]
                if b > a:
                    rows.append((a, b, path(f), ln))
            if seq:
                a, f, ln = seq[-1]
                if addr > a:
                    rows.append((a, addr, path(f), ln))

        while o < end:
            op = d[o]
            o += 1
            if op >= opcode_base:
                adj = op - opcode_base
                addr += (adj // line_range) * min_inst
                line += line_base + adj % line_range
                emit()
            elif op == 0:
                n, o = _uleb(d, o)
                sub, nxt = d[o], o + n
                if sub == 1:            # end_sequence
                    end_seq()
                    addr, file, line, seq = 0, 1, 1, []
                elif sub == 2:          # set_address
                    addr = int.from_bytes(d[o + 1:o + 1 + min(n - 1, addr_size)], "little")
                o = nxt
            elif op == 1:
                emit()
            elif op == 2:
                v, o = _uleb(d, o)
                addr += v * min_inst
            elif op == 3:
                v, o = _sleb(d, o)
                line += v
            elif op == 4:
                file, o = _uleb(d, o)
            elif op == 8:
                addr += ((255 - opcode_base) // line_range) * min_inst
            elif op == 9:
                addr += struct.unpack_from("<H", d, o)[0]
                o += 2
            else:                       # 5 set_column、12 set_isa 等：按标准长度跳过参数
                for _ in range(std_lens[op - 1] if op - 1 < len(std_lens) else 0):
                    _, o = _uleb(d, o)
        return end


# ---------------------------------------------------------------- 串口


def list_serial_ports():
    """-> [(端口, vid, pid)]，vid/pid 不知道时为 None"""
    if os.name == "nt":
        return _win_ports()
    import glob
    if sys.platform == "darwin":
        return [(p, None, None) for p in sorted(glob.glob("/dev/cu.usbmodem*"))]
    out = []
    for p in sorted(glob.glob("/dev/ttyACM*") + glob.glob("/dev/ttyUSB*")):
        vid = pid = None
        base = "/sys/class/tty/%s/device/.." % os.path.basename(p)
        try:
            with open(base + "/idVendor") as f:
                vid = int(f.read(), 16)
            with open(base + "/idProduct") as f:
                pid = int(f.read(), 16)
        except (OSError, ValueError):
            pass
        out.append((p, vid, pid))
    return out


def _win_ports():
    import winreg
    present = []
    try:
        k = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DEVICEMAP\SERIALCOMM")
        i = 0
        while True:
            try:
                present.append(winreg.EnumValue(k, i)[1])
            except OSError:
                break
            i += 1
    except OSError:
        return []
    ids = {}  # COM 口 -> (vid, pid)：从 Enum\USB\VID_xxxx&PID_xxxx[&MI_xx]\<实例>\Device Parameters\PortName 反查
    try:
        usb = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Enum\USB")
        i = 0
        while True:
            try:
                dev = winreg.EnumKey(usb, i)
            except OSError:
                break
            i += 1
            m = re.match(r"VID_([0-9A-Fa-f]{4})&PID_([0-9A-Fa-f]{4})", dev)
            if not m:
                continue
            dk = winreg.OpenKey(usb, dev)
            j = 0
            while True:
                try:
                    inst = winreg.EnumKey(dk, j)
                except OSError:
                    break
                j += 1
                try:
                    pk = winreg.OpenKey(dk, inst + r"\Device Parameters")
                    ids[winreg.QueryValueEx(pk, "PortName")[0]] = (int(m.group(1), 16), int(m.group(2), 16))
                except OSError:
                    pass
    except OSError:
        pass
    return [(p,) + ids.get(p, (None, None)) for p in sorted(present)]


def find_serial(dev=None):
    """选调试器的 USB 虚拟串口：给了就用；否则按 VID/PID($GDBS_USB_VIDPID 或默认)找；
    认不出 VID/PID(macOS)时只有一个候选才用"""
    if dev and dev != "auto":
        return dev
    want = DEFAULT_VIDPID
    if os.environ.get("GDBS_USB_VIDPID"):
        v, p = os.environ["GDBS_USB_VIDPID"].split(":")
        want = (int(v, 16), int(p, 16))
    ports = list_serial_ports()
    match = [p for p, v, i in ports if (v, i) == want]
    if len(match) == 1:
        return match[0]
    if not match:
        unknown = [p for p, v, _ in ports if v is None]
        if len(unknown) == 1 and len(ports) == 1:
            return unknown[0]
    raise OSError("找到 %d 个串口(%s)，认不出哪个是调试器的：用 --serial 指定" % (
        len(ports), " ".join("%s%s" % (p, "(%04x:%04x)" % (v, i) if v is not None else "") for p, v, i in ports) or "无"))


class Serial:
    """原始模式 8N1 串口。read(timeout) 超时返回 b""，设备没了抛 OSError；write 写完为止"""

    def __init__(self, dev, baud):
        self.dev = dev
        if os.name == "nt":
            self._open_win(dev, baud)
        else:
            self._open_posix(dev, baud)

    # ---- POSIX

    def _open_posix(self, dev, baud):
        import termios
        self.fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            attr = termios.tcgetattr(self.fd)
            attr[0] = attr[1] = attr[3] = 0                              # iflag oflag lflag：原始模式
            attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL       # 8N1，不管调制解调器信号
            speed = getattr(termios, "B%d" % baud, None)
            if speed is None:
                if sys.platform != "darwin":
                    raise OSError("这个系统不支持波特率 %d" % baud)
                speed = baud                                             # macOS 可以直接给数值
            attr[4] = attr[5] = speed
            attr[6][termios.VMIN] = 0
            attr[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, attr)
        except Exception:
            os.close(self.fd)
            raise

    # ---- Windows

    def _open_win(self, dev, baud):
        import ctypes
        from ctypes import wintypes
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.CreateFileW.restype = wintypes.HANDLE
        k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                    wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        # 声明参数类型：64 位 Windows 上句柄是指针大小，不声明时 ctypes 按 32 位 int 传
        H, P, DW = wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD
        for f, args in (("GetCommState", [H, P]), ("SetCommState", [H, P]), ("SetCommTimeouts", [H, P]),
                        ("ReadFile", [H, P, DW, P, P]), ("WriteFile", [H, ctypes.c_char_p, DW, P, P]),
                        ("CloseHandle", [H])):
            getattr(k32, f).argtypes = args
            getattr(k32, f).restype = wintypes.BOOL

        u32, u16, u8 = ctypes.c_uint32, ctypes.c_uint16, ctypes.c_uint8  # 固定宽度：Win32 的 DWORD/WORD/BYTE

        class DCB(ctypes.Structure):  # 28 字节
            _fields_ = [("DCBlength", u32), ("BaudRate", u32), ("fBits", u32),
                        ("wReserved", u16), ("XonLim", u16), ("XoffLim", u16),
                        ("ByteSize", u8), ("Parity", u8), ("StopBits", u8),
                        ("XonChar", ctypes.c_char), ("XoffChar", ctypes.c_char), ("ErrorChar", ctypes.c_char),
                        ("EofChar", ctypes.c_char), ("EvtChar", ctypes.c_char), ("wReserved1", u16)]

        class TIMEOUTS(ctypes.Structure):  # 20 字节
            _fields_ = [(n, u32) for n in ("ReadIntervalTimeout", "ReadTotalTimeoutMultiplier",
                                           "ReadTotalTimeoutConstant", "WriteTotalTimeoutMultiplier",
                                           "WriteTotalTimeoutConstant")]

        self._ct, self._k32, self._TIMEOUTS = ctypes, k32, TIMEOUTS
        path = dev if dev.startswith("\\\\.\\") else "\\\\.\\" + dev  # COM10 以上要这个前缀
        h = k32.CreateFileW(path, 0xC0000000, 0, None, 3, 0, None)  # GENERIC_READ|WRITE, OPEN_EXISTING
        if h in (None, wintypes.HANDLE(-1).value):
            raise OSError(ctypes.get_last_error(), "打不开串口 %s" % dev)
        self.h = h
        dcb = DCB()
        dcb.DCBlength = ctypes.sizeof(DCB)
        if not k32.GetCommState(h, ctypes.byref(dcb)):
            self.close()
            raise OSError(ctypes.get_last_error(), "GetCommState %s" % dev)
        dcb.BaudRate, dcb.ByteSize, dcb.Parity, dcb.StopBits = baud, 8, 0, 0
        dcb.fBits = 1 | (1 << 4) | (1 << 12)  # fBinary，DTR/RTS 置位，无流控、出错不中止
        if not k32.SetCommState(h, ctypes.byref(dcb)):
            self.close()
            raise OSError(ctypes.get_last_error(), "设置串口 %s 波特率 %d 失败" % (dev, baud))
        self._timeout = None

    def _win_timeout(self, timeout):
        ms = max(1, int(timeout * 1000))
        if ms != self._timeout:
            # 有数据立即返回，没有就最多等 ms 毫秒
            t = self._TIMEOUTS(0xFFFFFFFF, 0xFFFFFFFF, ms, 0, 2000)
            if not self._k32.SetCommTimeouts(self.h, self._ct.byref(t)):
                raise OSError(self._ct.get_last_error(), "SetCommTimeouts")
            self._timeout = ms

    def read(self, timeout):
        if os.name == "nt":
            self._win_timeout(timeout)
            buf = self._ct.create_string_buffer(4096)
            n = self._ct.c_uint32(0)
            if not self._k32.ReadFile(self.h, buf, 4096, self._ct.byref(n), None):
                raise OSError(self._ct.get_last_error(), "串口 %s 读失败(拔掉了？)" % self.dev)
            return buf.raw[:n.value]
        import select
        if not select.select([self.fd], [], [], timeout)[0]:
            return b""
        try:
            d = os.read(self.fd, 4096)
        except BlockingIOError:
            return b""
        if not d:
            raise OSError("串口 %s 没了(拔掉了？)" % self.dev)
        return d

    def write(self, data):
        if os.name == "nt":
            n = self._ct.c_uint32(0)
            while data:
                if not self._k32.WriteFile(self.h, data, len(data), self._ct.byref(n), None):
                    raise OSError(self._ct.get_last_error(), "串口 %s 写失败" % self.dev)
                data = data[n.value:]
            return
        while data:
            try:
                data = data[os.write(self.fd, data):]
            except BlockingIOError:
                time.sleep(0.01)

    def close(self):
        if os.name == "nt":
            if getattr(self, "h", None):
                self._k32.CloseHandle(self.h)
                self.h = None
        elif getattr(self, "fd", None) is not None:
            os.close(self.fd)
            self.fd = None
