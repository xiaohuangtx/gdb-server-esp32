"""A stand-in for the ESP32 debugger's GDB server, for the driver's offline tests.

It behaves as the firmware does (main/gdb/gdb_server.cc) as far as the driver
uses it: control and watch connections, registers, memory, breakpoints and
watchpoints, run/step/interrupt, monitor commands, flash programming and qCRC.

The "target" is a Cortex-M4F running a toy program: every instruction moves the
PC on by 2 inside a 256-byte loop at the start of the flash, and every 16th
instruction increments the word at COUNTER. A BKPT (0xBExx) at the PC halts it,
an UDF (0xDExx) faults: the PC goes to HANDLER, the stop is SIGSEGV (T0b) as with
the firmware's fault catch. Resumed on a breakpoint it halts at once, as a
Cortex-M does. DWT CYCCNT counts CYCLES_PER_STEP per instruction, wrapping
every ~75000 instructions. SP is MSP or PSP as CONTROL.SPSEL selects.

Test-only addresses: writing a word to CONTROL arms a failure (see
Connection.test_control), reading STEPS gives the instructions run, reading
LOAD_OPEN whether a flash load is unfinished (no vFlashDone since its erase or
write).
"""

import socket
import threading
import time

FLASH = 0x08000000
FLASH_SIZE = 0x10000
SECTOR = 0x400
RAM = 0x20000000
RAM_SIZE = 0x10000
COUNTER = RAM + 0x100  # Incremented by the program
LOOP = 0x100  # Program loop length (bytes)
HW_BREAKPOINTS = 6
WATCHPOINTS = 4
PACKET_SIZE = 0x1000
DROP = 0xDEAD0000  # Reading it drops every connection (as a debugger losing Wi-Fi)
SLOW = 0xDEAD1000  # Reading it answers after SLOW_DELAY (as a reply held up on Wi-Fi)
SLOW_DELAY = 0.6
CONTROL = 0xDEAD2000  # Write: 1 ignore the next Ctrl-C (halt failed), 2 refuse the next z, 3 fail the next vFlashWrite
STEPS = 0xDEAD3000  # Read: instructions run since the server started
LOAD_OPEN = 0xDEAD3004  # Read: 1 while a flash load is unfinished
HANDLER = FLASH + 0xC0  # Where a fault goes
DEMCR = 0xE000EDFC
DWT_CTRL = 0xE0001000
DWT_CYCCNT = 0xE0001004
CYCLES_PER_STEP = 57266  # 2^32 / 75000

TARGET_XML = """<?xml version="1.0"?>
<!DOCTYPE target SYSTEM "gdb-target.dtd">
<target><architecture>arm</architecture>
<feature name="org.gnu.gdb.arm.m-profile"></feature>
<feature name="org.gnu.gdb.arm.vfp"></feature>
</target>"""

MEMORY_MAP = """<?xml version="1.0"?>
<memory-map>
<memory type="flash" start="0x%x" length="0x%x"><property name="blocksize">0x%x</property></memory>
<memory type="ram" start="0x%x" length="0x%x"/>
</memory-map>"""


def crc32_gdb(data, crc=0xFFFFFFFF):
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) if crc & 0x80000000 else (crc << 1)
            crc &= 0xFFFFFFFF
    return crc


def checksum(payload):
    return sum(payload) & 0xFF


def escape(data):
    out = bytearray()
    for b in data:
        if b in b"#$}*":
            out += bytes([0x7D, b ^ 0x20])
        else:
            out.append(b)
    return bytes(out)


def unescape(data):
    out = bytearray()
    i = 0
    while i < len(data):
        if data[i] == 0x7D and i + 1 < len(data):
            out.append(data[i + 1] ^ 0x20)
            i += 2
        else:
            out.append(data[i])
            i += 1
    return bytes(out)


