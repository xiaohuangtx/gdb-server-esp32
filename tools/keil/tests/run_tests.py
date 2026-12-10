#!/usr/bin/env python3
"""Offline tests of the Keil driver.

1. tests/session_test.cc, built natively: the protocol layer against the fake
   GDB server (also checks the server's view: sectors erased, detached at the end).
   tests/upload_test.cc, built natively: "Upload algorithm" (the .FLM port
   against flm.py, the project file, the upload against the fake admin API).
2. tests/uv_host.cc under Wine: GdbEsp32.dll (x64 and x86) driven as µVision
   drives it. Needs MinGW-w64 and Wine (WINE=<path>, wine64/wine on the PATH,
   or Whisky's); skipped without them.
3. tests/test_install.py: install.ps1 on a fake Keil folder (needs PowerShell).

    python3 tools/keil/tests/run_tests.py
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

from fake_gdb_server import FLASH, SECTOR, FakeGdbServer  # noqa: E402
from fake_admin import FakeAdmin  # noqa: E402
from fake_mdns import FakeMdns  # noqa: E402
from fake_rtt import FakeRtt  # noqa: E402
import test_install  # noqa: E402

FLM_FIXTURE = os.path.join(ROOT, "..", "skill", "tests", "fixtures", "flm", "test.FLM")
UPLOAD_SOURCES = ["tests/upload_test.cc", "src/flm.cc", "src/flm_upload.cc", "src/http_client.cc", "src/json.cc",
                  "src/keil_project.cc", "src/tcp_socket.cc", "src/mdns.cc", "src/i18n.cc"]
SOURCES = ["tests/session_test.cc", "src/debug_session.cc", "src/gdb_client.cc", "src/tcp_socket.cc",
           "src/mdns.cc", "src/driver_config.cc", "src/i18n.cc", "src/rtt_printf.cc"]
WHISKY_WINE = os.path.expanduser(
    "~/Library/Application Support/com.isaacmarovitz.Whisky/Libraries/Wine/bin/wine64")
# Arch: MinGW prefix
ARCHES = {"x64": "x86_64-w64-mingw32", "x86": "i686-w64-mingw32"}


def native_compiler():
    return [os.environ.get("CXX", "c++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-parameter", "-pthread", "-fsanitize=address,undefined", "-Isrc"]


# The ANSI code page each language needs in µVision (i18n.cc: a text that does
# not fit puts all of the driver's messages in English)
CODE_PAGES = {"kChinese": "gbk"}


def code_page_tests():
    print("== texts fit their code pages", flush=True)
    source = open(os.path.join(ROOT, "src", "i18n.cc"), encoding="utf-8").read()
    ok = True
    for table, encoding in CODE_PAGES.items():
        start = source.index("const Entry %s[] = {" % table)
        body = source[start:source.index("\n};", start)]
        for entry in re.finditer(r'\{(k\w+),\s*((?:"(?:[^"\\]|\\.)*"\s*)+)\}', body):
            text = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', entry.group(2)))
            try:
                text.encode(encoding)
            except UnicodeEncodeError as e:
                print("%s %s: %r is not in %s" % (table, entry.group(1), text[e.start:e.end], encoding))
                ok = False
    return ok


def native_tests(tmp):
    print("== protocol layer (native)", flush=True)
    exe = os.path.join(tmp, "session_test")
    subprocess.run(native_compiler() + ["-o", exe] + SOURCES, cwd=ROOT, check=True)
    server = FakeGdbServer()
    no_target = FakeGdbServer()
    no_target.no_target = True
    responder = FakeMdns()
    rtt = FakeRtt(close_after=0.2)
    odd_flash = FakeGdbServer(flash_size=0xFE00)  # Not whole sectors
    ok = subprocess.run([exe, str(server.port), str(no_target.port), str(responder.port), str(rtt.port),
                         str(odd_flash.port)], timeout=120).returncode == 0
    if odd_flash.erased != [(FLASH + 0xFC00, 0x200)]:
        print("odd flash: unexpected erase ranges: %s" % [(hex(a), hex(n)) for a, n in odd_flash.erased])
        ok = False
    odd_flash.close()
    responder.close()
    rtt.close()

    # Sector erase: only the sectors the image touches (0x200..0xDB8 and 0xFF00..)
    expected = [(FLASH, 4 * SECTOR), (FLASH + 0xFC00, SECTOR)]
    if server.erased[:2] != expected:
        print("unexpected erase ranges: %s (wanted %s first)" % (
            [(hex(a), hex(n)) for a, n in server.erased], [(hex(a), hex(n)) for a, n in expected]))
        ok = False
    if not server.detached:
        print("the session did not detach at Close")
        ok = False
    server.close()
    no_target.close()
    return upload_tests(tmp) and ok


def upload_tests(tmp):
    print("== upload algorithm (native)", flush=True)
    exe = os.path.join(tmp, "upload_test")
    subprocess.run(native_compiler() + ["-o", exe] + UPLOAD_SOURCES, cwd=ROOT, check=True)
    # The record flm.py builds (as the admin page does), for the C++ port to match
    sys.path.insert(0, os.path.join(ROOT, "..", "skill", "scripts"))
    import flm
    with open(FLM_FIXTURE, "rb") as fp:
        record = flm.build_record(flm.parse_flm(fp.read()), "测试 STM32X072RB", 0x20000000, 0xC00)
    expected = os.path.join(tmp, "expected.rec")
    with open(expected, "wb") as fp:
        fp.write(record)
    admin = FakeAdmin()
    ok = subprocess.run([exe, FLM_FIXTURE, expected, str(admin.port)], timeout=120).returncode == 0
    admin.close()
    return ok


def find_wine():
    for candidate in (os.environ.get("WINE"), shutil.which("wine64"), shutil.which("wine"), WHISKY_WINE):
        if candidate and os.path.exists(candidate):
            return candidate
    return None


PROJECT = """<?xml version="1.0" encoding="UTF-8" standalone="no" ?>
<Project>
  <Targets>
    <Target>
      <TargetName>Target 1</TargetName>
      <TargetOption><TargetCommonOption>
          <Device>TESTCHIP128</Device>
          <Vendor>Test</Vendor>
          <PackID>Keil.TestChip_DFP.1.2.0</PackID>
          <Cpu>IRAM(0x20000000,0x00008000) IROM(0x08000000,0x00020000) CPUTYPE("Cortex-M4")</Cpu>
          <FlashDriverDll>UL2CM3(-S0 -C0 -P0 -FD20000000 -FC1000 -FN1 -FF0test -FS08000000 -FL020000 -FP0($$Device:TESTCHIP128$Flash\\test.FLM))</FlashDriverDll>
      </TargetCommonOption></TargetOption>
    </Target>
  </Targets>
