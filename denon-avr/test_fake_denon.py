#!/usr/bin/env python3
"""End-to-end test for denon-avr plugin against fake Denon/Marantz Telnet + HTTP XML servers."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import unquote

HUB_API_PORT = 18089


class FakeDenon:
    def __init__(self):
        self.power = "STANDBY"
        self.zm = "OFF"
        self.z2 = "OFF"
        self.z2_vol = "20"
        self.z2_mute = "MUOFF"
        self.z2_in = "TUNER"
        self.vol = "40"
        self.mvmax = "80"
        self.mute = "MUOFF"
        self.inp = "SAT/CBL"
        self.sound = "MOVIE"
        self.clients = []
        self.http_cmds = []
        self.lock = threading.Lock()

    def broadcast(self, msg):
        data = (msg + "\r").encode("ascii")
        with self.lock:
            dead = []
            for c in self.clients:
                try:
                    c.sendall(data)
                except OSError:
                    dead.append(c)
            for c in dead:
                self.clients.remove(c)

    def handle_cmd(self, cmd):
        with self.lock:
            if cmd == "PW?":
                return [f"PW{self.power}"]
            if cmd == "ZM?":
                return [f"ZM{self.zm}"]
            if cmd == "MV?":
                return [f"MV{self.vol}", f"MVMAX {self.mvmax}"]
            if cmd == "MU?":
                return [self.mute]
            if cmd == "SI?":
                return [f"SI{self.inp}"]
            if cmd == "MS?":
                return [f"MS{self.sound}"]
            if cmd == "PWON":
                self.power = "ON"
                self.zm = "ON"
                return ["PWON", "ZMON"]
            if cmd == "PWSTANDBY":
                self.power = "STANDBY"
                self.zm = "OFF"
                return ["PWSTANDBY", "ZMOFF"]
            if cmd == "MVUP":
                self.vol = f"{min(80, int(self.vol[:2]) + 1):02d}"
                return [f"MV{self.vol}"]
            if cmd == "MVDOWN":
                self.vol = f"{max(0, int(self.vol[:2]) - 1):02d}"
                return [f"MV{self.vol}"]
            if cmd.startswith("MV") and cmd[2:].isdigit():
                self.vol = cmd[2:]
                return [f"MV{self.vol}"]
            if cmd == "MUON":
                self.mute = "MUON"
                return ["MUON"]
            if cmd == "MUOFF":
                self.mute = "MUOFF"
                return ["MUOFF"]
            if cmd.startswith("SI"):
                self.inp = cmd[2:]
                return [f"SI{self.inp}"]
            if cmd.startswith("MS"):
                self.sound = cmd[2:]
                return [f"MS{self.sound}"]
            if cmd == "Z2?":
                return [f"Z2{self.z2}", f"Z2{self.z2_vol}", f"Z2{self.z2_in}"]
            if cmd == "Z2MU?":
                return [f"Z2{self.z2_mute}"]
            if cmd == "Z2ON":
                self.z2 = "ON"
                return ["Z2ON"]
            if cmd.startswith("Z2") and len(cmd) > 2:
                self.z2_in = cmd[2:]
                return [f"Z2{self.z2_in}"]
        return []

    def xml_status(self):
        db = (int(self.vol[:2]) - 80) if self.vol[:2].isdigit() else -40
        m = "on" if self.mute == "MUON" else "off"
        return (f"<item><ZonePower><value>{'ON' if self.zm == 'ON' else 'STANDBY'}</value></ZonePower>"
                f"<MasterVolume><value>{db:.1f}</value></MasterVolume>"
                f"<Mute><value>{m}</value></Mute>"
                f"<InputFuncSelect><value>{self.inp}</value></InputFuncSelect></item>")


def unused_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def start_telnet(avr):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(4)
    port = srv.getsockname()[1]

    def accept_loop():
        while True:
            try:
                conn, _ = srv.accept()
            except OSError:
                break
            with avr.lock:
                avr.clients.append(conn)
            threading.Thread(target=handle_client, args=(conn,), daemon=True).start()

    def handle_client(conn):
        buf = b""
        try:
            conn.sendall(b"\xff\xfb\x01")  # Telnet IAC WILL ECHO
            while True:
                data = conn.recv(1024)
                if not data:
                    break
                buf += data
                while b"\r" in buf:
                    raw, buf = buf.split(b"\r", 1)
                    cmd = raw.decode("ascii", errors="ignore").strip()
                    for resp in avr.handle_cmd(cmd):
                        conn.sendall((resp + "\r").encode("ascii"))
        except OSError:
            pass
        finally:
            with avr.lock:
                if conn in avr.clients:
                    avr.clients.remove(conn)
            conn.close()

    threading.Thread(target=accept_loop, daemon=True).start()
    return srv, port


def start_http(avr):
    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            if self.path.startswith("/goform/formiPhoneAppDirect.xml?"):
                cmd = unquote(self.path.split("?", 1)[1])
                avr.http_cmds.append(cmd)
                avr.handle_cmd(cmd)
                body = b"<ok/>"
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif "XmlStatus.xml" in self.path:
                body = avr.xml_status().encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/xml")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            else:
                self.send_response(404)
                self.end_headers()

    httpd = HTTPServer(("127.0.0.1", 0), H)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    return httpd, httpd.server_address[1]


def main():
    binary = sys.argv[1]
    avr = FakeDenon()
    t_srv, t_port = start_telnet(avr)
    h_srv, h_port = start_http(avr)
    dead_port = unused_port()

    inv_payload = json.dumps({
        "devices": [
            {
                "id": "5",
                "name": "Denon Main",
                "plugin": "denon-avr",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": t_port, "http_port": h_port, "zone": 1},
                "inputs": [
                    {"name": "Cable Box", "command": "InputCable"},
                    {"name": "Apple TV", "command": "InputMediaPlayer"},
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
        p = subprocess.run([binary, "--probe", "127.0.0.1", str(t_port), "1"],
                           capture_output=True, text=True, check=True)
        assert "power=off" in p.stdout and "volume=40.0/80.0" in p.stdout and "input=SAT/CBL" in p.stdout, p.stdout

        sock_path = os.path.join(tmp, "denon_avr.sock")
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

            # 2. Inventory auto-connect + friendly input mapping
            s5 = wait_state("5", lambda s: s.get("available") is True and s.get("input") == "Cable Box")
            assert s5 is not None and abs(s5["volume"] - 0.5) < 0.01, s5

            # 3. Unsolicited push from receiver (half-dB MV455 + MUON + SIMPLAY)
            avr.broadcast("PWON\rZMON\rMV455\rMUON\rSIMPLAY")
            s5p = wait_state("5", lambda s: s.get("power") == "on" and s.get("muted") is True and s.get("input") == "Apple TV")
            assert s5p is not None and abs(s5p["volume"] - (45.5 / 80.0)) < 0.01, s5p

            tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

            def send_cmd(req_id, dev_id, cmd, port=t_port, http_port=h_port, value=0, zone=1, mac="", transport=""):
                cfg = {"host": "127.0.0.1", "port": port, "http_port": http_port, "zone": zone}
                if mac:
                    cfg["mac"] = mac
                if transport:
                    cfg["transport"] = transport
                tx.sendto(json.dumps({
                    "id": req_id, "plugin_id": "denon-avr", "device_id": dev_id,
                    "command": cmd, "action": "tap", "value": value, "config": cfg
                }).encode("utf-8"), sock_path)
                end = time.time() + 2.5
                while time.time() < end:
                    obj = json.loads(hub_sock.recvfrom(4096)[0].decode("utf-8"))
                    if obj.get("id") == req_id:
                        return obj
                return None

            # 4. Commands + volume clamping to MVMAX 80
            assert send_cmd("d1", "5", "Volume", value=99)["ok"] is True
            assert wait_state("5", lambda s: abs(s.get("volume", 0) - 1.0) < 0.01) is not None
            assert send_cmd("d2", "5", "MuteToggle")["ok"] is True
            assert wait_state("5", lambda s: s.get("muted") is False) is not None
            assert send_cmd("d3", "5", "PowerToggle")["ok"] is True
            assert wait_state("5", lambda s: s.get("power") == "off") is not None

            def wait_cond(pred, timeout=2.0):
                end = time.time() + timeout
                while time.time() < end:
                    if pred():
                        return True
                    time.sleep(0.02)
                return pred()

            # 5. Zone 2 control
            assert send_cmd("z1", "6", "PowerOn", zone=2)["ok"] is True
            assert wait_cond(lambda: avr.z2 == "ON"), f"z2={avr.z2}"
            assert send_cmd("z2", "6", "InputBluRay", zone=2)["ok"] is True
            assert wait_cond(lambda: avr.z2_in == "BD"), f"z2_in={avr.z2_in}"

            # 6. HTTP XML fallback when Telnet is refused
            assert send_cmd("h1", "7", "PowerOn", port=dead_port, http_port=h_port)["ok"] is True
            assert wait_cond(lambda: "PWON" in avr.http_cmds), avr.http_cmds

            # 7. WoL fallback when both Telnet and HTTP are unreachable
            assert send_cmd("w1", "8", "PowerOn", port=dead_port, http_port=dead_port, mac="11:22:33:44:55:66")["ok"] is True

            # 8. Unknown command refused
            assert send_cmd("b1", "5", "BogusCmd")["ok"] is False

            tx.close()
            print("[+] ALL denon-avr fake Denon/Marantz E2E tests passed!")
        finally:
            proc.terminate()
            proc.wait(timeout=5)
            hub_sock.close()
    t_srv.close()
    h_srv.shutdown()
    hub_srv.shutdown()


if __name__ == "__main__":
    main()
