"""FLM 烧录算法(flm.py、gdbs.py flm)：
- 解析 .FLM、组装记录：和管理后台(admin.html 的 JS，装了 node 时直接跑它对比)逐字节一致
- .pdsc：继承、新老写法的 RAM/Flash、按型号和默认算法选择、型号的 Flash 大小(只用于检查，记录不截短)
- pack 来源：.pack、已安装的目录、.pdsc、单个 .FLM、URL(只按范围下载用到的部分，跟随重定向)
- 查找：本地 pack 目录、在线索引的匹配规则
- gdbs.py flm(假调试器)：上传并绑定、只读检查不过不上传、内置驱动不覆盖、相同算法不重复上传、目标未连接"""
import http.server
import io
import json
import os
import shutil
import struct
import subprocess
import tempfile
import threading
import unittest
import zipfile
import zlib

from support import FIXTURES, FakeGdb, run, script_env

import flm

FLM = os.path.join(FIXTURES, "flm", "test.FLM")
ADMIN = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))),
                     "main", "web", "admin.html")

PDSC = r"""<?xml version="1.0" encoding="UTF-8"?>
<package schemaVersion="1.7.7" xmlns:xs="http://www.w3.org/2001/XMLSchema-instance">
  <vendor>Test</vendor>
  <name>TEST_DFP</name>
  <releases><release version="1.2.3">test</release></releases>
  <devices>
    <family Dfamily="TEST Series" Dvendor="Test:1">
      <subFamily DsubFamily="TESTX07">
        <memory id="IRAM1" start="0x20000000" size="0x4000" init="0" default="1"/>
        <device Dname="STM32X072RB">
          <memory id="IROM1" start="0x08000000" size="0x10000" startup="1" default="1"/>
          <algorithm name="CMSIS\Flash\test.FLM" start="0x08000000" size="0x20000" default="1"/>
          <algorithm name="CMSIS/Flash/opt.FLM" start="0x1FFFF800" size="0x10" default="0"/>
          <algorithm name="CMSIS/Flash/test.FLM" style="IAR" start="0x08000000" size="0x20000"/>
        </device>
        <device Dname="STM32X072RBT6">
          <memory id="IROM1" start="0x08000000" size="0x10000" startup="1" default="1"/>
          <algorithm name="CMSIS/Flash/test.FLM" start="0x08000000" size="0x20000" default="1"/>
          <algorithm name="CMSIS/Flash/opt.FLM" start="0x1FFFF800" size="0x10" default="0"/>
        </device>
        <device Dname="STM32X072R8">
          <memory id="IROM1" start="0x08000000" size="0x8000" startup="1" default="1"/>
          <algorithm name="CMSIS/Flash/test.FLM" start="0x08000000" size="0x20000" default="1"/>
        </device>
      </subFamily>
      <device Dname="STM32X103C8">
        <memory name="SRAM" access="rwx" start="0x20000000" size="0x5000" default="1"/>
        <memory name="Flash" access="rx" start="0x08000000" size="0x10000" default="1" startup="1"/>
        <algorithm name="CMSIS/Flash/test.FLM" start="0x08000000" size="0x20000" default="1" RAMstart="0x20001000" RAMsize="0x1000"/>
        <variant Dvariant="STM32X103C8-SAME"/>
        <variant Dvariant="STM32X103CB">
          <memory name="Flash" access="rx" start="0x08000000" size="0x20000" default="1" startup="1"/>
        </variant>
      </device>
      <device Dname="NOFILE1">
        <algorithm name="Flash/missing.FLM" start="0x0" size="0x1000" default="1"/>
      </device>
    </family>
  </devices>
</package>
"""

# 当前芯片：Cortex-M0+，ROM 表 ST，DEV_ID 0x448
CHIP = {"cpuid": 0x410CC600, "rom_id": 0x00200448, "addr": 0x40015800, "mask": 0xFFF, "value": 0x448}


def read_flm():
    with open(FLM, "rb") as f:
        return f.read()


