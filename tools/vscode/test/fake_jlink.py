"""A stand-in for SEGGER's J-Link tools, for the VS Code extension's tests
(the extension runs it as: python fake_jlink.py gdbserver|commander <args>).

  gdbserver <JLinkGDBServerCL args>
      serves the fake GDB server of tools/keil/tests on -port, as J-Link's
      does: no memory map, no qCRC ("" answers), monitor reset (halts) /
      halt / go; says "Waiting for GDB connection..." and exits after the
      GDB connection detaches (-singlerun)
  commander <JLink.exe args> -CommandFile <file>
      runs the script's commands: r h g loadfile verifybin ExpDevList ShowEmuList exit.
      loadfile takes Intel HEX into a memory; verifybin compares a .bin with it

FAKE_JLINK_LOG: a file it appends JSON lines to: {"tool", "args"}, the GDB
packets ({"packet"}) and Commander's commands ({"command"}).
FAKE_JLINK_FAIL=no-probe | unknown-device | hang: fails as the tools do (hang: loadfile never ends). With
unknown-device Commander then waits (as the real one does) until killed.
FAKE_JLINK_MEMMAP=1: the GDB server serves the memory map and qCRC after all.
FAKE_JLINK_VERIFY=fail: verifybin finds a difference.
FAKE_JLINK_PROBES=n: ShowEmuList lists n J-Links (default 1, 0 with no-probe).
"""

import json
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fake_device  # noqa: E402,F401  (gives the fake GDB server its register description)
import fake_gdb_server  # noqa: E402

LOG = os.environ.get("FAKE_JLINK_LOG")
FAIL = os.environ.get("FAKE_JLINK_FAIL", "")
MEMMAP = os.environ.get("FAKE_JLINK_MEMMAP") == "1"


def log(entry):
    if LOG:
        with open(LOG, "a", encoding="utf-8") as f:
            f.write(json.dumps(entry) + "\n")


def say(text):
    sys.stdout.write(text)
    sys.stdout.flush()


def option(args, name, default=None):
    lower = [a.lower() for a in args]
    return args[lower.index(name.lower()) + 1] if name.lower() in lower else default


class JLinkConnection(fake_gdb_server.Connection):
    def handle(self, p):
        s = p.decode("latin-1")
        # At once: the extension kills the server right after detaching
        log({"packet": s if not s.startswith("vFlashWrite") else s[:20]})
        if s.startswith("qSupported") and not MEMMAP:
            self.server.log.append(("packet", s))
            return "PacketSize=%x;qXfer:memory-map:read-;QStartNoAckMode+;hwbreak+;qXfer:features:read+" % fake_gdb_server.PACKET_SIZE
        return super().handle(p)

    def dispatch(self, s, p):
        if not MEMMAP and (s.startswith("qXfer:memory-map") or s.startswith("qCRC:")):
            return ""
        if s == "D":
            self.server.done = True
        return super().dispatch(s, p)

    def monitor(self, cmd):
        t = self.target
        if cmd == "reset":
            t.reset()
            self.output("Resetting target\n")
            return "OK"
        if cmd == "halt":
            return "OK"
        if cmd == "go":
            self.send("OK")
            self.run()
            return None
        self.output("Unknown command\n")
        return "OK"


def gdbserver(args):
    log({"tool": "gdbserver", "args": args})
    device = option(args, "-device", "")
    say("SEGGER J-Link GDB Server V9.64 Command Line Version\n\nTarget device:                 %s\n\n" % device)
    say("Connecting to J-Link...\n")
    if FAIL == "no-probe":
        say("Could not connect to J-Link.\nPlease check power, connection and settings.")
        return 127
    say("J-Link is connected.\n")
    if FAIL == "unknown-device":
        say("Failed to get index for device name '%s'.GDBServer will be closed...\nShutting down...\nCould not connect to target.\n" % device)
        return 127
    fake_gdb_server.Connection = JLinkConnection
    server = fake_gdb_server.FakeGdbServer(int(option(args, "-port", "2331")))
    server.done = False
    say("Listening on TCP/IP port %d\nConnecting to target...\nConnected to target\nWaiting for GDB connection...\n" % server.port)
    while True:  # Until detached (-singlerun) or killed
        if server.done:
            time.sleep(0.2)
            say("GDB closed TCP/IP connection\nShutting down...\n")
            return 0
        time.sleep(0.05)