class Target:
    """The emulated core; all access under 'lock'."""

    def __init__(self, flash_size=FLASH_SIZE):
        self.lock = threading.RLock()
        self.flash_size = flash_size
        self.flash = bytearray(b"\xff" * flash_size)
        self.total_steps = 0
        self.demcr = 0
        self.dwt_ctrl = 0
        self.ram = bytearray(RAM_SIZE)
        self.regs = [0] * 23
        self.d = [0] * 16
        self.fpscr = 0
        self.breakpoints = set()  # addresses (Z0/Z1)
        self.watchpoints = {}  # (type, addr, len)
        self.running = False
        self.steps = 0
        self.reset()

    def reset(self):
        self.regs = [0] * 23
        self.regs[13] = RAM + RAM_SIZE
        self.regs[15] = FLASH
        self.regs[16] = 0x01000000
        self.regs[17] = RAM + RAM_SIZE
        self.steps = 0

    def region(self, addr):
        if FLASH <= addr < FLASH + self.flash_size:
            return self.flash, addr - FLASH
        if RAM <= addr < RAM + RAM_SIZE:
            return self.ram, addr - RAM
        return None, 0

    def system_register(self, base):
        """Value of a debug register emulated, None for other addresses"""
        if base == DEMCR:
            return self.demcr
        if base == DWT_CTRL:
            return self.dwt_ctrl
        if base == DWT_CYCCNT:
            return (self.total_steps * CYCLES_PER_STEP) & 0xFFFFFFFF
        if base == STEPS:
            return self.total_steps & 0xFFFFFFFF
        return None

    def read(self, addr, n):
        out = bytearray()
        for a in range(addr, addr + n):
            value = self.system_register(a & ~3)
            if value is not None:
                out.append((value >> (8 * (a & 3))) & 0xFF)
                continue
            mem, off = self.region(a)
            if mem is None:
                break
            out.append(mem[off])
        return bytes(out)

    def write(self, addr, data):
        if addr in (DEMCR, DWT_CTRL) and len(data) == 4:
            setattr(self, "demcr" if addr == DEMCR else "dwt_ctrl", int.from_bytes(data, "little"))
            return True
        for i, b in enumerate(data):
            mem, off = self.region(addr + i)
            if mem is None:
                return False
            mem[off] = b
        return True

    def step(self):
        """One instruction. Returns a stop reply when it stops on something."""
        pc = self.regs[15]
        op = self.read(pc, 2)
        if len(op) == 2 and op[1] == 0xBE:
            return "T05"  # BKPT: does not advance
        self.steps += 1
        self.total_steps += 1
        if len(op) == 2 and op[1] == 0xDE:
            self.regs[15] = HANDLER  # UDF: a fault, caught on entry to its handler
            return "T0b"
        self.regs[15] = FLASH + ((pc + 2 - FLASH) % LOOP)
        if self.steps % 16 == 0:
            value = int.from_bytes(self.read(COUNTER, 4), "little") + 1
            self.write(COUNTER, value.to_bytes(4, "little"))
            for (kind, addr, length) in self.watchpoints:
                if kind in (2, 4) and addr <= COUNTER < addr + length:
                    name = "watch" if kind == 2 else "awatch"
                    return "T05%s:%x;" % (name, COUNTER)
        return None


