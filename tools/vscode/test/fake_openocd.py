"""A stand-in for OpenOCD with the debugger as its USB probe, for the VS Code
extension's tests (the extension runs it as: python fake_openocd.py <args>).

  --version                  prints a version line, as OpenOCD does
  -c "gdb port N" (gdb_port) serves the fake GDB server of tools/keil/tests on
                             port N (OpenOCD's GDB server: memory map, vFlash,
                             qCRC, monitor) and says it listens, as OpenOCD
  -c "gdb port disabled"     runs the commands and exits (reset, shutdown)

FAKE_OPENOCD_LOG: a file it appends JSON lines to: its arguments
({"args": [...]}) and the GDB packets it got ({"packet": "..."}).
FAKE_OPENOCD_FAIL=no-probe: fails as OpenOCD does without the probe.
"""

import json
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fake_device  # noqa: E402,F401  (gives the fake GDB server its register description)
from fake_gdb_server import FakeGdbServer  # noqa: E402

LOG = os.environ.get("FAKE_OPENOCD_LOG")


def log(entry):
    if LOG:
        with open(LOG, "a", encoding="utf-8") as f:
            f.write(json.dumps(entry) + "\n")


def main(args):
    if "--version" in args:
        sys.stderr.write("Open On-Chip Debugger 0.12.0 (fake) [https://openocd.org]\nLicensed under GNU GPL v2\n")
        return 0
    log({"args": args})
    commands = [args[i + 1] for i in range(len(args) - 1) if args[i] == "-c"]
    sys.stderr.write("Open On-Chip Debugger 0.12.0 (fake)\nInfo : CMSIS-DAP: using USB bulk\n")
    if os.environ.get("FAKE_OPENOCD_FAIL") == "no-probe":
        sys.stderr.write("Error: unable to find a matching CMSIS-DAP device\n")
        sys.stderr.flush()
        return 1
    sys.stderr.write("Info : CMSIS-DAP: Serial# = 3C8427C3A9F0\nInfo : CMSIS-DAP: FW Version = 2.1.0\nInfo : CMSIS-DAP: Interface ready\n")
    # "gdb port N", or as the extension sends it: "if {[catch {gdb port N}]} {gdb_port N}"
    port = next((m.group(1) for m in (re.search(r"gdb[ _]port (\w+)", c) for c in commands) if m), "3333")
    if port == "disabled":
        for c in commands:
            if c.startswith("reset"):
                sys.stderr.write("Info : %s\n" % c)
        return 0
    server = FakeGdbServer(int(port))
    sys.stderr.write("Info : Listening on port %d for gdb connections\n" % server.port)
    sys.stderr.flush()
    seen = 0
    while True:  # Until killed
        packets = list(server.log)
        for _, packet in packets[seen:]:
            if isinstance(packet, str):
                log({"packet": packet})
        seen = len(packets)
        time.sleep(0.05)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
