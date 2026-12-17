"""A stand-in for the ESP32 debugger, for the VS Code extension's tests.

It serves, on 127.0.0.1:
  - the admin API (main/web/web_server.cc) as far as the extension uses it:
    /api/status, /api/config, /api/target/reset, /api/fault, /api/logs, the
    /api/events WebSocket (with the firmware's Origin == Host check), and the
    admin password (Basic auth, user admin)
  - the RTT and serial bridge ports: one client each, a new one replaces the
    old (as rtt_server.cc / uart_bridge.cc); what clients send is recorded
  - the GDB port: tools/keil/tests/fake_gdb_server.py
  - mDNS answers naming this device: tools/keil/tests/fake_mdns.py

Run it: python fake_device.py [--password PW]. It prints one JSON line with
the ports, then serves until stdin closes. Test-only endpoints:
  POST /test/set   JSON: status fields to change, "password", "fault"
                   (a report for /api/fault, null to clear), "rtt_send"
                   (text the RTT port sends its client), "uart_send", "log",
                   "rtt_taken" (true: another client takes the RTT port
                   over, ours is dropped; false: it leaves), "gdb_log_clear"
  GET  /test/state JSON: requests seen, what RTT / serial clients sent,
                   the WebSocket clients, the GDB packets
  GET  /test/flash?addr=&size= the fake target's memory (hex)
"""

import base64
import copy
import hashlib
import json
import os
import socket
import struct
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "keil", "tests"))

import fake_gdb_server  # noqa: E402
from fake_gdb_server import FakeGdbServer  # noqa: E402
from fake_mdns import FakeMdns  # noqa: E402

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def _target_xml():
    """The registers of the fake's "g" reply (as the firmware's): r0-r12, sp, lr,
    pc, xpsr, msp, psp, primask, basepri, faultmask, control, d0-d15, fpscr. The
    Keil driver's tests do without them; real GDB (Cortex-Debug) needs them."""
    regs = ['<reg name="r%d" bitsize="32"/>' % i for i in range(13)]
    regs += ['<reg name="sp" bitsize="32" type="data_ptr"/>', '<reg name="lr" bitsize="32"/>',
             '<reg name="pc" bitsize="32" type="code_ptr"/>', '<reg name="xpsr" bitsize="32"/>']
    system = ['<reg name="%s" bitsize="32" group="system"/>' % n
              for n in ("msp", "psp", "primask", "basepri", "faultmask", "control")]
    vfp = ['<reg name="d%d" bitsize="64" type="ieee_double"/>' % i for i in range(16)]
    vfp.append('<reg name="fpscr" bitsize="32" group="float"/>')
    return ('<?xml version="1.0"?><!DOCTYPE target SYSTEM "gdb-target.dtd"><target><architecture>arm</architecture>'
            '<feature name="org.gnu.gdb.arm.m-profile">' + "".join(regs) + '</feature>'
            '<feature name="org.gnu.gdb.arm.m-system">' + "".join(system) + '</feature>'
            '<feature name="org.gnu.gdb.arm.vfp">' + "".join(vfp) + '</feature></target>')


fake_gdb_server.TARGET_XML = _target_xml()

STATUS = {
    "version": "v9.9.9", "chip": "esp32s3", "hostname": "gdb-test01", "device": "GDB-TEST01", "uptime": 10,
    "wifi": {"ssid": "lab", "ip": "127.0.0.1", "rssi": -50, "hotspot": False, "power_save": False},
    "swd": {"clock_khz": 2000},
    "target": {
        "attached": True, "released": "", "state": "running", "idcode": 0x2BA01477, "core": "Cortex-M4",
        "flash": "STM32F4", "flash_start": 0x08000000, "flash_size": 0x10000, "flm_id": -1,
        "fault": 0, "fault_seq": 0, "fault_monitor": "off", "rdp_level": 0, "error": "", "external": False,
    },
    "gdb": {"connected": False, "client": "", "running": False, "watchers": 0},
    "rtt": {"found": True, "address": 0x20000000, "connected": False, "active": True},
    "uart": {"enabled": True, "baud": 115200, "format": "8N1", "connected": False},
}

CONFIG = {
    "swd_clock_khz": 2000, "swd_clock_default": 2000,
    "rtt_search_start": 0x20000000, "rtt_search_size": 0x10000,
    "uart_baud": 115200, "uart_data_bits": 8, "uart_parity": "N", "uart_stop_bits": 1, "uart_break_ms": 100,
    "has_password": False, "mdns_name": "", "mdns_default": "gdb-test01",
}


