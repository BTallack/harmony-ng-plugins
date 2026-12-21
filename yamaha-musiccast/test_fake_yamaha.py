#!/usr/bin/env python3
"""End-to-end test for yamaha-musiccast plugin verifying YXC REST + native UDP push events."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import parse_qs, urlparse

HUB_API_PORT = 18089


class FakeYamaha:
    def __init__(self):
        self.zones = {
            "main": {"power": "standby", "volume": 60, "mute": False, "max_volume": 161, "input": "hdmi1"},
            "zone2": {"power": "standby", "volume": 40, "mute": False, "max_volume": 161, "input": "tuner"},
        }
        self.playback = "stop"
        self.app_port = None
        self.lock = threading.Lock()

    def push_udp(self, payload):
        if not self.app_port:
            return False
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.sendto(json.dumps(payload).encode("utf-8"), ("127.0.0.1", self.app_port))
        s.close()
        return True

    def handle_get(self, full_path, headers):
        parsed = urlparse(full_path)
        qs = parse_qs(parsed.query)
        xp = headers.get("X-AppPort")
        if xp and xp.isdigit():
            self.app_port = int(xp)
        parts = parsed.path.split("/")
        if len(parts) < 5 or parts[1] != "YamahaExtendedControl" or parts[2] != "v1":
            return {"response_code": 3}
        scope, method = parts[3], parts[4]
        with self.lock:
            if scope == "system" and method == "getDeviceInfo":
                return {"response_code": 0, "model_name": "RX-V6A"}
            if scope == "netusb":
                if method == "getPlayInfo":
                    return {"response_code": 0, "input": self.zones["main"]["input"], "playback": self.playback}
                if method == "setPlayback":
                    self.playback = qs["playback"][0]
                    return {"response_code": 0}
            if scope in self.zones:
                z = self.zones[scope]
                if method == "getStatus":
                    return dict({"response_code": 0}, **z)
                if method == "setPower":
                    p = qs["power"][0]
                    z["power"] = ("on" if z["power"] != "on" else "standby") if p == "toggle" else p
                    return {"response_code": 0}
                if method == "setVolume":
                    v = qs["volume"][0]
                    if v == "up":
                        z["volume"] = min(z["max_volume"], z["volume"] + 1)
                    elif v == "down":
                        z["volume"] = max(0, z["volume"] - 1)
                    else:
                        z["volume"] = int(v)
                    return {"response_code": 0}
                if method == "setMute":
                    z["mute"] = qs["enable"][0] == "true"
                    return {"response_code": 0}
                if method == "setInput":
                    z["input"] = qs["input"][0]
                    return {"response_code": 0}
                if method == "setSoundProgram":
                    return {"response_code": 0}
        return {"response_code": 3}


def unused_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def main():
    binary = sys.argv[1]
    avr = FakeYamaha()
    dead_port = unused_port()

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            body = json.dumps(avr.handle_get(self.path, self.headers)).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    httpd = HTTPServer(("127.0.0.1", 0), H)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()

    inv_payload = json.dumps({
        "devices": [
            {
                "id": "12",
                "name": "Living Room Yamaha",
                "plugin": "yamaha-musiccast",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": port, "zone": "main"},
                "inputs": [
                    {"name": "HDMI 1", "command": "InputHDMI1"},
                    {"name": "Spotify", "command": "InputSpotify"},
                ],
            }
        ]
    }).encode("utf-8")

    class InvH(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", str(len(inv_payload)))
            self.end_headers()
            self.wfile.write(inv_payload)

    hub_srv = HTTPServer(("127.0.0.1", HUB_API_PORT), InvH)
    threading.Thread(target=hub_srv.serve_forever, daemon=True).start()

    with tempfile.TemporaryDirectory() as tmp:
        # 1. --probe
        p = subprocess.run([binary, "--probe", "127.0.0.1", str(port), "main"],
                           capture_output=True, text=True, check=True)
        assert "power=off" in p.stdout and "volume=60/161" in p.stdout and "input=hdmi1" in p.stdout, p.stdout

        sock_path = os.path.join(tmp, "yamaha_musiccast.sock")
        hub_sock_path = os.path.join(tmp, "hub.sock")
        hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        hub_sock.bind(hub_sock_path)
        hub_sock.settimeout(2.5)
        env = dict(os.environ, HARMONY_HUB_SOCKET=hub_sock_path, HARMONY_PLUGIN_DATA=os.path.join(tmp, "data"))
        proc = subprocess.Popen([binary, sock_path], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            for _ in range(50):
                if os.path.exists(sock_path):
                    break
                time.sleep(0.05)

            def wait_state(dev_id, pred, timeout=4.0):
                end = time.time() + timeout
                while time.time() < end:
                    try:
                        obj = json.loads(hub_sock.recvfrom(4096)[0].decode("utf-8"))
                    except socket.timeout:
                        continue
                    if "states" in obj:
                        for s in obj["states"]:
                            if s["device"] == dev_id and pred(s):
                                return s
                return None

            # 2. Inventory auto-discovery + X-AppPort subscription captured
            s12 = wait_state("12", lambda s: s.get("available") is True and s.get("input") == "HDMI 1")
            assert s12 is not None and abs(s12["volume"] - (60 / 161)) < 0.01, s12
            assert avr.app_port is not None and avr.app_port > 0, "X-AppPort was not sent"

            # 3. Native UDP push event (zero-polling instant update — poll interval is 30s!)
            avr.zones["main"].update({"power": "on", "volume": 90, "mute": True, "input": "spotify"})
            avr.playback = "play"
            t0 = time.time()
            assert avr.push_udp({
                "main": {"power": "on", "volume": 90, "mute": True, "input": "spotify"},
                "netusb": {"play_info_updated": True},
            })
            sp = wait_state("12", lambda s: s.get("power") == "on" and s.get("muted") is True
                            and s.get("input") == "Spotify" and s.get("playing") == "playing", timeout=3.0)
            elapsed = time.time() - t0
            assert sp is not None and elapsed < 2.5, f"UDP push failed or slow ({elapsed:.2f}s): {sp}"
            assert abs(sp["volume"] - (90 / 161)) < 0.01, sp

            tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

            def send_cmd(req_id, dev_id, cmd, p_num=port, value=0, zone="main", mac=""):
                cfg = {"host": "127.0.0.1", "port": p_num, "zone": zone}
                if mac:
                    cfg["mac"] = mac
                tx.sendto(json.dumps({
                    "id": req_id, "plugin_id": "yamaha-musiccast", "device_id": dev_id,
                    "command": cmd, "action": "tap", "value": value, "config": cfg
                }).encode("utf-8"), sock_path)
                end = time.time() + 2.5
                while time.time() < end:
                    obj = json.loads(hub_sock.recvfrom(4096)[0].decode("utf-8"))
                    if obj.get("id") == req_id:
                        return obj
                return None

            # 4. Commands + volume clamp to 161 + mute toggle + Zone 2
            assert send_cmd("y1", "12", "Volume", value=250)["ok"] is True
            assert avr.zones["main"]["volume"] == 161, avr.zones["main"]["volume"]
            assert send_cmd("y2", "12", "MuteToggle")["ok"] is True
            assert avr.zones["main"]["mute"] is False
            assert send_cmd("y3", "13", "PowerOn", zone="zone2")["ok"] is True
            assert avr.zones["zone2"]["power"] == "on"
            assert send_cmd("y4", "12", "Pause")["ok"] is True
            assert avr.playback == "pause"

            # 5. WoL fallback when unreachable
            assert send_cmd("w1", "14", "PowerOn", p_num=dead_port, mac="11:22:33:44:55:66")["ok"] is True

            # 6. Unknown command refused
            assert send_cmd("b1", "12", "BogusCmd")["ok"] is False

            tx.close()
            print(f"[+] ALL yamaha-musiccast fake YXC + UDP push tests passed (push in {elapsed*1000:.0f} ms)!")
        finally:
            proc.terminate()
            proc.wait(timeout=5)
            hub_sock.close()
    httpd.shutdown()
    hub_srv.shutdown()


if __name__ == "__main__":
    main()