def make_pack(path, extra=None):
    """测试 pack：.pdsc + CMSIS/Flash/test.FLM + opt.FLM(同一个文件)；extra 放在最前面(占地方的大文件)"""
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        if extra:
            z.writestr(zipfile.ZipInfo("Docs/big.bin"), extra, compress_type=zipfile.ZIP_STORED)
        z.writestr("Test.TEST_DFP.pdsc", PDSC)
        z.writestr("CMSIS/Flash/test.FLM", read_flm())
        z.writestr("CMSIS/Flash/OPT.FLM", read_flm())


def decode_record(rec):
    """调试器那边对记录的理解(和 FlmStore 一样的布局)"""
    v = struct.unpack_from("<20I", rec, 136)
    cstr = lambda o: rec[o:o + 64].split(b"\0")[0].decode("utf-8")
    return {"name": cstr(8), "device": cstr(72), "ram_start": v[0], "ram_size": v[1], "flash_start": v[5],
            "flash_size": v[6], "page_size": v[7], "image_size": v[11], "sector_count": v[18], "rule_count": v[19]}


class Parse(unittest.TestCase):
    def test_fields(self):
        f = flm.parse_flm(read_flm())
        self.assertEqual((f["device"], f["start"], f["size"], f["page"], f["empty"], f["to_prog"], f["to_erase"]),
                         ("Test 128KB Flash", 0x08000000, 0x20000, 1024, 0xFF, 100, 500))
        self.assertEqual(f["sectors"], [(0x4000, 0), (0x10000, 0x10000)])
        self.assertEqual(flm.describe_sectors(f), "16 KB x 4, 64 KB")
        self.assertEqual(f["erase_chip"], flm.NO_ENTRY)  # 测试算法没有 EraseChip
        self.assertTrue(f["init"] < f["static_base"] <= len(f["image"]))
        self.assertEqual(f["required"], flm.required_ram(len(f["image"]), 1024))

    def test_rejects(self):
        data = read_flm()
        for bad, msg in ((b"not an elf" * 10, "不是 ELF"), (data[:4] + b"\x02" + data[5:], "32 位 ARM"),
                         (data.replace(b"PrgCode", b"Prgcode"), "PrgCode"),
                         (data.replace(b"FlashDevice", b"FlashDevicf"), "FlashDevice")):
            with self.subTest(msg), self.assertRaises(flm.FlmError) as cm:
                flm.parse_flm(bad)
            self.assertIn(msg, str(cm.exception))

    def test_record(self):
        f = flm.parse_flm(read_flm())
        rec = flm.build_record(f, "名" * 30, 0x20000000, 0x1000, [(1, 2, 3, 4, 5)])
        d = decode_record(rec)
        self.assertEqual(d["name"], "名" * 21)  # 63 字节以内，不截断汉字
        self.assertEqual((d["flash_start"], d["sector_count"], d["rule_count"]), (0x08000000, 2, 1))
        self.assertEqual(len(rec), 256 + 20 + 2 * 8 + len(f["image"]))

    @unittest.skipUnless(shutil.which("node"), "没装 node")
    def test_same_as_admin_page(self):
        """把 admin.html 里解析和组装的 JS 拿出来用 node 跑，和 Python 的结果逐字节比"""
        with open(ADMIN, encoding="utf-8") as fp:
            src = fp.read()
        js = src[src.index("const FLM_HEADER"):src.index('// e.g. "16 KB x 4')]
        js += src[src.index("const CRC_TABLE"):src.index("// The verify request")]
        js += """
const buf = require('fs').readFileSync(process.argv[2]);
const f = parseFlm(buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.length));
const rec = buildFlmRecord(f, { name:'测试 STM32X072RB', ram_start:0x20000000, ram_size:0xC00,
  rules:[{ cpuid:0x410CC600, rom_id:0x200448, addr:0x40015800, mask:0xFFF, value:0x448 }] });
process.stdout.write(Buffer.from(rec).toString('hex') + ' ' + algoCrc(rec));
"""
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "x.js")
            with open(path, "w", encoding="utf-8") as fp:
                fp.write(js)
            out = subprocess.run(["node", path, FLM], capture_output=True, check=True).stdout.decode()
        f = flm.parse_flm(read_flm())
        rec = flm.build_record(f, "测试 STM32X072RB", 0x20000000, 0xC00, [(0x410CC600, 0x200448, 0x40015800, 0xFFF, 0x448)])
        hex_rec, crc = out.split()
        self.assertEqual(rec.hex(), hex_rec)
        # 有没有规则、叫什么名字都不影响 algo_crc
        self.assertEqual(int(crc), flm.algo_crc(rec))
        self.assertEqual(int(crc), flm.algo_crc(flm.build_record(f, "x", 0x20000000, 0xC00)))


