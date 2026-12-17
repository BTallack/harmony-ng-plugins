#!/usr/bin/env python3
"""E2E test for android-adb plugin against a fake ADB TCP daemon."""
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time

BIN = sys.argv[1]
WORK = sys.argv[2]
os.makedirs(WORK, exist_ok=True)

ADB_PORT = 15555

A_CNXN = 0x4E584E43
A_AUTH = 0x48545541
A_OPEN = 0x4E45504F
A_OKAY = 0x59414B4F
A_CLSE = 0x45534C43
A_WRTE = 0x45545257

ADB_AUTH_TOKEN = 1
ADB_AUTH_SIGNATURE = 2
ADB_AUTH_RSAPUBLICKEY = 3

services_seen = []
auth_stages = []
lock = threading.Lock()


def recv_exact(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise EOFError("closed")
        buf += chunk
    return buf


def send_adb(conn, cmd, arg0, arg1, data=b""):
    crc = sum(data) & 0xFFFFFFFF
    magic = cmd ^ 0xFFFFFFFF
    hdr = struct.pack("<6I", cmd, arg0, arg1, len(data), crc, magic)
    conn.sendall(hdr + data)


def recv_adb(conn):
    hdr = recv_exact(conn, 24)
    cmd, arg0, arg1, dlen, crc, magic = struct.unpack("<6I", hdr)
    assert magic == (cmd ^ 0xFFFFFFFF), f"bad magic {magic:#x}"
    data = recv_exact(conn, dlen) if dlen else b""
    return cmd, arg0, arg1, data


def handle_client(conn):
    try:
        cmd, arg0, arg1, data = recv_adb(conn)
        assert cmd == A_CNXN
        # Challenge with AUTH TOKEN
        send_adb(conn, A_AUTH, ADB_AUTH_TOKEN, 0, b"\x01" * 20)
        cmd, arg0, arg1, data = recv_adb(conn)
        assert cmd == A_AUTH and arg0 == ADB_AUTH_SIGNATURE and len(data) == 256
        with lock:
            auth_stages.append("SIGNATURE")
        # Force RSAPUBLICKEY pairing flow on first connect
        send_adb(conn, A_AUTH, ADB_AUTH_TOKEN, 0, b"\x02" * 20)
        cmd, arg0, arg1, data = recv_adb(conn)
        assert cmd == A_AUTH and arg0 == ADB_AUTH_RSAPUBLICKEY
        assert b"harmony-ng@hub" in data
        with lock:
            auth_stages.append("RSAPUBLICKEY")
        send_adb(conn, A_CNXN, 0x01000000, 262144, b"device::\x00")

        while True:
            cmd, arg0, arg1, data = recv_adb(conn)
            if cmd == A_OPEN:
                svc = data.rstrip(b"\x00").decode("utf-8")
                with lock:
                    services_seen.append(svc)
                local_id = arg0
                remote_id = 100 + local_id
                send_adb(conn, A_OKAY, remote_id, local_id)
                send_adb(conn, A_WRTE, remote_id, local_id, b"ok\n")
                # Read client OKAY for WRTE
                c2, _, _, _ = recv_adb(conn)
                assert c2 == A_OKAY
                send_adb(conn, A_CLSE, remote_id, local_id)
                c3, _, _, _ = recv_adb(conn)
                assert c3 == A_CLSE
    except (EOFError, OSError):
        pass
    finally:
        conn.close()


srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", ADB_PORT))
srv.listen(4)


def accept_loop():
    while True:
        try:
            c, _ = srv.accept()
            threading.Thread(target=handle_client, args=(c,), daemon=True).start()
        except OSError:
            break


threading.Thread(target=accept_loop, daemon=True).start()

sock_path = os.path.join(WORK, "android_adb.sock")
hub_sock_path = os.path.join(WORK, "hub.sock")
hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub_sock.bind(hub_sock_path)
hub_sock.settimeout(15.0)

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
    r = send_cmd({"id": "1", "action": "start_pair", "host": "127.0.0.1", "port": ADB_PORT})
    assert r["ok"] is True, r

    r = send_cmd({"id": "2", "action": "tap", "host": "127.0.0.1", "port": ADB_PORT, "command": "Home"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "3", "action": "press", "host": "127.0.0.1", "port": ADB_PORT, "command": "Up"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "4", "action": "tap", "host": "127.0.0.1", "port": ADB_PORT, "command": "text:hello"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "5", "action": "tap", "host": "127.0.0.1", "port": ADB_PORT, "command": "app:com.netflix.ninja"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "6", "action": "tap", "host": "127.0.0.1", "port": ADB_PORT, "command": "app:https://youtube.com"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "7", "action": "tap", "host": "127.0.0.1", "port": ADB_PORT, "command": "shell:dumpsys power"})
    assert r["ok"] is True, r

    r = send_cmd({"id": "8", "action": "tap", "host": "127.0.0.1", "port": ADB_PORT, "command": "Disconnect"})
    assert r["ok"] is True, r

    with lock:
        assert auth_stages == ["SIGNATURE", "RSAPUBLICKEY"], auth_stages
        assert "shell:input keyevent 3" in services_seen, services_seen
        assert "shell:input keyevent --longpress 19" in services_seen, services_seen
        assert "shell:input text 'hello'" in services_seen, services_seen
        assert "shell:monkey -p 'com.netflix.ninja' -c android.intent.category.LAUNCHER 1" in services_seen, services_seen
        assert "shell:am start -a android.intent.action.VIEW -d 'https://youtube.com'" in services_seen, services_seen
        assert "shell:dumpsys power" in services_seen, services_seen

    print("[+] android-adb fake ADB E2E passed")
finally:
    proc.terminate()
    proc.wait(timeout=3)
    srv.close()
    tx.close()
    hub_sock.close()
    log_f.close()
