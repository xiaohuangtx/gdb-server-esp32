"""A fake of the debugger's admin API for the algorithm upload (GET /api/flm,
GET /api/status, POST /api/flm[?bind=1], POST /api/flm/bind), with an
optional admin password (Basic auth, as web_server.cc). Test-only endpoints:
POST /test/set (JSON: what to change; "rename": [id, name] renames an
item, as the admin page does), GET /test/state."""

import base64
import json
import struct
import threading
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse


class FakeAdmin:
    def __init__(self, password=""):
        self.lock = threading.Lock()
        self.password = password
        self.chip = True                # A chip is connected
        self.builtin = ""               # Its built-in flash driver, "" for none
        self.capacity = 4
        self.max_size = 16384
        self.add_error = ""             # POST /api/flm answers 400 with it
        self.bind_error = ""            # Binding fails with it
        self.forced = -1                # Algorithm used for every chip
        self.with_crc = True            # Items tell image_crc (older firmware does not)
        self.with_algo_crc = True       # and algo_crc (still older does not either)
        self.items = []                 # Stored algorithms (dicts), id = index
        self.records = []               # Bodies of POST /api/flm
        self.bound = -1                 # Algorithm the chip is bound to
        self.log = []                   # "METHOD path status"

        handler = self._handler()
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()

    def shown(self, key):
        """Whether /api/flm tells this field of an item (older firmware tells fewer)"""
        if key == "image_crc":
            return self.with_crc
        if key == "algo_crc":
            return self.with_crc and self.with_algo_crc
        return True

    def active(self):
        if not self.chip:
            return -1
        return self.forced if self.forced >= 0 else self.bound

    def _bind(self, fid):
        """-> (error, moved_from)"""
        if not self.chip:
            return "目标未连接", []
        if self.bind_error:
            return self.bind_error, []
        moved = [self.items[self.bound]["name"]] if 0 <= self.bound != fid else []
        self.bound = fid
        self.builtin = ""
        return "", moved

    def _handler(self):
        admin = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def reply(self, status, body):
                data = json.dumps(body, ensure_ascii=False).encode("utf-8")
                self.send_response(status)
                if status == 401:
                    self.send_header("WWW-Authenticate", 'Basic realm="gdb-server-esp32", charset="UTF-8"')
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                admin.log.append("%s %s %d" % (self.command, self.path, status))

            def authorized(self):
                if not admin.password or self.path.startswith("/test/"):
                    return True
                expected = "Basic " + base64.b64encode(("admin:" + admin.password).encode("utf-8")).decode()
                return self.headers.get("Authorization", "") == expected

            def body(self):
                return self.rfile.read(int(self.headers.get("Content-Length", "0")))

            def do_GET(self):
                with admin.lock:
                    self.get()

            def do_POST(self):
                body = self.body()
                with admin.lock:
                    self.post(body)

            def get(self):
                if not self.authorized():
                    return self.reply(401, "Unauthorized")
                path = urlparse(self.path).path
                if path == "/api/flm":
                    return self.reply(200, {
                        "available": True, "capacity": admin.capacity, "max_size": admin.max_size,
                        "forced": admin.forced, "default": -1, "active": admin.active(),
                        "chip": {"cpuid": 0x410FC241, "rom_id": 0, "addr": 0, "mask": 0, "value": 0}
                        if admin.chip else None,
                        "items": [dict({k: v for k, v in item.items() if admin.shown(k)}, id=i)
                                  for i, item in enumerate(admin.items)]})
                if path == "/api/status":
                    return self.reply(200, {"target": {
                        "attached": admin.chip, "flash": admin.builtin or (
                            admin.items[admin.active()]["name"] if admin.active() >= 0 else ""),
                        "flm_id": -1 if admin.builtin else admin.active()}})
                if path == "/test/state":
                    return self.reply(200, {"items": admin.items, "bound": admin.bound, "log": admin.log,
                                            "records": [r.hex() for r in admin.records]})
                self.reply(404, {"error": "not found"})

            def post(self, body):
                if not self.authorized():
                    return self.reply(401, "Unauthorized")
                url = urlparse(self.path)
                if url.path == "/test/set":
                    for key, value in json.loads(body).items():
                        if key == "rename":
                            admin.items[value[0]]["name"] = value[1]
                        else:
                            setattr(admin, key, value)
                    return self.reply(200, {"success": True})
                if url.path == "/api/flm":
                    if self.headers.get("Content-Type") != "application/octet-stream":
                        return self.reply(400, {"error": "Content-Type 必须为 application/octet-stream"})
                    if admin.add_error:
                        return self.reply(400, {"error": admin.add_error})
                    if len(admin.items) >= admin.capacity:
                        return self.reply(400, {"error": "已存满"})
                    admin.records.append(body)
                    f = struct.unpack_from("<20I", body, 136)
                    admin.items.append({
                        "name": body[8:72].split(b"\0")[0].decode("utf-8"),
                        "device": body[72:136].split(b"\0")[0].decode("utf-8"),
                        "ram_start": f[0], "ram_size": f[1], "flash_start": f[5], "flash_size": f[6],
                        "page_size": f[7], "image_size": f[11],
                        "image_crc": zlib.crc32(body[len(body) - f[11]:]) if f[11] else 0,
                        # As the debugger: header from flash_start to sector_count, then what follows the rules
                        "algo_crc": zlib.crc32(body[156:212] + body[256 + 20 * f[19]:])})
                    fid = len(admin.items) - 1
                    bind = parse_qs(url.query).get("bind") == ["1"]
                    error, moved = admin._bind(fid) if bind else ("", [])
                    return self.reply(200, {"success": True, "id": fid, "bound": bind and not error,
                                            "bind_error": error, "moved_from": moved})
                if url.path == "/api/flm/bind":
                    fid = json.loads(body).get("id", -1)
                    if not 0 <= fid < len(admin.items):
                        return self.reply(400, {"error": "请求格式错误"})
                    error, moved = admin._bind(fid)
                    if error:
                        return self.reply(409, {"error": error})
                    return self.reply(200, {"success": True, "moved_from": moved})
                self.reply(404, {"error": "not found"})

        return Handler