class Pdsc(unittest.TestCase):
    def setUp(self):
        self.devs = {d["name"]: d for d in flm.parse_pdsc(PDSC)}

    def test_devices(self):
        self.assertEqual(sorted(self.devs), ["NOFILE1", "STM32X072R8", "STM32X072RB", "STM32X072RBT6",
                                             "STM32X103C8", "STM32X103CB"])  # 没有自己内容的 variant 不单列
        rb = self.devs["STM32X072RB"]
        self.assertEqual([a["path"] for a in rb["algorithms"]], ["CMSIS/Flash/test.FLM", "CMSIS/Flash/opt.FLM"])
        self.assertEqual((rb["ram"]["start"], rb["ram"]["size"]), (0x20000000, 0x4000))  # 从 subFamily 继承的 IRAM1
        cb = self.devs["STM32X103CB"]
        self.assertEqual(cb["algorithms"][0]["ram_start"], 0x20001000)  # 从 device 继承
        self.assertEqual([(m["start"], m["size"]) for m in cb["roms"]], [(0x08000000, 0x20000)])  # variant 替换了 Flash
        self.assertEqual((cb["ram"]["start"], cb["ram"]["size"]), (0x20000000, 0x5000))  # 新写法：access 没有 p

    def test_exact_and_prefix(self):
        devs = flm.parse_pdsc(PDSC)
        self.assertEqual(flm.select_device(devs, "stm32x072r8")[0]["name"], "STM32X072R8")
        self.assertEqual(flm.select_device(devs, "STM32X072RB")[0]["name"], "STM32X072RB")  # 完全一致优先
        dev, why = flm.select_device(devs, "STM32X072RB")
        self.assertEqual(why, "")

    def test_same_layout_takes_first(self):
        devs = [d for d in flm.parse_pdsc(PDSC) if d["name"] != "STM32X072RB"]
        dev, why = flm.select_device(devs, "STM32X072RBT")
        self.assertEqual(dev["name"], "STM32X072RBT6")
        devs = flm.parse_pdsc(PDSC.replace('Dname="STM32X072RB"', 'Dname="STM32X072RBT7"'))
        dev, why = flm.select_device(devs, "STM32X072RBT")  # T6、T7 的算法、RAM、Flash 都一样
        self.assertEqual(dev["name"], "STM32X072RBT6")
        self.assertIn("一样", why)

    def test_ambiguous_and_missing(self):
        devs = flm.parse_pdsc(PDSC)
        with self.assertRaises(flm.FlmError) as cm:
            flm.select_device(devs, "STM32X072R")  # R8 的 Flash 只有一半：不能随便取一个
        self.assertIn("STM32X072R8", str(cm.exception))
        with self.assertRaises(flm.FlmError) as cm:
            flm.select_device(devs, "STM32X072ZZ")
        self.assertIn("相近的型号", str(cm.exception))
        with self.assertRaises(flm.FlmError):
            flm.select_device(devs, None)

    def test_select_algorithm(self):
        algs = self.devs["STM32X072RB"]["algorithms"]
        self.assertEqual(flm.select_algorithm(algs, None)["path"], "CMSIS/Flash/test.FLM")  # 默认的
        self.assertEqual(flm.select_algorithm(algs, "OPT")["path"], "CMSIS/Flash/opt.FLM")
        no_default = [dict(a, default=False) for a in reversed(algs)]
        self.assertEqual(flm.select_algorithm(no_default, None)["start"], 0x08000000)  # 起始地址最低的
        with self.assertRaises(flm.FlmError):
            flm.select_algorithm(algs, ".FLM")

    def test_chip_flash_size(self):
        for name, size in (("STM32X072RB", 0x10000), ("STM32X072R8", 0x8000), ("STM32X103CB", 0x20000)):
            with self.subTest(name):
                dev = self.devs[name]
                f = flm.parse_flm(read_flm())
                self.assertEqual(flm.chip_flash_size(f, flm.select_algorithm(dev["algorithms"], None), dev), size)
                self.assertEqual(f["size"], 0x20000)  # 算法本身不动
        f = flm.parse_flm(read_flm())
        alg = {"start": 0x08000000, "size": 0x8000}
        self.assertEqual(flm.chip_flash_size(f, alg, {"roms": []}), 0x8000)  # 没有 ROM 区：算法在这个型号上的范围
        self.assertIsNone(flm.chip_flash_size(f, None, None))

    def test_default_ram(self):
        f = flm.parse_flm(read_flm())
        fit = flm.align(f["required"] + 1024, 1024)
        dev = self.devs["STM32X072RB"]
        self.assertEqual(flm.default_ram(f, dev, dev["algorithms"][0]), (0x20000000, fit))
        dev = self.devs["STM32X103C8"]
        self.assertEqual(flm.default_ram(f, dev, dev["algorithms"][0]), (0x20001000, 0x1000))  # 算法自己的
        self.assertEqual(flm.default_ram(f, None, None), (0x20000000, fit))