def parse_hex(path, memory):
    base = 0
    with open(path, encoding="latin-1") as f:
        for line in f:
            line = line.strip()
            if not line.startswith(":"):
                continue
            b = bytes.fromhex(line[1:])
            kind = b[3]
            data = b[4:4 + b[0]]
            if kind == 0:
                addr = base + ((b[1] << 8) | b[2])
                for i, x in enumerate(data):
                    memory[addr + i] = x
            elif kind == 1:
                break
            elif kind == 4:
                base = ((data[0] << 8) | data[1]) << 16
            elif kind == 2:
                base = ((data[0] << 8) | data[1]) << 4


DEVICES = """"Manufacturer", "Device", "Core", {Flash areas}, {RAM areas}
"Unspecified", "ARM7", "ARM7", {0x00000000, 0x00000000}, {0x00000000, 0x00000000}
"ST", "STM32F103C8", "Cortex-M3", {0x08000000, 0x00010000}, {0x20000000, 0x00005000}
"ST", "STM32F407VG", "Cortex-M4", { {0x08000000, 0x00100000}, {0x1FFF7800, 0x00000210} }, {0x20000000, 0x00020000}
"Nordic Semi", "nRF52840_xxAA", "Cortex-M4", {0x00000000, 0x00100000}, {0x20000000, 0x00040000}
"""


def commander(args):
    script = option(args, "-CommandFile")
    commands = []
    if script:
        with open(script, encoding="utf-8") as f:
            commands = [l.strip() for l in f if l.strip()]
    log({"tool": "commander", "args": args})
    device = option(args, "-Device", "")
    say("SEGGER J-Link Commander V9.64 (Compiled Jul 29 2026 13:59:04)\nDLL version V9.64, compiled Jul 29 2026 13:58:03\n\n")
    say("J-Link Command File read successfully.\nProcessing script file...\n")
    memory = {}
    connected = False
    for line in commands:
        log({"command": line})
        say("J-Link>%s\n" % line)
        word = line.split()[0].lower()
        if word in ("exit", "qc", "q"):
            break
        if word == "expdevlist":
            path = line.split(None, 1)[1].strip().strip('"')
            with open(path, "w", encoding="utf-8") as f:
                f.write(DEVICES)
            say("Opening text file for writing... [%s]\n" % path)
            continue
        if word == "showemulist":
            # No connection needed; FAKE_JLINK_PROBES: how many (default 1, 0 with no-probe)
            count = int(os.environ.get("FAKE_JLINK_PROBES", "0" if FAIL == "no-probe" else "1"))
            for i in range(count):
                say("J-Link[%d]: Connection: USB, Serial number: %d, ProductName: J-Link-OB-STM32F072, Nickname: <not set>\n" % (i, 678839261 + i))
            continue
        if not connected:
            say("J-Link connection not established yet but required for command.\n")
            if FAIL == "no-probe":
                say("Connecting to J-Link ...FAILED\n\nScript processing completed.\n")
                return 1
            say("Connecting to J-Link ...O.K.\n")
            if FAIL == "unknown-device":
                say("The selected device \"%s\" is unknown to this software version.\nNo valid device has been selected.\n" % device)
                while True:  # As the real one: waits for a device name
                    time.sleep(1)
            say("Device \"%s\" selected.\nCortex-M4 identified.\n" % device)
            connected = True
        if word == "loadfile":
            path = re.match(r'loadfile\s+"?([^"]+)"?', line, re.I).group(1)
            if FAIL == "hang":
                say("Downloading file [%s]...\n" % path)
                while True:
                    time.sleep(1)
            parse_hex(path, memory)
            say("Downloading file [%s]...\nJ-Link: Flash download: Total: 0.100s\nO.K.\n" % path)
        elif word == "verifybin":
            m = re.match(r'verifybin\s+"?([^"]+?)"?\s*,\s*(0x[0-9a-fA-F]+)', line, re.I)
            with open(m.group(1), "rb") as f:
                data = f.read()
            addr = int(m.group(2), 16)
            same = all(memory.get(addr + i) == x for i, x in enumerate(data))
            if os.environ.get("FAKE_JLINK_VERIFY") == "fail" or not same:
                say("Verify failed @ address 0x%08X\nERROR: Verify failed.\n\nScript processing completed.\n" % addr)
                return 1
            say("Loading binary file %s\nReading 0x%X bytes data from target memory @ 0x%08X.\nVerify successful.\n" % (m.group(1), len(data), addr))
        elif word == "r":
            say("Reset delay: 0 ms\nReset type NORMAL: Resets core & peripherals via SYSRESETREQ & VECTRESET bit.\n")
        elif word in ("h", "g"):
            say("PC = 08000188\n" if word == "h" else "")
    say("\nScript processing completed.\n")
    return 0


def main(argv):
    role, args = argv[0], argv[1:]
    return gdbserver(args) if role == "gdbserver" else commander(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