def merge(dst, src):
    for key, value in src.items():
        if isinstance(value, dict) and isinstance(dst.get(key), dict):
            merge(dst[key], value)
        else:
            dst[key] = value


class PortServer:
    """RTT / serial bridge: one client, a new one replaces the old"""

    def __init__(self, device, name):
        self.device = device
        self.name = name
        self.client = None
        self.taken = False
        self.received = b""
        self.connections = 0
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            old = self.client
            self.client = conn
            self.connections += 1
            if old is not None:
                try:
                    old.shutdown(socket.SHUT_RDWR)
                    old.close()
                except OSError:
                    pass
            self.device.set_connected(self.name, True)
            threading.Thread(target=self.serve, args=(conn,), daemon=True).start()

    def serve(self, conn):
        while True:
            try:
                data = conn.recv(4096)
            except OSError:
                data = b""
            if not data:
                break
            self.received += data
        if self.client is conn:
            self.client = None
            if not self.taken:
                self.device.set_connected(self.name, False)

    def send(self, data):
        if self.client is not None:
            try:
                self.client.sendall(data)
            except OSError:
                pass

    def take(self, taken):
        """As another client connecting (taken) and leaving again: ours is dropped,
        the status says a client is connected"""
        self.taken = taken
        self.device.set_connected(self.name, taken)
        conn = self.client
        if taken and conn is not None:
            self.client = None
            try:
                conn.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