class RangeHandler(http.server.BaseHTTPRequestHandler):
    """只支持 GET 和 Range 的静态文件服务；/redirect/<名字> 302 到 /<名字>"""
    root = None
    ranges = True

    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.path.startswith("/redirect/"):
            self.send_response(302)
            self.send_header("Location", self.path[len("/redirect"):])
            self.end_headers()
            return
        path = os.path.join(self.root, self.path.lstrip("/"))
        if not os.path.isfile(path):
            self.send_error(404)
            return
        with open(path, "rb") as f:
            data = f.read()
        rng = self.headers.get("Range")
        if rng and self.ranges:
            lo, hi = (int(x) for x in rng.split("=")[1].split("-"))
            hi = min(hi, len(data) - 1)
            self.send_response(206)
            self.send_header("Content-Range", "bytes %d-%d/%d" % (lo, hi, len(data)))
            body = data[lo:hi + 1]
        else:
            self.send_response(200)
            body = data
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Sources(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def check(self, pack):
        devs, note = pack.devices()
        self.assertEqual(note, "")
        self.assertNotIn("NOFILE1", [d["name"] for d in devs])  # pack 里没有它的算法文件
        dev, _ = flm.select_device(devs, "STM32X072RB")
        alg = flm.select_algorithm(dev["algorithms"], None)
        self.assertEqual(pack.read(alg["path"]), read_flm())
        self.assertEqual(pack.read("cmsis/flash/opt.flm"), read_flm())  # 大小写不同也能找到

    def test_zip_dir_pdsc_flm(self):
        path = os.path.join(self.tmp, "Test.TEST_DFP.1.2.3.pack")
        make_pack(path)
        self.check(flm.Pack(path))
        d = os.path.join(self.tmp, "Test", "TEST_DFP", "1.2.3")  # 已安装的 pack
        with zipfile.ZipFile(path) as z:
            z.extractall(d)
        self.check(flm.Pack(d))
        self.check(flm.Pack(os.path.join(d, "Test.TEST_DFP.pdsc")))
        single = flm.Pack(FLM)
        self.assertEqual(single.devices(), ([], ""))
        self.assertEqual(single.read(single.flms()[0]), read_flm())
        with self.assertRaises(flm.FlmError):
            flm.Pack(os.path.join(self.tmp, "nothing.pack"))

    def serve(self, ranges=True):
        handler = type("H", (RangeHandler,), {"root": self.tmp, "ranges": ranges})
        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        return "http://127.0.0.1:%d" % srv.server_address[1]

    def test_url_downloads_only_what_is_needed(self):
        big = os.urandom(3 << 20)
        make_pack(os.path.join(self.tmp, "t.pack"), extra=big)
        base = self.serve()
        pack = flm.Pack(base + "/redirect/t.pack")
        self.assertTrue(pack.http.url.endswith("/t.pack"))  # 跟随了重定向
        self.check(pack)
        self.assertLess(pack.http.downloaded, 1 << 20)
        self.assertGreater(pack.http.size, 3 << 20)

    def test_url_without_ranges(self):
        make_pack(os.path.join(self.tmp, "t.pack"))
        shutil.copy(FLM, os.path.join(self.tmp, "a.FLM"))
        base = self.serve(ranges=False)
        pack = flm.Pack(base + "/t.pack")
        self.assertIsNone(pack.http)  # 整个下载
        self.check(pack)
        self.assertEqual(flm.Pack(base + "/a.FLM").flm_data, read_flm())
        with self.assertRaises(flm.FlmError):
            flm.Pack(base + "/missing.pack")


class Find(unittest.TestCase):
    def test_local(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "dl", "Test.TEST_DFP.1.2.3.pack")
            os.makedirs(os.path.dirname(path))
            make_pack(path)
            with zipfile.ZipFile(path) as z:
                z.extractall(os.path.join(tmp, "packs", "Test", "TEST_DFP", "1.2.3"))
            shutil.copy(FLM, os.path.join(tmp, "dl", "STM32X072_test.FLM"))
            got = flm.find_local("stm32x072", [tmp])
            kinds = sorted(r["kind"] for r in got)
            self.assertEqual(kinds, [".FLM", ".pack", "pack 目录"])
            for r in got:
                if r["kind"] != ".FLM":
                    self.assertEqual(r["pack"], "Test.TEST_DFP 1.2.3")
                    self.assertEqual(r["devices"], ["STM32X072R8", "STM32X072RB", "STM32X072RBT6"])
            self.assertEqual(flm.find_local("STM32Y", [tmp]), [])

    def test_online_match(self):
        index = [{"vendor": v, "name": n, "version": "1", "url": n, "deprecated": dep} for v, n, dep in (
            ("Keil", "STM32F407G-DISC1_BSP", False), ("Keil", "STM32F4xx_DFP", False), ("Keil", "STM32F0xx_DFP", False),
            ("Cmsemicon", "BAT32A233", False), ("NordicSemiconductor", "nRF_DeviceFamilyPack", False),
            ("Microchip", "SAMD21_DFP", False), ("Keil", "SAMD21_DFP", True))]
        names = lambda k: [p["name"] for p in flm.find_online(k, index)]
        self.assertEqual(names("STM32F407VG"), ["STM32F4xx_DFP"])      # DFP 优先于名字更像的 BSP
        self.assertEqual(names("nRF52840"), ["nRF_DeviceFamilyPack"])
        self.assertEqual(names("ATSAMD21G18A"), ["SAMD21_DFP"])         # 去掉 AT，不要弃用的
        self.assertEqual(names("AT32F403A"), [])                         # 不能从 BAT32 中间匹配

    def test_load_index(self):
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, "index.pidx"), "w") as f:
                f.write('<index><pindex><pdsc url="https://x.test/p" vendor="V" name="N_DFP" version="1.0"/>'
                        '<pdsc url="https://x.test/q/" vendor="V" name="Old" version="2" deprecated="2020-01-01"/>'
                        '</pindex></index>')
            handler = type("H", (RangeHandler,), {"root": tmp})
            srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            old = os.environ.get("GDBS_PACK_INDEX")
            os.environ["GDBS_PACK_INDEX"] = "http://127.0.0.1:%d/index.pidx" % srv.server_address[1]
            try:
                got = flm.load_index(os.path.join(tmp, "cache"))
                srv.shutdown()
                srv.server_close()
                self.assertEqual(flm.load_index(os.path.join(tmp, "cache")), got)  # 第二次用缓存
            finally:
                if old is None:
                    del os.environ["GDBS_PACK_INDEX"]
                else:
                    os.environ["GDBS_PACK_INDEX"] = old
        self.assertEqual([(p["url"], p["deprecated"]) for p in got],
                         [("https://x.test/p/V.N_DFP.1.0.pack", False), ("https://x.test/q/V.Old.2.pack", True)])

    def test_chip_text(self):
        self.assertEqual(flm.chip_text(CHIP), "Cortex-M0+，ROM 表 ST 0x448，ID 寄存器 [0x40015800] = 0x448")
        self.assertIn("STM32F07x", flm.chip_hint(CHIP))
        self.assertEqual(flm.chip_hint(dict(CHIP, addr=0x10000100)), "")


