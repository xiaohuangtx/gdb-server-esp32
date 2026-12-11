"""FLM 烧录算法：解析 .FLM(ARM ELF)和 CMSIS-Pack(.pack / 已安装的 pack 目录 / .pdsc / URL)，
组装成调试器保存的记录(和管理后台 admin.html 的 parseFlm / buildFlmRecord / parsePdsc 一样，
格式见 main/debug/flm_store.h 的 FlmRecordHeader)，在本地 pack 目录和 Keil 在线索引里查找。只用标准库。"""
import hashlib
import http.client
import io
import os
import re
import struct
import sys
import tempfile
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
import zipfile
import zlib

HEADER_SIZE = 256
NO_ENTRY = 0xFFFFFFFF
CODE_OFFSET = 32
MIN_STACK = 256
RECORD_MAGIC = 0x414D4C46  # "FLMA"
RECORD_VERSION = 2

PACK_INDEX = "https://www.keil.com/pack/index.pidx"
USER_AGENT = "mcu-debug-skill"


class FlmError(Exception):
    pass


def align(n, a):
    return (n + a - 1) // a * a


def required_ram(image_size, page_size):
    """算法需要的 RAM：BKPT 区 + 代码 + 一页数据缓冲 + 最小栈"""
    return align(CODE_OFFSET + align(image_size, 8) + page_size + MIN_STACK, 8)


def utf8(text, limit):
    """UTF-8，最多 limit 字节，不截断字符"""
    b = text.encode("utf-8")
    if len(b) > limit:
        end = limit
        while end > 0 and (b[end] & 0xC0) == 0x80:
            end -= 1
        b = b[:end]
    return b


# ---------------------------------------------------------------- .FLM


def parse_flm(data):
    """.FLM -> dict(和管理后台的 parseFlm 一样)"""
    u8 = bytes(data)

    def u32(o):
        if o < 0 or o + 4 > len(u8):
            raise FlmError("文件不完整")
        return struct.unpack_from("<I", u8, o)[0]

    def u16(o):
        if o < 0 or o + 2 > len(u8):
            raise FlmError("文件不完整")
        return struct.unpack_from("<H", u8, o)[0]

    def cstr(o, limit=256):
        e = o
        while e < len(u8) and e < o + limit and u8[e]:
            e += 1
        return u8[o:e].decode("utf-8", "replace")

    if len(u8) < 52 or u8[:4] != b"\x7fELF":
        raise FlmError("不是 ELF 文件")
    if u8[4] != 1 or u8[5] != 1 or u16(18) != 40:
        raise FlmError("不是 32 位 ARM 的 ELF 文件")
    shoff, shentsize, shnum, shstrndx = u32(32), u16(46), u16(48), u16(50)
    if not shoff or shentsize < 40 or shoff + shnum * shentsize > len(u8) or shstrndx >= shnum:
        raise FlmError("ELF 节表损坏")
    secs = []
    for i in range(shnum):
        o = shoff + i * shentsize
        secs.append({"name_off": u32(o), "type": u32(o + 4), "flags": u32(o + 8), "addr": u32(o + 12),
                     "offset": u32(o + 16), "size": u32(o + 20), "link": u32(o + 24)})
    for s in secs:
        s["name"] = cstr(secs[shstrndx]["offset"] + s["name_off"])
    symtab = next((s for s in secs if s["type"] == 2), None)
    if not symtab or symtab["link"] >= shnum:
        raise FlmError("没有符号表")
    syms = {}
    strtab = secs[symtab["link"]]["offset"]
    for o in range(symtab["offset"], symtab["offset"] + symtab["size"] - 15, 16):
        name = cstr(strtab + u32(o))
        if name and name not in syms:
            syms[name] = (u32(o + 4), u16(o + 14))
    # 代码和数据，从 0 开始链接；NOBITS(清零的数据)保持 0
    prg = [s for s in secs if s["name"] in ("PrgCode", "PrgData") and s["flags"] & 2]
    if not any(s["name"] == "PrgCode" for s in prg):
        raise FlmError("没有 PrgCode 段，不是 CMSIS Flash 算法")
    image_end = max(s["addr"] + s["size"] for s in prg)
    if image_end > 1048576:
        raise FlmError("算法代码过大")
    image = bytearray(align(image_end, 4))
    for s in prg:
        if s["type"] == 8:
            continue
        if s["offset"] + s["size"] > len(u8):
            raise FlmError("文件不完整")
        image[s["addr"]:s["addr"] + s["size"]] = u8[s["offset"]:s["offset"] + s["size"]]
    data_secs = [s for s in prg if s["name"] == "PrgData"]
    static_base = min(s["addr"] for s in data_secs) if data_secs else len(image)

    def entry(name, required):
        sym = syms.get(name)
        if not sym:
            if required:
                raise FlmError("缺少函数 " + name)
            return NO_ENTRY
        addr = sym[0] & ~1
        if addr >= image_end:
            raise FlmError(name + " 不在算法代码里")
        return addr

    dev = syms.get("FlashDevice")
    if not dev or dev[1] >= shnum:
        raise FlmError("没有 FlashDevice(设备描述)")
    ds = secs[dev[1]]
    d, dev_end = ds["offset"] + dev[0] - ds["addr"], ds["offset"] + ds["size"]
    if d < ds["offset"] or d + 160 > dev_end:
        raise FlmError("FlashDevice 损坏")
    sectors = []
    for o in range(d + 160, dev_end - 7, 8):
        size, addr = u32(o), u32(o + 4)
        if size == 0xFFFFFFFF and addr == 0xFFFFFFFF:
            break
        sectors.append((size, addr))
    f = {"device": cstr(d + 2, 128), "start": u32(d + 132), "size": u32(d + 136), "page": u32(d + 140),
         "empty": u8[d + 148], "to_prog": u32(d + 152), "to_erase": u32(d + 156), "sectors": sectors,
         "image": bytes(image), "static_base": static_base,
         "init": entry("Init", True), "uninit": entry("UnInit", False), "erase_chip": entry("EraseChip", False),
         "erase_sector": entry("EraseSector", True), "program_page": entry("ProgramPage", True)}
    if not f["size"] or not f["page"]:
        raise FlmError("FlashDevice 中的大小为 0")
    if not sectors:
        raise FlmError("FlashDevice 中没有扇区表")
    f["required"] = required_ram(len(f["image"]), f["page"])
    return f


