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
        self.z3 = "OFF"
        self.z2_vol = "20"
        self.z2_mute = "MUOFF"
        self.z2_in = "TUNER"
        self.vol = "40"
        self.mvmax = "80"
        self.mute = "MUOFF"
        self.inp = "SAT/CBL"
        self.sound = "MOVIE"
        self.clients = []
        self.telnet_cmds = []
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
            self.telnet_cmds.append(cmd)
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
                return ["PWON"]
            if cmd == "ZMON":
                self.zm = "ON"
                return ["ZMON"]
            if cmd == "ZMOFF":
                self.zm = "OFF"
                return ["ZMOFF"]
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
            if cmd == "Z2OFF":
                self.z2 = "OFF"
                return ["Z2OFF"]
            if cmd == "Z3ON":
                self.z3 = "ON"
                return ["Z3ON"]
            if cmd == "Z3OFF":
                self.z3 = "OFF"
                return ["Z3OFF"]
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
            conn.sendall(b"\xff\xfb\x01")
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
                    {"name": "Cable [Box]", "command": "InputCable"},
                    {"name": "Apple TV", "command": "InputMediaPlayer"},
                ],
                "commands": [{"name": f"C{i}", "raw": "x" * 200} for i in range(40)],
            },
            {
                "id": "97",
                "name": "Assumed Denon",
                "plugin": "denon-avr",
                "config": {"host": "127.0.0.1", "port": dead_port, "http_port": dead_port, "zone": 1},
            },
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
        p = subprocess.run([binary, "--probe", "127.0.0.1", str(t_port), "1"],
                           capture_output=True, text=True, check=True)
        assert "power=off" in p.stdout and "volume=40.0/80.0" in p.stdout and "input=SAT/CBL" in p.stdout, p.stdout

        sock_path = os.path.join(tmp, "denon_avr.sock")
        hub_sock_path = os.path.join(tmp, "hub.sock")
        hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        hub_sock.bind(hub_sock_path)
        hub_sock.settimeout(0.25)

        reported_ids = set()
        latest_states = {}
        replies = {}
        stop_rx = threading.Event()

        def reader():
            while not stop_rx.is_set():
                try:
                    data, _ = hub_sock.recvfrom(4096)
                except socket.timeout:
                    continue
                except OSError:
                    break
                obj = json.loads(data.decode("utf-8"))
                if "states" in obj:
                    for s in obj["states"]:
                        reported_ids.add(s["device"])
                        latest_states[s["device"]] = s
                elif "id" in obj:
                    replies[obj["id"]] = obj

        threading.Thread(target=reader, daemon=True).start()
        env = dict(os.environ, HARMONY_HUB_SOCKET=hub_sock_path, HARMONY_PLUGIN_DATA=os.path.join(tmp, "data"))
        proc = subprocess.Popen([binary, sock_path], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            for _ in range(50):
                if os.path.exists(sock_path):
                    break
                time.sleep(0.05)

            def wait_for(pred, timeout=4.0):
                end = time.time() + timeout
                while time.time() < end:
                    if pred():
                        return True
                    time.sleep(0.03)
                return pred()

            # Streaming inventory + ']' in input name + strict stateSource filter
            assert wait_for(lambda: latest_states.get("5", {}).get("input") == "Cable [Box]"), latest_states
            assert abs(latest_states["5"]["volume"] - 0.5) < 0.01
            assert "97" not in reported_ids, reported_ids

            # Unsolicited push from receiver (half-dB MV455 + MUON + SIMPLAY)
            avr.broadcast("PWON\rZMON\rMV455\rMUON\rSIMPLAY")
            assert wait_for(lambda: latest_states.get("5", {}).get("power") == "on"
                            and latest_states.get("5", {}).get("muted") is True
                            and latest_states.get("5", {}).get("input") == "Apple TV"), latest_states
            assert abs(latest_states["5"]["volume"] - (45.5 / 80.0)) < 0.01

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
                assert wait_for(lambda: req_id in replies), f"no reply for {req_id}"
                return replies[req_id]

            # Proportional 0..100 Volume (50% of MVMAX 80 -> MV40, 100% -> MV80)
            assert send_cmd("d0", "5", "Volume", value=50)["ok"] is True
            assert wait_for(lambda: abs(latest_states.get("5", {}).get("volume", 0) - 0.5) < 0.01)
            assert send_cmd("d1", "5", "Volume", value=100)["ok"] is True
            assert wait_for(lambda: abs(latest_states.get("5", {}).get("volume", 0) - 1.0) < 0.01)
            assert send_cmd("d2", "5", "MuteToggle")["ok"] is True
            assert wait_for(lambda: latest_states.get("5", {}).get("muted") is False)
            assert send_cmd("d2b", "5", "VolumeMute")["ok"] is True
            assert wait_for(lambda: latest_states.get("5", {}).get("muted") is True)

            # Canonical Harmony navigation/menu commands and legacy CursorUp alias
            avr.telnet_cmds.clear()
            for req_id, cmd_name, wire in [
                ("n1", "DirectionUp", "MNCUP"),
                ("n2", "Select", "MNENT"),
                ("n3", "Back", "MNRTN"),
                ("n4", "Options", "MNOPT"),
                ("n5", "CursorUp", "MNCUP"),
            ]:
                assert send_cmd(req_id, "5", cmd_name)["ok"] is True
                assert wait_for(lambda w=wire: w in avr.telnet_cmds), avr.telnet_cmds
            assert avr.telnet_cmds.count("MNCUP") >= 2, avr.telnet_cmds

            # Zone 1 PowerOff sends ZMOFF, PowerOn sends ZMON only (no PWON), SystemStandby sends PWSTANDBY
            avr.telnet_cmds.clear()
            assert send_cmd("d3", "5", "PowerOff")["ok"] is True
            assert wait_for(lambda: latest_states.get("5", {}).get("power") == "off")
            assert "ZMOFF" in avr.telnet_cmds
            avr.telnet_cmds.clear()
            assert send_cmd("d4", "5", "PowerOn")["ok"] is True
            assert wait_for(lambda: latest_states.get("5", {}).get("power") == "on")
            assert "ZMON" in avr.telnet_cmds and "PWON" not in avr.telnet_cmds, avr.telnet_cmds
            assert send_cmd("d5", "5", "SystemStandby")["ok"] is True
            assert wait_for(lambda: "PWSTANDBY" in avr.telnet_cmds)

            # Optional explicit Zone2On/Off and Zone3On/Off commands from Zone 1 device
            assert send_cmd("z2on", "5", "Zone2On")["ok"] is True
            assert wait_for(lambda: avr.z2 == "ON")
            assert send_cmd("z2off", "5", "Zone2Off")["ok"] is True
            assert wait_for(lambda: avr.z2 == "OFF")
            assert send_cmd("z3on", "5", "Zone3On")["ok"] is True
            assert wait_for(lambda: avr.z3 == "ON")
            assert send_cmd("z3off", "5", "Zone3Off")["ok"] is True
            assert wait_for(lambda: avr.z3 == "OFF")

            # Command-only devices (Zone 2, HTTP fallback, WoL) must NOT leak to device_state
            assert send_cmd("z1", "6", "PowerOn", zone=2)["ok"] is True
            assert wait_for(lambda: avr.z2 == "ON")
            assert send_cmd("z2", "6", "InputBluRay", zone=2)["ok"] is True
            assert wait_for(lambda: avr.z2_in == "BD")
            # Command-only Telnet socket must close after CMD_ONLY_IDLE_MS (400 ms in test build)
            # while the stateSource=plugin device keeps its single persistent slot open.
            assert wait_for(lambda: len(avr.clients) == 1, timeout=3.0), f"expected 1 client, got {len(avr.clients)}"
            # Sending another command reopens cleanly.
            assert send_cmd("z3", "6", "InputDVD", zone=2)["ok"] is True
            assert wait_for(lambda: avr.z2_in == "DVD")
            avr.http_cmds.clear()
            assert send_cmd("h1", "7", "PowerOn", port=dead_port, http_port=h_port)["ok"] is True
            assert wait_for(lambda: "ZMON" in avr.http_cmds) and "PWON" not in avr.http_cmds, avr.http_cmds
            assert send_cmd("w1", "8", "PowerOn", port=dead_port, http_port=dead_port, mac="11:22:33:44:55:66")["ok"] is True
            assert send_cmd("b1", "5", "BogusCmd")["ok"] is False
            time.sleep(0.4)
            assert reported_ids == {"5"}, f"unexpected devices in state reports: {reported_ids}"

            tx.close()
            print("[+] ALL denon-avr fake Denon/Marantz E2E tests passed!")
        finally:
            stop_rx.set()
            proc.terminate()
            proc.wait(timeout=5)
            hub_sock.close()
    t_srv.close()
    h_srv.shutdown()
    hub_srv.shutdown()


if __name__ == "__main__":
    main()
