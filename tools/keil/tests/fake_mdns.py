"""A stand-in for debuggers answering mDNS queries (RFC 6762 legacy unicast:
the reply goes to the query's source port), for the driver's offline tests.

Devices answer in different ways, as real responders may:
  "full":   a PTR query gets PTR + SRV + A at once
  "lazy":   PTR only; SRV and A only when asked for them
  "noaddr": PTR + SRV, never an A record (the driver uses the reply's source)
"""

import socket
import struct
import threading

SERVICE = "_gdbserver._tcp.local"

DEVICES = [
    # instance, host, port, address, mode
    ("GDB-AAAA01", "gdb-aaaa01.local", 3333, "127.0.0.1", "full"),
    ("GDB-BBBB02", "gdb-bbbb02.local", 4444, "10.1.2.3", "lazy"),
    ("bench", "bench-probe.local", 3333, None, "noaddr"),
]

A, PTR, SRV = 1, 12, 33


class Writer:
    """DNS message writer with name compression"""

    def __init__(self):
        self.data = bytearray()
        self.names = {}

    def name(self, name):
        labels = name.rstrip(".").split(".")
        for i in range(len(labels)):
            suffix = ".".join(labels[i:]).lower()
            if suffix in self.names:
                self.data += struct.pack(">H", 0xC000 | self.names[suffix])
                return
            if len(self.data) < 0x3FFF:
                self.names[suffix] = len(self.data)
            label = labels[i].encode()
            self.data += bytes([len(label)]) + label
        self.data += b"\0"

    def record(self, name, rtype, rdata_fn):
        self.name(name)
        self.data += struct.pack(">HHI", rtype, 0x8001, 120)
        length_at = len(self.data)
        self.data += b"\0\0"
        rdata_fn()
        struct.pack_into(">H", self.data, length_at, len(self.data) - length_at - 2)


def read_name(data, off):
    labels = []
    while True:
        n = data[off]
        if n & 0xC0 == 0xC0:
            ptr = ((n & 0x3F) << 8) | data[off + 1]
            rest, _ = read_name(data, ptr)
            return ".".join(labels + ([rest] if rest else [])), off + 2
        if n == 0:
            return ".".join(labels), off + 1
        labels.append(data[off + 1:off + 1 + n].decode())
        off += 1 + n


class FakeMdns:
    def __init__(self, devices=DEVICES):
        self.devices = devices
        self.queries = []
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self.serve, daemon=True).start()

    def answers(self, qname, qtype):
        """[(name, type, rdata writer)] for one device each, as separate packets"""
        packets = []
        q = qname.lower()
        for instance, host, port, address, mode in self.devices:
            full = "%s.%s" % (instance, SERVICE)
            records = []
            if qtype == PTR and q == SERVICE:
                records.append((SERVICE, PTR, ("name", full)))
                if mode in ("full", "noaddr"):
                    records.append((full, SRV, ("srv", port, host)))
                if mode == "full":
                    records.append((host, A, ("a", address)))
            elif qtype == SRV and q == full.lower():
                records.append((full, SRV, ("srv", port, host)))
            elif qtype == A and q == host.lower() and address:
                records.append((host, A, ("a", address)))
            if records:
                packets.append(records)
        return packets

    def serve(self):
        while True:
            try:
                data, peer = self.sock.recvfrom(9000)
            except OSError:
                return
            try:
                qid, flags, qd = struct.unpack_from(">HHH", data)
                qname, off = read_name(data, 12)
                qtype, _ = struct.unpack_from(">HH", data, off)
            except (struct.error, IndexError, UnicodeDecodeError):
                continue
            self.queries.append((qname, qtype))
            for records in self.answers(qname, qtype):
                w = Writer()
                w.data += struct.pack(">HHHHHH", qid, 0x8400, 1, len(records), 0, 0)
                w.name(qname)  # The question, echoed (legacy unicast)
                w.data += struct.pack(">HH", qtype, 1)
                for name, rtype, rdata in records:
                    def write(rdata=rdata):
                        if rdata[0] == "name":
                            w.name(rdata[1])
                        elif rdata[0] == "srv":
                            w.data += struct.pack(">HHH", 0, 0, rdata[1])
                            w.name(rdata[2])
                        else:
                            w.data += socket.inet_aton(rdata[1])
                    w.record(name, rtype, write)
                self.sock.sendto(bytes(w.data), peer)

    def close(self):
        self.sock.close()
