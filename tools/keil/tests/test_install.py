"""Tests of install.ps1 on a fake Keil folder (needs PowerShell: pwsh on the
PATH, or PWSH=<path>; skipped without it). Run by run_tests.py.

TOOLS.INI is as Keil writes it: CRLF, ANSI, a comment after each CPU's list
of debug drivers.
"""

import os
import shutil
import subprocess
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

ARMADS = """[UV2]
ORGANIZATION="Firma GmbH \xe4\xf6\xfc"
RTEPATH="C:\\Users\\user\\AppData\\Local\\Arm\\Packs"
[ARMADS]
PATH="C:\\Keil_v5\\ARM\\"
TOOLPREFIX=
CPUDLL0=SARM.DLL(TDRV0,TDRV1)\t# Tool Settings for ARM7, ARM9 Devices
CPUDLL1=SARMCM3.DLL(TDRV17,TDRV18,TDRV105)\t# Tool Settings for Cortex-M Devices
CPUDLL2=SARMV8M.DLL(TDRV29,TDRV106)\t# Tool Settings for ARMv8-M Devices
BOOK0=HLP\\RELEASE_NOTES.HTM("Release Notes",GEN)
TDRV0=BIN\\UL2ARM.DLL("ULINK2/ME ARM Debugger")
TDRV1=BIN\\ULP2ARM.DLL("ULINK Pro ARM Debugger")
TDRV17=BIN\\UL2CM3.DLL("ULINK2/ME Cortex Debugger")
TDRV18=BIN\\CMSIS_AGDI.dll("CMSIS-DAP Debugger")
TDRV29=BIN\\CMSIS_AGDI_V8M.DLL("CMSIS-DAP ARMv8-M Debugger")
TDRV105=BIN\\elaphureLink.dll("elaphureLink Debugger")
TDRV106=BIN\\elaphureLink.dll("elaphureLink ARMv8-M Debugger")
DELDRVPKG0=ULINKDriver.x64.msi
[C51]
CPUDLL0=S8051.DLL(TDRV1)\t# Tool Settings for 8051 Devices
"""

OURS = 'TDRV107=BIN\\GdbEsp32.dll("ESP32 GDB Server (Wi-Fi)")'


def encode(text):
    return text.replace("\n", "\r\n").encode("cp1252")


def find_pwsh():
    for candidate in (os.environ.get("PWSH"), shutil.which("pwsh")):
        if candidate and os.path.exists(candidate):
            return candidate
    return None


def run():
    """True when all passed (or skipped)"""
    pwsh = find_pwsh()
    if pwsh is None:
        print("== install.ps1: SKIPPED (needs PowerShell: pwsh or PWSH=<path>)")
        return True
    print("== install.ps1", flush=True)
    failures = []

    def check(cond, what):
        if not cond:
            failures.append(what)
            print("FAILED: " + what)

    with tempfile.TemporaryDirectory() as tmp:
        package = os.path.join(tmp, "package")
        keil = os.path.join(tmp, "Keil_v5")
        os.makedirs(os.path.join(package, "x64"))
        os.makedirs(os.path.join(package, "x86"))
        os.makedirs(os.path.join(keil, "ARM", "BIN"))
        shutil.copy(os.path.join(ROOT, "install.ps1"), package)
        for arch in ("x64", "x86"):
            with open(os.path.join(package, arch, "GdbEsp32.dll"), "wb") as f:
                f.write(arch.encode())
        ini = os.path.join(keil, "TOOLS.INI")
        dll = os.path.join(keil, "ARM", "BIN", "GdbEsp32.dll")

        def install(*args):
            result = subprocess.run([pwsh, "-NoProfile", "-File", os.path.join(package, "install.ps1"),
                                     "-KeilPath", keil] + list(args),
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
            if result.returncode != 0:
                print(result.stdout)
            return result.returncode

        def read():
            with open(ini, "rb") as f:
                return f.read()

        def write(text):
            with open(ini, "wb") as f:
                f.write(encode(text))

        clean = encode(ARMADS)
        expected = encode(ARMADS
                          .replace("TDRV105)\t", "TDRV105,TDRV107)\t")
                          .replace("TDRV106)\t", "TDRV106,TDRV107)\t")
                          .replace("TDRV106=BIN\\elaphureLink.dll(\"elaphureLink ARMv8-M Debugger\")\n",
                                   "TDRV106=BIN\\elaphureLink.dll(\"elaphureLink ARMv8-M Debugger\")\n" + OURS + "\n"))

        # Fresh install: our TDRV line, referenced in both Cortex-M lists (before the comment)
        write(ARMADS)
        check(install() == 0, "install")
        check(read() == expected, "install: TOOLS.INI as expected")
        check(os.path.exists(dll), "install: DLL copied")
        # Again: no duplicates
        check(install() == 0 and read() == expected, "reinstall leaves TOOLS.INI unchanged")
        # Uninstall: byte for byte as before
        check(install("-Uninstall") == 0, "uninstall")
        check(read() == clean, "uninstall restores TOOLS.INI byte for byte")
        check(not os.path.exists(dll), "uninstall removes the DLL")

        # Repair: our TDRV line without references (left by the first installer version)
        write(ARMADS.replace("DELDRVPKG0", OURS + "\nDELDRVPKG0"))
        check(install() == 0 and read() == expected, "install repairs a registration without references")

        # A CPU line without comment and with an empty list
        write(ARMADS.replace("SARMCM3.DLL(TDRV17,TDRV18,TDRV105)\t# Tool Settings for Cortex-M Devices",
                             "SARMCM3.DLL()"))
        check(install() == 0, "install with an empty list")
        check(b"SARMCM3.DLL(TDRV107)\r\n" in read(), "empty list gets our driver")
        check(install("-Uninstall") == 0 and b"SARMCM3.DLL()\r\n" in read(), "uninstall empties it again")

        # No Cortex-M entry: refused, nothing changed
        no_cm = ARMADS.replace("CPUDLL1=SARMCM3.DLL(TDRV17,TDRV18,TDRV105)\t# Tool Settings for Cortex-M Devices\n", "")
        no_cm = no_cm.replace("CPUDLL2=SARMV8M.DLL(TDRV29,TDRV106)\t# Tool Settings for ARMv8-M Devices\n", "")
        write(no_cm)
        check(install() != 0, "install without Cortex-M entries fails")
        check(read() == encode(no_cm), "a failed install leaves TOOLS.INI alone")

    print("install.ps1: %d failed" % len(failures))
    return not failures
