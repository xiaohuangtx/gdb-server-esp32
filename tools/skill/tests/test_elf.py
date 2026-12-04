"""ELF 解析(mcu_common.Elf)和镜像处理(gdbs)：
- fixtures/ 下的样本和 arm-none-eabi 工具链生成的标准答案逐项对比(烧录数据、符号、源码行)
- 现造的最小 ELF：Keil(armlink)按装载区域取(含节间填充)，其他按节取(空隙不写)，装载地址换算
- 拒绝错误的文件；优先用编译生成的 hex；hex 读写
- 设了 MCU_DEBUG_SAMPLES 时，拿真实工程的 .elf/.axf/.out 和同一次编译的 .hex 对比"""
import contextlib
import glob
import io
import json
import os
import posixpath
import struct
import tempfile
import time
import unittest

from support import FIXTURES, gdbs, load_image, mcu_common, run

Elf, ElfError = mcu_common.Elf, mcu_common.ElfError


def ihex_map(text):
    """Intel HEX 文本 -> {地址: 字节}"""
    mem, base = {}, 0
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        b = bytes.fromhex(line[1:])
        typ = b[3]
        if typ == 0:
            a = base + ((b[1] << 8) | b[2])
            for i, v in enumerate(b[4:4 + b[0]]):
                mem[a + i] = v
        elif typ in (2, 4):
            base = ((b[4] << 8) | b[5]) * (16 if typ == 2 else 65536)
        elif typ == 1:
            break
    return mem


def seg_map(segs):
    mem = {}
    for a, d in segs:
        for i, v in enumerate(d):
            mem[a + i] = v
    return mem


def same_line(got, want):
    """源码行一致：两边都不知道行号(??、:?、:0)也算"""
    def unknown(x):
        return x.startswith("??") or x.endswith(":?") or x.endswith(":0")
    if unknown(got) and unknown(want):
        return True
    return posixpath.normpath(got.replace("\\", "/")) == posixpath.normpath(want.replace("\\", "/"))


# ---------------------------------------------------------------- 现造 ELF


def build_elf(sections, segments, machine=40, etype=2, comment=None, elfclass=1):
    """最小的 32 位小端 ELF。sections: [dict(name, data|size, addr, flags, type=1 PROGBITS / 8 NOBITS, pad=节前填充)]
    segments: [(paddr, vaddr, [节下标])]，段的文件范围从第一个节到最后一个节，中间的填充也在段里"""
    out = bytearray(0x100)
    offs = []
    for s in sections:
        out += s.get("pad", b"")
        offs.append(len(out))
        if s.get("type", 1) != 8:
            out += s["data"]
    extra = []
    if comment is not None:
        extra.append({"name": ".comment", "type": 1, "flags": 0x30, "addr": 0, "data": comment})
    for s in extra:
        offs.append(len(out))
        out += s["data"]
    allsec = sections + extra
    names = bytearray(b"\0")
    name_off = []
    for s in allsec + [{"name": ".shstrtab"}]:
        name_off.append(len(names))
        names += s["name"].encode() + b"\0"
    shstr_off = len(out)
    out += names
    while len(out) % 4:
        out += b"\0"
    phoff = len(out)
    for paddr, vaddr, idx in segments:
        start = offs[idx[0]]
        last = sections[idx[-1]]
        end = offs[idx[-1]] + (len(last["data"]) if last.get("type", 1) != 8 else 0)
        out += struct.pack("<IIIIIIII", 1, start, vaddr, paddr, end - start, end - start, 7, 4)
    shoff = len(out)
    out += bytes(40)  # 空节
    for i, s in enumerate(allsec):
        size = s.get("size", len(s.get("data", b"")))
        out += struct.pack("<IIIIIIIIII", name_off[i], s.get("type", 1), s.get("flags", 2), s.get("addr", 0),
                           offs[i], size, 0, 0, 4, 0)
    out += struct.pack("<IIIIIIIIII", name_off[-1], 3, 0, 0, shstr_off, len(names), 0, 0, 1, 0)
    shnum = len(allsec) + 2
    ident = b"\x7fELF" + bytes([elfclass, 1, 1]) + bytes(9)
    out[:52] = ident + struct.pack("<HHIIIIIHHHHHH", etype, machine, 1, 0, phoff, shoff, 0, 52, 32,
                                   len(segments), 40, shnum, shnum - 1)
    return bytes(out)


