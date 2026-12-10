"""A stand-in for the ESP32 debugger's RTT port (main/rtt/rtt_server.cc), for the driver's offline tests.

Each client gets PAYLOAD (split inside an escape sequence), as up buffer 0 of a
target would hand it over: ANSI colours and virtual terminal switches included.
Then the server either closes the connection after 'close_after' seconds (as the
debugger does when another RTT client connects), or keeps sending TICK until
the client goes away.
"""

import socket
import threading
import time

PAYLOAD = b"boot \x1b[1;32mOK\x1b[0m\r\n\xff1term 1\r\n\xff0back\r\n"
SPLIT = 8  # Inside "\x1b[1;32m"
TICK = b"tick\r\n"


class FakeRtt:
    def __init__(self, close_after=None):
        self.close_after = close_after
        self.connections = 0
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.port = self.sock.getsockname()[1]
        self.closed = False
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while not self.closed:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            self.connections += 1
            threading.Thread(target=self.serve, args=(conn,), daemon=True).start()

    def serve(self, conn):
        try:
            conn.sendall(PAYLOAD[:SPLIT])
            time.sleep(0.05)
            conn.sendall(PAYLOAD[SPLIT:])
            if self.close_after is not None:
                time.sleep(self.close_after)
            else:
                while not self.closed:
                    conn.sendall(TICK)
                    time.sleep(0.02)
        except OSError:
            pass  # The client went away
        finally:
            conn.close()

    def close(self):
        self.closed = True
        self.sock.close()
