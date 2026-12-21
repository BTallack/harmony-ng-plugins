#!/usr/bin/env python3
"""End-to-end test for sony-audio plugin against a fake Sony Audio Control API AVR.
Verifies commands, replies (HARMONY_HUB_SOCKET), two-way device_state reports,
discrete inputs, sound fields, mute toggle, volume slider, and multi-zone output URIs.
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


class FakeSonyAvr:
    def __init__(self):
        self.power = "standby"
        self.volume = {1: 28, 2: 10, 3: 0}
        self.mute = {1: "off", 2: "off", 3: "off"}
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
        params = (req.get("params") or [{}])[0] if req.get("params") else {}
        with self.lock:
            self.calls.append((service, method, params))
            if service == "system":
                if method == "getPowerStatus":
                    return {"result": [{"status": self.power, "standbyDetail": ""}], "id": 1}
                if method == "setPowerStatus":
                    self.power = params["status"]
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
                    self.mute[z] = params["mute"]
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


def main():
    binary = sys.argv[1]
    avr = FakeSonyAvr()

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
    port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()

    with tempfile.TemporaryDirectory() as tmp:
        # 1. Test --probe read-only
        p = subprocess.run([binary, "--probe", "127.0.0.1", str(port), "1"],
                           capture_output=True, text=True, check=True)
        assert "power=off" in p.stdout and "volume=28/74" in p.stdout, f"bad probe: {p.stdout}"

        # 2. Test full daemon + HARMONY_HUB_SOCKET replies & state reports
        sock_path = os.path.join(tmp, "sony_audio.sock")
        hub_sock_path = os.path.join(tmp, "hub.sock")
        hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        hub_sock.bind(hub_sock_path)
        hub_sock.settimeout(3.0)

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

            tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

            def send_cmd(req_id, cmd, action="tap", value=0, zone=1):
                msg = {
                    "id": req_id,
                    "plugin_id": "sony-audio",
                    "device_id": "9",
                    "command": cmd,
                    "action": action,
                    "value": value,
                    "config": {"host": "127.0.0.1", "port": port, "zone": zone},
                }
                tx.sendto(json.dumps(msg).encode("utf-8"), sock_path)
                got = []
                deadline = time.time() + 2.0
                while time.time() < deadline:
                    try:
                        data, _ = hub_sock.recvfrom(4096)
                        obj = json.loads(data.decode("utf-8"))
                        got.append(obj)
                        if any("id" in g and g["id"] == req_id for g in got) and any("states" in g for g in got):
                            break
                    except socket.timeout:
                        break
                return got

            msgs = send_cmd("r1", "PowerOn")
            assert any(m.get("id") == "r1" and m.get("ok") is True for m in msgs), msgs
            st_msg = next(m for m in msgs if "states" in m)
            assert st_msg["reporter"] == "sony-audio"
            assert st_msg["states"][0]["power"] == "on"
            assert st_msg["states"][0]["input"] == "InputGAME"
            assert abs(st_msg["states"][0]["volume"] - (28 / 74)) < 0.01

            msgs = send_cmd("r2", "VolumeUp")
            assert avr.volume[1] == 29

            msgs = send_cmd("r3", "Volume", value=99)
            assert avr.volume[1] == 74, f"expected clamp to maxVolume 74, got {avr.volume[1]}"

            msgs = send_cmd("r3b", "Volume", value=40)
            assert avr.volume[1] == 40

            msgs = send_cmd("r4", "VolumeMute")
            assert avr.mute[1] == "on"

            msgs = send_cmd("r5", "InputMEDIABOX")
            assert avr.input_uri[1] == "extInput:mediaBox"

            msgs = send_cmd("r6", "SoundDolby")
            assert avr.sound_field == "dolbyMode"

            msgs = send_cmd("r7", "InputTV", zone=2)
            assert avr.input_uri[2] == "extInput:tv"

            # Verify input alias InputMediaBox / InputBd/Dvd work too
            msgs = send_cmd("r_alias", "InputBd/Dvd")
            assert avr.input_uri[1] == "extInput:bd-dvd"

            # Verify unknown command returns ok=false reply
            tx.sendto(json.dumps({
                "id": "r_bad",
                "device_id": "9",
                "command": "NoSuchCmd",
                "action": "tap",
                "config": {"host": "127.0.0.1", "port": port, "zone": 1},
            }).encode("utf-8"), sock_path)
            deadline = time.time() + 2.0
            bad_reply = None
            while time.time() < deadline:
                obj = json.loads(hub_sock.recvfrom(4096)[0].decode("utf-8"))
                if obj.get("id") == "r_bad":
                    bad_reply = obj
                    break
            assert bad_reply and bad_reply["ok"] is False, bad_reply

            print("[+] ALL sony-audio fake AVR tests passed!")
        finally:
            proc.terminate()
            proc.wait(timeout=5)
            hub_sock.close()
    httpd.shutdown()


if __name__ == "__main__":
    main()