def keil_like(comment):
    """Keil 那样：一个装载段里 ER_IROM1(代码) + 4 字节对齐填充 + RW_IRAM1(RW 初值，运行地址在 RAM)"""
    secs = [{"name": "ER_IROM1", "addr": 0x08000000, "flags": 6, "data": bytes(range(0x11, 0x21))},
            {"name": "RW_IRAM1", "addr": 0x20000000, "flags": 3, "data": b"\x22" * 8, "pad": b"\x5a" * 4},
            {"name": "RW_IRAM1", "addr": 0x20000008, "flags": 3, "type": 8, "size": 0x100}]
    return build_elf(secs, [(0x08000000, 0x08000000, [0, 1])], comment=comment)


class Fixtures(unittest.TestCase):
    """fixtures/*.elf 和工具链的答案(expected/)对比；样本由 fixtures/make_fixtures.py 生成"""

    def fixtures(self):
        paths = sorted(glob.glob(os.path.join(FIXTURES, "*.elf")))
        self.assertTrue(paths, "fixtures/ 下没有样本")
        return paths

    def expected(self, path):
        name = os.path.splitext(os.path.basename(path))[0]
        with open(os.path.join(FIXTURES, "expected", name + ".hex")) as f:
            hexmap = ihex_map(f.read())
        with open(os.path.join(FIXTURES, "expected", name + ".json")) as f:
            return hexmap, json.load(f)

    def test_image_matches_objcopy(self):
        for path in self.fixtures():
            with self.subTest(os.path.basename(path)):
                e = Elf(path)
                self.assertEqual(seg_map(e.load_segments()), self.expected(path)[0])
                self.assertIn("按节", e.method)

    def test_layout(self):
        """.data 按装载地址(Flash)烧；.text 和 .product_id 之间的空隙不写"""
        segs = seg_map(Elf(os.path.join(FIXTURES, "d5_O2.elf")).load_segments())
        self.assertIn(0x08000400, segs)                 # .product_id
        self.assertEqual(bytes(segs[0x08000400 + i] for i in range(4)), struct.pack("<I", 0x12345678))
        self.assertNotIn(0x08000300, segs)              # 空隙
        self.assertFalse([a for a in segs if a >= 0x20000000])  # 不往 RAM 地址烧
        self.assertEqual(bytes(segs[0x08000404 + i] for i in range(4)), struct.pack("<I", 1))  # g_init[0] 的初值

    def test_symbols(self):
        for path in self.fixtures():
            e = Elf(path)
            for name, (addr, size) in self.expected(path)[1]["symbols"].items():
                with self.subTest(os.path.basename(path), symbol=name):
                    self.assertEqual(e.symbol(name), (addr, size))

    def test_lines(self):
        for path in self.fixtures():
            e = Elf(path)
            lines = self.expected(path)[1]["lines"]
            bad = [(a, want, e.line_at(int(a, 16))) for a, want in lines.items()
                   if not same_line(e.line_at(int(a, 16)) or "??:0", want)]
            with self.subTest(os.path.basename(path)):
                self.assertEqual(bad, [])

    def test_describe(self):
        e = Elf(os.path.join(FIXTURES, "d5_O0.elf"))
        addr, _ = e.symbol("compute")
        self.assertRegex(e.describe(addr + 4), r"^compute\+0x4 at /project/src/a\.c:\d+$")
        self.assertIn("不在任何函数里", e.describe(0x08000300))
        self.assertTrue(e.has_symbol("g_init"))
        self.assertIsNone(e.symbol("no_such_symbol"))


