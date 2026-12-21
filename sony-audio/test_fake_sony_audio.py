#!/usr/bin/env python3
"""End-to-end test for sony-audio plugin against fake Sony Audio Control API AVRs.
Verifies:
  1. Strict stateSource == "plugin" filtering (excludes assumed/absent/probe and command-only devices).
  2. Streaming /api/inventory parsing including input names containing ']' (e.g. "Game [PS5]").
  3. Modern v1.1/v1.2 AVR: --probe, commands, replies, proportional 0-100 Volume scaling,
     mute toggle, sound fields, multi-zone, input alias.
  4. Rate-limit coalescing (MIN_REPORT_GAP_MS) on rapid consecutive commands.
  5. Offline device backoff does not block reachable device polling.
  6. Legacy v1.0 AVR fallback (error 14 -> boolean status/mute, InputVIDEO1/InputHDMI5).
  7. Wake-on-LAN fallback and explicit WakeOnLan command.
"""
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

HUB_API_PORT = 18089


class FakeSonyAvr:
    def __init__(self, legacy_v10=False, max_vol=74):
        self.legacy_v10 = legacy_v10
        self.max_vol = max_vol
        self.power = "standby" if not legacy_v10 else False
        self.volume = {1: 28, 2: 10, 3: 0}
        self.mute = {1: "off" if not legacy_v10 else False, 2: "off", 3: "off"}
        self.input_uri = {1: "extInput:game", 2: "extInput:sat-catv", 3: "extInput:tv"}
        self.sound_field = "multiStereo"
        self.calls = []
        self.lock = threading.Lock()

    def zone_from_output(self, out):
        if out and "zone=" in out:
            return int(out.split("zone=")[-1])
        return 1

    def handle_rpc(self, service, req):
        method = req.get("method")
        ver = req.get("version", "1.0")
        params = (req.get("params") or [{}])[0] if req.get("params") else {}
        with self.lock:
            self.calls.append((service, method, ver, params))
            if self.legacy_v10 and ver != "1.0":
                return {"error": [14, f"unsupported version {ver}"], "id": 1}
            if service == "system":
                if method == "getPowerStatus":
                    return {"result": [{"status": self.power, "standbyDetail": ""}], "id": 1}
                if method == "setPowerStatus":
                    st = params["status"]
                    if self.legacy_v10 and not isinstance(st, bool):
                        return {"error": [3, "expected bool"], "id": 1}
                    self.power = st
                    return {"result": [], "id": 1}
            elif service == "audio":
                z = self.zone_from_output(params.get("output", ""))
                if method == "getVolumeInformation":
                    return {"result": [{"output": f"extOutput:zone?zone={z}", "volume": self.volume[z],
                                        "maxVolume": self.max_vol, "minVolume": 0, "step": 1, "mute": self.mute[z]}], "id": 1}
                if method == "setAudioVolume":
                    v = str(params["volume"])
                    if v == "+1":
                        self.volume[z] = min(self.max_vol, self.volume[z] + 1)
                    elif v == "-1":
                        self.volume[z] = max(0, self.volume[z] - 1)
                    else:
                        self.volume[z] = int(v)
                    return {"result": [], "id": 1}
                if method == "setAudioMute":
                    m = params["mute"]
                    if self.legacy_v10 and not isinstance(m, bool):
                        return {"error": [3, "expected bool"], "id": 1}
                    self.mute[z] = m
                    return {"result": [], "id": 1}
                if method == "setSoundSettings":
                    for s in params.get("settings", []):
                        if s.get("target") == "soundField":
                            self.sound_field = s["value"]
                    return {"result": [], "id": 1}
            elif service == "avContent":
                z = self.zone_from_output(params.get("output", ""))
                if method == "getPlayingContentInfo":
                    return {"result": [{"output": f"extOutput:zone?zone={z}", "uri": self.input_uri[z],
                                        "source": self.input_uri[z]}], "id": 1}
                if method == "setPlayContent":
                    self.input_uri[z] = params["uri"]
                    return {"result": [], "id": 1}
        return {"error": [12, method], "id": 1}