def build_record(f, name, ram_start, ram_size, rules=()):
    """-> 调试器保存的记录(POST /api/flm 的请求体)。rules：[(cpuid, rom_id, addr, mask, value)]"""
    out = bytearray(HEADER_SIZE)
    struct.pack_into("<II", out, 0, RECORD_MAGIC, RECORD_VERSION)
    n = utf8(name, 63)
    out[8:8 + len(n)] = n
    n = utf8(f["device"], 63)
    out[72:72 + len(n)] = n
    struct.pack_into("<20I", out, 136, ram_start, ram_size, 0, 0, 0, f["start"], f["size"], f["page"], f["empty"],
                     f["to_prog"], f["to_erase"], len(f["image"]), f["static_base"], f["init"], f["uninit"],
                     f["erase_chip"], f["erase_sector"], f["program_page"], len(f["sectors"]), len(rules))
    for r in rules:
        out += struct.pack("<5I", *r)
    for size, addr in f["sectors"]:
        out += struct.pack("<II", size, addr)
    return bytes(out + f["image"])


def algo_crc(record):
    """调试器 /api/flm 报的 algo_crc：记录头里 flash_start 到 sector_count 那一段，加上扇区表和代码的 CRC-32。
    名称、型号名、RAM、规则不算在内(分开比，或者能改)"""
    rules, = struct.unpack_from("<I", record, 212)
    return zlib.crc32(record[156:212] + record[HEADER_SIZE + 20 * rules:]) & 0xFFFFFFFF


def chip_flash_size(f, alg, dev):
    """这个型号从算法起始地址开始的 Flash 有多大(.pdsc 里芯片的 ROM 区，否则算法在这个型号上的范围)，
    不知道就 None。只用于只读检查和显示：记录里保留算法完整的范围——同一个芯片特征(DEV_ID)常常
    对应几种容量，绑定后容量更大的型号也用这个算法"""
    sizes = [m["size"] for m in (dev or {}).get("roms", []) if m["start"] == f["start"]]
    if not sizes and alg and alg.get("start") == f["start"] and alg.get("size"):
        sizes = [alg["size"]]
    return min(min(sizes), f["size"]) if sizes else None


def default_ram(f, dev, alg):
    """-> (ram_start, ram_size)：算法自己的 RAMstart/RAMsize，否则芯片的 RAM(只取够用的大小)，否则 0x20000000"""
    fit = align(f["required"] + 1024, 1024)
    if alg and alg.get("ram_start") is not None and alg.get("ram_size"):
        return alg["ram_start"], alg["ram_size"]
    ram = dev and dev.get("ram")
    if ram:
        return ram["start"], min(ram["size"], fit)
    return 0x20000000, fit