class FakeDevice:
    """调试器的 HTTP 接口里和 FLM 有关的部分：/api/flm(GET/POST/DELETE)、/api/flm/bind、/api/status"""

    def __init__(self, chip=CHIP, builtin=""):
        self.chip, self.builtin = chip, builtin
        self.items, self.uploads, self.capacity = [], [], 32
        self.with_crc = True  # 列表带 image_crc(旧固件不带)
        self.with_algo_crc = True  # 列表带 algo_crc(旧固件不带)
        dev = self

        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def reply(self, obj, code=200):
                body = json.dumps(obj).encode()
                self.send_response(code)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def body(self):
                return self.rfile.read(int(self.headers.get("Content-Length", 0)))

            def do_GET(self):
                self.reply(dev.flm_json() if self.path == "/api/flm" else {"target": dev.target()})

            def do_POST(self):
                if self.path.startswith("/api/flm/bind"):
                    moved = dev.bind(json.loads(self.body())["id"])
                    return self.reply({"success": True, "moved_from": moved})
                if self.headers.get("Content-Type") != "application/octet-stream":
                    return self.reply({"error": "Content-Type"}, 400)
                rec = self.body()
                dev.uploads.append(rec)
                item = dict(decode_record(rec), id=len(dev.items) + 10, rules=[], sectors="?", required_ram=0)
                item["image_crc"] = zlib.crc32(rec[len(rec) - item["image_size"]:])
                item["algo_crc"] = flm.algo_crc(rec)
                dev.items.append(item)
                bound = self.path.endswith("?bind=1") and dev.chip is not None
                moved = dev.bind(item["id"]) if bound else []
                self.reply({"success": True, "id": item["id"], "bound": bound, "bind_error": "", "moved_from": moved})

            def do_DELETE(self):
                fid = json.loads(self.body())["id"]
                dev.items = [x for x in dev.items if x["id"] != fid]
                self.reply({"success": True})

        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def bind(self, fid):
        moved = []
        for x in self.items:
            if self.chip in x["rules"]:
                x["rules"].remove(self.chip)
                moved.append(x["name"])
        next(x for x in self.items if x["id"] == fid)["rules"].append(self.chip)
        return moved

    def active(self):
        return next((x["id"] for x in self.items if self.chip and self.chip in x["rules"]), -1)

    def flm_json(self):
        hidden = ({"image_crc", "algo_crc"} if not self.with_crc else set()) | (
            {"algo_crc"} if not self.with_algo_crc else set())
        items = [{k: v for k, v in x.items() if k not in hidden} for x in self.items]
        return {"available": True, "capacity": self.capacity, "max_size": 65520, "max_rules": 16, "forced": -1,
                "default": -1, "active": self.active(), "chip": self.chip, "items": items}

    def target(self):
        if not self.chip:
            return {"attached": False, "error": "SWD 无响应"}
        fid = self.active()
        item = next((x for x in self.items if x["id"] == fid), None)
        flash = item["name"] + " (FLM)" if item else self.builtin
        return {"attached": True, "flash": flash, "flm_id": fid, "flash_start": 0x08000000,
                "flash_size": item["flash_size"] if item else 0x20000}

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