class FakeDevice:
    def __init__(self, password=""):
        self.lock = threading.Lock()
        self.password = password
        self.status = copy.deepcopy(STATUS)
        self.config = copy.deepcopy(CONFIG)
        self.fault = None
        self.logs = "I (100) main: started\n"
        self.requests = []
        self.ws_clients = []
        self.ws_rejected = []
        self.gdb = FakeGdbServer(0)
        self.rtt = PortServer(self, "rtt")
        self.uart = PortServer(self, "uart")
        handler = self._handler()
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        self.http_port = self.server.server_address[1]
        self.mdns = FakeMdns([("GDB-TEST01", "gdb-test01.local", self.gdb.port, "127.0.0.1", "full")])
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def set_connected(self, name, connected):
        with self.lock:
            self.status[name]["connected"] = connected
        self.broadcast("status")

    def broadcast(self, kind):
        message = json.dumps({"type": kind}).encode()
        frame = bytes([0x81, len(message)]) + message
        for conn in list(self.ws_clients):
            try:
                conn.sendall(frame)
            except OSError:
                self.ws_clients.remove(conn)

    def gdb_state(self):
        """GDB connections as the status tells them"""
        connections = [c for c in self.gdb.connections if c.primary and not c.watch and c.sock.fileno() != -1]
        return bool(connections)

    def _handler(self):
        device = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def handle(self):
                try:
                    super().handle()
                except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError):
                    pass  # The client went away (as clients do)

            def authorized(self):
                if not device.password:
                    return True
                want = "Basic " + base64.b64encode(("admin:" + device.password).encode()).decode()
                return self.headers.get("Authorization") == want

            def reply(self, status, body, content_type="application/json"):
                data = body if isinstance(body, bytes) else json.dumps(body, ensure_ascii=False).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def body(self):
                n = int(self.headers.get("Content-Length") or 0)
                return self.rfile.read(n) if n else b""

            def json_body(self):
                data = self.body()
                return json.loads(data) if data else {}

            def handle_any(self, method):
                url = urlparse(self.path)
                path = url.path
                with device.lock:
                    device.requests.append("%s %s" % (method, path))
                if path.startswith("/test/"):
                    return self.test(method, path, url)
                if not self.authorized():
                    self.send_response(401)
                    self.send_header("Content-Length", "12")
                    self.end_headers()
                    self.wfile.write(b"Unauthorized")
                    return
                if path == "/api/events" and self.headers.get("Upgrade", "").lower() == "websocket":
                    return self.websocket()
                if method == "GET" and path == "/api/status":
                    with device.lock:
                        status = copy.deepcopy(device.status)
                    if device.gdb_state():
                        status["gdb"]["connected"] = True
                        status["gdb"]["client"] = status["gdb"]["client"] or "127.0.0.1"
                    return self.reply(200, status)
                if method == "GET" and path == "/api/config":
                    return self.reply(200, device.config)
                if method == "POST" and path == "/api/config":
                    device.config.update(self.json_body())
                    return self.reply(200, {"success": True})
                if method == "POST" and path == "/api/target/reset":
                    body = self.json_body()
                    if device.gdb_state():
                        return self.reply(409, {"error": "GDB 正在使用"})
                    with device.lock:
                        device.status["target"]["state"] = "halted" if body.get("halt") else "running"
                        device.status["target"]["fault"] = 0
                    device.broadcast("status")
                    return self.reply(200, {"success": True})
                if method == "GET" and path == "/api/fault":
                    return self.reply(200, {"report": device.fault})
                if method == "POST" and path == "/api/fault":
                    self.json_body()
                    if device.fault is None:
                        with device.lock:
                            device.status["target"]["fault_monitor"] = "armed"
                        return self.reply(200, {"report": {"fault": False, "exception": 0, "lockup": False,
                                                           "findings": [{"code": "no_fault"}]}, "monitor": "armed"})
                    return self.reply(200, {"report": device.fault, "monitor": "off"})
                if method == "GET" and path == "/api/logs":
                    return self.reply(200, device.logs.encode(), "text/plain")
                return self.reply(404, b"Not found", "text/plain")

            def test(self, method, path, url):
                if path == "/test/set":
                    change = self.json_body()
                    if "password" in change:
                        device.password = change.pop("password")
                    if "fault" in change:
                        device.fault = change.pop("fault")
                    if "log" in change:
                        device.logs += change.pop("log")
                    if "rtt_send" in change:
                        device.rtt.send(change.pop("rtt_send").encode("latin-1"))
                    if "uart_send" in change:
                        device.uart.send(change.pop("uart_send").encode("latin-1"))
                    if "rtt_taken" in change:
                        device.rtt.take(change.pop("rtt_taken"))
                    if change.pop("gdb_log_clear", False):
                        del device.gdb.log[:]
                    with device.lock:
                        merge(device.status, change)
                    device.broadcast("status")
                    return self.reply(200, {"success": True})
                if path == "/test/state":
                    with device.lock:
                        state = {
                            "requests": list(device.requests),
                            "rtt_received": device.rtt.received.decode("latin-1"),
                            "uart_received": device.uart.received.decode("latin-1"),
                            "rtt_connections": device.rtt.connections,
                            "uart_connections": device.uart.connections,
                            "ws_clients": len(device.ws_clients),
                            "ws_rejected": list(device.ws_rejected),
                            "config": device.config,
                            "gdb_packets": [p for _, p in device.gdb.log if isinstance(p, str)][-200:],
                        }
                    return self.reply(200, state)
                if path == "/test/flash":
                    q = parse_qs(url.query)
                    addr = int(q["addr"][0], 0)
                    size = int(q["size"][0], 0)
                    return self.reply(200, {"hex": device.gdb.target.read(addr, size).hex()})
                return self.reply(404, b"Not found", "text/plain")

            def websocket(self):
                origin = self.headers.get("Origin", "")
                host = self.headers.get("Host", "")
                if "://" not in origin or origin.split("://", 1)[1] != host:
                    device.ws_rejected.append(origin)
                    return self.reply(403, b"Forbidden", "text/plain")
                key = self.headers.get("Sec-WebSocket-Key", "")
                accept = base64.b64encode(hashlib.sha1((key + GUID).encode()).digest()).decode()
                self.send_response(101)
                self.send_header("Upgrade", "websocket")
                self.send_header("Connection", "Upgrade")
                self.send_header("Sec-WebSocket-Accept", accept)
                self.end_headers()
                self.wfile.flush()
                conn = self.connection
                device.ws_clients.append(conn)
                # Reads (and drops) the client's frames until it goes away
                try:
                    while True:
                        head = self.rfile.read(2)
                        if len(head) < 2:
                            break
                        length = head[1] & 0x7F
                        if length == 126:
                            length = struct.unpack(">H", self.rfile.read(2))[0]
                        elif length == 127:
                            length = struct.unpack(">Q", self.rfile.read(8))[0]
                        self.rfile.read(4 + length)
                        if head[0] & 0x0F == 0x8:
                            break
                except OSError:
                    pass
                if conn in device.ws_clients:
                    device.ws_clients.remove(conn)
                self.close_connection = True

            def do_GET(self):
                self.handle_any("GET")

            def do_POST(self):
                self.handle_any("POST")

        return Handler

    def ports(self):
        return {"http": self.http_port, "gdb": self.gdb.port, "rtt": self.rtt.port, "uart": self.uart.port,
                "mdns": self.mdns.port}


if __name__ == "__main__":
    password = ""
    if "--password" in sys.argv:
        password = sys.argv[sys.argv.index("--password") + 1]
    device = FakeDevice(password)
    print(json.dumps(device.ports()), flush=True)
    sys.stdin.read()