class Layouts(unittest.TestCase):
    def load(self, data):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "x.axf")
            with open(p, "wb") as f:
                f.write(data)
            e = Elf(p)
            return e, e.load_segments()

    def test_keil_load_region(self):
        e, segs = self.load(keil_like(b"Component: Arm Compiler for Embedded 6.24 Tool: armlink [5f371500]\0"))
        self.assertIn("armlink", e.method)
        self.assertEqual(segs, [(0x08000000, bytes(range(0x11, 0x21)) + b"\x5a" * 4 + b"\x22" * 8)])

    def test_other_by_section(self):
        e, segs = self.load(keil_like(b"GCC: (Arm GNU Toolchain) 15.3\0"))
        self.assertIn("按节", e.method)
        self.assertEqual(seg_map(segs), seg_map([(0x08000000, bytes(range(0x11, 0x21))), (0x08000014, b"\x22" * 8)]))

    def test_rejects(self):
        good = keil_like(None)
        cases = {
            "RISC-V": good[:18] + struct.pack("<H", 243) + good[20:],
            "Xtensa": good[:18] + struct.pack("<H", 94) + good[20:],
            "目标文件 .o": good[:16] + struct.pack("<H", 1) + good[18:],
            "损坏或不完整": good[:300],
        }
        for want, data in cases.items():
            with self.subTest(want), self.assertRaises(ElfError) as cm:
                self.load(data)
            self.assertIn(want, str(cm.exception))

    def test_gbk_path(self):
        """中文 Windows 上 Keil 按 GBK 写路径"""
        self.assertEqual(mcu_common._text("C:\\例程\\main.c".encode("gbk")), "C:\\例程\\main.c")
        self.assertEqual(mcu_common._text("/项目/a.c".encode("utf-8")), "/项目/a.c")


class Images(unittest.TestCase):
    def test_ihex_round_trip(self):
        cases = [[(0x08000000, bytes(range(256)) * 3)], [(0x0800FFF8, bytes(range(40)))],
                 [(0x0801FFF3, os.urandom(1000)), (0x20000000, b"\x01\x02")]]
        for segs in cases:
            with self.subTest([hex(a) for a, _ in segs]), tempfile.TemporaryDirectory() as d:
                p = os.path.join(d, "x.hex")
                with open(p, "w") as f:
                    f.write(gdbs.to_ihex(segs))
                self.assertEqual(seg_map(load_image(p)), seg_map(segs))

    def test_prefer_hex(self):
        with tempfile.TemporaryDirectory() as d:
            elf = os.path.join(d, "app.elf")
            with open(os.path.join(FIXTURES, "d5_O2.elf"), "rb") as f, open(elf, "wb") as g:
                g.write(f.read())

            def pick():
                with contextlib.redirect_stdout(io.StringIO()):
                    return os.path.basename(gdbs.prefer_hex(elf))
            self.assertEqual(pick(), "app.elf")                      # 没有 hex
            hexfile = os.path.join(d, "app.hex")
            with open(hexfile, "w") as f:
                f.write(":00000001FF\n")
            self.assertEqual(pick(), "app.hex")                      # 同一次编译的 hex
            old = time.time() - 3600
            os.utime(hexfile, (old, old))
            self.assertEqual(pick(), "app.elf")                      # hex 比 elf 旧：不是这次编译的

    def test_not_elf_out(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "ti.out")
            with open(p, "wb") as f:
                f.write(b"\xc2\x00COFF")
            rc, out = run("gdbs.py", "image", p)
            self.assertEqual(rc, 1)
            self.assertIn("不是 ELF 文件", out)


@unittest.skipUnless(os.environ.get("MCU_DEBUG_SAMPLES"), "没设 MCU_DEBUG_SAMPLES(真实工程的固件目录)")
class Samples(unittest.TestCase):
    """真实工程：.elf/.axf/.out 的解析结果和同一次编译生成的 .hex 逐字节一致"""

    def test_samples(self):
        n = 0
        for root in os.environ["MCU_DEBUG_SAMPLES"].split(os.pathsep):
            for path in glob.glob(os.path.join(root, "**", "*"), recursive=True):
                if not path.lower().endswith((".elf", ".axf", ".out")) or not mcu_common.is_elf(path):
                    continue
                hexfile = os.path.splitext(path)[0] + ".hex"
                if not os.path.isfile(hexfile) or abs(os.path.getmtime(hexfile) - os.path.getmtime(path)) > 60:
                    continue
                n += 1
                with self.subTest(path):
                    with open(hexfile) as f:
                        self.assertEqual(seg_map(Elf(path).load_segments()), ihex_map(f.read()))
        self.assertGreater(n, 0, "目录里没有带同一次编译 .hex 的 ELF")


if __name__ == "__main__":
    unittest.main()