class Connection:
    def __init__(self, server, sock):
        self.server = server
        self.target = server.target
        self.sock = sock
        self.no_ack = False
        self.watch = False
        self.primary = False
        self.buffer = b""
        self.send_lock = threading.Lock()

    # --- packets ---
    def send(self, payload):
        if isinstance(payload, str):
            payload = payload.encode("latin-1")
        frame = b"$" + payload + b"#%02x" % checksum(payload)
        with self.send_lock:
            try:
                self.sock.sendall(frame)
            except OSError:
                pass

    def output(self, text):
        self.send("O" + text.encode().hex())

    def next_packet(self):
        """Next packet payload, b"\\x03" for Ctrl-C, None when closed."""
        while True:
            while self.buffer:
                c = self.buffer[0:1]
                if c == b"\x03":
                    self.buffer = self.buffer[1:]
                    return b"\x03"
                if c in (b"+", b"-"):
                    self.buffer = self.buffer[1:]
                    continue
                if c != b"$":
                    self.buffer = self.buffer[1:]
                    continue
                end = self.buffer.find(b"#")
                if end < 0 or len(self.buffer) < end + 3:
                    break
                payload = self.buffer[1:end]
                self.buffer = self.buffer[end + 3:]
                if not self.no_ack:
                    with self.send_lock:
                        self.sock.sendall(b"+")
                return payload
            try:
                data = self.sock.recv(65536)
            except OSError:
                return None
            if not data:
                return None
            self.buffer += data

    # --- run control ---
    def run(self):
        """Runs the target in the background until it stops."""
        t = self.target

        def loop():
            while True:
                with t.lock:
                    if not t.running:
                        return
                    reply = None
                    for _ in range(50):
                        # Before the instruction: also where it was resumed
                        if t.regs[15] in t.breakpoints:
                            reply = "T05hwbreak:;"
                            break
                        reply = t.step()
                        if reply:
                            break
                    if reply:
                        t.running = False
                        self.server.log.append(("stop", reply))
                        self.send(reply)
                        return
                time.sleep(0.001)

        t.running = True
        threading.Thread(target=loop, daemon=True).start()

    def handle(self, p):
        t = self.target
        s = p.decode("latin-1")
        self.server.log.append(("packet", s if not s.startswith("vFlashWrite") else s[:20]))
        if s.startswith("qSupported"):
            self.watch = "gdbs-watch+" in s
            features = "PacketSize=%x;qXfer:features:read+;qXfer:memory-map:read+;QStartNoAckMode+" % PACKET_SIZE
            if self.watch:
                features += ";gdbs-watch+"
            return features
        if s == "QStartNoAckMode":
            self.send("OK")
            self.no_ack = True
            return None
        if not self.watch and not self.primary:
            self.primary = True
            with t.lock:
                t.running = False
        if self.watch and not (s[0] in "mMX" or s.startswith("qXfer") or s.startswith("qRcmd,")):
            return "E01"
        if s.startswith("m%x," % SLOW):
            time.sleep(SLOW_DELAY)
            return "00" * int(s.split(",")[1], 16)
        with t.lock:
            if t.running and not self.watch:
                return None  # Ignored while running (as the firmware)
            return self.dispatch(s, p)

    def dispatch(self, s, p):
        t = self.target
        if s == "?":
            return "T05"
        if s.startswith("qXfer:"):
            parts = s.split(":")
            obj = parts[1]
            annex = parts[3]
            offset, length = (int(x, 16) for x in parts[4].split(","))
            memory_map = MEMORY_MAP % (FLASH, t.flash_size, SECTOR, RAM, RAM_SIZE)
            data = (TARGET_XML if obj == "features" and annex == "target.xml"
                    else memory_map if obj == "memory-map" else None)
            if data is None:
                return "E00"
            chunk = data[offset:offset + length]
            return ("l" if offset + length >= len(data) else "m") + chunk
        if s.startswith("qRcmd,"):
            cmd = bytes.fromhex(s[6:]).decode()
            return self.monitor(cmd)
        if s == "g":
            out = "".join(v.to_bytes(4, "little").hex() for v in t.regs)
            out += "".join(v.to_bytes(8, "little").hex() for v in t.d)
            out += t.fpscr.to_bytes(4, "little").hex()
            return out
        if s.startswith("P"):
            num, val = s[1:].split("=")
            num = int(num, 16)
            value = int.from_bytes(bytes.fromhex(val), "little")
            if num < 23:
                t.regs[num] = value
                # SP is the stack pointer CONTROL.SPSEL selects
                psp = t.regs[22] & 2
                if num == 13:
                    t.regs[18 if psp else 17] = value
                elif num in (17, 18, 22):
                    t.regs[13] = t.regs[18 if psp else 17]
            elif num < 39:
                t.d[num - 23] = value
            elif num == 39:
                t.fpscr = value
            else:
                return "E01"
            return "OK"
        if s.startswith("m"):
            addr, n = (int(x, 16) for x in s[1:].split(","))
            if addr == DROP:
                self.server.drop()
                return None
            if addr == LOAD_OPEN:
                return (1 if self.server.load_open else 0).to_bytes(4, "little").hex()
            data = t.read(addr, min(n, 2046))
            return data.hex() if data else "E01"
        if s.startswith("M"):
            head, data = s[1:].split(":")
            addr, n = (int(x, 16) for x in head.split(","))
            if addr == CONTROL:
                self.test_control(int.from_bytes(bytes.fromhex(data)[:4], "little"))
                return "OK"
            return "OK" if t.write(addr, bytes.fromhex(data)[:n]) else "E01"
        if s[0] in "Zz" and s[1] in "01234":
            kind = int(s[1])
            addr, length = (int(x, 16) for x in s[3:].split(",")[:2])
            if kind <= 1:
                if s[0] == "Z":
                    if addr not in t.breakpoints and len(t.breakpoints) >= HW_BREAKPOINTS:
                        return "E0E"
                    t.breakpoints.add(addr)
                else:
                    if self.server.refuse_remove:
                        self.server.refuse_remove = False
                        return "E01"
                    t.breakpoints.discard(addr)
                return "OK"
            key = (kind, addr, length)
            if s[0] == "Z":
                if length & (length - 1) or addr % length or len(t.watchpoints) >= WATCHPOINTS:
                    return "E0E"
                t.watchpoints[key] = True
            else:
                t.watchpoints.pop(key, None)
            return "OK"
        if s == "vCont?":
            return "vCont;c;s;t"
        if s == "vCont;s":
            reply = t.step()
            return reply or "T05"
        if s in ("vCont;c", "c"):
            if self.server.fail_continue:
                self.server.fail_continue = False
                return "E01"  # As the firmware when the probe cannot reach the target
            self.run()
            return None
        if s.startswith("vFlashErase:"):
            addr, n = (int(x, 16) for x in s[12:].split(","))
            end = addr + n
            flash_end = FLASH + t.flash_size
            # Whole sectors; the last one may be cut short by the end of the flash
            if addr % SECTOR or (n % SECTOR and end != flash_end) or not (FLASH <= addr and end <= flash_end):
                return "E01"
            self.server.load_open = True
            self.server.erased.append((addr, n))
            t.flash[addr - FLASH:addr - FLASH + n] = b"\xff" * n
            return "OK"
        if s.startswith("vFlashWrite:"):
            colon = p.index(b":", 12)
            addr = int(p[12:colon], 16)
            data = unescape(p[colon + 1:])
            self.server.load_open = True
            if self.server.fail_flash_write:
                self.server.fail_flash_write = False
                return "E01"
            if not (FLASH <= addr and addr + len(data) <= FLASH + t.flash_size):
                return "E01"
            off = addr - FLASH
            t.flash[off:off + len(data)] = bytes(a & b for a, b in zip(t.flash[off:off + len(data)], data))
            self.server.written += len(data)
            return "OK"
        if s == "vFlashDone":
            self.server.load_open = False
            return "OK"
        if s.startswith("qCRC:"):
            addr, n = (int(x, 16) for x in s[5:].split(","))
            data = t.read(addr, n)
            if len(data) != n:
                return "E01"
            return "C%x" % crc32_gdb(data)
        if s == "D":
            t.breakpoints.clear()
            t.watchpoints.clear()
            self.send("OK")
            self.server.detached = True
            self.run()
            return None
        return ""

    def test_control(self, code):
        if code == 1:
            self.server.ignore_interrupt = True
        elif code == 2:
            self.server.refuse_remove = True
        elif code == 3:
            self.server.fail_flash_write = True

    def monitor(self, cmd):
        t = self.target
        if cmd == "info":
            if self.server.no_target:
                self.output("Target not connected\n")
                return "OK"
            self.output("Core:        Cortex-M4 with FPU\nBreakpoints: %d\nWatchpoints: %d\n"
                        % (HW_BREAKPOINTS, WATCHPOINTS))
            return "OK"
        if self.watch:
            return "E01"
        if cmd == "fail-continue":  # Test only: the next continue fails
            self.server.fail_continue = True
            return "OK"
        if cmd in ("reset halt", "reset run", "reset"):
            t.reset()
            if cmd == "reset halt":
                self.output("Target reset and halted\n")
                return "OK"
            self.output("Target reset and running\n")
            self.send("OK")
            self.run()
            return None
        self.output("Unknown command\n")
        return "OK"

    def serve(self):
        while True:
            p = self.next_packet()
            if p is None:
                break
            if p == b"\x03":
                with self.target.lock:
                    if self.target.running and self.primary and self.server.ignore_interrupt:
                        # As the firmware when the core does not halt: it says so, no stop reply
                        self.server.ignore_interrupt = False
                        self.server.log.append(("ignored", "\x03"))
                        self.output("Halting the target failed\n")
                        continue
                    if self.target.running and self.primary:
                        self.target.running = False
                        self.server.log.append(("stop", "T02"))
                        self.send("T02")
                continue
            reply = self.handle(p)
            if reply is not None:
                self.send(reply)
        try:
            self.sock.close()
        except OSError:
            pass


class FakeGdbServer:
    def __init__(self, port=0, flash_size=FLASH_SIZE):
        self.target = Target(flash_size)
        self.log = []
        self.erased = []
        self.written = 0
        self.detached = False
        self.no_target = False
        self.fail_continue = False
        self.ignore_interrupt = False
        self.refuse_remove = False
        self.fail_flash_write = False
        self.load_open = False
        self.connections = []
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(("127.0.0.1", port))
        self.listener.listen(4)
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                sock, _ = self.listener.accept()
            except OSError:
                return
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            connection = Connection(self, sock)
            self.connections.append(connection)
            threading.Thread(target=connection.serve, daemon=True).start()

    def drop(self):
        for connection in self.connections:
            try:
                connection.sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.connections = []

    def close(self):
        self.listener.close()


if __name__ == "__main__":
    import sys

    server = FakeGdbServer(int(sys.argv[1]) if len(sys.argv) > 1 else 3333)
    print("fake GDB server on port %d" % server.port, flush=True)
    while True:
        time.sleep(1)