def describe_sectors(f):
    """例如 "16 KB x 4, 64 KB, 128 KB x 7"(和调试器的 DescribeSectors 一样)"""
    def size(n):
        return "%d KB" % (n // 1024) if n >= 1024 and n % 1024 == 0 else "%d B" % n
    secs, parts = f["sectors"], []
    for i, (sz, addr) in enumerate(secs):
        end = secs[i + 1][1] if i + 1 < len(secs) else f["size"]
        count = (end - addr) // sz if sz else 0
        parts.append(size(sz) + (" x %d" % count if len(secs) > 1 and count > 1 else ""))
    return ", ".join(parts)


def size_text(n):
    """整数的 MB / KB 原样写；其他的大于 1 MB 写约数(下载量等)，否则写字节数(Flash、RAM 大小不能取整)"""
    if n >= 1048576 and n % 1048576 == 0:
        return "%d MB" % (n // 1048576)
    if n >= 1024 and n % 1024 == 0:
        return "%d KB" % (n // 1024)
    if n >= 1048576:
        return "%.1f MB" % (n / 1048576)
    return "%d B" % n


# ---------------------------------------------------------------- .pdsc


def pack_path(p):
    """.pdsc 里的路径可能用 "\\"，大小写也可能和文件不同(pack 多在 Windows 上做)"""
    p = p.replace("\\", "/")
    while p.startswith("./"):
        p = p[2:]
    return p.lower()


def _num(s):
    if s is None:
        return None
    s = s.strip()
    try:
        n = int(s, 16) if s[:2].lower() == "0x" else int(s, 10)
    except ValueError:
        return None
    return n if 0 <= n <= 0xFFFFFFFF else None


def _local(tag):
    return tag.rsplit("}", 1)[-1]


def natural_key(s):
    return [int(t) if t.isdigit() else t.lower() for t in re.split(r"(\d+)", s)]


def parse_pdsc(text):
    """.pdsc -> 有 Flash 算法的芯片 [{name, algorithms:[...], ram}]。<memory>、<algorithm> 按
    family → subFamily → device → variant 继承，下一级的同名项替换上一级的(和管理后台一样)"""
    try:
        root = ET.fromstring(text)
    except ET.ParseError as e:
        raise FlmError(".pdsc 不是有效的 XML：%s" % e)
    yes = ("1", "true")
    devices = []

    def walk(node, memories, algorithms):
        memories, algorithms = dict(memories), dict(algorithms)
        for c in node:
            tag, a = _local(c.tag), c.attrib.get
            if tag == "memory":
                m = {"id": a("id") or "", "name": a("name") or "", "access": a("access") or "",
                     "start": _num(a("start")), "size": _num(a("size")), "default": a("default") in yes}
                memories[m["id"] or m["name"]] = m
            elif tag == "algorithm" and a("name") and (a("style") or "").lower() != "iar":
                algorithms[pack_path(a("name"))] = {
                    "path": a("name").replace("\\", "/"), "start": _num(a("start")), "size": _num(a("size")),
                    "ram_start": _num(a("RAMstart")), "ram_size": _num(a("RAMsize")),
                    "default": a("default") in yes, "core": a("Pname") or ""}
        tag = _local(node.tag)
        name = node.attrib.get("Dvariant" if tag == "variant" else "Dname")
        # variant 只有自己带 memory / algorithm 时才单列
        own = any(_local(c.tag) in ("memory", "algorithm") for c in node)
        if name and algorithms and (tag == "device" or own):
            # RAM：老 pack 是 "IRAMx"，否则可写、不是外设区
            rams = [m for m in memories.values() if m["start"] is not None and m["size"] and (
                re.match(r"(?i)^IRAM", m["id"]) or (not m["id"] and "w" in m["access"] and "p" not in m["access"]))]
            ram = next((m for m in rams if m["default"]), rams[0] if rams else None)
            # Flash：老 pack 是 "IROMx"，否则可执行、不可写
            roms = [m for m in memories.values() if m["start"] is not None and m["size"] and (
                re.match(r"(?i)^IROM", m["id"]) or (not m["id"] and "x" in m["access"] and "w" not in m["access"]))]
            devices.append({"name": name, "algorithms": list(algorithms.values()), "ram": ram, "roms": roms})
        for c in node:
            if _local(c.tag) in ("family", "subFamily", "device", "variant"):
                walk(c, memories, algorithms)

    for lst in root.iter():
        if _local(lst.tag) == "devices":
            walk(lst, {}, {})
    seen, out = set(), []
    for d in devices:
        if d["name"].lower() not in seen:
            seen.add(d["name"].lower())
            out.append(d)
    return sorted(out, key=lambda d: natural_key(d["name"]))


def pdsc_pack_name(text):
    """-> "Vendor.Name 版本"，读不出就 "" """
    try:
        root = ET.fromstring(text)
    except ET.ParseError:
        return ""
    get = {_local(c.tag): (c.text or "").strip() for c in root}
    ver = ""
    for c in root:
        if _local(c.tag) == "releases":
            r = next(iter(c), None)
            ver = r.attrib.get("version", "") if r is not None else ""
    return ("%s.%s %s" % (get.get("vendor", ""), get.get("name", ""), ver)).strip(". ")


# ---------------------------------------------------------------- pack 来源：zip 文件 / 目录 / URL


class HttpFile(io.RawIOBase):
    """只读、可 seek 的远程文件：按需用 HTTP Range 取块，zipfile 读 pack 时只下载目录和用到的文件"""
    BLOCK = 256 * 1024

    def __init__(self, url, timeout=60):
        super().__init__()
        self.timeout = timeout
        self.blocks = {}
        self.pos = 0
        self.downloaded = 0
        resp = self._open(url, "bytes=0-0")
        cr = resp.headers.get("Content-Range", "")
        if resp.status != 206 or "/" not in cr:
            resp.close()
            raise FlmError("服务器不支持按范围下载")
        self.url = resp.geturl()  # 跟随重定向之后的地址
        self.size = int(cr.rsplit("/", 1)[1])
        resp.read()
        resp.close()

    def _open(self, url, rng):
        req = urllib.request.Request(url, headers={"Range": rng, "User-Agent": USER_AGENT})
        try:
            return urllib.request.urlopen(req, timeout=self.timeout)
        except urllib.error.HTTPError as e:
            raise FlmError("下载 %s 失败：HTTP %d" % (url, e.code))
        except (urllib.error.URLError, OSError, ValueError, http.client.HTTPException) as e:
            raise FlmError("下载 %s 失败：%s" % (url, getattr(e, "reason", e)))

    def _fetch(self, first, last):
        lo, hi = first * self.BLOCK, min((last + 1) * self.BLOCK, self.size) - 1
        resp = self._open(self.url, "bytes=%d-%d" % (lo, hi))
        data = resp.read()
        resp.close()
        if resp.status != 206 or len(data) != hi - lo + 1:
            raise FlmError("按范围下载失败(HTTP %d，%d 字节)" % (resp.status, len(data)))
        self.downloaded += len(data)
        for i in range(first, last + 1):
            self.blocks[i] = data[(i - first) * self.BLOCK:(i - first + 1) * self.BLOCK]

    def readable(self):
        return True

    def seekable(self):
        return True

    def tell(self):
        return self.pos

    def seek(self, offset, whence=0):
        self.pos = offset if whence == 0 else self.pos + offset if whence == 1 else self.size + offset
        return self.pos

    def readinto(self, b):
        n = max(0, min(len(b), self.size - self.pos))
        if not n:
            return 0
        first, last = self.pos // self.BLOCK, (self.pos + n - 1) // self.BLOCK
        missing = [i for i in range(first, last + 1) if i not in self.blocks]
        if missing:
            self._fetch(missing[0], missing[-1])
        data = b"".join(self.blocks[i] for i in range(first, last + 1))
        off = self.pos - first * self.BLOCK
        b[:n] = data[off:off + n]
        self.pos += n
        return n


def download(url, limit=64 << 20, timeout=60):
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    try:
        resp = urllib.request.urlopen(req, timeout=timeout)
        data = resp.read(limit + 1)
    except urllib.error.HTTPError as e:
        raise FlmError("下载 %s 失败：HTTP %d" % (url, e.code))
    except (urllib.error.URLError, OSError, ValueError, http.client.HTTPException) as e:
        raise FlmError("下载 %s 失败：%s" % (url, getattr(e, "reason", e)))
    if len(data) > limit:
        raise FlmError("%s 超过 %d MB，服务器又不支持按范围下载：请手动下载后给本地路径" % (url, limit >> 20))
    return data


class Pack:
    """一个 pack：.pack(zip，本地或 URL)、已安装的 pack 目录、.pdsc 文件(取所在目录)，或单个 .FLM。
    .files：pack_path -> 原路径(zip 里的名字或本地文件)；.pdsc：最浅的 .pdsc 的 pack_path，没有就 None"""

    def __init__(self, src):
        self.src, self.zip, self.dir, self.http, self.flm_data = src, None, None, None, None
        if re.match(r"(?i)^https?://", src):
            if src.lower().split("?")[0].endswith(".flm"):
                self.flm_data = download(src, 4 << 20)
                self.files = {pack_path(os.path.basename(src.split("?")[0])): src}
            else:
                try:
                    self.http = HttpFile(src)
                    fp = self.http
                except FlmError as e:
                    if "按范围" not in str(e):
                        raise
                    fp = io.BytesIO(download(src))
                self._open_zip(fp)
        elif os.path.isdir(src):
            self.dir = src
            self.files = {}
            for root, dirs, names in os.walk(src):
                dirs[:] = [d for d in dirs if not d.startswith(".")]
                for n in names:
                    full = os.path.join(root, n)
                    self.files[pack_path(os.path.relpath(full, src))] = full
        elif not os.path.isfile(src):
            raise FlmError("找不到 " + src)
        elif src.lower().endswith(".pdsc"):
            self.__init__(os.path.dirname(os.path.abspath(src)))
            self.src = src
            return
        else:
            with open(src, "rb") as fp:
                head = fp.read(4)
            if head[:2] == b"PK":
                self._open_zip(src)
            elif head == b"\x7fELF":
                with open(src, "rb") as fp:
                    self.flm_data = fp.read()
                self.files = {pack_path(os.path.basename(src)): src}
            else:
                raise FlmError("%s 既不是 .FLM(ELF)也不是 .pack(zip)" % src)
        pdscs = [p for p in self.files if p.endswith(".pdsc")]
        self.pdsc = min(pdscs, key=lambda p: p.count("/")) if pdscs else None  # pack 里的路径

    def _open_zip(self, fp):
        try:
            self.zip = zipfile.ZipFile(fp)
        except (zipfile.BadZipFile, OSError) as e:
            raise FlmError("不是有效的 pack(zip)：%s" % e)
        self.files = {pack_path(i.filename): i.filename for i in self.zip.infolist() if not i.is_dir()}

    def flms(self):
        return sorted((p for p in self.files if p.endswith(".flm")), key=natural_key)

    def read(self, path):
        if self.flm_data is not None:  # 单个 .FLM
            return self.flm_data
        real = self.files.get(pack_path(path))
        if real is None:
            raise FlmError("pack 里没有 " + path)
        if self.zip:
            try:
                return self.zip.read(real)
            except (zipfile.BadZipFile, zlib.error, EOFError, OSError, NotImplementedError) as e:
                raise FlmError("读 pack 里的 %s 失败：%s" % (real, e))
        with open(real, "rb") as fp:
            return fp.read()

    def devices(self):
        """-> (芯片列表, 说明)。芯片只保留 pack 里确实有其算法文件的"""
        if self.flm_data is not None:
            return [], ""
        if not self.pdsc:
            return [], "pack 里没有 .pdsc，不知道每个算法对应哪些芯片：用 --algo 选算法文件，并用 --ram 给 RAM"
        devs = parse_pdsc(self.read(self.pdsc).decode("utf-8", "replace"))
        for d in devs:
            d["algorithms"] = [a for a in d["algorithms"] if pack_path(a["path"]) in self.files]
        return [d for d in devs if d["algorithms"]], ""

    def close(self):
        if self.zip:
            self.zip.close()


def same_layout(a, b):
    """算法、RAM、Flash(ROM 区)都一样：烧录时没有区别"""
    def key(d):
        return ([(x["path"].lower(), x["start"], x["size"], x["ram_start"], x["ram_size"]) for x in d["algorithms"]],
                d["ram"] and (d["ram"]["start"], d["ram"]["size"]),
                sorted((m["start"], m["size"]) for m in d.get("roms", [])))
    return key(a) == key(b)


def select_device(devices, want):
    """按型号选芯片：完全一致 > 唯一前缀 > 唯一包含；几个候选的算法和 RAM 完全一样时取第一个。
    -> (芯片, 说明)；选不出时抛 FlmError 并列出候选"""
    if not devices:
        raise FlmError("pack 里没有带 Flash 算法的芯片")
    if not want:
        if len(devices) == 1:
            return devices[0], ""
        raise FlmError("pack 里有 %d 个芯片，要用 --device 指定型号，例如 %s" % (
            len(devices), ", ".join(d["name"] for d in devices[:8])))
    w = want.lower()
    for d in devices:
        if d["name"].lower() == w:
            return d, ""
    for how in (lambda n: n.startswith(w), lambda n: w in n):
        cands = [d for d in devices if how(d["name"].lower())]
        if len(cands) == 1:
            return cands[0], ""
        if cands and all(same_layout(cands[0], c) for c in cands[1:]):
            return cands[0], "%s 匹配 %d 个型号(%s)，它们的算法和 RAM 一样，取 %s" % (
                want, len(cands), ", ".join(c["name"] for c in cands[:6]) + (" ..." if len(cands) > 6 else ""),
                cands[0]["name"])
        if cands:
            raise FlmError("%s 匹配 %d 个型号，它们的 Flash 算法或 RAM 不同，要写得更具体：%s" % (
                want, len(cands), ", ".join(c["name"] for c in cands[:30]) + (" ..." if len(cands) > 30 else "")))
    near = []
    for n in range(len(w) - 1, 3, -1):
        near = [d["name"] for d in devices if d["name"].lower().startswith(w[:n])]
        if near:
            break
    raise FlmError("pack 里没有 %s%s" % (want, "；相近的型号：" + ", ".join(near[:30]) if near else ""))


def select_algorithm(algorithms, want):
    """--algo(文件名的一部分)选；没给就用默认算法里起始地址最低的(主 Flash)，没有默认的就取起始地址最低的"""
    if want:
        w = want.lower()
        cands = [a for a in algorithms if w in a["path"].lower().rsplit("/", 1)[-1]]
        if len(cands) != 1:
            raise FlmError("--algo %s 匹配 %d 个算法：%s" % (
                want, len(cands), ", ".join(a["path"] for a in algorithms)))
        return cands[0]
    pool = [a for a in algorithms if a["default"]] or algorithms
    return min(pool, key=lambda a: (a["start"] if a["start"] is not None else 0xFFFFFFFF + 1, a["path"]))


def algorithm_text(a):
    return "%s%s%s%s%s" % (
        a["path"].rsplit("/", 1)[-1],
        " · 0x%08X 起 %s" % (a["start"], size_text(a["size"])) if a["start"] is not None and a["size"] else "",
        " · RAM 0x%08X+0x%X" % (a["ram_start"], a["ram_size"]) if a["ram_start"] is not None and a["ram_size"] else "",
        " · " + a["core"] if a["core"] else "", " (默认)" if a["default"] else "")


# ---------------------------------------------------------------- 查找：本地 pack 目录、Keil 在线索引


def pack_roots():
    """常见的 pack 安装目录(存在的)"""
    home = os.path.expanduser("~")
    cands = [os.environ.get("CMSIS_PACK_ROOT", ""), os.path.join(home, ".cache", "arm", "packs"),
             os.path.join(home, ".arm", "Packs"), os.path.join(home, "Library", "Arm", "Packs")]
    if sys.platform == "win32":
        local = os.environ.get("LOCALAPPDATA", os.path.join(home, "AppData", "Local"))
        cands += [os.path.join(local, "Arm", "Packs")]
        for drive in ("C:", "D:"):
            for keil in ("Keil_v5", "Keil"):
                cands += [os.path.join(drive + "\\", keil, "ARM", "PACK"), os.path.join(drive + "\\", keil, "ARM", "Flash")]
    out = []
    for c in cands:
        if c and os.path.isdir(c) and os.path.realpath(c) not in [os.path.realpath(x) for x in out]:
            out.append(c)
    return out


def _walk(root, max_depth):
    root = os.path.abspath(root)
    base = root.rstrip(os.sep).count(os.sep)
    for cur, dirs, names in os.walk(root):
        depth = cur.count(os.sep) - base
        dirs[:] = [d for d in dirs if depth < max_depth and d not in (".Web", "node_modules", ".git")]
        yield cur, names


def find_local(keyword, dirs, max_depth=5):
    """-> [{kind, path, pack, devices}]：pdsc 里有匹配型号的已安装 pack / .pack 文件，文件名匹配的 .FLM"""
    k = keyword.lower()
    out, seen = [], set()
    for root in dirs:
        for cur, names in _walk(root, max_depth):
            for n in names:
                full = os.path.join(cur, n)
                low = n.lower()
                try:
                    if low.endswith(".pdsc"):
                        with open(full, "rb") as fp:
                            text = fp.read().decode("utf-8", "replace")
                        if k not in text.lower():
                            continue
                        devs = [d["name"] for d in parse_pdsc(text) if k in d["name"].lower()]
                        if devs and cur not in seen:
                            seen.add(cur)
                            out.append({"kind": "pack 目录", "path": cur, "pack": pdsc_pack_name(text), "devices": devs})
                    elif low.endswith(".pack"):
                        with zipfile.ZipFile(full) as z:
                            pd = sorted((i.filename for i in z.infolist() if i.filename.lower().endswith(".pdsc")),
                                        key=lambda p: p.count("/"))
                            if not pd:
                                continue
                            text = z.read(pd[0]).decode("utf-8", "replace")
                        if k not in text.lower():
                            continue
                        devs = [d["name"] for d in parse_pdsc(text) if k in d["name"].lower()]
                        if devs:
                            out.append({"kind": ".pack", "path": full, "pack": pdsc_pack_name(text), "devices": devs})
                    elif low.endswith(".flm") and k in low:
                        out.append({"kind": ".FLM", "path": full, "pack": "", "devices": []})
                except (OSError, zipfile.BadZipFile, FlmError):
                    continue
    return out


def load_index(cache_dir=None, max_age=86400):
    """Keil 的 pack 索引(约 250 KB)，缓存一天 -> [{vendor, name, version, url, deprecated}]"""
    url = os.environ.get("GDBS_PACK_INDEX", PACK_INDEX)
    cache_dir = cache_dir or os.path.join(tempfile.gettempdir(), "mcu-debug")
    path = os.path.join(cache_dir, "index-%s.pidx" % hashlib.sha1(url.encode()).hexdigest()[:8])
    data = None
    if os.path.isfile(path) and time.time() - os.path.getmtime(path) < max_age:
        with open(path, "rb") as fp:
            data = fp.read()
    if data is None:
        data = download(url, 16 << 20)
        os.makedirs(cache_dir, exist_ok=True)
        with open(path, "wb") as fp:
            fp.write(data)
    try:
        root = ET.fromstring(data)
    except ET.ParseError as e:
        raise FlmError("pack 索引不是有效的 XML：%s" % e)
    out = []
    for p in root.iter():
        if _local(p.tag) != "pdsc":
            continue
        a = p.attrib
        if not (a.get("url") and a.get("vendor") and a.get("name") and a.get("version")):
            continue
        url = a["url"] if a["url"].endswith("/") else a["url"] + "/"
        out.append({"vendor": a["vendor"], "name": a["name"], "version": a["version"],
                    "url": "%s%s.%s.%s.pack" % (url, a["vendor"], a["name"], a["version"]),
                    "deprecated": bool(a.get("deprecated"))})
    return out


def find_online(keyword, index):
    """按 pack 名字匹配：型号从后往前截短，直到有 pack 名字包含它(STM32F407VG -> STM32F4 -> STM32F4xx_DFP)。
    设备支持包(DFP)排前面，弃用的不要"""
    k = re.sub(r"[^0-9a-z]", "", keyword.lower())
    live = [p for p in index if not p["deprecated"]]
    dfp = [p for p in live if re.search(r"(?i)dfp|devicefamilypack", p["name"])]

    def hit(name, part):
        # 只从词首比(名字按非字母数字分词)：AT32F403A 不能匹配 BAT32A233
        tokens = [t for t in re.split(r"[^0-9a-z]+", name.lower()) if t]
        return any("".join(tokens[i:]).startswith(part) for i in range(len(tokens)))
    # Microchip 的型号带 AT 前缀，pack 名字不带(ATSAMD21G18 -> SAMD21_DFP)
    words = [k[2:]] if k.startswith("atsam") else [k]
    # 先只看设备支持包：开发板的 BSP 包名字更像型号(STM32F407G-DISC1_BSP)，但里面没有算法
    for pool in (dfp, [p for p in live if p not in dfp]):
        for w in words:
            for n in range(len(w), 2, -1):
                hits = [p for p in pool if hit(p["name"], w[:n])]
                if hits:
                    return sorted(hits, key=lambda p: natural_key(p["name"]))
    return []


# ---------------------------------------------------------------- 芯片特征(GET /api/flm 的 chip)

CORES = {0xC20: "Cortex-M0", 0xC60: "Cortex-M0+", 0xC21: "Cortex-M1", 0xC23: "Cortex-M3", 0xC24: "Cortex-M4",
         0xC27: "Cortex-M7", 0xD20: "Cortex-M23", 0xD21: "Cortex-M33", 0xD22: "Cortex-M55", 0xD23: "Cortex-M85",
         0xD24: "Cortex-M52"}
# ROM 表的 JEP106 "续码/ID"
VENDORS = {(4, 0x3B): "ARM", (0, 0x20): "ST", (0, 0x15): "NXP", (0, 0x17): "TI", (0, 0x1F): "Atmel/Microchip",
           (2, 0x44): "Nordic", (2, 0x21): "Silicon Labs", (0, 0x41): "Infineon", (0, 0x34): "Cypress",
           (4, 0x23): "Renesas", (6, 0x76): "Holtek", (6, 0x48): "GigaDevice"}
# STM32 的 DBGMCU_IDCODE.DEV_ID(参考手册)。兼容芯片(GD32、AT32、APM32 等)常用同一个编号，只作提示
STM32_DEV_IDS = {
    0x440: "STM32F030x8/F05x", 0x442: "STM32F030xC/F09x", 0x444: "STM32F03x", 0x445: "STM32F04x/F070x6",
    0x448: "STM32F07x", 0x412: "STM32F10x 小容量", 0x410: "STM32F10x 中容量", 0x414: "STM32F10x 大容量",
    0x430: "STM32F10x XL 容量", 0x418: "STM32F105/107", 0x420: "STM32F100 中小容量", 0x428: "STM32F100 大容量",
    0x422: "STM32F302xB/C/F303xB/C", 0x432: "STM32F37x", 0x438: "STM32F303x6/8/F334", 0x439: "STM32F301/F302x6/8",
    0x446: "STM32F302xD/E/F303xD/E", 0x411: "STM32F2xx", 0x413: "STM32F405/407/415/417", 0x419: "STM32F42x/43x",
    0x423: "STM32F401xB/C", 0x433: "STM32F401xD/E", 0x458: "STM32F410", 0x431: "STM32F411", 0x441: "STM32F412",
    0x463: "STM32F413/423", 0x421: "STM32F446", 0x434: "STM32F469/479", 0x449: "STM32F74x/75x",
    0x451: "STM32F76x/77x", 0x452: "STM32F72x/73x", 0x466: "STM32G03x/04x", 0x460: "STM32G07x/08x",
    0x456: "STM32G05x/06x", 0x467: "STM32G0Bx/0Cx", 0x468: "STM32G431/441", 0x469: "STM32G47x/48x",
    0x479: "STM32G491/4A1", 0x457: "STM32L01x/02x", 0x425: "STM32L031/041", 0x417: "STM32L05x/06x",
    0x447: "STM32L07x/08x", 0x416: "STM32L1 Cat.1", 0x429: "STM32L1 Cat.2", 0x427: "STM32L1 Cat.3",
    0x436: "STM32L1 Cat.4", 0x437: "STM32L1 Cat.5/6", 0x464: "STM32L41x/42x", 0x435: "STM32L43x/44x",
    0x462: "STM32L45x/46x", 0x415: "STM32L47x/48x", 0x461: "STM32L49x/4Ax", 0x470: "STM32L4R/4S",
    0x471: "STM32L4P/4Q", 0x450: "STM32H74x/75x", 0x480: "STM32H7A3/7B", 0x483: "STM32H72x/73x",
    0x495: "STM32WB5x", 0x497: "STM32WLE/WL5x", 0x472: "STM32L552/562", 0x482: "STM32U575/585",
    0x443: "STM32C011", 0x453: "STM32C031",
}
DBGMCU_ADDRS = (0x40015800, 0xE0042000, 0xE0044000, 0x5C001000)


def chip_text(chip):
    """芯片特征 -> 一行说明"""
    parts = []
    if chip.get("cpuid"):
        parts.append(CORES.get((chip["cpuid"] >> 4) & 0xFFF, "CPUID 0x%08X" % chip["cpuid"]))
    rom = chip.get("rom_id", 0)
    if rom:
        key = (rom >> 24, (rom >> 16) & 0x7F)
        parts.append("ROM 表 %s 0x%03X" % (VENDORS.get(key, "JEP106 %d/0x%02X" % key), rom & 0xFFF))
    if chip.get("mask"):
        parts.append("ID 寄存器 [0x%08X] = 0x%03X" % (chip["addr"], chip["value"]))
    return "，".join(parts) or "没有读到特征"


def chip_hint(chip):
    """DEV_ID 对应的 STM32 系列(兼容芯片也可能同号)；不是 DBGMCU 就 "" """
    if chip.get("mask") and chip.get("addr") in DBGMCU_ADDRS:
        fam = STM32_DEV_IDS.get(chip["value"] & 0xFFF)
        if fam:
            return "%s 或同号的兼容芯片" % fam
    return ""
