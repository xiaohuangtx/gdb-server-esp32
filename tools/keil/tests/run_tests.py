#!/usr/bin/env python3
"""Offline tests of the Keil driver.

1. tests/session_test.cc, built natively: the protocol layer against the fake
   GDB server (also checks the server's view: sectors erased, detached at the end).
2. tests/uv_host.cc under Wine: GdbEsp32.dll (x64 and x86) driven as µVision
   drives it. Needs MinGW-w64 and Wine (WINE=<path>, wine64/wine on the PATH,
   or Whisky's); skipped without them.
3. tests/test_install.py: install.ps1 on a fake Keil folder (needs PowerShell).

    python3 tools/keil/tests/run_tests.py
"""

import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

from fake_gdb_server import FLASH, SECTOR, FakeGdbServer  # noqa: E402
from fake_mdns import FakeMdns  # noqa: E402
import test_install  # noqa: E402

SOURCES = ["tests/session_test.cc", "src/debug_session.cc", "src/gdb_client.cc", "src/tcp_socket.cc",
           "src/mdns.cc", "src/driver_config.cc", "src/i18n.cc"]
WHISKY_WINE = os.path.expanduser(
    "~/Library/Application Support/com.isaacmarovitz.Whisky/Libraries/Wine/bin/wine64")
# Arch: MinGW prefix
ARCHES = {"x64": "x86_64-w64-mingw32", "x86": "i686-w64-mingw32"}


def native_tests(tmp):
    print("== protocol layer (native)", flush=True)
    exe = os.path.join(tmp, "session_test")
    cxx = os.environ.get("CXX", "c++")
    cmd = [cxx, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-pthread",
           "-fsanitize=address,undefined", "-Isrc", "-o", exe] + SOURCES
    subprocess.run(cmd, cwd=ROOT, check=True)
    server = FakeGdbServer()
    no_target = FakeGdbServer()
    no_target.no_target = True
    responder = FakeMdns()
    ok = subprocess.run([exe, str(server.port), str(no_target.port), str(responder.port)],
                        timeout=120).returncode == 0
    responder.close()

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
    return ok


def find_wine():
    for candidate in (os.environ.get("WINE"), shutil.which("wine64"), shutil.which("wine"), WHISKY_WINE):
        if candidate and os.path.exists(candidate):
            return candidate
    return None


def driver_tests(tmp):
    wine = find_wine()
    if wine is None or shutil.which("x86_64-w64-mingw32-g++") is None:
        print("== driver DLL under Wine: SKIPPED (needs Wine and MinGW-w64)")
        return True
    subprocess.run(["./build.sh"], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
    env = dict(os.environ, WINEDEBUG="-all")
    env.setdefault("WINEPREFIX", os.path.join(tempfile.gettempdir(), "gdbesp32-keil-wineprefix"))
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
        env["GDBESP32_MDNS"] = "127.0.0.1:%d" % responder.port  # The dialog's Scan asks it
        result = subprocess.run([wine, host, dll, str(server.port)], env=env, timeout=300,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        lines = [line for line in result.stdout.splitlines() if not line.startswith("wineserver:")]
        print("\n".join(lines), flush=True)
        if result.returncode != 0 or not any(" checks, 0 failed" in line for line in lines):
            ok = False
        server.close()
        responder.close()
    return ok


def main():
    with tempfile.TemporaryDirectory() as tmp:
        ok = native_tests(tmp)
        ok = driver_tests(tmp) and ok
    ok = test_install.run() and ok
    print("OK" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