class Cli(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.pack = os.path.join(self.tmp, "Test.TEST_DFP.1.2.3.pack")
        make_pack(self.pack)
        self.gdb = FakeGdb()
        self.gdb.unmapped = [(0x08010000, 0x08100000), (0x20004000, 0x20100000)]  # 64 KB Flash、16 KB RAM
        self.dev = None

    def tearDown(self):
        self.gdb.close()
        if self.dev:
            self.dev.close()
        shutil.rmtree(self.tmp)

    def gdbs(self, *args):
        env = script_env(GDBS_HTTP_PORT=self.dev.port if self.dev else 1, GDBS_GDB_PORT=self.gdb.port)
        return run("gdbs.py", "--host", "127.0.0.1", "flm", *args, env=env)

    def test_add_and_bind(self):
        self.dev = FakeDevice()
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 0, out)
        self.assertIn("FLM OK #10 Test 128KB Flash，已绑定当前芯片", out)
        self.assertIn("这个型号的 Flash：64 KB(比算法小", out)
        self.assertIn("只读检查：Flash 0x08000000-0x0800FFFF", out)  # 查的是这个型号的 64 KB
        self.assertEqual(self.gdb.log, ["WATCH"])  # 只读检查不停核
        rec = decode_record(self.dev.uploads[0])
        self.assertEqual((rec["name"], rec["flash_start"], rec["flash_size"], rec["ram_start"]),
                         ("Test 128KB Flash", 0x08000000, 0x20000, 0x20000000))  # 不截短
        f = flm.parse_flm(read_flm())
        self.assertEqual(self.dev.uploads[0], flm.build_record(f, "Test 128KB Flash", 0x20000000, rec["ram_size"]))
        rc, out = self.gdbs("list")
        self.assertEqual(rc, 0, out)
        self.assertIn("DEV_ID 对应 STM32F07x", out)
        self.assertIn("#10 Test 128KB Flash  [当前使用]", out)
        self.assertIn("[当前芯片] Cortex-M0+", out)
        # 再来一次、换个容量更小的型号：记录一样，不重复上传
        for device in ("STM32X072RB", "STM32X072R8"):
            rc, out = self.gdbs("add", self.pack, "--device", device)
            self.assertEqual(rc, 0, out)
            self.assertIn("已有相同的算法 #10", out)
        self.assertEqual(len(self.dev.uploads), 1)

    def test_same_algorithm_by_code(self):
        self.dev = FakeDevice()
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 0, out)
        # 在管理后台改了名：还是同一个算法(按代码的 CRC 认)，不重复上传，名称不动
        self.dev.items[0]["name"] = "改过的名字"
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 0, out)
        self.assertIn("已有相同的算法 #10 改过的名字(代码一样，名称不同)", out)
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB", "--name", "又一个名字")
        self.assertEqual(rc, 0, out)
        self.assertIn("已有相同的算法 #10 改过的名字", out)
        self.assertEqual(len(self.dev.uploads), 1)
        self.assertEqual(self.dev.items[0]["name"], "改过的名字")
        # RAM 不一样：另一份记录
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB", "--ram", "0x20000000", "0x2000")
        self.assertEqual(rc, 0, out)
        self.assertEqual(len(self.dev.uploads), 2)
        # 大小、名称都一样但代码、扇区表或超时不同(算法的另一个版本)：要上传
        self.dev.items = self.dev.items[:1]
        self.dev.items[0].update(name="Test 128KB Flash", algo_crc=self.dev.items[0]["algo_crc"] ^ 1)
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 0, out)
        self.assertNotIn("已有相同的算法", out)
        self.assertEqual(len(self.dev.uploads), 3)

    def test_same_algorithm_without_algo_crc(self):
        # 不报 algo_crc 的固件：按代码 CRC 和主要参数认
        self.dev = FakeDevice()
        self.dev.with_algo_crc = False
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 0, out)
        self.dev.items[0]["name"] = "改过的名字"
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertIn("已有相同的算法 #10 改过的名字", out)
        self.assertEqual(len(self.dev.uploads), 1)
        self.dev.items[0]["image_crc"] ^= 1  # 代码不同：要上传
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertNotIn("已有相同的算法", out)
        self.assertEqual(len(self.dev.uploads), 2)

    def test_same_algorithm_old_firmware(self):
        # 旧固件不报 image_crc：只能连名称一起比
        self.dev = FakeDevice()
        self.dev.with_crc = False
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 0, out)
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertIn("已有相同的算法 #10", out)
        self.dev.items[0]["name"] = "改过的名字"
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 0, out)
        self.assertNotIn("已有相同的算法", out)
        self.assertEqual(len(self.dev.uploads), 2)

    def test_check_fails_without_upload(self):
        self.dev = FakeDevice()
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB", "--ram", "0x20003800", "0x1000")
        self.assertEqual(rc, 1, out)
        self.assertIn("RAM 末尾 0x200047FC", out)
        self.assertEqual(self.dev.uploads, [])
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X103CB")  # 型号选大了：芯片只有 64 KB
        self.assertEqual(rc, 1, out)
        self.assertIn("Flash 末尾 0x0801FFFC", out)
        self.assertEqual(self.dev.uploads, [])
        rc, out = self.gdbs("add", FLM)  # 单个 FLM 不知道芯片多大：只查起始地址
        self.assertEqual(rc, 0, out)
        self.assertIn("只查起始地址", out)
        self.assertIn("FLM OK #10 Test 128KB Flash", out)

    def test_builtin_driver_kept(self):
        self.dev = FakeDevice(builtin="STM32F07x")
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 1, out)
        self.assertIn("内置驱动 STM32F07x", out)
        self.assertEqual(self.dev.uploads, [])
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB", "--force")
        self.assertEqual(rc, 0, out)
        self.assertIn("Test 128KB Flash (FLM)", out)

    def test_not_attached(self):
        self.dev = FakeDevice(chip=None)
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB")
        self.assertEqual(rc, 2, out)
        rc, out = self.gdbs("add", self.pack, "--device", "STM32X072RB", "--no-bind", "--no-check")
        self.assertEqual(rc, 0, out)
        self.assertIn("(没有绑定)", out)

    def test_bind_moves_chip(self):
        self.dev = FakeDevice()
        self.assertEqual(self.gdbs("add", self.pack, "--device", "STM32X072RB")[0], 0)
        self.assertEqual(self.gdbs("add", self.pack, "--device", "STM32X103C8", "--name", "B")[0], 0)  # RAM 不同
        rc, out = self.gdbs("bind", "10")
        self.assertEqual(rc, 0, out)
        self.assertIn("原来绑定在 B", out)
        rc, out = self.gdbs("remove", "11")
        self.assertEqual(rc, 0, out)
        self.assertEqual([x["id"] for x in self.dev.items], [10])

    def test_dry_run_needs_no_device(self):
        rc, out = run("gdbs.py", "flm", "add", self.pack, "--device", "STM32X103CB", "--dry-run", env=script_env())
        self.assertEqual(rc, 0, out)
        self.assertIn("Flash：0x08000000 起 128 KB(算法的完整范围)", out)
        self.assertIn("这个型号的 Flash：128 KB\n", out)
        self.assertIn("RAM：0x20001000+0x1000(.pdsc 里这个算法的", out)
        self.assertIn("DRY RUN", out)
        rc, out = run("gdbs.py", "flm", "add", self.pack, "--device", "STM32X072R", "--dry-run", env=script_env())
        self.assertEqual(rc, 1, out)
        self.assertIn("要写得更具体", out)

    def test_usb_refused(self):
        rc, out = run("gdbs.py", "--usb", "flm", env=script_env())
        self.assertEqual(rc, 1, out)
        self.assertIn("只用于网络方式", out)


if __name__ == "__main__":
    unittest.main()
