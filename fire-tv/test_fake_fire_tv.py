#!/usr/bin/env python3
"""E2E test for fire-tv plugin against a fake DIAL (18009) + HTTPS (18080) Fire TV."""
import http.server
import json
import os
import socket
import ssl
import subprocess
import sys
import threading
import time

BIN = sys.argv[1]
WORK = sys.argv[2]
os.makedirs(WORK, exist_ok=True)

DIAL_PORT = 18009
API_PORT = 18080

events = []
lock = threading.Lock()


class DialHandler(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        with lock:
            events.append(("DIAL", self.path))
        self.send_response(201)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *args):
        pass


class ApiHandler(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length).decode("utf-8") if length else ""
        api_key = self.headers.get("X-Api-Key", "")
        token = self.headers.get("X-Client-Token", "")
        if api_key != "0987654321":
            self.send_response(401)
            self.end_headers()
            return

        with lock:
            events.append(("API", self.path, token, body))

        if self.path == "/v1/FireTV/pin/display":
            resp = b'{"ok":true}'
        elif self.path == "/v1/FireTV/pin/verify":
            data = json.loads(body or "{}")
            if data.get("pin") == "4821":
                resp = b'{"description":"FTV_TOKEN_99"}'
            else:
                self.send_response(403)
                self.end_headers()
                return
        else:
            if token != "FTV_TOKEN_99":
                self.send_response(401)
                self.end_headers()
                return
            resp = b'{"ok":true}'

        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(resp)))
        self.end_headers()
        self.wfile.write(resp)

    def log_message(self, *args):
        pass


cert = os.path.join(WORK, "cert.pem")
key = os.path.join(WORK, "key.pem")
subprocess.run(
    ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
     "-keyout", key, "-out", cert, "-days", "1", "-subj", "/CN=127.0.0.1"],
    check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
)

dial_srv = http.server.ThreadingHTTPServer(("127.0.0.1", DIAL_PORT), DialHandler)
api_srv = http.server.ThreadingHTTPServer(("127.0.0.1", API_PORT), ApiHandler)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(certfile=cert, keyfile=key)
api_srv.socket = ctx.wrap_socket(api_srv.socket, server_side=True)

threading.Thread(target=dial_srv.serve_forever, daemon=True).start()
threading.Thread(target=api_srv.serve_forever, daemon=True).start()

sock_path = os.path.join(WORK, "fire_tv.sock")
hub_sock_path = os.path.join(WORK, "hub.sock")
hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub_sock.bind(hub_sock_path)
hub_sock.settimeout(5.0)

env = os.environ.copy()
env["HARMONY_SOCKET"] = sock_path
env["HARMONY_HUB_SOCKET"] = hub_sock_path
log_f = open(os.path.join(WORK, "plugin.log"), "w")
proc = subprocess.Popen([BIN, sock_path], env=env, stdout=log_f, stderr=subprocess.STDOUT)

for _ in range(50):
    if os.path.exists(sock_path):
        break
    time.sleep(0.05)
assert os.path.exists(sock_path), "plugin socket did not appear"

tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)


def send_cmd(payload):
    tx.sendto(json.dumps(payload).encode("utf-8"), sock_path)
    raw = hub_sock.recv(4096)
    return json.loads(raw.decode("utf-8"))


try:
    r = send_cmd({"id": "1", "action": "start_pair", "host": "127.0.0.1"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "2", "action": "finish_pair", "host": "127.0.0.1", "pin": "4821"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "3", "action": "tap", "host": "127.0.0.1", "command": "Home"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "4", "action": "tap", "host": "127.0.0.1", "command": "PlayPause"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "5", "action": "tap", "host": "127.0.0.1", "command": "text:Hello FireTV"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "6", "action": "tap", "host": "127.0.0.1", "command": "app:netflix"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "7", "action": "tap", "host": "127.0.0.1", "command": "PowerOn"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "8", "action": "tap", "host": "127.0.0.1", "command": "Disconnect"})
    assert r["ok"] is True, r

    with lock:
        paths = [e[1] for e in events]
    assert "/apps/FireTVRemote" in paths
    assert "/v1/FireTV/pin/display" in paths
    assert "/v1/FireTV/pin/verify" in paths
    assert "/v1/FireTV?action=home" in paths
    assert "/v1/media?action=play" in paths
    assert "/v1/FireTV/text" in paths
    assert "/v1/FireTV/app/com.netflix.ninja" in paths
    assert "/v1/FireTV?action=wake" in paths

    print("[+] fire-tv fake Fire TV E2E passed")
finally:
    proc.terminate()
    proc.wait(timeout=3)
    dial_srv.shutdown()
    api_srv.shutdown()
    tx.close()
    hub_sock.close()
    log_f.close()