</Project>
"""


def windows_path(path):
    return "Z:" + path.replace("/", "\\")


def make_project(tmp):
    """-> (project file, pack root): a project whose device's pack (1.2.0, a newer 1.10.0 beside it) holds test.FLM"""
    root = os.path.join(tmp, "packs")
    for version in ("1.2.0", "1.10.0"):
        flash = os.path.join(root, "Keil", "TestChip_DFP", version, "Flash")
        os.makedirs(flash)
        shutil.copy(FLM_FIXTURE, os.path.join(flash, "test.FLM"))
    project = os.path.join(tmp, "blinky", "blinky.uvprojx")
    os.makedirs(os.path.dirname(project))
    with open(project, "w", encoding="utf-8") as fp:
        fp.write(PROJECT)
    return project, root


def driver_tests(tmp):
    wine = find_wine()
    if wine is None or shutil.which("x86_64-w64-mingw32-g++") is None:
        print("== driver DLL under Wine: SKIPPED (needs Wine and MinGW-w64)")
        return True
    subprocess.run(["./build.sh"], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
    env = dict(os.environ, WINEDEBUG="-all")
    env.setdefault("WINEPREFIX", os.path.join(tempfile.gettempdir(), "gdbesp32-keil-wineprefix"))
    project, pack_root = make_project(tmp)
    env["CMSIS_PACK_ROOT"] = windows_path(pack_root)
    ok = True
    for arch, prefix in ARCHES.items():
        print("== driver DLL under Wine (%s)" % arch, flush=True)
        host = os.path.join(tmp, "uv_host_%s.exe" % arch)
        subprocess.run([prefix + "-g++", "-std=c++17", "-O1", "-Wall", "-Wno-multichar", "-DWIN32_LEAN_AND_MEAN",
                        "-DNOMINMAX", "-isystem", "vendor/arm_agdi", "-isystem", "vendor/compat", "tests/uv_host.cc", "-static", "-o", host],
                       cwd=ROOT, check=True)
        dll = os.path.join(ROOT, "build", arch, "GdbEsp32.dll")
        server = FakeGdbServer()
        responder = FakeMdns()
        admin = FakeAdmin(password="s3cret")  # "Upload algorithm" stores the algorithm in it
        rtt = FakeRtt()  # Keeps sending
        rtt_closing = FakeRtt(close_after=0.2)
        env["GDBESP32_MDNS"] = "127.0.0.1:%d" % responder.port  # The dialog's Scan asks it
        result = subprocess.run([wine, host, dll, str(server.port), windows_path(project), str(admin.port),
                                 str(rtt.port), str(rtt_closing.port)],
                                env=env, timeout=300,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        lines = [line for line in result.stdout.splitlines() if not line.startswith("wineserver:")]
        print("\n".join(lines), flush=True)
        if result.returncode != 0 or not any(" checks, 0 failed" in line for line in lines):
            ok = False
        stored = [(x["name"], x["ram_start"], x["ram_size"]) for x in admin.items]
        if stored != [("Test 128KB Flash", 0x20000000, 0x1000)] or admin.bound != 0:
            print("the debugger holds %s, bound %d" % (stored, admin.bound))
            ok = False
        server.close()
        responder.close()
        admin.close()
        rtt.close()
        rtt_closing.close()
    return ok


def main():
    with tempfile.TemporaryDirectory() as tmp:
        ok = code_page_tests()
        ok = native_tests(tmp) and ok
        ok = driver_tests(tmp) and ok
    ok = test_install.run() and ok
    print("OK" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
