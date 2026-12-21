#!/usr/bin/env python3
"""End-to-end test for sony-audio plugin against fake Sony Audio Control API AVRs.
Verifies:
  1. Modern v1.1/v1.2 AVR (STR-AN1000 style): --probe, commands, replies,
     device_state, volume clamp, mute toggle, sound fields, multi-zone, aliases.
  2. Legacy v1.0 AVR (STR-DN1080/1060/SongPal style): rejects v1.1/v1.2 with
     error 14, verifies boolean status/mute fallback, InputVIDEO1/InputHDMI5,
     and device_state.
  3. Wake-on-LAN fallback: PowerOn against unreachable port with configured MAC,
     and explicit WakeOnLan command.
  4. /api/inventory auto-discovery & friendly input mapping (zero commands sent).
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
    def __init__(self, legacy_v10=False):
        self.legacy_v10 = legacy_v10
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
                                        "maxVolume": 74, "minVolume": 0, "step": 1, "mute": self.mute[z]}], "id": 1}
                if method == "setAudioVolume":
                    v = str(params["volume"])
                    if v == "+1":
                        self.volume[z] = min(74, self.volume[z] + 1)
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


def send_cmd(tx, sock_path, hub_sock, req_id, dev_id, cmd, port, action="tap", value=0, zone=1, mac="", want_state=True):
    cfg = {"host": "127.0.0.1", "port": port, "zone": zone}
    if mac:
        cfg["mac"] = mac
    msg = {
        "id": req_id,
        "plugin_id": "sony-audio",
        "device_id": dev_id,
        "command": cmd,
        "action": action,
        "value": value,
        "config": cfg,
    }
    tx.sendto(json.dumps(msg).encode("utf-8"), sock_path)
    got = []
    deadline = time.time() + 3.0
    while time.time() < deadline:
        try:
            data, _ = hub_sock.recvfrom(4096)
            obj = json.loads(data.decode("utf-8"))
            got.append(obj)
            has_reply = any(g.get("id") == req_id for g in got)
            has_state = any("states" in g for g in got) if want_state else True
            if has_reply and has_state:
                break
        except socket.timeout:
            break
    return got


def main():
    binary = sys.argv[1]
    avr = FakeSonyAvr(legacy_v10=False)
    avr10 = FakeSonyAvr(legacy_v10=True)
    httpd = start_avr_server(avr)
    httpd10 = start_avr_server(avr10)
    port = httpd.server_address[1]
    port10 = httpd10.server_address[1]
    dead_port = unused_port()

    # Fake Hub /api/inventory returning Device "4" (mapped to GAME) and Device "99" (stateSource: hub, ignored)
    inv_avr = FakeSonyAvr(legacy_v10=False)
    inv_avr.power = "active"
    inv_avr.volume[1] = 20
    inv_avr.input_uri[1] = "extInput:game"
    inv_httpd = start_avr_server(inv_avr)
    inv_port = inv_httpd.server_address[1]

    inv_payload = json.dumps({
        "devices": [
            {
                "id": "4",
                "name": "Theatre AVR",
                "plugin": "sony-audio",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": inv_port, "zone": 1},
                "inputs": [
                    {"name": "GAME", "command": "InputGame"},
                    {"name": "MEDIA BOX", "command": "InputMediaBox"},
                ],
            },
            {
                "id": "99",
                "name": "Ignored AVR",
                "plugin": "sony-audio",
                "stateSource": "hub",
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
        # 1. Test --probe read-only (v1.1 and v1.0)
        p = subprocess.run([binary, "--probe", "127.0.0.1", str(port), "1"],
                           capture_output=True, text=True, check=True)
        assert "power=off" in p.stdout and "volume=28/74" in p.stdout, f"bad probe: {p.stdout}"

        p10 = subprocess.run([binary, "--probe", "127.0.0.1", str(port10), "1"],
                             capture_output=True, text=True, check=True)
        assert "power=off" in p10.stdout and "volume=28/74" in p10.stdout, f"bad v1.0 probe: {p10.stdout}"

        # 2. Test full daemon + /api/inventory auto-discovery + HARMONY_HUB_SOCKET
        sock_path = os.path.join(tmp, "sony_audio.sock")
        hub_sock_path = os.path.join(tmp, "hub.sock")
        hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        hub_sock.bind(hub_sock_path)
        hub_sock.settimeout(2.0)

        env = os.environ.copy()
        env["HARMONY_HUB_SOCKET"] = hub_sock_path
        env["HARMONY_PLUGIN_DATA"] = os.path.join(tmp, "data")
        proc = subprocess.Popen([binary, sock_path], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            for _ in range(50):
                if os.path.exists(sock_path):
                    break
                time.sleep(0.05)
            assert os.path.exists(sock_path), "plugin socket did not appear"

            # Verify /api/inventory auto-discovered Device "4" and mapped extInput:game -> "GAME" with zero commands sent
            deadline = time.time() + 3.0
            inv_state = None
            while time.time() < deadline:
                obj = json.loads(hub_sock.recvfrom(4096)[0].decode("utf-8"))
                if "states" in obj:
                    assert all(s["device"] != "99" for s in obj["states"]), f"stateSource:hub device leaked: {obj}"
                    match = [s for s in obj["states"] if s["device"] == "4"]
                    if match and match[0].get("power") == "on":
                        inv_state = match[0]
                        break
            assert inv_state is not None, "no inventory auto-discovered state for device 4"
            assert inv_state["available"] is True and inv_state["input"] == "GAME", inv_state
            assert abs(inv_state["volume"] - (20 / 74)) < 0.01, inv_state

            tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

            # Modern v1.1/v1.2 AVR tests
            msgs = send_cmd(tx, sock_path, hub_sock, "r1", "9", "PowerOn", port)
            assert any(m.get("id") == "r1" and m.get("ok") is True for m in msgs), msgs
            st_msg = next(m for m in msgs if "states" in m)
            s9 = next(s for s in st_msg["states"] if s["device"] == "9")
            assert st_msg["reporter"] == "sony-audio"
            assert s9["power"] == "on"
            assert s9["input"] == "InputGAME"
            assert abs(s9["volume"] - (28 / 74)) < 0.01

            send_cmd(tx, sock_path, hub_sock, "r2", "9", "VolumeUp", port)
            assert avr.volume[1] == 29

            send_cmd(tx, sock_path, hub_sock, "r3", "9", "Volume", port, value=99)
            assert avr.volume[1] == 74, f"expected clamp to maxVolume 74, got {avr.volume[1]}"

            send_cmd(tx, sock_path, hub_sock, "r3b", "9", "Volume", port, value=40)
            assert avr.volume[1] == 40

            send_cmd(tx, sock_path, hub_sock, "r4", "9", "VolumeMute", port)
            assert avr.mute[1] == "on"

            send_cmd(tx, sock_path, hub_sock, "r5", "9", "InputMEDIABOX", port)
            assert avr.input_uri[1] == "extInput:mediaBox"

            send_cmd(tx, sock_path, hub_sock, "r6", "9", "SoundDolby", port)
            assert avr.sound_field == "dolbyMode"

            send_cmd(tx, sock_path, hub_sock, "r7", "9", "InputTV", port, zone=2)
            assert avr.input_uri[2] == "extInput:tv"

            send_cmd(tx, sock_path, hub_sock, "r_alias", "9", "InputBd/Dvd", port)
            assert avr.input_uri[1] == "extInput:bd-dvd"

            # Legacy v1.0 AVR fallback tests (STR-DN1080/1060/SongPal)
            msgs10 = send_cmd(tx, sock_path, hub_sock, "l1", "10", "PowerOn", port10)
            assert any(m.get("id") == "l1" and m.get("ok") is True for m in msgs10), msgs10
            assert avr10.power is True, f"expected bool True, got {avr10.power!r}"
            st10 = next(m for m in msgs10 if "states" in m)
            s10 = next(s for s in st10["states"] if s["device"] == "10")
            assert s10["power"] == "on" and s10["input"] == "InputGAME", s10

            msgs10_v = send_cmd(tx, sock_path, hub_sock, "l2", "10", "VolumeUp", port10)
            assert any(m.get("id") == "l2" and m.get("ok") is True for m in msgs10_v), msgs10_v
            assert avr10.volume[1] == 29

            msgs10_m = send_cmd(tx, sock_path, hub_sock, "l3", "10", "MuteOn", port10)
            assert any(m.get("id") == "l3" and m.get("ok") is True for m in msgs10_m), msgs10_m
            assert avr10.mute[1] is True, f"expected bool True, got {avr10.mute[1]!r}"

            send_cmd(tx, sock_path, hub_sock, "l4", "10", "InputVIDEO1", port10)
            assert avr10.input_uri[1] == "extInput:video?port=1"

            send_cmd(tx, sock_path, hub_sock, "l5", "10", "InputHDMI5", port10)
            assert avr10.input_uri[1] == "extInput:hdmi?port=5"

            send_cmd(tx, sock_path, hub_sock, "l6", "10", "PowerOff", port10)
            assert avr10.power is False, f"expected bool False, got {avr10.power!r}"

            # Wake-on-LAN fallback tests (unreachable port + configured MAC)
            wol_msgs = send_cmd(tx, sock_path, hub_sock, "w1", "11", "PowerOn", dead_port,
                                mac="11:22:33:44:55:66", want_state=False)
            assert any(m.get("id") == "w1" and m.get("ok") is True for m in wol_msgs), wol_msgs

            wol_msgs2 = send_cmd(tx, sock_path, hub_sock, "w2", "11", "WakeOnLan", dead_port,
                                 mac="11:22:33:44:55:66", want_state=False)
            assert any(m.get("id") == "w2" and m.get("ok") is True for m in wol_msgs2), wol_msgs2

            # Unknown command returns ok=false
            bad_msgs = send_cmd(tx, sock_path, hub_sock, "r_bad", "9", "NoSuchCmd", port, want_state=False)
            assert any(m.get("id") == "r_bad" and m.get("ok") is False for m in bad_msgs), bad_msgs

            tx.close()
            print("[+] ALL sony-audio fake AVR tests passed (v1.1/v1.2, v1.0 fallback, WoL, /api/inventory)!")
        finally:
            proc.terminate()
            proc.wait(timeout=5)
            hub_sock.close()
    httpd.shutdown()
    httpd10.shutdown()
    inv_httpd.shutdown()
    hub_httpd.shutdown()


if __name__ == "__main__":
    main()