def start_avr_server(avr):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_POST(self):
            service = self.path.split("/sony/")[-1]
            ln = int(self.headers.get("Content-Length", "0"))
            req = json.loads(self.rfile.read(ln).decode("utf-8"))
            resp = avr.handle_rpc(service, req)
            body = json.dumps(resp).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    httpd = HTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    return httpd


def unused_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def main():
    binary = sys.argv[1]
    avr = FakeSonyAvr(legacy_v10=False, max_vol=74)
    avr10 = FakeSonyAvr(legacy_v10=True, max_vol=74)
    httpd = start_avr_server(avr)
    httpd10 = start_avr_server(avr10)
    port = httpd.server_address[1]
    port10 = httpd10.server_address[1]
    dead_port = unused_port()

    avr.power = "active"
    avr.volume[1] = 20
    avr.input_uri[1] = "extInput:game"

    inv_payload = json.dumps({
        "devices": [
            {
                "id": "4",
                "name": "Theatre AVR",
                "plugin": "sony-audio",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": port, "zone": 1},
                "inputs": [
                    {"name": "Game [PS5]", "command": "InputGame"},
                    {"name": "MEDIA BOX", "command": "InputMediaBox"},
                ],
                "commands": [{"name": f"C{i}", "raw": "x" * 200} for i in range(40)],
            },
            {
                "id": "97",
                "name": "Assumed AVR",
                "plugin": "sony-audio",
                "config": {"host": "127.0.0.1", "port": dead_port, "zone": 1},
            },
            {
                "id": "98",
                "name": "Probe AVR",
                "plugin": "sony-audio",
                "stateSource": "probe",
                "config": {"host": "127.0.0.1", "port": dead_port, "zone": 1},
            },
            {
                "id": "99",
                "name": "Offline AVR",
                "plugin": "sony-audio",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": dead_port, "zone": 1},
            },
        ]
    }).encode("utf-8")

    class InvHandler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/api/inventory":
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(inv_payload)))
                self.end_headers()
                self.wfile.write(inv_payload)
            else:
                self.send_response(404)
                self.end_headers()

    hub_httpd = HTTPServer(("127.0.0.1", HUB_API_PORT), InvHandler)
    threading.Thread(target=hub_httpd.serve_forever, daemon=True).start()

    with tempfile.TemporaryDirectory() as tmp:
        # 1. --probe read-only (v1.1 and v1.0)
        p = subprocess.run([binary, "--probe", "127.0.0.1", str(port), "1"],
                           capture_output=True, text=True, check=True)
        assert "power=on" in p.stdout and "volume=20/74" in p.stdout, p.stdout

        p10 = subprocess.run([binary, "--probe", "127.0.0.1", str(port10), "1"],
                             capture_output=True, text=True, check=True)
        assert "power=off" in p10.stdout and "volume=28/74" in p10.stdout, p10.stdout

        sock_path = os.path.join(tmp, "sony_audio.sock")
        hub_sock_path = os.path.join(tmp, "hub.sock")
        hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        hub_sock.bind(hub_sock_path)
        hub_sock.settimeout(0.25)

        state_times = []
        reported_ids = set()
        replies = {}
        latest_states = {}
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
                    state_times.append(time.monotonic())
                    for s in obj["states"]:
                        reported_ids.add(s["device"])
                        latest_states[s["device"]] = s
                elif "id" in obj:
                    replies[obj["id"]] = obj

        rx_t = threading.Thread(target=reader, daemon=True)
        rx_t.start()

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

            tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

            def send_cmd(req_id, dev_id, cmd, p_num, action="tap", value=0, zone=1, mac=""):
                cfg = {"host": "127.0.0.1", "port": p_num, "zone": zone}
                if mac:
                    cfg["mac"] = mac
                tx.sendto(json.dumps({
                    "id": req_id, "plugin_id": "sony-audio", "device_id": dev_id,
                    "command": cmd, "action": action, "value": value, "config": cfg
                }).encode("utf-8"), sock_path)
                assert wait_for(lambda: req_id in replies), f"no reply for {req_id}"
                return replies[req_id]

            # 2. Inventory streaming + ']' inside input name + strict stateSource filter
            assert wait_for(lambda: "4" in latest_states and latest_states["4"].get("input") == "Game [PS5]"), latest_states
            assert abs(latest_states["4"]["volume"] - (20 / 74)) < 0.01
            assert "97" not in reported_ids and "98" not in reported_ids, reported_ids

            # 3. Proportional 0..100 Volume scaling (50% of 74 -> 37, 100% -> 74)
            assert send_cmd("r_v50", "4", "Volume", port, value=50)["ok"] is True
            assert avr.volume[1] == 37, avr.volume[1]
            assert send_cmd("r_v100", "4", "Volume", port, value=100)["ok"] is True
            assert avr.volume[1] == 74, avr.volume[1]

            # 4. Two rapid commands within 50ms obey MIN_REPORT_GAP_MS (250ms in test build)
            t_mark = len(state_times)
            assert send_cmd("r_m1", "4", "MuteOn", port)["ok"] is True
            assert send_cmd("r_i1", "4", "InputMEDIABOX", port)["ok"] is True
            assert wait_for(lambda: latest_states.get("4", {}).get("muted") is True
                            and latest_states.get("4", {}).get("input") == "MEDIA BOX"), latest_states
            gaps = [state_times[i] - state_times[i - 1] for i in range(max(1, t_mark), len(state_times))]
            assert all(g >= 0.20 for g in gaps), f"rate limit violated: {gaps}"

            assert send_cmd("r_sf", "4", "SoundDolby", port)["ok"] is True
            assert avr.sound_field == "dolbyMode"
            assert send_cmd("r_z2", "4", "InputTV", port, zone=2)["ok"] is True
            assert avr.input_uri[2] == "extInput:tv"
            assert send_cmd("r_alias", "4", "InputBd/Dvd", port)["ok"] is True
            assert avr.input_uri[1] == "extInput:bd-dvd"

            # 5. Legacy v1.0 AVR command-only device (must NOT appear in device_state!)
            assert send_cmd("l1", "10", "PowerOn", port10)["ok"] is True
            assert avr10.power is True
            assert send_cmd("l2", "10", "VolumeUp", port10)["ok"] is True
            assert avr10.volume[1] == 29
            assert send_cmd("l3", "10", "MuteOn", port10)["ok"] is True
            assert avr10.mute[1] is True
            assert send_cmd("l4", "10", "InputVIDEO1", port10)["ok"] is True
            assert avr10.input_uri[1] == "extInput:video?port=1"
            assert send_cmd("l5", "10", "InputHDMI5", port10)["ok"] is True
            assert avr10.input_uri[1] == "extInput:hdmi?port=5"
            assert send_cmd("l6", "10", "PowerOff", port10)["ok"] is True
            assert avr10.power is False
            time.sleep(0.5)
            assert "10" not in reported_ids, f"command-only device 10 leaked to state reports: {reported_ids}"

            # 6. Wake-on-LAN fallback
            assert send_cmd("w1", "11", "PowerOn", dead_port, mac="11:22:33:44:55:66")["ok"] is True
            assert send_cmd("w2", "11", "WakeOnLan", dead_port, mac="11:22:33:44:55:66")["ok"] is True

            # 7. Unknown command refused
            assert send_cmd("r_bad", "4", "NoSuchCmd", port)["ok"] is False

            tx.close()
            print("[+] ALL sony-audio fake AVR tests passed (strict stateSource, streaming inventory, rate-limit, 0-100%, v1.0, WoL)!")
        finally:
            stop_rx.set()
            proc.terminate()
            proc.wait(timeout=5)
            hub_sock.close()
    httpd.shutdown()
    httpd10.shutdown()
    hub_httpd.shutdown()


if __name__ == "__main__":
    main()
