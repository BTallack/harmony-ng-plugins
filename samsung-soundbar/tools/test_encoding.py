"""Checks the soundbar writes sb_probe would send, byte for byte, against what LocalThings sends
for the same command: smartthings-local's build_coap with a cbor2-encoded body
(transport.py post, registry/capabilities/soundbar.py _media_player_write). No network.

    python test_encoding.py ./sb_probe    (needs smartthings-local and cbor2)
"""
import subprocess
import sys

import cbor2
from smartthings_local.protocol.coap import (
    ACCEPT, CF_CBOR, CONTENT_FORMAT, METHOD_POST, TYPE_CON, URI_PATH, build_coap)

PROBE = sys.argv[1]
SOUNDMODE = "x.com.samsung.networkaudio.soundmode"
CASES = [
    ("power", "on", "sec/networkaudio/switch/binary", {"value": True}),
    ("power", "off", "sec/networkaudio/switch/binary", {"value": False}),
    ("mute", "on", "sec/networkaudio/audio", {"mute": True}),
    ("mute", "off", "sec/networkaudio/audio", {"mute": False}),
    ("volume", "0", "sec/networkaudio/audio", {"volume": 0}),
    ("volume", "23", "sec/networkaudio/audio", {"volume": 23}),
    ("volume", "24", "sec/networkaudio/audio", {"volume": 24}),
    ("volume", "100", "sec/networkaudio/audio", {"volume": 100}),
    *[("input", m, "sec/networkaudio/mode", {"mode": m})
      for m in ("optical", "hdmi1", "hdmi2", "bt", "wifiidle")],
    *[("soundmode", m, "sec/networkaudio/soundmode", {SOUNDMODE: m})
      for m in ("standard", "surround", "game", "adaptive sound")],
]
BAD = [("volume", "101"), ("volume", "-1"), ("volume", "1x"), ("volume", ""), ("power", "1"),
       ("input", "hdmi3"), ("soundmode", "movie"), ("reboot", "now")]


def encode(cmd, arg):
    return subprocess.run([PROBE, "--encode", cmd, arg], capture_output=True, text=True)


for cmd, arg, path, body in CASES:
    got = bytes.fromhex(encode(cmd, arg).stdout.strip())
    mid, token = int.from_bytes(got[2:4], "big"), got[4:8]   # per session; opaque here
    opts = [(URI_PATH, s.encode()) for s in path.split("/")]
    opts += [(CONTENT_FORMAT, CF_CBOR), (ACCEPT, CF_CBOR)]
    want = build_coap(TYPE_CON, METHOD_POST, mid, token, opts, cbor2.dumps(body))
    assert got == want, f"{cmd} {arg}:\n got  {got.hex()}\n want {want.hex()}"
for cmd, arg in BAD:
    r = encode(cmd, arg)
    assert r.returncode == 2 and not r.stdout, f"{cmd} {arg!r} should be refused"
print(f"OK: {len(CASES)} writes match smartthings-local, {len(BAD)} bad values refused")
